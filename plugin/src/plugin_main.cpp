#include "plugin_main.h"
#include "utils.h"
#include "ip_geo.h"
#include "i18n.h"
#include "opacity_preview.h"
#include <algorithm>
#include <process.h>   // _beginthreadex（退出前先停：停会话放工作线程）
#include <shellapi.h>
#include <dbghelp.h>
#include <commctrl.h>

#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "comctl32.lib")   // trackbar（msctls_trackbar32）+ InitCommonControlsEx

// From tooltip_popup.cpp DllMain - DLL's HINSTANCE
extern HINSTANCE s_dll_hinst;

// Crash-dump switch (issue #20; settings.json "crash_dump", default ON).
// Read by PnmCrashHandler on the crash path: lock-free load only.
static std::atomic<bool> g_crash_dump{ true };

// Registration handle of PnmCrashHandler in the process-wide vectored list
// (nullptr = not installed). Kept so the hook can be removed by handle on
// explicit FreeLibrary - see PnmRemoveCrashHooks.
static PVOID g_crash_veh = nullptr;

// ---- crash diagnostics: write crash.log + minidump on a serious exception ----
// Registered as a vectored handler only (first chance, any thread).
static LONG WINAPI PnmCrashHandler(EXCEPTION_POINTERS* ep) {
    // Only dump real crashes - ignore benign first-chance/debug exceptions
    // such as 0x40010006 (DBG_PRINTEXCEPTION) that VEH sees on every debug print.
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    static const DWORD serious[] = {
        0xC0000005,  // access violation
        0xC000001D,  // illegal instruction
        0xC000008C,  // array bounds exceeded
        0xC0000094,  // integer divide by zero
        0xC00000FD,  // stack overflow
        0xC0000374,  // heap corruption
        0xC0000409,  // stack buffer overrun / failfast
        0xC0000139,  // entry point not found
        0xC0000135,  // dll not found
        0xC0000142,  // dll init failed
    };
    bool serious_crash = false;
    for (DWORD c : serious) if (code == c) { serious_crash = true; break; }
    if (!serious_crash) return EXCEPTION_CONTINUE_SEARCH;

    // De-dupe: same code+address within 10s (VEH fires first-chance too)
    static DWORD s_last_code = 0;
    static void* s_last_addr = nullptr;
    static ULONGLONG s_last_tick = 0;
    ULONGLONG now = GetTickCount64();
    if (code == s_last_code && ep->ExceptionRecord->ExceptionAddress == s_last_addr &&
        now - s_last_tick < 10000)
        return EXCEPTION_CONTINUE_SEARCH;
    s_last_code = code;
    s_last_addr = ep->ExceptionRecord->ExceptionAddress;
    s_last_tick = now;

    // ---- 1) crash.log FIRST (pure Win32, zero CRT) ----
    // The ORIGINAL exception must be captured before MiniDumpWriteDump:
    // dbghelp re-enters its own CRT during failfast and can failfast again,
    // losing everything (2026-08-05 dev-machine: WER only saw the 2nd
    // failfast inside this handler - crash.log/crash.dmp never landed).
    void* stack[24] = {};
    USHORT nstack = CaptureStackBackTrace(2, 24, stack, nullptr);
    // zero-CRT hex/decimal helpers (pure arithmetic)
    auto hexw = [](wchar_t* out, unsigned long long v, int nd) {
        for (int i = nd - 1; i >= 0; i--) { out[i] = L"0123456789abcdef"[v & 0xF]; v >>= 4; }
        out[nd] = 0;
    };
    auto decw = [](wchar_t* out, unsigned long long v) {
        wchar_t tmp[24]; int i = 0;
        if (v == 0) tmp[i++] = L'0';
        while (v && i < 23) { tmp[i++] = L"0123456789"[v % 10]; v /= 10; }
        for (int j = 0; j < i; j++) out[j] = tmp[i - 1 - j];
        out[i] = 0;
    };
    wchar_t dir[MAX_PATH] = L"";
    if (PNM_GetDebugDir(dir, MAX_PATH)) {
        size_t dlen = wcslen(dir);
        // <dir>\crash.log (manual concat - no CRT)
        static const wchar_t lsuf[] = L"\\crash.log";
        size_t llen = (sizeof(lsuf) / sizeof(wchar_t)) - 1;
        if (dlen + llen < MAX_PATH) {
            wchar_t logpath[MAX_PATH];
            memcpy(logpath, dir, dlen * sizeof(wchar_t));
            memcpy(logpath + dlen, lsuf, (llen + 1) * sizeof(wchar_t));
            HANDLE hLog = CreateFileW(logpath, FILE_APPEND_DATA, FILE_SHARE_READ,
                                      nullptr, OPEN_ALWAYS, 0, nullptr);
            if (hLog != INVALID_HANDLE_VALUE) {
                auto wr = [&](const wchar_t* s) {
                    DWORD w = 0;
                    WriteFile(hLog, s, (DWORD)wcslen(s) * sizeof(wchar_t), &w, nullptr);
                };
                SYSTEMTIME st; GetLocalTime(&st);
                wchar_t hh[4], mm[4], ss[4], cx[9], ax[17], th[12];
                decw(hh, st.wHour); decw(mm, st.wMinute); decw(ss, st.wSecond);
                hexw(cx, code, 8);
                hexw(ax, (unsigned long long)ep->ExceptionRecord->ExceptionAddress, 16);
                decw(th, GetCurrentThreadId());
                wr(L"["); wr(hh); wr(L":"); wr(mm); wr(L":"); wr(ss);
                wr(L"] CRASH code=0x"); wr(cx);
                wr(L" addr=0x"); wr(ax);
                wr(L" thread="); wr(th);
                for (USHORT si = 0; si < nstack; si++) {
                    wr(L" st=");
                    wchar_t sx[17];
                    hexw(sx, (unsigned long long)stack[si], 16);
                    wr(sx);
                }
                wr(L"\n");
                CloseHandle(hLog);
            }
        }
        // ---- 2) crash.dmp (best effort - may fail during failfast) ----
        // Gated by the "crash_dump" switch (issue #20); crash.log above is not.
        if (!g_crash_dump.load(std::memory_order_relaxed)) return EXCEPTION_CONTINUE_SEARCH;
        static const wchar_t dsuf[] = L"\\crash.dmp";
        size_t dlen2 = (sizeof(dsuf) / sizeof(wchar_t)) - 1;
        if (dlen + dlen2 < MAX_PATH) {
            wchar_t dmppath[MAX_PATH];
            memcpy(dmppath, dir, dlen * sizeof(wchar_t));
            memcpy(dmppath + dlen, dsuf, (dlen2 + 1) * sizeof(wchar_t));
            HANDLE hFile = CreateFileW(dmppath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION mei = { GetCurrentThreadId(), ep, FALSE };
                MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hFile,
                                  MiniDumpNormal, &mei, nullptr, nullptr);
                CloseHandle(hFile);
            }
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// CRT invalid-parameter handler: a *_s safe function received an illegal
// argument (e.g. NULL src or wrong buffer size). The default CRT behaviour is
// to failfast (0xc0000409) with no diagnostics. Log the offending function /
// source line plus a stack backtrace (resolvable via the .map file), then
// failfast exactly like the CRT would.
static void PnmInvalidParamHandler(const wchar_t* expr, const wchar_t* func,
                                   const wchar_t* file, unsigned line, uintptr_t reserved) {
    // Re-entrancy guard: the CRT itself may fail again while we log
    static volatile LONG s_in_handler = 0;
    if (InterlockedIncrement(&s_in_handler) > 1)
        __fastfail(FAST_FAIL_FATAL_APP_EXIT);

    // Grab a stack backtrace (Win32 API - no CRT involved) so we can
    // resolve the caller via the .map file even though CRT passes null
    // expr/func/file in release builds.
    void* stack[24] = {};
    USHORT nstack = CaptureStackBackTrace(2, 24, stack, nullptr);

    // ZERO CRT usage here: even swprintf_s/_wfopen re-trigger invalid_parameter
    // in this broken state (recursion -> failfast, log never lands). Only
    // Win32 calls + hand-rolled helpers.
    wchar_t path[MAX_PATH] = L"";
    if (PNM_GetDebugDir(path, MAX_PATH) && path[0]) {
        static const wchar_t suffix[] = L"\\crash.log";
        size_t plen = wcslen(path);
        size_t slen = (sizeof(suffix) / sizeof(wchar_t)) - 1;
        if (plen + slen < MAX_PATH) {
            wchar_t full[MAX_PATH];
            memcpy(full, path, plen * sizeof(wchar_t));
            memcpy(full + plen, suffix, (slen + 1) * sizeof(wchar_t));
            HANDLE hFile = CreateFileW(full, FILE_APPEND_DATA, FILE_SHARE_READ,
                                       nullptr, OPEN_ALWAYS, 0, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                auto wr = [&](const wchar_t* s) {
                    DWORD w = 0;
                    WriteFile(hFile, s, (DWORD)wcslen(s) * sizeof(wchar_t), &w, nullptr);
                };
                wr(L"INVALID_PARAM expr=");
                wr(expr ? expr : L"(null)");
                wr(L" func=");
                wr(func ? func : L"(null)");
                wr(L" file=");
                wr(file ? file : L"(null)");
                // line as hex, hand-rolled (no CRT itoa)
                wchar_t lb[16];
                unsigned v = line;
                int i = 0;
                if (v == 0) lb[i++] = L'0';
                while (v && i < 15) { lb[i++] = L"0123456789abcdef"[v & 0xF]; v >>= 4; }
                wchar_t rb[16]; int j = 0;
                while (i > 0) rb[j++] = lb[--i];
                rb[j] = 0;
                wr(L" line=0x");
                wr(rb);
                // stack addresses, hand-rolled hex (resolve via .map file)
                for (USHORT si = 0; si < nstack; si++) {
                    wr(L" st=");
                    uintptr_t a = (uintptr_t)stack[si];
                    wchar_t hx[20];
                    int hi = 0;
                    do { hx[hi++] = L"0123456789abcdef"[a & 0xF]; a >>= 4; } while (a && hi < 18);
                    wchar_t hr[20]; int hj = 0;
                    while (hi > 0) hr[hj++] = hx[--hi];
                    hr[hj] = 0;
                    wr(hr);
                }
                wr(L"\n");
                CloseHandle(hFile);
            }
        }
    }
    __fastfail(FAST_FAIL_FATAL_APP_EXIT);
}

// Called from DllMain on explicit FreeLibrary only (tooltip_popup.cpp). The
// vectored list is process-wide: left in place, it keeps calling
// PnmCrashHandler after this DLL's code is unmapped. The call itself faults
// and the nested fault is dispatched through the list again, so the process
// dies of stack overflow on ANY exception - including first-chance ones the
// raiser was going to handle itself (probed 2026-11-25 on build 26300:
// guarded RaiseException / C++ throw / OutputDebugString all crash this way).
// TM frees every plugin while the process is still running
// (~CPluginManager at exit). Whether that unmaps this DLL depends on the
// threads: MSVC's _beginthreadex (what std::thread uses) holds a module
// reference until its thread ends, so a live PacketCapture worker keeps the
// DLL loaded and the hook valid. With no such thread left the DLL is really
// unmapped, and the hook must not survive that.
void PnmRemoveCrashHooks() {
    if (g_crash_veh) {
        RemoveVectoredExceptionHandler(g_crash_veh);
        g_crash_veh = nullptr;
    }
}

// WER LocalDumps: kernel-level crash dumps that do NOT depend on in-process
// handlers. failfast termination (0xc0000409) bypasses SEH/VEH entirely, so
// only WER can reliably capture it. Requires admin (HKLM); best effort.
//
// 把「崩溃转储」开关落到 WER 这一半（crash.dmp 那一半由 g_crash_dump 在
// PnmCrashHandler 里读）：开 = 写登记，关 = 只删我们自己写的那条登记。
// 启动时（读完成设置后）和设置窗点 OK 时各调一次，立即生效不用重启 TM。
// hint_parent 非空 = 用户刚在设置窗里关的：登记是我们的却删不掉（非提权
// 进程写不了 HKLM）就明说，不然用户关了开关转储照落，以为开关坏了。
static void ApplyCrashDump(bool enabled, HWND hint_parent) {
    g_crash_dump.store(enabled, std::memory_order_relaxed);
    wchar_t dbg[MAX_PATH] = L"";
    if (!PNM_GetDebugDir(dbg, MAX_PATH) || !dbg[0]) return;
    if (enabled) {
        // 拼接前查余量（review C3）：PNM_GetDebugDir 允许 259 字符路径，目录深
        // 到 250+ 字符时 wcscat_s 会溢出触发无效参数处理，进程启动即终止。
        // 超深目录放弃登记，宁可没有 WER 转储也不能 fastfail。
        const size_t len = wcsnlen_s(dbg, MAX_PATH);
        if (len + 10 > MAX_PATH) return;   // "\\werdumps" 9 字符 + 结尾
        wchar_t wer_dir[MAX_PATH];
        wcscpy_s(wer_dir, dbg);
        wcscat_s(wer_dir, L"\\werdumps");
        CreateDirectoryW(wer_dir, nullptr);
        PNM_WerRegister(HKEY_LOCAL_MACHINE, PNM_WerLocalDumpsKey(), wer_dir);
        return;
    }
    if (PNM_WerUnregister(HKEY_LOCAL_MACHINE, PNM_WerLocalDumpsKey()) == PNM_WER_REMOVE_FAILED &&
        hint_parent) {
        MessageBoxW(hint_parent,
            TR(L"崩溃转储已关闭，但移除系统里的转储登记需要管理员权限。请以管理员身份运行一次 TrafficMonitor，再回到这里关一次。"),
            TR(L"插件设置"), MB_OK | MB_ICONWARNING);
    }
}

// 插件版本号（宿主 GetInfo(TMI_VERSION) 与调试日志 ENV 行共用）。测试版的后缀只在 tag 上
// （v1.20.1-test1），DLL 里保持干净的版本号——与 v1.10.0-test1 / v1.11.0-test2 先例一致。
static const wchar_t kPluginVersion[] = L"1.21.0";

// One-line status for popup/tooltip when ETW cannot own the kernel session
static const wchar_t* EtwPopupStatus(const EtwCapture* cap) {
    if (!cap) return nullptr;
    if (!cap->HasData() && cap->IsRunning()) {
        return TR(L"\u26a0 ETW \u4e0d\u53ef\u7528\uff0c\u5df2\u56de\u9000\u65e7\u91c7\u96c6\uff0c\u6570\u636e\u53ef\u80fd\u51c6\u786e\u964d\u4f4e");
    }
    // issue #23：会话在出数据但内核在丢事件——数字偏低却没有任何提示，排查最费劲的就是这里。
    if (cap->EventsLostValid() && cap->HasRecentEventLoss()) {
        return TR(L"\u26a0 ETW \u4e22\u4e8b\u4ef6\uff0c\u8fdb\u7a0b\u7f51\u901f\u504f\u4f4e");
    }
    return nullptr;
}

CProcessNetPlugin::CProcessNetPlugin() {
    // Initialize item roles at construction: TM enumerates the items and
    // reads GetItemId/IsCustomDraw/GetItemWidth at LOAD time (before the
    // first DataRequired). If Init were deferred, all three items would
    // report the same ID ("SpdUp01") during load, which corrupts TM's
    // display-item config (issue #7).
    m_items[0].Init(CProcessNetItem::DIR_UPLOAD);
    m_items[1].Init(CProcessNetItem::DIR_DOWNLOAD);
    m_items[2].Init(CProcessNetItem::DIR_TRANSPARENT);
    // The data lock must be valid before ANY code path can touch the cached
    // stats. v1.15.0 initialized it inside OnInitialize, which TrafficMonitor
    // 1.85.x never calls (the hook was added in 1.86) - the all-zero
    // CRITICAL_SECTION then crashed RtlpEnterCriticalSectionContended on the
    // second DataRequired (issue #12). Static-object construction runs at DLL
    // load time on every host version.
    if (!m_lock_inited) {
        InitializeCriticalSection(&m_data_lock);
        m_lock_inited = true;
    }
}

CProcessNetPlugin CProcessNetPlugin::s_instance;
wchar_t CProcessNetItem::s_value_buf[2][256] = { L"starting...", L"starting..." };
int CProcessNetItem::s_transparent_width = 100;  // default 100px
wchar_t CProcessNetItem::s_top_name[2][48] = { L"-", L"-" };
wchar_t CProcessNetItem::s_top_speed[2][32] = { L"0 B/s", L"0 B/s" };
COLORREF CProcessNetItem::s_value_color = 0;
bool CProcessNetItem::s_has_value_color = false;
bool CProcessNetItem::s_show_speed_items = true;

static void FmtSpeed(double bps, wchar_t* buf, int n) {
    FormatSpeed(bps, buf, n);
}

const wchar_t* CProcessNetItem::GetItemName() const {
    if (m_dir == DIR_TRANSPARENT) return TR(L"\u900F\u660E\u533A\u57DF");
    return m_dir == DIR_UPLOAD ? L"Up" : L"Down";
}
const wchar_t* CProcessNetItem::GetItemId() const {
    if (m_dir == DIR_TRANSPARENT) return L"TransparentArea";
    return m_dir == DIR_UPLOAD ? L"SpdUp01" : L"SpdDn01";
}
const wchar_t* CProcessNetItem::GetItemLableText() const {
    return L"";
}
const wchar_t* CProcessNetItem::GetItemValueText() const {
    if (m_dir == DIR_TRANSPARENT) return L"";
    return s_value_buf[m_dir];
}
const wchar_t* CProcessNetItem::GetItemValueSampleText() const {
    if (m_dir == DIR_TRANSPARENT) return TR(L"\u900F\u660E\u533A\u57DF");
    return m_dir == DIR_UPLOAD ? L"U:chrome.exe 5.6KB/s" : L"D:mihomo 1.4KB/s";
}

int CProcessNetItem::GetItemWidth() const {
    if (m_dir == DIR_TRANSPARENT) return s_transparent_width;
    return 120;  // 96 DPI fallback width; TM scales it by DPI
}

int CProcessNetItem::GetItemWidthEx(void* hDC) const {
    if (m_dir == DIR_TRANSPARENT) return 0;  // fall back to GetItemWidth (TM scales by DPI)
    HDC hdc = (HDC)hDC;
    // Width benchmark: prefix + 12-char name + ellipsis + max speed,
    // so a normal-length name and the speed both fit without clipping.
    const wchar_t* sample = L"U:abcdefghijkl.. 999.9 MB/s";
    SIZE sz{};
    GetTextExtentPoint32W(hdc, sample, (int)wcslen(sample), &sz);
    return sz.cx;
}

void CProcessNetItem::DrawItem(void* hDC, int x, int y, int w, int h, bool dark_mode) {
    if (m_dir == DIR_TRANSPARENT) return;  // invisible area, draw nothing
    HDC hdc = (HDC)hDC;

    COLORREF color = s_has_value_color ? s_value_color : (dark_mode ? RGB(255, 255, 255) : RGB(0, 0, 0));
    SetTextColor(hdc, color);
    SetBkMode(hdc, TRANSPARENT);

    // Local snapshot: same torn-read safety level as the old s_value_buf pattern
    wchar_t name[48];
    wchar_t speed[32];
    wcsncpy_s(name, 48, s_top_name[m_dir], _TRUNCATE);
    wcsncpy_s(speed, 32, s_top_speed[m_dir], _TRUNCATE);

    // Right column: speed, right-aligned
    SIZE sz_spd{};
    GetTextExtentPoint32W(hdc, speed, (int)wcslen(speed), &sz_spd);
    RECT rc_spd = { x + w - sz_spd.cx, y, x + w, y + h };
    DrawTextW(hdc, speed, -1, &rc_spd, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    // Left column: U:/D: + process name, left-aligned at the leftmost edge;
    // dynamically truncated with ".." when it would overlap the speed column
    std::wstring left = (m_dir == DIR_UPLOAD) ? L"U:" : L"D:";
    left += name;
    int avail = (x + w - sz_spd.cx - 3) - x;  // 3px gap between columns
    SIZE sz_left{};
    GetTextExtentPoint32W(hdc, left.c_str(), (int)left.size(), &sz_left);
    if (sz_left.cx > avail && avail > 0) {
        SIZE sz_dot{};
        GetTextExtentPoint32W(hdc, L"..", 2, &sz_dot);
        while (left.size() > 3) {
            left.pop_back();
            GetTextExtentPoint32W(hdc, left.c_str(), (int)left.size(), &sz_left);
            if (sz_left.cx + sz_dot.cx <= avail) break;
        }
        left += L"..";
    }
    RECT rc_left = { x, y, x + w, y + h };
    DrawTextW(hdc, left.c_str(), (int)left.size(), &rc_left, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
}

// True while a menu opened by this thread (TrafficMonitor's right-click menu)
// is tracking. Our popup window lives on TM's UI thread, so querying thread 0
// (current) reports exactly TM's menu state - a hard signal that does not
// depend on where the cursor sits: TrackPopupMenu may flip/shift the menu at
// screen edges, leaving the cursor over the TM window and defeating any
// WindowFromPoint-based check.
static bool IsTMMenuMode() {
    GUITHREADINFO gti = { sizeof(GUITHREADINFO) };
    if (!GetGUIThreadInfo(0, &gti)) return false;
    return (gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE)) != 0 ||
           gti.hwndMenuOwner != nullptr;
}

// Hide TM's native tooltip windows right now (same thing CToolTipCtrl::Pop
// does). Upstream pops them synchronously only in the taskbar window's
// right-click handler; the main window relies on a 1 s timer, so its tooltip
// can sit on top of the context menu for up to a second. We run inside the
// TM process: GetCurrentProcessId() filters to TM's own tooltips.
static void PopTMTooltips() {
    HWND hwnd = nullptr;
    while ((hwnd = FindWindowExW(nullptr, hwnd, L"tooltips_class32", nullptr)) != nullptr) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == GetCurrentProcessId())
            SendMessageW(hwnd, TTM_POP, 0, 0);
    }
}

int CProcessNetItem::OnMouseEvent(MouseEventType type, int x, int y, void* hWnd, int flag) {
    auto& plugin = CProcessNetPlugin::Instance();
    bool is_taskbar = (flag & MF_TASKBAR_WND) != 0;

    if (type == MT_LCLICKED) {
        if (is_taskbar) {
            // Popup disabled via options: taskbar click has nothing to
            // pin/unpin - consume it silently (TM has no default left-click
            // action of its own there).
            if (!plugin.m_detail.GetPopupEnabled()) return 1;
            // Taskbar click = pin/unpin the popup.
            // Pinned popup survives mouse leave; clicking again dismisses it.
            if (plugin.m_popup.IsVisible() && plugin.m_popup_pinned) {
                plugin.m_popup_pinned = false;
                plugin.m_popup.Hide();
            } else {
                POINT pt = { x, y };
                ClientToScreen((HWND)hWnd, &pt);
                RECT wr;
                GetWindowRect((HWND)hWnd, &wr);
                // Anchor band around the click point, spanning the taskbar window height
                int half = 60;
                RECT anchor = { pt.x - half, wr.top, pt.x + half, wr.bottom };
                if (anchor.left < wr.left) { anchor.left = wr.left; anchor.right = wr.left + 2 * half; }
                if (anchor.right > wr.right) { anchor.right = wr.right; anchor.left = wr.right - 2 * half; }
                plugin.m_popup_pinned = true;
                plugin.ShowPopupAt(anchor, (HWND)hWnd, true);
            }
        } else {
            // Main window click: toggle detail window (existing behavior), dismiss popup
            plugin.m_popup_pinned = false;
            plugin.m_popup.Hide();
            plugin.ToggleDetailWindow((HWND)hWnd);
        }
        return 1;
    }
    if (type == MT_RCLICKED) {
        // Right-click means "open TM's menu, popup get out of the way" - the
        // same gesture does both: hide the popup (if any), pop TM's native
        // tooltip synchronously (before TrackPopupMenu paints the menu), and
        // return 0 so TM shows its context menu. The old behavior consumed
        // the first right-click to just dismiss the popup, which read as
        // "menu does not open on first right-click". Right-clicks on non-
        // plugin items are covered by HoverTick's menu-mode check.
        if (plugin.m_popup.IsVisible()) {
            plugin.m_popup_pinned = false;
            plugin.m_popup.Hide();
        }
        PopTMTooltips();
        return 0;
    }
    if (type == MT_DBCLICKED) {
        // Double-click always opens detail window
        plugin.ToggleDetailWindow((HWND)hWnd);
        return 1;
    }
    return 0;
}

void CProcessNetItem::Update(const std::vector<ProcTraffic>& stats, double sys_up, double sys_down) {
    const double EMA_ALPHA = 0.3;

    for (auto& [pid, rp] : m_recent) rp.idle_rounds++;
    for (const auto& st : stats) {
        auto& rp = m_recent[st.pid];
        rp.name = st.name;
        if (rp.idle_rounds == 0 || rp.ema_up == 0) {
            rp.ema_up = st.speed_up;
            rp.ema_down = st.speed_down;
        } else {
            rp.ema_up = EMA_ALPHA * st.speed_up + (1.0 - EMA_ALPHA) * rp.ema_up;
            rp.ema_down = EMA_ALPHA * st.speed_down + (1.0 - EMA_ALPHA) * rp.ema_down;
        }
        rp.speed_up = st.speed_up;
        rp.speed_down = st.speed_down;
        rp.idle_rounds = 0;
    }
    for (auto& [pid, rp] : m_recent) {
        if (rp.idle_rounds > 0) {
            rp.ema_up *= (1.0 - EMA_ALPHA);
            rp.ema_down *= (1.0 - EMA_ALPHA);
        }
    }
    for (auto it = m_recent.begin(); it != m_recent.end(); ) {
        if (it->second.idle_rounds > MAX_IDLE_ROUNDS) it = m_recent.erase(it); else ++it;
    }

    std::vector<RecentProc*> list;
    for (auto& [pid, rp] : m_recent) {
        list.push_back(&rp);
    }
    if (m_dir == DIR_UPLOAD)
        std::sort(list.begin(), list.end(), [](auto* a, auto* b) {
            double sa = (a->speed_up > 0.01) ? a->speed_up : a->ema_up * 0.5;
            double sb = (b->speed_up > 0.01) ? b->speed_up : b->ema_up * 0.5;
            return sa > sb;
        });
    else
        std::sort(list.begin(), list.end(), [](auto* a, auto* b) {
            double sa = (a->speed_down > 0.01) ? a->speed_down : a->ema_down * 0.5;
            double sb = (b->speed_down > 0.01) ? b->speed_down : b->ema_down * 0.5;
            return sa > sb;
        });

    double sys_spd = (m_dir == DIR_UPLOAD) ? sys_up : sys_down;
    wchar_t proc_name[16] = L"-";
    wchar_t proc_str[32];
    if (!list.empty()) {
        double spd = (m_dir == DIR_UPLOAD) ? list[0]->speed_up : list[0]->speed_down;
        const auto& n = list[0]->name;
        wcsncpy_s(proc_name, 16, n.c_str(), _TRUNCATE);
        if (n.size() > 12) { proc_name[10] = L'.'; proc_name[11] = L'.'; proc_name[12] = 0; }
        wcsncpy_s(s_top_name[m_dir], 48, n.c_str(), _TRUNCATE);
        FmtSpeed(spd, proc_str, 32);
    } else {
        wcsncpy_s(s_top_name[m_dir], 48, L"-", _TRUNCATE);
        FmtSpeed(0, proc_str, 32);
    }
    wcsncpy_s(s_top_speed[m_dir], 32, proc_str, _TRUNCATE);

    wchar_t prefix = (m_dir == DIR_UPLOAD) ? L'U' : L'D';
    swprintf_s(s_value_buf[m_dir], 256, L"%c:%s %s", prefix, proc_name, proc_str);
}

CProcessNetPlugin& CProcessNetPlugin::Instance() { return s_instance; }
IPluginItem* CProcessNetPlugin::GetItem(int i) {
    if (i >= 0 && i <= 2) return &m_items[i];
    return nullptr;
}

// --- Tooltip budget (issue #14) --------------------------------------------
// TM rebuilds its hover tooltip every second, concatenating its own text with
// every plugin's GetTooltipInfo(), and feeds the result to MFC's
// CToolTipCtrl, which throws CInvalidArgException ("Encountered an improper
// argument.") once the text passes MAX_TIP_TEXT_LENGTH = 1024 chars
// (zhongyang219/TrafficMonitor#2413). TM applies no truncation on its side,
// so each plugin has to keep its own share bounded. 500 chars leaves room
// for TM's built-in lines on heavily configured setups.
static const size_t kTooltipBudget = 500;

// Appends s only when the result stays within the tooltip budget. List rows
// are pre-sorted by speed, so when the budget runs out the dropped lines are
// the slowest ones.
static bool TipAppend(wchar_t* buf, const wchar_t* s) {
    size_t used = wcslen(buf), add = wcslen(s);
    if (used + add >= kTooltipBudget) return false;
    return wcscat_s(buf, kTooltipBudget, s) == 0;
}

// Safety net for direct writes that bypass TipAppend (error messages embed
// unbounded system text): cut back to the budget at a line boundary.
static void ClampTooltip(wchar_t* buf) {
    if (wcslen(buf) < kTooltipBudget) return;
    size_t cut = kTooltipBudget - 1;   // reserve one wchar for the ellipsis
    size_t last_nl = 0;
    for (size_t i = 0; i < cut; ++i)
        if (buf[i] == L'\n') last_nl = i + 1;
    if (last_nl >= kTooltipBudget / 4) cut = last_nl;
    buf[cut] = L'\0';
    wcscat_s(buf, kTooltipBudget, L"\u2026");
}

void CProcessNetPlugin::DataRequired() {
    // Last-resort fallback only: every known host (1.85.x and 1.86 alike)
    // delivers EI_CONFIG_DIR on the main thread before the first tick, which
    // already ran the init. If some exotic host never does, initialize here
    // anyway - note DataRequired may fire on a worker thread in that case
    // (1.85.x MonitorThreadCallback), where the popup/detail windows would
    // be created without a message pump (data still works, popup does not).
    if (!m_inited) EnsureInitialized();

    if (!m_started) {
        m_items[0].Init(CProcessNetItem::DIR_UPLOAD);
        m_items[1].Init(CProcessNetItem::DIR_DOWNLOAD);
        m_items[2].Init(CProcessNetItem::DIR_TRANSPARENT);
        // Retry Start() at most every 10 seconds (not every tick)
        ULONGLONG now = GetTickCount64();
        if (m_last_start_attempt == 0 || now - m_last_start_attempt >= 10000) {
            m_last_start_attempt = now;
            // issue #11: while ETW is producing data, start WITHOUT the raw-
            // socket byte capture - SIO_RCVALL makes the kernel copy every
            // packet and costs measurable throughput at gigabit line rate.
            // Only the lightweight connection-table monitor starts; RefreshTick
            // flips byte capture back on if ETW goes silent.
            m_started = m_capture.Start(!m_etw_cap.HasData());
            m_last_time = now;
        }
        if (!m_started) {
            if (m_etw_cap.HasData()) {
                // ETW-only mode: legacy capture unavailable but ETW works
                ULONGLONG n2 = GetTickCount64();
                double dt2 = (double)(n2 - m_last_time) / 1000.0;
                if (dt2 < 0.1) dt2 = 0.1;
                m_last_time = n2;
                auto stats = m_etw_cap.GetStats(dt2);
                MergeNdisEntries(stats);
                double su = 0, sd = 0;
                for (auto& s : stats) { su += s.speed_up; sd += s.speed_down; }
                // Locked: the popup/detail UI threads read m_cached_stats /
                // m_recent via snapshots (unlocked write was heap corruption).
                {
                    EnterCriticalSection(&m_data_lock);
                    m_items[0].Update(stats, su, sd);
                    m_items[1].Update(stats, su, sd);
                    m_cached_stats = stats;
                    StampHistorySample(true);
                    m_cached_up = su;
                    m_cached_down = sd;
                    // Tooltip write stays inside the lock: BuildTooltip
                    // (timer thread) holds m_data_lock for its whole body,
                    // so an unlocked write to the inactive slot here would
                    // race two writers on the same buffer.
                    wchar_t* tip = TipWriteBuf();
                    swprintf_s(tip, kTipSize, L"Process Net Monitor (ETW)\nTotal: U:%.1fKB/s D:%.1fKB/s",
                               su / 1024.0, sd / 1024.0);
                    PublishTooltip();
                    LeaveCriticalSection(&m_data_lock);
                }
                if (m_detail_created) PostMessage(m_detail.GetHwnd(), WM_PNM_REFRESH, 0, 0);
                return;
            }
            swprintf_s(CProcessNetItem::s_value_buf[0], 256, L"ERR: %s", m_capture.GetLastError());
            swprintf_s(CProcessNetItem::s_value_buf[1], 256, L"ERR: %s", m_capture.GetLastError());
            {
                // Same lock discipline as BuildTooltip (see above): the
                // double-buffered publish must never run unlocked.
                EnterCriticalSection(&m_data_lock);
                wchar_t* tip = TipWriteBuf();
                swprintf_s(tip, kTipSize, TR(L"Process Net Monitor\n\u26a0 \u542f\u52a8\u5931\u8d25\uff1a%s\n\n%s"),
                           m_capture.GetLastError(), m_capture.GetErrorDetail());
                ClampTooltip(tip);   // system error text is unbounded (issue #14)
                PublishTooltip();
                LeaveCriticalSection(&m_data_lock);
            }
        }
        return;
    }

    // Fast path: the refresh timer owns data collection (250ms default).
    // TM's tick just pushes the latest snapshot to the taskbar items and
    // rebuilds the tooltip - no duplicate ETW polling.
    if (m_refresh_timer_ok) {
        std::vector<ProcTraffic> snap;
        double su = 0, sd = 0;
        {
            EnterCriticalSection(&m_data_lock);
            snap = m_cached_stats;
            su = m_cached_up;
            sd = m_cached_down;
            m_items[0].Update(snap, su, sd);
            m_items[1].Update(snap, su, sd);
            LeaveCriticalSection(&m_data_lock);
        }
        BuildTooltip(m_etw_cap.HasData(), snap, su, sd);
        return;
    }

    ULONGLONG now = GetTickCount64();
    double dt = (double)(now - m_last_time) / 1000.0;
    if (dt < 0.1) dt = 0.1;
    m_last_time = now;

    // Same byte-capture policy as RefreshTick (this legacy path only runs
    // when the refresh timer could not be created).
    m_capture.SetByteCaptureEnabled(!m_etw_cap.HasData());
    auto stats = m_capture.GetStats(dt);

    // ETW backend takes priority: more accurate per-process bytes (TCP+UDP,
    // kernel attribution, works under TUN). Legacy stays warm as fallback.
    // conn_count merges from the live connection-table monitor (GetConnCounts)
    // - NOT from the legacy stats rows: with ETW primary those rows are frozen
    // to the PIDs byte capture last saw, so anything started afterwards stuck
    // at 0 connections. If ETW yields no rows (session hiccup / all filtered),
    // keep legacy data so the UI never blanks out.
    bool etw_active = m_etw_cap.HasData();
    bool usesEtw = false;
    if (etw_active) {
        auto es = m_etw_cap.GetStats(dt);
        if (!es.empty()) {
            std::map<DWORD, int> conn_by_pid = m_capture.GetConnCounts();
            for (auto& e : es) {
                auto it = conn_by_pid.find(e.pid);
                if (it != conn_by_pid.end()) e.conn_count = it->second;
            }
            stats = std::move(es);
            usesEtw = true;
        }
    }
    // 自动模式对账要的是「本机程序」的速率，必须在并入 NDIS 条目之前喂（否则桥接流量被算进本机，
    // 差值永远为零，支路永远开不起来）
    {
        double hu = 0, hd = 0;
        for (auto& s : stats) { hu += s.speed_up; hd += s.speed_down; }
        m_ndis.ObserveHost(hu, hd);
    }
    MergeNdisEntries(stats);
    double su = 0, sd = 0;
    for (auto& s : stats) { su += s.speed_up; sd += s.speed_down; }

    // Locked: the popup/detail UI threads read m_cached_stats / m_recent
    // via snapshots (unlocked write was heap corruption).
    {
        EnterCriticalSection(&m_data_lock);
        m_items[0].Update(stats, su, sd);
        m_items[1].Update(stats, su, sd);
        m_cached_stats = stats;
        StampHistorySample(usesEtw);
        m_cached_up = su;
        m_cached_down = sd;
        LeaveCriticalSection(&m_data_lock);
    }

    // Update detail window via UI thread (history recording keeps working)
    if (m_detail_created) {
        PostMessage(m_detail.GetHwnd(), WM_PNM_REFRESH, 0, 0);
    }

    BuildTooltip(etw_active, stats, su, sd);
}

void CProcessNetPlugin::BuildTooltip(bool etw_active, const std::vector<ProcTraffic>& stats, double su, double sd) {
    // Serialize writers: RefreshTick (timer) and DataRequired (TM thread)
    // both build concurrently. Build into the INACTIVE slot; publish
    // atomically at the end so GetTooltipInfo (host UI thread) never reads
    // a half-written buffer. (CRITICAL_SECTION is recursive, so the
    // m_recent copy below can re-enter safely.)
    EnterCriticalSection(&m_data_lock);
    wchar_t* tip = TipWriteBuf();
    wchar_t line[256];
    if (etw_active) {
        wcscpy_s(tip, kTipSize, L"Process Net Monitor (ETW)\n");
    } else {
        wcscpy_s(tip, kTipSize, L"Process Net Monitor\n");
    }
    swprintf_s(line, 256, L"Total: U:%.1fKB/s D:%.1fKB/s\n", su/1024.0, sd/1024.0);
    TipAppend(tip, line);

    TipAppend(tip, L"\n--- Upload ---\n");
    // Copy under the lock, sort+format after: RefreshTick (timer thread)
    // may erase entries concurrently, so raw pointers into m_recent must
    // never escape the critical section (use-after-free -> heap corruption).
    struct TipRow { std::wstring name; double speed; DWORD pid; };
    std::vector<TipRow> up_list, down_list;
    {
        EnterCriticalSection(&m_data_lock);
        for (auto& [pid, rp] : m_items[0].m_recent) {
            if (rp.speed_up > 0.01 || rp.idle_rounds == 0) up_list.push_back({ rp.name, rp.speed_up, pid });
        }
        for (auto& [pid, rp] : m_items[1].m_recent) {
            if (rp.speed_down > 0.01 || rp.idle_rounds == 0) down_list.push_back({ rp.name, rp.speed_down, pid });
        }
        LeaveCriticalSection(&m_data_lock);
    }
    std::sort(up_list.begin(), up_list.end(), [](const TipRow& a, const TipRow& b) { return a.speed > b.speed; });
    std::sort(down_list.begin(), down_list.end(), [](const TipRow& a, const TipRow& b) { return a.speed > b.speed; });

    // 兜底伪条目（学不到 pid 的桥接设备）名字只带类型，IP 放副行；预算紧张（issue #14）时不加
    auto tipPseudoIp = [&](const TipRow& r) {
        if (!NdisCapture::IsPseudoPid(r.pid)) return;
        std::wstring ip = m_ndis.PseudoIpText(r.pid);
        if (ip.empty() || wcslen(tip) + ip.size() + 12 > 480) return;
        swprintf_s(line, 256, L"      %s\n", ip.c_str());
        TipAppend(tip, line);
    };

    int count = 0;
    for (auto& rp : up_list) {
        if (count >= 5) break;
        wchar_t spd[32]; FmtSpeed(rp.speed, spd, 32);
        swprintf_s(line, 256, L"  %-14s %s\n", rp.name.c_str(), spd);
        if (!TipAppend(tip, line)) break;
        tipPseudoIp(rp);
        count++;
    }
    while (count < 5) { if (!TipAppend(tip, L"  -\n")) break; count++; }

    TipAppend(tip, L"\n--- Download ---\n");
    count = 0;
    for (auto& rp : down_list) {
        if (count >= 5) break;
        wchar_t spd[32]; FmtSpeed(rp.speed, spd, 32);
        swprintf_s(line, 256, L"  %-14s %s\n", rp.name.c_str(), spd);
        if (!TipAppend(tip, line)) break;
        tipPseudoIp(rp);
        count++;
    }
    while (count < 5) { if (!TipAppend(tip, L"  -\n")) break; count++; }

    ClampTooltip(tip);
    PublishTooltip();
    LeaveCriticalSection(&m_data_lock);
}

// High-frequency refresh: runs on a TimerQueueTimer independent of TM's tick.
void CProcessNetPlugin::RefreshTick() {
    if (!m_started) return;
    // 「退出前先停」之后进程还活着：那次 WM_CLOSE 没有导致退出（或退出被取消），
    // 把会话重新起来。放在最前面：抓包没起来（m_started 为 false）时 ETW 也可能被停过。
    // g_shutting_down 之后不碰：已经在卸载收尾里。
    if (m_etw_exit_stop_started.load() && m_etw_exit_stop_done.load() && !g_shutting_down &&
        GetTickCount64() - m_etw_exit_stop_tick >= kEtwExitRestartDelayMs) {
        m_etw_exit_stop_started = false;
        m_etw_exit_stop_done = false;
        m_etw_cap.Start();
        m_ndis.Start();
        SyncNdisEnvStatus();
    }
    // Skip overlapping ticks: TimerQueueTimer fires the next callback even
    // when the previous tick is still inside GetStats (syscalls under load).
    bool expected = false;
    if (!m_refresh_busy.compare_exchange_strong(expected, true)) return;

    // issue #11: ETW primary -> legacy byte capture OFF (no raw socket, no
    // per-connection EStats polling). ETW silent for >15s (HasData() false)
    // -> legacy byte capture back ON as fallback. Same-state calls are no-ops.
    m_capture.SetByteCaptureEnabled(!m_etw_cap.HasData());

    // 运行期语言检测：TM 语言或 lang\ 目录变化 → 重载语言表并通知各窗口刷新
    CheckLanguageChange();

    // NDIS 支路状态 → ENV 行（节流 5 秒；支路中途关闭时日志里能看到）
    {
        static ULONGLONG s_ndis_env_tick = 0;
        ULONGLONG nenv = GetTickCount64();
        if (nenv - s_ndis_env_tick >= 5000) { s_ndis_env_tick = nenv; SyncNdisEnvStatus(); }
    }

    ULONGLONG now = GetTickCount64();
    double dt = (double)(now - m_last_time) / 1000.0;
    if (dt < 0.05) dt = 0.05;
    m_last_time = now;

    auto stats = m_capture.GetStats(dt);
    bool etw_active = m_etw_cap.HasData();
    bool usesEtw = false;
    if (etw_active) {
        auto es = m_etw_cap.GetStats(dt);
        if (!es.empty()) {
            // Live connection-table counts (v4+v6), independent of the legacy
            // stats rows - see DataRequired for why the rows must not be the
            // merge source (PIDs started after byte capture went OFF were 0).
            std::map<DWORD, int> conn_by_pid = m_capture.GetConnCounts();
            for (auto& e : es) {
                auto it = conn_by_pid.find(e.pid);
                if (it != conn_by_pid.end()) e.conn_count = it->second;
            }
            stats = std::move(es);
            usesEtw = true;
        }
    }

    // Rolling ~1s speed window (aligned with TM's default 1000ms monitor span)
    ComputeWindowSpeeds(stats);

    // 自动模式对账要的是「本机程序」的速率，必须在并入 NDIS 条目之前喂（否则桥接流量被算进本机，
    // 差值永远为零，支路永远开不起来）
    {
        double hu = 0, hd = 0;
        for (auto& s : stats) { hu += s.speed_up; hd += s.speed_down; }
        m_ndis.ObserveHost(hu, hd);
    }

    // NDIS 支路条目（桥接/转发流量）：speed 已按采样窗口算好，不进滚动窗口；在标题求和之前并入
    MergeNdisEntries(stats);

    double su = 0, sd = 0;
    for (auto& s : stats) { su += s.speed_up; sd += s.speed_down; }

    {
        EnterCriticalSection(&m_data_lock);
        m_cached_stats = stats;
        StampHistorySample(usesEtw);
        m_cached_up = su;
        m_cached_down = sd;
        m_items[0].Update(stats, su, sd);
        m_items[1].Update(stats, su, sd);
        LeaveCriticalSection(&m_data_lock);
    }

    BuildTooltip(etw_active, stats, su, sd);

    // Never touch popup/detail window members from this timer thread - post
    // a refresh request; the window updates itself on its own (UI) thread.
    if (m_detail_created) {
        PostMessage(m_detail.GetHwnd(), WM_PNM_REFRESH, 0, 0);
    }
    if (m_popup_created && m_popup.IsVisible()) {
        PostMessage(m_popup.GetHwnd(), WM_PNM_REFRESH, 0, 0);
    }
    m_refresh_busy.store(false);
}

void CProcessNetPlugin::StampHistorySample(bool usesEtw) {
    FILETIME fileTime{};
    GetSystemTimeAsFileTime(&fileTime);
    const ULONGLONG ticks = (static_cast<ULONGLONG>(fileTime.dwHighDateTime) << 32) |
        fileTime.dwLowDateTime;
    constexpr ULONGLONG unixEpoch = 116444736000000000ULL;
    m_cached_uses_etw = usesEtw;
    m_cached_sample_tick = GetTickCount64();
    m_cached_sample_wall = ticks >= unixEpoch ? (ticks - unixEpoch) / 10000 : 0;
}

// Runs on the detail window's UI thread (WM_PNM_REFRESH handler)
void CProcessNetPlugin::DetailRefreshFromSnapshot() {
    std::vector<ProcTraffic> snap;
    double su = 0, sd = 0;
    bool usesEtw = false;
    ULONGLONG sampleTick = 0, sampleWall = 0;
    {
        EnterCriticalSection(&m_data_lock);
        snap = m_cached_stats;
        su = m_cached_up;
        sd = m_cached_down;
        usesEtw = m_cached_uses_etw;
        sampleTick = m_cached_sample_tick;
        sampleWall = m_cached_sample_wall;
        LeaveCriticalSection(&m_data_lock);
    }
    m_detail.UpdateData(snap, su, sd, usesEtw, sampleTick, sampleWall);
}

// Runs on the popup's UI thread (WM_PNM_REFRESH handler)
void CProcessNetPlugin::PopupRefreshFromSnapshot() {
    if (!m_popup.IsVisible()) return;
    std::vector<ProcTraffic> snap;
    double su = 0, sd = 0;
    {
        EnterCriticalSection(&m_data_lock);
        snap = m_cached_stats;
        su = m_cached_up;
        sd = m_cached_down;
        LeaveCriticalSection(&m_data_lock);
    }
    std::vector<CTooltipPopup::ProcDisplayInfo> procs;
    GetProcessDisplayInfo(procs, snap);
    m_popup.UpdateData(procs, su, sd, EtwPopupStatus(&m_etw_cap));
}

// NDIS 支路条目并入 stats：同 pid 累加（vmware-vmx.exe 的 NAT 流量 TcpIp 已记在它头上，桥接
// 流量叠加上去），没有则追加。支路没开（自动模式空闲 / 复选框关 / 非管理员）时直接返回，stats 不变。
void CProcessNetPlugin::MergeNdisEntries(std::vector<ProcTraffic>& stats) {
    if (!m_ndis.IsRunning()) return;
    auto nd = m_ndis.GetStats();
    for (const auto& e : nd) {
        bool merged = false;
        for (auto& s : stats) {
            if (s.pid == e.pid) {
                s.speed_up += e.speed_up; s.speed_down += e.speed_down;
                s.bytes_sent += e.bytes_sent; s.bytes_recv += e.bytes_recv;
                merged = true;
                break;
            }
        }
        if (!merged) stats.push_back(e);
    }
}

// ENV 行 ndis= 字段：continuous / sampling / off reason=…；自动模式下带状态（idle / arming /
// active / cooldown）。RefreshTick 每 5 秒调一次，支路中途开 / 关都能在日志里看到。
void CProcessNetPlugin::SyncNdisEnvStatus() {
    wchar_t buf[96];
    if (m_ndis.IsRunning()) {
        if (NdisCapture::WindowMs() >= NdisCapture::PeriodMs()) swprintf_s(buf, 96, L"continuous");
        else swprintf_s(buf, 96, L"sampling p=%dms w=%dms", NdisCapture::PeriodMs(), NdisCapture::WindowMs());
    } else {
        swprintf_s(buf, 96, L"off reason=%lu", (unsigned long)m_ndis.DisableReason());
    }
    if (NdisCapture::Auto()) {
        static const wchar_t* kSt[] = { L"idle", L"arming", L"active", L"cooldown" };
        wchar_t a[48];
        swprintf_s(a, 48, L" auto=%ls", kSt[m_ndis.AutoState() & 3]);
        wcscat_s(buf, a);
    }
    EtwCapture::SetNdisStatus(buf);
}

void CProcessNetPlugin::ComputeWindowSpeeds(std::vector<ProcTraffic>& stats) {
    ULONGLONG now = GetTickCount64();
    for (auto& st : stats) {
        auto& q = m_win[st.pid];
        q.push_back(WinSample{ now, st.bytes_sent, st.bytes_recv });
        if (q.size() > 6) q.pop_front();
        while (q.size() >= 2 && now - q.front().tick > 1500) q.pop_front();
        if (q.size() >= 2) {
            const auto& f = q.front();
            const auto& b = q.back();
            double span = (double)(b.tick - f.tick) / 1000.0;
            if (span > 0.05) {
                // Guard against counter resets / source switches (legacy<->ETW
                // cumulative values differ): a backward jump must not become a
                // huge uint64 underflow speed.
                uint64_t ds = (b.sent >= f.sent) ? (b.sent - f.sent) : 0;
                uint64_t dr = (b.recv >= f.recv) ? (b.recv - f.recv) : 0;
                st.speed_up = (double)ds / span;
                st.speed_down = (double)dr / span;
            }
        } else {
            st.speed_up = 0;
            st.speed_down = 0;
        }
    }
    // Prune pids that stopped producing events
    for (auto it = m_win.begin(); it != m_win.end(); ) {
        if (it->second.empty() || now - it->second.back().tick > 3000)
            it = m_win.erase(it);
        else
            ++it;
    }
}

void CALLBACK CProcessNetPlugin::RefreshTimerProc(void* param, BOOLEAN) {
    ((CProcessNetPlugin*)param)->RefreshTick();
}

void CProcessNetPlugin::CheckLanguageChange() {
    const wchar_t* bcp = (m_app ? m_app->GetStringRes(L"BCP_47", L"general") : nullptr);
    std::wstring tm = bcp && bcp[0] ? bcp : L"zh-CN";
    bool changed = I18n::CheckAndReload(tm);
    if (changed) {
        // 通知 UI 线程刷新（本函数运行在刷新定时器线程，不直接碰窗口）
        if (m_detail_created && m_detail.GetHwnd())
            PostMessage(m_detail.GetHwnd(), WM_PNM_LANG_CHANGED, 0, 0);
        if (m_popup_created && m_popup.GetHwnd())
            PostMessage(m_popup.GetHwnd(), WM_PNM_LANG_CHANGED, 0, 0);
        HWND opt = FindWindowW(L"ProcessNetMonitorOptionsDlg", nullptr);
        if (opt) PostMessage(opt, WM_PNM_LANG_CHANGED, 0, 0);
    }
}

void CProcessNetPlugin::StartRefreshTimer() {
    StopRefreshTimer();
    int ms = m_detail.GetRefreshMs();
    if (ms < 100) ms = 100;
    if (ms > 2000) ms = 2000;
    EtwCapture::SetBuildInfo(kPluginVersion, ms);   // 调试日志 ENV 行：版本 / 刷新间隔设置
    HANDLE h = nullptr;
    if (CreateTimerQueueTimer(&h, nullptr, RefreshTimerProc, this, ms, ms, WT_EXECUTELONGFUNCTION)) {
        m_refresh_timer = h;
        m_refresh_timer_ok = true;
    }
}

void CProcessNetPlugin::StopRefreshTimer() {
    if (m_refresh_timer) {
        DeleteTimerQueueTimer(nullptr, m_refresh_timer, INVALID_HANDLE_VALUE);
        m_refresh_timer = nullptr;
    }
    m_refresh_timer_ok = false;
}

// ============================================================
// 退出前先停（issue #20 后续，2026-11-24）
//
// issue #20 的崩溃：TM 退出时 PNM 在进程退出的 DllMain 里停 ETW 会话，
// ControlTraceW(STOP) 触发的系统信息采集调进了已经先卸载的组件
// （Win10 上是 dhcpcsvc6）。提交 be3a47e 让退出收尾不再停会话，代价是
// 会话留到下次启动。
//
// 这里把「停会话」挪到退出开始之前。TM 的手动退出（托盘退出、主窗关闭、
// 「已在运行」对话框的退出）最后都走主窗口的 WM_CLOSE。收到它的那一刻
// 进程完好、系统组件都在、线程都活着——在这里停会话是干净的，不留会话。
// 没赶上（主窗没找到、没走主窗关闭消息就退了）时，EtwCapture::Stop()
// 的退出分支兜住：不停，不崩。
//
// 主窗口怎么找：类名写死在 TrafficMonitor 源码 stdafx.h 的 APP_CLASS_NAME
// （TrafficMonitor.cpp 注册），TM 自己也用 FindWindow(APP_CLASS_NAME) 找
// 上一实例。限定同进程，再装。将来的 TM 版本改了类名就装不上，
// 退回「退出时不关、下次启动接管」。
//
// 安装时机（2026-11-24 改了三版，后两版都是真机上才暴露的）：
//   子类化必须在窗口属主线程做，而 OnInitialize 在 TM 的 LoadPlugins 里就
//   被调了，早于主窗创建（TrafficMonitor.cpp 里 LoadPlugins 在 DoModal 之前）。
//   - 第一版在 DataRequired 里装：TM 1.86 在监控线程里调它
//     （TrafficMonitorDlg.cpp 的 DoMonitorAcquisition），不在主线程，装不上
//   - 第二版改在 DrawItem 里装（重绘在主线程）：用户不显示本插件的项目时
//     它永远不被调
//   - 现在：初始化时（此刻就在主线程）建一个本插件自己的隐形窗口，挂 1 秒
//     定时器。每秒在主线程上试装，装上就停定时器。不依赖显示内容，也不
//     依赖哪个线程取数据。
// ============================================================
namespace {
const wchar_t kTmMainClass[] = L"TrafficMonitor_r7XZaS4p";
constexpr UINT_PTR kExitWatchSubclassId = 0x504E4D45;   // 'PNME'
constexpr UINT_PTR kExitWatchTimerId = 1;
HWND g_tm_main_hwnd = nullptr;        // 已装上退出监听的 TM 主窗（只在主线程读写）
HWND g_tm_main_candidate = nullptr;   // 找到的 TM 主窗，省得每秒枚举（只在主线程读写）
HWND g_exit_watch_hwnd = nullptr;     // 本插件的隐形窗口（只在主线程读写）
}
std::atomic<bool> g_pnm_exit_watch_armed{ false };

// 是不是本进程的 TM 主窗：同进程 + 类名匹配。句柄值会被系统回收再分配给别的窗口，
// 所以每次用之前都重新认一遍，不凭记下来的句柄直接装。
static bool IsTmMainWindow(HWND h) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId()) return false;
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    return wcscmp(cls, kTmMainClass) == 0;
}

