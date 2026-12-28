// ============================================================
// Production ETW per-process network byte counter - etw_capture.h
// Proven on Win11 25H2 (build 26200) + mihomo TUN: classic
// kernel network events DO carry per-process byte sizes; parse
// via TDH schema for robustness.
// ============================================================
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include "etw_capture.h"
#include "utils.h"
#include "tooltip_popup.h"   // g_shutting_down（Callback 入口短路）
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>     // MIB_IF_ROW2 / GetIfEntry2（perf 行的网卡字节）
#include <tdh.h>
#include <evntprov.h>
#include <algorithm>
#include <cstdarg>
#include <cwchar>
#include <limits.h>
#include <share.h>
#include <set>
#include <tlhelp32.h>

#pragma comment(lib, "tdh.lib")

// ---- L1 session identity: private system logger (Win8+) ----
// Official requirements (learn.microsoft.com/.../configuring-and-starting-
// a-systemtraceprovider-session): custom LoggerName + EVENT_TRACE_SYSTEM_
// LOGGER_MODE + a fresh Wnode.Guid (must NOT be SystemTraceControlGuid).
// Win8+ multiplexes up to 8 system logger sessions (first two slots are
// reserved for NT Kernel Logger and CKCL), so this session never conflicts
// with other kernel-monitoring tools.
static const wchar_t kSessionName[] = L"PnmNetTrace";
static const GUID kSessionGuid =
    { 0xA25E2B05, 0x0B5C, 0x484A, { 0x96, 0xBD, 0x8E, 0xE1, 0xD5, 0x24, 0x44, 0x04 } };

// 会话缓冲参数（TryStartSession 设置；ENV 行原样记录，排查丢事件时要对得上）
static const ULONG kEtwBufKb = 256, kEtwMinBuf = 4, kEtwMaxBuf = 120, kEtwFlushS = 1;

EtwCapture* EtwCapture::s_self = nullptr;
std::atomic<bool> EtwCapture::s_debug_logs{ false };
std::wstring EtwCapture::s_build_ver;
int EtwCapture::s_build_tick_ms = 0;
std::mutex EtwCapture::s_build_mutex;

// 绝对 QPC 计数 → 微秒（相对本进程首次调用）。与 PnmNowUs 分开：事件时间戳是内核写的
// 绝对 QPC 计数（会话 Wnode.ClientContext=1），要先换成同一尺度的微秒才能和回调时刻相减。
// 先除后乘：c*1e6 在 10MHz 计数、开机十几天后就会溢出有符号 64 位。
static ULONGLONG PnmQpcToUs(LONGLONG qpc) {
    static LONGLONG freq = 0, origin = 0;
    if (freq == 0) {
        LARGE_INTEGER f, c;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&c);
        freq = f.QuadPart; origin = c.QuadPart;
    }
    LONGLONG d = qpc - origin;
    if (d <= 0) return 0;
    return (ULONGLONG)(d / freq) * 1000000ULL + (ULONGLONG)(d % freq) * 1000000ULL / (ULONGLONG)freq;
}
static ULONGLONG PnmQpcNowUs() {
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return PnmQpcToUs(c.QuadPart);
}

// ---- best-effort ETW session owner detection ----
// There is no public API mapping an ETW session to its creator process.
// We enumerate all system handles and find processes holding handles of
// type EtwSession (the session controller) / EtwConsumer (consumers).
// Visibility is limited by token rights: handles of SYSTEM/admin processes
// may be invisible - in that case we just fall back to the generic hint.

