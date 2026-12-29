#pragma once
// ============================================================
// Production ETW per-process network byte counter.
// L1 (Win8+): private system logger session "PnmNetTrace"
//   (EVENT_TRACE_SYSTEM_LOGGER_MODE) - coexists with other tools'
// NT Kernel Logger usage. L2 (Win7, or L1 failure): the classic
// NT Kernel Logger, only when FREE (never stop/attach a foreign
// session). L3: legacy EStats/raw-socket capture upstream.
// Parses events via TDH schema (name-based offsets), counts
// TCP+UDP send/recv bytes per process. Works under TUN proxies.
// Same output contract as PacketCapture::GetStats (ProcTraffic).
// ============================================================
#include <windows.h>
#include <evntrace.h>
#include <evntcons.h>
#include <string>
#include <map>
#include <set>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <cstdint>
#include "capture.h"

class EtwCapture {
public:
    EtwCapture() = default;
    ~EtwCapture();

    bool Start();
    void Stop();
    // Stop 的实际收尾（原函数体）。Stop() 本身用 m_stopping 串行化后调它，
    // 见 etw_capture.cpp 里的说明。
    void StopCore();
    bool IsRunning() const { return m_running; }
    // "has live data": true only if we received events within the last 15s.
    // Once the ETW session drops, upstream falls back to legacy capture.
    bool HasData() const {
        ULONGLONG t = m_last_event_tick.load(std::memory_order_acquire);
        return t != 0 && (GetTickCount64() - t) < 15000;
    }
    // ETW 会话报告的累计丢事件数（GetStats 放锁段每 5 秒 QUERY 一次；issue #23 前从未读过）。
    // EventsLostValid() 为 false = 查询失败（非提权 / 会话未起），数值不可用。
    uint32_t EventsLostTotal() const { return m_events_lost.load(); }
    bool EventsLostValid() const { return m_lost_query_ok.load(); }
    // 最近 30 秒内 EventsLost 有增长：悬浮窗状态行据此提示「数据偏低」。
    bool HasRecentEventLoss() const {
        ULONGLONG t = m_lost_grow_tick.load();
        return t != 0 && (GetTickCount64() - t) < 30000;
    }
    // 最近一次失败的文字描述（m_error）。⚠ 与 Win32 的 GetLastError() 同名：成员函数
    // 里写裸 GetLastError() 会解析到这个成员而不是 ::GetLastError()——拿 Win32 错误码
    // 必须写 ::GetLastError()（2026-12-28 issue #23 施工时发现两处诊断日志因此一直打印
    // 的是指针低 32 位）。
    const wchar_t* GetLastError() const { return m_error; }
    // Thread-safe snapshots: the consumer thread writes these while the
    // TM/timer threads read them (unsynchronized wchar_t array access across
    // threads was a torn-read / heap-corruption risk).
    void GetConnState(wchar_t* out, size_t cap) const;

    // Same contract as PacketCapture::GetStats: per-process speeds.
    // conn_count is left 0 (merge with PacketCapture data upstream).
    std::vector<ProcTraffic> GetStats(double interval_sec);

    // 调试日志：记一行「TM 要退出了，会话已在退出前停掉」及其耗时（V6 靠这一行验证）
    void LogStoppedEarly(ULONGLONG elapsed_ms);
    // 调试日志：退出前先停的诊断行（装上了、收到关闭消息、超时）
    void LogNote(const wchar_t* msg) { LogLine(L"%s", msg); }

    // Debug-log master switch (default OFF, user setting in settings.json /
    // detail-window context menu). Controls etw_capture.log / capture.log
    // generation. Independent of this switch: crash.log is always on, and
    // crash.dmp / werdumps follow "crash_dump" (default ON).
    static void SetDebugLogs(bool on) { s_debug_logs.store(on); }
    static bool DebugLogs() { return s_debug_logs.load(); }
    static std::atomic<bool> s_debug_logs;

    // 调试日志 ENV 行要写的构建信息：插件版本号与刷新间隔设置（毫秒）。plugin_main 在
    // 版本已知 / 刷新间隔变化时调；没调过时 ENV 行写 "?"。
    static void SetBuildInfo(const wchar_t* version, int tick_ms);
    // NDIS 支路状态（ENV 行 ndis= 字段），plugin_main 在支路启停后调
    static void SetNdisStatus(const wchar_t* status);

private:
    struct ShapeKey {
        uint32_t p1;      // provider GUID Data1 (enough to distinguish our 3 providers)
        uint16_t task;
        uint8_t opcode;
        uint16_t id;
        uint8_t version;
        bool operator<(const ShapeKey& o) const {
            if (p1 != o.p1) return p1 < o.p1;
            if (task != o.task) return task < o.task;
            if (opcode != o.opcode) return opcode < o.opcode;
            if (id != o.id) return id < o.id;
            return version < o.version;
        }
    };

