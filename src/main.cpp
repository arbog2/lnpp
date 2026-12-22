#include "common.h"
#include "proc.h"
#include "manager.h"
#include "downloader.h"
#include <commdlg.h>
#include <shlobj.h>
#include <memory>
#include <cstdlib>

// App icon resource (see app.rc)
#define IDI_APP 101

// ============================ Control IDs ============================
enum {
    IDC_TAB = 100,
    // common per-page controls
    IDC_DOT = 200, IDC_STATUS_TXT = 201, IDC_VER_COMBO = 202,
    IDC_BTN_SWITCH = 203, IDC_BTN_START = 204, IDC_BTN_STOP = 205,
    IDC_BTN_CFG = 206, IDC_BTN_DATA = 207, IDC_LOG = 208, IDC_BTN_CLEAR_LOG = 209,
    // nginx page
    IDC_NG_VHOST_LIST = 300, IDC_NG_ADD_NAME = 301, IDC_NG_ADD_DOMAIN = 302,
    IDC_NG_ADD_PORT = 303, IDC_NG_BTN_ADD = 304, IDC_NG_BTN_DEL = 305, IDC_NG_BTN_RELOAD = 306,
    IDC_NG_LABEL_NAME = 307, IDC_NG_LABEL_DOMAIN = 308, IDC_NG_LABEL_PORT = 309,
    IDC_NG_SSL = 310, IDC_NG_CERT = 311, IDC_NG_KEY = 312,
    IDC_NG_BTN_CERT = 313, IDC_NG_BTN_KEY = 314,
    IDC_NG_LABEL_CERT = 315, IDC_NG_LABEL_KEY = 316,
    IDC_NG_ROOT = 317, IDC_NG_BTN_ROOT = 318, IDC_NG_LABEL_ROOT = 319,
    // site kind (node / php) + the php version a php site is pinned to
    IDC_NG_KIND = 320, IDC_NG_LABEL_KIND = 321,
    IDC_NG_PHPVER = 322, IDC_NG_LABEL_PHPVER = 323,
    // postgresql page
    // Every id here must be unique across the whole main window: WM_COMMAND
    // dispatches on LOWORD(wParam) alone, ignoring lParam, so a duplicate turns
    // one control's notification into another control's action. IDC_PG_BTN_RESTORE
    // used to be 406 and collided with IDC_PG_USER below — picking a database
    // user in the combo fired CBN_SELCHANGE and opened the restore dialog.
    IDC_PG_BTN_INIT = 400, IDC_PG_BTN_PWD = 401, IDC_PG_BTN_ADDUSER = 402,
    IDC_PG_BTN_DELUSER = 403, IDC_PG_BTN_BACKUP = 404, IDC_PG_INFO = 405,
    IDC_PG_USER = 406, IDC_PG_PWD = 407, IDC_PG_PORT = 408,
    IDC_PG_LABEL_USER = 409, IDC_PG_LABEL_PWD = 410, IDC_PG_LABEL_PORT = 411,
    IDC_PG_BTN_RESTORE = 412,
    // mysql page. Same uniqueness rule as the pg block (WM_COMMAND dispatches
    // on the id alone). Kept in a fresh numeric range so neither page's ids can
    // drift into the other's or the restore dialog's 1000 static label.
    IDC_MY_BTN_INIT = 1013, IDC_MY_BTN_PWD = 1014, IDC_MY_BTN_ADDUSER = 1015,
    IDC_MY_BTN_DELUSER = 1016, IDC_MY_BTN_BACKUP = 1017, IDC_MY_BTN_RESTORE = 1018,
    IDC_MY_INFO = 1019, IDC_MY_USER = 1020, IDC_MY_PWD = 1021, IDC_MY_PORT = 1022,
    IDC_MY_LABEL_USER = 1023, IDC_MY_LABEL_PWD = 1024, IDC_MY_LABEL_PORT = 1025,
    // redis page
    IDC_REDIS_INFO = 500,
    // nodejs page
    IDC_NODE_PM2_LIST = 600, IDC_NODE_BTN_RESTART = 601, IDC_NODE_BTN_STOP = 602, IDC_NODE_BTN_REFRESH = 603,
    IDC_NODE_BTN_RESTART_ALL = 604, IDC_NODE_BTN_DELETE = 605,
    // overview page (first tab)
    IDC_OV_AUTOSTART_ALL = 700, IDC_OV_BTN_ALL_START = 701, IDC_OV_BTN_ALL_RESTART = 702,
    IDC_OV_BTN_ALL_STOP = 703, IDC_OV_RESULT = 704, IDC_OV_BOOT_START = 705,
    IDC_OV_BTN_PATH_ADD = 706, IDC_OV_BTN_PATH_DEL = 707,
    IDC_OV_BTN_DL = 708, IDC_OV_VER_TXT = 709,
    IDC_OV_COMP_START_BASE = 710,   // + comp index: start/stop toggle button
    IDC_OV_COMP_AUTO_BASE = 720,    // + comp index: "随管理器启动" checkbox
    IDC_OV_COMP_STATUS_BASE = 730,  // + comp index: status text
    // Must NOT sit inside 710..710+Comp::Count-1: a component row's button is
    // addressed by number, so sharing one with an unrelated control makes that
    // control's notification dispatch to the wrong handler. (ABOUT_LINK was 714
    // and collided with Nginx=0..PHP=4's toggle at 714, killing both.)
    IDC_OV_ABOUT_LINK = 740,
    // 715/716 sit inside the sixth component row's button range once Count=6,
    // so they moved two slots down. 717/718 stay below the 710..715 row band,
    // above the 720.. auto-checkbox band, and outside every reserved range.
    IDC_OV_LOG = 717, IDC_OV_BTN_CLEAR_LOG = 718,
    // php page
    IDC_PHP_POOL_LIST = 800, IDC_PHP_BTN_START = 801, IDC_PHP_BTN_STOP = 802,
    IDC_PHP_BTN_DEFAULT = 803, IDC_PHP_INFO = 804,
    IDC_PHP_WORKERS = 805, IDC_PHP_LABEL_WORKERS = 806, IDC_PHP_BTN_EXT = 807,
    // extension manager dialog
    IDC_PHPX_LIST = 900, IDC_PHPX_APPLY = 901, IDC_PHPX_CLOSE = 902,
    IDC_PHPX_INFO = 903,
};

// WM_COMMAND dispatches on the id alone, so a duplicate silently turns one
// control's notification into another control's action. Catch it at compile time
// rather than in a bug report.
constexpr bool idsDistinct(const int* ids, int n) {
    for (int i = 0; i < n; ++i)
        for (int j = i + 1; j < n; ++j)
            if (ids[i] == ids[j]) return false;
    return true;
}
constexpr int kPgPageIds[] = {
    IDC_PG_BTN_INIT, IDC_PG_BTN_PWD, IDC_PG_BTN_ADDUSER, IDC_PG_BTN_DELUSER,
    IDC_PG_BTN_BACKUP, IDC_PG_BTN_RESTORE, IDC_PG_INFO,
    IDC_PG_USER, IDC_PG_PWD, IDC_PG_PORT,
    IDC_PG_LABEL_USER, IDC_PG_LABEL_PWD, IDC_PG_LABEL_PORT,
};
static_assert(idsDistinct(kPgPageIds, sizeof(kPgPageIds) / sizeof(kPgPageIds[0])),
              "duplicate control id on the postgresql page - see the note above");

constexpr int kMyPageIds[] = {
    IDC_MY_BTN_INIT, IDC_MY_BTN_PWD, IDC_MY_BTN_ADDUSER, IDC_MY_BTN_DELUSER,
    IDC_MY_BTN_BACKUP, IDC_MY_BTN_RESTORE, IDC_MY_INFO,
    IDC_MY_USER, IDC_MY_PWD, IDC_MY_PORT,
    IDC_MY_LABEL_USER, IDC_MY_LABEL_PWD, IDC_MY_LABEL_PORT,
};
static_assert(idsDistinct(kMyPageIds, sizeof(kMyPageIds) / sizeof(kMyPageIds[0])),
              "duplicate control id on the mysql page - see the note above");

// The overview addresses component rows by arithmetic (BASE + comp index), so
// any fixed id landing in those three ranges is a live control that will be
// shadowed by a row's button or checkbox. Checked at compile time: adding a
// component must never silently take over another control's id.
constexpr int kOvReserved[] = {
    IDC_OV_AUTOSTART_ALL, IDC_OV_BTN_ALL_START, IDC_OV_BTN_ALL_RESTART,
    IDC_OV_BTN_ALL_STOP, IDC_OV_RESULT, IDC_OV_BOOT_START,
    IDC_OV_BTN_PATH_ADD, IDC_OV_BTN_PATH_DEL, IDC_OV_BTN_DL, IDC_OV_VER_TXT,
    IDC_OV_ABOUT_LINK, IDC_OV_LOG, IDC_OV_BTN_CLEAR_LOG,
};
static_assert([] {
    for (int k : kOvReserved) {
        if (k >= IDC_OV_COMP_START_BASE &&
            k < IDC_OV_COMP_START_BASE + (int)Comp::Count) return false;
        if (k >= IDC_OV_COMP_AUTO_BASE &&
            k < IDC_OV_COMP_AUTO_BASE + (int)Comp::Count) return false;
        if (k >= IDC_OV_COMP_STATUS_BASE &&
            k < IDC_OV_COMP_STATUS_BASE + (int)Comp::Count) return false;
    }
    return true;
}(), "a fixed overview control id collides with a component row - see IDC_OV_ABOUT_LINK above");
// The three row bases are 10 apart, so a component count above 10 would make one
// row's button overlap the next row's checkbox.
static_assert((int)Comp::Count <= 10, "component rows are 10px apart; trim the spacing or the rows overlap");
// The overview row band is 156px and each row needs 26px (a 24px button plus
// breathing room). Beyond six components the clamped pitch can no longer fit and
// the last row would land on the PATH button row — the exact bug that produced
// the "PHP row painted over the buttons" overlap.
static_assert((int)Comp::Count <= 6,
              "overview rows would overlap the PATH button row; widen kRowLimit or shrink the row pitch");

// tray menu item ids
enum {
    IDM_TRAY_SHOW = 2000,
    IDM_TRAY_COMP_BASE = 2100,   // + comp index: start/stop
    IDM_TRAY_ALL_START = 2200,
    IDM_TRAY_ALL_STOP = 2201,
    IDM_TRAY_EXIT = 2300,
};

// ============================ Message IDs ============================
enum {
    WM_OP_DONE = WM_APP + 1,      // wParam = comp index, lParam = 0 success / 1 fail
    WM_UI_STATUS = WM_APP + 2,    // background status poll finished -> refresh dots/info
    WM_UI_PM2 = WM_APP + 3,       // background pm2 poll finished -> refresh node page
    WM_ALL_DONE = WM_APP + 4,     // overview all-start/restart/stop finished (wParam=AllOp, lParam=fail count)
    WM_TRAYICON = WM_APP + 5,     // tray icon callback
    WM_REAL_EXIT = WM_APP + 6,    // all components stopped -> destroy window / quit
    WM_PG_USERS = WM_APP + 7,     // pg user list loaded -> fill the user combo
    WM_MY_USERS = WM_APP + 12,    // mysql user list loaded -> fill the user combo
    WM_UI_LOG = WM_APP + 11,      // worker thread -> UI: append log line (wParam=edit, lParam=heap wchar_t*)
    WM_LNPP_SHOWMAIN = WM_APP + 13, // second instance asks the owner to show window + re-add tray icon
};

// ============================ Globals ============================
// Assigned in WM_CREATE, NOT after CreateWindowExW returns: WM_CREATE is
// dispatched from inside CreateWindowExW, and autoStartComponents() runs there.
// Before this was set there, every worker it spawned called
// PostMessageW(nullptr, WM_OP_DONE, ...) as it finished, which posts to the
// CALLING THREAD's queue instead of the window's — and the main loop's
// DispatchMessageW then silently drops a message with a null hwnd. The result
// was g_ui[i].busy stuck true forever: the fast components (nginx / pg / redis)
// could never be stopped or started again from the overview, while Node.js —
// slow enough to finish after CreateWindowExW had returned — worked fine.
static HWND g_main = nullptr;
static HWND g_tab = nullptr;
static HFONT g_font = nullptr;
static HFONT g_monoFont = nullptr;
static HFONT g_linkFont = nullptr;
static HWND g_tip = nullptr;   // shared tooltip, created once at WM_CREATE
static std::wstring appVersion();   // defined below

// Background status / pm2 polling snapshot (see statusWorker / pm2Worker).
static std::mutex g_snapMtx;
static bool g_snapRunning[(int)Comp::Count] = {};
static bool g_snapInstalled[(int)Comp::Count] = {};
static std::wstring g_snapCurrent[(int)Comp::Count];
static std::vector<std::wstring> g_snapVersions[(int)Comp::Count];
static std::vector<PM2App> g_snapPm2;
static std::atomic<bool> g_statusWorkerBusy{false};
static std::atomic<bool> g_pm2WorkerBusy{false};
static std::atomic<bool> g_appClosing{false};
// Set by the first shutdown path that starts stopping components, so WM_DESTROY
// does not run the (slow, redundant) stop sequence a second time.
static std::atomic<bool> g_shutdownStarted{false};
static std::atomic<int> g_curTab{0};
static bool g_pendingVhostClear = false;   // clear nginx add form after a successful add
static std::vector<std::wstring> g_pgUsers;   // pg user list for the user combo
static std::atomic<bool> g_pgUsersBusy{false};
static std::vector<std::wstring> g_myUsers;   // mysql account list (name@host)
static std::atomic<bool> g_myUsersBusy{false};

// ---- system tray / boot start ----
static bool g_trayAdded = false;
static bool g_startHidden = false;
static NOTIFYICONDATAW g_nid = {};
// explorer 重启时会清空所有托盘图标并广播该消息（RegisterWindowMessageW 注册），
// 收到后必须重建图标，否则常驻进程将永久失去托盘入口。
static UINT s_taskbarCreated = 0;

struct CompUI {
    HWND dot = nullptr, statusTxt = nullptr, verCombo = nullptr;
    HWND btnSwitch = nullptr, btnStart = nullptr, btnStop = nullptr, btnCfg = nullptr, btnData = nullptr;
    HWND logEdit = nullptr;
    std::vector<HWND> pageControls;   // controls belonging to this tab page
    std::atomic<bool> busy{false};
    std::wstring opName;
    // 仅 UI 线程访问：上次真正填进 verCombo 的候选列表与当前版本快照。
    // 用来判断轮询回调里下拉框到底要不要重建，避免把用户待切换的选择冲掉。
    std::vector<std::wstring> verItems;
    std::wstring verCurrent;
};
static CompUI g_ui[(int)Comp::Count];

// ---- Overview (first tab) ----
// Tab layout: [0] 总览, [1..] nginx / PostgreSQL / MySQL / Redis / Node.js / PHP
static const int TAB_OVERVIEW = 0;
static const int TAB_COMP_BASE = 1;
static Comp tabToComp(int idx) { return (Comp)(idx - TAB_COMP_BASE); }
static int compToTab(Comp c) { return (int)c + TAB_COMP_BASE; }

struct OverviewUI {
    HWND chkAutoAll = nullptr;
    HWND btnAllStart = nullptr, btnAllRestart = nullptr, btnAllStop = nullptr;
    HWND btnPathAdd = nullptr, btnPathDel = nullptr;
    HWND dot[(int)Comp::Count];
    HWND status[(int)Comp::Count];
    HWND btnToggle[(int)Comp::Count];
    HWND chkAuto[(int)Comp::Count];
    HWND result = nullptr;
    HWND logEdit = nullptr;
    HWND aboutLink = nullptr;
    HWND verTxt = nullptr;
    std::vector<HWND> controls;
    std::atomic<bool> busy{false};
};
static OverviewUI g_ov;

// ============================ Utilities ============================

// write an already-formatted line (timestamp included) to an edit control.
// UI thread only — must not be called from worker threads.
static void logAppendRaw(HWND edit, const std::wstring& text) {
    int len = GetWindowTextLengthW(edit);
    // Cap the buffer: a tray-resident manager can run for weeks and every
    // operation appends, so without this the edit control grows without bound
    // for the whole life of the process.
    const int kMaxChars = 256 * 1024;
    if (len > kMaxChars) {
        // EM_SETSEL(start, end) with start > end selects nothing, so drop the
        // oldest half by re-selecting from the trim point to the end.
        int cut = len - kMaxChars / 2;
        SendMessageW(edit, EM_SETSEL, cut, len);
        SendMessageW(edit, EM_REPLACESEL, FALSE, (LPARAM)L"");
        len = GetWindowTextLengthW(edit);
    }
    SendMessageW(edit, EM_SETSEL, len, len);
    SendMessageW(edit, EM_REPLACESEL, FALSE, (LPARAM)text.c_str());
    // auto scroll
    SendMessageW(edit, EM_SCROLLCARET, 0, 0);
}

static void logAppendTo(HWND edit, const std::wstring& line) {
    if (!edit) return;
    std::wstring text = nowText() + L"  " + line + L"\r\n";
    // Worker threads (runAsync / ovAllOp) must not touch the edit control
    // directly: a cross-thread SendMessage can deadlock during shutdown or
    // race a destroyed window. Hand the formatted line to the UI thread via
    // WM_UI_LOG; the UI thread frees the copy.
    if (!isUiThread()) {
        wchar_t* copy = _wcsdup(text.c_str());
        if (!PostMessageW(g_main, WM_UI_LOG, (WPARAM)edit, (LPARAM)copy))
            free(copy);   // queue full or window gone: drop the line
        return;
    }
    logAppendRaw(edit, text);
}

static void logAppend(Comp c, const std::wstring& line) {
    logAppendTo(g_ui[(int)c].logEdit, line);
}

static void ovLogAppend(const std::wstring& line) {
    logAppendTo(g_ov.logEdit, line);
}

static void logMsgUi(Comp c, const std::wstring& msg) {
    logAppend(c, msg);
}

static HWND makeCtl(int id, const wchar_t* cls, const wchar_t* text, DWORD style,
                    int x, int y, int w, int cth, HWND parent) {
    // every control built here is a child of `parent`; without WS_CHILD the
    // system would create a draggable top-level popup instead
    style |= WS_CHILD | WS_VISIBLE;
    HWND ctl = CreateWindowW(cls, text, style, x, y, w, cth, parent,
                             (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    if (ctl) SendMessageW(ctl, WM_SETFONT, (WPARAM)g_font, TRUE);
    return ctl;
}

static void setStatus(Comp c, bool running, bool installed) {
    CompUI& ui = g_ui[(int)c];
    if (!ui.statusTxt) return;
    if (!installed) {
        SetWindowTextW(ui.statusTxt, L"未安装");
        SetWindowLongPtrW(ui.dot, GWLP_USERDATA, 0);
        InvalidateRect(ui.dot, nullptr, TRUE);
    } else if (running) {
        SetWindowTextW(ui.statusTxt, L"运行中");
        SetWindowLongPtrW(ui.dot, GWLP_USERDATA, 2);
        InvalidateRect(ui.dot, nullptr, TRUE);
    } else {
        SetWindowTextW(ui.statusTxt, L"已停止");
        SetWindowLongPtrW(ui.dot, GWLP_USERDATA, 1);
        InvalidateRect(ui.dot, nullptr, TRUE);
    }
}

static void setCombo(HWND combo, const std::vector<std::wstring>& items, const std::wstring& sel) {
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    int selIdx = -1;
    for (size_t i = 0; i < items.size(); ++i) {
        SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)items[i].c_str());
        if (items[i] == sel) selIdx = (int)i;
    }
    SendMessageW(combo, CB_SETCURSEL, selIdx < 0 ? 0 : selIdx, 0);
}

static void refreshVersions(Comp c) {
    CompUI& ui = g_ui[(int)c];
    if (!ui.verCombo) return;
    std::vector<std::wstring> versions;
    std::wstring current;
    bool running = false, installed = false;
    {
        std::lock_guard<std::mutex> lk(g_snapMtx);
        versions = g_snapVersions[(int)c];
        current = g_snapCurrent[(int)c];
        running = g_snapRunning[(int)c];
        installed = g_snapInstalled[(int)c];
    }
    // 状态轮询（每 2 秒）和 pm2 轮询（每 3 秒）都会走到这里。旧实现每次都
    // CB_RESETCONTENT 再 CB_SETCURSEL(current)：用户在下拉框里选好目标版本、
    // 还没来得及点「切换版本」，选中的项就被拉回当前版本；下拉列表还展开着时
    // 更会被直接重置关掉。所以：
    //   1) 候选列表没变就完全不碰下拉框，只刷新状态文字和按钮可用性；
    //   2) 列表真的变了（装了/删了版本）才重建，并保留用户已选中的版本；
    //   3) 列表展开期间不重建，推迟到下一轮轮询。
    int oldIdx = (int)SendMessageW(ui.verCombo, CB_GETCURSEL, 0, 0);
    std::wstring selected;
    if (oldIdx >= 0 && oldIdx < (int)ui.verItems.size()) selected = ui.verItems[(size_t)oldIdx];
    if (versions != ui.verItems) {
        if (!SendMessageW(ui.verCombo, CB_GETDROPPEDSTATE, 0, 0)) {
            std::wstring sel = current;
            for (const auto& v : versions) {
                if (!selected.empty() && v == selected) { sel = selected; break; }
            }
            setCombo(ui.verCombo, versions, sel);
            ui.verItems = versions;
            ui.verCurrent = current;
        }
    } else if (current != ui.verCurrent) {
        // 当前版本变了（某项操作成功落盘后）：只有用户没有待切换选择、
        // 选中项仍停在旧的当前版本时才跟随，不能覆盖用户刚选的版本。
        if (selected == ui.verCurrent) {
            for (size_t i = 0; i < ui.verItems.size(); ++i) {
                if (ui.verItems[i] == current) {
                    SendMessageW(ui.verCombo, CB_SETCURSEL, (WPARAM)i, 0);
                    break;
                }
            }
        }
        ui.verCurrent = current;
    }
    setStatus(c, running, installed);
    // 操作进行中（beginOp 刚把按钮/下拉框禁用）时轮询也会走到这里，不能把
    // 它们重新启用，否则 busy 期间用户还能再点一次。
    bool busy = ui.busy.load();
    EnableWindow(ui.verCombo, installed && !busy);
    EnableWindow(ui.btnSwitch, installed && !busy);
    EnableWindow(ui.btnStart, installed && !busy);
    EnableWindow(ui.btnStop, installed && !busy);
}

// ============================ Worker helpers ============================

