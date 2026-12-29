#pragma once
#include <windows.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <deque>
#include <set>
#include <functional>
#include <algorithm>
#include "capture.h"
#include "i18n.h"
#include "hourly_history.h"
#include "history_save.h"

// Huorong-style detail window with sortable table, tabs, history, context menu
class CDetailWindow {
public:
    struct Column {
        const wchar_t* title;
        int width;
        int min_width;
        enum Align { LEFT, RIGHT, CENTER } align;
    };

    CDetailWindow();
    ~CDetailWindow();

    bool Initialize(HINSTANCE hInst);
    // 本地化：列头文本在 I18n::Load 之后初始化（类内初始化器不能调用函数）
    void InitColumns();
    // 按当前语言字体实测列宽：shrink=true 先重置到 DPI 基准再测量（语言切换双向适配），
    // shrink=false 只扩展不收缩（首次创建后调用）
    void AutoSizeColumns(bool shrink = false);
    // 内容所需最小窗口宽度：最宽 tab 的列宽总和 + 内边距 + 滚动条
    int ComputeMinWidth() const;
    // 窗口宽度跟随内容：用户手动拉伸过则只保底不收缩，否则完全跟随
    void FitWindowWidth();
    bool m_cols_sized = false;  // one-shot flag for AutoSizeColumns
    void Show(HWND parent_wnd);
    void Hide();
    void UpdateData(const std::vector<ProcTraffic>& stats, double total_up, double total_down,
                    bool usesEtw, ULONGLONG sampleTick, ULONGLONG sampleWall);
    bool IsVisible() const { return m_visible; }
    HWND GetHwnd() const { return m_hwnd; }

    LRESULT HandleMessage(UINT msg, WPARAM wp, LPARAM lp);

    // Persistence (called from plugin_main)
    void SaveHistory(bool flush = false);
    void LoadHistory();
    void LoadHourlyHistory();
    void SetConfigDir(const std::wstring& dir) { m_config_dir = dir; }
    void RecordHistory(const std::vector<ProcTraffic>& stats, bool usesEtw,
                       ULONGLONG sampleTick, ULONGLONG sampleWall);
    void SaveSettings();
    void LoadSettings();
    int GetTransparentWidth() const { return m_transparent_width; }
    void SetTransparentWidth(int w) { m_transparent_width = w; }
    int GetRefreshMs() const { return m_refresh_ms; }
    void SetRefreshMs(int v) { m_refresh_ms = v; }

    // 颜色模式（插件设置）：0=跟随系统（默认），1=强制深色，2=强制浅色。
    // 静态共享：详情窗与 hover 悬浮窗的 IsDarkMode 都先查它
    int GetColorModeSetting() const { return s_color_mode; }
    static int GetColorMode() { return s_color_mode; }
    void SetColorMode(int mode);
    // Master switch for the Up/Down plugin items in TM's main window / taskbar
    bool GetShowSpeedItems() const { return m_show_speed_items; }
    void SetShowSpeedItems(bool v) { m_show_speed_items = v; }
    // Master switch for the hover popup (our own popup window shown when
    // hovering a TM window). OFF = only TM's native tooltip carries our info.
    bool GetPopupEnabled() const { return m_popup_enabled; }
    void SetPopupEnabled(bool v) { m_popup_enabled = v; }
    bool GetShowHostTooltip() const { return m_show_host_tooltip; }
    void SetShowHostTooltip(bool v) { m_show_host_tooltip = v; }
    // 悬浮窗背景效果：0=自动（系统支持时亚克力，否则整窗透明度），
    // 1=强制整窗透明度（逃生门：Win10 上亚克力窗口移动偶有一帧延迟）
    int GetPopupEffect() const { return m_popup_effect; }
    void SetPopupEffect(int v) { m_popup_effect = v; }
    // 悬浮窗不透明度 10-100（默认 100=不透明；亚克力模式控制背景浓度，
    // 整窗模式控制窗口整体 alpha）
    int GetPopupOpacity() const { return m_popup_opacity; }
    void SetPopupOpacity(int v) { m_popup_opacity = v; }
    // 界面语言设置："auto"（跟随 TM）或具体 BCP-47（如 "en-US"）
    const std::wstring& GetLangSetting() const { return m_lang; }
    void SetLangSetting(const std::wstring& v) { m_lang = v; }
    