    // dir: 0=ignore, 1=send, 2=recv
    struct ShapeInfo {
        int dir = 0;
        bool resolved = false;   // TDH attempted
        bool offsets_ok = false;
        uint32_t pid_off = 0, pid_len = 0;
        uint32_t size_off = 0, size_len = 0;
        uint32_t daddr_off = 0, daddr_len = 0;   // 0 = unknown
        uint32_t saddr_off = 0, saddr_len = 0;
    };

    struct Cum {
        uint64_t sent = 0;
        uint64_t recv = 0;
        uint64_t prev_sent = 0;
        uint64_t prev_recv = 0;
        ULONGLONG last_seen = 0;
        int idle_rounds = 0;
        bool seen = false;      // first GetStats snapshot only sets the baseline
        std::wstring name;      // resolved process name - kept after process exits
        // PID 复用防护（2026-11-06）：进程身份 = PID + 创建时间。
        // owner_ct = 当前主人的进程创建时间（FILETIME 转 ULONGLONG，0=未知，
        // 首次核对时记录）。GetStats 周期比对：不一致 = PID 已换主，条目重置。
        ULONGLONG owner_ct = 0;
        ULONGLONG ct_check_tick = 0;  // 上次 CreationTime 核对时间（节流用）
    };

    void ConsumerLoop();
    // One layer-start attempt. consumer valid + own=true: we started and
    // own the session (Stop() must ControlTrace-stop it). All invalid:
    // caller falls to the next layer.
    struct SessionResult {
        TRACEHANDLE consumer;   // OpenTraceW handle (INVALID... on failure)
        bool own;               // we created the session
        TRACEHANDLE session;    // StartTraceW handle when own
        bool system_logger;     // true = L1 自建会话 PnmNetTrace；false = L2 NT Kernel Logger
    };
    SessionResult TryStartSession(bool system_logger);
    static void WINAPI Callback(PEVENT_RECORD rec);
    static EtwCapture* s_self;
    void OnEvent(PEVENT_RECORD rec);
    ShapeInfo& ResolveShape(PEVENT_RECORD rec, const ShapeKey& key);
    std::wstring ProcName(DWORD pid);
    std::wstring ProcPath(DWORD pid);

    std::atomic<bool> m_running{false};
    std::atomic<bool> m_stop{false};
    // Stop() 一次性标志（review C1）：「退出前先停」超时放行后，工作线程可能
    // 还卡在 StopCore 的 ControlTraceW/join 里，DllMain 退出分支/析构会再次调
    // Stop()——两个线程对同一个 std::thread 并发 join/detach 是数据竞争。
    // 后进来者直接返回；绝不能等待（退出分支在 DllMain 里持 loader lock，先到
    // 者的收尾线程退出时也要拿 loader lock，等待即死锁）。
    std::atomic<bool> m_stopping{false};
    std::atomic<ULONGLONG> m_last_event_tick{0};   // set on every kept event
    std::thread m_thread;
    // 手动复位事件。ConsumerLoop 的重试等待等的是它而不是 Sleep：Stop() 置位就能立即唤醒，
    // 否则会话没起来时（消费线程停在 5 秒重试里）停会话要干等最长 5 秒。
    HANDLE m_wake = nullptr;
    void WaitRetry(DWORD ms);

    // diagnostics counters (guarded by m_mutex)
    uint64_t m_ev_total = 0;       // all events reaching OnEvent with data
    uint64_t m_ev_net = 0;         // classified send/recv with valid offsets
    uint64_t m_ev_filt_addr = 0;   // skipped by virtual-IP blacklist
    uint64_t m_ev_kept = 0;        // actually counted
    ULONGLONG m_last_log_tick = 0;
    ULONGLONG m_last_shape_tick = 0;
    // guards m_conn_state / m_error (consumer thread writes,
    // TM + timer threads read via EtwPopupStatus/BuildTooltip)
    mutable std::mutex m_state_mutex;
    wchar_t m_conn_state[64] = L"init";   // attaching/attached/self/failed
    std::set<uint32_t> m_samp_kept;  // IPv4 local addrs of kept events (since last log)
    std::set<uint32_t> m_samp_filt;  // IPv4 local addrs of filtered events
    // protocol split (diagnostics; guard by m_mutex)
    uint64_t m_tcp_send_ev = 0, m_tcp_send_b = 0;
    uint64_t m_tcp_recv_ev = 0, m_tcp_recv_b = 0;
    uint64_t m_udp_send_ev = 0, m_udp_send_b = 0;
    uint64_t m_udp_recv_ev = 0, m_udp_recv_b = 0;

