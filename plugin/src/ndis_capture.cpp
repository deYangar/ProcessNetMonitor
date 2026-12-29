#include "ndis_capture.h"
#include "etw_capture.h"     // EtwCapture::DebugLogs()（日志总开关）
#include "utils.h"           // PnmAppendEtwLog / PNM_GetOSBuild / g_pnm_exit_threads_dead
#include "i18n.h"
#include <evntrace.h>
#include <evntcons.h>
#include <tdh.h>
#include <evntprov.h>
#include <map>
#include <algorithm>
#include <cstdarg>
#include <cwchar>
#include <tlhelp32.h>

// ============================================================
// 常量
// ============================================================
static const wchar_t kSessionName[] = L"PnmNdisCapture";
static const GUID kSessionGuid = { 0x5B2F7C41, 0x9A3D, 0x4E77, { 0xB1, 0x25, 0x6C, 0xE8, 0x3A, 0x92, 0x4D, 0x57 } };
// Microsoft-Windows-NDIS-PacketCapture（logman query providers 查到的真实 GUID；
// 常被引用的 {EDD08927-…} enable 成功但 0 事件）
static const GUID kProviderGuid = { 0x2ED6006E, 0x4729, 0x4609, { 0xB4, 0x23, 0x3E, 0xE7, 0xBC, 0xD6, 0x78, 0xEF } };
// MatchAny 必须含方向位，否则 provider 不激活、一个事件都不出（2026-12-29 二分实测）：
// ut:SendPath=0x100000000 / ut:ReceivePath=0x200000000。上下行都要 → 两位都开。
// Rx 路径必带等量 id=1002 元数据事件（关键字滤不掉），回调里按 id 丢。
static const ULONGLONG kKeywordBoth = 0x0000000300000000ULL;
static const UCHAR kLevel = 5;

// 支路关闭原因码（DisableReason）：Win32 错误码之外的自定义区间
static const ULONG kReasonDisabled = 0xE0000001;   // 设置里关了
static const ULONG kReasonOs       = 0xE0000002;   // Win10 之前：provider 行为未验证，默认关
static const ULONG kReasonApi      = 0xE0000003;   // EnableTraceEx2 取不到
static const ULONG kReasonSilent   = 0xE0000004;   // provider 连续 10 个窗口不出事件

static LONGLONG s_qpc_freq = 1;        // QueryPerformanceFrequency，Start 时取一次

// 常开模式的速率窗口（毫秒）：1 秒，与 TM 本体的监控跨度一致
static const DWORD kContWindowMs = 1000;
// ETW 会话缓冲区（256 KB 一块）：Min = 起步常驻，Max = 丢事件前可增长到的上限
static const ULONG kBufMin = 32;
static const ULONG kBufMax = 256;

typedef ULONG (WINAPI *PFN_EnableTraceEx2)(TRACEHANDLE, LPCGUID, ULONG, UCHAR, ULONGLONG, ULONGLONG, ULONG,
                                            PENABLE_TRACE_PARAMETERS);
// 禁用 provider 没有独立函数：就是 EnableTraceEx2 传 EVENT_CONTROL_CODE_DISABLE_PROVIDER（advapi32 导出表里
// 只有 EnableTrace / EnableTraceEx / EnableTraceEx2，2026-12-29 实测 DisableTrace / DisableTraceEx2 都取不到）

NdisCapture* NdisCapture::s_self = nullptr;
std::atomic<bool> NdisCapture::s_enabled{ true };
std::atomic<int> NdisCapture::s_period_ms{ 2000 };
std::atomic<int> NdisCapture::s_window_ms{ 200 };
std::atomic<bool> NdisCapture::s_continuous{ false };
std::atomic<bool> NdisCapture::s_auto{ true };
std::atomic<bool> NdisCapture::s_id_filter{ true };

// 默认常开：window_ms >= period_ms 即常开（速率按 1 秒窗口算，与 TM 口径一致）。采样模式
// （window < period）只省用户态解析、不省内核 ETW 开销，实测 CPU 0.85% vs 常开 0.77%，还带来
// ±40% 抖动和 Tx 样本不足导致的伪条目，仅作调试选项保留。
void NdisCapture::SetConfig(bool enabled, int period_ms, int window_ms, bool continuous) {
    s_enabled.store(enabled);
    if (period_ms >= 500 && period_ms <= 60000) s_period_ms.store(period_ms);
    const int period = s_period_ms.load();
    if (window_ms >= 50 && window_ms <= period) s_window_ms.store(window_ms);
    s_continuous.store(continuous || s_window_ms.load() >= period);
}

// ============================================================
// 设备类型名（纯函数 NdisClassifyFrame / NdisPseudoPid / NdisMacKey 在 ndis_frame.cpp）
// ============================================================
const wchar_t* NdisDeviceTypeName(const uint8_t* mac, bool host_mac) {
    if (!mac) return TR(L"桥接设备");
    // 无线桥接下 VMware 做二层改写，虚拟机帧的设备侧地址全是宿主 MAC，OUI 查不到——直接按场景命名
    if (host_mac) return TR(L"虚拟机 (无线桥接)");
    struct Oui { uint8_t b0, b1, b2; const wchar_t* name; };
    static const Oui table[] = {
        { 0x00, 0x0C, 0x29, L"虚拟机 (VMware)" }, { 0x00, 0x50, 0x56, L"虚拟机 (VMware)" },
        { 0x00, 0x15, 0x5D, L"虚拟机 (Hyper-V)" }, { 0x0A, 0x00, 0x27, L"虚拟机 (VirtualBox)" },
        { 0x52, 0x54, 0x00, L"虚拟机 (QEMU/KVM)" }, { 0x00, 0x1C, 0x42, L"虚拟机 (Parallels)" },
        { 0x00, 0x16, 0x3E, L"虚拟机 (Xen)" },
    };
    for (const auto& o : table)
        if (mac[0] == o.b0 && mac[1] == o.b1 && mac[2] == o.b2) return TR(o.name);
    return TR(L"桥接设备");
}