// 同进程、类名匹配的顶层窗口（不限线程）
static HWND FindTmMainWindow() {
    struct Ctx { HWND found; } ctx{ nullptr };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        if (!IsTmMainWindow(h)) return TRUE;
        reinterpret_cast<Ctx*>(lp)->found = h;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

// comctl32 子类，和锚窗跟随同一套框架：GWLP_WNDPROC 链头是通用控件库的中性
// 过程，本方过程地址不被任何一方持有，摘除就是从表里删节点。
static LRESULT CALLBACK ExitWatchProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                      UINT_PTR, DWORD_PTR) {
    if (msg == WM_CLOSE) {
        CProcessNetPlugin::Instance().StopEtwForExit();
    } else if (msg == WM_NCDESTROY) {
        // 窗口销毁：comctl32 随窗口清理子类表，这里只清状态。TM 不重建主窗；真出现了
        // 新的主窗，让定时器重新开始找。
        g_tm_main_hwnd = nullptr;
        g_tm_main_candidate = nullptr;
        g_pnm_exit_watch_armed = false;
        if (g_exit_watch_hwnd) SetTimer(g_exit_watch_hwnd, kExitWatchTimerId, 1000, nullptr);
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

// 本插件隐形窗口的过程：每秒在主线程上试装，装上就停定时器。
static LRESULT CALLBACK ExitWatchTimerProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TIMER && wp == kExitWatchTimerId) {
        CProcessNetPlugin::Instance().TryArmExitWatch();
        if (g_pnm_exit_watch_armed.load()) KillTimer(hwnd, kExitWatchTimerId);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// 在初始化所在的线程上建隐形窗口（message-only：EnumWindows 扫不到）。
static void CreateExitWatchWindow(HINSTANCE hInst) {
    wchar_t cls[64];
    swprintf_s(cls, 64, L"PNMExitWatch_%p", hInst);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ExitWatchTimerProc;
    wc.hInstance = hInst;
    wc.lpszClassName = cls;
    RegisterClassExW(&wc);
    g_exit_watch_hwnd = CreateWindowExW(0, cls, L"", WS_OVERLAPPED,
                                        0, 0, 0, 0, HWND_MESSAGE, nullptr, hInst, nullptr);
    if (g_exit_watch_hwnd) SetTimer(g_exit_watch_hwnd, kExitWatchTimerId, 1000, nullptr);
}

void CProcessNetPlugin::TryArmExitWatch() {
    // 只在 TM 主线程上被调（本插件隐形窗口的每秒定时器，或显式卸载前）。
    HWND tm = g_tm_main_candidate;
    if (!tm || !IsTmMainWindow(tm)) {
        tm = FindTmMainWindow();
        if (!tm) return;
        g_tm_main_candidate = tm;
    }
    if (GetWindowThreadProcessId(tm, nullptr) != GetCurrentThreadId()) return;   // 不在属主线程：装不了
    if (!SetWindowSubclass(tm, ExitWatchProc, kExitWatchSubclassId, 0)) return;
    g_tm_main_hwnd = tm;
    g_pnm_exit_watch_armed = true;
    m_etw_cap.LogNote(L"exit watch armed on TM main window (WM_CLOSE stops the ETW session before exit)");
}

void CProcessNetPlugin::RemoveExitWatch() {
    // 从通用控件库的子类表摘本节点；表空自动还原原过程
    HWND tm = g_tm_main_hwnd;
    g_tm_main_hwnd = nullptr;
    if (tm && IsWindow(tm)) RemoveWindowSubclass(tm, ExitWatchProc, kExitWatchSubclassId);
    if (g_exit_watch_hwnd) {
        if (!g_shutting_down) SafeDestroyWindow(g_exit_watch_hwnd);
        g_exit_watch_hwnd = nullptr;
    }
}

void CProcessNetPlugin::StopEtwForExit() {
    if (m_etw_exit_stop_started.exchange(true)) return;
    m_etw_exit_stop_tick = GetTickCount64();
    if (g_shutting_down) return;   // 已经在卸载收尾里，交给 Stop()
    ULONGLONG t0 = GetTickCount64();
    m_etw_cap.LogNote(L"TM main window WM_CLOSE: stopping ETW session before exit");
    // 停会话放工作线程：ControlTraceW(STOP) 会让系统做一轮信息采集，耗时不确定。
    // 主线程（此刻在 TM 的 WM_CLOSE 处理里）最多等 2 秒；等不到就照常退出，之后
    // DllMain 的退出分支接管——自建会话留给下次启动，不崩。
    HANDLE h = (HANDLE)_beginthreadex(nullptr, 0, EtwEarlyStopThread, this, 0, nullptr);
    if (!h) {
        m_etw_cap.Stop();
        m_ndis.Stop();
        m_etw_exit_stop_done = true;
        m_etw_cap.LogStoppedEarly(GetTickCount64() - t0);
        return;
    }
    bool finished = WaitForSingleObject(h, (DWORD)kEtwExitStopMaxWaitMs) == WAIT_OBJECT_0;
    CloseHandle(h);
    if (finished) m_etw_cap.LogStoppedEarly(GetTickCount64() - t0);
    else m_etw_cap.LogNote(L"ETW stop did not finish within 2000 ms; letting TM continue to exit");
}

unsigned __stdcall CProcessNetPlugin::EtwEarlyStopThread(void* param) {
    auto* self = static_cast<CProcessNetPlugin*>(param);
    self->m_etw_cap.Stop();
    self->m_ndis.Stop();
    self->m_etw_exit_stop_done = true;
    return 0;
}

const wchar_t* CProcessNetPlugin::GetInfo(PluginInfoIndex i) {
    switch (i) {
    case TMI_NAME: return L"ProcessNetMonitor";
    case TMI_DESCRIPTION: return L"Per-process network speed";
    case TMI_AUTHOR: return L"deYangar";
    case TMI_COPYRIGHT: return L"MIT";
    case TMI_VERSION: return kPluginVersion;
    case TMI_URL: return L"https://github.com/deYangar/ProcessNetMonitor";
    default: return L"";
    }
}

const wchar_t* CProcessNetPlugin::GetTooltipInfo() {
    // When the Up/Down items are hidden, also stay out of TM's native
    // hover tooltip - the plugin's own popup already shows the process
    // list (issue #9).
    if (!CProcessNetItem::s_show_speed_items) return L"";
    return m_tooltip[m_tooltip_cur.load(std::memory_order_acquire)];
}

void CProcessNetPlugin::OnInitialize(ITrafficMonitor* p) {
    m_app = p;
    if (!m_inited) {
        m_inited = true;
        InitOnce(p->GetPluginConfigDir());
    }
    m_tooltip_api = p->GetAPIVersion() >= 2;
}

// TrafficMonitor 1.85.x never calls OnInitialize (the hook was added in
// 1.86, issue #12): run the same one-time init on EI_CONFIG_DIR instead -
// both hosts deliver it on the MAIN thread during LoadPlugins (see
// OnExtenedInfo). m_app stays nullptr there, so every m_app-> call site
// (all null-guarded) falls back to its default - notably GetStringRes-based
// language detection pins "auto" mode to zh-CN.
void CProcessNetPlugin::EnsureInitialized() {
    if (m_inited) return;
    m_inited = true;   // set first: InitOnce starts the timer thread at its tail
    // EI_CONFIG_DIR arrives via OnExtenedInfo at load time (1.85.x too) and
    // carries the same "<config>\plugins\" dir that GetPluginConfigDir()
    // returns on 1.86 - settings/history keep the same location either way.
    InitOnce(m_tm_config_dir.empty() ? nullptr : m_tm_config_dir.c_str());
}

// Full one-time initialization, shared by OnInitialize (1.86+) and
// EnsureInitialized (first DataRequired under 1.85.x).
// cfg_base: host-provided plugins\ directory; nullptr => derive it from the
// DLL's own location as a last resort.
void CProcessNetPlugin::InitOnce(const wchar_t* cfg_base) {
    // Crash diagnostics: a vectored handler sees every exception at first
    // chance, including failfast termination (e.g. heap corruption 0xc0000374)
    // that bypasses the SEH-based unhandled-exception filter. The handle is
    // kept so the hook can be removed by handle on explicit FreeLibrary
    // (PnmRemoveCrashHooks) - the list is process-wide and would outlive
    // this DLL otherwise.
    // No SetUnhandledExceptionFilter here (2026-11-25): that is a single
    // process-wide slot. Taking it displaced the host's own crash handler (TM
    // crashtool.cpp), and a sibling plugin loading later saved PnmCrashHandler
    // as its "previous" filter - restoring it at unload put a pointer into
    // unmapped code back into the slot. For the serious codes the handler
    // already writes crash.log / crash.dmp before any filter could run.
    // The invalid-parameter handler needs no pairing: with /MT its slot lives
    // in this DLL's own CRT and cannot outlive the image.
    // crash.log always on; crash.dmp / WER LocalDumps follow the "crash_dump"
    // setting, applied right after LoadSettings below.
    g_crash_veh = AddVectoredExceptionHandler(1, PnmCrashHandler);
    _set_invalid_parameter_handler(PnmInvalidParamHandler);
    // Use DLL's HINSTANCE (not EXE's) so resource loading (icons, etc.) works
    HINSTANCE hInst = s_dll_hinst ? s_dll_hinst : (HINSTANCE)GetModuleHandleW(NULL);
    m_popup_created = m_popup.Initialize(hInst);
    if (m_popup_created) {
        // 方案 A（2026-10-18）：锚窗事件跟随的同步回写——事件路径挪完窗
        // 立即更新 m_popup_anchor，HoverTick 的轮询比对因此常态相等、不再
        // 触发全量 UpdateAndShow（轮询保留作注入器剥子类化时的兜底）
        m_popup.SetAnchorMovedCallback(
            [this](const RECT& r) { m_popup_anchor = r; });
    }

    // Plugin config dir: <plugins>\ProcessNetMonitor (GetPluginConfigDir returns
    // the plugins/ folder on 1.86). capture.log / etw_capture.log follow the
    // "debug_logs" setting (default OFF), synced inside LoadSettings. Crash
    // diagnostics: crash.log always on; crash.dmp / werdumps follow
    // "crash_dump" (default ON).
    // Production ETW per-process counter (attaches/starts NT Kernel Logger)
    std::wstring cfg_dir;
    if (cfg_base && cfg_base[0]) {
        cfg_dir = std::wstring(cfg_base) + L"\\ProcessNetMonitor";
    } else {
        // Host never delivered a config dir either: fall back to
        // <dll dir>\ProcessNetMonitor. Standard installs put the DLL right in
        // plugins\, so this still lands on plugins\ProcessNetMonitor\.
        wchar_t dll_path[MAX_PATH] = {};
        GetModuleFileNameW(s_dll_hinst ? s_dll_hinst : (HINSTANCE)GetModuleHandleW(NULL), dll_path, MAX_PATH);
        std::wstring dll_dir(dll_path);
        size_t slash = dll_dir.find_last_of(L"\\");
        if (slash != std::wstring::npos) dll_dir.resize(slash);
        cfg_dir = dll_dir + L"\\ProcessNetMonitor";
    }
    m_detail.SetConfigDir(cfg_dir.c_str());
    // 「退出前先停」的安装窗口：此刻在宿主主线程上（OnInitialize / EI_CONFIG_DIR 都在
    // LoadPlugins 里送达）。它每秒在主线程上试装一次对 TM 主窗的监听，见文件后部的说明。
    CreateExitWatchWindow(hInst);
    m_etw_cap.Start();

    m_detail.LoadHistory();
    m_detail.LoadSettings();   // 读取界面语言等设置（lang 字段）
    // NDIS 支路要等设置读入（ndis_enabled / 采样参数在 LoadSettings 里同步给 NdisCapture）
    m_ndis.Start();
    SyncNdisEnvStatus();
    // 崩溃转储开关依赖刚读入的设置：WER 登记写/删必须排在 LoadSettings 之后
    ApplyCrashDump(m_detail.GetCrashDump(), nullptr);

    // ---- 本地化：扫描 <dll dir>\ProcessNetMonitor\lang\ 目录，按设置加载语言文件 ----
    // 语言文件与 TM 的 language\*.ini 同格式（UTF-8 BOM + [text] section）。
    // 模式：auto=跟随 TM 主程序语言；手动=用户在下拉框选择的 BCP-47。
    // 加载失败/无对应文件时 TR() 返回中文原文兜底，不影响使用。
    {
        wchar_t dll_path[MAX_PATH] = {};
        GetModuleFileNameW(s_dll_hinst ? s_dll_hinst : (HINSTANCE)GetModuleHandleW(NULL), dll_path, MAX_PATH);
        std::wstring dll_dir(dll_path);
        size_t slash = dll_dir.find_last_of(L"\\");
        if (slash != std::wstring::npos) {
            dll_dir = dll_dir.substr(0, slash);
            // 语言文件与插件配置同目录（ProcessNetMonitor\lang\），不占用 plugins 根目录
            std::wstring lang_dir = dll_dir + L"\\ProcessNetMonitor\\lang";
            CreateDirectoryW(lang_dir.c_str(), nullptr);
            I18n::ScanLangFiles(lang_dir);
            // TM 主程序语言（auto 模式匹配用）；GetStringRes 是 1.86 接口，
            // m_app 为空时固定 zh-CN（issue #12 兜底路径）
            const wchar_t* bcp = (m_app ? m_app->GetStringRes(L"BCP_47", L"general") : nullptr);
            I18n::SetTmLang(bcp && bcp[0] ? bcp : L"zh-CN");
            // 用户设置：auto 或具体 BCP-47
            I18n::SetLang(m_detail.GetLangSetting());
            I18n::Reload();
        }
    }

    m_detail_created = m_detail.Initialize(hInst);  // InitColumns 使用已加载的语言

    // Set PacketCapture pointer for connection details
    m_detail.SetCapture(&m_capture);
    // LoadSettings ran before SetCapture, so its log-dir sync hit a null
    // capture pointer - redo it now or capture.log stays empty all session.
    m_detail.SyncDebugLogs();
    // Sync transparent width from settings to static member
    CProcessNetItem::s_transparent_width = m_detail.GetTransparentWidth();
    // Sync Up/Down items visibility master switch (issue #9)
    CProcessNetItem::s_show_speed_items = m_detail.GetShowSpeedItems();

    // IP 归属地库: 检查 DLL 同目录, 缺失则后台自动下载 (不阻塞 UI)
    {
        wchar_t dll_path[MAX_PATH] = {};
        GetModuleFileNameW(s_dll_hinst ? s_dll_hinst : (HINSTANCE)GetModuleHandleW(NULL), dll_path, MAX_PATH);
        std::wstring dll_dir(dll_path);
        size_t slash = dll_dir.find_last_of(L"\\");
        if (slash != std::wstring::npos) {
            dll_dir = dll_dir.substr(0, slash);
            IpGeo::Instance().EnsureDatabase(dll_dir);
        }
    }

    // NOTE: history recording happens inside CDetailWindow::UpdateData (fed by
    // the merged ETW-first stats). We must NOT also record from the legacy
    // OnStats callback - two sources with different cumulative counters
    // (legacy double-counts under TUN) alternate and inflate history deltas.

    // High-frequency data refresh timer (independent of TM's 1s tick);
    // the constructor already initialized the lock, this is a no-op guard
    if (!m_lock_inited) {
        InitializeCriticalSection(&m_data_lock);
        m_lock_inited = true;
    }
    StartRefreshTimer();
}

CProcessNetPlugin::~CProcessNetPlugin() {
    StopRefreshTimer();
    // 进程正在退出（Win8+）时不摘：主窗要么已经销毁，要么随进程一起没，不必碰通用控件库。
    if (!g_pnm_exit_threads_dead) RemoveExitWatch();
    if (m_lock_inited) {
        DeleteCriticalSection(&m_data_lock);
        m_lock_inited = false;
    }
}

void CProcessNetPlugin::OnExtenedInfo(ExtendedInfoIndex index, const wchar_t* data) {
    if (index == EI_CONFIG_DIR && data && data[0]) {
        m_tm_config_dir = data;
        m_capture.SetTMConfigDir(m_tm_config_dir);
        // EI_CONFIG_DIR is delivered synchronously on the host's MAIN thread
        // at load time by both 1.85.x and 1.86 (CPluginManager::LoadPlugins).
        // Under 1.85.x OnInitialize never runs (issue #12), so run the
        // one-time init HERE - NOT on the first DataRequired(): that fires on
        // TM's monitor worker thread (MonitorThreadCallback), and windows
        // created there get no message pump, killing the hover popup.
        EnsureInitialized();
    } else if (index == EI_VALUE_TEXT_COLOR && data && data[0]) {
        // TM passes the value text color right before DrawItem (taskbar & main window)
        CProcessNetItem::s_value_color = (COLORREF)wcstoul(data, nullptr, 10);
        CProcessNetItem::s_has_value_color = true;
    }
}

// ============================================================
// Hover detection & popup management
// ============================================================

// Check if a TrafficMonitor window is the floating main window (not on taskbar)
static bool IsTMMainWindow(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[64] = {};
    GetClassNameW(hwnd, cls, 64);
    if (wcsncmp(cls, L"TrafficMonitor", 14) != 0) return false;

    RECT rc;
    GetWindowRect(hwnd, &rc);

    APPBARDATA abd = { sizeof(abd) };
    UINT state = SHAppBarMessage(ABM_GETTASKBARPOS, &abd);
    if (!state) return true;

    RECT tb = abd.rc;
    switch (abd.uEdge) {
    case ABE_BOTTOM: return rc.top < tb.top;
    case ABE_TOP:    return rc.bottom > tb.bottom;
    case ABE_LEFT:   return rc.right > tb.right;
    case ABE_RIGHT:  return rc.left < tb.left;
    }
    return true;
}

// Check if a TrafficMonitor window is embedded in the taskbar
static bool IsTMTaskbarWindow(HWND hwnd) {
    if (!hwnd) return false;
    wchar_t cls[64] = {};
    GetClassNameW(hwnd, cls, 64);
    if (wcsncmp(cls, L"TrafficMonitor", 14) != 0) return false;

    RECT rc;
    GetWindowRect(hwnd, &rc);

    APPBARDATA abd = { sizeof(abd) };
    UINT state = SHAppBarMessage(ABM_GETTASKBARPOS, &abd);
    if (!state) return false;  // can't determine taskbar position

    // Check if window overlaps with taskbar
    RECT tb = abd.rc;
    RECT inter;
    return IntersectRect(&inter, &rc, &tb) != 0;
}

// Walk the parent chain to find a TrafficMonitor window.
// Dialogs (class #32770) stop the chain: hovering a settings / connection
// dialog (owned by TM) must NOT trigger our popup. The taskbar dialog is
// the exception - its title contains "TrafficMonitorTaskbarWindow" and we
// keep walking up to its parent (the main TM window).
static HWND FindTMWindowInChain(HWND hwnd) {
    for (HWND cur = hwnd; cur; cur = GetParent(cur)) {
        wchar_t cls[64] = {};
        GetClassNameW(cur, cls, 64);
        if (wcsncmp(cls, L"TrafficMonitor", 14) == 0)
            return cur;
        // Popup menu (#32768): hovering any menu (incl. submenus) must NOT
        // trigger our popup - menus are owned by TM but are separate windows
        // (2026-08-05: mouse on a submenu re-showed the popup).
        if (wcscmp(cls, L"#32768") == 0)
            return nullptr;
        if (wcscmp(cls, L"#32770") == 0) {
            wchar_t txt[256] = {};
            GetWindowTextW(cur, txt, 256);
            // Taskbar dialog: keep walking up to its parent (main TM window)
            if (wcsstr(txt, L"TrafficMonitorTaskbarWindow") != nullptr ||
                wcsstr(txt, L"TrafficMonitor") != nullptr)
                continue;
            // Any other dialog (options, connection details, ...): stop
            return nullptr;
        }
    }
    return nullptr;
}

// EnumWindows callback to find all TM windows
struct FindTMWindowsCtx {
    HWND main_wnd = nullptr;   // floating
    HWND taskbar_wnd = nullptr; // in taskbar
};
static BOOL CALLBACK FindTMWindowsProc(HWND hwnd, LPARAM lp) {
    wchar_t cls[64] = {};
    GetClassNameW(hwnd, cls, 64);
    if (wcsncmp(cls, L"TrafficMonitor", 14) != 0) return TRUE;
    auto* ctx = reinterpret_cast<FindTMWindowsCtx*>(lp);
    if (IsTMMainWindow(hwnd)) ctx->main_wnd = hwnd;
    else if (IsTMTaskbarWindow(hwnd)) ctx->taskbar_wnd = hwnd;
    return TRUE;
}

// Classify the TM window under the cursor: main floating window or taskbar window.
// Returns nullptr when the cursor is not over any TrafficMonitor window.
static HWND DetectTMWindow(HWND hover_wnd, bool& is_taskbar) {
    is_taskbar = false;
    if (!hover_wnd) return nullptr;

    // TM's taskbar window is an MFC dialog with class "#32770" and window text
    // "TrafficMonitorTaskbarWindow". Its parent is the main TM window.
    // We must check the hovered window itself BEFORE walking the parent chain,
    // otherwise FindTMWindowInChain returns the parent (main window) and we
    // lose the taskbar context.
    wchar_t wnd_text[256] = {};
    GetWindowTextW(hover_wnd, wnd_text, 256);
    wchar_t hover_cls[64] = {};
    GetClassNameW(hover_wnd, hover_cls, 64);

    if (wcsstr(wnd_text, L"TrafficMonitorTaskbarWindow") != nullptr ||
        (wcscmp(hover_cls, L"#32770") == 0 && wcsstr(wnd_text, L"TrafficMonitor") != nullptr)) {
        // This is the taskbar dialog. Its parent is the main TM window.
        HWND parent = GetParent(hover_wnd);
        if (parent) {
            wchar_t pcls[64] = {};
            GetClassNameW(parent, pcls, 64);
            if (wcsncmp(pcls, L"TrafficMonitor", 14) == 0) {
                is_taskbar = true;
                return parent;  // return the main TM window handle
            }
        }
    }

    // Fallback: walk parent chain for the main floating window
    HWND tm = FindTMWindowInChain(hover_wnd);
    if (!tm) return nullptr;
    if (IsTMTaskbarWindow(tm)) { is_taskbar = true; return tm; }
    if (IsTMMainWindow(tm)) return tm;
    return nullptr;
}

void CProcessNetPlugin::ToggleDetailWindow(HWND parent_wnd) {
    if (!m_detail_created) return;
    if (m_detail.IsVisible())
        m_detail.Hide();
    else
        m_detail.Show(parent_wnd);
}

void CProcessNetPlugin::GetProcessDisplayInfo(
        std::vector<CTooltipPopup::ProcDisplayInfo>& out,
        const std::vector<ProcTraffic>& stats) {
    std::unordered_map<DWORD, CTooltipPopup::ProcDisplayInfo> merged;

    // m_items[].m_recent is mutated by RefreshTick/DataRequired (timer/TM
    // threads) via Update() - iterate only under m_data_lock (unsynchronized
    // unordered_map read+insert/erase was heap corruption 0xc0000374).
    EnterCriticalSection(&m_data_lock);
    for (auto& [pid, rp] : m_items[0].m_recent) {
        auto& d = merged[pid];
        d.name = rp.name;
        d.speed_up = rp.speed_up;
    }
    for (auto& [pid, rp] : m_items[1].m_recent) {
        auto& d = merged[pid];
        d.name = rp.name;
        d.speed_down = rp.speed_down;
    }
    LeaveCriticalSection(&m_data_lock);
    for (auto& st : stats) {
        auto it = merged.find(st.pid);
        if (it != merged.end() && !st.exe_path.empty()) {
            it->second.exe_path = st.exe_path;
        }
    }

    out.clear();
    for (auto& [pid, d] : merged) {
        out.push_back(std::move(d));
    }
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) {
        double sa = (a.speed_up + a.speed_down > 0.01) ? (a.speed_up + a.speed_down) : 0;
        double sb = (b.speed_up + b.speed_down > 0.01) ? (b.speed_up + b.speed_down) : 0;
        return sa > sb;
    });

    if (out.size() > CTooltipPopup::MAX_SHOW)
        out.resize(CTooltipPopup::MAX_SHOW);
}

