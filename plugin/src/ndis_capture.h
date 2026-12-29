#pragma once
// ============================================================
// NdisCapture - NDIS 层「非本机进程流量」支路。
// 数据源：ETW provider Microsoft-Windows-NDIS-PacketCapture（GUID
// {2ED6006E-4729-4609-B423-3EE7BCD678EF}），每包一条 id=1001 事件，带方向
// （ut:SendPath / ut:ReceivePath 位）、发送进程（Tx 事件的 ProcessId）和整帧。
// 它能看到 EtwCapture（TcpIp 事件，宿主 socket 层）看不见的流量：桥接到物理
// 网卡的虚拟机、经驱动注入/转发的包。本模块只把「两端 IP 都不属于宿主」的
// 包计入产出；宿主 IP 的包 TcpIp 已统计，这里只计数进调试日志，防重复。
//
// 归属（2026-12-29 桥接 VM 实测）：Tx 事件的 ProcessId 就是宿主上的 VM 进程
// （vmware-vmx.exe），每台 VM 一个进程，按 PID 即按 VM；Rx 事件 PID 恒为 4，用 Tx 学到的
// 「IP -> pid」归属。槽位按 IP 聚合而不是 MAC：VMware 在无线网卡上桥接时做 MAC 改写，
// VM 的帧在线上用的是宿主网卡的 MAC（ARP 应答 sender MAC = 宿主 MAC、IP = VM 的），
// MAC 分不出设备；IP 是 VM 自己的。学不到 pid 的 IP 落伪条目。
//
// 开销：事件流与网卡包速率 1:1、字节量约为流量的 1.2 倍，不能常驻全开。默认采样
// 模式：每 period 毫秒开窗 window 毫秒（EnableTraceEx2 / DisableTrace），速率按窗口
// 折算；截断过滤器可用时常驻（Continuous=true），速率即真实累计。
// 会话 PnmNdisCapture 与 EtwCapture 的 PnmNetTrace 完全独立。
// ============================================================
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <string>
#include <vector>
#include <array>
#include <map>
#include <thread>
#include <atomic>
#include <mutex>
#include <cstdint>
#include "capture.h"

// ---- 纯函数（plugin/tests/ndis_parse_test.cpp 直接链接 ndis_frame.cpp 测）----
enum class NdisVerdict { Drop, Host, Other };
struct NdisFrame {
    bool tx = false;
    const uint8_t* da = nullptr;      // 指向 frag 内部
    const uint8_t* sa = nullptr;
    uint8_t layout = 0;               // 1=802.11 2=以太网 3=802.3+SNAP（诊断用）
    bool has_ip = false;
    bool ip6 = false;
    const uint8_t* sip = nullptr;     // IPv4 4 字节 / IPv6 16 字节
    const uint8_t* dip = nullptr;
};
// host_v4：排序后的 uint32 数组；host_v6：排序后的 16 字节记录（n_v6 条）。
NdisVerdict NdisClassifyFrame(const uint8_t* frag, uint32_t len, bool tx, NdisFrame& out,
                              const uint32_t* host_v4, uint32_t n_v4,
                              const uint8_t* host_v6, uint32_t n_v6);
// 兜底伪条目的 pid：非 4 倍数（Windows 真实 PID 恒为 4 的倍数），范围 0x7E000001~0x7EFFFFFD。
DWORD NdisPseudoPid(const uint8_t* key16);
// 设备侧 MAC → 16 字节槽位键（MAC 占前 6 字节，其余补 0）
void NdisMacKey(const uint8_t* mac6, uint8_t out16[16]);
// 设备类型名（i18n）：host_mac = 该地址是宿主物理网卡自己的 MAC（无线桥接下 VMware 把虚拟机 MAC
// 改写成它）→「虚拟机 (无线桥接)」；否则按 OUI 查虚拟化厂商，未知返回「桥接设备」。
const wchar_t* NdisDeviceTypeName(const uint8_t* mac, bool host_mac);