// ============================================================
// 日志（与 EtwCapture 同一文件 etw_capture.log，同一开关）
// ============================================================
void NdisCapture::LogLine(const wchar_t* fmt, ...) {
    if (!EtwCapture::DebugLogs()) return;
    wchar_t buf[1024];
    SYSTEMTIME st; GetLocalTime(&st);
    int n = _snwprintf_s(buf, 1024, _TRUNCATE, L"[%02u:%02u:%02u] ", st.wHour, st.wMinute, st.wSecond);
    if (n < 0) n = 0;
    if (n < 1024) {
        va_list ap; va_start(ap, fmt);
        _vsnwprintf_s(buf + n, 1024 - n, _TRUNCATE, fmt, ap);
        va_end(ap);
    }
    size_t body_len = wcsnlen_s(buf, 1024);
    if (body_len < 1023) _snwprintf_s(buf + body_len, (int)(1024 - body_len), _TRUNCATE, L"\n");
    PnmAppendEtwLog(buf, wcsnlen_s(buf, 1024));
}

// ============================================================
// 生命周期
// ============================================================
NdisCapture::~NdisCapture() { Stop(); }

// 公开入口：自动模式只起控制线程（采集由它按需开），常开模式直接起采集
bool NdisCapture::Start() {
    if (s_auto.load()) { StartAuto(); return true; }
    return StartCapture();
}

void NdisCapture::StartAuto() {
    if (m_auto.joinable()) return;
    m_auto_quit = false;
    RefreshNetInfo();                 // 控制线程自己维护地址 / 接口表（采集没开时窗口线程不存在）
    try { m_auto = std::thread([this] { AutoLoop(); }); }
    catch (...) { m_reason.store(kReasonApi); }
}

void NdisCapture::StopAuto() {
    m_auto_quit = true;
    if (g_pnm_exit_threads_dead) { if (m_auto.joinable()) m_auto.detach(); return; }
    if (m_auto.joinable()) {
        try { m_auto.join(); } catch (...) { m_auto.detach(); }
    }
}

bool NdisCapture::StartCapture() {
    if (m_running) return true;
    if (!s_enabled.load()) { m_reason.store(kReasonDisabled); return false; }
    DWORD build = 0;
    if (!PNM_GetOSBuild(build) || build < 10240) { m_reason.store(kReasonOs); return false; }
    // 动态取（Win7 兼容铁律：不新增静态导入）。用 LoadLibrary 而不是 GetModuleHandle：进程里
    // 不一定已经加载了 advapi32（StartTraceW 等经 API set 可能解析到 sechost），harness 实测
    // GetModuleHandle 为空。
    HMODULE adv = LoadLibraryW(L"advapi32.dll");
    auto enable = adv ? (PFN_EnableTraceEx2)GetProcAddress(adv, "EnableTraceEx2") : nullptr;
    if (!enable) { m_reason.store(kReasonApi); return false; }

    s_self = this;
    m_stop = false;
    m_reason.store(0);
    LARGE_INTEGER qf; QueryPerformanceFrequency(&qf); s_qpc_freq = qf.QuadPart ? qf.QuadPart : 1;
    m_ev_total.store(0); m_ev_kept.store(0); m_ev_other.store(0); m_host_tx.store(0); m_host_rx.store(0);
    m_cb_all.store(0); m_win_other = 0;
    for (auto& d : m_devs) d.used.store(false, std::memory_order_relaxed);   // 重开：设备表从零开始
    m_win_start = 0; m_win_end = 0; m_seen_events = false;
    m_drop_if.store(0); m_drop_mc.store(0); m_drop_parse.store(0);
    for (auto& l : m_lay) l.store(0);
    m_off_ifidx = m_off_size = m_off_frag = -1;
    m_win_seq.store(0); m_win_invalid.store(0); m_silent_windows.store(0); m_ev_at_win.store(0);
    m_consumed_win = 0; m_last_lost = 0; m_last_log_tick = 0;
    if (m_wake) CloseHandle(m_wake);
    m_wake = CreateEventW(nullptr, TRUE, FALSE, nullptr);    // 手动复位；失败则等待退回 Sleep

    // 缓冲区要留出会话名的位置：裸 sizeof 在真机上得 ERROR_MORE_DATA(234)（EtwCapture 同款坑）
    BYTE sbuf[sizeof(EVENT_TRACE_PROPERTIES) + 64 * sizeof(wchar_t)] = {};
    auto* sp = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(sbuf);
    sp->Wnode.BufferSize = sizeof(sbuf);
    ControlTraceW(0, kSessionName, sp, EVENT_TRACE_CONTROL_STOP);   // 上次没停干净的残留

    const DWORD nameBytes = (DWORD)((wcslen(kSessionName) + 1) * sizeof(wchar_t));
    std::vector<BYTE> buf(sizeof(EVENT_TRACE_PROPERTIES) + nameBytes, 0);
    auto* props = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(buf.data());
    props->Wnode.BufferSize = (ULONG)buf.size();
    props->Wnode.ClientContext = 1;                 // QPC
    props->Wnode.Guid = kSessionGuid;
    // 缓冲：按需增长（Min 8 MB 起，Max 64 MB）。原先 Min 直接给 32 MB：实时会话的缓冲区是内核
    // 非分页内存，常开 = 每台机器常驻 32 MB。12 MB/s + 8 MB/s 实测 EventsLost=0（见 ndis 行 nb=）
    props->BufferSize = 256; props->MinimumBuffers = kBufMin; props->MaximumBuffers = kBufMax;
    props->FlushTimer = 1;                          // 100 ms
    props->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    props->EnableFlags = 0;
    TRACEHANDLE session = 0;
    ULONG rc = StartTraceW(&session, kSessionName, props);
    if (rc != ERROR_SUCCESS) {
        // 5 = ERROR_ACCESS_DENIED（非管理员，2026-12-29 实测）
        m_reason.store(rc);
        if (m_wake) { CloseHandle(m_wake); m_wake = nullptr; }
        return false;
    }
    m_session = session;
    try {
        m_consumer = std::thread([this] { ConsumerLoop(); });
        m_window = std::thread([this] { WindowLoop(); });
    } catch (...) {
        m_stop = true;
        ControlTraceW(m_session, nullptr, sp, EVENT_TRACE_CONTROL_STOP);
        m_reason.store(kReasonApi);
        if (m_wake) { CloseHandle(m_wake); m_wake = nullptr; }
        return false;
    }
    m_running = true;
    LogLine(L"ndis start mode=%ls period=%d window=%d kw=%016llx bufsz=%d min=%d max=%d",
            s_continuous.load() ? L"continuous" : L"sampling", s_period_ms.load(), s_window_ms.load(),
            kKeywordBoth, 256, (int)kBufMin, (int)kBufMax);
    return true;
}