    // 设置 PacketCapture 指针（用于获取连接详情）
    void SetCapture(PacketCapture* capture) { m_capture = capture; }
    bool GetDebugLogs() const { return m_debug_logs; }
    void SetDebugLogs(bool on);
    // Push the current debug-log switch + log dir to both capture backends.
    // Safe to call repeatedly; needed after SetCapture too - LoadSettings runs
    // BEFORE SetCapture, so its own sync hit a null capture and capture.log
    // was never written for the whole session (issue #11 diagnostics).
    void SyncDebugLogs();
    // Crash dumps (crash.dmp + WER LocalDumps); default ON (issue #20).
    // crash.log is not gated. Applied by plugin_main's ApplyCrashDump; the
    // options dialog's OK saves settings once for every switch.
    bool GetCrashDump() const { return m_crash_dump; }
    void SetCrashDump(bool v) { m_crash_dump = v; }
    // NDIS 支路（桥接虚拟机/转发流量统计，NdisCapture）：开关 + 采样周期/开窗时长（毫秒）。
    // 开关运行期切换立即生效；采样参数改动要重启 TM（会话参数在 Start 时定）。LoadSettings 末尾 SyncNdisConfig。
    bool GetNdisEnabled() const { return m_ndis_enabled; }
    void SetNdisEnabled(bool v) { m_ndis_enabled = v; }
    int GetNdisPeriodMs() const { return m_ndis_period_ms; }
    int GetNdisWindowMs() const { return m_ndis_window_ms; }
    void SyncNdisConfig();


    // History time range (natural-day aligned, local midnight)
    enum TimeRange { TR_TODAY = 0, TR_YESTERDAY, TR_3D, TR_7D, TR_30D, TR_CUSTOM };

private:
    // Window
    static LRESULT CALLBACK StaticWndProc(HWND, UINT, WPARAM, LPARAM);
    void OnPaint();
    void OnSize(int w, int h);
    void OnLButtonDown(int x, int y);
    void OnLButtonUp(int x, int y);
    void OnRButtonDown(int x, int y);
    void OnMouseMove(int x, int y);
    void OnMouseLeave();
    void OnMouseWheel(int delta);
    void OnVScroll(int code);
    void OnLButtonDblClk(int x, int y);

    // Drawing
    void DrawTitleBar(HDC hdc, int w);
    void DrawTabs(HDC hdc, int w, int y);
    void DrawTimeRangeButtons(HDC hdc, int w, int y);
    int DrawSpeedSummary(HDC hdc, int w, int y);
    void DrawHourlyChart(HDC hdc, int w, int y, int client_h, int speed_right);
    void DrawTableHeader(HDC hdc, int w, int y);
    void DrawTableRows(HDC hdc, int w, int y, int h);
    // 连接表格列宽自适应窗口 (协议/状态固定, 本地/远程/归属地按权重分配)
    void UpdateConnColWidths(int win_w);
    void DrawScrollbar(HDC hdc, int w, int h);

    // Layout
    int GetHeaderHeight() const;
    int GetTabsHeight() const;
    int GetTimeRangeHeight() const;
    int GetSummaryHeight() const;
    int GetTableHeaderHeight() const;
    int GetRowHeight() const;
    int GetTableAreaTop() const;
    int GetVisibleRows(int client_h) const;

    // Table interaction
    int HitTestRow(int y) const;
    bool HitTestScrollbar(int x, int y) const;
    void GetScrollbarThumbRect(RECT* rc, int w, int h) const;
    int HitTestColumn(int x) const;
    void SortByColumn(int col);
    void ResortRows();
    void RebuildRows();
    void ShowContextMenu(int row, int x, int y);
    void ToggleExpand(int row);
    void ScrollTo(int pos);

    // History
    void BuildHistoryRows();
    void ClearHistory();

    std::wstring m_config_dir;

    // Helpers
    bool IsDarkMode();
    // Process icon, frame-split extraction（review P2，与悬浮窗同款）：
    // 绘制路径只查缓存（LookupProcessIcon，miss 记入 m_icon_pending），
    // 同步提取（ExtractProcessIcon，含磁盘 IO）由 PumpIconExtraction
    // 分帧驱动（OnPaint 末尾每帧 1 个 + Invalidate 自驱动链）
    HICON LookupProcessIcon(const std::wstring& exe_path);
    HICON ExtractProcessIcon(const std::wstring& exe_path);
    bool PumpIconExtraction(int count);

    // Colors
    COLORREF GetBgColor();
    COLORREF GetTextColor();
    COLORREF GetSecondaryTextColor();
    COLORREF GetAccentColor(bool is_upload);
    COLORREF GetHeaderBgColor();
    COLORREF GetRowBgColor(int row, bool hovered);
    COLORREF GetBorderColor();
    COLORREF GetTitleBarColor();