typedef LONG NTSTATUS;
typedef NTSTATUS(NTAPI* pNtQuerySystemInformation)(ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS(NTAPI* pNtQueryObject)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS(NTAPI* pNtDuplicateObject)(HANDLE, HANDLE, HANDLE, PHANDLE, ULONG, ULONG, ULONG);

struct SysHandleEntry {
    PVOID Object;
    ULONG_PTR UniqueProcessId;
    ULONG_PTR HandleValue;
    ULONG GrantedAccess;
    USHORT CreatorBackTraceIndex;
    USHORT ObjectTypeIndex;
    ULONG HandleAttributes;
    ULONG Reserved;
};
struct SysHandleInfo {
    ULONG_PTR NumberOfHandles;
    ULONG_PTR Reserved;
    SysHandleEntry Handles[1];
};
// UNICODE_STRING is not defined by windows.h - define our own layout
struct EtwUsStr {
    USHORT Length;
    USHORT MaximumLength;
    wchar_t* Buffer;
};
struct ObjTypeInfo {
    EtwUsStr TypeName;
    ULONG TotalNumberOfObjects;
    ULONG TotalNumberOfHandles;
    ULONG TotalPagedPoolUsage;
    ULONG TotalNonPagedPoolUsage;
    ULONG TotalNamePoolUsage;
    ULONG TotalHandleTableUsage;
    ULONG HighWaterNumberOfObjects;
    ULONG HighWaterNumberOfHandles;
    ULONG HighWaterPagedPoolUsage;
    ULONG HighWaterNonPagedPoolUsage;
    ULONG HighWaterNamePoolUsage;
    ULONG HighWaterHandleTableUsage;
    ULONG InvalidAttributes;
    GENERIC_MAPPING GenericMapping;
    ULONG ValidAccess;
    BOOLEAN SecurityRequired;
    BOOLEAN MaintainHandleCount;
    BOOLEAN TypeListLock;
    BOOLEAN SecurityDescriptor;
};

std::wstring EtwCapture::FindSessionOwners() {
    std::wstring out;

    // 1) Handle enumeration: precise when the process can see the owner's
    // handles (works reliably when TM runs elevated).
    {
        auto ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll) {
            auto qsi = (pNtQuerySystemInformation)GetProcAddress(ntdll, "NtQuerySystemInformation");
            auto qo = (pNtQueryObject)GetProcAddress(ntdll, "NtQueryObject");
            auto ndup = (pNtDuplicateObject)GetProcAddress(ntdll, "NtDuplicateObject");
            if (qsi && qo && ndup) {
                ULONG len = 0;
                std::vector<BYTE> buf;
                for (int attempt = 0; attempt < 3; attempt++) {
                    buf.resize(len ? len : (1 << 20));
                    ULONG needed = 0;
                    NTSTATUS st = qsi(64 /*SystemExtendedHandleInformation*/, buf.data(), (ULONG)buf.size(), &needed);
                    if (st == 0) break;
                    if (needed > buf.size()) { len = needed; continue; }
                    buf.clear();
                    break;
                }
                if (!buf.empty()) {
                    DWORD self_pid = GetCurrentProcessId();
                    std::set<DWORD> pids;
                    auto* info = (SysHandleInfo*)buf.data();
                    for (ULONG_PTR i = 0; i < info->NumberOfHandles; i++) {
                        auto& h = info->Handles[i];
                        if (h.UniqueProcessId == self_pid || h.UniqueProcessId == 0 || h.UniqueProcessId == 4) continue;
                        HANDLE hProc = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)h.UniqueProcessId);
                        if (!hProc) continue;
                        HANDLE dup = nullptr;
                        if (ndup(hProc, (HANDLE)h.HandleValue, GetCurrentProcess(), &dup, 0x02000000, 0, 0) != 0) {
                            CloseHandle(hProc);
                            continue;
                        }
                        BYTE tbuf[512] = {};
                        ULONG ret = 0;
                        if (qo(dup, 2 /*ObjectTypeInformation*/, tbuf, sizeof(tbuf), &ret) == 0) {
                            auto* t = (ObjTypeInfo*)tbuf;
                            if (t->TypeName.Buffer && t->TypeName.Length > 0) {
                                std::wstring type(t->TypeName.Buffer, t->TypeName.Length / 2);
                                if (type == L"EtwSession" || type == L"EtwConsumer")
                                    pids.insert((DWORD)h.UniqueProcessId);
                            }
                        }
                        CloseHandle(dup);
                        CloseHandle(hProc);
                    }
                    std::set<std::wstring> names;
                    for (DWORD pid : pids) {
                        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                        if (hp) {
                            wchar_t path[512]; DWORD n = 512;
                            if (QueryFullProcessImageNameW(hp, 0, path, &n)) {
                                std::wstring full = path;
                                size_t p = full.find_last_of(L"\\/");
                                names.insert((p != std::wstring::npos) ? full.substr(p + 1) : full);
                            }
                            CloseHandle(hp);
                        }
                    }
                    for (auto& nm : names) {
                        if (!out.empty()) out += L", ";
                        out += nm;
                    }
                }
            }
        }
    }
    if (!out.empty()) return out;

    // 2) Fallback heuristic: known tools that consume the NT Kernel Logger.
    static const wchar_t* tools[] = {
        L"appnetworkcounter", L"netlimiter", L"glasswire", L"dumpcap",
        L"wireshark", L"procmon", L"procmon64", L"perfmon", L"wpr",
        L"xperf", L"resmon", nullptr
    };
    std::set<std::wstring> names;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe = { sizeof(pe) };
        if (Process32FirstW(snap, &pe)) {
            do {
                std::wstring n = pe.szExeFile;
                for (auto& c : n) c = towlower(c);
                for (int i = 0; tools[i]; i++) {
                    if (n.find(tools[i]) != std::wstring::npos) {
                        names.insert(pe.szExeFile);
                        break;
                    }
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    for (auto& nm : names) {
        if (!out.empty()) out += L", ";
        out += nm;
    }
    return out;
}

// ---- diagnostics log (shared read: TM can keep running) ----
// (已改用 Win32 API 写日志, 见 LogLine: 绕开 CRT FILE* 防第三方 hook 干扰)

// 日志文件写入（不查开关、不格式化）：调用方负责「[hh:mm:ss] " 前缀与换行。
// 从 LogLine 里抽出来（issue #23）：周期状态行由 LogPeriodicLocked 持锁格式化成
// wstring、放锁后再写，且不受 LogLine 那个 2048 宽字符缓冲的截断。
void EtwCapture::WriteLogBody(const wchar_t* body, size_t len) {
    // 用 Win32 API 写日志 (绕开 CRT FILE* 机制: 第三方注入 hook (如游戏加加 GPP64)
    // 会干扰 CRT 文件状态导致 fwprintf/fputs failfast 崩溃 0xC0040409)
    wchar_t path[MAX_PATH] = L"";
    if (!PNM_GetDebugDir(path, MAX_PATH)) return;
    wcscat_s(path, L"\\etw_capture.log");
    // Rotation: cap at 8MB (this log grew to 43MB on the reporter's machine).
    {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) {
            ULARGE_INTEGER sz{ fad.nFileSizeLow, fad.nFileSizeHigh };
            if (sz.QuadPart > 8ULL * 1024 * 1024) {
                wchar_t bak[MAX_PATH] = L"";
                wcsncpy_s(bak, path, _TRUNCATE);
                wcscat_s(bak, L".bak");
                DeleteFileW(bak);
                MoveFileW(path, bak);
            }
        }
    }
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD wr = 0;
    WriteFile(h, body, (DWORD)(len * sizeof(wchar_t)), &wr, NULL);
    CloseHandle(h);
}

// 给已格式化好的周期行加时间戳前缀与换行（LogPeriodicLocked 用，纯字符串操作）
static void PnmStampLogLine(std::wstring& s) {
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t pre[16];
    swprintf_s(pre, 16, L"[%02u:%02u:%02u] ", st.wHour, st.wMinute, st.wSecond);
    s.insert(0, pre);
    s += L"\n";
}

void EtwCapture::LogLine(const wchar_t* fmt, ...) {
    if (!s_debug_logs.load()) return;  // debug logging switch (default off)
    wchar_t buf[2048];
    SYSTEMTIME st; GetLocalTime(&st);
    int n = _snwprintf_s(buf, 2048, _TRUNCATE, L"[%02u:%02u:%02u] ", st.wHour, st.wMinute, st.wSecond);
    if (n < 0) n = 0;
    if (n < 2048) {
        va_list ap; va_start(ap, fmt);
        _vsnwprintf_s(buf + n, 2048 - n, _TRUNCATE, fmt, ap);
        va_end(ap);
    }
    // Append "\n" at the REAL end of the text: writing at buf+n would wipe
    // the formatted body (v1.12.0 regression - log lines were timestamp-only)
    size_t body_len = wcsnlen_s(buf, 2048);
    if (body_len < 2047) _snwprintf_s(buf + body_len, (int)(2048 - body_len), _TRUNCATE, L"\n");
    WriteLogBody(buf, wcsnlen_s(buf, 2048));
}

// dir: 0=ignore 1=send 2=recv
static int ClassifyOpcodeName(const std::wstring& nm) {
    if (nm.empty()) return 0;
    // exclude retransmit/copy (duplicate bytes already counted by send/recv)
    if (nm.find(L"etransmit") != std::wstring::npos) return 0;
    if (nm.find(L"Copy") != std::wstring::npos || nm.find(L"copied") != std::wstring::npos) return 0;
    if (nm.find(L"Send") != std::wstring::npos || nm.find(L"send") != std::wstring::npos ||
        nm.find(L"sent") != std::wstring::npos || nm.find(L"Datasent") != std::wstring::npos)
        return 1;
    if (nm.find(L"Recv") != std::wstring::npos || nm.find(L"recv") != std::wstring::npos ||
        nm.find(L"received") != std::wstring::npos || nm.find(L"Receive") != std::wstring::npos)
        return 2;
    return 0;
}

static uint32_t IntypeSize2(uint16_t intype) {
    uint16_t base = intype & 0x0FFF;
    if (intype & 0x1000) return (uint32_t)sizeof(void*);
    switch (base) {
    case 3: case 4: case 13: return 1;
    case 5: case 6: return 2;
    case 7: case 8: case 11: return 4;              // int32, uint32, float
    case 9: case 10: case 12: case 16: case 17: return 8;  // int64, uint64, double, pointer, filetime
    case 20: return 4;                              // hexint32
    case 21: return 8;                              // hexint64 (was wrongly 4)
    default: return 0;                              // binary/counted/... handled by p.length
    }
}

EtwCapture::~EtwCapture() {
    Stop();
    if (m_wake) { CloseHandle(m_wake); m_wake = nullptr; }
}

void EtwCapture::WaitRetry(DWORD ms) {
    if (m_wake) WaitForSingleObject(m_wake, ms);
    else Sleep(ms);
}

void EtwCapture::LogStoppedEarly(ULONGLONG elapsed_ms) {
    LogLine(L"TM is closing: ETW session stopped before exit (%llu ms)", elapsed_ms);
}

bool EtwCapture::Start() {
    if (m_running) return true;
    s_self = this;
    m_stop = false;
    // 每次 Start 新建一个未置位的事件（而不是 ResetEvent 旧的）：不为这个多一个导入表条目
    if (m_wake) CloseHandle(m_wake);
    m_wake = CreateEventW(nullptr, TRUE, FALSE, nullptr);   // 手动复位；失败则 WaitRetry 退回 Sleep
    m_last_event_tick.store(0);
    m_ev_total = 0; m_ev_net = 0; m_ev_filt_addr = 0; m_ev_kept = 0;
    SetConnState(L"starting");
    try { m_thread = std::thread([this] { ConsumerLoop(); }); }
    catch (...) { return false; }
    return true;
}

void EtwCapture::Stop() {
    // 并发串行化（review C1）：正常手动退出走「退出前先停」，停会话放工作线程、
    // 主线程最多等 2 秒；等不到就放行退出，而那个线程还卡在下面的 ControlTraceW
    // 和 join 里。此后 DllMain 的退出分支（StopEtwCapture）、析构、同步兜底分支
    // 都会再次进本函数——先前是两个线程无锁地对同一个 std::thread 又 join 又
    // detach。眼下靠两个没写进代码的外部前提才没出事（插件对象是 DLL 静态单例
    // 不会被销毁；抓包线程持有 DLL 引用使退出时卸不掉 DLL），这里把它变成代码
    // 内的硬约束：同一时刻只允许一个停止在跑，后进来者直接返回（幂等）。等待
    // 是禁止的：退出分支在 DllMain 里持 loader lock，先到者的收尾线程退出时也要
    // 拿 loader lock——等待即死锁。
    bool expected = false;
    if (!m_stopping.compare_exchange_strong(expected, true)) return;
    StopCore();
    m_stopping = false;
}

void EtwCapture::StopCore() {
    if (g_pnm_exit_threads_dead) {
        // 进程退出（Win8+）。消费线程已被系统结束，晚于本 DLL 初始化的系统模块都已卸载。
        // 这里一个会话都不停：Win8+ 的退出路径上不出现 ControlTraceW(STOP)，issue #20 的崩溃
        // 链就无从走起。ControlTraceW(STOP) 会让系统做一轮信息采集（显卡、网卡、磁盘、
        // 服务……），采集要调的模块此刻都已卸载；Windows 10 上走到「网卡」那项时调进
        // dhcpcsvc6，它的堆句柄已被自己的卸载清零，每次托盘退出都崩一次。
        // 正常的手动退出走的是「退出前先停」（plugin_main.cpp 的 ExitWatchProc），到不了这里。
        // 走到这里 = 没赶上（TM 主窗没找到、没走主窗关闭消息就退了）。会话留着，两害相权：
        //   崩 / 留一个会话，取后者。
        //   自建会话 PnmNetTrace：下次启动的 TryStartSession 按残留会话停掉重起。
        //   兜底的 NT Kernel Logger：名字是系统公用的，会占到重启。ConsumerLoop 只在
        //   「退出前先停」已装好时才启用它，所以这种情况只可能是装好了却没触发。
        m_stop = true;
        if (m_own_session.load() && m_own_session_handle) {
            LogLine(L"process exit without early stop: session '%s' left running (%s)",
                    m_own_syslogger.load() ? kSessionName : KERNEL_LOGGER_NAMEW,
                    m_own_syslogger.load() ? L"next start reclaims it"
                                            : L"NT Kernel Logger stays until reboot");
            m_own_session = false;       // 之后任何一次 Stop() 都不会再碰会话
            m_own_session_handle = 0;
        }
        if (m_thread.joinable()) m_thread.detach();   // 线程已死：不等待，但必须解除关联
        m_running = false;
        return;
    }
    if (!m_running && !m_thread.joinable()) return;
    m_stop = true;
    if (m_wake) SetEvent(m_wake);   // 消费线程若停在重试等待里，立即醒来看到 m_stop

    // 缓冲区要留出会话名的位置：裸的 sizeof(EVENT_TRACE_PROPERTIES) 在真机上得
    // ERROR_MORE_DATA(234)——系统往调用方缓冲区回写会话名，停止本身已经生效。残留接管那处
    // 2026-11-06 已按这个改过；这里原先在 DllMain 里、没人看返回码。现在手动退出每次都走
    // 「退出前先停」的这条路，返回码要干净（实测 234 → 0）。64 个 wchar 足够放下两个会话名。
    BYTE sbuf[sizeof(EVENT_TRACE_PROPERTIES) + 64 * sizeof(wchar_t)] = {};
    auto* sp = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(sbuf);
    sp->Wnode.BufferSize = sizeof(sbuf);
    if (m_own_session && m_own_session_handle) {
        ControlTraceW(m_own_session_handle, nullptr, sp, EVENT_TRACE_CONTROL_STOP);
    } else {
        TRACEHANDLE h = m_cur_consumer.load();
        if (h != INVALID_PROCESSTRACE_HANDLE) CloseTrace(h);
    }
    if (m_thread.joinable()) {
        // 直接 join，不再先轮询等 m_running 翻 false。走到这里线程一定活着（显式停止、
        // FreeLibrary 卸载，或 Win7 的进程退出——先调 DllMain 再结束线程），join 自己会
        // 等到它退出，会话已在上面停掉。Win8+ 的进程退出在函数开头就返回了，到不了这里
        // （issue #20）。
        try { m_thread.join(); } catch (...) { m_thread.detach(); }
    }
    m_running = false;
}

void EtwCapture::SetError(const wchar_t* fmt, ...) {
    std::lock_guard<std::mutex> lk(m_state_mutex);
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(m_error, 256, _TRUNCATE, fmt, ap);
    va_end(ap);
}

void EtwCapture::SetConnState(const wchar_t* s) {
    std::lock_guard<std::mutex> lk(m_state_mutex);
    wcsncpy_s(m_conn_state, s, _TRUNCATE);
}

void EtwCapture::GetConnState(wchar_t* out, size_t cap) const {
    if (!out || cap == 0) return;
    std::lock_guard<std::mutex> lk(m_state_mutex);
    wcsncpy_s(out, cap, m_conn_state, _TRUNCATE);
}

EtwCapture::SessionResult EtwCapture::TryStartSession(bool system_logger) {
    SessionResult r{ INVALID_PROCESSTRACE_HANDLE, false, 0, false };
    const wchar_t* name = system_logger ? kSessionName : KERNEL_LOGGER_NAMEW;

    EVENT_TRACE_LOGFILEW lf;
    memset(&lf, 0, sizeof(lf));
    lf.LoggerName = const_cast<LPWSTR>(name);
    // RAW_TIMESTAMP：保留内核写入的原始 QPC 时间戳（会话 ClientContext=1）。不加这个标志
    // ETW 会把它换算成系统时间，调试日志 perf 行的 lat= 就没法与回调时刻直接相减。
    lf.ProcessTraceMode = EVENT_TRACE_REAL_TIME_MODE | PROCESS_TRACE_MODE_EVENT_RECORD
                        | PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    lf.EventRecordCallback = &EtwCapture::Callback;

    DWORD nameBytes = (DWORD)((wcslen(name) + 1) * sizeof(wchar_t));
    DWORD bufSize = sizeof(EVENT_TRACE_PROPERTIES) + nameBytes;
    std::vector<BYTE> buf(bufSize, 0);
    auto fill = [&](EVENT_TRACE_PROPERTIES* p) {
        memset(buf.data(), 0, bufSize);
        p->Wnode.BufferSize = bufSize;
        p->Wnode.ClientContext = 1;     // QPC timestamps
        p->BufferSize = kEtwBufKb;      // KB
        p->MinimumBuffers = kEtwMinBuf;
        p->MaximumBuffers = kEtwMaxBuf;
        p->FlushTimer = kEtwFlushS;
        p->LogFileMode = EVENT_TRACE_REAL_TIME_MODE
                       | (system_logger ? EVENT_TRACE_SYSTEM_LOGGER_MODE : 0);
        p->EnableFlags = EVENT_TRACE_FLAG_NETWORK_TCPIP | EVENT_TRACE_FLAG_PROCESS;
        if (system_logger) p->Wnode.Guid = kSessionGuid;
    };
    auto* props = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(buf.data());
    fill(props);

    TRACEHANDLE session = 0;
    ULONG sr = StartTraceW(&session, name, props);
    if (sr == ERROR_ALREADY_EXISTS) {
        if (!system_logger) {
            // NT Kernel Logger is owned by ANOTHER tool. Never stop it
            // (old build killed e.g. ProcMon sessions), never attach to it
            // (inherited foreign small buffers -> lost events). Give the
            // layer up; log who holds it for field diagnosis.
            std::wstring owner = FindSessionOwners();
            LogLine(L"NT Kernel Logger busy (183), owner(s): %s - not touching it",
                    owner.empty() ? L"(unknown)" : owner.c_str());
            return r;
        }
        // Custom name => our own leftover from a crashed run. Safe to stop.
        // Stop with a name-sized buffer: a bare sizeof(EVENT_TRACE_PROPERTIES)
        // got ERROR_MORE_DATA (234) on real systems - the system writes the
        // session name back into the caller's buffer, but the stop itself
        // already took effect. Let StartTrace be the sole source of truth
        // for "is the leftover really gone" instead of guessing at the
        // stop return code (2026-11-06 field finding, A+D fix).
        DWORD stopNameBytes = (DWORD)((wcslen(name) + 1) * sizeof(wchar_t));
        DWORD stopBufSize = sizeof(EVENT_TRACE_PROPERTIES) + stopNameBytes;
        std::vector<BYTE> sbuf(stopBufSize, 0);
        auto* sp = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(sbuf.data());
        sp->Wnode.BufferSize = stopBufSize;
        ULONG st = ControlTraceW((TRACEHANDLE)0, name, sp, EVENT_TRACE_CONTROL_STOP);
        LogLine(L"session '%s' leftover - stop rc=%lu", name, st);
        if (st == ERROR_ACCESS_DENIED) return r;   // unelevated: StartTrace would fail too - fall to L2 now
        fill(props);   // ControlTrace consumed the buffer - rebuild
        sr = StartTraceW(&session, name, props);
    }
    if (sr != ERROR_SUCCESS) {
        LogLine(L"StartTrace('%s') failed status=%lu (5=access denied)", name, sr);
        return r;
    }

    TRACEHANDLE consumer = OpenTraceW(&lf);
    if (consumer == INVALID_PROCESSTRACE_HANDLE) {
        EVENT_TRACE_PROPERTIES sp; memset(&sp, 0, sizeof(sp));
        sp.Wnode.BufferSize = sizeof(EVENT_TRACE_PROPERTIES);
        ControlTraceW(session, nullptr, &sp, EVENT_TRACE_CONTROL_STOP);
        LogLine(L"OpenTrace('%s') failed err=%lu - session stopped", name, ::GetLastError());
        return r;
    }
    r.consumer = consumer;
    r.own = true;
    r.session = session;
    r.system_logger = system_logger;
    SetConnState(L"self-started");
    LogLine(L"StartTrace('%s', %s) OK (own session, maxbuf=%u)", name,
            system_logger ? L"system logger" : L"NT Kernel Logger",
            props->MaximumBuffers);
    return r;
}

void EtwCapture::ConsumerLoop() {
    m_running = true;

    while (!m_stop) {
        // ---- Layer waterfall: L1 private system logger (Win8+) -> L2 NT
        // Kernel Logger (only if free) -> give up this round; legacy capture
        // covers data via HasData() upstream, whole waterfall retries in 5s.
        SessionResult r{ INVALID_PROCESSTRACE_HANDLE, false, 0, false };
        DWORD build = 0;
        bool win8_plus = PNM_GetOSBuild(build) && build >= 9200;
        if (win8_plus) {
            r = TryStartSession(true);
        }
        // L2（NT Kernel Logger）：Win7 上是常态路径。Win8+ 上进程退出时我们不能停它
        // （issue #20），留着又会占到重启，所以只在「退出前先停」已装好、退出时能把它
        // 干净停掉的前提下才启用。没装上就跳过它，由上游退回旧抓包。
        if (r.consumer == INVALID_PROCESSTRACE_HANDLE &&
            (!win8_plus || g_pnm_exit_watch_armed.load())) {
            r = TryStartSession(false);
        }
        if (r.consumer == INVALID_PROCESSTRACE_HANDLE) {
            SetConnState(L"failed");
            if (m_stop) break;
            WaitRetry(5000);
            continue;
        }

        m_own_syslogger = r.system_logger;
        m_own_session = r.own;
        m_own_session_handle = r.session;   // Stop() unblocks via this
        m_cur_consumer = r.consumer;
        ULONG rc = ProcessTrace(&r.consumer, 1, nullptr, nullptr);
        m_cur_consumer = INVALID_PROCESSTRACE_HANDLE;
        m_own_session = false;
        CloseTrace(r.consumer);
        LogLine(L"ProcessTrace returned rc=%lu - session ended, reconnecting in 2s", rc);

        if (r.own && r.session) {
            EVENT_TRACE_PROPERTIES sp; memset(&sp, 0, sizeof(sp));
            sp.Wnode.BufferSize = sizeof(EVENT_TRACE_PROPERTIES);
            ControlTraceW(r.session, nullptr, &sp, EVENT_TRACE_CONTROL_STOP);
            m_own_session_handle = 0;
        }

        if (m_stop) break;
        WaitRetry(2000);
    }

    m_running = false;
}

void EtwCapture::Callback(PEVENT_RECORD rec) {
    // g_shutting_down 在 DllMain 第一行置位。退出路径把消费线程 detach 的前提是「线程已先被
    // 系统结束」；这个前提在 Win10 19045 / Win11 26300 有转储实证，Win8/8.1 没有。万一某
    // 个版本上线程多活一瞬，回调会去碰正在析构的 m_shapes / m_cum——置位后什么都不碰。
    if (s_self && !g_shutting_down) s_self->OnEvent(rec);
}

EtwCapture::ShapeInfo& EtwCapture::ResolveShape(PEVENT_RECORD rec, const ShapeKey& key) {
    // called with m_mutex held
    auto it = m_shapes.find(key);
    if (it != m_shapes.end()) return it->second;
    ShapeInfo si;

    ULONG need = 0;
    TRACE_EVENT_INFO* info = nullptr;
    ULONG st = TdhGetEventInformation(rec, 0, nullptr, nullptr, &need);
    if (st == ERROR_INSUFFICIENT_BUFFER && need > 0 && need < 1024 * 1024) {
        info = (TRACE_EVENT_INFO*)malloc(need);
        if (info) st = TdhGetEventInformation(rec, 0, nullptr, info, &need);
    }
    if (st == ERROR_SUCCESS && info) {
        const wchar_t* opName = info->OpcodeNameOffset ?
            (const wchar_t*)((BYTE*)info + info->OpcodeNameOffset) : L"";
        si.dir = ClassifyOpcodeName(opName);

        uint32_t off = 0;
        bool valid = true;
        int pid_idx = -1, size_idx = -1;
        for (ULONG i = 0; i < info->TopLevelPropertyCount; i++) {
            auto& p = info->EventPropertyInfoArray[i];
            uint32_t psz = IntypeSize2(p.nonStructType.InType);
            if (psz == 0) {
                // fixed-size binary (IPv4/IPv6 address blobs)
                uint16_t base = p.nonStructType.InType & 0x0FFF;
                if (base == 14 && (p.length == 4 || p.length == 16)) psz = p.length;
            }
            const wchar_t* nm = p.NameOffset ? (const wchar_t*)((BYTE*)info + p.NameOffset) : L"";
            if (valid) {
                if (psz == 0) {
                    valid = false;  // later offsets unknown; earlier ones stay valid
                } else {
                    if (pid_idx < 0 && (_wcsicmp(nm, L"PID") == 0 || _wcsicmp(nm, L"ProcessId") == 0)) {
                        pid_idx = (int)i; si.pid_off = off; si.pid_len = psz;
                    }
                    if (size_idx < 0 && _wcsicmp(nm, L"size") == 0) {
                        size_idx = (int)i; si.size_off = off; si.size_len = psz;
                    }
                    if (si.daddr_len == 0 && _wcsicmp(nm, L"daddr") == 0) { si.daddr_off = off; si.daddr_len = psz; }
                    if (si.saddr_len == 0 && _wcsicmp(nm, L"saddr") == 0) { si.saddr_off = off; si.saddr_len = psz; }
                    off += psz;
                }
            }
        }
        si.offsets_ok = (pid_idx >= 0 && size_idx >= 0);
        si.resolved = true;
        free(info);
    } else {
        if (info) free(info);
        // Fallback: classic kernel layout PID@0 size@4, only trust opcodes 10/11 (send/recv v4)
        si.resolved = true;
        si.offsets_ok = true;
        si.pid_off = 0; si.pid_len = 4;
        si.size_off = 4; si.size_len = 4;
        UCHAR op = rec->EventHeader.EventDescriptor.Opcode;
        if (op == 10) si.dir = 1;
        else if (op == 11) si.dir = 2;
        else si.dir = 0;
    }
    auto res = m_shapes.emplace(key, si);
    return res.first->second;
}

void EtwCapture::OnEvent(PEVENT_RECORD rec) {
    if (m_stop) return;

    // 调试日志开着时才做回调计时（perf 行 lat/wait/cb）：每事件 3 次 QPC，约 3% 开销，
    // 日志关着零成本。lat = 事件时间戳（内核写入；会话 ClientContext=1 → 绝对 QPC 计数）
    // → 回调入口。时间戳早于本进程首次 QPC（或不是 QPC）时 ts_us=0，不计入 lat。
    const bool timing = s_debug_logs.load(std::memory_order_relaxed);
    ULONGLONG t_enter = 0, lat_us = 0;
    bool has_lat = false;
    if (timing) {
        t_enter = PnmQpcNowUs();
        LONGLONG ts = rec->EventHeader.TimeStamp.QuadPart;
        if (ts > 0) {
            ULONGLONG ts_us = PnmQpcToUs(ts);
            has_lat = ts_us > 0 && t_enter >= ts_us;
            lat_us = has_lat ? (t_enter - ts_us) : 0;
        }
    }

    // --- ProcessStart V4 (MSNT_SystemTrace, opcode 3): cache image name ---
    // VERIFIED layout on Win11 25H2 (64-bit consumer, TDH-decode + hex cross-check):
    //   @0  UniqueProcessKey(8) @8 ProcessId @12 ParentId @16 SessionId
    //   @20 ExitStatus @24 DirectoryTableBase(8) @32 Flags @36 (16B fixed)
    //   @52 UserSID: SID struct (Revision@0 SubAuthCount@1 Auth@2-7 SubAuth[]),
    //        len = 8 + 4*Count  ->  ImageFileName starts at 52+len
    //   ImageFileName: ANSI, NUL-terminated
    //   then CommandLine / PackageFullName / ApplicationId: UNICODE, NUL-terminated
    // Provider GUID is 3D6FA8D0-FE05-11D0-9DDA-00C04FD7BA7C (not the classic
    // SystemTraceControlGuid 9E814AAD!) and the opcode is 3 (opcode 1 = ThreadStart).
    // The previous implementation matched neither -> ProcessStart cache never
    // fired -> short-lived processes stayed "<pid>" forever. Fixed 2026-08-07.
    if (rec->EventHeader.ProviderId.Data1 == 0x3D6FA8D0 &&
        (rec->EventHeader.EventDescriptor.Opcode == 1 ||  // realtime ProcessStart
         rec->EventHeader.EventDescriptor.Opcode == 3) && // session-start replay
        rec->UserData && rec->UserDataLength >= 56) {
        const BYTE* ud = (const BYTE*)rec->UserData;
        ULONG pid = *(const ULONG*)(ud + 8);
        if (pid != 0 && pid != (ULONG)-1 && ud[52] == 1 && ud[53] >= 1 && ud[53] <= 15) {
            ULONG sid_len = 8 + 4 * (ULONG)ud[53];
            ULONG img = 52 + sid_len;
            std::wstring base;
            std::wstring path;
            ULONG cl = 0;
            if (img + 2 <= rec->UserDataLength) {
                // ANSI ImageFileName. The kernel fills this field by truncating
                // each Unicode char of the real name to its low byte (NOT a
                // codepage encoding): "淘宝桌面版.exe" lands here as
                // D8 9D 4C 62 48 2E 65 78 65 - unrecoverable garbage (issue
                // #15). Only a pure-ASCII NUL-terminated run may be used as
                // the name; for anything else we keep the NUL offset (so the
                // UTF-16 CommandLine below is parsed from the right place and
                // yields the true name via its path token) and fall back.
                std::string ansi;
                ULONG k = 0;
                bool terminated = false, ascii_ok = true;
                while (img + k < rec->UserDataLength && k < 280) {
                    unsigned char ch = ud[img + k];
                    if (ch == 0) { terminated = true; break; }
                    if (ch < 32 || ch >= 127) ascii_ok = false;
                    ansi += (char)ch;
                    k++;
                }
                if (terminated) {           // NUL found: CommandLine offset is valid
                    cl = img + k + 1;
                    if (ascii_ok && !ansi.empty())
                        base.assign(ansi.begin(), ansi.end());
                }
                // not terminated within bounds: cl stays 0 so the CommandLine
                // step below is skipped instead of reading at a wrong offset
                // (garbage path/name would otherwise be cached).
            }
            // CommandLine (UNICODE, NUL-terminated): extract first token as full
            // path when it carries a drive/UNC prefix (also covers CJK exe names
            // whose ANSI ImageFileName is truncated beyond recovery).
            if (cl != 0 && cl + 1 < rec->UserDataLength) {
                std::wstring cmd;
                ULONG p = cl;
                while (p + 1 < rec->UserDataLength && cmd.size() < 1024) {
                    wchar_t ch = (wchar_t)(ud[p] | ((wchar_t)ud[p + 1] << 8));
                    if (ch == 0) break;
                    cmd += ch;
                    p += 2;
                }
                size_t st = cmd.find_first_not_of(L" \t");
                if (st != std::wstring::npos) {
                    std::wstring tok;
                    if (cmd[st] == L'\"') {
                        // quoted path: "C:\Program Files\...\app.exe" ...
                        size_t eq = cmd.find(L'\"', st + 1);
                        if (eq != std::wstring::npos) tok = cmd.substr(st + 1, eq - st - 1);
                    } else {
                        size_t en = cmd.find_first_of(L" \t", st);
                        tok = cmd.substr(st, en == std::wstring::npos ? cmd.size() - st : en - st);
                    }
                    if (tok.size() >= 4 && (tok[1] == L':' || tok.find(L"\\\\") == 0)) path = tok;
                }
                if (base.empty() && !path.empty()) {
                    size_t sl = path.find_last_of(L"\\/");
                    base = (sl != std::wstring::npos) ? path.substr(sl + 1) : path;
                }
            }
            if (!base.empty()) {
                {
                    std::lock_guard<std::mutex> lk(m_name_mutex);
                    m_name_cache[pid] = base;
                    if (!path.empty()) m_path_cache[pid] = path;
                }
                // CommandLine often carries no full path (e.g. "curl -s ..." or
                // system processes with empty CommandLine). Grab the real image
                // path while the process is still alive, OUTSIDE the lock - the
                // icon cache is keyed by exe_path, so a missing path means the
                // UI falls back to the blank default icon (regression 2026-08-07).
                if (path.empty()) {
                    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                    if (h) {
                        wchar_t buf[512]; DWORD n = 512;
                        if (QueryFullProcessImageNameW(h, 0, buf, &n)) {
                            {
                                std::lock_guard<std::mutex> lk(m_name_mutex);
                                m_path_cache[pid] = buf;
                            }
                            // file IO outside the lock (log writes are slow)
                            LogLine(L"PS path: pid=%lu path=%ls", pid, buf);
                        }
                        CloseHandle(h);
                    }
                }
            }
            // PID 复用检测点 A（2026-11-06）：realtime ProcessStart（opcode 1）=
            // 内核此刻在该 PID 上创建新进程。PID 不可能复用给活着的进程，故
            // 事件命中现存累计条目即为换主铁证（无需名字比对，规避 issue#15
            // 内核截断名的前缀误判；同 exe 重启复用 PID 同样命中）。replay
            // (opcode 3) 不参与：session 启动/接管时 m_cum 为空或属 Start 流程。
            // 顺序在缓存刷新之后：当拍并发 GetStats 至少读到新主人名字。
            // 锁序：先刷缓存(m_name_mutex,已放)再重置(m_mutex)，不嵌套。
            if (rec->EventHeader.EventDescriptor.Opcode == 1) {
                std::lock_guard<std::mutex> lk(m_mutex);
                ResetCumLocked(pid, 0, L"procstart", L"");
            }
        }
        // perf 行 ps=：进程启动事件数 / 该分支处理耗时（含 OpenProcess / QueryFullProcessImageName /
        // 调试日志写入；EDR 环境下 OpenProcess 可能到毫秒级）。在 m_mutex 之外，用 atomic。
        if (timing) {
            m_ps_n.fetch_add(1, std::memory_order_relaxed);
            m_ps_sum_us.fetch_add(PnmQpcNowUs() - t_enter, std::memory_order_relaxed);
        }
    }

    // Fast path: classic NT Kernel Logger events - only TCPIP send/recv
    // (opcode 10-13) carry network payloads. ProcessStart/ThreadStart/Image
    // events (enabled for name caching) must NOT reach ResolveShape: TDH-parsing
    // them under the lock would stall the consumer during image-load storms
    // (a process start fires one event per loaded DLL). Also skip the session
    // control events (EventTraceGuid 68FDD900, op 5/32). Manifest-based
    // providers (attach mode) have a different ProviderId and are unaffected.
    if (rec->EventHeader.ProviderId.Data1 == 0x3D6FA8D0 ||
        rec->EventHeader.ProviderId.Data1 == 0x68FDD900) {
        return;
    }
    // legacy: on old systems the kernel logger events may arrive under the
    // classic SystemTraceControlGuid (9E814AAD) - keep only opcode 10-13
    if (rec->EventHeader.ProviderId.Data1 == 0x9E814AAD) {
        UCHAR op = rec->EventHeader.EventDescriptor.Opcode;
        if (op < 10 || op > 13) return;
    }

    ShapeKey key;
    key.p1 = rec->EventHeader.ProviderId.Data1;
    key.task = rec->EventHeader.EventDescriptor.Task;
    key.opcode = rec->EventHeader.EventDescriptor.Opcode;
    key.id = rec->EventHeader.EventDescriptor.Id;
    key.version = rec->EventHeader.EventDescriptor.Version;

    USHORT ulen = rec->UserDataLength;
    const BYTE* ud = (const BYTE*)rec->UserData;
    if (!ud || ulen < 8) return;

    std::lock_guard<std::mutex> lk(m_mutex);
    // cb 守卫声明在函数作用域、lock_guard 之后：任何 return 都先析构它，那时锁还在。
    // （先前声明在下面 if 块里，出块就析构，只量到拿到锁后的几条语句。）
    struct CbScope {
        EtwCapture* self; ULONGLONG t0; bool on;
        ~CbScope() {
            if (!on) return;
            ULONGLONG d = PnmQpcNowUs() - t0;
            self->m_cb_sum_us += d; if (d > self->m_cb_max_us) self->m_cb_max_us = d;
        }
    } cb{ this, t_enter, timing };
    if (timing) {
        // wait：回调入口 → 拿到锁（受害者视角；gs_max_ms 是持有者视角）。lat 同批累加。
        ULONGLONG t_locked = PnmQpcNowUs();
        ULONGLONG w = t_locked - t_enter;
        m_wait_sum_us += w; if (w > m_wait_max_us) m_wait_max_us = w;
        if (has_lat) {
            m_lat_sum_us += lat_us; if (lat_us > m_lat_max_us) m_lat_max_us = lat_us;
            m_lat_n++;
        }
        m_t_n++;
    }
    m_ev_total++;
    ShapeInfo& si = ResolveShape(rec, key);
    if (si.dir == 0 || !si.offsets_ok) return;
    if (ulen < si.pid_off + si.pid_len || ulen < si.size_off + si.size_len) return;
    m_ev_net++;
    if (si.saddr_len == 16 || si.daddr_len == 16) m_ev_v6++;

    // Periodic refresh of adapter IP lists
    {
        ULONGLONG tnow = GetTickCount64();
        if (tnow - m_phys.refreshed > 15000) RefreshIfaceIpsLocked();
    }
    // Blacklist semantics: skip ONLY events whose local address belongs to a
    // virtual/TUN adapter (dedup - the same bytes also appear once on the
    // physical side). Unknown addresses are always kept.
    bool skip = SkipByLocalAddr(ud, ulen, si);
    // sample local addresses for diagnostics (skip entirely when the debug
    // log is off - the sets are only consumed by LogPeriodicLocked/LogLine,
    // and a mis-resolved shape can insert thousands of public addresses per
    // 5s window straight into the hot path)
    if (s_debug_logs.load()) {
        uint32_t sample_pid = si.pid_len == 4 ? *(const uint32_t*)(ud + si.pid_off) : 0;
        if (sample_pid == 0 || sample_pid == (uint32_t)-1) sample_pid = rec->EventHeader.ProcessId;
        uint32_t loff = (si.dir == 1) ? si.saddr_off : si.daddr_off;
        uint32_t llen = (si.dir == 1) ? si.saddr_len : si.daddr_len;
        if (llen == 4 && ulen >= (USHORT)(loff + 4)) {
            uint32_t x; memcpy(&x, ud + loff, 4);
            (skip ? m_samp_filt : m_samp_kept).insert(x);
            if (!skip) {
                // flag shapes whose "local" looks like a public/remote address
                const uint8_t* b = (const uint8_t*)&x;
                bool priv = (b[0] == 10) || (b[0] == 127) ||
                    (b[0] == 169 && b[1] == 254) ||
                    (b[0] == 172 && b[1] >= 16 && b[1] <= 31) ||
                    (b[0] == 192 && b[1] == 168) ||
                    (b[0] == 198 && (b[1] == 18 || b[1] == 19)) ||
                    (b[0] == 100 && b[1] >= 64 && b[1] <= 127) ||
                    (b[0] == 0) || (b[0] >= 224);
                if (!priv) {
                    WeirdShape ws{ key.p1, key.task, key.opcode, key.id, key.version, si.dir, sample_pid, x };
                    m_samp_weird.insert(ws);
                }
            }
        }
    }
    if (skip) {
        m_ev_filt_addr++;
        return;
    }

    uint32_t pid = si.pid_len == 4 ? *(const uint32_t*)(ud + si.pid_off) : 0;
    uint64_t bytes = 0;
    if (si.size_len == 4) bytes = *(const uint32_t*)(ud + si.size_off);
    else if (si.size_len == 8) bytes = *(const uint64_t*)(ud + si.size_off);
    else if (si.size_len == 2) bytes = *(const uint16_t*)(ud + si.size_off);

    if (pid == 0 || pid == (uint32_t)-1) pid = rec->EventHeader.ProcessId;
    if (pid == 0 || pid == (uint32_t)-1) return;

    Cum& c = m_cum[pid];
    if (si.dir == 1) c.sent += bytes; else c.recv += bytes;
    c.last_seen = GetTickCount64();
    c.idle_rounds = 0;
    m_ev_kept++;
    m_last_event_tick.store(GetTickCount64(), std::memory_order_release);
    // Hard cap on tracked PIDs: m_cum grows forever (never evicted) and the
    // per-tick GetStats walk + log formatting scale with it. On busy systems
    // with short-lived processes this reached 10k+ rows. Evict down to the
    // low watermark in one pass - evicting a single entry per event kept the
    // O(n) scan hot on every new PID past the cap (never evict the pid we
    // just touched).
    if (m_cum.size() > kCumMax) {
        std::vector<std::pair<ULONGLONG, DWORD>> by_age;
        by_age.reserve(m_cum.size());
        for (auto& [vpid, vc] : m_cum) {
            if (vpid != pid) by_age.push_back({ vc.last_seen, vpid });
        }
        std::sort(by_age.begin(), by_age.end());
        size_t drop = m_cum.size() - kCumLow;
        if (drop > by_age.size()) drop = by_age.size();
        for (size_t i = 0; i < drop; i++) {
            m_cum.erase(by_age[i].second);
            m_name_retry_ts.erase(by_age[i].second);   // 预约随条目走，不留在表里
        }
    }

    // protocol split (diagnostics)
    // 协议只由 provider GUID 决定：9a280ac0 = TcpIp、bf3a50c5 = UdpIp，IPv4 / IPv6 只是 opcode 不同
    // （TDH OpcodeName 实测，Win11 26300：两个 GUID 下 10/11 = Send/RecvIPV4、26/27 = Send/RecvIPV6）。
    // 原先对 TcpIp GUID 下 opcode 26~29 的事件判成 UDP，把 IPv6 的 TCP 记进了 udp 分项——总量不分协议
    // 不受影响，但调试日志的 tcp/udp 分项是错的。
    bool is_udp = (key.p1 == 0xbf3a50c5);                        // classic UdpIp（v4 + v6）
    if (key.p1 == 0x7dd42a49) is_udp = (key.task == 11);         // manifest UDPIP
    if (is_udp) {
        if (si.dir == 1) { m_udp_send_ev++; m_udp_send_b += bytes; }
        else             { m_udp_recv_ev++; m_udp_recv_b += bytes; }
    } else {
        if (si.dir == 1) { m_tcp_send_ev++; m_tcp_send_b += bytes; }
        else             { m_tcp_recv_ev++; m_tcp_recv_b += bytes; }
    }
}

// ---- PID 复用防护辅助 ----
// 微秒单调计时（诊断用：GetStats 持锁时长）。QPC 首次取频率后缓存。
static ULONGLONG PnmNowUs() {
    static LARGE_INTEGER freq = { 0 };
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    // 先除后乘：c.QuadPart*1e6 在 10MHz 计数、开机十几天后就会溢出有符号 64 位
    return (ULONGLONG)(c.QuadPart / freq.QuadPart) * 1000000ULL
         + (ULONGLONG)(c.QuadPart % freq.QuadPart) * 1000000ULL / (ULONGLONG)freq.QuadPart;
}

// FILETIME → 64 位比较值（进程创建时间是其固有属性，不受运行期时钟调整影响）
static ULONGLONG FtToUll(const FILETIME& ft) {
    return (ULONGLONG)ft.dwLowDateTime | ((ULONGLONG)ft.dwHighDateTime << 32);
}

// 打开 pid 取创建时间 + 权威全路径。失败返回 false（进程退出/受保护）。
// 纯内核快速调用，必须只在放锁段调用（持锁不做重活）。
static bool EtwQueryOwnerStamp(DWORD pid, ULONGLONG& ct, std::wstring& path) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    FILETIME crea, exit_t, kern, user;
    bool ok = GetProcessTimes(h, &crea, &exit_t, &kern, &user) != FALSE;
    if (ok) {
        ct = FtToUll(crea);
        wchar_t buf[512]; DWORD n = 512;
        if (QueryFullProcessImageNameW(h, 0, buf, &n)) path = buf;
    }
    CloseHandle(h);
    return ok;
}