class NdisCapture {
public:
    NdisCapture() = default;
    ~NdisCapture();
    // 设置（settings.json 的 ndis_* 键；LoadSettings 后、Start 前调）。
    // period_ms：采样周期；window_ms：开窗时长。continuous：provider 常开
    // （截断过滤器可用时才置 true，否则事件量不可接受）。
    static void SetConfig(bool enabled, int period_ms, int window_ms, bool continuous);
    static int PeriodMs() { return s_period_ms.load(); }
    static int WindowMs() { return s_window_ms.load(); }
    // 伪条目 pid 保留段判断（hover tooltip 副行用）
    static bool IsPseudoPid(DWORD pid) { return pid >= 0x7E000001u && pid <= 0x7EFFFFFDu; }
    // 伪条目对应的 IP 文本（"192.168.0.60" / IPv6 原样）；不是伪条目或已淘汰返回空
    std::wstring PseudoIpText(DWORD pid);
    // 自动模式（默认开）：支路平时不开，没有桥接流量就不付采集成本。统计线程每拍把主采集的
    // 本机速率喂进来（不含 NDIS 条目），控制线程对账「硬件网卡字节 − 本机字节」：差值持续超阈值
    // （= 有桥接 / 转发流量）才 Start；开着时连续几秒测不到非本机流量就关。关掉 = 常开（旧行为，调试用）。
    static void SetAuto(bool on) { s_auto.store(on); }
    static bool Auto() { return s_auto.load(); }
    static void SetIdFilter(bool on) { s_id_filter.store(on); }
    void ObserveHost(double up_bps, double down_bps);
    // 0 = idle（未开）1 = arming（差值超阈值，计时中）2 = active（开着）3 = cooldown（刚关，暂不再开）
    int AutoState() const { return m_auto_state.load(std::memory_order_relaxed); }
    // 硬件网卡累计字节（控制线程每 500 ms 采一次；给日志 / 调试）
    bool NicBytes(uint64_t& rx, uint64_t& tx);
    // Start / Stop 现在只管采集本身；控制线程由 StartAuto / StopAuto 管
    void StartAuto();
    void StopAuto();
    bool StartCapture();                           // 真正起 ETW 会话与两条线程（控制线程 / 常开模式调用）
    bool Start();
    void Stop();
    void StopCore();
    bool IsRunning() const { return m_running; }
    // 支路不可用时的原因码（StartTrace 的 Win32 错误码；0 = 正常）。
    ULONG DisableReason() const { return m_reason; }
    // 本周期有流量或仍在 idle 保留期内的设备 → ProcTraffic（speed 已算好，bytes 为
    // 估算累计）。调用方在 ComputeWindowSpeeds 之后、标题求和之前合流：同 pid 累加。
    std::vector<ProcTraffic> GetStats();
    // 采样模式下速率每 period 更新一次，所以恒为 false；continuous 模式也为 false
    // （速率在 GetStats 内按窗口算，不走调用方的滚动窗口）。
    bool WantsWindowSpeeds() const { return false; }

private:
    struct Dev {
        std::atomic<bool> used{ false };                  // 槽位已分配（消费线程写，统计线程读）
        std::atomic<uint64_t> tx_win{ 0 }, rx_win{ 0 };     // 回调 fetch_add（消费线程）
        std::atomic<uint64_t> tx_last{ 0 }, rx_last{ 0 };   // 窗口线程 exchange 进来
        std::atomic<DWORD> pid{ 0 };                        // 0 = 未学到 → 伪条目
        std::atomic<ULONGLONG> pid_chk{ 0 };                // 上次 OpenProcess 校验时刻
        std::atomic<uint32_t> last_seen_win{ 0 };           // 最近有流量的窗口序号（淘汰用）
        // 槽位键 = 设备侧二层地址（Tx 帧的 SA / Rx 帧的 DA），分配后不变。一台设备一个槽，
        // 不管它有几个 IP；无线桥接下所有虚拟机帧的这个地址都是宿主 MAC，宿主自己的帧已被判为
        // Host 不进槽，所以剩下的就是桥接流量。
        uint8_t key[16] = { 0 };
        // 设备最近一次发包的源 IP（伪条目 tooltip 副行用；IPv4 优先）。回调线程写、统计线程读，
        // 序号锁：奇数 = 写入中。
        std::atomic<uint32_t> ip_seq{ 0 };
        std::atomic<uint8_t> ip_kind{ 0 };                    // 0 = 无 / 4 = IPv4 / 6 = IPv6
        uint8_t last_ip[16] = { 0 };
        // ---- 统计线程独占 ----
        uint64_t cum_tx = 0, cum_rx = 0;
        double ema_tx = 0, ema_rx = 0;
        uint32_t idle_windows = 0;
    };
    static const size_t kMaxDevs = 32;
    // idle 保留：连续这么多个窗口没流量就不再输出条目（上层 m_recent 另有 30 轮）
    static const uint32_t kIdleWindowsMax = 5;