    // Data row for display
    struct SubProcess {
        DWORD pid = 0;
        std::wstring exe_path;
        double speed_up = 0;
        double speed_down = 0;
        int conn_count = 0;
        std::vector<ConnDetail> connections;
        bool connections_loaded = false;
        bool conn_expanded = false;
        // 连接行高/归属地缓存（mutable：绘制与命中测试都是 const 路径，惰性填充）。
        // 行高是 (geo 文本, geo 列宽, 行字体) 的纯函数，geo 又是 remote_addr 的
        // 纯函数——v1.12.0 起每次 GetConnRowHeight 都 CreateCompatibleDC+DrawText
        // 现场测高，展开多连接进程后每秒重绘/每次 hit-test 白烧几十 ms GDI。
        // m_geo_layout_serial 在 geo 列宽或字体变化时递增，代次不符整批失效。
        // RebuildRows 每秒新建 SubProcess，恢复列表必须把这几个字段一并搬回。
        mutable UINT geo_serial = 0;                 // 填充时的 m_geo_layout_serial
        mutable std::vector<int> conn_heights;       // 与 connections 平行；-1 = 未算
        mutable std::vector<std::wstring> conn_geo;  // 与 connections 平行；Query 结果（空串=无归属地）
    };
    struct DisplayRow {
        DWORD pid = 0;              // first PID for icon
        std::wstring name;          // exe name
        std::wstring display_name;  // friendly name / description
        std::wstring category;      // 程序类别
        std::wstring exe_path;      // first process path for icon
        double speed_up = 0;        // aggregated
        double speed_down = 0;      // aggregated
        int conn_count = 0;         // aggregated
        bool expanded = false;
        // History fields
        uint64_t hist_recv = 0;
        uint64_t hist_sent = 0;
        double hist_avg_down = 0;
        double hist_avg_up = 0;
        
        // For single-process rows (backward compat)
        std::vector<ConnDetail> connections;
        bool connections_loaded = false;
        bool conn_expanded = false;
        
        // Multi-process support
        std::vector<SubProcess> sub_processes;  // when multiple PIDs share same name
        
        bool IsMultiProcess() const { return sub_processes.size() > 1; }
    };

    uint64_t m_hist_total_recv = 0;  // summary for current time range
    uint64_t m_hist_total_sent = 0;

    // State
    HWND m_hwnd = nullptr;
    HWND m_parent_wnd = nullptr;
    HINSTANCE m_hinst = nullptr;
    bool m_visible = false;
    bool m_dark_mode = true;
    bool m_tracking_mouse = false;
    bool m_context_menu_open = false;
    bool m_history_dirty = true;  // only rebuild history rows when new data arrives
    bool m_debug_logs = false;    // debug logging switch (default OFF; setting: settings.json "debug_logs")
    bool m_crash_dump = true;     // crash dumps switch (default ON; setting: settings.json "crash_dump")
    bool m_ndis_enabled = true;   // NDIS 支路开关（默认 ON；settings.json "ndis_enabled"）
    int m_ndis_period_ms = 2000;  // 采样周期（"ndis_period_ms"，500~60000）
    int m_ndis_window_ms = 2000;  // 开窗时长（"ndis_window_ms"，50~period）；>= period 即常开（默认）
    bool m_ndis_auto = true;      // 自动模式（"ndis_auto"，默认开）：对账到非本机流量才开采集；false = 常开
    DWORD m_context_menu_pid = 0;
    std::wstring m_context_menu_path;

    // Data
    std::vector<DisplayRow> m_rows;
    double m_total_up = 0;
    double m_total_down = 0;

    // Cached raw stats for tab switching
    std::vector<ProcTraffic> m_cached_stats;