static void beginOp(Comp c, const std::wstring& name) {
    CompUI& ui = g_ui[(int)c];
    ui.busy = true;
    ui.opName = name;
    logMsgUi(c, L"==> " + name + L" ...");
    EnableWindow(ui.btnStart, FALSE);
    EnableWindow(ui.btnStop, FALSE);
    EnableWindow(ui.btnSwitch, FALSE);
    EnableWindow(ui.verCombo, FALSE);
}

static void endOp(Comp c, bool ok, const std::wstring& msg) {
    CompUI& ui = g_ui[(int)c];
    // ui.opName is a plain std::wstring written by beginOp on the UI thread.
    // Take the snapshot BEFORE clearing busy: once busy is false the UI thread
    // may pass runAsync's guard and start the next op, which overwrites opName
    // while this worker is still formatting the log line.
    std::wstring name = ui.opName;
    logMsgUi(c, ok ? (L"==> " + name + L" 完成") : (L"==> " + name + L" 失败: " + msg));
    // busy is cleared by the UI thread in WM_OP_DONE — it owns ui.opName.
    PostMessageW(g_main, WM_OP_DONE, (WPARAM)c, ok ? 0 : 1);
}

static void runAsync(Comp c, const std::wstring& name,
                     std::function<bool(std::wstring&)> fn) {
    CompUI& ui = g_ui[(int)c];
    if (ui.busy) return;
    beginOp(c, name);
    std::thread([c, fn]() {
        std::wstring err;
        bool ok = fn(err);
        endOp(c, ok, err);
    }).detach();
}

static void ovRunAsync(Comp c, const std::wstring& name,
                       std::function<bool(std::wstring&)> fn) {
    if (g_ov.busy || g_ui[(int)c].busy) return;
    ovLogAppend(L"==> " + name + L" ...");
    runAsync(c, name, [c, name, fn](std::wstring& err) {
        bool ok = fn(err);
        ovLogAppend(ok ? L"==> " + name + L" 完成"
                       : L"==> " + name + L" 失败: " + err);
        return ok;
    });
}

// ============================ Background polling ============================
// Component status and the pm2 list are computed on worker threads so the UI
// thread never blocks on disk scans or helper-process spawns (the source of
// drag / tab-switch lag). Workers fill this snapshot and post a message; the
// UI thread reads it and repaints.

static void statusWorker() {
    if (g_appClosing) return;
    for (int i = 0; i < (int)Comp::Count; ++i) {
        ComponentStatus st = compStatusQuick((Comp)i);
        std::lock_guard<std::mutex> lk(g_snapMtx);
        g_snapRunning[i] = st.running;
        g_snapInstalled[i] = st.installed;
        g_snapCurrent[i] = st.currentVersion;
        g_snapVersions[i] = st.versions;
    }
    g_statusWorkerBusy = false;
    PostMessageW(g_main, WM_UI_STATUS, 0, 0);
}

static void pm2Worker() {
    if (g_appClosing) return;
    ComponentStatus st = compStatusQuick(Comp::Nodejs);
    {
        std::lock_guard<std::mutex> lk(g_snapMtx);
        g_snapRunning[(int)Comp::Nodejs] = st.running;
        g_snapInstalled[(int)Comp::Nodejs] = st.installed;
        g_snapCurrent[(int)Comp::Nodejs] = st.currentVersion;
        g_snapVersions[(int)Comp::Nodejs] = st.versions;
    }
    // nodePm2List() -> runPm2() refuses to touch pm2 while the daemon is down,
    // so a stale pm2.pid can no longer make this poll spawn a daemon (the path
    // that produced the rpc.sock EPERM storm).
    if (g_curTab == compToTab(Comp::Nodejs)) {
        std::vector<PM2App> apps = nodePm2List();
        std::lock_guard<std::mutex> lk(g_snapMtx);
        g_snapPm2 = apps;
    }
    g_pm2WorkerBusy = false;
    PostMessageW(g_main, WM_UI_PM2, 0, 0);
}

static void kickStatusPoll() {
    if (g_statusWorkerBusy.exchange(true)) return;
    std::thread(statusWorker).detach();
}

static void kickPm2Poll() {
    // Cheap gate on the caller's side: do not even start a worker thread (nor
    // let it reach pm2) while the daemon is down or pm2.pid is stale.
    if (!compRunningQuick(Comp::Nodejs)) return;
    if (g_pm2WorkerBusy.exchange(true)) return;
    std::thread(pm2Worker).detach();
}

// ============================ Refresh functions ============================

// Defined with the add-site form (initNginxPage), but the vhost refresh needs
// it too: a php site can only point at a running php-cgi.
static void refreshPhpVerCombo(HWND parent, const std::vector<PhpInstance>* pool);
static void refreshPhpVerCombo(HWND parent) { refreshPhpVerCombo(parent, nullptr); }
static void showPhpExtDialog(HWND owner, const std::wstring& ver);

static void refreshNginxVHosts() {
    HWND lv = GetDlgItem(g_main, IDC_NG_VHOST_LIST);
    if (!lv) return;
    ListView_DeleteAllItems(lv);
    auto hosts = nginxListVHosts();
    for (auto& v : hosts) {
        LVITEMW item = {0};
        item.mask = LVIF_TEXT;
        item.iItem = ListView_GetItemCount(lv);
        item.pszText = (LPWSTR)v.name.c_str();
        ListView_InsertItem(lv, &item);
        ListView_SetItemText(lv, item.iItem, 1, (LPWSTR)v.domain.c_str());
        ListView_SetItemText(lv, item.iItem, 2, (LPWSTR)v.port.c_str());
        // 类型 shows which backend a site actually got. A php site also carries
        // its FastCGI port, so a stopped php-cgi is visible from here.
        std::wstring kind = v.kind == SiteKind::Php
            ? (v.phpTarget.empty() ? L"PHP" : L"PHP " + v.phpTarget)
            : L"Node";
        ListView_SetItemText(lv, item.iItem, 3, (LPWSTR)kind.c_str());
        ListView_SetItemText(lv, item.iItem, 4, (LPWSTR)v.root.c_str());
    }
    // A php site can only target a running php-cgi, so the version list the add
    // form offers has to follow the same state this list shows.
    refreshPhpVerCombo(g_main);
}

// Set while refreshPhpPool restores a selection, so the resulting
// LVN_ITEMCHANGED does not kick off another full pool scan.
static bool g_restoringPhpSel = false;

// Defined with the PHP pool list (below), but the vhost refresh and the
// workers box both need it earlier in the file.
static std::wstring phpSelectedVersion();

// Keep the "进程数" box in step with the selected row, so it always shows what
// that version is actually running rather than a stale number.
static void syncWorkersEdit(const std::wstring& ver);

static void syncWorkersEdit() { syncWorkersEdit(phpSelectedVersion()); }

// The PHP version pool: one php-cgi per version, each on its own FastCGI port.
// All installed versions run at once, so this is the real status view — the
// common one-dot-one-version chrome above cannot express it.
static void refreshPhpPool() {
    HWND lv = GetDlgItem(g_main, IDC_PHP_POOL_LIST);
    if (!lv) return;
    int prev = ListView_GetNextItem(lv, -1, LVNI_SELECTED);
    // One snapshot for the whole refresh. phpListPool() walks every installed
    // version and reads the kernel TCP table once per worker, so calling it per
    // row — and again for the selection, the workers box and the combo — meant
    // five full scans per repaint on the UI thread.
    std::vector<PhpInstance> pool = phpListPool();
    auto versionAtRow = [&](int row) -> std::wstring {
        return (row >= 0 && row < (int)pool.size()) ? pool[row].version : std::wstring();
    };
    std::wstring keepSel = versionAtRow(prev);
    ListView_DeleteAllItems(lv);
    int row = 0;
    for (const PhpInstance& pi : pool) {
        LVITEMW item = {0};
        item.mask = LVIF_TEXT;
        item.iItem = row;
        item.pszText = (LPWSTR)pi.version.c_str();
        ListView_InsertItem(lv, &item);
        ListView_SetItemText(lv, row, 1, (LPWSTR)std::to_wstring(pi.workers).c_str());
        std::wstring ports = pi.port;
        if (pi.workers > 1 && !ports.empty())
            ports += L"-" + std::to_wstring(_wtoi(pi.port.c_str()) + pi.workers - 1);
        ListView_SetItemText(lv, row, 2, (LPWSTR)(ports.empty() ? L"未分配" : ports.c_str()));
        ListView_SetItemText(lv, row, 3, (LPWSTR)(pi.running ? L"运行中" : L"已停止"));
        ListView_SetItemText(lv, row, 4, (LPWSTR)(pi.isDefault ? L"★ 默认" : L""));
        ListView_SetItemText(lv, row, 5,
                             (LPWSTR)compDataVerDir(Comp::Php, pi.version).c_str());
        ++row;
    }
    if (!keepSel.empty()) {
        for (int i = 0; i < (int)pool.size(); ++i) {
            if (pool[i].version == keepSel) {
                // Restoring the selection re-enters LVN_ITEMCHANGED; the guard
                // flag stops that from bouncing back into another scan.
                g_restoringPhpSel = true;
                ListView_SetItemState(lv, i, LVIS_SELECTED | LVIS_FOCUSED,
                                      LVIS_SELECTED | LVIS_FOCUSED);
                g_restoringPhpSel = false;
                break;
            }
        }
    }
    syncWorkersEdit(versionAtRow(ListView_GetNextItem(lv, -1, LVNI_SELECTED)));
    refreshPhpVerCombo(g_main, &pool);
}

// Keep the "进程数" box in step with the selected row, so it always shows what
// that version is actually running rather than a stale number.
static void syncWorkersEdit(const std::wstring& ver) {
    HWND e = GetDlgItem(g_main, IDC_PHP_WORKERS);
    if (!e) return;
    if (ver.empty()) { SetWindowTextW(e, L""); return; }
    SetWindowTextW(e, std::to_wstring(phpWorkerCount(ver)).c_str());
}

// Version string of the selected row in the PHP pool, or "" when nothing is
// selected. Derived from the pool, never from the control's own text: reading
// the control's text would need an unbounded copy (LVM_GETITEMTEXT copies
// whatever length the caller claims — the P0-2 trap) over a version name that
// is a directory name on disk.
static std::wstring phpSelectedVersion() {
    HWND lv = GetDlgItem(g_main, IDC_PHP_POOL_LIST);
    if (!lv) return std::wstring();
    int sel = ListView_GetNextItem(lv, -1, LVNI_SELECTED);
    if (sel < 0) return std::wstring();
    std::vector<PhpInstance> pool = phpListPool();
    if (sel >= (int)pool.size()) return std::wstring();
    return pool[sel].version;
}

static void refreshPgInfo() {
    HWND info = GetDlgItem(g_main, IDC_PG_INFO);
    if (!info) return;
    std::wstring ver;
    bool installed = false;
    {
        std::lock_guard<std::mutex> lk(g_snapMtx);
        ver = g_snapCurrent[(int)Comp::Postgresql];
        installed = g_snapInstalled[(int)Comp::Postgresql];
    }
    std::wstring txt = L"当前版本: " + ver + L"\r\n"
        + L"端口: " + pgPort() + L"\r\n"
        + L"用户: " + pgUser() + L"\r\n"
        + L"数据目录: " + (installed ? compDataVerDir(Comp::Postgresql, ver) : L"(未安装)");
    SetWindowTextW(info, txt.c_str());
}

static void refreshMyInfo() {
    HWND info = GetDlgItem(g_main, IDC_MY_INFO);
    if (!info) return;
    std::wstring ver;
    bool installed = false;
    {
        std::lock_guard<std::mutex> lk(g_snapMtx);
        ver = g_snapCurrent[(int)Comp::Mysql];
        installed = g_snapInstalled[(int)Comp::Mysql];
    }
    // Only the real data dir is shown: my.ini sits next to it, so showing the
    // version root would point users at a generated file they must not edit.
    std::wstring txt = L"当前版本: " + ver + L"\r\n"
        + L"端口: " + mysqlPort() + L"\r\n"
        + L"用户: " + myUser() + L"\r\n"
        + L"数据目录: " + (installed
            ? joinPath(compDataVerDir(Comp::Mysql, ver), L"data")
            : L"(未安装)")
        + L"\r\n切换版本不迁移数据：切到哪个版本，就用它自己的数据目录";
    SetWindowTextW(info, txt.c_str());
}

static void refreshRedisInfo() {
    HWND info = GetDlgItem(g_main, IDC_REDIS_INFO);
    if (!info) return;
    std::wstring ver;
    bool installed = false;
    {
        std::lock_guard<std::mutex> lk(g_snapMtx);
        ver = g_snapCurrent[(int)Comp::Redis];
        installed = g_snapInstalled[(int)Comp::Redis];
    }
    std::wstring txt = L"当前版本: " + ver + L"\r\n端口: " + redisPort()
        + L"\r\n数据目录: " + (installed ? compDataVerDir(Comp::Redis, ver) : L"(未安装)");
    SetWindowTextW(info, txt.c_str());
}

static void refreshPm2List() {
    HWND lv = GetDlgItem(g_main, IDC_NODE_PM2_LIST);
    if (!lv) return;
    std::vector<PM2App> apps;
    {
        std::lock_guard<std::mutex> lk(g_snapMtx);
        apps = g_snapPm2;
    }
    // remember the selected pm_id so a periodic refresh doesn't drop the selection
    int selPmId = -1;
    int sel = ListView_GetNextItem(lv, -1, LVNI_SELECTED);
    if (sel >= 0) {
        wchar_t idBuf[64];
        ListView_GetItemText(lv, sel, 0, idBuf, 64);
        selPmId = _wtoi(idBuf);
    }
    ListView_DeleteAllItems(lv);
    int selNew = -1;
    for (auto& a : apps) {
        LVITEMW item = {0};
        item.mask = LVIF_TEXT;
        item.iItem = ListView_GetItemCount(lv);
        std::wstring id = std::to_wstring(a.id);
        item.pszText = (LPWSTR)id.c_str();
        ListView_InsertItem(lv, &item);
        ListView_SetItemText(lv, item.iItem, 1, (LPWSTR)a.name.c_str());
        ListView_SetItemText(lv, item.iItem, 2, (LPWSTR)a.status.c_str());
        // pid / alive / stale are separate columns now, so an app pm2 still calls
        // "online" while its process is gone is visible at a glance instead of
        // being hidden behind pm2's own bookkeeping. ListView_SetItemText copies
        // the text during the call, so these temporaries are safe.
        std::wstring pidText = a.pid ? std::to_wstring(a.pid) : std::wstring(L"-");
        ListView_SetItemText(lv, item.iItem, 3, (LPWSTR)pidText.c_str());
        bool alive = a.pid != 0 && isPidAlive(a.pid);
        ListView_SetItemText(lv, item.iItem, 4, (LPWSTR)(alive ? L"是" : L"否"));
        ListView_SetItemText(lv, item.iItem, 5, (LPWSTR)(a.stale ? L"是" : L"否"));
        std::wstring restartText = std::to_wstring(a.restarts);
        ListView_SetItemText(lv, item.iItem, 6, (LPWSTR)restartText.c_str());
        if (a.id == selPmId) selNew = item.iItem;
    }
    if (selNew >= 0) {
        ListView_SetItemState(lv, selNew, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
}

static void refreshAll(Comp c) {
    refreshVersions(c);
    switch (c) {
        case Comp::Nginx: refreshNginxVHosts(); break;
        case Comp::Postgresql: refreshPgInfo(); break;
        case Comp::Mysql: refreshMyInfo(); break;
        case Comp::Redis: refreshRedisInfo(); break;
        case Comp::Nodejs: refreshPm2List(); break;
        case Comp::Php: refreshPhpPool(); break;
        default: break;
    }
}

static void refreshOverview() {
    OverviewUI& ov = g_ov;
    bool allBusy = ov.busy;
    for (int i = 0; i < (int)Comp::Count; ++i) {
        if (!ov.dot[i]) continue;
        bool running, installed;
        std::wstring ver;
        {
            std::lock_guard<std::mutex> lk(g_snapMtx);
            running = g_snapRunning[i];
            installed = g_snapInstalled[i];
            ver = g_snapCurrent[i];
        }
        int state = installed ? (running ? 2 : 1) : 0;
        SetWindowLongPtrW(ov.dot[i], GWLP_USERDATA, state);
        InvalidateRect(ov.dot[i], nullptr, TRUE);
        // Say "操作中" while an operation is in flight. The poller reports
        // liveness independently, so a component can read "运行中" while its
        // button is disabled — with no such wording the two look contradictory
        // and the greyed button reads as a bug rather than as "wait".
        bool busy = g_ui[i].busy;
        std::wstring txt = !installed ? L"未安装"
                         : (busy ? L"操作中…"
                                 : (running ? L"运行中 " + ver : L"已停止"));
        SetWindowTextW(ov.status[i], txt.c_str());
        SetWindowTextW(ov.btnToggle[i], busy ? L"…" : (running ? L"停止" : L"启动"));
        EnableWindow(ov.btnToggle[i], !busy && !allBusy);
    }
    EnableWindow(ov.btnAllStart, !allBusy);
    EnableWindow(ov.btnAllRestart, !allBusy);
    EnableWindow(ov.btnAllStop, !allBusy);
}

// ============================ Actions ============================

static void actStart(Comp c) {
    runAsync(c, L"启动 " + std::wstring(compDisplay(c)), [c](std::wstring& err) {
        return compStart(c, err);
    });
}

static void actStop(Comp c) {
    runAsync(c, L"停止 " + std::wstring(compDisplay(c)), [c](std::wstring& err) {
        return compStop(c, err);
    });
}

static void actSwitch(Comp c) {
    CompUI& ui = g_ui[(int)c];
    int idx = (int)SendMessageW(ui.verCombo, CB_GETCURSEL, 0, 0);
    if (idx < 0) return;
    // CB_GETLBTEXT copies as much as the caller claims to have room for — the
    // control has no idea how big `buf` is. Ask for the length first: version
    // names come from directory names under bin\ and a long one used to smash
    // the stack.
    int len = (int)SendMessageW(ui.verCombo, CB_GETLBTEXTLEN, idx, 0);
    if (len < 0) return;
    std::vector<wchar_t> buf((size_t)len + 1, L'\0');
    SendMessageW(ui.verCombo, CB_GETLBTEXT, idx, (LPARAM)buf.data());
    std::wstring ver = buf.data();
    // Quick probe on purpose: compStatus() can spawn redis-cli / pm2 and block
    // the UI thread for seconds (see isUiThread() in proc.h).
    ComponentStatus st = compStatusQuick(c);
    if (ver == st.currentVersion) {
        logMsgUi(c, L"已是当前版本 " + ver);
        return;
    }
    runAsync(c, L"切换到版本 " + ver, [c, ver](std::wstring& err) {
        return compSwitchVersion(c, ver, err);
    });
}

// ---- Overview actions ----

static std::wstring ovAutoKey(Comp c) { return L"autostart." + std::wstring(compName(c)); }
static bool ovAutoEnabled(Comp c) { return iniGet(ovAutoKey(c), L"false") == L"true"; }
static bool ovAutoAllEnabled() { return iniGet(L"autostart.enabled", L"false") == L"true"; }

static void ovToggle(Comp c) {
    if (g_ov.busy || g_ui[(int)c].busy) return;
    bool running = false;
    {
        std::lock_guard<std::mutex> lk(g_snapMtx);
        running = g_snapRunning[(int)c];
    }
    std::wstring name = (running ? L"停止 " : L"启动 ") + std::wstring(compDisplay(c));
    ovRunAsync(c, name, [c, running](std::wstring& err) {
        return running ? compStop(c, err) : compStart(c, err);
    });
}

enum class AllOp { Start, Restart, Stop };

static void ovAllOp(AllOp op) {
    if (g_ov.busy) return;
    g_ov.busy = true;
    refreshOverview();
    const wchar_t* opName =
        op == AllOp::Start ? L"全部启动" :
        op == AllOp::Restart ? L"全部重启" : L"全部停止";
    ovLogAppend(L"==> " + std::wstring(opName) + L" ...");
    std::thread([op]() {
        int fail = 0;
        for (int i = 0; i < (int)Comp::Count; ++i) {
            if (g_appClosing) break;
            Comp c = (Comp)i;
            // A per-component operation may already be in flight (startup
            // autostart, or a button the user pressed just before this one):
            // running both would race on the same port / data directory.
            if (g_ui[i].busy) {
                ovLogAppend(L"- " + std::wstring(compDisplay(c)) + L": 跳过 (正在执行其他操作)");
                continue;
            }
            std::wstring e;
            bool ok = true;
            switch (op) {
                case AllOp::Start: ok = compStart(c, e); break;
                case AllOp::Restart: ok = compStop(c, e); if (ok) ok = compStart(c, e); break;
                case AllOp::Stop: ok = compStop(c, e); break;
            }
            if (!ok) {
                bool ignore = (e.find(L"已在运行") != std::wstring::npos) ||
                              (e.find(L"组件未安装") != std::wstring::npos) ||
                              (e.find(L"未初始化") != std::wstring::npos) ||
                              (e.find(L"未选择") != std::wstring::npos);
                if (ignore) {
                    ovLogAppend(L"- " + std::wstring(compDisplay(c)) + L": 跳过 (" + e + L")");
                } else {
                    ++fail;
                    logMsgUi(c, L"[全部操作] " + e);
                    ovLogAppend(L"- " + std::wstring(compDisplay(c)) + L": 失败 (" + e + L")");
                }
            } else {
                ovLogAppend(L"- " + std::wstring(compDisplay(c)) + L": 成功");
            }
        }
        g_ov.busy = false;
        PostMessageW(g_main, WM_ALL_DONE, (WPARAM)op, fail);
    }).detach();
}

static void ovAutoAll(HWND ctl) {
    bool on = SendMessageW(ctl, BM_GETCHECK, 0, 0) == BST_CHECKED;
    iniSet(L"autostart.enabled", on ? L"true" : L"false");
    ovLogAppend(on ? L"随管理器自动启动：总开关已开启"
                   : L"随管理器自动启动：总开关已关闭");
}

static void ovAutoComp(Comp c, HWND ctl) {
    bool on = SendMessageW(ctl, BM_GETCHECK, 0, 0) == BST_CHECKED;
    iniSet(ovAutoKey(c), on ? L"true" : L"false");
    ovLogAppend(std::wstring(compDisplay(c)) +
                (on ? L"：已设置为随管理器启动"
                    : L"：已取消随管理器启动"));
}

// Called once at startup: start components whose "随管理器启动" box is checked.
static void autoStartComponents() {
    if (!ovAutoAllEnabled()) return;
    for (int i = 0; i < (int)Comp::Count; ++i) {
        Comp c = (Comp)i;
        if (!ovAutoEnabled(c)) continue;
        ovRunAsync(c, L"随管理器自动启动 " + std::wstring(compDisplay(c)), [c](std::wstring& err) {
            return compStart(c, err);
        });
    }
}

// ============================ Boot start (registry Run key) ============================

static const wchar_t* RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* RUN_VALUE = L"LNPP Manager";

static bool bootStartEnabled() {
    HKEY hk;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_READ, &hk) != ERROR_SUCCESS)
        return false;
    DWORD type = 0, size = 0;
    LONG r = RegQueryValueExW(hk, RUN_VALUE, nullptr, &type, nullptr, &size);
    RegCloseKey(hk);
    return r == ERROR_SUCCESS;
}