// ============================================================
// Hover state machine (100ms WM_TIMER on the popup window)
// ============================================================
//
// Behavior:
//   - Hover a TM window (floating main window or taskbar window) for 400ms
//     -> popup shows, anchored to that window.
//   - Move onto the popup itself -> stays open (user can click "查看详细").
//   - Leave everything -> popup hides after a 300ms grace period.
//   - Click on the taskbar item -> pins the popup (survives mouse leave);
//     clicking again dismisses it. See OnMouseEvent.
//   - Right-click / context menu open -> popup hides immediately (no grace,
//     pinned included) and stays suppressed until the menu closes.

void CProcessNetPlugin::UpdateHostTooltip(bool force) {
    if (!m_tooltip_api || !m_detail.GetShowHostTooltip()) {
        m_popup.SetHostTooltip(L"");
        return;
    }
    ULONGLONG now = GetTickCount64();
    if (!force && now - m_host_tooltip_tick < 1000) return;
    m_host_tooltip_tick = now;

    wchar_t text[4096]{};
    auto target = m_popup_is_taskbar ? ITrafficMonitor::TT_TASKBAR : ITrafficMonitor::TT_MAIN_WINDOW;
    if (m_app->CopyTooltipText(target, this, text, ARRAYSIZE(text)))
        m_popup.SetHostTooltip(text);
    else
        m_popup.SetHostTooltip(L"");
}