void EtwCapture::ResetCumLocked(DWORD pid, ULONGLONG new_ct, const wchar_t* src,
                                const std::wstring& new_path) {
    auto it = m_cum.find(pid);
    if (it == m_cum.end()) return;
    Cum& c = it->second;
    LogLine(L"PID-REUSE reset pid=%lu old=%ls src=%ls", pid, c.name.c_str(), src);
    c = Cum{};            // 计数/基线/seen/name 全清；seen=false 下拍只立基线，无伪速度
    c.owner_ct = new_ct;  // 0 = 未知（procstart 钩子拿不到 ct），留待周期核对首见记录
    m_name_retry_ts.erase(pid);
    if (!new_path.empty()) {
        std::lock_guard<std::mutex> nlk(m_name_mutex);  // 锁序 m_mutex→m_name_mutex，与 GetStats/ProcName 同向
        m_path_cache[pid] = new_path;
        size_t p = new_path.find_last_of(L"\\/");
        if (p != std::wstring::npos) m_name_cache[pid] = new_path.substr(p + 1);
    }
}

std::vector<ProcTraffic> EtwCapture::GetStats(double interval_sec) {
    std::vector<ProcTraffic> out;
    if (interval_sec < 0.05) interval_sec = 0.05;

    // perf 行 nic=：每拍采样一次（放锁；GetIfEntry2 × 接口数，几十微秒）。放在锁之前，
    // 是为了让下面 LogPerfLocked 读到的网卡累计与本拍 ETW 字节窗口对齐。
    SampleNicBytes();

    // 三段式（持锁不做重活）：段1 持锁产出+收集待核对清单 → 段2 放锁
    // OpenProcess/GetProcessTimes/进程快照 → 段3 再持锁回写名字、判定换主并重置。
    // 段2 期间条目可能被消费线程新增/驱逐（kCumMax），段3 一律 find 不假设存在。
    // issue #23：名字解析（ProcName → 可能 CreateToolhelp32Snapshot）原先在段1 持
    // m_mutex 时同步做。OnEvent 每个事件都要这把锁，几千个 "<pid>" 条目的快照一轮
    // 就把 ETW 消费线程饿死 20 秒、丢数百万事件（本机复现）。现在段1 只收集清单。
    std::vector<DWORD> stamp_reqs;
    std::vector<DWORD> name_reqs;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        ULONGLONG gs_t0 = PnmNowUs();   // 持锁时长（诊断：状态行 gs_max_ms）
        ULONGLONG now = GetTickCount64();
        // perf 行 tick=：距上一次 GetStats 的间隔（= 刷新节拍实际间隔；统计线程被卡住时这里直接看出来）
        if (m_last_gs_tick) {
            ULONGLONG gap = now - m_last_gs_tick;
            if (m_tick_n == 0 || gap < m_tick_min_ms) m_tick_min_ms = gap;
            if (gap > m_tick_max_ms) m_tick_max_ms = gap;
            m_tick_n++;
        }
        m_last_gs_tick = now;
        for (auto& [pid, c] : m_cum) {
            c.idle_rounds++;

            ProcTraffic pt;
            pt.pid = pid;
            pt.bytes_sent = c.sent;
            pt.bytes_recv = c.recv;
            uint64_t ds = c.sent - c.prev_sent;
            uint64_t dr = c.recv - c.prev_recv;
            c.prev_sent = c.sent;
            c.prev_recv = c.recv;
            // First snapshot: only set the baseline - never report the cumulative
            // bytes as a delta (that produced a huge bogus speed on plugin start).
            if (!c.seen) {
                c.seen = true;
                pt.speed_up = 0;
                pt.speed_down = 0;
            } else {
                pt.speed_up = (double)ds / interval_sec;
                pt.speed_down = (double)dr / interval_sec;
            }
            pt.conn_count = 0;
            // Re-resolve when empty OR when the previous lookup failed ("<pid>"):
            // the failed placeholder must never become durable, otherwise an
            // exiting/protected process shows "<pid>" forever. Once a real name
            // is resolved it stays (survives process exit).
            // Backoff: a dead process can never resolve - don't burn a Toolhelp
            // snapshot every tick for it; retry at most every 30s.
            if (c.name.empty() || c.name[0] == L'<') {
                auto rit = m_name_retry_ts.find(pid);
                if (rit == m_name_retry_ts.end() || now - rit->second > 30000) {
                    // 预约本轮：无论段2 解析成败都 30 秒后再试（原来「失败才记」的语义
                    // 等价——成功后 c.name 有值，不再进这个分支）。结果在段3 回写。
                    m_name_retry_ts[pid] = now;
                    name_reqs.push_back(pid);
                }
            }
            pt.name = c.name;   // 本轮先用现有名字；段3 回写后同步更新 out（见下）
            pt.exe_path = ProcPath(pid);
            // Keep every process that has ever had traffic - never evict
            // (user request 2026-08-04: drop the idle-removal entirely)
            out.push_back(std::move(pt));

            // PID 复用检测点 B（周期核对清单收集）：
            // - 活跃窗内（60s 内有过流量）才核对，死条目不占名额
            // - owner_ct==0（首见，需记录）或距上次核对 ≥10s
            // - 每轮上限 32 条；先记账 ct_check_tick 防重入（查询失败也等下个周期）
            if (stamp_reqs.size() < kCtCheckBatch &&
                now - c.last_seen < kCtActiveWindowMs &&
                (c.owner_ct == 0 || now - c.ct_check_tick >= kCtCheckIntervalMs)) {
                stamp_reqs.push_back(pid);
                c.ct_check_tick = now;
            }
        }
        LogPeriodicLocked();   // 只格式化到 m_periodic_lines；文件写入在放锁后（见下）
        {
            uint64_t d = PnmNowUs() - gs_t0;
            if (d > m_gs_hold_us_max) m_gs_hold_us_max = d;
        }
        (void)now;
    }
    // 段1.5：放锁写调试日志（CreateFile/WriteFile/CloseHandle 是文件 IO，不持 m_mutex）。
    // 行里已带时间戳前缀与换行（PnmStampLogLine），直接走 WriteLogBody，不能再过 LogLine。
    if (s_debug_logs.load()) {
        std::vector<std::wstring> lines;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            lines.swap(m_periodic_lines);
        }
        for (const auto& l : lines) WriteLogBody(l.c_str(), l.size());
    } else {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_periodic_lines.clear();   // 开关中途关掉：丢掉残留，不留到下次开
    }

    // 段2：放锁查询（OpenProcess/GetProcessTimes/QueryFullProcessImageName/进程快照均为
    // 纯内核调用，但遵守持锁不做重活铁律放锁执行）
    struct NameRsp { DWORD pid; std::wstring name; };
    std::vector<NameRsp> name_rsps;
    for (DWORD pid : name_reqs) {
        NameRsp r{ pid, L"" };
        r.name = ProcName(pid);
        name_rsps.push_back(std::move(r));
    }
    struct StampRsp { DWORD pid; bool ok; ULONGLONG ct; std::wstring path; };
    std::vector<StampRsp> stamp_rsps;
    for (DWORD pid : stamp_reqs) {
        StampRsp r{ pid, false, 0, L"" };
        r.ok = EtwQueryOwnerStamp(pid, r.ct, r.path);
        stamp_rsps.push_back(r);
    }

    // 段3：再持锁回写与判定（检测点 C 首见记录在此合并：owner_ct==0 即记录）
    if (!name_rsps.empty() || !stamp_rsps.empty()) {
        std::lock_guard<std::mutex> lk(m_mutex);
        for (auto& r : name_rsps) {
            auto it = m_cum.find(r.pid);
            if (it == m_cum.end()) continue;                       // 已被驱逐
            Cum& c = it->second;
            if (!(c.name.empty() || c.name[0] == L'<')) continue;  // 别的路径已解析
            // 段2 期间若该 PID 换主（procstart 钩子 ResetCumLocked 后已缓存新主人的
            // 名字），以缓存为准，不让段2 的旧结果盖回去。ProcName 本身是实时查询，
            // 查询时 PID 属于谁就返回谁。
            std::wstring name = r.name;
            {
                std::lock_guard<std::mutex> nlk(m_name_mutex);  // 锁序 m_mutex→m_name_mutex
                auto cit = m_name_cache.find(r.pid);
                if (cit != m_name_cache.end()) name = cit->second;
            }
            c.name = name;
        }
        for (auto& r : stamp_rsps) {
            auto it = m_cum.find(r.pid);
            if (it == m_cum.end() || !r.ok) continue;  // 已被驱逐/查询失败：下轮再试
            Cum& c = it->second;
            if (c.owner_ct == 0) {
                c.owner_ct = r.ct;      // 首见记录：ct 即真主人（查询时主人活着）
            } else if (c.owner_ct != r.ct) {
                // 换主：重置累计并刷新缓存（new_path 即新主人权威路径）
                ResetCumLocked(r.pid, r.ct, L"periodic", r.path);
            }
            // owner_ct == r.ct：同一主人，无事
        }
    }
    // 本轮输出同步新名字：新进程第一次进列表时不先闪一拍 "<pid>"（out 是局部变量，无需锁）
    for (auto& r : name_rsps) {
        if (r.name.empty() || r.name[0] == L'<') continue;
        for (auto& pt : out) {
            if (pt.pid == r.pid && (pt.name.empty() || pt.name[0] == L'<')) {
                std::lock_guard<std::mutex> nlk(m_name_mutex);
                auto cit = m_name_cache.find(r.pid);
                pt.name = (cit != m_name_cache.end()) ? cit->second : r.name;
                break;
            }
        }
    }
    // 段4：放锁读 ETW 会话的 EventsLost（issue #23：此前从未读过，分不清「事件被丢」
    // 和「内核没给」）。5 秒一次，与调试日志开关无关——悬浮窗提示要用。
    QueryEventsLost();
    // ENV 行：调试日志开着且会话在跑时构建；连接状态 / 会话层变了（key 变）就重建，
    // 下一条状态行前再输出一次。含一次进程快照计时与会话枚举，放锁。
    if (s_debug_logs.load() && IsRunning()) {
        wchar_t cs[64];
        GetConnState(cs, 64);
        std::wstring key = cs;
        key += m_own_syslogger.load() ? L"|L1" : L"|L2";
        if (key != m_env_key) BuildEnvLine(key);
    }
    return out;
}