    // History: executable paths observed this session
    std::unordered_map<std::wstring, std::wstring> m_history_exe_paths;
    // Last known cumulative bytes per process (for delta calculation in RecordHistory)
    struct CumBytes { uint64_t recv; uint64_t sent; };
    pnm::HourlyHistory m_hourly;
    std::unordered_map<std::wstring, CumBytes> m_hourly_previous;
    ULONGLONG m_hourly_tick = 0, m_hourly_wall = 0;
    bool m_hourly_etw = false;
    bool m_hourly_dirty = false, m_hourly_writable = false;
    pnm::HistorySave m_history_save;
    const wchar_t* m_history_notice = nullptr;
    void ShowHistoryNotice();
    ULONGLONG m_last_save_tick = 0;
    // 后台保存连续失败计数（review B3）：连续 3 次提示一次，成功即清零重置
    int m_save_fail_count = 0;
    bool m_save_fail_notified = false;
    // 历史页签汇总缓存（review P2）：[m_hist_cache_start, m_hist_cache_watermark)
    // 段的已结束小时桶聚合，跨小时/换范围才增量或重算；LoadHourlyHistory /
    // ClearHistory 换库时整体作废
    pnm::HourlyHistory::Apps m_hist_cache;
    ULONGLONG m_hist_cache_start = 0, m_hist_cache_watermark = 0;
    bool m_hist_cache_valid = false;

    // Time range filter (history tab)
    TimeRange m_time_range = TR_TODAY;
    ULONGLONG m_custom_first = 0, m_custom_last = 0;
    ULONGLONG m_history_rows_date = 0;
    std::pair<ULONGLONG, ULONGLONG> HistoryDates(ULONGLONG today) const;
    void RefreshHistoryRange();
    void SelectChartDate(ULONGLONG date, ULONGLONG today);
    // 图表能翻到的最早一天：库的保留窗口起点与最早还有数据的那天，取较晚的
    ULONGLONG ChartOldest(ULONGLONG today) const;
    RECT m_rcCustomDates = {}, m_rcOpenChart = {}, m_rcChartDate = {}, m_rcChartAll = {};

    // Table state (per-tab sort)
    int m_sort_col[2] = { 3, 3 };     // default sort by download/total_down
    bool m_sort_asc[2] = { false, false };  // false=descending(big first), true=ascending(small first)
    int m_scroll_pos = 0;  // pixel offset
    bool m_dragging_scrollbar = false;
    int m_drag_start_y = 0;
    int m_drag_start_scroll = 0;
    int m_hovered_row = -1;
    int m_hovered_col = -1;
    float m_dpi_scale = 1.0f;
    void UpdateDpiScale(HWND hwnd = nullptr);
    void UpdateDpiScaleForRect(const RECT& rc);  // per-monitor DPI for a target rect
    void ApplyDwmFramePolicy();  // rounded corners + no DWM border stripe; reapply after DPI changes
    void ApplyLayoutScale();
    void CreateFonts();
    void RecreateGdiObjects();
    void RecreateThemeColors();  // 深浅模式切换时重建颜色 pens/brushes
    bool m_hovering_close = false;
    bool m_hovering_min = false;
    int m_active_tab = 0;      // 0=实时流量, 1=历史流量, 2=流量图表

    int m_transparent_width = 100;  // transparent area width in pixels
    int m_refresh_ms = 500;         // plugin data refresh interval (ms)
    bool m_show_speed_items = true; // show Up/Down items in TM main window/taskbar
    bool m_popup_enabled = true;    // hover popup enabled (default ON; setting: settings.json "popup_enabled")
    bool m_show_host_tooltip = true;
    int m_popup_effect = 0;         // 悬浮窗背景效果 0=亚克力 1=透明 2=模糊 3=不透明 (settings.json "popup_effect")
    int m_popup_opacity = 100;      // 悬浮窗不透明度 10-100 (settings.json "popup_opacity")
    std::wstring m_lang = L"auto";  // 界面语言：auto=跟随 TM，或具体 BCP-47

    // Columns - real-time
    enum ColIndex { COL_ICON, COL_NAME, COL_CATEGORY, COL_DOWN, COL_UP, COL_CONN, COL_ACTION };
    static const int NUM_COLS = 7;
    Column m_rt_cols[NUM_COLS] = {
        { L"",            42,  42,  Column::CENTER },
        { L"\u7A0B\u5E8F\u540D\u79F0",    180, 120, Column::LEFT   },
        { L"\u7A0B\u5E8F\u7C7B\u522B",    90,  70,  Column::LEFT   },
        { L"\u4E0B\u8F7D\u901F\u5EA6",    100, 80,  Column::RIGHT  },
        { L"\u4E0A\u4F20\u901F\u5EA6",    100, 80,  Column::RIGHT  },
        { L"\u8FDE\u63A5\u6570",          90,  50,  Column::RIGHT  },
        { L"\u64CD\u4F5C",              80,  60,  Column::CENTER },
    };
    // Columns - history
    Column m_hist_cols[NUM_COLS] = {
        { L"",            42,  42,  Column::CENTER },
        { L"\u7A0B\u5E8F\u540D\u79F0",    140, 80,  Column::LEFT   },
        { L"\u7A0B\u5E8F\u7C7B\u522B",    90,  50,  Column::LEFT   },
        { L"\u603B\u4E0B\u8F7D",          90,  60,  Column::RIGHT  },
        { L"\u603B\u4E0A\u4F20",          90,  60,  Column::RIGHT  },
        { L"\u5E73\u5747\u4E0B\u8F7D",    90,  60,  Column::RIGHT  },
        { L"\u5E73\u5747\u4E0A\u4F20",    90,  60,  Column::RIGHT  },
    };
    Column* GetActiveCols() { return (m_active_tab == 0) ? m_rt_cols : m_hist_cols; }
    const Column* GetActiveCols() const { return (m_active_tab == 0) ? m_rt_cols : m_hist_cols; }