void CProcessNetPlugin::ShowPopupAt(const RECT& anchor, HWND target, bool is_taskbar) {
    // Snapshot under the lock: RefreshTick (timer thread) rewrites the
    // cached stats concurrently (unsynchronized std::vector copy was heap
    // corruption 0xc0000374).
    std::vector<ProcTraffic> snap;
    double su = 0, sd = 0;
    {
        EnterCriticalSection(&m_data_lock);
        snap = m_cached_stats;
        su = m_cached_up;
        sd = m_cached_down;
        LeaveCriticalSection(&m_data_lock);
    }
    std::vector<CTooltipPopup::ProcDisplayInfo> procs;
    GetProcessDisplayInfo(procs, snap);
    m_popup_is_taskbar = is_taskbar;
    UpdateHostTooltip(true);
    m_popup_anchor = anchor;
    // anchor_hwnd 传 nullptr：锚窗由调用方 SetAnchorHwnd 设定（悬停路径 = TM
    // 主窗口，点击固定路径 = 不动）。target 只是右栏文本的取数对象，悬浮窗
    // 单独记它，换目标时右栏滚动归零
    m_popup.UpdateAndShow(procs, su, sd, anchor, EtwPopupStatus(&m_etw_cap), nullptr, target);
}

void CProcessNetPlugin::HoverTick() {
    // Popup disabled via options: no hover popup at all - TM's native
    // tooltip (which still carries our GetTooltipInfo text) is the only hint.
    if (!m_popup_created || !m_detail.GetPopupEnabled()) return;

    // --- Our popup's menu / options dialog open: freeze the state machine
    // (2026-11-10) ------------------------------------------------------
    // While the popup's own context menu (or the modal options dialog it
    // opened) is up, the cursor legitimately sits outside the popup - the
    // 100ms state machine would otherwise hide the owner out from under
    // the menu (same defect PTM hit and fixed with its m_menu_open guard).
    if (m_popup.IsMenuOpen()) return;

    // --- Context menu open: hide immediately, suppress hover logic ---------
    // No 300ms grace here (the menu must never share the screen with the
    // popup) and pinned popups step aside too. Right-clicks that land on a
    // non-plugin display item never reach OnMouseEvent - this tick-level
    // check is what covers them (worst case one 100ms tick).
    if (IsTMMenuMode()) {
        if (m_popup.IsVisible()) {
            m_popup_pinned = false;
            m_popup.Hide();
        }
        m_hover_target = nullptr;
        m_hover_start_tick = 0;
        m_hover_leave_tick = 0;
        PopTMTooltips();
        return;
    }

    ULONGLONG now = GetTickCount64();

    POINT pt;
    GetCursorPos(&pt);
    HWND hover_wnd = WindowFromPoint(pt);
    bool over_popup = (hover_wnd == m_popup.GetHwnd()) || m_popup.IsHovering();

    bool is_taskbar = false;
    HWND tm_wnd = DetectTMWindow(hover_wnd, is_taskbar);

    // --- show / hide state machine ---
    if (tm_wnd) {
        // Cursor over a TrafficMonitor window
        m_hover_leave_tick = 0;
        // 「换了目标」：右栏有内容时，同一个 TM 主窗口下 主窗口 ↔ 任务栏 也算换
        // （右栏取的是当前悬停目标的提示文本）；右栏为空时只看窗口句柄，
        // 与引入右栏之前的状态机一致
        const bool host_column = !m_popup.HostTooltipEmpty();
        bool switched = tm_wnd != m_hover_target ||
                        (host_column && is_taskbar != m_hover_is_taskbar);
        if (switched) {
            // Switched target window: restart the hover delay
            m_hover_target = tm_wnd;
            m_hover_is_taskbar = is_taskbar;
            m_hover_start_tick = now;
        }
        // 右栏有内容、可见且未固定时换目标：立刻按新目标重显示，右栏才会换成
        // 新目标的文本。右栏为空时不走这一支，仍然只在首次悬停时定位
        if ((!m_popup.IsVisible() && now - m_hover_start_tick >= 400) ||
            (switched && host_column && m_popup.IsVisible() && !m_popup_pinned)) {
            RECT anchor;
            if (is_taskbar) {
                // Use the actual taskbar dialog rect (hover_wnd), not the parent
                // main window rect (tm_wnd). The parent is the floating main window
                // which lives on the desktop, not in the taskbar.
                RECT wr;
                GetWindowRect(hover_wnd, &wr);
                int half = 60;
                anchor = { pt.x - half, wr.top, pt.x + half, wr.bottom };
                if (anchor.left < wr.left) { anchor.left = wr.left; anchor.right = wr.left + 2 * half; }
                if (anchor.right > wr.right) { anchor.right = wr.right; anchor.left = wr.right - 2 * half; }
            } else {
                GetWindowRect(tm_wnd, &anchor);
            }
            // 锚窗 = TM 主窗口（任务栏对话框是它的子窗口）：IsCursorNear 对整棵
            // 子树豁免，光标在任务栏 TM 窗口里挪动不算「靠近」悬浮窗。锚窗句柄
            // 只用于这件事；「右栏取的是哪个目标的文本」由 ShowPopupAt 另行传入
            m_popup.SetAnchorHwnd(tm_wnd);
            ShowPopupAt(anchor, is_taskbar ? hover_wnd : tm_wnd, is_taskbar);
        }
    } else if (!over_popup) {
        // Cursor elsewhere: start/continue the hide grace period.
        // Keep m_hover_target alive while the popup is visible so it can keep
        // following the main window during a drag - the cursor may briefly
        // leave the window while it is being moved (window lags behind).
        m_hover_start_tick = 0;
        if (m_popup.IsVisible() && !m_popup_pinned) {
            if (m_hover_leave_tick == 0) {
                m_hover_leave_tick = now;
            } else if (now - m_hover_leave_tick >= 300) {
                m_popup.Hide();
                m_hover_target = nullptr;
            }
        } else if (!m_popup.IsVisible()) {
            m_hover_target = nullptr;
        }
    } else {
        // Cursor on the popup itself: keep it open
        m_hover_leave_tick = 0;
    }

    // --- anchor event-follow reconcile（方案 A，2026-10-18）---
    // 可见且跟随态（悬浮主窗锚、非固定）才子类化锚窗；Hide() 内部即时卸
    // 载，固定/换目标在此每 tick 收敛。事件路径经回调同步回写
    // m_popup_anchor，下方轮询比对常态相等、不再走全量 UpdateAndShow；
    // 子类化被注入器剥掉时轮询兜底接管（行为=旧版 100ms 跟随）
    {
        HWND follow_wnd = nullptr;
        if (m_popup.IsVisible() && !m_popup_pinned && m_hover_target &&
            !m_hover_is_taskbar && IsWindow(m_hover_target))
            follow_wnd = m_hover_target;
        m_popup.SetAnchorFollow(follow_wnd);
    }

    // --- data refresh while visible (lightweight: no reposition unless anchor moved) ---
    if (m_popup.IsVisible()) {
        UpdateHostTooltip();
        // Snapshot under the lock: RefreshTick (timer thread) rewrites the
        // cached stats concurrently (unsynchronized std::vector copy was
        // heap corruption 0xc0000374).
        std::vector<ProcTraffic> snap;
        double su = 0, sd = 0;
        {
            EnterCriticalSection(&m_data_lock);
            snap = m_cached_stats;
            su = m_cached_up;
            sd = m_cached_down;
            LeaveCriticalSection(&m_data_lock);
        }
        std::vector<CTooltipPopup::ProcDisplayInfo> procs;
        GetProcessDisplayInfo(procs, snap);
        RECT anchor = m_popup_anchor;
        // Follow the floating main window if it moves; taskbar/pinned keep their anchor
        if (!m_popup_pinned && m_hover_target && !m_hover_is_taskbar && IsWindow(m_hover_target)) {
            GetWindowRect(m_hover_target, &anchor);
        }
        if (!EqualRect(&anchor, &m_popup_anchor)) {
            m_popup_anchor = anchor;
            m_popup.SetAnchorHwnd(m_hover_target);
            m_popup.UpdateAndShow(procs, su, sd, anchor, EtwPopupStatus(&m_etw_cap), m_hover_target);
        } else if (m_popup.RepositionIfTooltipsChanged()) {
            // Native tooltip has appeared/moved; popup was already repositioned.
            // Just refresh data without another layout pass.
            m_popup.UpdateData(procs, su, sd, EtwPopupStatus(&m_etw_cap));
        } else {
            m_popup.UpdateData(procs, su, sd, EtwPopupStatus(&m_etw_cap));
        }
    }
}