std::wstring EtwCapture::ProcName(DWORD pid) {
    std::lock_guard<std::mutex> lk(m_name_mutex);
    auto it = m_name_cache.find(pid);
    if (it != m_name_cache.end()) return it->second;
    std::wstring name;
    bool gone = false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) {
        wchar_t buf[512]; DWORD n = 512;
        if (QueryFullProcessImageNameW(h, 0, buf, &n)) {
            std::wstring full = buf;
            size_t p = full.find_last_of(L"\\/");
            name = (p != std::wstring::npos) ? full.substr(p + 1) : full;
            m_path_cache[pid] = full;
        }
        CloseHandle(h);
    } else if (::GetLastError() == ERROR_INVALID_PARAMETER) {   // 必须带 ::：类里有同名成员 GetLastError()
        // issue #23：内核 CID 表里没有这个 PID = 进程已不存在。Toolhelp 快照枚举的
        // 也是同一张表，里面同样不会有它。这一步原先对每个 "<pid>" 死条目每 30 秒
        // 重做一次全系统进程快照（持 m_mutex，本机 5~8 ms/次），几千个条目就把 ETW
        // 消费线程饿死。
        gone = true;
    }
    if (name.empty() && !gone) {
        // Generic fallback via Toolhelp snapshot: covers System (pid 4),
        // Registry, protected/system processes that have no accessible image
        // path - no hardcoded PID special-casing needed. 进程存在但打不开
        // (ERROR_ACCESS_DENIED) 或 QueryFullProcessImageName 失败才走到这里。
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe = { sizeof(pe) };
            if (Process32FirstW(snap, &pe)) {
                do {
                    if (pe.th32ProcessID == pid) { name = pe.szExeFile; break; }
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
    }
    if (name.empty()) name = L"<" + std::to_wstring(pid) + L">";
    // Never cache a failed lookup ("<pid>"): the process may be briefly
    // unqueryable (exiting / protected) - re-resolve on next call so the
    // real name appears once it is resolvable. The durable name lives in
    // Cum::name (set by GetStats), so it survives process exit.
    if (!name.empty() && name[0] != L'<') m_name_cache[pid] = name;
    return name;
}

std::wstring EtwCapture::ProcPath(DWORD pid) {
    std::lock_guard<std::mutex> lk(m_name_mutex);
    auto it = m_path_cache.find(pid);
    if (it != m_path_cache.end()) return it->second;
    return L"";
}

// 读当前自建会话的 EventsLost（issue #23：此前从未读过，排查时分不清「事件被内核
// 丢了」和「内核没产生/没投递」）。放锁调用；QUERY 是一次系统调用，5 秒节流；
// 与调试日志开关无关——悬浮窗提示（HasRecentEventLoss）要用。
// 用会话名而不是句柄：m_own_session_handle 由消费线程写，这里跨线程读；名字是常量。
void EtwCapture::QueryEventsLost() {
    ULONGLONG now = GetTickCount64();
    if (now - m_lost_query_tick < 5000) return;
    m_lost_query_tick = now;
    if (!m_own_session.load()) return;   // 会话没在跑：保留上次数值，不标失效
    BYTE qb[sizeof(EVENT_TRACE_PROPERTIES) + 128 * sizeof(wchar_t)] = {};
    auto* qp = (EVENT_TRACE_PROPERTIES*)qb;
    qp->Wnode.BufferSize = sizeof(qb);
    const wchar_t* name = m_own_syslogger.load() ? kSessionName : KERNEL_LOGGER_NAMEW;
    if (ControlTraceW(0, name, qp, EVENT_TRACE_CONTROL_QUERY) != ERROR_SUCCESS) {
        m_lost_query_ok.store(false);    // 非提权 / 会话刚停：数值不可用
        return;
    }
    m_etw_buffers = qp->NumberOfBuffers;
    m_etw_free_buffers = qp->FreeBuffers;
    uint32_t lost = qp->EventsLost;
    m_lost_query_ok.store(true);
    uint32_t prev = m_events_lost.exchange(lost);
    // 增量：正常 lost >= prev；lost < prev = 会话重连后新会话从头计数，把 prev 当 0
    uint32_t delta = (lost >= prev) ? (lost - prev) : lost;
    if (delta > 0) {
        m_lost_grow_tick.store(now);
        LogLine(L"EVENTS-LOST +%lu (total %lu) buffers=%lu free=%lu - 内核丢事件，进程网速偏低；"
                L"常见原因：消费线程被阻塞、缓冲区不足",
                delta, lost, qp->NumberOfBuffers, qp->FreeBuffers);
    }
}

// ------------------------------------------------------------
// Physical-adapter filtering (call with m_mutex held)
// ------------------------------------------------------------

static bool NameHasVirtualKeyword(const std::wstring& lower) {
    static const wchar_t* kw[] = {
        L"tun", L"tap", L"mihomo", L"clash", L"vpn", L"wireguard",
        L"virtual", L"loopback", L"wintun", L"tailscale", L"zerotier", nullptr
    };
    for (int i = 0; kw[i]; i++) {
        if (lower.find(kw[i]) != std::wstring::npos) return true;
    }
    return false;
}

void EtwCapture::RefreshIfaceIpsLocked() {
    m_phys.v4.clear(); m_phys.v6.clear();
    m_virt.v4.clear(); m_virt.v6.clear();
    m_nic_cand.clear();

    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG bufsize = 0;
    GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, nullptr, &bufsize);
    if (bufsize == 0 || bufsize > 4 * 1024 * 1024) {
        m_phys.refreshed = GetTickCount64();
        LogLine(L"GetAdaptersAddresses size probe failed (buf=%lu)", bufsize);
        return;
    }
    std::vector<BYTE> buf(bufsize);
    auto* head = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, head, &bufsize) != ERROR_SUCCESS) {
        m_phys.refreshed = GetTickCount64();
        LogLine(L"GetAdaptersAddresses failed err=%lu", ::GetLastError());
        return;
    }
    for (IP_ADAPTER_ADDRESSES* ad = head; ad; ad = ad->Next) {
        if (ad->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        std::wstring nm;
        if (ad->FriendlyName) nm += ad->FriendlyName;
        if (ad->Description) { nm += L" "; nm += ad->Description; }
        for (auto& c : nm) c = (wchar_t)towlower(c);
        bool virt = NameHasVirtualKeyword(nm);
        // perf 行 nic= 的候选接口：非虚拟（名字判定）。Hyper-V vEthernet 这类软件交换机
        // 名字里没有虚拟关键字，会进候选；SampleNicBytes 按 HardwareInterface 再筛一遍。
        if (!virt && ad->IfIndex != 0) m_nic_cand.push_back(ad->IfIndex);
        for (IP_ADAPTER_UNICAST_ADDRESS* ua = ad->FirstUnicastAddress; ua; ua = ua->Next) {
            if (!ua->Address.lpSockaddr) continue;
            if (ua->Address.lpSockaddr->sa_family == AF_INET) {
                uint32_t x;
                memcpy(&x, &((sockaddr_in*)ua->Address.lpSockaddr)->sin_addr, 4);
                (virt ? m_virt.v4 : m_phys.v4).push_back(x);
                if (virt) {
                    // also record the subnet (OnLinkPrefixLength) so TUN-side
                    // fake-ip addresses in the same range get filtered too
                    uint8_t pre = (uint8_t)ua->OnLinkPrefixLength;
                    if (pre == 0 || pre > 32) pre = 32;
                    uint8_t net[4]; memcpy(net, &x, 4);
                    uint32_t full = pre / 8, rem = pre % 8;
                    for (uint32_t i = full; i < 4; i++) net[i] = 0;
                    if (rem) net[full] = (uint8_t)(net[full] & (0xFF << (8 - rem)));
                    uint32_t nv; memcpy(&nv, net, 4);
                    m_virt.subnets_v4.push_back({ nv, pre });
                }
            } else if (ua->Address.lpSockaddr->sa_family == AF_INET6) {
                std::vector<uint8_t> b(16);
                memcpy(b.data(), &((sockaddr_in6*)ua->Address.lpSockaddr)->sin6_addr, 16);
                (virt ? m_virt.v6 : m_phys.v6).push_back(std::move(b));
            }
        }
    }
    m_phys.refreshed = GetTickCount64();
}