    struct NetInfo {
        std::vector<uint32_t> ifidx;        // 硬件接口 IfIndex（≤16，线性查）
        std::vector<uint32_t> v4;           // 宿主单播 IPv4，排序
        std::vector<uint8_t> v6;            // 宿主单播 IPv6（16 字节/条），排序
        std::vector<uint8_t> macs;          // 宿主硬件网卡当前 MAC（6 字节/条）
    };

    void ConsumerLoop();
    void WindowLoop();
    bool RefreshNetInfo();                                  // 窗口线程：重建 m_net（旧版本延迟释放）
    void LogLine(const wchar_t* fmt, ...);
    static void WINAPI Callback(PEVENT_RECORD rec);
    static NdisCapture* s_self;
    void OnEvent(PEVENT_RECORD rec);
    Dev* FindOrCreateDev(const uint8_t* key16);             // 消费线程独占               // 消费线程独占
    bool ResolveOffsets(PEVENT_RECORD rec);                 // TDH 一次性取 id=1001 的属性偏移
    std::wstring ProcName(DWORD pid);
    std::wstring ProcPath(DWORD pid);
    ULONG QueryLost();
    void PublishWindow(DWORD win_ms, uint64_t ev_all);      // 窗口线程：*_win → *_last，seq++
    std::atomic<uint64_t> m_win_start{ 0 }, m_win_end{ 0 };   // 采样窗口 [start, end)（QPC），回调按事件时间戳判归属

    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_stop{ false };
    std::atomic<bool> m_stopping{ false };
    std::atomic<ULONG> m_reason{ 0 };                       // 支路关闭原因（0 = 正常）
    std::thread m_consumer, m_window;
    HANDLE m_wake = nullptr;                                // 手动复位，Stop 置位
    TRACEHANDLE m_session = 0;
    std::atomic<TRACEHANDLE> m_consumer_handle{ INVALID_PROCESSTRACE_HANDLE };
    // 控制线程（自动模式）：每 500 ms 醒一次做对账与开/关决策；Start/Stop 采集都在它上面做，
    // 统计线程只喂 ObserveHost，绝不被 join 卡住。
    std::thread m_auto;
    std::atomic<bool> m_auto_quit{ false };
    std::atomic<int> m_auto_state{ 0 };
    void AutoLoop();
    // ---- 控制线程独占 ----
    uint64_t m_nic_rx_b = 0, m_nic_tx_b = 0;      // 硬件接口 InOctets / OutOctets 累计
    ULONGLONG m_nic_tick = 0;                     // 上次采样时刻
    double m_nic_rx_ps = 0, m_nic_tx_ps = 0;      // 网卡速率 EMA（B/s，含帧头）
    ULONGLONG m_state_tick = 0;                   // 进入当前状态 / 条件成立的时刻
    int m_hot_ms = 0;                             // 差值超阈值累计时长
    int m_cold_ms = 0;                            // 开着但测不到非本机流量累计时长
    double m_host_ema = 0;                        // 本机速率 EMA（与网卡速率同样平滑后再比）
    double m_host_integ = 0;                      // active 期间本机载荷的时间积分（校准用）
    double m_cal_r = 1.0;                         // 校准系数：本机 payload ÷ 本机帧字节
    bool m_saw_other = false;                     // 本次 active 期间测到过非本机流量（决定冷却时长）
    int m_cooldown_ms = 30000;                    // 当前冷却期时长
    uint32_t m_last_win_seq = 0;                  // 已读过的窗口序号
    // ---- 统计线程写、控制线程读 ----
    std::atomic<double> m_host_up{ 0 }, m_host_down{ 0 };   // 主采集本机速率 EMA（B/s）