static void bootStartSet(bool on) {
    HKEY hk;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &hk) != ERROR_SUCCESS)
        return;
    if (on) {
        // start hidden to tray at Windows login
        std::wstring exe = L"\"" + joinPath(exeDir(), L"lnpp.exe") + L"\" --hidden";
        RegSetValueExW(hk, RUN_VALUE, 0, REG_SZ, (const BYTE*)exe.c_str(),
                       (DWORD)((exe.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(hk, RUN_VALUE);
    }
    RegCloseKey(hk);
}

// ---- user PATH helpers (persist the portable node dir) ----

enum class PathRead { Ok, Missing, Failed };

// Read HKCU\Environment\Path. The three outcomes must stay distinct: treating
// "read failed" as "empty PATH" made pathAddNode() write back a Path value
// holding nothing but the node directory — i.e. wiping the user's PATH.
static PathRead readUserPath(std::wstring& path, bool& present) {
    present = false;
    HKEY hk;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Environment", 0, KEY_READ, &hk) != ERROR_SUCCESS)
        return PathRead::Failed;
    DWORD type = REG_EXPAND_SZ;
    std::vector<wchar_t> buf(32768, L'\0');
    DWORD size = (DWORD)(buf.size() * sizeof(wchar_t));
    LONG r = RegQueryValueExW(hk, L"Path", nullptr, &type, (LPBYTE)buf.data(), &size);
    RegCloseKey(hk);
    if (r == ERROR_FILE_NOT_FOUND) { path.clear(); return PathRead::Missing; }
    if (r != ERROR_SUCCESS) { path.clear(); return PathRead::Failed; }
    size_t len = 0;
    while (len < buf.size() && buf[len]) ++len;
    path.assign(buf.data(), len);
    std::wstring nodeDir = lowerStr(compBinDirVer(Comp::Nodejs, iniGet(L"ver.nodejs", L"")));
    std::wstringstream ss(path);
    std::wstring item;
    while (std::getline(ss, item, L';')) {
        if (lowerStr(trimStr(item)) == nodeDir) { present = true; break; }
    }
    return PathRead::Ok;
}

static void pathAddNode() {
    std::wstring nodeDir = compBinDirVer(Comp::Nodejs, iniGet(L"ver.nodejs", L""));
    if (nodeDir.empty() || !dirExists(nodeDir)) {
        ovLogAppend(L"Node 路径不可用，未加入用户 PATH");
        return;
    }
    std::wstring path;
    bool present = false;
    PathRead rd = readUserPath(path, present);
    if (rd == PathRead::Failed) {
        // Refuse to write: a half-read PATH must never become a whole new one.
        ovLogAppend(L"读取用户 PATH 失败，未做修改（不会覆盖现有 PATH）");
        logMsg(L"path", L"读取用户 PATH 失败，未加入 Node 目录");
        return;
    }
    if (present) {
        ovLogAppend(L"Node 路径已在用户 PATH 中: " + nodeDir);
        logMsg(L"path", L"Node 路径已在 PATH 中: " + nodeDir);
        return;
    }
    HKEY hk;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Environment", 0, KEY_SET_VALUE, &hk) != ERROR_SUCCESS) {
        ovLogAppend(L"打开用户环境变量失败，未加入 Node 目录");
        return;
    }
    std::wstring np = path;
    if (!np.empty() && np.back() != L';') np += L";";
    np += nodeDir;
    RegSetValueExW(hk, L"Path", 0, REG_EXPAND_SZ, (const BYTE*)np.c_str(),
                   (DWORD)((np.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(hk);
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, (LPARAM)L"Environment",
                        SMTO_ABORTIFHUNG, 5000, nullptr);
    logMsg(L"path", L"已将 Node 目录加入用户 PATH: " + nodeDir);
    ovLogAppend(L"已将 Node 目录加入用户 PATH: " + nodeDir);
}

static void pathRemoveNode() {
    std::wstring nodeDir = lowerStr(compBinDirVer(Comp::Nodejs, iniGet(L"ver.nodejs", L"")));
    std::wstring path;
    bool present = false;
    PathRead rd = readUserPath(path, present);
    if (rd != PathRead::Ok) {
        ovLogAppend(rd == PathRead::Missing ? L"用户 PATH 不存在，无需移除"
                                            : L"读取用户 PATH 失败，未做修改");
        return;
    }
    if (!present) {
        ovLogAppend(L"Node 路径不在用户 PATH 中");
        logMsg(L"path", L"Node 路径不在 PATH 中");
        return;
    }
    std::wstringstream ss(path);
    std::wstring item, np;
    while (std::getline(ss, item, L';')) {
        if (lowerStr(trimStr(item)) == nodeDir) continue;
        if (!np.empty()) np += L";";
        np += item;
    }
    HKEY hk;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Environment", 0, KEY_SET_VALUE, &hk) != ERROR_SUCCESS) {
        ovLogAppend(L"打开用户环境变量失败，未移除 Node 目录");
        return;
    }
    RegSetValueExW(hk, L"Path", 0, REG_EXPAND_SZ, (const BYTE*)np.c_str(),
                   (DWORD)((np.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(hk);
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, (LPARAM)L"Environment",
                        SMTO_ABORTIFHUNG, 5000, nullptr);
    logMsg(L"path", L"已从用户 PATH 移除 Node 目录");
    ovLogAppend(L"已从用户 PATH 移除 Node 目录");
}

// ============================ System tray ============================

static void trayAdd() {
    if (g_trayAdded || !g_main) return;
    ZeroMemory(&g_nid, sizeof(g_nid));
    // V3 size supports balloons and is the modern recommended struct size
    g_nid.cbSize = NOTIFYICONDATAW_V3_SIZE;
    g_nid.hWnd = g_main;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP),
                                    IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);
    if (!g_nid.hIcon) {
        // 16x16 缩放加载失败时的兜底：直接取 exe 内嵌图标，保证托盘图标不丢。
        // app.ico 目前只有 32/48/64 三种尺寸，正常走上面的分支，这里只防资源损坏。
        g_nid.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP));
    }
    if (!g_nid.hIcon) {
        logMsg(L"tray", L"托盘图标加载失败，跳过托盘注册");
        return;
    }
    wcscpy_s(g_nid.szTip, L"LNPP 组件管理器");
    BOOL ok = Shell_NotifyIconW(NIM_ADD, &g_nid);
    if (!ok) {
        logMsg(L"tray", L"Shell_NotifyIcon 添加失败 错误 " + std::to_wstring(GetLastError()));
        return;
    }
    g_trayAdded = true;
    g_nid.uVersion = NOTIFYICON_VERSION;
    Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
}

static void trayRemove() {
    if (g_trayAdded) {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        g_trayAdded = false;
    }
}

static void trayBalloon(const wchar_t* title, const wchar_t* msg) {
    if (!g_trayAdded || !g_main) return;
    ZeroMemory(g_nid.szInfoTitle, sizeof(g_nid.szInfoTitle));
    ZeroMemory(g_nid.szInfo, sizeof(g_nid.szInfo));
    wcscpy_s(g_nid.szInfoTitle, title);
    wcscpy_s(g_nid.szInfo, msg);
    g_nid.dwInfoFlags = NIIF_INFO;
    g_nid.uTimeout = 3000;
    g_nid.uFlags = NIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

// Stop every component and verify it is really down (retry a few times).
// Runs on a worker thread only: a full stop cycle can take tens of seconds
// (pg_ctl -w, nginx grace period, pm2 kill), which must never happen on the UI
// thread. Sets g_shutdownStarted so WM_DESTROY knows the stack is being handled.
static void shutdownAllComponents() {
    g_shutdownStarted = true;
    for (int i = 0; i < (int)Comp::Count; ++i) {
        if (g_appClosing) break;
        Comp c = (Comp)i;
        std::wstring err;
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (!compRunningQuick(c)) break;   // already down
            compStop(c, err);
            if (!compRunningQuick(c)) break;   // confirmed down
            Sleep(500);                        // wait for a lingering process
        }
    }
}

static void trayShowMain() {
    trayAdd();   // re-add in case explorer dropped the icon
    ShowWindow(g_main, SW_SHOW);
    SetForegroundWindow(g_main);
}

static void showTrayMenu(HWND hwnd) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_TRAY_SHOW, L"显示主窗口");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    for (int i = 0; i < (int)Comp::Count; ++i) {
        bool running = false;
        {
            std::lock_guard<std::mutex> lk(g_snapMtx);
            running = g_snapRunning[i];
        }
        std::wstring label = std::wstring(compDisplay((Comp)i)) +
                             (running ? L": 运行中" : L": 已停止");
        AppendMenuW(m, MF_STRING, IDM_TRAY_COMP_BASE + i, label.c_str());
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_TRAY_ALL_START, L"全部启动");
    AppendMenuW(m, MF_STRING, IDM_TRAY_ALL_STOP, L"全部停止");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_TRAY_EXIT, L"退出");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    int cmd = (int)TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_RETURNCMD, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(m);

    if (cmd == IDM_TRAY_SHOW) {
        trayShowMain();
    } else if (cmd >= IDM_TRAY_COMP_BASE && cmd < IDM_TRAY_COMP_BASE + (int)Comp::Count) {
        ovToggle((Comp)(cmd - IDM_TRAY_COMP_BASE));
    } else if (cmd == IDM_TRAY_ALL_START) {
        ovAllOp(AllOp::Start);
    } else if (cmd == IDM_TRAY_ALL_STOP) {
        ovAllOp(AllOp::Stop);
    } else if (cmd == IDM_TRAY_EXIT) {
        // stop all components first (background), then really quit
        ShowWindow(hwnd, SW_HIDE);
        trayBalloon(L"LNPP 组件管理器", L"正在停止所有组件...");
        std::thread([]() {
            shutdownAllComponents();
            PostMessageW(g_main, WM_REAL_EXIT, 0, 0);
        }).detach();
    }
}

// ============================ Tab control ============================
static void refreshPgUsers();   // defined later
static void refreshMyUsers();   // defined later
static void modal_loop(HWND dlg, HWND owner);   // defined later
static void centerOn(HWND dlg, HWND owner);   // defined later

static void showPage(int idx) {
    g_curTab = idx;
    bool ov = (idx == TAB_OVERVIEW);
    for (HWND h : g_ov.controls)
        ShowWindow(h, ov ? SW_SHOW : SW_HIDE);
    for (int i = 0; i < (int)Comp::Count; ++i) {
        bool show = (idx == compToTab((Comp)i));
        for (HWND h : g_ui[i].pageControls)
            ShowWindow(h, show ? SW_SHOW : SW_HIDE);
    }
    // nginx SSL inputs are toggled by the checkbox (not in pageControls);
    // hide them when leaving the nginx page, re-apply the checkbox state on entry
    bool ngActive = (idx == compToTab(Comp::Nginx));
    bool sslOn = ngActive &&
                 SendMessageW(GetDlgItem(g_main, IDC_NG_SSL), BM_GETCHECK, 0, 0) == BST_CHECKED;
    for (int ctl : { IDC_NG_LABEL_CERT, IDC_NG_CERT, IDC_NG_BTN_CERT,
                     IDC_NG_LABEL_KEY, IDC_NG_KEY, IDC_NG_BTN_KEY }) {
        HWND c = GetDlgItem(g_main, ctl);
        if (c) ShowWindow(c, sslOn ? SW_SHOW : SW_HIDE);
    }
    // refresh current page content (reads the snapshot) and ask workers for fresh data
    if (ov) refreshOverview();
    else refreshAll(tabToComp(idx));
    if (idx == compToTab(Comp::Postgresql)) refreshPgUsers();
    if (idx == compToTab(Comp::Mysql)) refreshMyUsers();
    kickStatusPoll();
    kickPm2Poll();
}

// ============================ Poll timers ============================

static void CALLBACK statusTimer(HWND, UINT, UINT_PTR, DWORD) {
    kickStatusPoll();
}

static void CALLBACK pm2Timer(HWND, UINT, UINT_PTR, DWORD) {
    kickPm2Poll();
}

// drain any pending ini writes. Runs on the UI thread every 50ms; cheap
// when nothing's dirty.
static void CALLBACK iniFlushTimer(HWND, UINT, UINT_PTR, DWORD) {
    iniFlushIfDue();
}

// ---- apply snapshots on the UI thread (cheap repaints only) ----

static void applyStatusSnapshot() {
    for (int i = 0; i < (int)Comp::Count; ++i) {
        CompUI& ui = g_ui[i];
        if (!ui.statusTxt) continue;
        bool running, installed;
        {
            std::lock_guard<std::mutex> lk(g_snapMtx);
            running = g_snapRunning[i];
            installed = g_snapInstalled[i];
        }
        setStatus((Comp)i, running, installed);
    }
    int cur = g_tab ? TabCtrl_GetCurSel(g_tab) : -1;
    if (cur >= TAB_COMP_BASE) refreshVersions(tabToComp(cur));
    refreshPgInfo();
    refreshMyInfo();
    refreshRedisInfo();
    // The PHP pool's 运行中/已停止 column comes from this same poll, so it has
    // to be refreshed here too. Node gets applyPm2Snapshot for exactly this
    // reason; without the PHP counterpart a php-cgi that crashed (or was killed
    // from Task Manager) left the pool claiming it was running while the
    // overview dot correctly showed it stopped.
    if (cur >= TAB_COMP_BASE && tabToComp(cur) == Comp::Php) refreshPhpPool();
    refreshOverview();
}

static void applyPm2Snapshot() {
    CompUI& ui = g_ui[(int)Comp::Nodejs];
    if (ui.statusTxt) {
        bool running, installed;
        {
            std::lock_guard<std::mutex> lk(g_snapMtx);
            running = g_snapRunning[(int)Comp::Nodejs];
            installed = g_snapInstalled[(int)Comp::Nodejs];
        }
        setStatus(Comp::Nodejs, running, installed);
    }
    refreshVersions(Comp::Nodejs);
    int cur = g_tab ? TabCtrl_GetCurSel(g_tab) : -1;
    if (cur >= TAB_COMP_BASE && tabToComp(cur) == Comp::Nodejs) {
        refreshPm2List();
    }
    refreshOverview();
}

// ============================ Dot control ============================

static const wchar_t* DOT_CLASS = L"LNPPStatusDot";