    // Layout constants (DPI-scaled at init)
    int TITLE_BAR_H = 36;
    int TAB_BAR_H = 32;
    int TIME_RANGE_H = 30;
    int SUMMARY_H = 28;
    int TABLE_HEADER_H = 28;
    int ROW_H = 36;
    int CHILD_ROW_H = 28;
    int PADDING = 10;
    int CORNER_RADIUS = 8;
    int ICON_SIZE = 20;
    int SCROLL_W = 8;
    int MIN_WIDTH = 680;
    int MIN_HEIGHT = 400;
    static const UINT_PTR TIMER_DEFER_REBUILD = 1;
    
    // Connection table constants (DPI-scaled)
    int CONN_HEADER_H = 24;
    int CONN_ROW_H = 22;
    static const int MAX_CONN_ROWS = 10;
    int CONN_TABLE_PADDING = 12;
    int SUBPROC_HEADER_H = 24;
    int SUBPROC_INDENT = 20;
    
    // Base layout values (before DPI scaling)
    static const int BASE_TITLE_BAR_H = 36;
    static const int BASE_TAB_BAR_H = 32;
    static const int BASE_TIME_RANGE_H = 30;
    static const int BASE_SUMMARY_H = 28;
    static const int BASE_TABLE_HEADER_H = 28;
    static const int BASE_ROW_H = 36;
    static const int BASE_CHILD_ROW_H = 28;
    static const int BASE_PADDING = 10;
    static const int BASE_CORNER_RADIUS = 8;
    static const int BASE_ICON_SIZE = 20;
    static const int BASE_SCROLL_W = 8;
    static const int BASE_CONN_HEADER_H = 26;
    static const int BASE_CONN_ROW_H = 26;
    static const int BASE_CONN_TABLE_PADDING = 12;
    static const int BASE_SUBPROC_HEADER_H = 24;
    static const int BASE_SUBPROC_INDENT = 20;
    static const int BASE_MIN_WIDTH = 780;
    static const int BASE_MIN_HEIGHT = 400;
    
    // Connection table columns
    struct ConnColumn {
        const wchar_t* title;
        int width;
    };
    static const int NUM_CONN_COLS = 5;
    ConnColumn m_conn_cols[NUM_CONN_COLS] = {
        { L"\u534F\u8BAE",    50  },
        { L"\u672C\u5730\u5730\u5740", 150 },
        { L"\u8FDC\u7A0B\u5730\u5740", 140 },
        { L"\u5F52\u5C5E\u5730",     150 },
        { L"\u72B6\u6001",    90  },
    };

    // 列宽基准（DPI 缩放后）：AutoSizeColumns 收缩时的下限
    int m_base_rt_widths[NUM_COLS] = {};
    int m_base_hist_widths[NUM_COLS] = {};
    int m_base_conn_widths[NUM_CONN_COLS] = {};
    // 用户手动确定的窗口宽高（WM_EXITSIZEMOVE 保存 / LoadSettings 恢复）；
    // >0 表示用户拉伸过窗口 → 语言切换时窗口宽度只保底不收缩
    int m_saved_w = 0;
    int m_saved_h = 0;

    // 自绘边缘拉伸（窗口无 WS_THICKFRAME——DWM 对带它的窗口强制画主题
    // 边框线且应用层无法覆盖/关闭，issue #13；去掉后系统 resize loop
    // 不可用，由我们接管 NCHITTEST 返回的边缘 HT* 拖拽）
    int m_resize_hit = 0;        // 进行中的 HT* 边缘值，0 = 非拉伸
    RECT m_resize_org = {};      // 拉伸起始窗口矩形（屏幕坐标）
    POINT m_resize_start = {};   // 拉伸起始鼠标位置（屏幕坐标）
    void BeginResizeDrag(int hit);
    void UpdateResizeDrag();
    void EndResizeDrag();