// ============================================================
// Options dialog - TUN address range settings
// ============================================================

static std::vector<std::wstring> g_new_ranges;  // temp storage for dialog result
static bool g_option_changed = false;

static BOOL CALLBACK OptionsSetFontProc(HWND h, LPARAM lp) {
    SendMessageW(h, WM_SETFONT, (WPARAM)lp, TRUE);
    return TRUE;
}

static int OptionsLayoutRows(HWND hwnd, HDC hdc) {
    // A combo's window rectangle is its closed height.  Use that for the row,
    // and leave the drop-down list free to extend over the following rows.
    // 1026 是崩溃转储开关，排在调试日志之后；1027 是「在浮窗中显示 TrafficMonitor
    // 鼠标提示」，只在宿主提供 CopyTooltipText 时才创建（见 WM_CREATE）。
    const int rows[][3] = {
        {1002, 1003}, {1005, 1004}, {1012}, {1010}, {1007},
        {1011, 1008, 1009}, {1006}, {1026}, {1013}, {1020}, {1015, 1014},
        {1019, 1018}, {1021, 1022}, {1023, 1024, 1025}, {1027}, {IDOK, IDCANCEL},
    };
    int y = 10;
    for (const auto& row : rows) {
        HWND controls[ARRAYSIZE(row)] = {};
        RECT rects[ARRAYSIZE(row)] = {};
        int heights[ARRAYSIZE(row)] = {};
        int row_height = 0;
        if (row[0] == IDOK) y += 8;
        for (size_t i = 0; i < ARRAYSIZE(row) && row[i]; ++i) {
            HWND control = GetDlgItem(hwnd, row[i]);
            if (!control) continue;
            controls[i] = control;
            RECT& rect = rects[i];
            GetWindowRect(control, &rect);
            MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rect, 2);

            wchar_t cls[32] = {};
            GetClassNameW(control, cls, ARRAYSIZE(cls));
            TEXTMETRICW metrics = {};
            HFONT font = (HFONT)SendMessageW(control, WM_GETFONT, 0, 0);
            HGDIOBJ old_font = hdc && font ? SelectObject(hdc, font) : nullptr;
            if (hdc) GetTextMetricsW(hdc, &metrics);
            if (old_font) SelectObject(hdc, old_font);
            const int line_height = metrics.tmHeight + metrics.tmExternalLeading;
            int height = rect.bottom - rect.top;
            if (lstrcmpW(cls, L"ComboBox") == 0) {
                const LRESULT selection_height = SendMessageW(control, CB_GETITEMHEIGHT, (WPARAM)-1, 0);
                if (selection_height != CB_ERR && selection_height < line_height + 4) {
                    SendMessageW(control, CB_SETITEMHEIGHT, (WPARAM)-1, line_height + 4);
                    RECT closed = {};
                    GetWindowRect(control, &closed);
                    height = closed.bottom - closed.top;
                }
                // Move without changing the drop-down list's size.
                rect.bottom = rect.top + height;
            } else if (lstrcmpW(cls, L"Static") == 0) {
                height = max(20, line_height + 4);
            } else if (lstrcmpW(cls, L"Edit") == 0) {
                RECT client = {};
                GetClientRect(control, &client);
                const int borders = height - (client.bottom - client.top);
                height = max(24, line_height + borders + 6);
            } else if (lstrcmpW(cls, L"Button") == 0) {
                const DWORD type = GetWindowLongPtrW(control, GWL_STYLE) & BS_TYPEMASK;
                height = type == BS_AUTOCHECKBOX ? max(22, line_height + 6) : max(24, line_height + 8);
            }
            heights[i] = height;
            row_height = max(row_height, height);
        }
        for (size_t i = 0; i < ARRAYSIZE(row) && row[i]; ++i) {
            if (!controls[i]) continue;
            const RECT& rect = rects[i];
            const int height = heights[i];
            UINT flags = SWP_NOZORDER | SWP_NOACTIVATE;
            if (height == rect.bottom - rect.top) flags |= SWP_NOSIZE;
            SetWindowPos(controls[i], nullptr, rect.left, y + (row_height - height) / 2,
                         rect.right - rect.left, height, flags);
        }
        // 行里没有控件（1027 未创建）时不占高度，下面的行紧接上来
        if (row_height) y += row_height + 4;
    }
    return y + 6;
}