static LRESULT CALLBACK DotProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            // 0 = not installed, 1 = installed but stopped, 2 = running.
            // Create one brush and actually select it into the DC: the old code
            // built two brushes per paint (leaking the first) and never selected
            // either, so every dot rendered with the DC's default white brush.
            static const COLORREF kStateColor[3] = {
                RGB(150, 150, 150), RGB(220, 60, 60), RGB(60, 200, 60)
            };
            int state = (int)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
            if (state < 0 || state > 2) state = 0;
            HBRUSH br = CreateSolidBrush(kStateColor[state]);
            if (br) {
                HGDIOBJ oldBr = SelectObject(dc, br);
                Ellipse(dc, rc.left + 2, rc.top + 2, rc.right - 2, rc.bottom - 2);
                SelectObject(dc, oldBr);
                DeleteObject(br);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

// ============================ Overview page (first tab) ============================

static void addTooltip(HWND parent, HWND ctl, const wchar_t* text) {
    if (!g_tip) {
        g_tip = CreateWindowExW(0, TOOLTIPS_CLASSW, nullptr,
                                WS_POPUP | TTS_ALWAYSTIP,
                                CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                                parent, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!g_tip) return;
    }
    TOOLINFOW ti = {0};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_IDISHWND;
    ti.hwnd = parent;
    ti.uId = (UINT_PTR)ctl;
    ti.lpszText = (LPWSTR)text;
    SendMessageW(g_tip, TTM_ADDTOOLW, 0, (LPARAM)&ti);
}

static void initOverviewPage(HWND parent) {
    OverviewUI& ov = g_ov;
    ov.controls.clear();
    HWND chk = makeCtl(IDC_OV_AUTOSTART_ALL, L"BUTTON", L"随管理器自动启动",
                       BS_AUTOCHECKBOX, 20, 40, 340, 20, parent);
    ov.chkAutoAll = chk;
    SendMessageW(chk, BM_SETCHECK, ovAutoAllEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    ov.controls.push_back(chk);
    addTooltip(parent, chk, L"总开关：勾选后，下方勾选了「随管理器启动」的组件随管理器一起启动");

    HWND chkBoot = makeCtl(IDC_OV_BOOT_START, L"BUTTON", L"开机启动",
                           BS_AUTOCHECKBOX, 370, 40, 330, 20, parent);
    SendMessageW(chkBoot, BM_SETCHECK, bootStartEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    ov.controls.push_back(chkBoot);
    addTooltip(parent, chkBoot, L"勾选后，管理器随 Windows 开机启动（最小化到托盘）");

    ov.btnAllStart = makeCtl(IDC_OV_BTN_ALL_START, L"BUTTON", L"全部启动", BS_PUSHBUTTON, 20, 68, 90, 26, parent);
    ov.btnAllRestart = makeCtl(IDC_OV_BTN_ALL_RESTART, L"BUTTON", L"全部重启", BS_PUSHBUTTON, 118, 68, 90, 26, parent);
    ov.btnAllStop = makeCtl(IDC_OV_BTN_ALL_STOP, L"BUTTON", L"全部停止", BS_PUSHBUTTON, 216, 68, 90, 26, parent);
    ov.controls.push_back(ov.btnAllStart);
    ov.controls.push_back(ov.btnAllRestart);
    ov.controls.push_back(ov.btnAllStop);

    // Component rows. The pitch is derived from Comp::Count instead of being
    // hardcoded: with four components a fixed 40px stride happened to end just
    // above the PATH button row, so the fifth row (PHP) landed at y=272 and
    // painted straight over the buttons at y=264. Now the band between the
    // "全部启动" row and that button row is divided by however many components
    // exist, capped so few components do not spread out and many do not crush.
    const int kRowTop = 102;
    const int kRowLimit = 258;          // first y the PATH button row may use
    int pitch = (kRowLimit - kRowTop) / (int)Comp::Count;
    if (pitch > 40) pitch = 40;
    if (pitch < 26) pitch = 26;         // a row is 24px tall; below this they touch
    for (int i = 0; i < (int)Comp::Count; ++i) {
        int y = kRowTop + i * pitch;
        Comp c = (Comp)i;
        HWND dot = makeCtl(0, DOT_CLASS, L"", WS_CHILD | WS_VISIBLE, 24, y + 4, 16, 16, parent);
        HWND name = makeCtl(0, L"STATIC", compDisplay(c), SS_LEFT, 48, y, 96, 20, parent);
        HWND st = makeCtl(IDC_OV_COMP_STATUS_BASE + i, L"STATIC", L"", SS_LEFT, 150, y, 110, 20, parent);
        HWND tgl = makeCtl(IDC_OV_COMP_START_BASE + i, L"BUTTON", L"启动", BS_PUSHBUTTON, 270, y - 2, 80, 24, parent);
        HWND ac = makeCtl(IDC_OV_COMP_AUTO_BASE + i, L"BUTTON", L"随管理器启动", BS_AUTOCHECKBOX, 365, y, 130, 20, parent);
        SendMessageW(ac, BM_SETCHECK, ovAutoEnabled(c) ? BST_CHECKED : BST_UNCHECKED, 0);
        ov.dot[i] = dot;
        ov.status[i] = st;
        ov.btnToggle[i] = tgl;
        ov.chkAuto[i] = ac;
        ov.controls.push_back(dot);
        ov.controls.push_back(name);
        ov.controls.push_back(st);
        ov.controls.push_back(tgl);
        ov.controls.push_back(ac);
    }

    ov.btnPathAdd = makeCtl(IDC_OV_BTN_PATH_ADD, L"BUTTON", L"Node 加入 PATH", BS_PUSHBUTTON, 20, 264, 130, 26, parent);
    ov.btnPathDel = makeCtl(IDC_OV_BTN_PATH_DEL, L"BUTTON", L"Node 移除 PATH", BS_PUSHBUTTON, 160, 264, 130, 26, parent);
    ov.controls.push_back(ov.btnPathAdd);
    ov.controls.push_back(ov.btnPathDel);

    HWND btnDl = makeCtl(IDC_OV_BTN_DL, L"BUTTON", L"下载组件", BS_PUSHBUTTON, 300, 264, 130, 26, parent);
    ov.controls.push_back(btnDl);
    addTooltip(parent, btnDl, L"从 packages.conf 列出的地址下载并解压组件到 bin（首次运行也会自动弹出）");

    ov.result = makeCtl(IDC_OV_RESULT, L"STATIC", L"", SS_LEFT, 20, 294, 700, 20, parent);
    ov.controls.push_back(ov.result);

    HWND log = makeCtl(IDC_OV_LOG, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER |
                       ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | WS_VSCROLL,
                       10, 320, 700, 190, parent);
    SendMessageW(log, WM_SETFONT, (WPARAM)g_monoFont, TRUE);
    ov.logEdit = log;
    ov.controls.push_back(log);
    // Ends at y=540. The client area is 553 (window 760x610 less the caption
    // and border), so the button clears the bottom edge instead of being sliced
    // in half by it — which is what happened at 560.
    HWND bClearLog = makeCtl(IDC_OV_BTN_CLEAR_LOG, L"BUTTON", L"清空日志", BS_PUSHBUTTON, 620, 516, 90, 24, parent);
    ov.controls.push_back(bClearLog);

    // bottom-right: version text + "关于" link
    std::wstring verTxt = L"v" + appVersion();
    HWND ver = makeCtl(IDC_OV_VER_TXT, L"STATIC", verTxt.c_str(), SS_RIGHT, 620, 292, 90, 20, parent);
    ov.controls.push_back(ver);
    HWND about = makeCtl(IDC_OV_ABOUT_LINK, L"STATIC", L"关于", SS_NOTIFY | SS_RIGHT, 690, 292, 40, 20, parent);
    SendMessageW(about, WM_SETFONT, (WPARAM)g_linkFont, TRUE);
    ov.controls.push_back(about);
    ov.aboutLink = about;
    ov.verTxt = ver;
}


// ============================ Main window proc ============================

static void initNginxPage(HWND parent) {
    CompUI& ui = g_ui[(int)Comp::Nginx];
    // NOTE: no clear() here — pageControls already holds the common controls
    // from initCommonControls; append the page-specific ones on top.
    HWND lv = makeCtl(IDC_NG_VHOST_LIST, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_BORDER |
                      LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                      20, 82, 420, 160, parent);
    ui.pageControls.push_back(lv);
    ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
    LVCOLUMNW col = {0};
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.cx = 100; col.pszText = (LPWSTR)L"站点"; ListView_InsertColumn(lv, 0, &col);
    col.cx = 130; col.pszText = (LPWSTR)L"域名"; ListView_InsertColumn(lv, 1, &col);
    col.cx = 50;  col.pszText = (LPWSTR)L"端口"; ListView_InsertColumn(lv, 2, &col);
    col.cx = 60;  col.pszText = (LPWSTR)L"类型"; ListView_InsertColumn(lv, 3, &col);
    col.cx = 80;  col.pszText = (LPWSTR)L"根目录"; ListView_InsertColumn(lv, 4, &col);

    HWND bAdd = makeCtl(IDC_NG_BTN_ADD, L"BUTTON", L"添加站点", BS_PUSHBUTTON, 20, 248, 90, 26, parent);
    HWND bDel = makeCtl(IDC_NG_BTN_DEL, L"BUTTON", L"删除", BS_PUSHBUTTON, 120, 248, 70, 26, parent);
    HWND bReload = makeCtl(IDC_NG_BTN_RELOAD, L"BUTTON", L"重载", BS_PUSHBUTTON, 200, 248, 70, 26, parent);

    // Right-hand add-site form. 21px pitch instead of 22 so the two extra rows
    // (site kind, php version) still end above the log box at y=280.
    HWND lName = makeCtl(IDC_NG_LABEL_NAME, L"STATIC", L"站点名:", SS_LEFT, 450, 82, 60, 20, parent);
    HWND eName = makeCtl(IDC_NG_ADD_NAME, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER, 510, 80, 170, 22, parent);
    HWND lDomain = makeCtl(IDC_NG_LABEL_DOMAIN, L"STATIC", L"域名:", SS_LEFT, 450, 103, 60, 20, parent);
    HWND eDomain = makeCtl(IDC_NG_ADD_DOMAIN, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER, 510, 101, 170, 22, parent);
    HWND lPort = makeCtl(IDC_NG_LABEL_PORT, L"STATIC", L"端口:", SS_LEFT, 450, 124, 60, 20, parent);
    HWND ePort = makeCtl(IDC_NG_ADD_PORT, L"EDIT", L"80", WS_CHILD | WS_VISIBLE | WS_BORDER, 510, 122, 170, 22, parent);
    HWND lRoot = makeCtl(IDC_NG_LABEL_ROOT, L"STATIC", L"根目录:", SS_LEFT, 450, 145, 60, 20, parent);
    HWND eRoot = makeCtl(IDC_NG_ROOT, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER, 510, 143, 150, 22, parent);
    HWND bRoot = makeCtl(IDC_NG_BTN_ROOT, L"BUTTON", L"浏览", BS_PUSHBUTTON, 665, 143, 45, 22, parent);
    // The kind decides which etc\ template the vhost is rendered from: node
    // (static files first, then proxy_pass) or php (static files first, then
    // fastcgi_pass to a php-cgi instance).
    HWND lKind = makeCtl(IDC_NG_LABEL_KIND, L"STATIC", L"类型:", SS_LEFT, 450, 166, 60, 20, parent);
    HWND cKind = makeCtl(IDC_NG_KIND, WC_COMBOBOXW, L"", WS_CHILD | WS_VISIBLE | WS_BORDER |
                         CBS_DROPDOWNLIST | WS_VSCROLL, 510, 164, 170, 200, parent);
    SendMessageW(cKind, CB_ADDSTRING, 0, (LPARAM)L"Node.js（静态优先）");
    SendMessageW(cKind, CB_ADDSTRING, 0, (LPARAM)L"PHP（FastCGI）");
    SendMessageW(cKind, CB_SETCURSEL, 0, 0);
    // Which php-cgi this site talks to. Only meaningful for php sites, so it
    // starts hidden, like the SSL inputs below.
    HWND lPhpVer = makeCtl(IDC_NG_LABEL_PHPVER, L"STATIC", L"PHP 版本:", SS_LEFT, 450, 187, 60, 20, parent);
    HWND cPhpVer = makeCtl(IDC_NG_PHPVER, WC_COMBOBOXW, L"", WS_CHILD | WS_BORDER |
                           CBS_DROPDOWNLIST | WS_VSCROLL, 510, 185, 170, 200, parent);
    for (HWND h : { lPhpVer, cPhpVer }) ShowWindow(h, SW_HIDE);
    HWND chkSsl = makeCtl(IDC_NG_SSL, L"BUTTON", L"HTTPS/SSL", BS_AUTOCHECKBOX, 450, 208, 120, 20, parent);
    HWND lCert = makeCtl(IDC_NG_LABEL_CERT, L"STATIC", L"证书:", SS_LEFT, 450, 229, 60, 20, parent);
    HWND eCert = makeCtl(IDC_NG_CERT, L"EDIT", L"", WS_CHILD | WS_BORDER, 510, 227, 150, 22, parent);
    HWND bCert = makeCtl(IDC_NG_BTN_CERT, L"BUTTON", L"浏览", BS_PUSHBUTTON, 665, 227, 45, 22, parent);
    HWND lKey = makeCtl(IDC_NG_LABEL_KEY, L"STATIC", L"Key:", SS_LEFT, 450, 250, 60, 20, parent);
    HWND eKey = makeCtl(IDC_NG_KEY, L"EDIT", L"", WS_CHILD | WS_BORDER, 510, 248, 150, 22, parent);
    HWND bKey = makeCtl(IDC_NG_BTN_KEY, L"BUTTON", L"浏览", BS_PUSHBUTTON, 665, 248, 45, 22, parent);
    // SSL inputs start hidden; the HTTPS/SSL checkbox reveals them
    for (HWND h : { lCert, eCert, bCert, lKey, eKey, bKey }) ShowWindow(h, SW_HIDE);
    // Kind / php-version / SSL controls are driven by their own combo and
    // checkbox, not by the tab, so keep them out of pageControls — otherwise
    // switching tabs would force them all visible.
    ui.pageControls.push_back(lName);
    ui.pageControls.push_back(lDomain);
    ui.pageControls.push_back(lPort);
    ui.pageControls.push_back(lRoot);
    ui.pageControls.push_back(eRoot);
    ui.pageControls.push_back(bRoot);
    ui.pageControls.push_back(lKind);
    ui.pageControls.push_back(cKind);
    ui.pageControls.push_back(chkSsl);
    ui.pageControls.push_back(eName);
    ui.pageControls.push_back(eDomain);
    ui.pageControls.push_back(ePort);
    ui.pageControls.push_back(bAdd);
    ui.pageControls.push_back(bDel);
    ui.pageControls.push_back(bReload);
    refreshPhpVerCombo(parent);
}

// Fill the "PHP 版本" combo of the add-site form with the versions that are
// actually running — a php site pointing at a port nothing listens on answers
// every request with 502, so an idle version must not be offered here.
// Takes the parent explicitly: this runs from WM_CREATE, where g_main is still
// null (it is only assigned once CreateWindowExW returns).
// `pool` may be supplied by a caller that already has one, to avoid re-scanning.
static void refreshPhpVerCombo(HWND parent, const std::vector<PhpInstance>* pool) {
    HWND c = GetDlgItem(parent, IDC_NG_PHPVER);
    if (!c) return;
    std::wstring keep;
    int cur = (int)SendMessageW(c, CB_GETCURSEL, 0, 0);
    if (cur != CB_ERR) {
        // Ask for the length first: CB_GETLBTEXT copies what the caller claims
        // to have and never checks (the P0-2 bug), and the version text is
        // built from a directory name on disk, which can be arbitrarily long.
        int len = (int)SendMessageW(c, CB_GETLBTEXTLEN, (WPARAM)cur, 0);
        if (len >= 0 && len < 4096) {
            std::vector<wchar_t> buf((size_t)len + 1);
            SendMessageW(c, CB_GETLBTEXT, (WPARAM)cur, (LPARAM)buf.data());
            keep = buf.data();
        }
    }
    SendMessageW(c, CB_RESETCONTENT, 0, 0);
    std::vector<PhpInstance> local;
    const std::vector<PhpInstance>& all = pool ? *pool : (local = phpListPool(), local);
    int n = 0;
    for (const PhpInstance& pi : all) {
        if (!pi.running) continue;
        std::wstring item = pi.version + L"（端口 " + pi.port + L"）";
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)item.c_str());
        ++n;
    }
    if (n == 0) {
        SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)L"（没有正在运行的 PHP）");
        SendMessageW(c, CB_SETCURSEL, 0, 0);
        return;
    }
    if (!keep.empty()) SendMessageW(c, CB_SELECTSTRING, (WPARAM)-1, (LPARAM)keep.c_str());
    if (SendMessageW(c, CB_GETCURSEL, 0, 0) == CB_ERR) SendMessageW(c, CB_SETCURSEL, 0, 0);
}

// Show the PHP version row only while the kind combo says PHP, and keep it in
// sync with what is actually running. Returns true when the site is a php site.
static bool siteFormIsPhp(HWND hwnd) {
    HWND c = GetDlgItem(hwnd, IDC_NG_KIND);
    bool isPhp = c && SendMessageW(c, CB_GETCURSEL, 0, 0) == 1;
    for (int id : { IDC_NG_LABEL_PHPVER, IDC_NG_PHPVER }) {
        HWND h = GetDlgItem(hwnd, id);
        if (h) ShowWindow(h, isPhp ? SW_SHOW : SW_HIDE);
    }
    return isPhp;
}

static void initPgPage(HWND parent) {
    CompUI& ui = g_ui[(int)Comp::Postgresql];
    // 32px pitch, not the 34px used elsewhere: this column needs six rows and
    // the log edit below starts at y=280. The last button ends at 274.
    HWND bInit = makeCtl(IDC_PG_BTN_INIT, L"BUTTON", L"初始化数据库", BS_PUSHBUTTON, 20, 88, 120, 26, parent);
    HWND bPwd = makeCtl(IDC_PG_BTN_PWD, L"BUTTON", L"修改密码", BS_PUSHBUTTON, 20, 120, 120, 26, parent);
    HWND bAddU = makeCtl(IDC_PG_BTN_ADDUSER, L"BUTTON", L"创建用户", BS_PUSHBUTTON, 20, 152, 120, 26, parent);
    HWND bDelU = makeCtl(IDC_PG_BTN_DELUSER, L"BUTTON", L"删除用户", BS_PUSHBUTTON, 20, 184, 120, 26, parent);
    HWND bBak = makeCtl(IDC_PG_BTN_BACKUP, L"BUTTON", L"备份数据库", BS_PUSHBUTTON, 20, 216, 120, 26, parent);
    // Stacked under 备份 rather than beside it: the right column is the
    // username/password/port form and the info text, and a button there covered them.
    HWND bRes = makeCtl(IDC_PG_BTN_RESTORE, L"BUTTON", L"还原数据库", BS_PUSHBUTTON, 20, 248, 120, 26, parent);
    ui.pageControls.push_back(bInit);
    ui.pageControls.push_back(bPwd);
    ui.pageControls.push_back(bAddU);
    ui.pageControls.push_back(bDelU);
    ui.pageControls.push_back(bBak);
    ui.pageControls.push_back(bRes);
    addTooltip(parent, bRes, L"用 backup\\ 下的 pg_dumpall 备份覆盖当前数据库。可选择先初始化（重建数据目录）。危险操作，会二次确认");

    HWND lUser = makeCtl(IDC_PG_LABEL_USER, L"STATIC", L"用户名:", SS_LEFT, 160, 90, 60, 20, parent);
    HWND eUser = makeCtl(IDC_PG_USER, WC_COMBOBOXW, L"", WS_CHILD | WS_VISIBLE | WS_BORDER |
                         CBS_DROPDOWN | WS_VSCROLL, 225, 88, 170, 200, parent);
    HWND lPwd = makeCtl(IDC_PG_LABEL_PWD, L"STATIC", L"密码:", SS_LEFT, 160, 118, 60, 20, parent);
    HWND ePwd = makeCtl(IDC_PG_PWD, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_PASSWORD, 225, 116, 170, 22, parent);
    HWND lPort = makeCtl(IDC_PG_LABEL_PORT, L"STATIC", L"端口:", SS_LEFT, 160, 146, 60, 20, parent);
    HWND ePort = makeCtl(IDC_PG_PORT, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER, 225, 144, 170, 22, parent);
    ui.pageControls.push_back(lUser);
    ui.pageControls.push_back(lPwd);
    ui.pageControls.push_back(lPort);
    ui.pageControls.push_back(eUser);
    ui.pageControls.push_back(ePwd);
    ui.pageControls.push_back(ePort);

    // pre-fill with current settings (password left blank: never round-trip
    // the stored secret through the UI; the user types it when operating)
    SetWindowTextW(eUser, pgUser().c_str());
    SetWindowTextW(ePort, pgPort().c_str());
    SetWindowTextW(ePwd, L"");

    HWND info = makeCtl(IDC_PG_INFO, L"STATIC", L"", SS_LEFT, 160, 178, 300, 90, parent);
    ui.pageControls.push_back(info);
}

static void initMyPage(HWND parent) {
    CompUI& ui = g_ui[(int)Comp::Mysql];
    // Same six-row layout as PostgreSQL: buttons left, fields and status right,
    // log edit below starts at y=280.
    HWND bInit = makeCtl(IDC_MY_BTN_INIT, L"BUTTON", L"初始化数据库", BS_PUSHBUTTON, 20, 88, 120, 26, parent);
    HWND bPwd = makeCtl(IDC_MY_BTN_PWD, L"BUTTON", L"修改密码", BS_PUSHBUTTON, 20, 120, 120, 26, parent);
    HWND bAddU = makeCtl(IDC_MY_BTN_ADDUSER, L"BUTTON", L"创建用户", BS_PUSHBUTTON, 20, 152, 120, 26, parent);
    HWND bDelU = makeCtl(IDC_MY_BTN_DELUSER, L"BUTTON", L"删除用户", BS_PUSHBUTTON, 20, 184, 120, 26, parent);
    HWND bBak = makeCtl(IDC_MY_BTN_BACKUP, L"BUTTON", L"备份数据库", BS_PUSHBUTTON, 20, 216, 120, 26, parent);
    HWND bRes = makeCtl(IDC_MY_BTN_RESTORE, L"BUTTON", L"还原数据库", BS_PUSHBUTTON, 20, 248, 120, 26, parent);
    ui.pageControls.push_back(bInit);
    ui.pageControls.push_back(bPwd);
    ui.pageControls.push_back(bAddU);
    ui.pageControls.push_back(bDelU);
    ui.pageControls.push_back(bBak);
    ui.pageControls.push_back(bRes);
    addTooltip(parent, bBak, L"用 mysqldump 备份全部数据库到 backup\\mysql-<版本>-<时间>.sql");
    addTooltip(parent, bRes, L"用 backup\\ 下的 mysqldump 备份覆盖当前数据库。可选择先初始化（重建数据目录）。危险操作，会二次确认");

    HWND lUser = makeCtl(IDC_MY_LABEL_USER, L"STATIC", L"账号:", SS_LEFT, 160, 90, 60, 20, parent);
    HWND eUser = makeCtl(IDC_MY_USER, WC_COMBOBOXW, L"", WS_CHILD | WS_VISIBLE | WS_BORDER |
                         CBS_DROPDOWN | WS_VSCROLL, 225, 88, 170, 200, parent);
    HWND lPwd = makeCtl(IDC_MY_LABEL_PWD, L"STATIC", L"密码:", SS_LEFT, 160, 118, 60, 20, parent);
    HWND ePwd = makeCtl(IDC_MY_PWD, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_PASSWORD, 225, 116, 170, 22, parent);
    HWND lPort = makeCtl(IDC_MY_LABEL_PORT, L"STATIC", L"端口:", SS_LEFT, 160, 146, 60, 20, parent);
    HWND ePort = makeCtl(IDC_MY_PORT, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER, 225, 144, 170, 22, parent);
    ui.pageControls.push_back(lUser);
    ui.pageControls.push_back(lPwd);
    ui.pageControls.push_back(lPort);
    ui.pageControls.push_back(eUser);
    ui.pageControls.push_back(ePwd);
    ui.pageControls.push_back(ePort);

    // pre-fill with current settings (password left blank: never round-trip
    // the stored secret through the UI; the user types it when operating)
    SetWindowTextW(eUser, (myUser() + L"@localhost").c_str());
    SetWindowTextW(ePort, mysqlPort().c_str());
    SetWindowTextW(ePwd, L"");

    HWND info = makeCtl(IDC_MY_INFO, L"STATIC", L"", SS_LEFT, 160, 178, 300, 90, parent);
    ui.pageControls.push_back(info);
}

static void initRedisPage(HWND parent) {
    CompUI& ui = g_ui[(int)Comp::Redis];
    HWND info = makeCtl(IDC_REDIS_INFO, L"STATIC", L"", SS_LEFT, 20, 90, 400, 160, parent);
    ui.pageControls.push_back(info);
}

static void initNodePage(HWND parent) {
    CompUI& ui = g_ui[(int)Comp::Nodejs];
    HWND lv = makeCtl(IDC_NODE_PM2_LIST, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_BORDER |
                      LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                      20, 82, 660, 120, parent);
    ui.pageControls.push_back(lv);
    ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
    LVCOLUMNW col = {0};
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.cx = 45;  col.pszText = (LPWSTR)L"ID"; ListView_InsertColumn(lv, 0, &col);
    col.cx = 150; col.pszText = (LPWSTR)L"名称"; ListView_InsertColumn(lv, 1, &col);
    col.cx = 200; col.pszText = (LPWSTR)L"状态"; ListView_InsertColumn(lv, 2, &col);
    col.cx = 70;  col.pszText = (LPWSTR)L"PID"; ListView_InsertColumn(lv, 3, &col);
    col.cx = 60;  col.pszText = (LPWSTR)L"存活"; ListView_InsertColumn(lv, 4, &col);
    col.cx = 60;  col.pszText = (LPWSTR)L"僵死"; ListView_InsertColumn(lv, 5, &col);
    col.cx = 75;  col.pszText = (LPWSTR)L"重启次数"; ListView_InsertColumn(lv, 6, &col);
    HWND bRefresh = makeCtl(IDC_NODE_BTN_REFRESH, L"BUTTON", L"刷新", BS_PUSHBUTTON, 20, 216, 100, 26, parent);
    HWND bRestartAll = makeCtl(IDC_NODE_BTN_RESTART_ALL, L"BUTTON", L"全部重启", BS_PUSHBUTTON, 130, 216, 100, 26, parent);
    HWND bDelete = makeCtl(IDC_NODE_BTN_DELETE, L"BUTTON", L"删除选中", BS_PUSHBUTTON, 240, 216, 100, 26, parent);
    ui.pageControls.push_back(bRefresh);
    ui.pageControls.push_back(bRestartAll);
    ui.pageControls.push_back(bDelete);
}