void NdisCapture::Stop() {
    StopAuto();
    // 串行化同 EtwCapture::Stop（review C1）：后进来者直接返回，绝不等待
    bool expected = false;
    if (!m_stopping.compare_exchange_strong(expected, true)) return;
    StopCore();
    m_stopping = false;
}

void NdisCapture::StopCore() {
    if (g_pnm_exit_threads_dead) {
        // 进程退出（Win8+）：一个会话都不停，理由见 EtwCapture::StopCore；自建会话下次
        // Start 按残留会话停掉重起。
        m_stop = true;
        if (m_window.joinable()) m_window.detach();
        if (m_consumer.joinable()) m_consumer.detach();
        m_running = false;
        return;
    }
    if (!m_running && !m_window.joinable() && !m_consumer.joinable()) return;
    m_stop = true;
    if (m_wake) SetEvent(m_wake);
    // 窗口线程退出前会关掉 provider
    if (m_window.joinable()) {
        try { m_window.join(); } catch (...) { m_window.detach(); }
    }
    BYTE sbuf[sizeof(EVENT_TRACE_PROPERTIES) + 64 * sizeof(wchar_t)] = {};
    auto* sp = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(sbuf);
    sp->Wnode.BufferSize = sizeof(sbuf);
    if (m_session) ControlTraceW(m_session, nullptr, sp, EVENT_TRACE_CONTROL_STOP);
    if (m_consumer.joinable()) {
        try { m_consumer.join(); } catch (...) { m_consumer.detach(); }
    }
    TRACEHANDLE h = m_consumer_handle.exchange(INVALID_PROCESSTRACE_HANDLE);
    if (h != INVALID_PROCESSTRACE_HANDLE) CloseTrace(h);
    m_session = 0;
    m_running = false;
    if (m_wake) { CloseHandle(m_wake); m_wake = nullptr; }
    {
        std::lock_guard<std::mutex> lk(m_net_mutex);
        for (auto* p : m_net_retired) delete p;
        m_net_retired.clear();
        m_net_retired_tick.clear();
    }
}

void NdisCapture::ConsumerLoop() {
    EVENT_TRACE_LOGFILEW lf;
    memset(&lf, 0, sizeof(lf));
    lf.LoggerName = const_cast<LPWSTR>(kSessionName);
    // 原始 QPC 时间戳：采样门控按事件自带的时间戳判归属，不能让 ProcessTrace 换算成系统时间
    lf.ProcessTraceMode = EVENT_TRACE_REAL_TIME_MODE | PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    lf.EventRecordCallback = &Callback;
    TRACEHANDLE h = OpenTraceW(&lf);
    if (h == INVALID_PROCESSTRACE_HANDLE) {
        m_reason.store(::GetLastError());
        LogLine(L"ndis OpenTrace failed %lu", m_reason.load());
        m_stop = true;
        if (m_wake) SetEvent(m_wake);
        return;
    }
    m_consumer_handle = h;
    ULONG prc = ProcessTrace(&h, 1, nullptr, nullptr);    // 会话 STOP 后返回
    LogLine(L"ndis consumer exit rc=%lu", prc);
}

// 窗口线程：provider 只 Enable 一次、常开；采样模式靠 m_window_open 门控回调（关窗期间回调
// 做一次原子读就返回）。为什么不用 Enable/Disable 开关窗：NDIS provider 从 Enable 到真正出
// 事件有约 2 秒激活延迟（探针与 harness 时间线一致：t=1 ev=0、t=2 ev=0、t=3 才有），200 ms
// 的窗口每次都在激活前被关掉，14 秒只采到 98 个事件（2026-12-29 harness 实测）；常开同场景
// 201,735 个。代价是内核侧写 ETW 事件的开销省不掉，只剩解析开销。
void NdisCapture::WindowLoop() {
    HMODULE adv = LoadLibraryW(L"advapi32.dll");
    auto enable = adv ? (PFN_EnableTraceEx2)GetProcAddress(adv, "EnableTraceEx2") : nullptr;
    if (!enable) { m_reason.store(kReasonApi); m_stop = true; return; }
    RefreshNetInfo();     // 首个窗口前地址集合必须就位
    ULONG er;
    if (s_id_filter.load()) {
        // 只要 1001（包数据）。1002 是每个接收包伴随的元数据事件，回调里本来就是开头就丢，但
        // 内核照样生成、照样走一遍投递；在 provider 侧按事件 ID 过滤掉，接收路径的回调直接减半。
        // FilterIn 必须显式 TRUE：默认 0 是「排除」语义，h40 实测反过来把 1001 全滤没了
        EVENT_FILTER_EVENT_ID ids = {};
        ids.FilterIn = TRUE; ids.Count = 1; ids.Events[0] = 1001;
        EVENT_FILTER_DESCRIPTOR fd = {};
        fd.Ptr = (ULONGLONG)&ids; fd.Size = sizeof(ids); fd.Type = EVENT_FILTER_TYPE_EVENT_ID;
        ENABLE_TRACE_PARAMETERS ep = {};
        ep.Version = ENABLE_TRACE_PARAMETERS_VERSION;
        ep.EnableFilterDesc = &fd; ep.FilterDescCount = 1;
        er = enable(m_session, &kProviderGuid, EVENT_CONTROL_CODE_ENABLE_PROVIDER, kLevel, kKeywordBoth, 0, 0, &ep);
        if (er != ERROR_SUCCESS) {
            // 过滤器不被接受就退回不过滤（功能不变，只是 1002 白跑）
            LogLine(L"ndis id-filter rejected %lu, enabling without filter", er);
            er = enable(m_session, &kProviderGuid, EVENT_CONTROL_CODE_ENABLE_PROVIDER, kLevel, kKeywordBoth, 0, 0, nullptr);
        }
    } else {
        er = enable(m_session, &kProviderGuid, EVENT_CONTROL_CODE_ENABLE_PROVIDER, kLevel, kKeywordBoth, 0, 0, nullptr);
    }
    if (er != ERROR_SUCCESS) { m_reason.store(er); m_stop = true; LogLine(L"ndis enable failed %lu", er); return; }
    // 激活延迟：provider 要 ~2 秒才开始出事件，silent 判定从这之后起算
    if (WaitForSingleObject(m_wake, 2500) == WAIT_OBJECT_0) { enable(m_session, &kProviderGuid, EVENT_CONTROL_CODE_DISABLE_PROVIDER, 0, 0, 0, 0, nullptr); return; }
    m_ev_at_win = m_ev_total.load(std::memory_order_relaxed);
    while (!m_stop.load()) {
        if (GetTickCount64() - m_net_refresh_tick > 10000) RefreshNetInfo();
        const bool cont = s_continuous.load();
        const ULONGLONG t0 = GetTickCount64();
        LARGE_INTEGER q0;
        QueryPerformanceCounter(&q0);
        const DWORD tau = (DWORD)(cont ? kContWindowMs : s_window_ms.load());
        if (cont) {
            // 常开：全通过。事件 flush 到消费者有 ≤1 s 延迟，按时间戳卡 [start,end) 会把上一窗尾段的全拒掉
            // （h16 实测 kept=0）；每秒结算一次拿到的是最近 flush 到达的字节，累计精确、速率只滞后 ≤1 s
            m_win_start.store(0, std::memory_order_release);
            m_win_end.store(UINT64_MAX, std::memory_order_release);
        } else {
            m_win_start.store(q0.QuadPart, std::memory_order_release);
            m_win_end.store(q0.QuadPart + s_qpc_freq * tau / 1000, std::memory_order_release);
        }
        if (WaitForSingleObject(m_wake, tau) == WAIT_OBJECT_0) break;
        // FlushTimer 单位是秒：窗口里的事件最迟 1 秒后才会 flush 到消费者，等够再结算，否则 *_win 还没加完
        if (!cont && WaitForSingleObject(m_wake, 1200) == WAIT_OBJECT_0) break;
        const ULONGLONG t1 = GetTickCount64();
        PublishWindow(tau, m_ev_total.load(std::memory_order_relaxed));
        // 常开：窗口首尾相接，不等；采样：等满一个周期（负数截断成巨大的 DWORD 会卡死，h15 实测）
        const LONGLONG rest_i = cont ? 0 : (LONGLONG)s_period_ms.load() - (LONGLONG)(t1 - t0);
        DWORD rest = rest_i > 0 ? (DWORD)rest_i : 0;
        if (rest > 0 && WaitForSingleObject(m_wake, rest) == WAIT_OBJECT_0) break;
    }
    m_win_end = 0;
    enable(m_session, &kProviderGuid, EVENT_CONTROL_CODE_DISABLE_PROVIDER, 0, 0, 0, 0, nullptr);
    LogLine(L"ndis window thread exit: stop=%d reason=%lu wins=%u", (int)m_stop.load(), (unsigned long)m_reason.load(), m_win_seq.load());
}