    // current consumer state (for Stop() unblock)
    std::atomic<TRACEHANDLE> m_cur_consumer{INVALID_PROCESSTRACE_HANDLE};
    std::atomic<bool> m_own_session{false};
    TRACEHANDLE m_own_session_handle = 0;
    std::atomic<bool> m_own_syslogger{false};   // 当前自建会话是哪一层（退出路径要区分）

    std::mutex m_mutex;                       // protects m_cum + shape cache
    std::map<ShapeKey, ShapeInfo> m_shapes;
    std::map<DWORD, Cum> m_cum;
    // m_cum size cap: evict stalest-idle entries down to kCumLow once kCumMax
    // is exceeded (never the pid of the event triggering the eviction).
    static const size_t kCumMax = 4096;
    static const size_t kCumLow = 3500;
    // PID 复用核对参数（两路线一致）：活跃窗 60s（死条目不占核对名额）、
    // 核对节流 10s、每轮核对上限 32 条（放锁段执行，防大批量卡顿）。
    static const ULONGLONG kCtActiveWindowMs = 60000;
    static const ULONGLONG kCtCheckIntervalMs = 10000;
    static const size_t kCtCheckBatch = 32;

    // ---- issue #23：ETW 会话丢事件可观测性 + 持锁时长诊断 ----
    std::atomic<uint32_t> m_events_lost{0};        // 会话累计 EventsLost（QueryEventsLost 写）
    std::atomic<bool> m_lost_query_ok{false};      // 最近一次 QUERY 是否成功
    std::atomic<ULONGLONG> m_lost_grow_tick{0};    // 最近一次 EventsLost 增长的时刻
    ULONGLONG m_lost_query_tick = 0;               // 节流（GetStats 线程）
    uint32_t m_lost_at_last_log = 0;               // 上一条状态行时的累计值（m_mutex）
    ULONG m_etw_buffers = 0, m_etw_free_buffers = 0;   // NumberOfBuffers / FreeBuffers（GetStats 线程）
    uint64_t m_gs_hold_us_max = 0;                 // 自上一条状态行以来，GetStats 持锁段最长耗时（m_mutex）
    std::vector<std::wstring> m_periodic_lines;    // LogPeriodicLocked 的格式化结果，放锁后写文件（m_mutex）

    // ---- issue #23 后续：调试日志 perf 行 / ENV 行 ----
    // 回调计时：只在调试日志开着时才取 QPC（每事件 3 次，约 3%；日志关着零成本）。
    // 只由消费线程在 m_mutex 内写、统计线程在 LogPerfLocked（持锁）读清零。
    // 样本 = 计入 m_ev_total 的网络事件；进程启动事件单独计 m_ps_*。
    uint64_t m_t_n = 0;                              // 计时样本数
    uint64_t m_lat_sum_us = 0, m_lat_max_us = 0;     // 事件时间戳（内核写入，QPC）→ 回调入口
    uint64_t m_lat_n = 0;                            // 时间戳有效的样本数（TimeStamp<=0 的不计）
    uint64_t m_wait_sum_us = 0, m_wait_max_us = 0;   // 回调入口 → 拿到 m_mutex
    uint64_t m_cb_sum_us = 0, m_cb_max_us = 0;       // 回调入口 → 离开（含 wait）
    // 进程启动事件（OnEvent 开头的 0x3D6FA8D0 分支，在 m_mutex 之外）：次数 / 累计耗时
    std::atomic<uint64_t> m_ps_n{ 0 }, m_ps_sum_us{ 0 };
    uint64_t m_ev_v6 = 0;                            // IPv6 网络事件数（m_ev_net 口径）
    // GetStats 调用间隔（= 刷新节拍的实际间隔）。统计线程自写自读。
    ULONGLONG m_last_gs_tick = 0;
    ULONGLONG m_tick_min_ms = 0, m_tick_max_ms = 0;
    uint32_t m_tick_n = 0;
    // 物理网卡字节（算 ETW 覆盖率）。候选接口索引由 RefreshIfaceIpsLocked 记录（名字不含
    // 虚拟关键字、非 loopback；含 Hyper-V vEthernet 这类软件交换机），SampleNicBytes 放锁
    // 逐个 GetIfEntry2，只累加 HardwareInterface=1 的，避免 vEthernet 与物理网卡重复计数。
    std::vector<ULONG> m_nic_cand;                   // 候选接口索引（m_mutex）
    std::map<ULONG, std::pair<uint64_t, uint64_t>> m_nic_acc;   // 硬件接口 → (InOctets, OutOctets) 累计值
    bool m_nic_ok = false;                           // 最近一次采样是否拿到硬件接口
    uint64_t m_nic_rx_b = 0, m_nic_tx_b = 0;         // 最新累计（硬件接口求和）
    uint64_t m_nic_mark_rx = 0, m_nic_mark_tx = 0;   // 上一条 perf 行时的累计
    ULONGLONG m_nic_mark_tick = 0;
    // ENV 行：会话层 / 连接状态变化时重建并再输出一次（统计线程独占访问）
    std::wstring m_env_line, m_env_key;
    bool m_env_logged = false;
    void SampleNicBytes();                           // 放锁；GetStats 每拍一次
    void BuildEnvLine(const std::wstring& key);      // 放锁；含一次进程快照计时（毫秒级）
    void LogPerfLocked();                            // 持锁；格式化 perf 行到 m_periodic_lines
    static std::wstring s_build_ver;
    static std::wstring s_ndis_status;   // ENV 行 ndis= 字段（s_build_mutex）
    static std::atomic<bool> s_env_dirty; // ndis 状态变过，ENV 行要重出
    static int s_build_tick_ms;
    static std::mutex s_build_mutex;