// Forward declaration: auto-resize controls to fit translated text
static void OptionsAdjustLayout(HWND hwnd);

// 语言切换后刷新选项对话框全部文本（控件文本是创建时用 TR() 固化的）
// 悬浮窗背景效果下拉填充（对话框创建 / 语言切换重填共用）。低系统
// （<Win10 1703，SWCA 磨砂不渲染）给亚克力/模糊两项加需求标注——仍可
// 选择，保存与生效处统一降级透明档
static void OptionsFillEffectCombo(HWND hEffCombo, int cur_sel) {
    if (!hEffCombo) return;
    bool blur_ok = PNM_IsAccentBlurSupported();
    SendMessageW(hEffCombo, CB_RESETCONTENT, 0, 0);
    SendMessageW(hEffCombo, CB_ADDSTRING, 0,
        (LPARAM)TR(blur_ok ? L"亚克力" : L"亚克力（需 Win10 1703+）"));
    SendMessageW(hEffCombo, CB_ADDSTRING, 0, (LPARAM)TR(L"透明"));
    SendMessageW(hEffCombo, CB_ADDSTRING, 0,
        (LPARAM)TR(blur_ok ? L"模糊" : L"模糊（需 Win10 1703+）"));
    SendMessageW(hEffCombo, CB_ADDSTRING, 0, (LPARAM)TR(L"不透明"));
    SendMessageW(hEffCombo, CB_SETCURSEL, cur_sel < 0 ? 0 : cur_sel, 0);
}

// 低系统保存校正：亚克力/模糊在 <Win10 1703 上不可渲染，存档值直接落
// 透明档（与 ApplyBackdrop 生效降级同规则，配置与观感永远一致）
static int OptionsClampEffectForOS(int eff) {
    if ((eff == 0 || eff == 2) && !PNM_IsAccentBlurSupported()) return 1;
    return eff;
}

static void OptionsApplyLang(HWND hwnd) {
    if (!hwnd) return;
    SetWindowTextW(hwnd, TR(L"\x63D2\x4EF6\x8BBE\x7F6E"));
    SetWindowTextW(GetDlgItem(hwnd, 1002), TR(L"\x900F\x660E\x533A\x57DF\x5BBD\x5EA6\xFF08px\xFF09:"));
    SetWindowTextW(GetDlgItem(hwnd, 1005), TR(L"\x5237\x65B0\x95F4\x9694\xFF08ms\xFF09:"));
    SetWindowTextW(GetDlgItem(hwnd, 1012), TR(L"\u542F\u7528\u8FDE\u63A5\u5F52\u5C5E\u5730\u663E\u793A\uFF08\u5173\u95ED\u540E\u4E0D\u4E0B\u8F7D\u5E93\uFF09"));
    SetWindowTextW(GetDlgItem(hwnd, 1010), TR(L"IP\u5E93\u4E0B\u8F7D\u8D70\u4EE3\u7406\u5730\u5740\uFF08\u652F\u6301 http/socks5\uFF0C\u7559\u7A7A=\u76F4\u8FDE\uFF09"));
    SetWindowTextW(GetDlgItem(hwnd, 1011), TR(L"IP\u5E93\u81EA\u52A8\u66F4\u65B0\u95F4\u9694\uFF08\u5929\uFF0C\u9ED8\u8BA47\uFF09"));
    SetWindowTextW(GetDlgItem(hwnd, 1009), TR(L"\u7ACB\u5373\u66F4\u65B0"));
    SetWindowTextW(GetDlgItem(hwnd, 1006), TR(L"\u8C03\u8BD5\u65E5\u5FD7\uFF08\u5199\u5165\u63D2\u4EF6\u76EE\u5F55 debug\\\uFF09"));
    SetWindowTextW(GetDlgItem(hwnd, 1026), TR(L"崩溃转储（崩溃时保存内存快照）"));
    SetWindowTextW(GetDlgItem(hwnd, 1013), TR(L"\u5728 TrafficMonitor \u9F20\u6807\u60AC\u505C\u63D0\u793A\u4E2D\u663E\u793A\u8FDB\u7A0B\u7F51\u901F\u4FE1\u606F"));
    SetWindowTextW(GetDlgItem(hwnd, 1020), TR(L"启用悬浮网速提示（关闭后仅 TrafficMonitor 官方悬停提示）"));
    // 1027 只在宿主提供 CopyTooltipText 时才创建（见 WM_CREATE）
    HWND hHostTooltipOpt = GetDlgItem(hwnd, 1027);
    if (hHostTooltipOpt)
        SetWindowTextW(hHostTooltipOpt, TR(L"在浮窗中显示 TrafficMonitor 鼠标提示"));
    SetWindowTextW(GetDlgItem(hwnd, 1015), TR(L"\u754C\u9762\u8BED\u8A00"));
    SetWindowTextW(GetDlgItem(hwnd, 1019), TR(L"\u989C\u8272\u6A21\u5F0F"));
    SetWindowTextW(GetDlgItem(hwnd, 1021), TR(L"悬浮窗背景"));
    SetWindowTextW(GetDlgItem(hwnd, 1023), TR(L"悬浮窗透明度（10-100，10 最透 100 最实，不透明模式除外）"));
    // 重填背景效果下拉（保持当前选择）
    OptionsFillEffectCombo(GetDlgItem(hwnd, 1022),
        (int)SendMessageW(GetDlgItem(hwnd, 1022), CB_GETCURSEL, 0, 0));
    // 重填颜色模式下拉（保持当前选择）
    HWND hColorCombo = GetDlgItem(hwnd, 1018);
    if (hColorCombo) {
        int cur_c = (int)SendMessageW(hColorCombo, CB_GETCURSEL, 0, 0);
        SendMessageW(hColorCombo, CB_RESETCONTENT, 0, 0);
        SendMessageW(hColorCombo, CB_ADDSTRING, 0, (LPARAM)TR(L"\u81EA\u52A8"));
        SendMessageW(hColorCombo, CB_ADDSTRING, 0, (LPARAM)TR(L"\u6DF1\u8272"));
        SendMessageW(hColorCombo, CB_ADDSTRING, 0, (LPARAM)TR(L"\u6D45\u8272"));
        SendMessageW(hColorCombo, CB_SETCURSEL, cur_c < 0 ? 0 : cur_c, 0);
    }
    // 重填语言下拉：item0 = 跟随系统，其余为扫描到的语言（保持当前选择）
    HWND hCombo = GetDlgItem(hwnd, 1014);
    if (hCombo) {
        int cur = (int)SendMessageW(hCombo, CB_GETCURSEL, 0, 0);
        SendMessageW(hCombo, CB_RESETCONTENT, 0, 0);
        SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)TR(L"\u8DDF\u968F\u7CFB\u7EDF"));
        // By value: GetLangList() returns a thread-safe snapshot copy.
        for (const auto lang : I18n::GetLangList()) {
            SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)lang.display_name.c_str());
        }
        SendMessageW(hCombo, CB_SETCURSEL, cur < 0 ? 0 : cur, 0);
    }
    // Re-measure and resize controls/dialog for the new language
    OptionsAdjustLayout(hwnd);
}

// 语言选择变化：保存设置 + 重载语言表 + 刷新所有窗口
static void OptionsApplyLanguageChange(HWND hwnd) {
    HWND hCombo = GetDlgItem(hwnd, 1014);
    int sel = hCombo ? (int)SendMessageW(hCombo, CB_GETCURSEL, 0, 0) : 0;
    std::wstring mode = L"auto";
    // By value: GetLangList() returns a thread-safe snapshot copy.
    const auto langs = I18n::GetLangList();
    if (sel > 0 && sel - 1 < (int)langs.size()) {
        mode = langs[sel - 1].bcp47;
    }
    auto& plugin = CProcessNetPlugin::Instance();
    plugin.m_detail.SetLangSetting(mode);
    plugin.m_detail.SaveSettings();
    I18n::SetLang(mode);
    I18n::Reload();
    // 详情窗口/悬浮提示：统一走 WM_PNM_LANG_CHANGED（列头重取翻译 + 双向重测列宽 + 窗口宽跟随）
    if (plugin.m_detail.GetHwnd()) PostMessage(plugin.m_detail.GetHwnd(), WM_PNM_LANG_CHANGED, 0, 0);
    if (plugin.m_popup.GetHwnd()) PostMessage(plugin.m_popup.GetHwnd(), WM_PNM_LANG_CHANGED, 0, 0);
    // 选项对话框自身文本
    OptionsApplyLang(hwnd);
}