void NdisCapture::PublishWindow(DWORD win_ms, uint64_t ev_all) {
    uint64_t any = 0;
    size_t devs = 0;
    for (auto& d : m_devs) {
        if (!d.used.load(std::memory_order_relaxed)) continue;
        devs++;
        uint64_t tx = d.tx_win.exchange(0, std::memory_order_acq_rel);
        uint64_t rx = d.rx_win.exchange(0, std::memory_order_acq_rel);
        d.tx_last.store(tx, std::memory_order_release);
        d.rx_last.store(rx, std::memory_order_release);
        any += tx + rx;
    }
    m_win_ms = win_ms;
    // 给控制线程的窗口速率（关闭判据）：非本机字节
    m_win_other.store((uint64_t)(any / (win_ms > 0 ? win_ms / 1000.0 : 1.0)), std::memory_order_relaxed);
    uint32_t seq = m_win_seq.load(std::memory_order_relaxed) + 1;
    // 窗口内 EventsLost 增量 > 0 → 该窗作废（速率沿用上一有效窗，累计不加）
    uint32_t lost = QueryLost();
    if (lost > m_last_lost) {
        m_win_invalid.store(seq, std::memory_order_relaxed);
        LogLine(L"ndis win %u lost=%u (window discarded)", seq, lost - m_last_lost);
    }
    m_last_lost = lost;
    if (ev_all > 0) m_seen_events = true;
    else if (!m_seen_events && ++m_silent_windows >= kSilentWindows) {
        m_reason.store(kReasonSilent); m_stop = true;
        LogLine(L"ndis silent: provider emitted nothing in 40 s, giving up");
    }
    m_win_seq.store(seq, std::memory_order_release);
    ULONGLONG now = GetTickCount64();
    if (now - m_last_log_tick >= 5000) {
        m_last_log_tick = now;
        LogLine(L"ndis win=%u %ums ev=%llu cb=%llu kept=%llu host_tx=%llu host_rx=%llu other_pk=%llu devs=%zu lost=%u nb=%lu auto=%d nic=%.0f host=%.0f lay(11/eth/snap)=%u/%u/%u drop(if/mc/parse)=%llu/%llu/%llu",
                seq, win_ms, (unsigned long long)ev_all, (unsigned long long)m_cb_all.load(),
                (unsigned long long)m_ev_kept.load(),
                (unsigned long long)m_host_tx.load(), (unsigned long long)m_host_rx.load(),
                (unsigned long long)m_ev_other.load(), devs, lost, (unsigned long)m_nbuffers,
                m_auto_state.load(std::memory_order_relaxed), m_nic_rx_ps + m_nic_tx_ps,
                m_host_up.load(std::memory_order_relaxed) + m_host_down.load(std::memory_order_relaxed),
                m_lay[0].load(), m_lay[1].load(), m_lay[2].load(),
                (unsigned long long)m_drop_if.load(), (unsigned long long)m_drop_mc.load(), (unsigned long long)m_drop_parse.load());
    }
}

ULONG NdisCapture::QueryLost() {
    BYTE sbuf[sizeof(EVENT_TRACE_PROPERTIES) + 64 * sizeof(wchar_t)] = {};
    auto* sp = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(sbuf);
    sp->Wnode.BufferSize = sizeof(sbuf);
    if (ControlTraceW(0, kSessionName, sp, EVENT_TRACE_CONTROL_QUERY) != ERROR_SUCCESS) return m_last_lost;
    m_nbuffers = sp->NumberOfBuffers;
    return sp->EventsLost;
}