    // Icon cache
    std::unordered_map<std::wstring, HICON> m_icon_cache;
    // 待提取图标队列（LookupProcessIcon miss 入队，PumpIconExtraction 消费）
    std::vector<std::wstring> m_icon_pending;
    
    // PacketCapture pointer for connection details
    PacketCapture* m_capture = nullptr;
    
    // Get expanded row height
    int GetExpandedRowHeight(const DisplayRow& row) const;
    // 连接行高度: 归属地自动换行后所需行数 x 行高（结果缓存进 sp.conn_heights，
    // geo 文本缓存进 sp.conn_geo——同一连接只测一次，布局变化时按代次失效）
    int GetConnRowHeight(const SubProcess& sp, int ci) const;
    int GetTotalHeight() const;
    int GetVisibleHeight() const;
    int GetScrollMax() const;

    // 行高缓存失效代次：geo 列宽（UpdateConnColWidths）或行字体（CreateFonts）
    // 变化时递增。从 1 起，避开 SubProcess::geo_serial 的默认 0（新建未算状态）。
    UINT m_geo_layout_serial = 1;

    // Cached GDI objects (created once, reused in OnPaint)
    HFONT m_font_title = nullptr;     // Microsoft YaHei -14 semibold
    HFONT m_font_row = nullptr;       // Microsoft YaHei -14 normal
    HFONT m_font_header = nullptr;    // Microsoft YaHei -13 semibold
    HFONT m_font_small = nullptr;     // Microsoft YaHei -11 normal (expand arrow)
    HFONT m_font_time = nullptr;      // Microsoft YaHei -12 normal (time range buttons)
    HPEN m_pen_border = nullptr;      // row bottom border
    HPEN m_pen_border_exp = nullptr;  // expanded row border
    HBRUSH m_br_row[2] = {};          // row bg: [0]=even, [1]=odd
    HBRUSH m_br_hover = nullptr;      // hovered row bg
    HBRUSH m_br_child = nullptr;      // expanded child row bg

    // IsDarkMode cache
    bool m_dark_mode_cached = true;
    // 颜色模式全局值（0=auto 1=dark 2=light），定义见构造函数上方说明
    inline static int s_color_mode = 0;
    ULONGLONG m_dark_mode_tick = 0;

    // Title bar / UI rects
    RECT m_rcClose = {};
    RECT m_rcMin = {};
    RECT m_rcTab0 = {};
    RECT m_rcTab1 = {};
    RECT m_rcTab2 = {};
    RECT m_rcChartPrev = {};
    RECT m_rcChartToday = {};
    RECT m_rcChartNext = {};
    RECT m_rcTRButtons[5] = {};  // time range buttons
    RECT m_rcClearBtn = {};       // clear history button
    RECT m_rcTableHeader = {};
    ULONGLONG m_chart_date = 0;  // civil date key; zero follows today
    std::vector<pnm::HourlyHistory::Number> m_chart_hours;
    int HitTestChartHour(int x, int y) const;
    int m_chart_hover_hour = -1;
    int m_chart_selected_hour = -1;
    int m_chart_table_scroll = 0;
    RECT m_rcChartTable = {};
    // Detail table state: sort column 0 name, 1 download, 2 upload.
    struct ChartTableHit { RECT rc; std::u16string name; int hour; int vrow; };
    std::vector<ChartTableHit> m_chart_hits;
    int m_chart_hover_row = -1;
    int m_chart_sort_col = 1;
    bool m_chart_sort_asc = false;
    std::set<std::u16string> m_chart_expanded;
    RECT m_rcChartHeader = {};
    int m_chart_col_x[4] = {};
    RECT m_rcChartScrollTrack = {};
    RECT m_rcChartScrollThumb = {};
    int m_chart_thumb_h = 0;
    int m_chart_visible_rows = 0;
    int m_chart_total_rows = 0;
    bool m_chart_dragging = false;
    int m_chart_drag_y = 0;
    int m_chart_drag_scroll = 0;
    RECT m_rcChartPlot = {};
    int m_chart_bar_w = 0;
    int m_chart_bar_gap = 0;
    int m_chart_mouse_x = 0;
    int m_chart_mouse_y = 0;
    RECT m_rcScrollbar = {};

public:
    static CDetailWindow* s_instance;
};