// Auto-resize controls and dialog to fit translated text (bi-directional:
// language switch shrinks back as well as expands).
// STATIC/BUTTON: fit to measured text; EDIT/COMBOBOX: keep creation width
// (combos handled separately below).
// Called after WM_CREATE and after runtime language changes.
static void OptionsAdjustLayout(HWND hwnd) {
    const int MARGIN = 20;
    const int CTRL_PAD = 12;
    const int CHK_PAD = 32;   // checkbox/radio: 图标 + 内边距
    const int BTN_PAD = 32;   // push button: 两侧内边距
    const int MIN_CTRL_W = 60; // 收缩下限，防止极端译文把控件缩没

    // 目标宽度（max_right）只收「本轮布局的输入」。右锚控件（Step 3/4
    // 贴窗口右缘，位置 = 窗口宽-15）与行控件（Step 1.5/1.6 挪到 label
    // 右侧）的位置是布局的**输出**：若按进入函数时的旧位置计入，
    // desired = 上轮宽-MARGIN 系数项，每次语言切换窗口净涨一截、来回
    // 切单调变宽（2026-10-21 实测每往返 +30px = 右锚环 +5 + 按钮译文
    // 宽度差叠在旧 x 上 +20）。右锚/行控件由 Step 1.5/1.6/3/4 按新宽
    // 度重摆，不参与宽度决策。
    auto is_right_anchored = [](int id) {
        return id == 1003 || id == 1004 || id == 1008 || id == 1009
            || id == IDOK || id == IDCANCEL;
    };
    auto is_row_ctrl = [](int id) {
        // 1025（透明度值）x=滑条右缘+8，同属布局输出（漏掉它会把上个
        // 语言的滑条位置泄入本轮，zh 态被 en 的旧位置锁死回缩不去）
        return id == 1014 || id == 1018 || id == 1022 || id == 1025;
    };

    HFONT hDlgFont = (HFONT)SendMessageW(hwnd, WM_GETFONT, 0, 0);
    HDC hdc = GetDC(hwnd);
    HFONT hOld = hDlgFont ? (HFONT)SelectObject(hdc, hDlgFont) : nullptr;
    const int desired_cy = OptionsLayoutRows(hwnd, hdc);

    int max_right = 0;

    // Step 1: fit STATIC / BUTTON controls to their text (expand or shrink)
    HWND hChild = GetWindow(hwnd, GW_CHILD);
    while (hChild) {
        wchar_t cls[16] = {};
        GetClassNameW(hChild, cls, 16);
        bool is_button = (lstrcmpW(cls, L"Button") == 0);
        bool is_static = (lstrcmpW(cls, L"Static") == 0);
        if (is_button || is_static) {
            wchar_t buf[512] = {};
            GetWindowTextW(hChild, buf, 512);
            int needed = MIN_CTRL_W;
            if (buf[0]) {
                DWORD style = (DWORD)GetWindowLongPtrW(hChild, GWL_STYLE);
                // BS_PUSHBUTTON == 0，不能直接用 style & BS_PUSHBUTTON 判断，
                // 必须用 BS_TYPEMASK 比较（否则按钮永远拿不到内边距，文本被省略）
                DWORD type = style & BS_TYPEMASK;
                bool is_push = (type == BS_PUSHBUTTON);
                bool is_chk = (type == BS_AUTOCHECKBOX || type == BS_AUTORADIOBUTTON);
                int pad = is_push ? BTN_PAD : (is_chk ? CHK_PAD : CTRL_PAD);
                // 用控件自身的字体测量（WM_CREATE 时已统一设为 DEFAULT_GUI_FONT），
                // 不能用对话框字体——对话框本身没设字体，口径不一致会导致实测偏窄、文本折行
                HFONT hCtrlFont = (HFONT)SendMessageW(hChild, WM_GETFONT, 0, 0);
                if (!hCtrlFont) hCtrlFont = hDlgFont;
                int text_w = PNM_MeasureText(hdc, hCtrlFont, buf);
                // 加 10% 冗余，抵消 GetTextExtent 与主题绘制（DrawThemeText）的舍入差异，
                // 避免"刚好差 1-2px"触发省略号
                needed = text_w + pad + text_w / 10 + 2;
                if (needed < MIN_CTRL_W) needed = MIN_CTRL_W;
            }

            RECT rc;
            GetWindowRect(hChild, &rc);
            MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rc, 2);
            int cur_w = rc.right - rc.left;
            if (needed != cur_w) {
                SetWindowPos(hChild, nullptr, 0, 0, needed, rc.bottom - rc.top,
                             SWP_NOMOVE | SWP_NOZORDER);
            }
            int right = rc.left + needed;
            int cid = GetDlgCtrlID(hChild);
            if (!is_right_anchored(cid) && !is_row_ctrl(cid) && right > max_right)
                max_right = right;
        } else if (lstrcmpW(cls, L"Edit") == 0 || lstrcmpW(cls, L"ComboBox") == 0) {
            // EDIT/COMBOBOX 宽度不随文本调整；左锚的（如代理地址 1007）按
            // 当前右缘计入对话框最小宽度，防止对话框收缩后宽编辑框溢出。
            // 右锚/行控件跳过——它们的位置由 Step 1.5/1.6/3 重摆，旧位置
            // 计入会污染目标宽度（见函数头注释）
            int id = GetDlgCtrlID(hChild);
            if (!is_right_anchored(id) && !is_row_ctrl(id)) {
                RECT rc;
                GetWindowRect(hChild, &rc);
                MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rc, 2);
                if (rc.right > max_right) max_right = rc.right;
            }
        }
        hChild = GetWindow(hChild, GW_HWNDNEXT);
    }

    // Step 1.5: language combo (1014) fits the longest language name
    HWND hLangCombo = GetDlgItem(hwnd, 1014);
    if (hLangCombo) {
        HFONT hComboFont = (HFONT)SendMessageW(hLangCombo, WM_GETFONT, 0, 0);
        if (!hComboFont) hComboFont = hDlgFont;
        int max_item_w = 0;
        int cnt = (int)SendMessageW(hLangCombo, CB_GETCOUNT, 0, 0);
        for (int i = 0; i < cnt; i++) {
            int len = (int)SendMessageW(hLangCombo, CB_GETLBTEXTLEN, i, 0);
            if (len <= 0) continue;
            std::vector<wchar_t> tmp(len + 1);
            SendMessageW(hLangCombo, CB_GETLBTEXT, i, (LPARAM)tmp.data());
            int w = PNM_MeasureText(hdc, hComboFont, tmp.data());
            if (w > max_item_w) max_item_w = w;
        }
        int combo_w = max_item_w + 40;  // 文本 + 下拉箭头 + 边距（含 10% 冗余）
        if (combo_w < 120) combo_w = 120;
        SendMessageW(hLangCombo, CB_SETDROPPEDWIDTH, (WPARAM)(combo_w - 6), 0);
        RECT rc;
        GetWindowRect(hLangCombo, &rc);
        MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rc, 2);
        if (combo_w != rc.right - rc.left) {
            RECT dropped = rc;
            SendMessageW(hLangCombo, CB_GETDROPPEDCONTROLRECT, 0, (LPARAM)&dropped);
            SetWindowPos(hLangCombo, nullptr, 0, 0, combo_w, dropped.bottom - dropped.top,
                         SWP_NOMOVE | SWP_NOZORDER);
        }
        // 右缘不计入 max_right：1014 属行控件，Step 1.6 挪到 label 右侧后
        // 按最终位置统一计入（这里若按旧 x 计入同样污染目标宽度）
    }

    // Step 1.6: label+control rows — the control must sit right of its
    // (just re-measured) label. Step 1 widens STATIC labels to their text;
    // without this pass a long translation (English "Popup backdrop",
    // "Color scheme") runs under the fixed-x combo/edit that was positioned
    // for Chinese (2026-10-16 咩咩 screenshot). Chinese keeps the original
    // x via min_x, so the dialog never gets wider than it has to be.
    struct LabelRow { int label_id; int ctrl_id; int min_x; };
    const LabelRow rows[] = {
        { 1015, 1014, 90 },   // 界面语言 + combo
        { 1019, 1018, 100 },  // 颜色模式 + combo
        { 1021, 1022, 100 },  // 悬浮窗背景 + combo
        { 1023, 1024, 100 },  // 悬浮窗透明度 + edit
    };
    for (const auto& row : rows) {
        HWND hLab = GetDlgItem(hwnd, row.label_id);
        HWND hCtrl = GetDlgItem(hwnd, row.ctrl_id);
        if (!hLab || !hCtrl) continue;
        RECT rl, rcc;
        GetWindowRect(hLab, &rl);
        GetWindowRect(hCtrl, &rcc);
        MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rl, 2);
        MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rcc, 2);
        int new_x = rl.right + 8;
        if (new_x < row.min_x) new_x = row.min_x;
        if (new_x != rcc.left) {
            SetWindowPos(hCtrl, nullptr, new_x, rcc.top, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER);
        }
        int right = new_x + (rcc.right - rcc.left);
        if (right > max_right) max_right = right;
    }

    // 透明度值显示（1025）贴滑条（1024）右侧——它不是 label 行，是滑条的
    // 尾巴，单独挪（语言切换后滑条 x 被 Step 1.6 重排，它必须跟过去）
    {
        HWND hTrack = GetDlgItem(hwnd, 1024);
        HWND hVal = GetDlgItem(hwnd, 1025);
        if (hTrack && hVal) {
            RECT rt, rv;
            GetWindowRect(hTrack, &rt);
            GetWindowRect(hVal, &rv);
            MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rt, 2);
            MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rv, 2);
            int nx = rt.right + 8;
            if (nx != rv.left) {
                SetWindowPos(hVal, nullptr, nx, rv.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
            }
            int right = nx + (rv.right - rv.left);
            if (right > max_right) max_right = right;
        }
    }

    if (hOld) SelectObject(hdc, hOld);
    ReleaseDC(hwnd, hdc);

    // Step 2: Fit dialog width to controls (expand or shrink), capped to the
    // work area of the monitor the dialog is on (not the primary screen —
    // multi-monitor dialog must stay within its own monitor)
    RECT rcClient;
    GetClientRect(hwnd, &rcClient);
    HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    bool has_mon = (GetMonitorInfoW(hMon, &mi) != FALSE);
    int mon_w = has_mon ? (mi.rcWork.right - mi.rcWork.left)
                        : GetSystemMetrics(SM_CXSCREEN);
    int desired_cx = max(500, max_right + MARGIN);
    if (desired_cx > mon_w - 40) desired_cx = mon_w - 40;
    if (desired_cx != rcClient.right || desired_cy != rcClient.bottom) {

        // resize 保持窗口当前中心，不重新以父窗居中——父窗是任务栏窄条，
        // 以它为中心会把对话框拽出屏幕底边（语言切换必触发 resize，双向
        // 都出屏）。再 clamp 到所在显示器工作区，与 ShowOptionsDialog 打开
        // 时的定位同规则
        RECT rcCur;
        GetWindowRect(hwnd, &rcCur);
        int new_w = rcCur.right - rcCur.left + desired_cx - rcClient.right;
        int new_h = rcCur.bottom - rcCur.top + desired_cy - rcClient.bottom;
        int x = rcCur.left + ((rcCur.right - rcCur.left) - new_w) / 2;
        int y = rcCur.top + ((rcCur.bottom - rcCur.top) - new_h) / 2;
        if (has_mon) {
            const RECT& wa = mi.rcWork;
            if (x > wa.right - new_w) x = wa.right - new_w;
            if (y > wa.bottom - new_h) y = wa.bottom - new_h;
            if (x < wa.left) x = wa.left;
            if (y < wa.top) y = wa.top;
        }
        SetWindowPos(hwnd, nullptr, x, y, new_w, new_h, SWP_NOZORDER);
        GetClientRect(hwnd, &rcClient);
    }

    // Step 3: Anchor right-side controls to dialog width
    int dlg_w = rcClient.right;
    // Refresh combo (1004): anchor to right
    HWND hRefresh = GetDlgItem(hwnd, 1004);
    if (hRefresh) {
        RECT rc; GetWindowRect(hRefresh, &rc);
        MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rc, 2);
        int combo_w = rc.right - rc.left;
        int new_x = dlg_w - 15 - combo_w;
        SetWindowPos(hRefresh, nullptr, new_x, rc.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    }
    // Width edit (1003): anchor to right
    HWND hWidthEdit = GetDlgItem(hwnd, 1003);
    if (hWidthEdit) {
        RECT rc; GetWindowRect(hWidthEdit, &rc);
        MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rc, 2);
        int edit_w = rc.right - rc.left;
        int new_x = dlg_w - 15 - edit_w;
        SetWindowPos(hWidthEdit, nullptr, new_x, rc.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    }
    // Update Now button (1009): anchor to right; measure its actual width first
    HWND hUpdateBtn = GetDlgItem(hwnd, 1009);
    int update_btn_w = 0;
    if (hUpdateBtn) {
        RECT rc; GetWindowRect(hUpdateBtn, &rc);
        MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rc, 2);
        update_btn_w = rc.right - rc.left;
        int new_x = dlg_w - 15 - update_btn_w;
        SetWindowPos(hUpdateBtn, nullptr, new_x, rc.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    }
    // Days edit (1008): anchor to left of Update button (use its actual width)
    HWND hDaysEdit = GetDlgItem(hwnd, 1008);
    if (hDaysEdit) {
        RECT rc; GetWindowRect(hDaysEdit, &rc);
        MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rc, 2);
        int edit_w = rc.right - rc.left;
        int new_x = dlg_w - 15 - update_btn_w - 10 - edit_w;
        SetWindowPos(hDaysEdit, nullptr, new_x, rc.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    }

    // Step 4: Right-align OK/Cancel with max_right
    // Cancel 右缘对齐 dlg_w-15（与立即更新/刷新下拉同一右基线），OK 右缘贴
    // Cancel 左缘留 6px 间距。不能给 OK 用固定右偏移：Step 1 已按文字实测
    // 改了两按钮宽度，固定偏移算出的 OK 右缘会落进 Cancel 左边缘（重叠 ~7px）
    HWND hCancelBtn = GetDlgItem(hwnd, IDCANCEL);
    if (hCancelBtn) {
        RECT rc;
        GetWindowRect(hCancelBtn, &rc);
        MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rc, 2);
        int new_x = dlg_w - (rc.right - rc.left) - 15;
        if (new_x < 10) new_x = 10;
        SetWindowPos(hCancelBtn, nullptr, new_x, rc.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    }
    HWND hOkBtn = GetDlgItem(hwnd, IDOK);
    if (hOkBtn) {
        RECT rc;
        GetWindowRect(hOkBtn, &rc);
        MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rc, 2);
        int new_x = 10;
        if (hCancelBtn) {
            RECT rcC;
            GetWindowRect(hCancelBtn, &rcC);
            MapWindowPoints(HWND_DESKTOP, hwnd, (LPPOINT)&rcC, 2);
            new_x = rcC.left - (rc.right - rc.left) - 6;
        }
        if (new_x < 10) new_x = 10;
        SetWindowPos(hOkBtn, nullptr, new_x, rc.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    }
}


// 透明度编辑框的启用状态：TranslucentTB 语义下 tint 颜色 alpha=背景浓度，
// 三种透明系模式（亚克力/透明/模糊）都开放调节；仅「不透明」（eff==3，
// 无效果层）禁用
static void OptionsUpdateOpacityEnabled(HWND hwnd, int eff) {
    BOOL enable = (eff != 3);
    EnableWindow(GetDlgItem(hwnd, 1024), enable);
    EnableWindow(GetDlgItem(hwnd, 1023), enable);
    EnableWindow(GetDlgItem(hwnd, 1025), enable);
}