// 宿主单播地址（全部接口）+ 硬件接口索引。GetAdaptersAddresses 每 10 s 一次，旧版本延迟 60 s 释放
// （回调拿到的指针在这一次调用内一定有效）。
bool NdisCapture::RefreshNetInfo() {
    std::lock_guard<std::mutex> lk(m_net_mutex);      // 窗口线程（常开模式）与控制线程（自动模式）都可能调
    m_net_refresh_tick = GetTickCount64();
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 1 << 20;
    std::vector<BYTE> buf(size);
    auto* head = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, head, &size) != NO_ERROR) return false;
    NetInfo* ni = new NetInfo();
    for (auto* ad = head; ad; ad = ad->Next) {
        for (auto* ua = ad->FirstUnicastAddress; ua; ua = ua->Next) {
            auto* sa = ua->Address.lpSockaddr;
            if (!sa) continue;
            if (sa->sa_family == AF_INET) {
                uint32_t a; memcpy(&a, &reinterpret_cast<sockaddr_in*>(sa)->sin_addr, 4); ni->v4.push_back(a);
            } else if (sa->sa_family == AF_INET6) {
                auto* a6 = reinterpret_cast<uint8_t*>(&reinterpret_cast<sockaddr_in6*>(sa)->sin6_addr);
                ni->v6.insert(ni->v6.end(), a6, a6 + 16);
            }
        }
        if (ad->OperStatus != IfOperStatusUp) continue;
        MIB_IF_ROW2 row; memset(&row, 0, sizeof(row));
        row.InterfaceIndex = ad->IfIndex;
        if (GetIfEntry2(&row) != NOERROR) continue;
        if (!row.InterfaceAndOperStatusFlags.HardwareInterface) continue;
        if (ni->ifidx.size() < 16) {
            ni->ifidx.push_back(ad->IfIndex);
            if (ad->PhysicalAddressLength == 6)
                ni->macs.insert(ni->macs.end(), ad->PhysicalAddress, ad->PhysicalAddress + 6);
        }
    }
    std::sort(ni->v4.begin(), ni->v4.end());
    // 16 字节记录按字节序排序（与 SortedHas128 的 memcmp 二分同一序）
    if (!ni->v6.empty()) {
        auto* b = reinterpret_cast<std::array<uint8_t, 16>*>(ni->v6.data());
        std::sort(b, b + ni->v6.size() / 16);
    }
    NetInfo* old = m_net.exchange(ni, std::memory_order_acq_rel);
    if (old) {
        m_net_retired.push_back(old);
        m_net_retired_tick.push_back(GetTickCount64());
    }
    // 释放 60 s 前退版本的（retired 列表只有本线程访问）
    for (size_t i = 0; i < m_net_retired.size();) {
        if (GetTickCount64() - m_net_retired_tick[i] > 60000) {
            delete m_net_retired[i];
            m_net_retired.erase(m_net_retired.begin() + i);
            m_net_retired_tick.erase(m_net_retired_tick.begin() + i);
        } else i++;
    }
    return true;
}

// ============================================================
// 回调
// ============================================================
void WINAPI NdisCapture::Callback(PEVENT_RECORD rec) {
    NdisCapture* self = s_self;
    if (self) self->OnEvent(rec);
}

bool NdisCapture::ResolveOffsets(PEVENT_RECORD rec) {
    ULONG need = 0;
    if (TdhGetEventInformation(rec, 0, nullptr, nullptr, &need) != ERROR_INSUFFICIENT_BUFFER || !need) return false;
    std::vector<BYTE> buf(need);
    auto* info = reinterpret_cast<TRACE_EVENT_INFO*>(buf.data());
    if (TdhGetEventInformation(rec, 0, nullptr, info, &need) != ERROR_SUCCESS) return false;
    uint32_t o = 0;
    for (ULONG i = 0; i < info->TopLevelPropertyCount; i++) {
        auto& p = info->EventPropertyInfoArray[i];
        const wchar_t* nm = p.NameOffset ? reinterpret_cast<const wchar_t*>(buf.data() + p.NameOffset) : L"";
        std::wstring n(nm);
        for (auto& c : n) c = (wchar_t)towlower(c);
        if (n == L"miniportifindex") m_off_ifidx = (int)o;
        else if (n == L"fragmentsize") m_off_size = (int)o;
        else if (n == L"fragment" && p.nonStructType.InType == TDH_INTYPE_BINARY) m_off_frag = (int)o;
        switch (p.nonStructType.InType) {
            case TDH_INTYPE_UINT8: case TDH_INTYPE_INT8: case TDH_INTYPE_BOOLEAN: o += 1; break;
            case TDH_INTYPE_UINT16: case TDH_INTYPE_INT16: o += 2; break;
            case TDH_INTYPE_UINT32: case TDH_INTYPE_INT32: o += 4; break;
            case TDH_INTYPE_UINT64: case TDH_INTYPE_INT64: case TDH_INTYPE_POINTER: case TDH_INTYPE_SIZET: o += 8; break;
            default: break;     // 变长 binary 之后不会再有固定偏移属性（本事件里它是最后一个）
        }
    }
    if (m_off_ifidx < 0 || m_off_size < 0 || m_off_frag < 0) { m_off_frag = -1; return false; }
    return true;
}

NdisCapture::NdisCapture::Dev* NdisCapture::FindOrCreateDev(const uint8_t* key16) {
    Dev* free_slot = nullptr; Dev* stale = nullptr; uint32_t stale_seq = UINT32_MAX;
    for (auto& d : m_devs) {
        if (d.used.load(std::memory_order_relaxed)) {
            if (memcmp(d.key, key16, 16) == 0) return &d;
            uint32_t s = d.last_seen_win.load(std::memory_order_relaxed);
            if (s < stale_seq) { stale_seq = s; stale = &d; }
        } else if (!free_slot) free_slot = &d;
    }
    Dev* d = free_slot ? free_slot : stale;
    if (!d) return nullptr;
    if (d->used.load(std::memory_order_relaxed)) {   // 淘汰：清零
        d->tx_win = 0; d->rx_win = 0; d->tx_last = 0; d->rx_last = 0; d->pid = 0;
        d->cum_tx = 0; d->cum_rx = 0; d->ema_tx = 0; d->ema_rx = 0; d->idle_windows = 0;
        d->ip_kind.store(0, std::memory_order_relaxed);
    }
    memcpy(d->key, key16, 16);
    d->used.store(true, std::memory_order_relaxed);
    return d;
}