static void initPhpPage(HWND parent) {
    CompUI& ui = g_ui[(int)Comp::Php];
    // The common chrome above (one status dot, one version combo, one 启动) can
    // only express a single current version, which is not how PHP works here:
    // every installed version runs at once on its own FastCGI port. The list is
    // therefore the real view of the component, and the common 启动/停止 act on
    // all versions while the combo only picks the default for new sites.
    HWND lv = makeCtl(IDC_PHP_POOL_LIST, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_BORDER |
                      LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                      20, 82, 660, 120, parent);
    ui.pageControls.push_back(lv);
    ListView_SetExtendedListViewStyle(lv, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
    LVCOLUMNW col = {0};
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.cx = 90;  col.pszText = (LPWSTR)L"版本"; ListView_InsertColumn(lv, 0, &col);
    col.cx = 60;  col.pszText = (LPWSTR)L"进程数"; ListView_InsertColumn(lv, 1, &col);
    col.cx = 110; col.pszText = (LPWSTR)L"FastCGI 端口"; ListView_InsertColumn(lv, 2, &col);
    col.cx = 100; col.pszText = (LPWSTR)L"状态"; ListView_InsertColumn(lv, 3, &col);
    col.cx = 100; col.pszText = (LPWSTR)L"默认版本"; ListView_InsertColumn(lv, 4, &col);
    col.cx = 200; col.pszText = (LPWSTR)L"配置文件"; ListView_InsertColumn(lv, 5, &col);

    HWND bStart = makeCtl(IDC_PHP_BTN_START, L"BUTTON", L"启动选中", BS_PUSHBUTTON, 20, 216, 90, 26, parent);
    HWND bStop  = makeCtl(IDC_PHP_BTN_STOP,  L"BUTTON", L"停止选中", BS_PUSHBUTTON, 118, 216, 90, 26, parent);
    HWND bDef   = makeCtl(IDC_PHP_BTN_DEFAULT, L"BUTTON", L"设为默认", BS_PUSHBUTTON, 216, 216, 90, 26, parent);
    HWND bExt   = makeCtl(IDC_PHP_BTN_EXT,   L"BUTTON", L"扩展管理", BS_PUSHBUTTON, 314, 216, 90, 26, parent);
    ui.pageControls.push_back(bStart);
    ui.pageControls.push_back(bStop);
    ui.pageControls.push_back(bDef);
    ui.pageControls.push_back(bExt);
    addTooltip(parent, bDef, L"只影响新建 PHP 站点默认选中哪个版本；所有已安装版本始终一起运行");
    addTooltip(parent, bExt, L"勾选要启用的扩展，写入该版本的 php.ini 并重启它");

    // Worker count. Windows has no PHP-FPM, so this number is the whole
    // concurrency story for a version: N php-cgi processes on N consecutive
    // ports, round-robined by an nginx upstream.
    HWND lWorkers = makeCtl(IDC_PHP_LABEL_WORKERS, L"STATIC", L"选中版本进程数:", SS_LEFT, 420, 222, 110, 20, parent);
    HWND eWorkers = makeCtl(IDC_PHP_WORKERS, L"EDIT", L"1", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER | ES_AUTOHSCROLL, 534, 220, 50, 22, parent);
    ui.pageControls.push_back(lWorkers);
    ui.pageControls.push_back(eWorkers);
    addTooltip(parent, eWorkers, L"1-32。修改后点「启动选中」按新进程数重启该版本；站点配置会自动改指向对应的 upstream");

    HWND info = makeCtl(IDC_PHP_INFO, L"STATIC", L"", SS_LEFT, 20, 250, 660, 24, parent);
    ui.pageControls.push_back(info);
    // One honest sentence about the platform limit, so nobody reads a green
    // status light as "this scales".
    SetWindowTextW(info,
        L"Windows 无 PHP-FPM：单个 php-cgi 串行处理请求。进程数 >1 时 nginx 用 upstream 轮询多个端口。");
}

static void initCommonControls(HWND parent, Comp c) {
    CompUI& ui = g_ui[(int)c];
    ui.pageControls.clear();
    // status row (below the 30px tab strip)
    HWND dot = makeCtl(IDC_DOT, DOT_CLASS, L"", WS_CHILD | WS_VISIBLE, 14, 42, 16, 16, parent);
    HWND st = makeCtl(IDC_STATUS_TXT, L"STATIC", L"", SS_LEFT, 34, 40, 100, 20, parent);
    makeCtl(0, L"STATIC", L"版本:", SS_LEFT, 130, 40, 40, 20, parent);
    HWND combo = makeCtl(IDC_VER_COMBO, WC_COMBOBOXW, L"", WS_CHILD | WS_VISIBLE | WS_BORDER |
                         CBS_DROPDOWNLIST | WS_VSCROLL, 175, 38, 140, 200, parent);
    HWND bSwitch = makeCtl(IDC_BTN_SWITCH, L"BUTTON", L"切换版本", BS_PUSHBUTTON, 325, 38, 80, 24, parent);
    HWND bStart = makeCtl(IDC_BTN_START, L"BUTTON", L"启动", BS_PUSHBUTTON, 415, 38, 70, 24, parent);
    HWND bStop = makeCtl(IDC_BTN_STOP, L"BUTTON", L"停止", BS_PUSHBUTTON, 490, 38, 70, 24, parent);
    HWND bCfg = makeCtl(IDC_BTN_CFG, L"BUTTON", L"配置", BS_PUSHBUTTON, 570, 38, 70, 24, parent);
    HWND bData = makeCtl(IDC_BTN_DATA, L"BUTTON", L"数据目录", BS_PUSHBUTTON, 645, 38, 80, 24, parent);
    // Log 280..470 with the clear button at 476..500, so the taller window is
    // used instead of leaving a band of dead space under every component page.
    HWND bClearLog = makeCtl(IDC_BTN_CLEAR_LOG, L"BUTTON", L"清空日志", BS_PUSHBUTTON, 620, 476, 90, 24, parent);
    HWND log = makeCtl(IDC_LOG, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_MULTILINE |
                       ES_AUTOVSCROLL | ES_READONLY | WS_VSCROLL, 10, 280, 700, 190, parent);
    SendMessageW(log, WM_SETFONT, (WPARAM)g_monoFont, TRUE);

    ui.dot = dot; ui.statusTxt = st; ui.verCombo = combo;
    ui.btnSwitch = bSwitch; ui.btnStart = bStart; ui.btnStop = bStop;
    ui.btnCfg = bCfg; ui.btnData = bData; ui.logEdit = log;

    ui.pageControls.push_back(dot);
    ui.pageControls.push_back(st);
    ui.pageControls.push_back(combo);
    ui.pageControls.push_back(bSwitch);
    ui.pageControls.push_back(bStart);
    ui.pageControls.push_back(bStop);
    ui.pageControls.push_back(bCfg);
    ui.pageControls.push_back(bData);
    ui.pageControls.push_back(bClearLog);
    ui.pageControls.push_back(log);
}

// ---- inline field helpers (values come from the pg page, not popups) ----

static std::wstring pgEditText(int id) {
    wchar_t buf[512];
    GetDlgItemTextW(g_main, id, buf, 512);
    return std::wstring(buf);
}

static void pgOpInit() {
    std::wstring user = pgEditText(IDC_PG_USER);
    if (user.empty()) user = L"postgres";
    std::wstring pwd = pgEditText(IDC_PG_PWD);
    std::wstring port = pgEditText(IDC_PG_PORT);
    if (port.empty()) port = L"5432";
    // Quick probe: compStatus() may spawn helper processes (redis-cli / pm2) and
    // this runs on the UI thread, where a synchronous capture freezes the window.
    ComponentStatus st = compStatusQuick(Comp::Postgresql);
    runAsync(Comp::Postgresql, L"初始化数据库", [st, user, pwd, port](std::wstring& err) {
        return pgInit(Comp::Postgresql, st.currentVersion, user, pwd, port, err);
    });
}

static void pgOpPwd() {
    std::wstring user = pgEditText(IDC_PG_USER);
    if (user.empty()) user = pgUser();
    std::wstring pwd = pgEditText(IDC_PG_PWD);
    if (pwd.empty()) { logAppend(Comp::Postgresql, L"请填写新密码"); return; }
    runAsync(Comp::Postgresql, L"修改密码", [user, pwd](std::wstring& err) {
        return pgChangePassword(Comp::Postgresql, user, pwd, err);
    });
}

static void pgOpAddUser() {
    std::wstring user = pgEditText(IDC_PG_USER);
    if (user.empty()) { logAppend(Comp::Postgresql, L"请填写用户名"); return; }
    std::wstring pwd = pgEditText(IDC_PG_PWD);
    if (pwd.empty()) { logAppend(Comp::Postgresql, L"请填写密码"); return; }
    runAsync(Comp::Postgresql, L"创建用户", [user, pwd](std::wstring& err) {
        return pgCreateUser(Comp::Postgresql, user, pwd, err);
    });
}

static void pgOpDelUser() {
    std::wstring user = pgEditText(IDC_PG_USER);
    if (user.empty()) { logAppend(Comp::Postgresql, L"请填写用户名"); return; }
    runAsync(Comp::Postgresql, L"删除用户", [user](std::wstring& err) {
        return pgDropUser(Comp::Postgresql, user, err);
    });
}

static void pgOpBackup() {
    runAsync(Comp::Postgresql, L"备份数据库", [](std::wstring& err) {
        std::wstring file;
        bool ok = pgBackup(Comp::Postgresql, file, err);
        if (ok) err = L"已保存到 " + file;
        return ok;
    });
}

// ---- inline field helpers (values come from the mysql page, not popups) ----

static std::wstring myEditText(int id) {
    wchar_t buf[512];
    GetDlgItemTextW(g_main, id, buf, 512);
    return std::wstring(buf);
}

static void myOpInit() {
    // The installer-level user is always root@localhost; the field is shown
    // for symmetry with PostgreSQL but is not a choice here.
    std::wstring pwd = myEditText(IDC_MY_PWD);
    std::wstring port = myEditText(IDC_MY_PORT);
    if (port.empty()) port = L"3306";
    ComponentStatus st = compStatusQuick(Comp::Mysql);
    runAsync(Comp::Mysql, L"初始化数据库", [st, pwd, port](std::wstring& err) {
        return myInit(Comp::Mysql, st.currentVersion, pwd, port, err);
    });
}

static void myOpPwd() {
    std::wstring user = myEditText(IDC_MY_USER);
    if (user.empty()) user = myUser() + L"@localhost";
    std::wstring pwd = myEditText(IDC_MY_PWD);
    if (pwd.empty()) { logAppend(Comp::Mysql, L"请填写新密码"); return; }
    runAsync(Comp::Mysql, L"修改密码", [user, pwd](std::wstring& err) {
        return myChangePassword(Comp::Mysql, user, pwd, err);
    });
}

static void myOpAddUser() {
    std::wstring user = myEditText(IDC_MY_USER);
    if (user.empty()) { logAppend(Comp::Mysql, L"请填写用户名"); return; }
    std::wstring pwd = myEditText(IDC_MY_PWD);
    if (pwd.empty()) { logAppend(Comp::Mysql, L"请填写密码"); return; }
    runAsync(Comp::Mysql, L"创建用户", [user, pwd](std::wstring& err) {
        return myCreateUser(Comp::Mysql, user, pwd, err);
    });
}

static void myOpDelUser() {
    std::wstring user = myEditText(IDC_MY_USER);
    if (user.empty()) { logAppend(Comp::Mysql, L"请填写用户名"); return; }
    runAsync(Comp::Mysql, L"删除用户", [user](std::wstring& err) {
        return myDropUser(Comp::Mysql, user, err);
    });
}

static void myOpBackup() {
    runAsync(Comp::Mysql, L"备份数据库", [](std::wstring& err) {
        std::wstring file;
        bool ok = myBackup(Comp::Mysql, file, err);
        if (ok) err = L"已保存到 " + file;
        return ok;
    });
}

// ---- PostgreSQL restore dialog ----
// The dialog only collects intent (which dump, whether to rebuild first).
// dbRestoreOp owns the confirmation prompts and runs the work off-thread — a
// restore of a multi-hundred-MB dump takes minutes and must not block the UI.
// Shared by PostgreSQL and MySQL: the two flows are the same shape (pick dump,
// maybe rebuild, replay), and duplicating the dialog is how the pg and php
// helpers drifted apart before.

enum { IDC_PGR_FILE = 970, IDC_PGR_REINIT = 971, IDC_PGR_INFO = 972,
       IDC_PGR_GO = 973, IDC_PGR_CANCEL = 974 };

struct DbRestoreState {
    Comp comp = Comp::Postgresql;
    std::vector<std::wstring> files;   // backup\*.sql of this component, newest first
    std::wstring file;                 // full path; empty means the user backed out
    bool reinit = false;
};

static std::wstring fileStamp(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return L"";
    FILETIME ft = {};
    SYSTEMTIME st;
    if (!d.ftLastWriteTime.dwHighDateTime && !d.ftLastWriteTime.dwLowDateTime) return L"";
    ft.dwLowDateTime = d.ftLastWriteTime.dwLowDateTime;
    ft.dwHighDateTime = d.ftLastWriteTime.dwHighDateTime;
    if (!FileTimeToLocalFileTime(&ft, &ft) || !FileTimeToSystemTime(&ft, &st)) return L"";
    return wstrfmt(L"%04d-%02d-%02d %02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
}

static std::wstring humanSize(LONGLONG bytes) {
    if (bytes >= 1024 * 1024 * 1024)
        return wstrfmt(L"%.1f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    if (bytes >= 1024 * 1024)
        return wstrfmt(L"%.1f MB", (double)bytes / (1024.0 * 1024.0));
    return wstrfmt(L"%lld KB", (LONGLONG)(bytes / 1024));
}

static void dbrRefreshInfo(HWND hwnd, DbRestoreState& st) {
    HWND combo = GetDlgItem(hwnd, IDC_PGR_FILE);
    int idx = (int)SendMessageW(combo, CB_GETCURSEL, 0, 0);
    HWND info = GetDlgItem(hwnd, IDC_PGR_INFO);
    if (idx < 0 || idx >= (int)st.files.size()) {
        SetWindowTextW(info, L"请选择要还原的备份文件");
        return;
    }
    std::wstring full = joinPath(backupDir(), st.files[idx]);
    WIN32_FILE_ATTRIBUTE_DATA d = {};
    std::wstring size = L"";
    if (GetFileAttributesExW(full.c_str(), GetFileExInfoStandard, &d))
        size = humanSize(((LONGLONG)d.nFileSizeHigh << 32) | d.nFileSizeLow);
    std::wstring txt = L"文件: " + st.files[idx] + L"\r\n" +
                       L"时间: " + fileStamp(full) + L"    大小: " + size;
    if (SendMessageW(GetDlgItem(hwnd, IDC_PGR_REINIT), BM_GETCHECK, 0, 0) == BST_CHECKED) {
        txt += L"\r\n\r\n⚠ 将重建数据目录：当前所有数据库与角色都会被删除，";
        txt += L"且原数据目录会被移到一边（不删除），还原失败可自动回滚。";
        if (st.comp == Comp::Mysql)
            txt += L"\r\nMySQL 账号（含 root）以备份时的为准，可能与当前密码不同。";
    } else {
        txt += L"\r\n\r\n直接覆盖同名库。dump 里已存在的角色/数据库会跳过，";
        txt += L"还原不会删除备份中不存在的库。";
    }
    SetWindowTextW(info, txt.c_str());
}

static LRESULT CALLBACK DbRestoreProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DbRestoreState* st = (DbRestoreState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
        // The caller owns DbRestoreState and outlives the dialog, so it arrives
        // through lpCreateParams. WM_DESTROY must not free it.
        case WM_NCCREATE: {
            CREATESTRUCTW* cs = (CREATESTRUCTW*)lParam;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
            return TRUE;
        }
        case WM_CREATE: {
            if (!st) return -1;
            // Only this component's dumps: the backup folder is shared, and a
            // mysql dump replayed by mysql is not something a pg restore list
            // should offer.
            st->files = st->comp == Comp::Mysql ? myListBackups() : pgListBackups();
            makeCtl(0, L"STATIC", L"备份文件:", SS_LEFT, 16, 14, 80, 20, hwnd);
            HWND combo = makeCtl(IDC_PGR_FILE, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_BORDER |
                                 CBS_DROPDOWNLIST | WS_VSCROLL, 100, 12, 440, 240, hwnd);
            for (auto& f : st->files) {
                std::wstring label = fileStamp(joinPath(backupDir(), f)) + L"   " + f;
                SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)label.c_str());
            }
            if (st->files.empty()) {
                SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)L"（backup\\ 下没有该组件的 .sql 备份）");
                EnableWindow(combo, FALSE);
                EnableWindow(GetDlgItem(hwnd, IDC_PGR_GO), FALSE);
            } else {
                SendMessageW(combo, CB_SETCURSEL, 0, 0);
            }
            makeCtl(IDC_PGR_REINIT, L"BUTTON",
                    L"还原前初始化（重建数据目录，清空当前所有业务库与角色）",
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, 16, 268, 520, 22, hwnd);
            makeCtl(IDC_PGR_INFO, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, 16, 296, 530, 90, hwnd);
            makeCtl(IDC_PGR_GO, L"BUTTON", L"下一步…", BS_PUSHBUTTON, 360, 396, 100, 28, hwnd);
            makeCtl(IDC_PGR_CANCEL, L"BUTTON", L"取消", BS_PUSHBUTTON, 470, 396, 76, 28, hwnd);
            dbrRefreshInfo(hwnd, *st);
            return 0;
        }
        case WM_COMMAND: {
            if (!st) break;
            int id = LOWORD(wParam);
            if (id == IDC_PGR_CANCEL) { DestroyWindow(hwnd); return 0; }
            if (id == IDC_PGR_REINIT) {
                st->reinit = SendMessageW((HWND)lParam, BM_GETCHECK, 0, 0) == BST_CHECKED;
                dbrRefreshInfo(hwnd, *st);
                return 0;
            }
            if (id == IDC_PGR_GO) {
                int idx = (int)SendMessageW(GetDlgItem(hwnd, IDC_PGR_FILE), CB_GETCURSEL, 0, 0);
                if (idx < 0 || idx >= (int)st->files.size()) {
                    MessageBoxW(hwnd, L"请先选择要还原的备份文件。", L"还原数据库",
                                MB_OK | MB_ICONWARNING);
                    return 0;
                }
                st->file = joinPath(backupDir(), st->files[idx]);
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// Shared by both database components. The version key differs (ver.mysql vs
// ver.postgresql) and so does the restore implementation, but everything else
// — the prompts, the dialog, the off-thread run — is identical.
static void dbRestoreOp(Comp c) {
    std::wstring verKey = c == Comp::Mysql ? L"ver.mysql" : L"ver.postgresql";
    if (iniGet(verKey, L"").empty()) {
        logAppend(c, L"未选择版本，无法还原");
        return;
    }
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc = {0};
        wc.lpfnWndProc = DbRestoreProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"LNPPDbRestore";
        RegisterClassW(&wc);
        reg = true;
    }
    // A restore replaces the whole cluster. Say so before even opening the
    // dialog, and again below if the rebuild option is ticked.
    if (MessageBoxW(g_main,
            (L"「还原数据库」会用 backup\\ 下的备份覆盖当前的 " +
             std::wstring(compDisplay(c)) + L" 数据库。\r\n\r\n"
             L"被覆盖的数据不会留在数据库里。\r\n继续打开还原对话框？").c_str(),
            L"还原数据库", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
        return;

    DbRestoreState st;
    st.comp = c;
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"LNPPDbRestore", L"还原数据库",
                               WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_SIZEBOX,
                               0, 0, 562, 462, g_main, nullptr, GetModuleHandleW(nullptr), &st);
    if (!dlg) return;
    centerOn(dlg, g_main);
    modal_loop(dlg, g_main);
    DestroyWindow(dlg);

    if (st.file.empty()) return;   // backed out

    // Second, sharper confirmation when the cluster is about to be rebuilt.
    if (st.reinit) {
        std::wstring msg =
            L"即将重建数据目录并还原：\r\n\r\n"
            L"  备份文件: " + st.file + L"\r\n"
            L"  目标版本: " + iniGet(verKey, L"") + L"\r\n\r\n"
            L"当前所有数据库与角色都会被删除。此操作不可撤销。\r\n"
            L"（原数据目录会移到 .before-restore-<时间戳> 保留，不删除）\r\n\r\n"
            L"确认继续？";
        if (MessageBoxW(g_main, msg.c_str(), L"危险操作：确认重建数据目录？",
                        MB_YESNO | MB_ICONERROR | MB_DEFBUTTON2) != IDYES)
            return;
    }

    std::wstring file = st.file;
    bool reinit = st.reinit;
    std::wstring name = reinit ? L"初始化并还原数据库" : L"还原数据库";
    runAsync(c, name, [c, file, reinit](std::wstring& err) {
        return c == Comp::Mysql ? myRestoreBackup(c, file, reinit, err)
                                : pgRestoreBackup(c, file, reinit, err);
    });
}

// load the pg user list in the background, then refresh the user combo
static void refreshPgUsers() {
    if (g_pgUsersBusy.exchange(true)) return;
    std::thread([]() {
        std::vector<std::wstring> users;
        std::wstring err;
        if (pgListUsers(users, err)) {
            std::lock_guard<std::mutex> lk(g_snapMtx);
            g_pgUsers = users;
            PostMessageW(g_main, WM_PG_USERS, 0, 0);
        }
        g_pgUsersBusy = false;
    }).detach();
}

// load the mysql account list in the background, then refresh the user combo
static void refreshMyUsers() {
    if (g_myUsersBusy.exchange(true)) return;
    std::thread([]() {
        std::vector<std::wstring> users;
        std::wstring err;
        if (myListUsers(users, err)) {
            std::lock_guard<std::mutex> lk(g_snapMtx);
            g_myUsers = users;
            PostMessageW(g_main, WM_MY_USERS, 0, 0);
        }
        g_myUsersBusy = false;
    }).detach();
}

// reset the nginx "add site" form after a successful add
static void clearNginxAddForm() {
    SetWindowTextW(GetDlgItem(g_main, IDC_NG_ADD_NAME), L"");
    SetWindowTextW(GetDlgItem(g_main, IDC_NG_ADD_DOMAIN), L"");
    SetWindowTextW(GetDlgItem(g_main, IDC_NG_ADD_PORT), L"80");
    SetWindowTextW(GetDlgItem(g_main, IDC_NG_ROOT), L"");
    SetWindowTextW(GetDlgItem(g_main, IDC_NG_CERT), L"");
    SetWindowTextW(GetDlgItem(g_main, IDC_NG_KEY), L"");
    SendMessageW(GetDlgItem(g_main, IDC_NG_SSL), BM_SETCHECK, BST_UNCHECKED, 0);
    for (int ctl : { IDC_NG_LABEL_CERT, IDC_NG_CERT, IDC_NG_BTN_CERT,
                     IDC_NG_LABEL_KEY, IDC_NG_KEY, IDC_NG_BTN_KEY }) {
        HWND c = GetDlgItem(g_main, ctl);
        if (c) ShowWindow(c, SW_HIDE);
    }
}

// ============================ About dialog ============================

static std::wstring appVersion() {
    static const std::wstring cached = []() {
    wchar_t exe[MAX_PATH];
    DWORD pathLen = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (pathLen == 0 || pathLen >= MAX_PATH) return std::wstring(L"1.0.0.0");
    DWORD handle = 0;
    DWORD size = GetFileVersionInfoSizeW(exe, &handle);
    if (size > 0) {
        std::vector<BYTE> data(size);
        if (GetFileVersionInfoW(exe, 0, size, data.data())) {
            VS_FIXEDFILEINFO* fi = nullptr;
            UINT len = 0;
            if (VerQueryValueW(data.data(), L"\\", (LPVOID*)&fi, &len) &&
                fi && len >= sizeof(VS_FIXEDFILEINFO) &&
                fi->dwSignature == VS_FFI_SIGNATURE) {
                return std::to_wstring(HIWORD(fi->dwFileVersionMS)) + L"." +
                       std::to_wstring(LOWORD(fi->dwFileVersionMS)) + L"." +
                       std::to_wstring(HIWORD(fi->dwFileVersionLS)) + L"." +
                       std::to_wstring(LOWORD(fi->dwFileVersionLS));
            }
        }
    }
    return std::wstring(L"1.0.0.0");
    }();
    return cached;
}

static void modal_loop(HWND dlg, HWND owner) {
    EnableWindow(owner, FALSE);
    ShowWindow(dlg, SW_SHOW);
    SetForegroundWindow(dlg);
    MSG msg;
    bool parentQuitting = false;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (msg.message == WM_QUIT) {
            // Don't re-post: the parent message loop owns the quit signal.
            // Remember it so we can hand control back to wWinMain instead
            // of swallowing the quit forever.
            parentQuitting = true;
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        if (!IsWindow(dlg)) break;
    }
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
    if (parentQuitting) PostQuitMessage((int)msg.wParam);
}

static void centerOn(HWND dlg, HWND owner) {
    RECT orc, drc;
    GetWindowRect(owner, &orc);
    GetWindowRect(dlg, &drc);
    int w = drc.right - drc.left, h = drc.bottom - drc.top;
    int x = orc.left + ((orc.right - orc.left) - w) / 2;
    int y = orc.top + ((orc.bottom - orc.top) - h) / 2;
    SetWindowPos(dlg, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// About dialog control ids (local range)
enum { IDC_AB_LINK = 950, IDC_AB_OK = 951 };

static LRESULT CALLBACK AboutProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            HWND t = CreateWindowExW(0, L"STATIC", L"LNPP 组件管理器", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                     20, 22, 300, 24, hwnd, (HMENU)0, GetModuleHandleW(nullptr), nullptr);
            SendMessageW(t, WM_SETFONT, (WPARAM)g_font, TRUE);
            std::wstring ver = L"版本: v" + appVersion();
            t = CreateWindowExW(0, L"STATIC", ver.c_str(), WS_CHILD | WS_VISIBLE,
                                20, 54, 300, 20, hwnd, (HMENU)0, GetModuleHandleW(nullptr), nullptr);
            SendMessageW(t, WM_SETFONT, (WPARAM)g_font, TRUE);
            std::wstring ab = L"作者: arbog";
            t = CreateWindowExW(0, L"STATIC", ab.c_str(), WS_CHILD | WS_VISIBLE,
                                20, 80, 300, 20, hwnd, (HMENU)0, GetModuleHandleW(nullptr), nullptr);
            SendMessageW(t, WM_SETFONT, (WPARAM)g_font, TRUE);
            // clickable GitHub link
            t = CreateWindowExW(0, L"STATIC", L"GitHub: https://github.com/arbog2/lnpp",
                                WS_CHILD | WS_VISIBLE | SS_NOTIFY,
                                20, 106, 300, 20, hwnd, (HMENU)IDC_AB_LINK, GetModuleHandleW(nullptr), nullptr);
            SendMessageW(t, WM_SETFONT, (WPARAM)g_linkFont, TRUE);
            // OK
            HWND ok = CreateWindowExW(0, L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                      130, 148, 90, 28, hwnd, (HMENU)IDC_AB_OK, GetModuleHandleW(nullptr), nullptr);
            SendMessageW(ok, WM_SETFONT, (WPARAM)g_font, TRUE);
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            int id = GetDlgCtrlID((HWND)lParam);
            if (id == IDC_AB_LINK) {
                SetTextColor((HDC)wParam, RGB(0, 102, 204));
                SetBkMode((HDC)wParam, TRANSPARENT);
                return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
            }
            break;
        }
        case WM_SETCURSOR: {
            if ((HWND)wParam == GetDlgItem(hwnd, IDC_AB_LINK)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        }
        case WM_COMMAND: {
            if (LOWORD(wParam) == IDC_AB_LINK && HIWORD(wParam) == STN_CLICKED) {
                ShellExecuteW(hwnd, L"open", L"https://github.com/arbog2/lnpp", nullptr, nullptr, SW_SHOWNORMAL);
                return 0;
            }
            if (LOWORD(wParam) == IDC_AB_OK) { DestroyWindow(hwnd); return 0; }
            break;
        }
        case WM_CLOSE: DestroyWindow(hwnd); return 0;
        case WM_DESTROY: return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void showAboutDialog(HWND owner) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc = {0};
        wc.lpfnWndProc = AboutProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"LNPPAbout";
        RegisterClassW(&wc);
        reg = true;
    }
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"LNPPAbout", L"关于",
                               WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 0, 360, 220,
                               owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!dlg) return;
    centerOn(dlg, owner);
    modal_loop(dlg, owner);
    DestroyWindow(dlg);
}

// ============================ PHP extension manager ============================
//
// Checkbox list over one version's ext\ directory. The rows are rendered into
// the list's text column with a [x]/[ ] prefix rather than using a state image
// list: it keeps the dialog to one image list (the shared one the dot control
// already creates) and the "missing dll" case is visible in the same row.

struct PhpExtState {
    std::wstring version;
    std::vector<PhpExtension> exts;
    std::vector<bool> want;
    HWND list = nullptr, info = nullptr;
    bool applied = false;
};

static std::wstring phpExtRowText(const PhpExtension& e, bool on) {
    std::wstring s = on ? L"[x] " : L"[ ] ";
    s += e.name;
    if (!e.loaded) s += L"   ← 缺少 " + e.dll + L"（该版本未附带）";
    return s;
}

static void phpExtRefresh(HWND hwnd) {
    PhpExtState* st = (PhpExtState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!st || !st->list) return;
    int prev = ListView_GetNextItem(st->list, -1, LVNI_SELECTED);
    ListView_DeleteAllItems(st->list);
    for (size_t i = 0; i < st->exts.size(); ++i) {
        LVITEMW item = {0};
        item.mask = LVIF_TEXT;
        item.iItem = (int)i;
        std::wstring row = phpExtRowText(st->exts[i], st->want[i]);
        item.pszText = (LPWSTR)row.c_str();
        int idx = ListView_InsertItem(st->list, &item);
        if (idx >= 0 && prev == (int)i)
            ListView_SetItemState(st->list, idx, LVIS_SELECTED | LVIS_FOCUSED,
                                  LVIS_SELECTED | LVIS_FOCUSED);
    }
    int onCount = 0, missing = 0;
    for (size_t i = 0; i < st->exts.size(); ++i) {
        if (st->want[i]) ++onCount;
        if (!st->exts[i].loaded) ++missing;
    }
    // Keep it to two short lines: the hint sits between the list and the
    // buttons, and anything longer gets clipped rather than pushing them apart.
    std::wstring info = L"共 " + std::to_wstring(st->exts.size()) + L" 个扩展，已启用 " +
                        std::to_wstring(onCount) + L" 个。点「应用」写入 php.ini 并重启 " +
                        st->version + L"。";
    if (missing)
        info = L"共 " + std::to_wstring(st->exts.size()) + L" 个扩展，已启用 " +
               std::to_wstring(onCount) + L" 个；其中 " + std::to_wstring(missing) +
               L" 个缺少 dll（多为 PECL 扩展，需自行安装 dll 后再勾选）。\r\n" +
               L"点「应用」写入 php.ini 并重启 " + st->version + L"。";
    SetWindowTextW(st->info, info.c_str());
}

static void phpExtToggle(HWND hwnd, int idx) {
    PhpExtState* st = (PhpExtState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!st || !st->list) return;
    // -1 means the click landed in blank space below the rows. Toggling the
    // still-selected row then looks like the list randomly flipped an entry.
    if (idx < 0 || idx >= (int)st->exts.size()) return;
    st->want[idx] = !st->want[idx];
    phpExtRefresh(hwnd);
}

static LRESULT CALLBACK PhpExtProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_NCCREATE: {
            // Grab the state here rather than in WM_CREATE: the pointer has to
            // be in place before any child control is created, and the state is
            // heap-allocated so a re-entered dialog cannot share state with a
            // previous one (a function-local `static` would).
            CREATESTRUCTW* cs = (CREATESTRUCTW*)lParam;
            PhpExtState* st = cs ? (PhpExtState*)cs->lpCreateParams : nullptr;
            if (!st) return FALSE;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)st);
            return TRUE;
        }
        case WM_CREATE: {
            // NB: WM_CREATE's lParam is the CREATESTRUCT, not our pointer — the
            // state was already picked up in WM_NCCREATE above. Reading lParam
            // directly here yielded a wild pointer and the next store through it
            // took the process down.
            PhpExtState* st = (PhpExtState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
            if (!st) return -1;
            RECT rc; GetClientRect(hwnd, &rc);
            // Lay out from the bottom edge upward. Each control used to be placed
            // independently as rc.bottom - N, so the button row (bottom-30) landed
            // inside the hint text block (bottom-52, 30px tall): the hint wraps
            // to two lines, and the buttons were drawn straight over the second
            // one. Deriving every y from the one above it makes overlap
            // impossible rather than merely unlikely.
            const int kPad = 10;      // edge margin
            const int kGap = 8;       // between list / hint / buttons
            const int kBtnH = 26;
            const int kInfoH = 56;    // two wrapped lines of hint text
            const int btnY = rc.bottom - kPad - kBtnH;
            const int infoY = btnY - kGap - kInfoH;
            const int listH = infoY - kGap - kPad;
            const int colW = rc.right - 2 * kPad;
            st->list = CreateWindowExW(0, WC_LISTVIEWW, L"",
                WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP |
                LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                kPad, kPad, colW, listH, hwnd,
                (HMENU)(INT_PTR)IDC_PHPX_LIST, GetModuleHandleW(nullptr), nullptr);
            if (st->list) {
                ListView_SetExtendedListViewStyle(st->list, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
                LVCOLUMNW col = {0};
                col.mask = LVCF_TEXT | LVCF_WIDTH;
                col.cx = colW - 8; col.pszText = (LPWSTR)L"扩展（点一行切换勾选）";
                ListView_InsertColumn(st->list, 0, &col);
            }
            st->info = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE,
                kPad, infoY, colW, kInfoH, hwnd,
                (HMENU)(INT_PTR)IDC_PHPX_INFO, GetModuleHandleW(nullptr), nullptr);
            HWND bApply = CreateWindowExW(0, L"BUTTON", L"应用并重启", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                rc.right - kPad - 200, btnY, 90, kBtnH, hwnd,
                (HMENU)(INT_PTR)IDC_PHPX_APPLY, GetModuleHandleW(nullptr), nullptr);
            CreateWindowExW(0, L"BUTTON", L"关闭", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                rc.right - kPad - 100, btnY, 90, kBtnH, hwnd,
                (HMENU)(INT_PTR)IDC_PHPX_CLOSE, GetModuleHandleW(nullptr), nullptr);
            SetFocus(bApply);
            phpExtRefresh(hwnd);
            return 0;
        }
        case WM_NOTIFY: {
            // NMLISTVIEW has no `code` member — that field is on the NMHDR
            // base, and LVN_KEYDOWN's iItem is -1 because a key press has no
            // point, so the toggle falls back to the current selection.
            NMHDR* nh = (NMHDR*)lParam;
            if (nh->idFrom != IDC_PHPX_LIST) break;
            NMLISTVIEW* nv = (NMLISTVIEW*)lParam;
            if (nh->code == NM_CLICK || nh->code == NM_DBLCLK) {
                phpExtToggle(hwnd, nv->iItem);
                return 0;
            }
            if (nh->code == LVN_KEYDOWN && wParam == VK_SPACE) {
                phpExtToggle(hwnd, nv->iItem);
                return 0;
            }
            if (nh->code == NM_RETURN) {
                phpExtToggle(hwnd, ListView_GetNextItem(nv->hdr.hwndFrom, -1, LVNI_SELECTED));
                return 0;
            }
            break;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == IDC_PHPX_CLOSE) { DestroyWindow(hwnd); return 0; }
            if (id == IDC_PHPX_APPLY) {
                PhpExtState* st = (PhpExtState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
                if (!st) return 0;
                // runAsync drops the call silently when the component is busy.
                // Closing the dialog anyway made "已应用" look like it worked
                // while nothing was written — and the ini write + restart both
                // take long enough that clicking 启动 then 应用 is easy to do.
                if (g_ui[(int)Comp::Php].busy) {
                    MessageBoxW(hwnd, L"PHP 正在执行其它操作（启动/停止/切换），扩展设置未写入。\n\n"
                                      L"请等该操作结束后再点「应用并重启」。",
                                L"扩展管理", MB_OK | MB_ICONWARNING);
                    return 0;
                }
                std::vector<std::wstring> wanted;
                for (size_t i = 0; i < st->exts.size(); ++i)
                    if (st->want[i]) wanted.push_back(st->exts[i].name);
                std::wstring ver = st->version;
                // Writing php.ini and restarting a php-cgi both take a moment
                // and must not run on the UI thread (see isUiThread's contract).
                runAsync(Comp::Php, L"应用 PHP " + ver + L" 扩展设置", [ver, wanted](std::wstring& err) {
                    int n = phpApplyExtensions(ver, wanted, err);
                    if (n < 0) return false;
                    // The ini is only read when php-cgi starts, so a live pool
                    // keeps the old extension set until it is restarted.
                    std::wstring serr;
                    if (phpRunning(ver)) {
                        phpStop(ver, serr);
                        if (!phpStart(ver, serr)) {
                            err = L"扩展已写入，但重启 PHP 失败: " + serr;
                            return false;
                        }
                    }
                    return true;
                });
                st->applied = true;
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        }
        case WM_CLOSE: DestroyWindow(hwnd); return 0;
        case WM_DESTROY: {
            // Heap-allocated state (see WM_NCCREATE): freeing here keeps two
            // dialogs from ever sharing one block, which a function-local
            // `static` would do if the dialog were ever re-entered.
            delete (PhpExtState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void showPhpExtDialog(HWND owner, const std::wstring& ver) {
    std::wstring err;
    std::vector<PhpExtension> exts = phpListExtensions(ver, err);
    if (exts.empty()) {
        MessageBoxW(owner, err.empty() ? L"该版本没有可用的扩展目录" : err.c_str(),
                    L"扩展管理", MB_OK | MB_ICONWARNING);
        return;
    }
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc = {0};
        wc.lpfnWndProc = PhpExtProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"LNPPPhpExt";
        RegisterClassW(&wc);
        reg = true;
    }
    // Heap-allocated: WM_NCCREATE adopts it and WM_DESTROY frees it, so two
    // dialogs can never share one block. The apply path copies the version and
    // the wanted set by value into the worker lambda, so nothing here is
    // touched after the window is gone.
    PhpExtState* st = new PhpExtState();
    st->version = ver;
    st->exts = exts;
    st->want.reserve(exts.size());
    for (const PhpExtension& e : exts) st->want.push_back(e.enabled);
    st->applied = false;

    std::wstring title = L"PHP " + ver + L" 扩展管理";
    // Tall enough that ~19 extensions show without scrolling; there are 40+.
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"LNPPPhpExt", title.c_str(),
                               WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 0, 560, 520,
                               owner, nullptr, GetModuleHandleW(nullptr), st);
    if (!dlg) { delete st; return; }   // WM_NCCREATE never ran, nothing freed it
    centerOn(dlg, owner);
    modal_loop(dlg, owner);
    DestroyWindow(dlg);
}

// ============================ Downloader dialog ============================

// The download list is a normal report-mode ListView. The last two columns are
// painted by us in NM_CUSTOMDRAW: a per-row action button and a per-row
// progress bar. A row owns its worker state, so several rows can download and
// install concurrently without stepping on each other's progress.
enum {
    DL_COL_COMPONENT = 0,
    DL_COL_ENTRY = 1,
    DL_COL_STATUS = 2,
    DL_COL_ACTION = 3,
    DL_COL_PROGRESS = 4,
};

enum class DlPhase : int {
    Idle = 0,
    Downloading,
    Verifying,
    Extracting,
    Installing,
    Done,
    Failed,
    Canceled,
};

struct DlRow {
    PkgItem item;
    Comp comp = Comp::Redis;
    // UI thread only: reflects the installed tree as last confirmed by the UI.
    bool installed = false;
    // Worker -> UI. Each field is independent because a paint or timer tick can
    // observe the worker between two atomic stores.
    std::atomic<int> phase{(int)DlPhase::Idle};
    std::atomic<DWORD> done{0};
    std::atomic<DWORD> total{0};
    std::atomic<bool> cancel{false};
    std::mutex textMtx;
    std::wstring error;
    // UI thread only.
    int seenPhase = (int)DlPhase::Idle;
    ULONGLONG startedTick = 0;
};

struct DlState {
    HWND list = nullptr, btnClose = nullptr, statusTxt = nullptr;
    std::vector<std::shared_ptr<DlRow>> rows;
    std::wstring notice;
    std::wstring lastSummary;
};

// dl control ids (local range)
enum { IDC_DL_LIST = 960, IDC_DL_CLOSE = 963 };
enum { DL_TIMER_REFRESH = 1 };

static bool dlIsActive(int phase) {
    return phase >= (int)DlPhase::Downloading && phase <= (int)DlPhase::Installing;
}

static Comp dlCompFromName(const std::wstring& name) {
    return name == L"nginx" ? Comp::Nginx :
           name == L"nodejs" ? Comp::Nodejs :
           name == L"postgresql" ? Comp::Postgresql :
           name == L"php" ? Comp::Php :
           name == L"mysql" ? Comp::Mysql : Comp::Redis;
}

static DlPhase dlStageToPhase(const std::wstring& stage) {
    if (stage == L"下载中") return DlPhase::Downloading;
    if (stage == L"校验中") return DlPhase::Verifying;
    if (stage == L"解压中") return DlPhase::Extracting;
    if (stage == L"安装中") return DlPhase::Installing;
    if (stage == L"完成") return DlPhase::Done;
    return DlPhase::Installing;
}

static std::wstring dlStatusText(const std::shared_ptr<DlRow>& row, int phase) {
    switch ((DlPhase)phase) {
        case DlPhase::Idle: return row->installed ? L"已安装" : L"未安装";
        case DlPhase::Downloading: return L"下载中";
        case DlPhase::Verifying: return L"校验中";
        case DlPhase::Extracting: return L"解压中";
        case DlPhase::Installing: return L"安装中";
        case DlPhase::Done: return L"安装完成";
        case DlPhase::Failed: return L"失败";
        case DlPhase::Canceled: return L"已取消";
    }
    return L"";
}

static std::wstring dlActionText(const std::shared_ptr<DlRow>& row, int phase) {
    if (phase == (int)DlPhase::Done || (phase == (int)DlPhase::Idle && row->installed))
        return L"已安装";
    if (dlIsActive(phase))
        return row->cancel.load() ? L"取消中" : L"取消";
    if (phase == (int)DlPhase::Failed || phase == (int)DlPhase::Canceled)
        return L"重试";
    return L"下载";
}

static void dlUpdateRowLabel(DlState& st, size_t rowIndex, int phase) {
    if (rowIndex >= st.rows.size()) return;
    const std::shared_ptr<DlRow>& row = st.rows[rowIndex];
    std::wstring status = dlStatusText(row, phase);
    std::wstring action = dlActionText(row, phase);
    ListView_SetItemText(st.list, (int)rowIndex, DL_COL_STATUS, (LPWSTR)status.c_str());
    ListView_SetItemText(st.list, (int)rowIndex, DL_COL_ACTION, (LPWSTR)action.c_str());
}

static void dlPopulate(DlState& st) {
    ListView_DeleteAllItems(st.list);
    st.rows.clear();
    std::wstring err;
    auto secs = pkgsParseConf(err);
    if (secs.empty()) { SetWindowTextW(st.statusTxt, err.c_str()); return; }
    for (auto& s : secs) {
        for (auto& it : s.items) {
            auto row = std::make_shared<DlRow>();
            row->item = it;
            row->comp = dlCompFromName(it.comp);
            row->installed = compVersionUsable(row->comp, it.ver);
            st.rows.push_back(row);
        }
    }
    for (size_t i = 0; i < st.rows.size(); ++i) {
        auto& row = st.rows[i];
        auto& it = row->item;
        LVITEMW vi = {0};
        vi.mask = LVIF_TEXT;
        vi.iItem = (int)i;
        vi.pszText = (LPWSTR)it.comp.c_str();
        ListView_InsertItem(st.list, &vi);
        ListView_SetItemText(st.list, (int)i, DL_COL_ENTRY, (LPWSTR)it.name.c_str());
        dlUpdateRowLabel(st, i, (int)DlPhase::Idle);
    }
}

static DlState* dlState(HWND hwnd) { return (DlState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA); }

static void dlRefreshSummary(DlState& st) {
    int active = 0, installed = 0, failed = 0, canceled = 0;
    for (const auto& row : st.rows) {
        int phase = row->phase.load();
        if (dlIsActive(phase)) ++active;
        else if (phase == (int)DlPhase::Failed) ++failed;
        else if (phase == (int)DlPhase::Canceled) ++canceled;
        if (row->installed || phase == (int)DlPhase::Done) ++installed;
    }
    std::wstring text;
    if (active > 0) {
        text = L"正在下载/安装 " + std::to_wstring(active) +
               L" 个组件（可同时下载多个；关闭窗口会取消进行中的任务）";
    } else {
        text = L"共 " + std::to_wstring(st.rows.size()) + L" 个条目，已安装 " +
               std::to_wstring(installed) + L" 个";
        if (failed > 0) text += L"，失败 " + std::to_wstring(failed) + L" 个";
        if (canceled > 0) text += L"，已取消 " + std::to_wstring(canceled) + L" 个";
    }
    if (!st.notice.empty()) text += L"  |  " + st.notice;
    if (text != st.lastSummary) {
        st.lastSummary = text;
        SetWindowTextW(st.statusTxt, text.c_str());
    }
}

static void dlActivate(HWND hwnd, size_t rowIndex) {
    DlState* st = dlState(hwnd);
    if (!st || rowIndex >= st->rows.size()) return;
    std::shared_ptr<DlRow> row = st->rows[rowIndex];
    int phase = row->phase.load();

    if (dlIsActive(phase)) {
        if (row->cancel.load()) return;
        // A double-click sends NM_CLICK/NM_DBLCLK (and sometimes a trailing
        // NM_CLICK). Never let the second half of an eager double-click turn
        // the freshly started job's "取消" button into an accidental cancel.
        ULONGLONG guard = GetDoubleClickTime();
        if (guard < 400) guard = 400;
        if (GetTickCount64() - row->startedTick < guard) return;
        row->cancel.store(true);
        st->notice = L"正在取消: " + row->item.name;
        dlRefreshSummary(*st);
        InvalidateRect(st->list, nullptr, FALSE);
        return;
    }

    if (row->installed || phase == (int)DlPhase::Done) return;
    if (compVersionUsable(row->comp, row->item.ver)) {
        row->installed = true;
        row->phase.store((int)DlPhase::Idle);
        row->seenPhase = (int)DlPhase::Idle;
        dlUpdateRowLabel(*st, rowIndex, (int)DlPhase::Idle);
        st->notice = L"该版本已安装: " + row->item.name;
        dlRefreshSummary(*st);
        InvalidateRect(st->list, nullptr, FALSE);
        return;
    }
    // Two rows can describe the same component/version. One worker per target
    // keeps the two jobs from deleting or replacing each other's output tree.
    for (size_t j = 0; j < st->rows.size(); ++j) {
        if (j == rowIndex) continue;
        const std::shared_ptr<DlRow>& other = st->rows[j];
        if (dlIsActive(other->phase.load()) && other->comp == row->comp &&
            other->item.ver == row->item.ver) {
            st->notice = L"该版本正在下载: " + row->item.name;
            dlRefreshSummary(*st);
            return;
        }
    }

    {
        std::lock_guard<std::mutex> lk(row->textMtx);
        row->error.clear();
    }
    row->cancel.store(false);
    row->done.store(0);
    row->total.store(0);
    row->phase.store((int)DlPhase::Downloading);
    row->startedTick = GetTickCount64();
    st->notice = L"开始下载: " + row->item.name;

    try {
        std::thread([row]() {
            auto prog = [row](const std::wstring& stage, DWORD done, DWORD total) {
                // Only atomics here: pkgsDownload calls us for every received
                // chunk. Painting/timer code reads this row's own snapshot.
                row->total.store(total);
                row->done.store(done);
                row->phase.store((int)dlStageToPhase(stage));
            };
            std::wstring err;
            bool ok = pkgsInstall(row->item, prog, &row->cancel, err);
            if (ok) {
                row->phase.store((int)DlPhase::Done);
                return;
            }
            if (row->cancel.load() || err == L"已取消") {
                row->phase.store((int)DlPhase::Canceled);
                return;
            }
            {
                std::lock_guard<std::mutex> lk(row->textMtx);
                row->error = err.empty() ? L"未知错误" : err;
            }
            row->phase.store((int)DlPhase::Failed);
        }).detach();
    } catch (...) {
        {
            std::lock_guard<std::mutex> lk(row->textMtx);
            row->error = L"无法创建下载线程";
        }
        row->phase.store((int)DlPhase::Failed);
    }
    dlRefreshSummary(*st);
    InvalidateRect(st->list, nullptr, FALSE);
}

static void dlPoll(HWND hwnd) {
    DlState* st = dlState(hwnd);
    if (!st) return;
    bool repaint = false, anyFinished = false;
    for (size_t i = 0; i < st->rows.size(); ++i) {
        const std::shared_ptr<DlRow>& row = st->rows[i];
        int phase = row->phase.load();
        if (phase != row->seenPhase) {
            row->seenPhase = phase;
            dlUpdateRowLabel(*st, i, phase);
            repaint = true;
            if (phase == (int)DlPhase::Done) {
                row->installed = true;
                st->notice = L"安装完成: " + row->item.name;
                ovLogAppend(L"组件下载安装完成: " + row->item.name);
                anyFinished = true;
            } else if (phase == (int)DlPhase::Failed) {
                std::wstring err;
                {
                    std::lock_guard<std::mutex> lk(row->textMtx);
                    err = row->error;
                }
                if (err.empty()) err = L"未知错误";
                st->notice = L"失败: " + row->item.name + L" — " + err;
                ovLogAppend(L"组件下载失败: " + row->item.name + L" (" + err + L")");
                anyFinished = true;
            } else if (phase == (int)DlPhase::Canceled) {
                st->notice = L"已取消: " + row->item.name;
                ovLogAppend(L"组件下载已取消: " + row->item.name);
            }
        }
        if (dlIsActive(phase)) repaint = true;
    }
    if (repaint) InvalidateRect(st->list, nullptr, FALSE);
    dlRefreshSummary(*st);
    if (anyFinished) {
        refreshOverview();
        kickStatusPoll();
        kickPm2Poll();
    }
}

static void dlLayout(DlState& st, int w, int h) {
    const int margin = 16, gap = 12, btnH = 30, btnW = 106;
    int listW = (std::max)(200, w - margin * 2);
    int listH = (std::max)(100, h - 86);
    int footerY = (std::max)(12 + listH + gap, h - 56);
    if (st.list) MoveWindow(st.list, margin, 12, listW, listH, TRUE);
    if (st.btnClose) MoveWindow(st.btnClose, w - margin - btnW, footerY, btnW, btnH, TRUE);
    if (st.statusTxt) {
        int statusW = (std::max)(100, w - margin * 3 - btnW);
        MoveWindow(st.statusTxt, margin, footerY + 4, statusW, 22, TRUE);
    }
}

static void dlDrawButton(HDC hdc, const RECT& cell, const std::wstring& label, int kind) {
    RECT r = cell;
    InflateRect(&r, -8, -3);
    if (r.right - r.left < 12 || r.bottom - r.top < 8) return;
    COLORREF fill, border, text;
    if (kind == 0) {             // installed / disabled
        fill = RGB(232, 235, 239); border = RGB(190, 197, 206); text = RGB(112, 120, 130);
    } else if (kind == 2) {      // cancel
        fill = RGB(196, 43, 28); border = RGB(150, 28, 18); text = RGB(255, 255, 255);
    } else {                     // download / retry
        fill = RGB(0, 110, 205); border = RGB(0, 82, 160); text = RGB(255, 255, 255);
    }
    HBRUSH fillBrush = CreateSolidBrush(fill);
    if (fillBrush) { FillRect(hdc, &r, fillBrush); DeleteObject(fillBrush); }
    HBRUSH borderBrush = CreateSolidBrush(border);
    if (borderBrush) { FrameRect(hdc, &r, borderBrush); DeleteObject(borderBrush); }
    HFONT oldFont = (HFONT)SelectObject(hdc, g_font);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, text);
    DrawTextW(hdc, label.c_str(), -1, &r,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    if (oldFont) SelectObject(hdc, oldFont);
}

static void dlDrawProgress(HDC hdc, const RECT& cell, const std::shared_ptr<DlRow>& row,
                           bool selected) {
    int phase = row->phase.load();
    DWORD done = row->done.load(), total = row->total.load();
    bool installed = phase == (int)DlPhase::Done ||
                     (phase == (int)DlPhase::Idle && row->installed);
    bool indeterminate = false;
    bool showFill = false;
    int pct = 0;
    std::wstring label;
    COLORREF fillColor = RGB(0, 120, 215);
    COLORREF textColor = selected ? RGB(255, 255, 255) : RGB(35, 45, 58);

    if (installed) {
        label = L"100%"; pct = 100; showFill = true;
        fillColor = RGB(40, 167, 69);
        if (!selected) textColor = RGB(24, 116, 56);
    } else if (phase == (int)DlPhase::Idle) {
        label = L"—";
        if (!selected) textColor = RGB(125, 134, 145);
    } else if (dlIsActive(phase)) {
        fillColor = phase == (int)DlPhase::Verifying ? RGB(111, 66, 193) :
                    phase == (int)DlPhase::Extracting ? RGB(230, 126, 34) :
                    phase == (int)DlPhase::Installing ? RGB(0, 150, 136) : RGB(0, 120, 215);
        if (total > 0) {
            unsigned long long p = (unsigned long long)done * 100ull / total;
            if (p > 100) p = 100;
            pct = (int)p;
            label = std::to_wstring(pct) + L"%";
            showFill = pct > 0;
        } else {
            label = L"处理中";
            indeterminate = true;
        }
    } else if (phase == (int)DlPhase::Failed) {
        label = L"失败"; pct = 100; showFill = true;
        fillColor = RGB(207, 34, 46);
        if (!selected) textColor = RGB(180, 30, 40);
    } else if (phase == (int)DlPhase::Canceled) {
        label = L"已取消";
        if (total > 0 && done > 0) {
            unsigned long long p = (unsigned long long)done * 100ull / total;
            if (p > 100) p = 100;
            pct = (int)p; showFill = pct > 0;
        }
        fillColor = RGB(217, 119, 6);
        if (!selected) textColor = RGB(154, 83, 5);
    }

    RECT track = { cell.left + 8, cell.top + 5, cell.right - 64, cell.bottom - 5 };
    if (track.right - track.left < 40) track.right = track.left + 40;
    if (track.bottom <= track.top + 2) { track.top = cell.top + 3; track.bottom = cell.bottom - 3; }
    RECT labelRc = { track.right + 6, cell.top, cell.right - 8, cell.bottom };

    COLORREF trackColor = selected ? RGB(220, 230, 242) : RGB(231, 235, 241);
    HBRUSH trackBrush = CreateSolidBrush(trackColor);
    if (trackBrush) { FillRect(hdc, &track, trackBrush); DeleteObject(trackBrush); }
    HBRUSH borderBrush = CreateSolidBrush(RGB(165, 176, 190));
    if (borderBrush) { FrameRect(hdc, &track, borderBrush); DeleteObject(borderBrush); }

    RECT inner = { track.left + 1, track.top + 1, track.right - 1, track.bottom - 1 };
    int innerW = inner.right - inner.left;
    if (innerW > 0 && inner.bottom > inner.top) {
        RECT fill = { inner.left, inner.top, inner.left, inner.bottom };
        if (indeterminate) {
            int segW = (std::min)(innerW, (std::max)(18, innerW / 4));
            int travel = (std::max)(1, innerW - segW);
            unsigned long long tick = GetTickCount64() / 14;
            int cycle = (int)(tick % (unsigned long long)(travel * 2));
            int offset = cycle <= travel ? cycle : travel * 2 - cycle;
            fill.left += offset;
            fill.right = fill.left + segW;
        } else if (showFill) {
            int fillW = innerW * pct / 100;
            if (fillW < 1 && pct > 0) fillW = 1;
            fill.right = fill.left + fillW;
        }
        if (fill.right > fill.left) {
            HBRUSH fillBrush = CreateSolidBrush(fillColor);
            if (fillBrush) { FillRect(hdc, &fill, fillBrush); DeleteObject(fillBrush); }
        }
    }

    HFONT oldFont = (HFONT)SelectObject(hdc, g_font);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, textColor);
    DrawTextW(hdc, label.c_str(), -1, &labelRc,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    if (oldFont) SelectObject(hdc, oldFont);
}

static LRESULT dlCustomDraw(DlState* st, NMLVCUSTOMDRAW* cd) {
    DWORD stage = cd->nmcd.dwDrawStage;
    if (stage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
    if (stage == CDDS_ITEMPREPAINT) return CDRF_NOTIFYSUBITEMDRAW;
    if (stage != (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) return CDRF_DODEFAULT;

    int item = (int)cd->nmcd.dwItemSpec;
    int col = cd->iSubItem;
    if (item < 0 || item >= (int)st->rows.size()) return CDRF_DODEFAULT;
    if (col != DL_COL_ACTION && col != DL_COL_PROGRESS) return CDRF_DODEFAULT;

    RECT cell = {0};
    cell.left = col;
    if (!ListView_GetSubItemRect(st->list, item, col, LVIR_BOUNDS, &cell))
        return CDRF_DODEFAULT;

    bool selected = (ListView_GetItemState(st->list, item, LVIS_SELECTED) & LVIS_SELECTED) != 0;
    COLORREF bg = selected
                    ? (GetFocus() == st->list ? GetSysColor(COLOR_HIGHLIGHT) : RGB(217, 224, 235))
                    : GetSysColor(COLOR_WINDOW);
    HDC hdc = cd->nmcd.hdc;
    HBRUSH bgBrush = CreateSolidBrush(bg);
    if (bgBrush) { FillRect(hdc, &cell, bgBrush); DeleteObject(bgBrush); }

    int saved = SaveDC(hdc);
    const std::shared_ptr<DlRow>& row = st->rows[item];
    if (col == DL_COL_ACTION) {
        int phase = row->phase.load();
        std::wstring label = dlActionText(row, phase);
        int kind = 1;
        if (phase == (int)DlPhase::Done || (phase == (int)DlPhase::Idle && row->installed) ||
            (dlIsActive(phase) && row->cancel.load())) kind = 0;
        else if (dlIsActive(phase)) kind = 2;
        dlDrawButton(hdc, cell, label, kind);
    } else {
        dlDrawProgress(hdc, cell, row, selected);
    }
    RestoreDC(hdc, saved);
    return CDRF_SKIPDEFAULT;
}

static LRESULT CALLBACK DownloaderProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DlState* st = dlState(hwnd);
    switch (msg) {
        case WM_CREATE: {
            st = new DlState();
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)st);
            makeCtl(IDC_DL_LIST, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_BORDER |
                    LVS_REPORT | LVS_SHOWSELALWAYS | LVS_SHAREIMAGELISTS, 16, 12, 772, 355, hwnd);
            st->list = GetDlgItem(hwnd, IDC_DL_LIST);
            ListView_SetExtendedListViewStyle(st->list, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES |
                                               LVS_EX_DOUBLEBUFFER);
            LVCOLUMNW col = {0};
            col.mask = LVCF_TEXT | LVCF_WIDTH;
            col.cx = 88;  col.pszText = (LPWSTR)L"组件"; ListView_InsertColumn(st->list, DL_COL_COMPONENT, &col);
            col.cx = 230; col.pszText = (LPWSTR)L"条目"; ListView_InsertColumn(st->list, DL_COL_ENTRY, &col);
            col.cx = 105; col.pszText = (LPWSTR)L"状态"; ListView_InsertColumn(st->list, DL_COL_STATUS, &col);
            col.cx = 92;  col.pszText = (LPWSTR)L"下载"; ListView_InsertColumn(st->list, DL_COL_ACTION, &col);
            col.cx = 250; col.pszText = (LPWSTR)L"进度"; ListView_InsertColumn(st->list, DL_COL_PROGRESS, &col);

            st->statusTxt = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE |
                                            SS_LEFT | SS_CENTERIMAGE | SS_ENDELLIPSIS,
                                            16, 385, 650, 22, hwnd, nullptr,
                                            GetModuleHandleW(nullptr), nullptr);
            SendMessageW(st->statusTxt, WM_SETFONT, (WPARAM)g_font, TRUE);
            st->btnClose = makeCtl(IDC_DL_CLOSE, L"BUTTON", L"关闭", BS_PUSHBUTTON,
                                    682, 381, 106, 30, hwnd);

            dlPopulate(*st);
            RECT rc;
            GetClientRect(hwnd, &rc);
            dlLayout(*st, rc.right - rc.left, rc.bottom - rc.top);
            dlRefreshSummary(*st);
            SetTimer(hwnd, DL_TIMER_REFRESH, 80, nullptr);
            return 0;
        }
        case WM_SIZE: {
            if (st) dlLayout(*st, LOWORD(lParam), HIWORD(lParam));
            return 0;
        }
        case WM_TIMER: {
            if (st && wParam == DL_TIMER_REFRESH) {
                dlPoll(hwnd);
                return 0;
            }
            break;
        }
        case WM_COMMAND: {
            switch (LOWORD(wParam)) {
                case IDC_DL_CLOSE: {
                    DestroyWindow(hwnd);
                    break;
                }
            }
            return 0;
        }
        case WM_NOTIFY: {
            NMHDR* nh = (NMHDR*)lParam;
            if (!st || !nh || nh->hwndFrom != st->list) break;
            if (nh->code == NM_CUSTOMDRAW)
                return dlCustomDraw(st, (NMLVCUSTOMDRAW*)nh);
            if (nh->code == NM_CLICK) {
                NMITEMACTIVATE* ia = (NMITEMACTIVATE*)nh;
                if (ia->iItem >= 0 && ia->iItem < (int)st->rows.size() &&
                    ia->ptAction.x != -1 && ia->ptAction.y != -1) {
                    RECT cell = {0};
                    cell.left = DL_COL_ACTION;
                    if (ListView_GetSubItemRect(st->list, ia->iItem, DL_COL_ACTION,
                                                LVIR_BOUNDS, &cell) &&
                        PtInRect(&cell, ia->ptAction)) {
                        dlActivate(hwnd, (size_t)ia->iItem);
                    }
                }
                return 0;
            }
            // Deliberately ignore NM_DBLCLK: the first click already starts a
            // download, and the second must not toggle the new "取消" button.
            if (nh->code == NM_DBLCLK) return 0;
            break;
        }
        case WM_CLOSE: {
            DestroyWindow(hwnd);
            return 0;
        }
        case WM_DESTROY: {
            KillTimer(hwnd, DL_TIMER_REFRESH);
            if (st) {
                // Closing cancels every in-flight job. Workers hold shared_ptr
                // to their DlRow and cancel work asynchronously; nothing in a
                // worker points at this window or at DlState after this point.
                for (const auto& row : st->rows)
                    if (dlIsActive(row->phase.load())) row->cancel.store(true);
                delete st;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            }
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void showDownloaderDialog(HWND owner) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc = {0};
        wc.lpfnWndProc = DownloaderProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"LNPPDownloader";
        RegisterClassW(&wc);
        reg = true;
    }
    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"LNPPDownloader", L"下载组件",
                               WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_SIZEBOX,
                               0, 0, 820, 480, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!dlg) return;
    centerOn(dlg, owner);
    modal_loop(dlg, owner);
    DestroyWindow(dlg);
}