    // Adapter unicast IPs, split physical vs virtual (TUN/TAP/VPN...) by name.
    // Blacklist semantics: only events whose LOCAL address belongs to a virtual
    // adapter are skipped (dedup against the physical-side copy of the same
    // bytes). Unknown addresses are ALWAYS kept - no false positives.
    struct IfaceIps {
        std::vector<uint32_t> v4;                 // network byte order (memcmp-able)
        std::vector<std::vector<uint8_t>> v6;     // 16 bytes each
        std::vector<std::pair<uint32_t, uint8_t>> subnets_v4;  // (network addr, prefix) - virtual adapters only
        ULONGLONG refreshed = 0;
    };
    IfaceIps m_phys;  // guarded by m_mutex
    IfaceIps m_virt;
    void RefreshIfaceIpsLocked();
    bool SkipByLocalAddr(const BYTE* ud, USHORT ulen, const ShapeInfo& si);

    // diagnostics: shapes whose kept local addr looks like a remote/public IP
    struct WeirdShape {
        uint32_t p1; uint16_t task; uint8_t opcode; uint16_t id; uint8_t version;
        int dir; DWORD pid; uint32_t addr;   // addr network byte order
        bool operator<(const WeirdShape& o) const {
            if (p1 != o.p1) return p1 < o.p1;
            if (task != o.task) return task < o.task;
            if (opcode != o.opcode) return opcode < o.opcode;
            if (id != o.id) return id < o.id;
            if (version != o.version) return version < o.version;
            return false;
        }
    };
    std::set<WeirdShape> m_samp_weird;

    // PID 换主时重置累计条目（caller 持 m_mutex）。new_path 非空时顺带刷新
    // 名字/路径缓存（权威值来自核对句柄）。src 仅用于日志（procstart/periodic）。
    void ResetCumLocked(DWORD pid, ULONGLONG new_ct, const wchar_t* src, const std::wstring& new_path);
    void LogLine(const wchar_t* fmt, ...);
    void WriteLogBody(const wchar_t* body, size_t len);
    void LogPeriodicLocked();
    // 读当前自建会话的 EventsLost / NumberOfBuffers（放锁调用，5 秒节流；查询失败置
    // m_lost_query_ok=false）。有增量时置 m_lost_grow_tick 并（调试日志开着时）记一行。
    void QueryEventsLost();

    // Best-effort: find which process(es) hold ETW session/consumer handles
    std::wstring FindSessionOwners();

    std::mutex m_name_mutex;
    std::map<DWORD, std::wstring> m_name_cache;
    std::map<DWORD, std::wstring> m_path_cache;
    // Failed name lookups ("<pid>") are re-tried with backoff: a dead
    // process can never resolve, and retrying it every refresh tick would
    // burn a full Toolhelp snapshot per dead pid per tick. 30s cooldown
    // keeps the cost negligible while still catching late-resolvable ones.
    std::map<DWORD, ULONGLONG> m_name_retry_ts;

    wchar_t m_error[256] = L"";
    void SetError(const wchar_t* fmt, ...);
    void SetConnState(const wchar_t* s);   // locked write (consumer thread)
};