void NdisCapture::OnEvent(PEVENT_RECORD rec) {
    const auto& ed = rec->EventHeader.EventDescriptor;
    m_cb_all.fetch_add(1, std::memory_order_relaxed);
    if (ed.Id != 1001) return;                       // 1002 元数据 / 1014 MediaType 直接丢
    m_ev_total.fetch_add(1, std::memory_order_relaxed);      // 全量 1001 计数（silent 判定用，不受门控影响）
    // 采样门控按事件时间戳：不在 [win_start, win_end) 里就到此为止（两次原子读 + 一次比较，没有解析）。
    // 不能按回调到达时间判：实时会话 FlushTimer 单位是秒，事件最迟 1 秒后才送到消费者
    const uint64_t ts = rec->EventHeader.TimeStamp.QuadPart;
    if (ts < m_win_start.load(std::memory_order_acquire) || ts >= m_win_end.load(std::memory_order_acquire)) return;
    m_ev_kept.fetch_add(1, std::memory_order_relaxed);
    if (m_off_frag < 0 && !ResolveOffsets(rec)) return;
    const BYTE* ud = static_cast<const BYTE*>(rec->UserData);
    const USHORT ulen = rec->UserDataLength;
    if (!ud || ulen <= (USHORT)m_off_frag || ulen < (USHORT)(m_off_frag + 4)) return;
    uint32_t ifidx; memcpy(&ifidx, ud + m_off_ifidx, 4);
    NetInfo* net = m_net.load(std::memory_order_acquire);
    if (!net) return;
    bool hw = false;
    for (uint32_t i : net->ifidx) if (i == ifidx) { hw = true; break; }
    if (!hw) { m_drop_if.fetch_add(1, std::memory_order_relaxed); return; }
    uint32_t size; memcpy(&size, ud + m_off_size, 4);
    const uint8_t* frag = ud + m_off_frag;
    const uint32_t actual = (uint32_t)ulen - (uint32_t)m_off_frag;
    const uint32_t plen = size < actual ? size : actual;
    const bool tx = (ed.Keyword & 0x0000000100000000ULL) != 0;
    NdisFrame f;
    NdisVerdict v = NdisClassifyFrame(frag, plen, tx, f, net->v4.data(), (uint32_t)net->v4.size(),
                                      net->v6.data(), (uint32_t)(net->v6.size() / 16));
    if (v == NdisVerdict::Drop) { (f.has_ip ? m_drop_mc : m_drop_parse).fetch_add(1, std::memory_order_relaxed); return; }
    m_lay[f.layout >= 1 && f.layout <= 3 ? f.layout - 1 : 0].fetch_add(1, std::memory_order_relaxed);
    if (v == NdisVerdict::Host) { (tx ? m_host_tx : m_host_rx).fetch_add(size, std::memory_order_relaxed); return; }
    // 槽位键 = 设备侧二层地址：Tx 帧的 SA、Rx 帧的 DA。不按 IP 分槽：一台虚拟机有 IPv4 + 若干 IPv6
    // 地址，按 IP 分会裂成多条，且只收不发 / 内核代发（PID=0）的地址永远学不到 pid
    // （2026-12-29 实测：一台 VM 裂成 1 条 vmware-vmx + 4 条「桥接设备」）。
    const uint8_t* devmac = tx ? f.sa : f.da;
    if (!devmac) return;
    uint8_t key[16]; NdisMacKey(devmac, key);
    Dev* d = FindOrCreateDev(key);
    if (!d) return;
    (tx ? d->tx_win : d->rx_win).fetch_add(size, std::memory_order_relaxed);
    d->last_seen_win.store(m_win_seq.load(std::memory_order_relaxed), std::memory_order_relaxed);
    m_ev_other.fetch_add(1, std::memory_order_relaxed);
    // 记设备最近一次发包的源 IP（只给伪条目 tooltip 用），地址族变了才写一次；IPv4 优先
    if (tx && f.sip) {
        const uint8_t kind = f.ip6 ? 6 : 4;
        uint8_t cur = d->ip_kind.load(std::memory_order_relaxed);
        if (cur != kind && !(cur == 4 && kind == 6) &&
            d->ip_kind.compare_exchange_weak(cur, kind, std::memory_order_relaxed)) {
            d->ip_seq.fetch_add(1, std::memory_order_release);          // 奇数 = 写入中
            memcpy(d->last_ip, f.sip, f.ip6 ? 16 : 4);
            d->ip_seq.fetch_add(1, std::memory_order_release);
        }
    }
    // Tx 事件的 ProcessId = 发送方 VM 进程（2026-12-29 vmware-vmx.exe 实测）；每设备每秒最多校验一次
    DWORD pid = rec->EventHeader.ProcessId;
    if (tx && pid > 4 && d->pid.load(std::memory_order_relaxed) != pid) {
        ULONGLONG now = GetTickCount64();
        if (now - d->pid_chk.load(std::memory_order_relaxed) > 1000) {
            d->pid_chk.store(now, std::memory_order_relaxed);
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (h) { d->pid.store(pid, std::memory_order_relaxed); CloseHandle(h); }
        }
    }
}