static LRESULT CALLBACK OptionsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        // Transparent area width label
        CreateWindowW(L"STATIC", TR(L"\x900F\x660E\x533A\x57DF\x5BBD\x5EA6\xFF08px\xFF09:"),
            WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 10, 12, 260, 20, hwnd, (HMENU)1002, nullptr, nullptr);
        // Width edit
        wchar_t width_buf[16];
        swprintf_s(width_buf, L"%d", CProcessNetItem::s_transparent_width);
        CreateWindowW(L"EDIT", width_buf,
            WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER,
            280, 10, 130, 24, hwnd, (HMENU)1003, nullptr, nullptr);

        // Refresh interval label + combo (100/250/500/1000 ms)
        CreateWindowW(L"STATIC", TR(L"\x5237\x65B0\x95F4\x9694\xFF08ms\xFF09:"),
            WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 10, 44, 260, 20, hwnd, (HMENU)1005, nullptr, nullptr);
        HWND hCombo = CreateWindowW(L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
            190, 42, 130, 120, hwnd, (HMENU)1004, nullptr, nullptr);
        {
            static const wchar_t* items[] = { L"100", L"250", L"500", L"1000" };
            for (int i = 0; i < 4; i++) SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)items[i]);
            int cur = CProcessNetPlugin::Instance().m_detail.GetRefreshMs();
            int idx = 1;
            if (cur <= 100) idx = 0; else if (cur <= 250) idx = 1; else if (cur <= 500) idx = 2; else idx = 3;
            SendMessageW(hCombo, CB_SETCURSEL, idx, 0);
        }

        // 启用归属地显示 checkbox (第3行)
        CreateWindowW(L"BUTTON", TR(L"\u542F\u7528\u8FDE\u63A5\u5F52\u5C5E\u5730\u663E\u793A\uFF08\u5173\u95ED\u540E\u4E0D\u4E0B\u8F7D\u5E93\uFF09"),
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
            10, 70, 580, 22, hwnd, (HMENU)1012, nullptr, nullptr);
        if (IpGeo::Instance().IsEnabled())
            SendMessageW(GetDlgItem(hwnd, 1012), BM_SETCHECK, BST_CHECKED, 0);

        // ---- IP 库设置 ----
        // 代理服务器 label + edit (placeholder 提示)
        CreateWindowW(L"STATIC", TR(L"IP\u5E93\u4E0B\u8F7D\u8D70\u4EE3\u7406\u5730\u5740\uFF08\u652F\u6301 http/socks5\uFF0C\u7559\u7A7A=\u76F4\u8FDE\uFF09"),
            WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 10, 100, 610, 20, hwnd, (HMENU)1010, nullptr, nullptr);
        HWND hProxyEdit = CreateWindowW(L"EDIT", IpGeo::Instance().GetProxy().c_str(),
            WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL,
            10, 122, 610, 24, hwnd, (HMENU)1007, nullptr, nullptr);
        // 占位提示 (EM_SETCUEBANNER 由 comctl32 处理, 无需额外样式; 注意 0x2000 是 ES_NUMBER 不能加!)
        SendMessageW(hProxyEdit, EM_SETCUEBANNER, TRUE, (LPARAM)TR(L"http://127.0.0.1:7890 \u6216 socks5://127.0.0.1:1080 \u7B49"));

        // 更新间隔 label + edit
        CreateWindowW(L"STATIC", TR(L"IP\u5E93\u81EA\u52A8\u66F4\u65B0\u95F4\u9694\uFF08\u5929\uFF0C\u9ED8\u8BA47\uFF09"),
            WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 10, 154, 500, 20, hwnd, (HMENU)1011, nullptr, nullptr);
        wchar_t days_buf[16];
        swprintf_s(days_buf, L"%d", IpGeo::Instance().GetUpdateDays());
        CreateWindowW(L"EDIT", days_buf,
            WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER,
            265, 152, 50, 24, hwnd, (HMENU)1008, nullptr, nullptr);

        // 立即更新按钮
        CreateWindowW(L"BUTTON", TR(L"\u7ACB\u5373\u66F4\u65B0"),
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 460, 152, 110, 24, hwnd, (HMENU)1009, nullptr, nullptr);

        // Debug-log checkbox (default OFF)
        CreateWindowW(L"BUTTON",
            TR(L"\u8C03\u8BD5\u65E5\u5FD7\uFF08\u5199\u5165\u63D2\u4EF6\u76EE\u5F55 debug\\\uFF09"),
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
            10, 186, 610, 22, hwnd, (HMENU)1006, nullptr, nullptr);
        if (CProcessNetPlugin::Instance().m_detail.GetDebugLogs())
            SendMessageW(GetDlgItem(hwnd, 1006), BM_SETCHECK, BST_CHECKED, 0);

        // Crash-dump checkbox (default ON): crash.dmp + WER LocalDumps.
        // crash.log is not gated - a few lines of text, and the only crash
        // trace left when dumps are off (issue #20)
        CreateWindowW(L"BUTTON", TR(L"崩溃转储（崩溃时保存内存快照）"),
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
            10, 214, 300, 22, hwnd, (HMENU)1026, nullptr, nullptr);
        if (CProcessNetPlugin::Instance().m_detail.GetCrashDump())
            SendMessageW(GetDlgItem(hwnd, 1026), BM_SETCHECK, BST_CHECKED, 0);

        // NDIS 支路开关（默认 ON）：桥接到物理网卡的虚拟机 / 驱动转发流量计入统计。
        // 与崩溃转储同一行右半。运行期切换立即生效（Start/Stop 不需要重启）。
        CreateWindowW(L"BUTTON", TR(L"统计虚拟机/桥接流量"),
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
            320, 214, 300, 22, hwnd, (HMENU)1028, nullptr, nullptr);
        if (CProcessNetPlugin::Instance().m_detail.GetNdisEnabled())
            SendMessageW(GetDlgItem(hwnd, 1028), BM_SETCHECK, BST_CHECKED, 0);

        // Show/hide the plugin's section in TM's native hover tooltip
        // (issue #9: the plugin already has its own popup/detail window).
        // Only controls GetTooltipInfo(); the resident Up/Down items are
        // unaffected.
        CreateWindowW(L"BUTTON",
            TR(L"\u5728 TrafficMonitor \u9F20\u6807\u60AC\u505C\u63D0\u793A\u4E2D\u663E\u793A\u8FDB\u7A0B\u7F51\u901F\u4FE1\u606F"),
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
            10, 242, 610, 22, hwnd, (HMENU)1013, nullptr, nullptr);
        if (CProcessNetItem::s_show_speed_items)
            SendMessageW(GetDlgItem(hwnd, 1013), BM_SETCHECK, BST_CHECKED, 0);

        // Enable/disable our own hover popup (the dark window that pops up
        // when hovering a TM window). OFF = TM's native tooltip (with our
        // GetTooltipInfo text, if the switch above is on) is the only hint.
        // Default ON.
        CreateWindowW(L"BUTTON",
            TR(L"启用悬浮网速提示（关闭后仅 TrafficMonitor 官方悬停提示）"),
            WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
            10, 270, 610, 22, hwnd, (HMENU)1020, nullptr, nullptr);
        if (CProcessNetPlugin::Instance().m_detail.GetPopupEnabled())
            SendMessageW(GetDlgItem(hwnd, 1020), BM_SETCHECK, BST_CHECKED, 0);

        // 界面语言 label + combo (跟随系统 + 扫描到的语言)
        CreateWindowW(L"STATIC", TR(L"\u754C\u9762\u8BED\u8A00"),
            WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 10, 298, 90, 20, hwnd, (HMENU)1015, nullptr, nullptr);
        HWND hLangCombo = CreateWindowW(L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
            90, 296, 190, 200, hwnd, (HMENU)1014, nullptr, nullptr);
        {
            SendMessageW(hLangCombo, CB_ADDSTRING, 0, (LPARAM)TR(L"\u8DDF\u968F\u7CFB\u7EDF"));
            int cur = 0;
            // By value: GetLangList() returns a thread-safe snapshot copy.
            const auto langs = I18n::GetLangList();
            std::wstring cur_lang = CProcessNetPlugin::Instance().m_detail.GetLangSetting();
            for (size_t i = 0; i < langs.size(); i++) {
                SendMessageW(hLangCombo, CB_ADDSTRING, 0, (LPARAM)langs[i].display_name.c_str());
                if (cur_lang != L"auto" &&
                    (langs[i].bcp47 == cur_lang ||
                     langs[i].bcp47.substr(0, langs[i].bcp47.find(L'-')) == cur_lang.substr(0, cur_lang.find(L'-')))) {
                    cur = (int)i + 1;
                }
            }
            SendMessageW(hLangCombo, CB_SETCURSEL, cur, 0);
        }

        // 颜色模式 label + combo（自动=跟随系统 / 深色 / 浅色，详情窗与悬浮提示共用）
        CreateWindowW(L"STATIC", TR(L"\u989C\u8272\u6A21\u5F0F"),
            WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 10, 328, 90, 20, hwnd, (HMENU)1019, nullptr, nullptr);
        HWND hColorCombo = CreateWindowW(L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
            100, 326, 190, 120, hwnd, (HMENU)1018, nullptr, nullptr);
        {
            SendMessageW(hColorCombo, CB_ADDSTRING, 0, (LPARAM)TR(L"\u81EA\u52A8"));
            SendMessageW(hColorCombo, CB_ADDSTRING, 0, (LPARAM)TR(L"\u6DF1\u8272"));
            SendMessageW(hColorCombo, CB_ADDSTRING, 0, (LPARAM)TR(L"\u6D45\u8272"));
            SendMessageW(hColorCombo, CB_SETCURSEL, CDetailWindow::GetColorMode(), 0);
        }

        // 悬浮窗背景效果 label + combo（TranslucentTB 模式集：亚克力=系统
        // 磨砂，透明=无模糊纯透，模糊=仅模糊无亚克力噪声，不透明=普通窗口）
        CreateWindowW(L"STATIC", TR(L"悬浮窗背景"),
            WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 10, 354, 90, 20, hwnd, (HMENU)1021, nullptr, nullptr);
        HWND hEffCombo = CreateWindowW(L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
            100, 352, 190, 120, hwnd, (HMENU)1022, nullptr, nullptr);
        OptionsFillEffectCombo(hEffCombo,
            OptionsClampEffectForOS(
                CProcessNetPlugin::Instance().m_detail.GetPopupEffect()));

        // 悬浮窗透明度 label + 滑条（10-100；tint 背景浓度，文字始终不
        // 透明保持清晰。10 最透，100 最实，不透明模式下禁用。2026-10-21
        // 由手动填数 edit 改滑条：拖动/键盘 ←→ 实时出预览窗，方向键步进
        // ±1 是 trackbar 原生行为（TBM_SETLINESIZE 默认 1）；右侧值显示
        // （1025）同步刷新）
        CreateWindowW(L"STATIC", TR(L"悬浮窗透明度（10-100，10 最透 100 最实，不透明模式除外）"),
            WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 10, 382, 260, 20, hwnd, (HMENU)1023, nullptr, nullptr);
        HWND hOpacityTrack = CreateWindowW(TRACKBAR_CLASSW, L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_HORZ,
            100, 378, 160, 30, hwnd, (HMENU)1024, GetModuleHandleW(NULL), nullptr);
        SendMessageW(hOpacityTrack, TBM_SETRANGE, TRUE, MAKELPARAM(10, 100));
        for (int tic = 20; tic <= 90; tic += 10)
            SendMessageW(hOpacityTrack, TBM_SETTIC, 0, tic);   // 每 10 一刻度（AUTOTICKS 会 91 个太密）
        int opacity_cur = CProcessNetPlugin::Instance().m_detail.GetPopupOpacity();
        SendMessageW(hOpacityTrack, TBM_SETPOS, TRUE, opacity_cur);
        wchar_t opacity_buf[16];
        swprintf_s(opacity_buf, L"%d", opacity_cur);
        CreateWindowW(L"STATIC", opacity_buf,
            WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 268, 380, 34, 20, hwnd, (HMENU)1025, nullptr, nullptr);
        // 亚克力模式下该行禁用（浓度固定为系统默认）
        OptionsUpdateOpacityEnabled(hwnd,
            CProcessNetPlugin::Instance().m_detail.GetPopupEffect());

        // 右栏「其他插件数据」的开关：只有宿主提供 ITrafficMonitor::CopyTooltipText
        // （GetAPIVersion() >= 2）时才建这个控件。官方 V1.86 和上游 master 都没有
        // 该接口，右栏永远出不来——那时摆一个勾了没反应的选项只会误导
        // （2026-11-25 合并 PR #21 后修正）。ID 用 1027，1026 是上面的崩溃转储
        if (CProcessNetPlugin::Instance().m_tooltip_api) {
            HWND hHostTooltip = CreateWindowW(L"BUTTON", TR(L"在浮窗中显示 TrafficMonitor 鼠标提示"),
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                10, 408, 610, 22, hwnd, (HMENU)1027, nullptr, nullptr);
            if (CProcessNetPlugin::Instance().m_detail.GetShowHostTooltip())
                SendMessageW(hHostTooltip, BM_SETCHECK, BST_CHECKED, 0);
        }

        // OK button（有右栏开关那一行时，按钮和对话框一起下移 26）
        const int btn_y = CProcessNetPlugin::Instance().m_tooltip_api ? 444 : 418;
        CreateWindowW(L"BUTTON", L"OK",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 380, btn_y, 75, 24, hwnd, (HMENU)IDOK, nullptr, nullptr);
        // Cancel button
        CreateWindowW(L"BUTTON", L"Cancel",
            WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 465, btn_y, 75, 24, hwnd, (HMENU)IDCANCEL, nullptr, nullptr);
        // Use the same GUI font for all settings controls.
        EnumChildWindows(hwnd, OptionsSetFontProc, (LPARAM)GetStockObject(DEFAULT_GUI_FONT));
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            // Save transparent width
            wchar_t wbuf[16] = {};
            GetDlgItemTextW(hwnd, 1003, wbuf, 16);
            int new_width = _wtoi(wbuf);
            if (new_width < 0) new_width = 0;
            if (new_width > 500) new_width = 500;
            CProcessNetItem::s_transparent_width = new_width;

            auto& plugin = CProcessNetPlugin::Instance();
            plugin.m_detail.SetTransparentWidth(new_width);

            // Save refresh interval from combo
            HWND hCombo2 = GetDlgItem(hwnd, 1004);
            int sel = (int)SendMessageW(hCombo2, CB_GETCURSEL, 0, 0);
            static const int vals[] = { 100, 250, 500, 1000 };
            if (sel < 0) sel = 1;
            if (sel > 3) sel = 3;
            plugin.m_detail.SetRefreshMs(vals[sel]);

            // Debug-log checkbox
            bool dbg_logs = (SendMessageW(GetDlgItem(hwnd, 1006), BM_GETCHECK, 0, 0) == BST_CHECKED);
            plugin.m_detail.SetDebugLogs(dbg_logs);

            // Crash-dump checkbox (issue #20): WER registration is added/removed
            // right here, no restart needed
            bool crash_dump = (SendMessageW(GetDlgItem(hwnd, 1026), BM_GETCHECK, 0, 0) == BST_CHECKED);
            if (crash_dump != plugin.m_detail.GetCrashDump()) {
                plugin.m_detail.SetCrashDump(crash_dump);
                ApplyCrashDump(crash_dump, hwnd);
            }

            // NDIS 支路开关：运行期立即启停（设置项已由 SetNdisEnabled 改变，
            // Start 前再同步一次配置）
            bool ndis_on = (SendMessageW(GetDlgItem(hwnd, 1028), BM_GETCHECK, 0, 0) == BST_CHECKED);
            if (ndis_on != plugin.m_detail.GetNdisEnabled()) {
                plugin.m_detail.SetNdisEnabled(ndis_on);
                plugin.m_detail.SyncNdisConfig();
                if (ndis_on) plugin.m_ndis.Start(); else plugin.m_ndis.Stop();
                plugin.SyncNdisEnvStatus();
            }

            // Show/hide Up/Down items master switch (issue #9)
            bool show_speed = (SendMessageW(GetDlgItem(hwnd, 1013), BM_GETCHECK, 0, 0) == BST_CHECKED);
            CProcessNetItem::s_show_speed_items = show_speed;
            plugin.m_detail.SetShowSpeedItems(show_speed);

            // Hover popup master switch: applies immediately - a visible
            // (even pinned) popup is dismissed the moment it is turned off;
            // the hover tick keeps suppressing it until re-enabled.
            bool popup_on = (SendMessageW(GetDlgItem(hwnd, 1020), BM_GETCHECK, 0, 0) == BST_CHECKED);
            plugin.m_detail.SetPopupEnabled(popup_on);
            if (!popup_on && plugin.m_popup.IsVisible()) {
                plugin.m_popup_pinned = false;
                plugin.m_popup.Hide();
            }
            // 右栏开关：控件只在宿主支持时存在，不存在则设置原样保留
            HWND hHostTooltipChk = GetDlgItem(hwnd, 1027);
            if (hHostTooltipChk)
                plugin.m_detail.SetShowHostTooltip(
                    SendMessageW(hHostTooltipChk, BM_GETCHECK, 0, 0) == BST_CHECKED);
            if (plugin.m_popup.IsVisible()) {
                plugin.UpdateHostTooltip(true);
                plugin.PopupRefreshFromSnapshot();
            }

            // 悬浮窗背景效果 + 透明度：保存后立即应用（可见时当场刷新；
            // 隐藏时属性也已就位，下次显示直接带效果）
            int eff_sel = (int)SendMessageW(GetDlgItem(hwnd, 1022), CB_GETCURSEL, 0, 0);
            if (eff_sel < 0 || eff_sel > 3) eff_sel = 0;
            eff_sel = OptionsClampEffectForOS(eff_sel);
            int opacity = (int)SendMessageW(GetDlgItem(hwnd, 1024), TBM_GETPOS, 0, 0);
            if (opacity < 10) opacity = 10;    // range 已保 10-100，clamp 仅兜底
            if (opacity > 100) opacity = 100;
            plugin.m_detail.SetPopupEffect(eff_sel);
            plugin.m_detail.SetPopupOpacity(opacity);
            plugin.m_popup.ApplyBackdrop(eff_sel, opacity);

            // IP 库代理
            wchar_t proxy_buf[512] = {};
            GetDlgItemTextW(hwnd, 1007, proxy_buf, 512);
            IpGeo::Instance().SetProxy(proxy_buf);

            // IP 库更新间隔 (天)
            wchar_t days_buf[32] = {};
            GetDlgItemTextW(hwnd, 1008, days_buf, 32);
            int days = _wtoi(days_buf);
            if (days >= 1 && days <= 365) IpGeo::Instance().SetUpdateDays(days);

            // 启用归属地显示
            bool geo_on = (SendMessageW(GetDlgItem(hwnd, 1012), BM_GETCHECK, 0, 0) == BST_CHECKED);
            IpGeo::Instance().SetEnabled(geo_on);

            // 颜色模式兜底：正常在下拉选择时已即时生效（CBN_SELCHANGE），
            // SetColorMode 同值早退，这里只是保险
            int csel = (int)SendMessageW(GetDlgItem(hwnd, 1018), CB_GETCURSEL, 0, 0);
            if (csel < 0 || csel > 2) csel = 0;
            plugin.m_detail.SetColorMode(csel);

            plugin.m_detail.SaveSettings();
            plugin.StartRefreshTimer();   // apply immediately
            g_option_changed = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (LOWORD(wp) == IDCANCEL) {
            g_option_changed = false;
            DestroyWindow(hwnd);
            return 0;
        }
        // 界面语言下拉：切换即时生效（保存 + 重载 + 刷新）
        if (LOWORD(wp) == 1014 && HIWORD(wp) == CBN_SELCHANGE) {
            OptionsApplyLanguageChange(hwnd);
            return 0;
        }
        // 颜色模式下拉：切换即时生效（同语言切换语义：改了就保存，Cancel 不回滚）
        if (LOWORD(wp) == 1018 && HIWORD(wp) == CBN_SELCHANGE) {
            int csel = (int)SendMessageW(GetDlgItem(hwnd, 1018), CB_GETCURSEL, 0, 0);
            if (csel >= 0 && csel <= 2) {
                auto& plugin = CProcessNetPlugin::Instance();
                plugin.m_detail.SetColorMode(csel);
                plugin.m_detail.SaveSettings();
            }
            return 0;
        }
        // 悬浮窗背景下拉：切换即时生效（同颜色模式语义），并联动透明度
        // 编辑行的启用状态（不透明=无效果层，禁用）
        if (LOWORD(wp) == 1022 && HIWORD(wp) == CBN_SELCHANGE) {
            int eff_sel = (int)SendMessageW(GetDlgItem(hwnd, 1022), CB_GETCURSEL, 0, 0);
            int orig_sel = eff_sel;
            eff_sel = OptionsClampEffectForOS(eff_sel);
            if (eff_sel != orig_sel)   // 低系统降级：下拉同步跳到透明档，让降级可见
                SendMessageW(GetDlgItem(hwnd, 1022), CB_SETCURSEL, eff_sel, 0);
            if (eff_sel >= 0 && eff_sel <= 3) {
                auto& plugin = CProcessNetPlugin::Instance();
                plugin.m_detail.SetPopupEffect(eff_sel);
                plugin.m_detail.SaveSettings();
                plugin.m_popup.ApplyBackdrop(eff_sel, plugin.m_detail.GetPopupOpacity());
                OptionsUpdateOpacityEnabled(hwnd, eff_sel);
                if (eff_sel == 3)
                    COpacityPreview::Instance().Hide();   // 不透明档无浓度，预览窗收起
            }
            return 0;
        }
        // 立即更新 IP 库
        if (LOWORD(wp) == 1009) {
            IpGeo::Instance().ForceUpdate();
            EnableWindow(GetDlgItem(hwnd, 1009), FALSE);
            SetWindowTextW(GetDlgItem(hwnd, 1009), TR(L"\u66F4\u65B0\u4E2D..."));  // 更新中...
            return 0;
        }
        break;
    case WM_HSCROLL: {
        // 透明度滑条（1024）：拖动（TB_THUMBTRACK）与键盘 ←→（TB_LINEUP/
        // DOWN）都走这里——数值显示即时刷新，旁边弹迷你悬浮窗实时预览
        // （2s 静默自动收起；每次滑动重置计时）
        HWND hTrack = GetDlgItem(hwnd, 1024);
        if ((HWND)lp == hTrack && hTrack) {
            int pos = (int)SendMessageW(hTrack, TBM_GETPOS, 0, 0);
            wchar_t vbuf[8];
            swprintf_s(vbuf, L"%d", pos);
            SetWindowTextW(GetDlgItem(hwnd, 1025), vbuf);
            int eff_sel = (int)SendMessageW(GetDlgItem(hwnd, 1022), CB_GETCURSEL, 0, 0);
            if (eff_sel < 0 || eff_sel > 3) eff_sel = 0;
            eff_sel = OptionsClampEffectForOS(eff_sel);
            if (eff_sel != 3)
                COpacityPreview::Instance().Show(hwnd, eff_sel, pos);
        }
        break;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        // OK/Cancel 都走 DestroyWindow，预览窗在这里兜底收掉（不销毁会
        // 泄漏成孤儿 TOPMOST 窗，2s 定时器所属窗口已无对话框线程泵消息）
        COpacityPreview::Instance().Hide();
        return 0;
    case WM_PNM_LANG_CHANGED:
        // 运行期语言变化：刷新选项对话框文本（由定时器线程 PostMessage 而来）
        OptionsApplyLang(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

ITMPlugin::OptionReturn CProcessNetPlugin::ShowOptionsDialog(void* hParent) {
    // 防重入（2026-11-10 方案 R3）：已开实例 → 拉起前台即返回。TM 菜单
    // 路径与 popup 右键直达路径交叉时，双实例双模态循环并存的父窗禁用态
    // 与返回语义都会错乱（PTM 同款守卫）
    HWND existing = FindWindowW(L"ProcessNetMonitorOptionsDlg", nullptr);
    if (existing) {
        ShowWindow(existing, SW_SHOWNORMAL);
        SetForegroundWindow(existing);
        return OR_OPTION_UNCHANGED;
    }
    static bool registered = false;
    if (!registered) {
        // trackbar（msctls_trackbar32）属于 comctl32 通用控件，首次使用
        // 前必须显式注册控件类（幂等，宿主是否初始化过不归插件管）
        INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_WIN95_CLASSES };
        InitCommonControlsEx(&icc);
        WNDCLASSW wc = {};
        wc.lpfnWndProc = OptionsWndProc;
        wc.hInstance = GetModuleHandleW(NULL);
        wc.lpszClassName = L"ProcessNetMonitorOptionsDlg";
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        RegisterClassW(&wc);
        registered = true;
    }
    
    g_option_changed = false;
    
    // 宿主提供右栏时多一行开关，对话框相应高 26
    const int dlg_h = m_tooltip_api ? 544 : 518;
    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        L"ProcessNetMonitorOptionsDlg",
        TR(L"\x63D2\x4EF6\x8BBE\x7F6E"),
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        0, 0, 650, dlg_h,
        (HWND)hParent, nullptr, GetModuleHandleW(NULL), nullptr
    );
    
    if (!hwnd) return OR_OPTION_NOT_PROVIDED;
    
    // Center on parent, clamped to the parent's monitor work area so the
    // dialog stays fully on-screen when the parent sits in a screen corner
    if (hParent) {
        RECT rcParent, rcDlg;
        GetWindowRect((HWND)hParent, &rcParent);
        GetWindowRect(hwnd, &rcDlg);
        int w = rcDlg.right - rcDlg.left;
        int h = rcDlg.bottom - rcDlg.top;
        int x = rcParent.left + ((rcParent.right - rcParent.left) - w) / 2;
        int y = rcParent.top + ((rcParent.bottom - rcParent.top) - h) / 2;
        HMONITOR hMon = MonitorFromWindow((HWND)hParent, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfoW(hMon, &mi)) {
            const RECT& wa = mi.rcWork;
            // clamp right/bottom first so the caption stays grabbable when
            // the work area is smaller than the dialog
            if (x > wa.right - w) x = wa.right - w;
            if (y > wa.bottom - h) y = wa.bottom - h;
            if (x < wa.left) x = wa.left;
            if (y < wa.top) y = wa.top;
        }
        SetWindowPos(hwnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    } else {
        // Center on primary screen work area
        RECT wa;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        RECT rc;
        GetWindowRect(hwnd, &rc);
        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;
        int x = wa.left + ((wa.right - wa.left) - w) / 2;
        int y = wa.top + ((wa.bottom - wa.top) - h) / 2;
        if (x + w > wa.right) x = wa.right - w;
        if (y + h > wa.bottom) y = wa.bottom - h;
        SetWindowPos(hwnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    }
    
    OptionsAdjustLayout(hwnd);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    
    // Modal loop
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (!IsWindow(hwnd)) break;
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    
    return g_option_changed ? OR_OPTION_CHANGED : OR_OPTION_UNCHANGED;
}

extern "C" {
    __declspec(dllexport) ITMPlugin* TMPluginGetInstance() {
        return &CProcessNetPlugin::Instance();
    }
}