void EtwCapture::LogPeriodicLocked() {
    // 日志关闭时整段跳过：m_cum 遍历拼 procs、地址集合格式化只服务日志，
    // 拼完也会被 LogLine 的开关挡回——直接白干。
    // issue #23 起本函数只格式化（结果进 m_periodic_lines），文件 IO 由 GetStats 放锁后做。
    if (!s_debug_logs.load()) return;
    ULONGLONG tnow = GetTickCount64();
    if (tnow - m_last_log_tick < 5000) return;
    m_last_log_tick = tnow;

    // ENV 行：构建好后在下一条状态行之前输出一次
    if (!m_env_line.empty() && !m_env_logged) {
        m_periodic_lines.push_back(m_env_line);
        m_env_logged = true;
    }

    wchar_t phys[256] = L"", virt[256] = L"";
    auto fmt4 = [](wchar_t* dst, size_t cap, const std::vector<uint32_t>& v) {
        for (size_t i = 0; i < v.size() && i < 6; i++) {
            const uint8_t* b = (const uint8_t*)&v[i];
            wchar_t t[32];
            swprintf_s(t, 32, i ? L",%u.%u.%u.%u" : L"%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
            if (wcslen(dst) + wcslen(t) >= cap - 8) break;
            wcscat_s(dst, cap, t);
        }
    };
    fmt4(phys, 256, m_phys.v4);
    fmt4(virt, 256, m_virt.v4);
    if (m_phys.v4.empty()) wcscat_s(phys, 256, L"(none)");
    if (m_virt.v4.empty()) wcscat_s(virt, 256, L"(none)");

    wchar_t sk[512] = L"", sf[512] = L"";
    auto fmt_set = [](wchar_t* dst, size_t cap, const std::set<uint32_t>& s) {
        int n = 0;
        for (auto v : s) {
            if (n >= 8) { if (wcslen(dst) + 4 < cap) wcscat_s(dst, cap, L"..."); break; }
            const uint8_t* b = (const uint8_t*)&v;
            wchar_t t[32];
            swprintf_s(t, 32, n ? L",%u.%u.%u.%u" : L"%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
            if (wcslen(dst) + wcslen(t) >= cap - 8) break;
            wcscat_s(dst, cap, t); n++;
        }
    };
    fmt_set(sk, 512, m_samp_kept);
    fmt_set(sf, 512, m_samp_filt);
    m_samp_kept.clear();
    m_samp_filt.clear();

    wchar_t pids[512] = L"";
    // unres 单独走全表：下面 procs 列表拼满 480 字符就 break，不能顺带做统计
    size_t unresolved = 0;
    for (auto& [pid, c] : m_cum) {
        if (c.name.empty() || c.name[0] == L'<') unresolved++;
    }
    for (auto& [pid, c] : m_cum) {
        wchar_t t[128];
        // 用条目上已有的名字，不在这里调 ProcName：那会在持锁状态下做进程查询
        // （OpenProcess / 全系统快照），且绕过了 GetStats 的 30 秒 backoff。
        const wchar_t* nm = c.name.empty() ? L"?" : c.name.c_str();
        swprintf_s(t, 128, L"%.96ls(%lu) ", nm, pid);
        if (wcslen(pids) + wcslen(t) >= 480) break;
        wcscat_s(pids, 512, t);
    }

    // dump resolved shapes every 30s (offsets tell us which layout is real)
    if (tnow - m_last_shape_tick >= 30000) {
        m_last_shape_tick = tnow;
        wchar_t sd[1600] = L"";
        for (auto& [k, si] : m_shapes) {
            if (!si.offsets_ok) continue;
            // TcpIp + UdpIp 两个 classic GUID 与 manifest TCPIP；opcode 10/11（v4）26/27（v6，本机
            // TDH 实测）42/43（老文档里 v6 的值，一并保留）。原先只看 TcpIp 的 10/11/42/43，
            // IPv6 与 UDP 的形态从没显示过。
            if (k.p1 != 0x9a280ac0 && k.p1 != 0xbf3a50c5 && k.p1 != 0x7dd42a49) continue;
            if (k.opcode != 10 && k.opcode != 11 && k.opcode != 26 && k.opcode != 27 &&
                k.opcode != 42 && k.opcode != 43) continue;
            wchar_t t[200];
            swprintf_s(t, 200, L"{p1=%08x op=%u id=%u dir=%d po=%u so=%u do=%u sl=%u dl=%u} ",
                       k.p1, k.opcode, k.id, si.dir, si.pid_off, si.saddr_off,
                       si.daddr_off, si.saddr_len, si.daddr_len);
            if (wcslen(sd) + wcslen(t) >= 1500) break;
            wcscat_s(sd, 1600, t);
        }
        std::wstring line = L"SHAPES: ";
        line += sd;
        PnmStampLogLine(line);
        m_periodic_lines.push_back(std::move(line));
    }

    wchar_t wd[1600] = L"";
    for (auto& w : m_samp_weird) {
        const uint8_t* b = (const uint8_t*)&w.addr;
        wchar_t t[200];
        swprintf_s(t, 200, L"{p1=%08x t=%u op=%u id=%u v=%u dir=%d pid=%lu addr=%u.%u.%u.%u} ",
                   w.p1, w.task, w.opcode, w.id, w.version, w.dir, w.pid,
                   b[0], b[1], b[2], b[3]);
        if (wcslen(wd) + wcslen(t) >= 1500) break;
        wcscat_s(wd, 1600, t);
    }
    m_samp_weird.clear();

    wchar_t conn_st[64] = L"";
    GetConnState(conn_st, 64);
    // lost=：ETW 会话报告的累计丢事件数（QueryEventsLost 每 5 秒读一次，issue #23 前从未读过）；
    // 括号里是自上一条状态行以来的增量。unres=：名字未解析的条目数（它们每 30 秒重试一次）。
    {
        uint32_t lost_now = m_events_lost.load();
        uint32_t lost_prev = m_lost_at_last_log;
        m_lost_at_last_log = lost_now;
        // 4096：各字段上限之和（phys 256 + virt 256 + 两地址集 1024 + procs 512 + weird 1600 + 固定段）
        // 约 3850，LogLine 的 2048 会截断
        wchar_t line[4096];
        int n = _snwprintf_s(line, 4096, _TRUNCATE,
            L"conn=%s total=%llu net=%llu filt=%llu kept=%llu cum=%zu unres=%zu lost=%lu(+%lu) "
            L"gs_max_ms=%llu phys=[%s] virt=[%s] keptAddrs=[%s] filtAddrs=[%s] procs=%s weird=%s "
            L"tcpU=%lluB/%lluev tcpD=%lluB/%lluev udpU=%lluB/%lluev udpD=%lluB/%lluev",
            conn_st, m_ev_total, m_ev_net, m_ev_filt_addr, m_ev_kept,
            m_cum.size(), unresolved,
            lost_now, m_lost_query_ok ? (lost_now >= lost_prev ? lost_now - lost_prev : lost_now) : 0,
            (unsigned long long)(m_gs_hold_us_max / 1000),
            phys, virt, sk, sf, pids, wd,
            m_tcp_send_b, m_tcp_send_ev, m_tcp_recv_b, m_tcp_recv_ev,
            m_udp_send_b, m_udp_send_ev, m_udp_recv_b, m_udp_recv_ev);
        // _snwprintf_s 配 _TRUNCATE：被截断时内容已写入（NUL 结尾）但返回 -1，不能当失败丢掉
        if (n < 0 || n > 4096) n = (int)wcsnlen_s(line, 4096);
        std::wstring s(line, (size_t)n);
        if (!m_lost_query_ok) s += L" lost=n/a";
        PnmStampLogLine(s);
        m_periodic_lines.push_back(std::move(s));
    }
    // perf 行紧跟 conn 行；要用本窗口的 tcp/udp 字节算 ETW 速率，必须在下面清零之前
    LogPerfLocked();
    m_gs_hold_us_max = 0;
    m_tcp_send_ev = 0; m_tcp_send_b = 0;
    m_tcp_recv_ev = 0; m_tcp_recv_b = 0;
    m_udp_send_ev = 0; m_udp_send_b = 0;
    m_udp_recv_ev = 0; m_udp_recv_b = 0;
}

void EtwCapture::SetBuildInfo(const wchar_t* version, int tick_ms) {
    std::lock_guard<std::mutex> lk(s_build_mutex);
    if (version && version[0]) s_build_ver = version;
    s_build_tick_ms = tick_ms;
}

// perf 行 nic=：硬件网卡收发字节累计。GetStats 每拍调一次（锁外）；候选接口索引来自
// RefreshIfaceIpsLocked（持锁取一份拷贝），逐个 GetIfEntry2（IP Helper，微秒级），
// 只累加 HardwareInterface=1 的——Hyper-V vEthernet 这类软件交换机的计数与物理网卡重叠。
void EtwCapture::SampleNicBytes() {
    std::vector<ULONG> cand;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        cand = m_nic_cand;
    }
    std::map<ULONG, std::pair<uint64_t, uint64_t>> acc;
    for (ULONG idx : cand) {
        MIB_IF_ROW2 row;
        memset(&row, 0, sizeof(row));
        row.InterfaceIndex = idx;
        if (GetIfEntry2(&row) != NOERROR) continue;                        // 接口已消失
        if (!row.InterfaceAndOperStatusFlags.HardwareInterface) continue;  // 软件接口
        acc[idx] = { row.InOctets, row.OutOctets };
    }
    std::lock_guard<std::mutex> lk(m_mutex);
    m_nic_acc.swap(acc);
    m_nic_ok = !m_nic_acc.empty();
    if (m_nic_ok) {
        uint64_t rx = 0, tx = 0;
        for (auto& [i, v] : m_nic_acc) { rx += v.first; tx += v.second; }
        m_nic_rx_b = rx; m_nic_tx_b = tx;
    }
}

// ENV 行：启动环境一次性记录（系统 / CPU / 提权 / 会话层 / 缓冲参数 / 刷新设置 / 进程快照
// 基准耗时 / Power Throttling / 系统里的全部 ETW 会话）。key = 连接状态 + 会话层，变了就重建。
// 放锁调用；全是只读查询，最重的是一次进程快照（本机 5~8 ms，EDR 挂钩下更长——这个数
// 就是 GetStats 持锁快照风暴的门槛系数）。
void EtwCapture::BuildEnvLine(const std::wstring& key) {
    std::wstring ver;
    int tick_ms = 0;
    {
        std::lock_guard<std::mutex> lk(s_build_mutex);
        ver = s_build_ver; tick_ms = s_build_tick_ms;
    }
    // OS 版本（RtlGetVersion 非文档化静态链接目标，动态取）
    RTL_OSVERSIONINFOW vi = { sizeof(vi) };
    typedef LONG(WINAPI* PFN_RtlGetVersion)(PRTL_OSVERSIONINFOW);
    auto rtl = (PFN_RtlGetVersion)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    if (!rtl || rtl(&vi) != 0) { RTL_OSVERSIONINFOW z = { sizeof(z) }; vi = z; }
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    // CPU 型号（注册表，只读；首尾空白裁掉）
    std::wstring cpu = L"?";
    {
        wchar_t buf[128] = L"";
        DWORD cb = sizeof(buf);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                         L"ProcessorNameString", RRF_RT_REG_SZ, nullptr, buf, &cb) == ERROR_SUCCESS) {
            buf[127] = 0;
            cpu = buf;
            size_t a = cpu.find_first_not_of(L" \t");
            size_t b = cpu.find_last_not_of(L" \t");
            cpu = (a == std::wstring::npos) ? L"?" : cpu.substr(a, b - a + 1);
        }
    }
    // 是否提权（TokenElevation）
    BOOL elev = FALSE;
    {
        HANDLE tok = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
            TOKEN_ELEVATION e; DWORD ret = 0;
            if (GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &ret)) elev = e.TokenIsElevated;
            CloseHandle(tok);
        }
    }
    // Power Throttling（Win8+ API，动态取；Win7 没有记 n/a）。ControlMask 位说明进程被节流。
    std::wstring pt = L"n/a";
    {
        typedef BOOL(WINAPI* PFN_GetProcessInformation)(HANDLE, INT, LPVOID, DWORD);
        auto gpi = (PFN_GetProcessInformation)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetProcessInformation");
        if (gpi) {
            PROCESS_POWER_THROTTLING_STATE ps;
            memset(&ps, 0, sizeof(ps));
            ps.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
            if (gpi(GetCurrentProcess(), (INT)ProcessPowerThrottling, &ps, sizeof(ps)))
                pt = L"ctl" + std::to_wstring(ps.ControlMask) + L"/st" + std::to_wstring(ps.StateMask);
        }
    }
    // 进程快照基准耗时
    ULONGLONG snap_us = 0;
    {
        ULONGLONG t0 = PnmNowUs();
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        snap_us = PnmNowUs() - t0;
        if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
    }
    // 系统里的 ETW 会话（QueryAllTraces：提权下列得出；非提权 ERROR_ACCESS_DENIED）
    std::wstring sessions;
    {
        ULONG need = 0;
        ULONG rc = QueryAllTracesW(nullptr, 0, &need);
        if (need > 0 && need < 256) {
            std::vector<std::vector<BYTE>> bufs(need);
            std::vector<PEVENT_TRACE_PROPERTIES> ptrs(need);
            for (ULONG i = 0; i < need; i++) {
                bufs[i].assign(sizeof(EVENT_TRACE_PROPERTIES) + 256 * sizeof(wchar_t), 0);
                auto* p = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(bufs[i].data());
                p->Wnode.BufferSize = (ULONG)bufs[i].size();
                ptrs[i] = p;
            }
            ULONG got = 0;
            rc = QueryAllTracesW(ptrs.data(), need, &got);
            bool trunc = false;
            for (ULONG i = 0; rc == ERROR_SUCCESS && i < got; i++) {
                auto* p = ptrs[i];
                if (!p->LoggerNameOffset) continue;
                bufs[i][bufs[i].size() - 1] = 0;   // 名字保证 NUL 结尾
                bufs[i][bufs[i].size() - 2] = 0;
                const wchar_t* nm = (const wchar_t*)(bufs[i].data() + p->LoggerNameOffset);
                // 会话名总长限 600：一台机器几十个会话，不限制会把 ENV 行撑爆
                if (sessions.size() + wcslen(nm) + 1 > 600) { trunc = true; break; }
                if (!sessions.empty()) sessions += L",";
                sessions += nm;
            }
            if (trunc) sessions += L",...";
        }
        if (sessions.empty())
            sessions = (rc == ERROR_SUCCESS) ? L"(none)" : L"n/a(err=" + std::to_wstring(rc) + L")";
    }

    const bool l1 = m_own_syslogger.load();
    wchar_t line[1024];
    int n = _snwprintf_s(line, 1024, _TRUNCATE,
        L"ENV ver=%ls dll=%ubits os=%lu.%lu.%lu cpus=%lu cpu=\"%ls\" elev=%d layer=%ls session=%ls "
        L"buf=%luKB min=%lu max=%lu flush=%lus tick_set=%dms snap_us=%llu pt=%ls sessions=[%ls]",
        ver.empty() ? L"?" : ver.c_str(), (unsigned)(sizeof(void*) * 8),
        vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber,
        (unsigned long)si.dwNumberOfProcessors, cpu.c_str(), elev ? 1 : 0,
        l1 ? L"L1" : L"L2", l1 ? kSessionName : KERNEL_LOGGER_NAMEW,
        kEtwBufKb, kEtwMinBuf, kEtwMaxBuf, kEtwFlushS, tick_ms,
        (unsigned long long)snap_us, pt.c_str(), sessions.c_str());
    // _snwprintf_s 配 _TRUNCATE：被截断时内容已写入（NUL 结尾）但返回 -1，不能当失败丢掉
    if (n < 0 || n > 1024) n = (int)wcsnlen_s(line, 1024);
    std::wstring s(line, (size_t)n);
    PnmStampLogLine(s);
    m_env_line = std::move(s);
    m_env_key = key;
    m_env_logged = false;
}