// ============================================================
// 统计线程：GetStats
// ============================================================
std::vector<ProcTraffic> NdisCapture::GetStats() {
    std::vector<ProcTraffic> out;
    if (!m_running.load()) return out;
    NetInfo* net = m_net.load(std::memory_order_acquire);
    bool host_mac[kMaxDevs] = {};
    if (net) {
        const size_t n = net->macs.size() / 6;
        const uint8_t* macs = net->macs.data();
        for (size_t i = 0; i < kMaxDevs; i++) {
            if (!m_devs[i].used.load(std::memory_order_relaxed)) continue;
            for (size_t j = 0; j < n; j++)
                if (memcmp(macs + j * 6, m_devs[i].key, 6) == 0) { host_mac[i] = true; break; }
        }
    }
    uint32_t seq = m_win_seq.load(std::memory_order_acquire);
    if (seq != 0 && seq != m_consumed_win) {
        const bool bad = (m_win_invalid.load(std::memory_order_acquire) == seq);
        const double win_sec = m_win_ms > 0 ? m_win_ms / 1000.0 : 1.0;
        const double scale = s_continuous.load() ? 1.0 : (double)s_period_ms.load() / (double)(m_win_ms > 0 ? m_win_ms : 1);
        for (auto& d : m_devs) {
            if (!d.used.load(std::memory_order_acquire)) continue;
            uint64_t tx = d.tx_last.load(std::memory_order_acquire);
            uint64_t rx = d.rx_last.load(std::memory_order_acquire);
            if (!bad) {
                d.ema_tx = 0.5 * (tx / win_sec) + 0.5 * d.ema_tx;
                d.ema_rx = 0.5 * (rx / win_sec) + 0.5 * d.ema_rx;
                d.cum_tx += (uint64_t)(tx * scale);
                d.cum_rx += (uint64_t)(rx * scale);
                if (tx || rx) d.idle_windows = 0; else d.idle_windows++;
            }
        }
        m_consumed_win = seq;
    }
    for (size_t i = 0; i < kMaxDevs; i++) {
        auto& d = m_devs[i];
        if (!d.used.load(std::memory_order_acquire)) continue;
        if (d.idle_windows > kIdleWindowsMax) continue;
        DWORD pid = d.pid.load(std::memory_order_acquire);
        if (pid) {
            // 进程没了（VM 关机 / PID 复用）→ 回落伪条目
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (h) CloseHandle(h);
            else { d.pid.store(0, std::memory_order_release); pid = 0; }
        }
        ProcTraffic e;
        e.pid = pid ? pid : NdisPseudoPid(d.key);
        if (pid) {
            e.name = ProcName(pid);
            e.exe_path = ProcPath(pid);
        } else {
            e.name = NdisDeviceTypeName(d.key, host_mac[i]);
        }
        e.bytes_sent = d.cum_tx; e.bytes_recv = d.cum_rx;
        e.speed_up = d.ema_tx; e.speed_down = d.ema_rx;
        out.push_back(std::move(e));
    }
    return out;
}

std::wstring NdisCapture::PseudoIpText(DWORD pid) {
    if (!IsPseudoPid(pid)) return std::wstring();
    for (auto& d : m_devs) {
        if (!d.used.load(std::memory_order_acquire) || d.pid.load(std::memory_order_acquire) != 0) continue;
        if (NdisPseudoPid(d.key) != pid) continue;
        uint32_t s1 = d.ip_seq.load(std::memory_order_acquire);
        if ((s1 & 1) || s1 == 0) return std::wstring();
        const uint8_t kind = d.ip_kind.load(std::memory_order_relaxed);
        wchar_t buf[64] = L"";
        if (kind == 4) {
            IN_ADDR ia; memcpy(&ia, d.last_ip, 4);
            InetNtopW(AF_INET, &ia, buf, 64);
        } else {
            IN6_ADDR i6; memcpy(&i6, d.last_ip, 16);
            InetNtopW(AF_INET6, &i6, buf, 64);
        }
        if (d.ip_seq.load(std::memory_order_acquire) != s1) return std::wstring();
        return buf;
    }
    return std::wstring();
}

std::wstring NdisCapture::ProcName(DWORD pid) {
    std::lock_guard<std::mutex> lk(m_name_mutex);
    auto it = m_name_cache.find(pid);
    if (it != m_name_cache.end()) return it->second;
    std::wstring name;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) {
        wchar_t path[MAX_PATH]; DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, path, &n) && n > 0 && n < MAX_PATH) {
            const wchar_t* b = wcsrchr(path, L'\\');
            name = b ? b + 1 : path;
            std::wstring p(path);
            m_path_cache[pid] = p;
        }
        CloseHandle(h);
    }
    if (name.empty()) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe; pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe)) {
                do { if (pe.th32ProcessID == pid) { name = pe.szExeFile; break; } } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
    }
    if (name.empty()) name = L"<" + std::to_wstring(pid) + L">";
    if (name[0] != L'<') m_name_cache[pid] = name;
    return name;
}

std::wstring NdisCapture::ProcPath(DWORD pid) {
    std::lock_guard<std::mutex> lk(m_name_mutex);
    auto it = m_path_cache.find(pid);
    return it == m_path_cache.end() ? std::wstring() : it->second;
}

// ============================================================
// 自动模式：没有桥接流量就不开采集
// ============================================================
// 判据是对账，不是猜「有没有装虚拟机」：硬件网卡的字节 − 本机程序的字节 = 没有归属的字节。
// 桥接虚拟机 / 驱动转发的流量两端 IP 都不是本机，主采集一个字节都看不到，但对网卡来说是实打实
// 的收发，差值就是它。固有差（帧头 38 B/包、纯 ACK、重传）在正常下载时只有百分之几
// （perf 行 cover_rx 实测 0.97~1.07），所以两条阈值同时卡：差值 > 64 KB/s 且 > 12% 网卡总速，
// 连续 4 秒才开（主采集事件比网卡计数晚 1~2 s，起步瞬态要能跨过）。开着以后测得到精确值：连续 5 秒非本机字节 < 8 KB/s 就关，关完冷却 30 秒。
// 校准系数 r = 本机 payload ÷ 本机帧字节：小包流（游戏 / VoIP）帧头占比高，r 远小于 1，
// 不校准会把每台玩游戏的机器都判成「有桥接流量」。
static const double kAutoMinDiff   = 64.0 * 1024;   // B/s
static const double kAutoRatio     = 0.12;
static const int    kAutoHotMs     = 4000;
static const double kAutoCloseBps  = 8.0 * 1024;    // B/s
static const int    kAutoColdMs    = 5000;
static const int    kAutoCooldownMs = 30000;
static const double kAutoBigDiff    = 1.0 * 1024 * 1024;   // 冷却期内「这肯定是真流量」的差值门
static const double kAutoBigRatio   = 0.25;

void NdisCapture::ObserveHost(double up_bps, double down_bps) {
    m_host_up.store(up_bps < 0 ? 0 : up_bps, std::memory_order_relaxed);
    m_host_down.store(down_bps < 0 ? 0 : down_bps, std::memory_order_relaxed);
}

bool NdisCapture::NicBytes(uint64_t& rx, uint64_t& tx) {
    NetInfo* net = m_net.load(std::memory_order_acquire);
    if (!net || net->ifidx.empty()) return false;
    uint64_t r = 0, t = 0;
    for (uint32_t idx : net->ifidx) {
        MIB_IF_ROW2 row; memset(&row, 0, sizeof(row));
        row.InterfaceIndex = idx;
        if (GetIfEntry2(&row) != NOERROR) continue;
        r += row.InOctets; t += row.OutOctets;
    }
    rx = r; tx = t;
    return true;
}