// The component pages are built by initCommonControls() with the *same*
// control IDs (IDC_BTN_START / IDC_LOG / ...) under the same parent window, so
// GetDlgItem(g_main, ...) only ever finds the nginx copy. Resolve a WM_COMMAND
// sender back to its component instead of trusting the active tab: the tab
// happens to match today because the other pages are hidden, but any keyboard
// or programmatic notification would then act on the wrong component.
static Comp compFromControl(HWND ctl) {
    if (!ctl) return Comp::Count;
    for (int i = 0; i < (int)Comp::Count; ++i) {
        for (HWND h : g_ui[i].pageControls) {
            if (h == ctl) return (Comp)i;
        }
    }
    return Comp::Count;
}

static LRESULT CALLBACK MainProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    // explorer 重启会清空托盘区：重建图标。注册消息 id 是运行时分配的，
    // 不能写进 switch 的 case，在这里先行判断。
    if (s_taskbarCreated && msg == s_taskbarCreated) {
        g_trayAdded = false;   // 图标已随旧 explorer 一起消失，必须重新 NIM_ADD
        trayAdd();
        logMsg(L"tray", L"检测到任务栏重建，已重新注册托盘图标");
        return 0;
    }
    // 第二个实例要求露面：由属主进程自己 ShowWindow + 重建图标
    //（跨进程直接 ShowWindow 换不回托盘图标）。
    if (msg == WM_LNPP_SHOWMAIN) {
        trayShowMain();
        return 0;
    }
    switch (msg) {
        case WM_CREATE: {
            // Must be the first statement: autoStartComponents() below spawns
            // workers that PostMessage back to this window as they finish, and
            // WM_CREATE runs while CreateWindowExW has not yet returned.
            g_main = hwnd;
            g_tab = makeCtl(IDC_TAB, WC_TABCONTROLW, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0, 720, 30, hwnd);
            TCITEMW ti = {0};
            ti.mask = TCIF_TEXT;
            ti.pszText = (LPWSTR)L"总览";
            TabCtrl_InsertItem(g_tab, TAB_OVERVIEW, &ti);
            ti.pszText = (LPWSTR)L"nginx";
            TabCtrl_InsertItem(g_tab, compToTab(Comp::Nginx), &ti);
            ti.pszText = (LPWSTR)L"PostgreSQL";
            TabCtrl_InsertItem(g_tab, compToTab(Comp::Postgresql), &ti);
            ti.pszText = (LPWSTR)L"MySQL";
            TabCtrl_InsertItem(g_tab, compToTab(Comp::Mysql), &ti);
            ti.pszText = (LPWSTR)L"Redis";
            TabCtrl_InsertItem(g_tab, compToTab(Comp::Redis), &ti);
            ti.pszText = (LPWSTR)L"Node.js";
            TabCtrl_InsertItem(g_tab, compToTab(Comp::Nodejs), &ti);
            ti.pszText = (LPWSTR)L"PHP";
            TabCtrl_InsertItem(g_tab, compToTab(Comp::Php), &ti);

            initOverviewPage(hwnd);
            initCommonControls(hwnd, Comp::Nginx);
            initNginxPage(hwnd);
            initCommonControls(hwnd, Comp::Postgresql);
            initPgPage(hwnd);
            initCommonControls(hwnd, Comp::Mysql);
            initMyPage(hwnd);
            initCommonControls(hwnd, Comp::Redis);
            initRedisPage(hwnd);
            initCommonControls(hwnd, Comp::Nodejs);
            initNodePage(hwnd);
            initCommonControls(hwnd, Comp::Php);
            initPhpPage(hwnd);

            showPage(TAB_OVERVIEW);
            kickStatusPoll();
            kickPm2Poll();
            SetTimer(hwnd, 1, 3000, pm2Timer);    // pm2 refresh
            SetTimer(hwnd, 2, 2000, statusTimer); // status poll
            SetTimer(hwnd, 3, 50, iniFlushTimer); // drain pending ini writes
            // autoStartComponents() is NOT called here: it spawns worker threads,
            // and doing that from inside WM_CREATE means they can finish and
            // PostMessage back before CreateWindowExW has returned. WinMain calls
            // it right after the window exists.
            return 0;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            int cur = TabCtrl_GetCurSel(g_tab);
            // Component for the shared per-page controls: the sending control
            // wins, the active tab is only the fallback (see compFromControl).
            Comp sender = compFromControl((HWND)lParam);
            if (sender == Comp::Count && cur >= TAB_COMP_BASE) sender = tabToComp(cur);
            switch (id) {
                case IDC_OV_AUTOSTART_ALL: ovAutoAll((HWND)lParam); break;
                case IDC_OV_BOOT_START: {
                    bool on = SendMessageW((HWND)lParam, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    bootStartSet(on);
                    ovLogAppend(on ? L"开机启动：已启用"
                                   : L"开机启动：已关闭");
                    break;
                }
                case IDC_OV_BTN_ALL_START: ovAllOp(AllOp::Start); break;
                case IDC_OV_BTN_ALL_RESTART: ovAllOp(AllOp::Restart); break;
                case IDC_OV_BTN_ALL_STOP: ovAllOp(AllOp::Stop); break;
                case IDC_OV_BTN_PATH_ADD: pathAddNode(); break;
                case IDC_OV_BTN_PATH_DEL: pathRemoveNode(); break;
                case IDC_OV_BTN_DL:
                    ovLogAppend(L"打开组件下载器");
                    showDownloaderDialog(hwnd);
                    break;
                case IDC_OV_ABOUT_LINK:
                    if (HIWORD(wParam) == STN_CLICKED) {
                        ovLogAppend(L"打开关于对话框");
                        showAboutDialog(hwnd);
                    }
                    break;
                case IDC_OV_COMP_START_BASE + 0: ovToggle(Comp::Nginx); break;
                case IDC_OV_COMP_START_BASE + 1: ovToggle(Comp::Postgresql); break;
                case IDC_OV_COMP_START_BASE + 2: ovToggle(Comp::Redis); break;
                case IDC_OV_COMP_START_BASE + 3: ovToggle(Comp::Nodejs); break;
                case IDC_OV_COMP_START_BASE + 4: ovToggle(Comp::Php); break;
                case IDC_OV_COMP_START_BASE + 5: ovToggle(Comp::Mysql); break;
                case IDC_OV_COMP_AUTO_BASE + 0: ovAutoComp(Comp::Nginx, (HWND)lParam); break;
                case IDC_OV_COMP_AUTO_BASE + 1: ovAutoComp(Comp::Postgresql, (HWND)lParam); break;
                case IDC_OV_COMP_AUTO_BASE + 2: ovAutoComp(Comp::Redis, (HWND)lParam); break;
                case IDC_OV_COMP_AUTO_BASE + 3: ovAutoComp(Comp::Nodejs, (HWND)lParam); break;
                case IDC_OV_COMP_AUTO_BASE + 4: ovAutoComp(Comp::Php, (HWND)lParam); break;
                case IDC_OV_COMP_AUTO_BASE + 5: ovAutoComp(Comp::Mysql, (HWND)lParam); break;
                case IDC_BTN_START:
                    if (sender != Comp::Count) actStart(sender);
                    break;
                case IDC_BTN_STOP:
                    if (sender != Comp::Count) actStop(sender);
                    break;
                case IDC_BTN_SWITCH:
                    if (sender != Comp::Count) actSwitch(sender);
                    break;
                case IDC_BTN_CFG: {
                    if (sender == Comp::Count) break;
                    // Opens the component's live configuration, not etc\:
                    // etc holds templates that are never read at runtime.
                    std::wstring dir = compConfigDir(sender);
                    if (!dirExists(dir) && !makeDirs(dir)) {
                        logAppend(sender, L"无法创建配置目录: " + dir);
                        break;
                    }
                    logAppend(sender, L"打开配置目录: " + dir);
                    if (sender == Comp::Nodejs)
                        logAppend(sender, L"（pm2 自己的 dump / 日志 / pid 在 %USERPROFILE%\\.pm2）");
                    // ShellExecuteW returns HINSTANCE; anything <= 32 is an error
                    // code rather than a handle.
                    if ((INT_PTR)ShellExecuteW(hwnd, L"open", dir.c_str(), nullptr, nullptr,
                                               SW_SHOWNORMAL) <= 32)
                        logAppend(sender, L"无法打开目录，请手动前往: " + dir);
                    break;
                }
                case IDC_BTN_DATA: {
                    if (sender == Comp::Count) break;
                    // Quick probe — this is a UI-thread handler and compStatus()
                    // can block for seconds behind a helper process.
                    ComponentStatus st = compStatusQuick(sender);
                    if (st.installed) {
                        std::wstring dir = compDataVerDir(sender, st.currentVersion);
                        makeDirs(dir);
                        ShellExecuteW(hwnd, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    }
                    break;
                }
                case IDC_BTN_CLEAR_LOG: {
                    if (sender == Comp::Count) break;
                    HWND log = g_ui[(int)sender].logEdit;
                    if (log) SetWindowTextW(log, L"");
                    break;
                }
                case IDC_OV_BTN_CLEAR_LOG:
                    if (g_ov.logEdit) SetWindowTextW(g_ov.logEdit, L"");
                    break;
                case IDC_NG_BTN_ADD: {
                    wchar_t name[256], domain[256], port[256], cert[1024], key[1024], root[1024];
                    GetDlgItemTextW(hwnd, IDC_NG_ADD_NAME, name, 256);
                    GetDlgItemTextW(hwnd, IDC_NG_ADD_DOMAIN, domain, 256);
                    GetDlgItemTextW(hwnd, IDC_NG_ADD_PORT, port, 256);
                    GetDlgItemTextW(hwnd, IDC_NG_ROOT, root, 1024);
                    bool ssl = SendMessageW(GetDlgItem(hwnd, IDC_NG_SSL), BM_GETCHECK, 0, 0) == BST_CHECKED;
                    GetDlgItemTextW(hwnd, IDC_NG_CERT, cert, 1024);
                    GetDlgItemTextW(hwnd, IDC_NG_KEY, key, 1024);
                    bool isPhp = siteFormIsPhp(hwnd);
                    std::wstring phpVer;
                    if (isPhp) {
                        // The combo text is "8.3（端口 9000）"; the version is the
                        // leading token before the bracket.
                        wchar_t buf[256] = {0};
                        GetDlgItemTextW(hwnd, IDC_NG_PHPVER, buf, 256);
                        std::wstring full = buf;
                        size_t br = full.find(L'（');
                        phpVer = trimStr(br == std::wstring::npos ? full : full.substr(0, br));
                        if (phpVer.empty() || phpVer.rfind(L"没有", 0) == 0) {
                            MessageBoxW(hwnd, L"没有正在运行的 PHP 版本。\n\n"
                                            L"请先到「PHP」页签启动至少一个版本，再来添加 PHP 站点。",
                                        L"无法添加站点", MB_OK | MB_ICONWARNING);
                            break;
                        }
                    }
                    std::wstring nm = name, dm = domain, pt = port, ct = cert, ky = key, rt = root;
                    SiteKind kind = isPhp ? SiteKind::Php : SiteKind::Node;
                    g_pendingVhostClear = true;
                    runAsync(Comp::Nginx, L"添加虚拟站点 " + nm,
                             [nm, dm, pt, ssl, ct, ky, rt, kind, phpVer](std::wstring& err) {
                        return nginxAddVHostEx(nm, dm, pt, ssl, ct, ky, rt, kind, phpVer, err);
                    });
                    break;
                }
                case IDC_NG_KIND: {
                    if (HIWORD(wParam) == CBN_SELCHANGE) siteFormIsPhp(hwnd);
                    break;
                }
                case IDC_NG_BTN_ROOT: {
                    BROWSEINFOW bi = {0};
                    bi.hwndOwner = hwnd;
                    bi.lpszTitle = L"选择站点根目录";
                    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
                    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
                    if (pidl) {
                        wchar_t path[MAX_PATH];
                        if (SHGetPathFromIDListW(pidl, path)) {
                            SetWindowTextW(GetDlgItem(hwnd, IDC_NG_ROOT), path);
                        }
                        CoTaskMemFree(pidl);
                    }
                    break;
                }
                case IDC_NG_SSL: {
                    bool on = SendMessageW((HWND)lParam, BM_GETCHECK, 0, 0) == BST_CHECKED;
                    // default port: 80 for http, 443 for https (only if untouched)
                    HWND portCtl = GetDlgItem(hwnd, IDC_NG_ADD_PORT);
                    wchar_t pbuf[32];
                    GetWindowTextW(portCtl, pbuf, 32);
                    std::wstring portText = pbuf;
                    if (on && portText == L"80") SetWindowTextW(portCtl, L"443");
                    else if (!on && portText == L"443") SetWindowTextW(portCtl, L"80");
                    for (int ctl : { IDC_NG_LABEL_CERT, IDC_NG_CERT, IDC_NG_BTN_CERT,
                                     IDC_NG_LABEL_KEY, IDC_NG_KEY, IDC_NG_BTN_KEY }) {
                        HWND c = GetDlgItem(hwnd, ctl);
                        if (c) ShowWindow(c, on ? SW_SHOW : SW_HIDE);
                    }
                    break;
                }
                case IDC_NG_BTN_CERT:
                case IDC_NG_BTN_KEY: {
                    bool isCert = (id == IDC_NG_BTN_CERT);
                    static const wchar_t FILTER_CERT[] = L"证书文件 (*.crt;*.pem;*.cer)\0*.crt;*.pem;*.cer\0所有文件 (*.*)\0*.*\0";
                    static const wchar_t FILTER_KEY[]  = L"Key 文件 (*.key;*.pem)\0*.key;*.pem\0所有文件 (*.*)\0*.*\0";
                    OPENFILENAMEW ofn = {0};
                    wchar_t file[1024] = {0};
                    ofn.lStructSize = sizeof(ofn);
                    ofn.hwndOwner = hwnd;
                    ofn.lpstrFilter = isCert ? FILTER_CERT : FILTER_KEY;
                    ofn.lpstrFile = file;
                    ofn.nMaxFile = 1024;
                    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
                    if (GetOpenFileNameW(&ofn)) {
                        SetWindowTextW(GetDlgItem(hwnd, isCert ? IDC_NG_CERT : IDC_NG_KEY), file);
                    }
                    break;
                }
                case IDC_NG_BTN_DEL: {
                    HWND lv = GetDlgItem(hwnd, IDC_NG_VHOST_LIST);
                    int sel = ListView_GetNextItem(lv, -1, LVNI_SELECTED);
                    if (sel < 0) { logAppend(Comp::Nginx, L"请先选中要删除的站点"); break; }
                    wchar_t name[256];
                    ListView_GetItemText(lv, sel, 0, name, 256);
                    std::wstring nm = name;
                    runAsync(Comp::Nginx, L"删除虚拟站点 " + nm, [nm](std::wstring& err) {
                        return nginxRemoveVHost(nm, err);
                    });
                    break;
                }
                case IDC_NG_BTN_RELOAD: {
                    runAsync(Comp::Nginx, L"重载 nginx 配置", [](std::wstring& err) {
                        return nginxReload(err);
                    });
                    break;
                }
                case IDC_PHP_BTN_START:
                case IDC_PHP_BTN_STOP: {
                    std::wstring v = phpSelectedVersion();
                    if (v.empty()) { logAppend(Comp::Php, L"请先在版本列表中选中一个 PHP 版本"); break; }
                    bool start = (id == IDC_PHP_BTN_START);
                    // The process count is a setting, not a start option, so it
                    // is committed here: reading it from the edit box at click
                    // time means the user can just type a number and press 启动.
                    int want = 1;
                    if (HWND ew = GetDlgItem(hwnd, IDC_PHP_WORKERS)) {
                        wchar_t buf[16] = {0};
                        GetWindowTextW(ew, buf, 16);
                        std::wstring t = trimStr(buf);
                        if (!t.empty()) {
                            want = _wtoi(t.c_str());
                            if (want < 1) want = 1;
                            if (want > 32) want = 32;
                        }
                    }
                    // Stopping a version whose ports a site points at turns that
                    // site into 502s with no explanation anywhere, so name the
                    // affected sites before doing it.
                    if (!start) {
                        std::wstring impact;
                        for (const std::wstring& p : phpPortsFor(v)) {
                            std::wstring t = phpSitesUsingPortText(p);
                            if (t.empty()) continue;
                            impact += impact.empty() ? t : (L"\n" + t);
                        }
                        if (!impact.empty()) {
                            std::wstring prompt = L"停止 PHP " + v + L" 后，以下站点将无法访问：\n\n" +
                                                  impact + L"\n\n仍要停止吗？";
                            if (MessageBoxW(hwnd, prompt.c_str(), L"停止 PHP",
                                             MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
                                logAppend(Comp::Php, L"已取消停止 PHP " + v);
                                break;
                            }
                        }
                    }
                    // Rewriting the sites and reloading nginx both touch disk
                    // and spawn nginx, so they belong on the worker thread with
                    // the start itself — running them here froze the window for
                    // the whole nginx -t / reload round trip.
                    runAsync(Comp::Php, (start ? L"启动 PHP " : L"停止 PHP ") + v,
                             [v, start, want](std::wstring& err) {
                        if (start && want != phpWorkerCount(v)) {
                            iniSet(L"php.workers." + v, std::to_wstring(want));
                            // A site points at an upstream as soon as the pool is
                            // bigger than one, and at a bare address when it
                            // collapses back — so the sites have to follow the
                            // change, otherwise nginx -t fails with an unknown
                            // upstream on every later start.
                            std::wstring rerr;
                            int n = phpRewriteSitesFor(v, rerr);
                            if (n < 0) { err = rerr; return false; }
                            if (n > 0)
                                logMsg(L"php", L"PHP " + v + L" 进程数改为 " +
                                      std::to_wstring(want) + L"，已更新 " +
                                      std::to_wstring(n) + L" 个站点的后端");
                            ComponentStatus ng = compStatus(Comp::Nginx);
                            if (ng.installed) {
                                std::wstring nerr;
                                if (!nginxReload(nerr)) {
                                    err = L"进程数已改，但重载 nginx 失败: " + nerr;
                                    return false;
                                }
                            }
                        }
                        return start ? phpStart(v, err) : phpStop(v, err);
                    });
                    break;
                }
                case IDC_PHP_BTN_DEFAULT: {
                    std::wstring v = phpSelectedVersion();
                    if (v.empty()) { logAppend(Comp::Php, L"请先选中要设为默认的 PHP 版本"); break; }
                    runAsync(Comp::Php, L"设 PHP " + v + L" 为默认版本", [v](std::wstring& err) {
                        return compSwitchVersion(Comp::Php, v, err);
                    });
                    break;
                }
                case IDC_PHP_BTN_EXT: {
                    std::wstring v = phpSelectedVersion();
                    if (v.empty()) { logAppend(Comp::Php, L"请先选中要管理扩展的 PHP 版本"); break; }
                    showPhpExtDialog(hwnd, v);
                    break;
                }
                case IDC_PG_BTN_INIT: pgOpInit(); break;
                case IDC_PG_BTN_PWD: pgOpPwd(); break;
                case IDC_PG_BTN_ADDUSER: pgOpAddUser(); break;
                case IDC_PG_BTN_DELUSER: pgOpDelUser(); break;
                case IDC_PG_BTN_BACKUP: pgOpBackup(); break;
                case IDC_PG_BTN_RESTORE: dbRestoreOp(Comp::Postgresql); break;
                case IDC_MY_BTN_INIT: myOpInit(); break;
                case IDC_MY_BTN_PWD: myOpPwd(); break;
                case IDC_MY_BTN_ADDUSER: myOpAddUser(); break;
                case IDC_MY_BTN_DELUSER: myOpDelUser(); break;
                case IDC_MY_BTN_BACKUP: myOpBackup(); break;
                case IDC_MY_BTN_RESTORE: dbRestoreOp(Comp::Mysql); break;
                case IDC_NODE_BTN_RESTART_ALL:
                    runAsync(Comp::Nodejs, L"重启全部 PM2 应用", [](std::wstring& err) {
                        return nodePm2RestartAll(err);
                    });
                    break;
                case IDC_NODE_BTN_DELETE: {
                    HWND lv = GetDlgItem(hwnd, IDC_NODE_PM2_LIST);
                    int sel = ListView_GetNextItem(lv, -1, LVNI_SELECTED);
                    if (sel < 0) { logAppend(Comp::Nodejs, L"请先选中要删除的项目"); break; }
                    wchar_t idBuf[64];
                    ListView_GetItemText(lv, sel, 0, idBuf, 64);
                    int pm2Id = _wtoi(idBuf);
                    runAsync(Comp::Nodejs, L"删除 PM2 项目 #" + std::to_wstring(pm2Id), [pm2Id](std::wstring& err) {
                        return nodePm2Delete(pm2Id, err);
                    });
                    break;
                }
                case IDC_NODE_BTN_REFRESH:
                    refreshPm2List();
                    break;
            }
            return 0;
        }
        case WM_NOTIFY: {
            NMHDR* nm = (NMHDR*)lParam;
            if (nm->idFrom == IDC_TAB && nm->code == TCN_SELCHANGE) {
                showPage(TabCtrl_GetCurSel(g_tab));
            } else if (nm->idFrom == IDC_PHP_POOL_LIST && nm->code == LVN_ITEMCHANGED) {
                // Only react to a real selection change. The notification also
                // fires for focus moves and for refreshPhpPool restoring the
                // selection, and each one used to trigger another full pool scan.
                if (g_restoringPhpSel) break;
                NMLISTVIEW* nv = (NMLISTVIEW*)lParam;
                if (!(nv->uChanged & LVIF_STATE)) break;
                bool wasSel = (nv->uOldState & LVIS_SELECTED) != 0;
                bool isSel  = (nv->uNewState & LVIS_SELECTED) != 0;
                if (wasSel != isSel) syncWorkersEdit();
            }
            break;
        }
        case WM_OP_DONE: {
            Comp c = (Comp)wParam;
            CompUI& ui = g_ui[(int)c];
            ui.busy = false;
            refreshAll(c);
            refreshOverview();
            kickStatusPoll();
            kickPm2Poll();
            if (c == Comp::Nginx && lParam == 0 && g_pendingVhostClear) {
                g_pendingVhostClear = false;
                clearNginxAddForm();
            }
            break;
        }
        case WM_ALL_DONE: {
            AllOp op = (AllOp)wParam;
            int fail = (int)lParam;
            std::wstring txt = (op == AllOp::Start ? L"全部启动" :
                                op == AllOp::Restart ? L"全部重启" : L"全部停止");
            txt += fail == 0 ? L"完成" : (L"完成，失败 " + std::to_wstring(fail) + L" 项");
            if (g_ov.result) {
                SetWindowTextW(g_ov.result, txt.c_str());
            }
            ovLogAppend(L"==> " + txt);
            refreshOverview();
            kickStatusPoll();
            kickPm2Poll();
            break;
        }
        case WM_REAL_EXIT:
            // components are already stopped; tear down and quit
            // Flush any pending ini writes (autostart toggles etc.) before
            // the window dies, since the debounce timer won't fire again.
            iniFlushNow();
            DestroyWindow(hwnd);
            break;
        case WM_PG_USERS: {
            HWND combo = GetDlgItem(hwnd, IDC_PG_USER);
            if (!combo) break;
            std::vector<std::wstring> users;
            {
                std::lock_guard<std::mutex> lk(g_snapMtx);
                users = g_pgUsers;
            }
            wchar_t cur[128];
            GetWindowTextW(combo, cur, 128);
            SendMessageW(combo, CB_RESETCONTENT, 0, 0);
            for (auto& u : users) SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)u.c_str());
            SetWindowTextW(combo, cur);
            break;
        }
        case WM_MY_USERS: {
            HWND combo = GetDlgItem(hwnd, IDC_MY_USER);
            if (!combo) break;
            std::vector<std::wstring> users;
            {
                std::lock_guard<std::mutex> lk(g_snapMtx);
                users = g_myUsers;
            }
            wchar_t cur[128];
            GetWindowTextW(combo, cur, 128);
            SendMessageW(combo, CB_RESETCONTENT, 0, 0);
            for (auto& u : users) SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)u.c_str());
            SetWindowTextW(combo, cur);
            break;
        }
        case WM_UI_LOG: {
            HWND edit = (HWND)wParam;
            const wchar_t* text = (const wchar_t*)lParam;
            if (IsWindow(edit) && text) logAppendRaw(edit, text);
            free((void*)lParam);
            break;
        }
        case WM_UI_STATUS:
            applyStatusSnapshot();
            break;
        case WM_UI_PM2:
            applyPm2Snapshot();
            break;
        case WM_CTLCOLORSTATIC: {
            if ((int)GetDlgCtrlID((HWND)lParam) == IDC_OV_ABOUT_LINK) {
                SetTextColor((HDC)wParam, RGB(0, 102, 204));
                SetBkMode((HDC)wParam, TRANSPARENT);
                return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
            }
            break;
        }
        case WM_SETCURSOR: {
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            HWND h = ChildWindowFromPoint(hwnd, pt);
            if (h && GetDlgCtrlID(h) == IDC_OV_ABOUT_LINK) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        }
        case WM_TRAYICON: {
            UINT evt = LOWORD(lParam);
            if (evt == WM_RBUTTONUP) {
                showTrayMenu(hwnd);
            } else if (evt == WM_LBUTTONDBLCLK) {
                trayShowMain();
            }
            break;
        }
        case WM_CLOSE:
            // Clicking the window's close button only hides it to the tray —
            // components keep running. Real exit happens exclusively from the
            // tray menu's "退出" item (IDM_TRAY_EXIT -> shutdownAllComponents
            // -> WM_REAL_EXIT), so a user who hits X by accident loses nothing.
            ShowWindow(hwnd, SW_HIDE);
            trayBalloon(L"LNPP 组件管理器", L"已最小化到系统托盘，退出请右键托盘图标");
            return 0;
        case WM_SIZE: {
            RECT rc;
            GetClientRect(hwnd, &rc);
            MoveWindow(g_tab, 0, 0, rc.right, 30, TRUE);
            break;
        }
        case WM_DESTROY:
            g_appClosing = true;
            trayRemove();
            KillTimer(hwnd, 1);
            KillTimer(hwnd, 2);
            KillTimer(hwnd, 3);
            // Stopping the stack is the tray Exit path's job (shutdownAllComponents
            // on a worker thread, then WM_REAL_EXIT). Reaching WM_DESTROY from
            // anywhere else - Windows logoff, or a future DestroyWindow caller -
            // must still not leave servers running, but it must not block this
            // thread for a full stop cycle either: skip components that are
            // already down and skip the whole sequence when the exit path has
            // taken over (g_shutdownStarted).
            if (!g_shutdownStarted.exchange(true)) {
                for (int i = 0; i < (int)Comp::Count; ++i) {
                    Comp c = (Comp)i;
                    if (!compRunningQuick(c)) continue;   // nothing to stop
                    std::wstring err;
                    compStop(c, err);
                }
            }
            // flush any pending ini writes before we exit; without this
            // the last 200ms of toggles would be lost.
            iniFlushNow();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ============================ Entry ============================

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR lpCmdLine, int nCmdShow) {
    // single-instance guard: a second launch just focuses the existing window
    HANDLE hSingle = CreateMutexW(nullptr, FALSE, L"LNPPManager_SingleInstance");
    if (!hSingle) {
        // guard creation failed (rare); run anyway rather than dying silently
        logMsg(L"app", L"单实例互斥体创建失败，跳过单实例检查");
    } else if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(L"LNPPManager", nullptr);
        if (existing) {
            // 让属主进程自己露面并重建托盘图标：跨进程 ShowWindow 换不回图标，
            // 且 explorer 重启丢图标后，双击 exe 是用户最自然的“找回”动作。
            PostMessageW(existing, WM_LNPP_SHOWMAIN, 0, 0);
        }
        CloseHandle(hSingle);
        return 0;
    }
    // primary instance: keep hSingle open for the process lifetime
    // (the kernel releases it when we exit — no explicit CloseHandle needed)
    // boot start ("开机启动") launches minimized into the tray
    if (lpCmdLine && wcsstr(lpCmdLine, L"--hidden")) g_startHidden = true;

    // Mark this thread as the UI thread so isUiThread() can guard
    // synchronous component ops (pgBackup / compStart / pgRestore etc.)
    // that would otherwise hang the window for 30s+.
    registerUiThread(GetCurrentThreadId());

    // Layout before anything else touches a path: create data\ when missing,
    // seed the download list from the etc\ template, and move per-site vhost
    // files out of etc\ (templates only) into data\.
    prepareRuntimeLayout();

    // 注册 explorer 重启广播（MainProc 收到后重建托盘图标）。
    // 必须在建窗口之前拿到 id，但 RegisterWindowMessage 本身随时可调。
    s_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    INITCOMMONCONTROLSEX icc = {0};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_WIN95_CLASSES | ICC_TAB_CLASSES | ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES;
    InitCommonControlsEx(&icc);

    g_font = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                         CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei");
    g_monoFont = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");
    {
        LOGFONTW lf = {0};
        GetObjectW(g_font, sizeof(lf), &lf);
        lf.lfUnderline = TRUE;
        g_linkFont = CreateFontIndirectW(&lf);
    }

    WNDCLASSW dotClass = {0};
    dotClass.lpfnWndProc = DotProc;
    dotClass.hInstance = hInst;
    dotClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    dotClass.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    dotClass.lpszClassName = DOT_CLASS;
    RegisterClassW(&dotClass);

    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MainProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP));
    wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP),
                                   IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"LNPPManager";
    RegisterClassExW(&wc);

    g_main = CreateWindowExW(0, L"LNPPManager", L"LNPP 组件管理器",
                             WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU |
                             WS_MINIMIZEBOX | WS_CLIPCHILDREN,
                             CW_USEDEFAULT, CW_USEDEFAULT, 760, 610,
                             nullptr, nullptr, hInst, nullptr);
    if (!g_main) return 0;

    if (g_startHidden) ShowWindow(g_main, SW_HIDE);
    else ShowWindow(g_main, nCmdShow);
    UpdateWindow(g_main);
    trayAdd();

    // Start the components marked "随管理器启动". Outside WM_CREATE on purpose:
    // each runs on its own thread and reports back by posting to g_main, so the
    // window must be fully created before any of them can finish.
    autoStartComponents();

    // first run: no components under bin -> prompt the downloader automatically
    if (!g_startHidden && pkgsNeedSetup()) showDownloaderDialog(g_main);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}