// perf 行：每 5 秒一条，紧跟 conn 行。持锁调用（统计线程）；窗口统计在此读清零。
//   nic_rx/nic_tx   硬件网卡收发字节速率（含帧头、全部协议；不含回环）
//   etw_rx/etw_tx   conn 行同窗口的 tcpD+udpD / tcpU+udpU（kept 口径的 payload）
//   cover_rx        etw_rx / nic_rx：接近 1（本机满速下载实测 0.97~1.07）。只剩零头（issue #23 的
//                  1/12 ≈ 0.08）就是事件没到——lost= 不涨时只有它能发现「内核没给」。事件比网卡
//                  晚约一个 lat 到达，流量起止处的窗口会偏一成上下；网卡速率低于 0.1 MB/s 时不算（-1）
//   lat_us          事件时间戳 → 回调入口。**基线由 FlushTimer 决定**：内核按这个周期刷新
//                  缓冲区，空闲时事件平均等 1.5 个周期、最多 2 个周期才到消费者（本机实测
//                  FlushTimer 1s → avg 1.6s / max 2.0~2.5s；3s → avg 4.6s / max 6.0s）。高事件率
//                  下缓冲区按「满」刷新，lat 反而更小。lat_base = 2×FlushTimer，超过它才是排队
//   wait_us         回调入口 → 拿到 m_mutex（被统计线程挡了多久）
//   cb_us           回调入口 → 离开（含 wait；cb-wait 大 = 回调自身慢。会话刚起的前几秒有一次
//                  TDH 首次解析，单事件可达 ~90 ms，属启动开销）
//   n               计时样本数   tick_ms  GetStats 间隔 min/max/次数
//   ps              进程启动事件数/平均处理耗时   v6  IPv6 事件数
void EtwCapture::LogPerfLocked() {
    ULONGLONG tnow = GetTickCount64();
    wchar_t nic[192] = L"nic=n/a";
    if (m_nic_ok && m_nic_mark_tick && tnow > m_nic_mark_tick &&
        m_nic_rx_b >= m_nic_mark_rx && m_nic_tx_b >= m_nic_mark_tx) {
        double sec = (double)(tnow - m_nic_mark_tick) / 1000.0;
        double rx = (double)(m_nic_rx_b - m_nic_mark_rx) / 1048576.0 / sec;
        double tx = (double)(m_nic_tx_b - m_nic_mark_tx) / 1048576.0 / sec;
        double etw_rx = (double)(m_tcp_recv_b + m_udp_recv_b) / 1048576.0 / sec;
        double etw_tx = (double)(m_tcp_send_b + m_udp_send_b) / 1048576.0 / sec;
        swprintf_s(nic, 192, L"nic_rx=%.2f nic_tx=%.2f etw_rx=%.2f etw_tx=%.2f MB/s cover_rx=%.3f",
                   rx, tx, etw_rx, etw_tx, rx > 0.1 ? etw_rx / rx : -1.0);
    }
    uint64_t ps_n = m_ps_n.exchange(0), ps_us = m_ps_sum_us.exchange(0);
    wchar_t line[512];
    int len = _snwprintf_s(line, 512, _TRUNCATE,
        L"perf %ls lat_us avg=%.2f max=%llu base=%llu wait_us avg=%.2f max=%llu cb_us avg=%.2f max=%llu n=%llu "
        L"tick_ms min=%llu max=%llu n=%u ps=%llu/%.1fus v6=%llu",
        nic,
        m_lat_n ? (double)m_lat_sum_us / (double)m_lat_n : 0.0, (unsigned long long)m_lat_max_us,
        (unsigned long long)kEtwFlushS * 2000000ULL,
        m_t_n ? (double)m_wait_sum_us / (double)m_t_n : 0.0, (unsigned long long)m_wait_max_us,
        m_t_n ? (double)m_cb_sum_us / (double)m_t_n : 0.0, (unsigned long long)m_cb_max_us,
        (unsigned long long)m_t_n,
        (unsigned long long)m_tick_min_ms, (unsigned long long)m_tick_max_ms, (unsigned)m_tick_n,
        (unsigned long long)ps_n, ps_n ? (double)ps_us / (double)ps_n : 0.0,
        (unsigned long long)m_ev_v6);
    if (len < 0 || len > 512) len = (int)wcsnlen_s(line, 512);
    std::wstring s(line, (size_t)len);
    PnmStampLogLine(s);
    m_periodic_lines.push_back(std::move(s));

    m_t_n = 0;
    m_lat_sum_us = 0; m_lat_max_us = 0; m_lat_n = 0;
    m_wait_sum_us = 0; m_wait_max_us = 0;
    m_cb_sum_us = 0; m_cb_max_us = 0;
    m_tick_min_ms = 0; m_tick_max_ms = 0; m_tick_n = 0;
    m_ev_v6 = 0;
    // 基准只在拿到过硬件接口时才立：首拍候选列表可能还空着（接口列表要等首个网络事件才
    // 刷新），那时累计值是 0，立了基准下一窗口就会把开机以来的全部累计当成 5 秒的量。
    if (m_nic_ok) { m_nic_mark_rx = m_nic_rx_b; m_nic_mark_tx = m_nic_tx_b; m_nic_mark_tick = tnow; }
}