void NdisCapture::AutoLoop() {
    int tick = 0;
    while (!m_auto_quit.load(std::memory_order_relaxed)) {
        Sleep(100);
        if (++tick % 5 != 0) continue;                           // 每 500 ms 对账一次
        if (GetTickCount64() - m_net_refresh_tick > 10000) RefreshNetInfo();
        uint64_t rx = 0, tx = 0;
        if (!NicBytes(rx, tx)) continue;
        const ULONGLONG now = GetTickCount64();
        if (m_nic_tick && now > m_nic_tick && rx >= m_nic_rx_b && tx >= m_nic_tx_b) {
            const double sec = (double)(now - m_nic_tick) / 1000.0;
            const double rr = (double)(rx - m_nic_rx_b) / sec, tr = (double)(tx - m_nic_tx_b) / sec;
            m_nic_rx_ps = 0.5 * rr + 0.5 * m_nic_rx_ps;
            m_nic_tx_ps = 0.5 * tr + 0.5 * m_nic_tx_ps;
        }
        m_nic_rx_b = rx; m_nic_tx_b = tx; m_nic_tick = now;

        const double nic = m_nic_rx_ps + m_nic_tx_ps;
        // 主采集的事件比网卡计数晚到 1~2 s，两边都做 EMA 再比，起步 / 收尾的瞬态才不会虚高
        const double host_now = m_host_up.load(std::memory_order_relaxed) + m_host_down.load(std::memory_order_relaxed);
        m_host_ema = 0.5 * host_now + 0.5 * m_host_ema;
        const double host_payload = m_host_ema;
        const double host_frames = host_payload / (m_cal_r > 0.05 ? m_cal_r : 0.05);
        const double diff = nic > host_frames ? nic - host_frames : 0;
        const bool hot = diff > kAutoMinDiff && diff > kAutoRatio * nic;

        switch (m_auto_state.load(std::memory_order_relaxed)) {
        case 0:   // idle
        case 1: { // arming
            if (hot) {
                m_hot_ms += 500;
                if (m_auto_state == 0) m_auto_state = 1;          // arming：差值超阈值，计时中
                if (m_hot_ms >= kAutoHotMs) {
                    if (StartCapture()) {
                        m_auto_state = 2; m_cold_ms = 0; m_saw_other = false; m_state_tick = now;
                        m_last_win_seq = m_win_seq.load(std::memory_order_relaxed);
                        m_host_integ = 0;
                        LogLine(L"ndis auto -> active: nic=%.0f host=%.0f diff=%.0f B/s r=%.3f", nic, host_payload, diff, m_cal_r);
                    } else {
                        // 起不来（非管理员 / 会话被占）：按冷却处理，30 s 后再试，不刷日志
                        m_auto_state = 3; m_state_tick = now; m_cooldown_ms = kAutoCooldownMs;
                        LogLine(L"ndis auto start failed reason=%lu, cooldown", (unsigned long)m_reason.load());
                    }
                    m_hot_ms = 0;
                }
            } else { m_hot_ms = 0; if (m_auto_state == 1) m_auto_state = 0; }
            break;
        }
        case 3:   // cooldown：刚关掉，不管差值多大都不开（2026-12-29 实测：漏了这条，宿主下载 30 s 误开 4 次）
            // 例外：差值很大（桥接流量本身在跑）就 2 秒解除——否则冷却窗口正好压在真流量上
            // （实测：VM 背景流量触发又关，30 s 冷却盖住随后的 VM 下载，29 s 才开）
            if (diff > kAutoBigDiff && diff > kAutoBigRatio * nic) {
                m_hot_ms += 500;
                if (m_hot_ms >= 2000) { m_auto_state = 0; m_hot_ms = 0; LogLine(L"ndis auto -> cooldown cut short: nic=%.0f host=%.0f diff=%.0f B/s", nic, host_payload, diff); }
            } else m_hot_ms = 0;
            if (m_auto_state == 3 && now - m_state_tick >= m_cooldown_ms) m_auto_state = 0;
            break;
        case 2: { // active
            m_host_integ += host_payload * 0.5;                   // 本机载荷的时间积分（校准用，抵消事件滞后）
            const uint32_t seq = m_win_seq.load(std::memory_order_acquire);
            if (seq != m_last_win_seq) {
                m_last_win_seq = seq;
                const double other = (double)m_win_other.load(std::memory_order_relaxed);
                // 头 4 秒是 provider 激活 + 首 flush，不做判据
                if (now - m_state_tick > 4000) {
                    if (other < kAutoCloseBps) m_cold_ms += 1000; else { m_cold_ms = 0; m_saw_other = true; }
                }
            }
            if (!m_running.load(std::memory_order_relaxed)) { m_auto_state = 0; break; }   // 支路自己关了（silent / 复选框）
            if (m_cold_ms >= kAutoColdMs) {
                // 校准：本机载荷积分 ÷ 本机帧字节累计（帧头、纯 ACK、非 socket 协议都在帧里）。
                // 开了却测不到非本机流量 = 差值全是这类开销，必须学会，否则关了又开。累计量对累计量，
                // 事件晚到 1~2 s 不影响；样本太少不学
                const uint64_t host_cum = m_host_tx.load(std::memory_order_relaxed) + m_host_rx.load(std::memory_order_relaxed);
                double r_inst = host_cum > 200 * 1024 && m_host_integ > 200 * 1024 ? m_host_integ / (double)host_cum : 0;
                double r_new = m_cal_r;
                if (r_inst > 0) {
                    if (r_inst < 0.2) r_inst = 0.2; if (r_inst > 2.0) r_inst = 2.0;
                    r_new = 0.5 * m_cal_r + 0.5 * r_inst;
                }
                StopCore();
                // 测到过非本机流量 = 真有桥接、只是此刻没流量：30 s 后可再开；一个字节都没测到 = 误触发，60 s
                m_auto_state = 3; m_state_tick = now; m_hot_ms = 0;
                m_cooldown_ms = m_saw_other ? kAutoCooldownMs : 2 * kAutoCooldownMs;
                LogLine(L"ndis auto -> cooldown: no non-host traffic for %d ms (r=%.3f -> %.3f nic=%.0f host=%.0f saw_other=%d)",
                        kAutoColdMs, m_cal_r, r_new, nic, host_payload, (int)m_saw_other);
                m_cal_r = r_new;
            }
            break;
        }
        default: m_auto_state = 0; break;
        }
    }
}
