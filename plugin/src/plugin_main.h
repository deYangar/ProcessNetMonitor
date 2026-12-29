#pragma once
#include <winsock2.h>
#include <windows.h>
#include "PluginInterface.h"
#include "capture.h"
#include "etw_capture.h"
#include "ndis_capture.h"
#include "tooltip_popup.h"
#include "detail_window.h"
#include "i18n.h"
#include <unordered_map>
#include <deque>
#include <map>
#include <atomic>

struct RecentProc {
    std::wstring name;
    double speed_up = 0;
    double speed_down = 0;
    double ema_up = 0;      // exponential moving average - recent upload speed
    double ema_down = 0;    // exponential moving average - recent download speed
    int idle_rounds = 0;
};

// One sample point for the rolling 1-second speed window
struct WinSample {
    ULONGLONG tick = 0;
    uint64_t sent = 0;
    uint64_t recv = 0;
};

class CProcessNetItem : public IPluginItem {
public:
    enum Direction { DIR_UPLOAD = 0, DIR_DOWNLOAD = 1, DIR_TRANSPARENT = 2 };

    void Init(Direction dir) { m_dir = dir; }
    int OnMouseEvent(MouseEventType type, int x, int y, void* hWnd, int flag) override;
    const wchar_t* GetItemName() const override;
    const wchar_t* GetItemId() const override;
    const wchar_t* GetItemLableText() const override;
    const wchar_t* GetItemValueText() const override;
    const wchar_t* GetItemValueSampleText() const override;

    void Update(const std::vector<ProcTraffic>& stats, double sys_up, double sys_down);

    // Custom draw: transparent area (invisible) + U/D two-column aligned layout
    // (process name left-aligned at leftmost, speed right-aligned;
    //  not affected by TM's global "value right align" setting, never clipped)
    bool IsCustomDraw() const override { return true; }
    int GetItemWidth() const override;
    int GetItemWidthEx(void* hDC) const override;
    void DrawItem(void* hDC, int x, int y, int w, int h, bool dark_mode) override;

    static int s_transparent_width;  // configurable width for transparent area

    static wchar_t s_value_buf[2][256];
    static wchar_t s_top_name[2][48];   // full top-process name (custom draw)
    static wchar_t s_top_speed[2][32];  // top-process speed string (custom draw)
    static COLORREF s_value_color;      // text color passed by TM (EI_VALUE_TEXT_COLOR)
    static bool s_has_value_color;
    static bool s_show_speed_items;     // master switch: show Up/Down items in TM
    std::unordered_map<DWORD, RecentProc> m_recent;
    static const int MAX_SHOW = 5;
    static const int MAX_IDLE_ROUNDS = 30;  // keep historical processes longer (~30 seconds)

private:
    Direction m_dir = DIR_UPLOAD;
};

class CProcessNetPlugin : public ITMPlugin {
public:
    CProcessNetPlugin();
    static CProcessNetPlugin& Instance();
    IPluginItem* GetItem(int index) override;
    void DataRequired() override;
    const wchar_t* GetInfo(PluginInfoIndex index) override;
    const wchar_t* GetTooltipInfo() override;
    OptionReturn ShowOptionsDialog(void* hParent) override;
    void OnInitialize(ITrafficMonitor* pApp) override;
    void OnExtenedInfo(ExtendedInfoIndex index, const wchar_t* data) override;
    ~CProcessNetPlugin();

private:
    CProcessNetItem m_items[3];
    ITrafficMonitor* m_app = nullptr;
    ULONGLONG m_last_time = 0;
    bool m_started = false;
    ULONGLONG m_last_start_attempt = 0;  // throttle capture Start() retries
    // Double-buffered tooltip text: BuildTooltip (timer/TM threads) rewrites
    // one slot then atomically publishes the index; GetTooltipInfo (host UI
    // thread) reads whatever slot is current. The host may hold the returned
    // pointer while we publish again - so each slot keeps its content until
    // it becomes the write slot again (2 slots = no torn reads, no lifetime
    // issue). Direct in-place rewrite of a single buffer was a torn-read
    // race (host reads partial garbage -> same class as Weather.dll issue).
    static const int kTipSlots = 2;
    static const int kTipSize = 2048;
    wchar_t m_tooltip[2][2048] = { L"", L"" };
    std::atomic<int> m_tooltip_cur{ 0 };
    static CProcessNetPlugin s_instance;

    // TM config directory (received via OnExtenedInfo)
    std::wstring m_tm_config_dir;