bool EtwCapture::SkipByLocalAddr(const BYTE* ud, USHORT ulen, const ShapeInfo& si) {
    // Does a 4-byte address (network byte order) belong to a virtual/TUN subnet?
    auto in_virt = [this](uint32_t x) -> bool {
        for (auto p : m_virt.v4) if (p == x) return true;
        const uint8_t* a4 = (const uint8_t*)&x;
        for (auto& [nv, pre] : m_virt.subnets_v4) {
            if (pre == 0 || pre >= 32) continue;
            const uint8_t* nb = (const uint8_t*)&nv;
            uint32_t full = pre / 8, rem = pre % 8;
            bool in = true;
            for (uint32_t i = 0; i < full && in; i++) if (a4[i] != nb[i]) in = false;
            if (in && rem) {
                uint8_t mask = (uint8_t)(0xFF << (8 - rem));
                if ((a4[full] & mask) != (nb[full] & mask)) in = false;
            }
            if (in) return true;
        }
        return false;
    };

    // Primary path: BOTH endpoints parsed. Skip when EITHER endpoint is in a
    // virtual/TUN subnet. TUN-side events always have one endpoint in the
    // virtual range; physical-side events never do. This is layout-agnostic:
    // the classic provider's saddr/daddr byte order contradicts its TDH
    // schema, so we cannot trust a single "local" field.
    if (si.saddr_len == 4 && si.daddr_len == 4 &&
        ulen >= (USHORT)(si.saddr_off + 4) && ulen >= (USHORT)(si.daddr_off + 4)) {
        uint32_t a, b;
        memcpy(&a, ud + si.saddr_off, 4);
        memcpy(&b, ud + si.daddr_off, 4);
        const uint8_t* pa = (const uint8_t*)&a;
        const uint8_t* pb = (const uint8_t*)&b;
        if (pa[0] == 127 || pb[0] == 127) return true;   // loopback
        return in_virt(a) || in_virt(b);
    }

    // Fallback: only one endpoint parsed - keep old local-addr semantics.
    uint32_t off, len;
    if (si.dir == 1) { off = si.saddr_off; len = si.saddr_len; }
    else             { off = si.daddr_off; len = si.daddr_len; }
    if (len == 0 || ulen < (USHORT)(off + len)) return false;      // unknown -> keep
    const BYTE* a = ud + off;
    if (len == 4 && a[0] == 127) return true;                      // loopback
    if (len == 16) {
        bool is_loop = true;
        for (int i = 0; i < 15; i++) if (a[i] != 0) { is_loop = false; break; }
        if (is_loop && a[15] == 1) return true;
        return false;   // IPv6 not subnetted yet - keep
    }
    if (len == 4) {
        uint32_t x; memcpy(&x, a, 4);
        return in_virt(x);
    }
    return false;
}