    // ---- 配置（Start 前设置）----
    static std::atomic<bool> s_enabled;
    static std::atomic<int> s_period_ms, s_window_ms;
    static std::atomic<bool> s_continuous;
    static std::atomic<bool> s_auto;
    static std::atomic<bool> s_id_filter;
    // 窗口线程每窗写：本窗非本机字节速率（控制线程的关闭判据）
    std::atomic<uint64_t> m_win_other{ 0 };
    // 启动后连续 kSilentWindows 个窗口（约 40 s，含 2.5 s 激活延迟）一个事件都没有 → 支路关闭。
    // 只在见过事件之前判：空闲机器没流量是正常的，不能当故障。
    static const uint32_t kSilentWindows = 20;

    // ---- 回调计数（原子，日志用）----
    std::atomic<uint64_t> m_ev_total{ 0 };          // 到达回调的 1001 事件（全量，不受门控影响）
    std::atomic<uint64_t> m_cb_all{ 0 };            // 到达回调的全部事件（含 1002 元数据，看过滤器效果）
    ULONG m_nbuffers = 0;                           // 会话当前缓冲区数（QueryLost 时顺带读）
    std::atomic<uint64_t> m_ev_kept{ 0 };           // 其中落在开窗期内的（真正解析的）
    bool m_seen_events = false;                     // 窗口线程：启动后见过事件，之后不再做 silent 判定
    std::atomic<uint64_t> m_ev_other{ 0 };          // 计入 other 的包
    std::atomic<uint64_t> m_host_tx{ 0 }, m_host_rx{ 0 };
    std::atomic<uint64_t> m_drop_if{ 0 }, m_drop_mc{ 0 }, m_drop_parse{ 0 };
    std::atomic<uint32_t> m_lay[3]{ { 0 }, { 0 }, { 0 } };   // layout 802.11 / 以太网 / 802.3+SNAP 命中数
    std::atomic<uint64_t> m_ev_at_win{ 0 };         // 上一窗口结束时的 m_ev_total（silent 判定）

    std::atomic<NetInfo*> m_net{ nullptr };
    std::mutex m_net_mutex;                          // RefreshNetInfo / retired 列表
    std::vector<NetInfo*> m_net_retired;           // 待删的旧版本（60 s 后释放）
    std::vector<ULONGLONG> m_net_retired_tick;
    ULONGLONG m_net_refresh_tick = 0;              // 窗口线程
    ULONGLONG m_last_lost = 0;                     // 窗口线程
    ULONGLONG m_last_log_tick = 0;                 // 窗口线程
    DWORD m_win_ms = 0;                            // 窗口线程写，统计线程读（窗口实际时长 ms）
    uint32_t m_consumed_win = 0;                   // 统计线程已处理的窗口序号
    // TDH 解析出的 id=1001 属性偏移（消费线程首次事件时解析一次）
    int m_off_ifidx = -1, m_off_size = -1, m_off_frag = -1;
    Dev m_devs[kMaxDevs];
    std::atomic<uint32_t> m_win_seq{ 0 };          // 窗口线程 PublishWindow 时 +1
    std::atomic<uint32_t> m_win_invalid{ 0 };      // 窗口内 EventsLost 增量 >0 的那个窗口序号
    std::atomic<uint32_t> m_silent_windows{ 0 };   // 连续无事件窗口数
    mutable std::mutex m_name_mutex;
    std::map<DWORD, std::wstring> m_name_cache, m_path_cache;   // 进程名/路径缓存（统计线程）
};