    // Detail window access (for CProcessNetItem::OnMouseEvent)
public:
    void ToggleDetailWindow(HWND parent_wnd);
    CTooltipPopup m_popup;
    bool m_popup_created = false;
    bool m_popup_pinned = false;   // click-pinned: stays visible after mouse leaves
    RECT m_popup_anchor = {};      // anchor rect of the currently shown popup
    void ShowPopupAt(const RECT& anchor, HWND target, bool is_taskbar);
    void UpdateHostTooltip(bool force = false);
    bool m_tooltip_api = false;
    ULONGLONG m_host_tooltip_tick = 0;
    bool m_popup_is_taskbar = false;
    CDetailWindow m_detail;
    bool m_detail_created = false;
    PacketCapture m_capture;
    EtwCapture m_etw_cap;   // production ETW per-process byte counter (primary when active)
    // NDIS 层支路：桥接虚拟机 / 驱动转发流量（TcpIp 事件看不见的那部分），产出并入 stats
    NdisCapture m_ndis;
    void StopEtwCapture() { m_etw_cap.Stop(); m_ndis.Stop(); }   // 两条支路一起停
    // 把 NdisCapture 的条目并入 stats：同 pid 累加（vmware-vmx.exe 的 NAT 流量 TcpIp 已记，
    // 桥接流量叠加在同一进程上），没有则追加。在 ComputeWindowSpeeds 之后、标题求和之前调——
    // 这些条目的 speed 已在 NdisCapture 内按采样窗口算好。
    void MergeNdisEntries(std::vector<ProcTraffic>& stats);
    // ENV 行的 ndis= 字段（调试日志）：支路状态变化时调一次
    void SyncNdisEnvStatus();

    // 退出前先停（issue #20 后续）：盯 TM 主窗口的 WM_CLOSE，赶在 TM 收拾东西之前把 ETW
    // 会话干净停掉。实现和说明见 plugin_main.cpp 的 ExitWatchProc。
    void StopEtwForExit();                              // 主窗 WM_CLOSE 时在主线程调用
    void TryArmExitWatch();                             // 在主线程上试装（本插件隐形窗口的每秒定时器调）
    void RemoveExitWatch();                             // 卸载前摘掉监听、销毁隐形窗口
    static unsigned __stdcall EtwEarlyStopThread(void* param);
    std::atomic<bool> m_etw_exit_stop_started{ false };
    std::atomic<bool> m_etw_exit_stop_done{ false };
    ULONGLONG m_etw_exit_stop_tick = 0;                 // 只在主线程写
    static constexpr ULONGLONG kEtwExitStopMaxWaitMs = 2000;    // 主线程最多等多久
    static constexpr ULONGLONG kEtwExitRestartDelayMs = 3000;   // 之后进程还活着就重新起会话

    // Cached stats for popup (updated each refresh cycle)
    std::vector<ProcTraffic> m_cached_stats;
    double m_cached_up = 0;
    double m_cached_down = 0;
    bool m_cached_uses_etw = false;
    ULONGLONG m_cached_sample_tick = 0, m_cached_sample_wall = 0;
    void StampHistorySample(bool usesEtw); // caller holds m_data_lock

    // High-frequency refresh timer (independent of TM's 1s DataRequired tick)
    HANDLE m_refresh_timer = nullptr;
    bool m_refresh_timer_ok = false;
    CRITICAL_SECTION m_data_lock;         // guards cached stats + item updates
    bool m_lock_inited = false;
    // Re-entrancy guard: TimerQueueTimer with WT_EXECUTELONGFUNCTION may
    // overlap RefreshTick with itself under load (GetStats does syscalls).
    // Overlapping ticks raced on m_last_time / stats pipeline.
    std::atomic<bool> m_refresh_busy{false};
    bool m_inited = false;                // InitOnce() has run (OnInitialize or first DataRequired)
    void InitOnce(const wchar_t* cfg_base);   // full one-time init, shared by both entries
    void EnsureInitialized();                 // issue #12: hosts that never call OnInitialize
    std::map<DWORD, std::deque<WinSample>> m_win;   // rolling 1s window samples
    static void CALLBACK RefreshTimerProc(void* param, BOOLEAN timer_or_wait);
    void RefreshTick();
    void CheckLanguageChange();  // 运行期语言检测（刷新定时器线程调用）
    void StartRefreshTimer();
    void StopRefreshTimer();
    void ComputeWindowSpeeds(std::vector<ProcTraffic>& stats);
    void BuildTooltip(bool etw_active, const std::vector<ProcTraffic>& stats, double su, double sd);
    // Tooltip publish helpers (double-buffered, see m_tooltip): writers
    // build into the INACTIVE slot then PublishTooltip() flips the index.
    wchar_t* TipWriteBuf() { return m_tooltip[1 - m_tooltip_cur.load(std::memory_order_acquire)]; }
    void PublishTooltip() { m_tooltip_cur.store(1 - m_tooltip_cur.load(std::memory_order_acquire), std::memory_order_release); }
    // Run on the window's own (UI) thread via WM_PNM_REFRESH
    void DetailRefreshFromSnapshot();
    void PopupRefreshFromSnapshot();
    std::vector<CTooltipPopup::ProcDisplayInfo> GetCachedProcDisplayInfo();

private:
    // Hover state machine (driven by the popup's 100ms WM_TIMER)
    ULONGLONG m_hover_start_tick = 0;   // when cursor entered the current TM window
    ULONGLONG m_hover_leave_tick = 0;   // when cursor left everything (hide grace)
    HWND m_hover_target = nullptr;      // TM window currently hovered
    bool m_hover_is_taskbar = false;
public:
    void HoverTick();
    void GetProcessDisplayInfo(std::vector<CTooltipPopup::ProcDisplayInfo>& out,
                               const std::vector<ProcTraffic>& stats);
};
