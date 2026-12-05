#include "ui/MainWindow.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <windowsx.h>

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

#include "filesystem/DriveManager.h"
#include "filesystem/PathUtils.h"
#include "scanner/DirectoryScanner.h"
#include "ui/AnalyzerView.h"
#include "ui/TrayHelper.h"
#include "ui/DashboardView.h"
#include "ui/DuplicatesView.h"
#include "ui/LargeFilesView.h"
#include "ui/SearchView.h"
#include "ui/RecycleBinView.h"
#include "ui/SettingsView.h"
#include "ui/TreemapView.h"
#include "ui/TempFilesView.h"
#include "ui/UiCommon.h"
#include "ui/View.h"
#include "utils/FormatUtils.h"
#include "utils/Logger.h"

namespace ss {
namespace {

constexpr int kStopId = 1;
constexpr int kBasketDelId = 2, kBasketClearId = 3, kDetailsId = 4;
const wchar_t* kNavItems[] = {L"Dashboard", L"Storage Analyzer", L"Search", L"Treemap", L"Large Files", L"Old Files", L"Duplicate Files", L"Temporary Files", L"Cache Files", L"Recycle Bin", L"Settings"};
constexpr int kNavCount = 11;

int Td(HWND owner, const std::wstring& main, const std::wstring& content, PCWSTR icon, DWORD common,
       std::vector<TASKDIALOG_BUTTON> btns, int defBtn, std::vector<TASKDIALOG_BUTTON> radios = {}, int defRadio = 0,
       int* radioOut = nullptr, const wchar_t* footer = nullptr, bool links = false) {
    TASKDIALOGCONFIG c{sizeof c};
    c.hwndParent = owner;
    c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | (links ? TDF_USE_COMMAND_LINKS : 0);
    c.dwCommonButtons = common;
    c.pszWindowTitle = L"StorageScope";
    c.pszMainIcon = icon;
    c.pszMainInstruction = main.c_str();
    c.pszContent = content.c_str();
    c.cButtons = static_cast<UINT>(btns.size());
    c.pButtons = btns.empty() ? nullptr : btns.data();
    c.nDefaultButton = defBtn;
    c.cRadioButtons = static_cast<UINT>(radios.size());
    c.pRadioButtons = radios.empty() ? nullptr : radios.data();
    c.nDefaultRadioButton = defRadio;
    c.pszFooter = footer;
    c.pszFooterIcon = footer ? TD_INFORMATION_ICON : nullptr;
    int pressed = IDCANCEL, radio = 0;
    if (FAILED(TaskDialogIndirect(&c, &pressed, &radio, nullptr))) return IDCANCEL;  // fail safe: never "yes"
    if (radioOut) *radioOut = radio;
    return pressed;
}

LRESULT CALLBACK ListHeaderSubclass(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (m == WM_NOTIFY) {
        auto* nm = reinterpret_cast<NMHDR*>(l);
        if (nm->code == NM_CUSTOMDRAW && nm->hwndFrom == ListView_GetHeader(h)) return HeaderCustomDraw(l);
    }
    return DefSubclassProc(h, m, w, l);
}

void FreeInBackground(std::unique_ptr<ScanResult> r) {
    if (r) std::thread([p = std::move(r)]() mutable { p.reset(); }).detach();  // freeing millions of nodes takes a while
}

std::wstring Describe(const std::vector<DelItem>& items, uint64_t total) {
    std::wstring s;
    if (items.size() == 1) {
        s = L"Size:\n" + FormatBytes(total) + L"\nLocation:\n" + path::Parent(path::Canonicalize(items[0].path));
    } else {
        s = L"Total size:\n" + FormatBytes(total);
    }
    return s;
}

}  // namespace

// ------------------------------------------------------------------ lifetime

int MainWindow::Run(HINSTANCE hi, int nShow) {
    MainWindow mw;
    mw.settings_.Load();
    mw.rememberOn_ = mw.settings_.rememberScan;
    mw.bgOn_ = mw.settings_.backgroundUpdates;
    if (mw.bgOn_) tray::Apply(true);  // start it if it is not running (also re-registers the sign-in entry after the exe moved)

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hi;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = static_cast<HICON>(LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    wc.lpszClassName = L"StorageScopeMain";
    RegisterClassExW(&wc);
    WNDCLASSEXW nc{sizeof nc};
    nc.lpfnWndProc = NavProc;
    nc.hInstance = hi;
    nc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    nc.lpszClassName = L"SSNav";
    RegisterClassExW(&nc);
    WNDCLASSEXW tc{sizeof tc};
    tc.lpfnWndProc = ToastProc;
    tc.hInstance = hi;
    tc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tc.lpszClassName = L"SSToast";
    RegisterClassExW(&tc);

    UINT sysDpi = GetDpiForSystem();
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT, w = MulDiv(1240, sysDpi, 96), hh = MulDiv(780, sysDpi, 96);
    const Settings& st = mw.settings_;
    if (st.winW > 0) {  // restore the last size/position, but only if it is still on a monitor
        RECT r{st.winX, st.winY, st.winX + st.winW, st.winY + st.winH};
        if (MonitorFromRect(&r, MONITOR_DEFAULTTONULL)) {
            x = st.winX;
            y = st.winY;
            w = st.winW;
            hh = st.winH;
        }
    }
    HWND h = CreateWindowExW(WS_EX_CONTROLPARENT | WS_EX_ACCEPTFILES, L"StorageScopeMain", L"StorageScope",
                             WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, w, hh, nullptr, nullptr, hi, &mw);
    if (!h) return 1;
    ShowWindow(h, st.maximized ? SW_SHOWMAXIMIZED : nShow);
    UpdateWindow(h);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        // Enter/Esc must reach list views and edits untouched; everything else gets Tab/arrow handling.
        bool keys = msg.message == WM_KEYDOWN && (msg.wParam == VK_RETURN || msg.wParam == VK_ESCAPE);
        if (msg.message == WM_KEYDOWN && msg.wParam != VK_TAB) {
            wchar_t cls[8] = {};
            HWND f = GetFocus();
            if (f && GetClassNameW(f, cls, 8) && !_wcsicmp(cls, L"Edit")) {
                // plain edits have no Ctrl+Backspace (they insert a block character): delete the previous word ourselves
                if (msg.wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {  // a plain edit has no Ctrl+A
                    SendMessageW(f, EM_SETSEL, 0, -1);
                    continue;
                }
                if (msg.wParam == VK_BACK && (GetKeyState(VK_CONTROL) & 0x8000)) {
                    DWORD s = 0, e = 0;
                    SendMessageW(f, EM_GETSEL, reinterpret_cast<WPARAM>(&s), reinterpret_cast<LPARAM>(&e));
                    int n = GetWindowTextLengthW(f);
                    std::wstring t(static_cast<size_t>(n) + 1, L'\0');
                    GetWindowTextW(f, t.data(), n + 1);
                    DWORD a = s;
                    if (a == e) {
                        auto word = [](wchar_t c) { return iswalnum(c) || c == L'_'; };  // stops at . \ - space, like a code editor
                        while (a > 0 && !word(t[a - 1])) --a;
                        while (a > 0 && word(t[a - 1])) --a;
                        SendMessageW(f, EM_SETSEL, a, s);
                    }
                    SendMessageW(f, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L""));
                    continue;
                }
                keys = true;  // arrows, Home/End, Delete... belong to the edit, not to dialog navigation
            }
        }
        if (!keys && IsDialogMessageW(h, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

MainWindow::~MainWindow() {
    if (saveThread_.joinable()) saveThread_.join();  // never leave a half-written saved scan behind
    scanThread_.request_stop();
    valThread_.request_stop();
    watcher_.Stop();
    if (loadThread_.joinable()) loadThread_.join();
    // Process is exiting: skip freeing the (possibly multi-GB) scan tree node by node.
    scan_.release();
    loaded_.release();
    if (font_) DeleteObject(font_);
    if (bold_) DeleteObject(bold_);
    if (title_) DeleteObject(title_);
}

LRESULT CALLBACK MainWindow::WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    MainWindow* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == WM_NCCREATE) {
        self = static_cast<MainWindow*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        self->hwnd_ = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    return self ? self->OnMessage(m, w, l) : DefWindowProcW(h, m, w, l);
}

void MainWindow::MakeFonts() {
    NONCLIENTMETRICSW ncm{sizeof ncm};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0, dpi_);
    ncm.lfMessageFont.lfHeight = ncm.lfMessageFont.lfHeight * 6 / 5;  // +20%: larger, easier-to-read UI text
    ncm.lfMessageFont.lfQuality = CLEARTYPE_QUALITY;                   // sharp sub-pixel text, also when painted off-screen
    HFONT f = CreateFontIndirectW(&ncm.lfMessageFont);
    LOGFONTW b = ncm.lfMessageFont;
    b.lfWeight = FW_SEMIBOLD;
    HFONT fb = CreateFontIndirectW(&b);
    LOGFONTW t = ncm.lfMessageFont;
    t.lfWeight = FW_SEMIBOLD;
    t.lfHeight = t.lfHeight * 4 / 3;
    HFONT ft = CreateFontIndirectW(&t);
    if (font_) DeleteObject(font_);
    if (bold_) DeleteObject(bold_);
    if (title_) DeleteObject(title_);
    font_ = f;
    bold_ = fb;
    title_ = ft;
}

void MainWindow::ApplyFont(HWND root) const {
    EnumChildWindows(
        root,
        [](HWND c, LPARAM f) -> BOOL {
            SendMessageW(c, WM_SETFONT, static_cast<WPARAM>(f), TRUE);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(font_));
}

bool MainWindow::OnCreate() {
    dpi_ = GetDpiForWindow(hwnd_);
    MakeFonts();
    // Mica backdrop for the title bar (Windows 11 22H2+; harmlessly ignored elsewhere). The client area stays opaque.
    int backdrop = 2;  // DWMSBT_MAINWINDOW
    DwmSetWindowAttribute(hwnd_, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &backdrop, sizeof backdrop);
    SetAccent(static_cast<int>(settings_.accent));
    SetDarkTheme(ResolveDark());
    nav_ = CreateWindowExW(0, L"SSNav", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0, 10, 10, hwnd_, nullptr,
                           GetModuleHandleW(nullptr), this);
    status_ = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_PATHELLIPSIS | SS_NOPREFIX, 0, 0, 10, 10, hwnd_,
                              nullptr, nullptr, nullptr);
    stats_ = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_PATHELLIPSIS | SS_NOPREFIX, 0, 0, 10, 10, hwnd_,
                             nullptr, nullptr, nullptr);
    prog_ = CreateWindowExW(0, PROGRESS_CLASSW, L"", WS_CHILD | PBS_MARQUEE | PBS_SMOOTH, 0, 0, 10, 10, hwnd_, nullptr,
                            nullptr, nullptr);
    stop_ = CreateWindowExW(0, L"BUTTON", L"Stop Scan", WS_CHILD | WS_TABSTOP | WS_DISABLED | BS_OWNERDRAW, 0, 0,
                            10, 10, hwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kStopId)), nullptr, nullptr);
    details_ = CreateWindowExW(0, L"BUTTON", L"View more", WS_CHILD | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10, 10, hwnd_,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(kDetailsId)), nullptr, nullptr);
    basketText_ = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | SS_PATHELLIPSIS | SS_NOPREFIX | SS_CENTERIMAGE, 0, 0, 10, 10, hwnd_,
                                  nullptr, nullptr, nullptr);
    bBasketDel_ = CreateWindowExW(0, L"BUTTON", L"Delete Basket...", WS_CHILD | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10, 10, hwnd_,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(kBasketDelId)), nullptr, nullptr);
    bBasketClear_ = CreateWindowExW(0, L"BUTTON", L"Clear", WS_CHILD | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10, 10, hwnd_,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kBasketClearId)), nullptr, nullptr);
    toast_ = CreateWindowExW(0, L"SSToast", L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 10, 10, hwnd_, nullptr, GetModuleHandleW(nullptr), this);
    ApplyFont(hwnd_);

    auto dash = std::make_unique<DashboardView>();
    auto an = std::make_unique<AnalyzerView>();
    auto sv = std::make_unique<SearchView>();
    auto tm = std::make_unique<TreemapView>();
    auto lf = std::make_unique<LargeFilesView>();
    auto of = std::make_unique<LargeFilesView>(true);
    auto df = std::make_unique<DuplicatesView>();
    auto tf = std::make_unique<TempFilesView>();
    auto cf = std::make_unique<TempFilesView>(true);
    auto rb = std::make_unique<RecycleBinView>();
    auto st = std::make_unique<SettingsView>();
    dash_ = dash.get();
    analyzer_ = an.get();
    search_ = sv.get();
    treemap_ = tm.get();
    large_ = lf.get();
    temp_ = tf.get();
    pages_[0] = std::move(dash);
    pages_[1] = std::move(an);
    pages_[2] = std::move(sv);
    pages_[3] = std::move(tm);
    pages_[4] = std::move(lf);
    pages_[5] = std::move(of);
    pages_[6] = std::move(df);
    pages_[7] = std::move(tf);
    pages_[8] = std::move(cf);
    pages_[9] = std::move(rb);
    pages_[10] = std::move(st);
    for (auto& p : pages_) p->Create(hwnd_, this);

    SetStatus(L"No scan has been performed.");
    Layout();
    ApplyTheme();
    ShowPage(settings_.lastPage >= 0 && settings_.lastPage < kNavCount ? settings_.lastPage : 0);
    Logger::Get().Info(L"application started");
    SetTimer(hwnd_, 1, 3000, nullptr);  // drives the live updates (OnSyncTick)
    SnapshotSummary probe;
    if (settings_.rememberScan && ReadSnapshotSummary(SnapshotPath(), probe)) {
        saved_ = std::make_unique<SnapshotSummary>(std::move(probe));
        LoadSavedScan();
    } else if (settings_.autoUpdate && !settings_.firstRunDone) {
        FirstRunScan();
    }
    return true;
}

void MainWindow::Layout() {
    RECT rc;
    GetClientRect(hwnd_, &rc);
    int w = rc.right, h = rc.bottom, navW = S(210), hdr = HeaderH(), pad = S(16);
    MoveWindow(nav_, 0, 0, navW, h, TRUE);
    int stopW = S(110);
    {   // basket row (shown only while the basket holds items)
        int bw = S(190), cw = S(90), by = hdr - S(34), bh = S(26);  // basket row sits at the bottom of the header
        MoveWindow(basketText_, navW + pad, by, std::max(S(100), w - navW - 4 * pad - bw - cw), bh, TRUE);
        MoveWindow(bBasketDel_, w - pad - bw - S(8) - cw, by, bw, bh, TRUE);
        MoveWindow(bBasketClear_, w - pad - cw, by, cw, bh, TRUE);
    }
    MoveWindow(status_, navW + pad, S(12), w - navW - 3 * pad - stopW, S(22), TRUE);
    MoveWindow(prog_, navW + pad, S(42), w - navW - 3 * pad - stopW, S(8), TRUE);
    ShowWindow(stats_, scanning_ || GetWindowTextLengthW(stats_) ? SW_SHOW : SW_HIDE);  // an empty line would overlap the page
    MoveWindow(stats_, navW + pad, scanning_ ? S(58) : S(40), w - navW - 3 * pad - stopW, S(22), TRUE);
    MoveWindow(stop_, w - pad - stopW, S(12), stopW, S(32), TRUE);
    MoveWindow(details_, w - pad - stopW, S(50), stopW, S(26), TRUE);
    for (auto& p : pages_)
        if (p) MoveWindow(p->hwnd(), navW, hdr, std::max(0, w - navW), std::max(0, h - hdr), TRUE);
    InvalidateRect(hwnd_, nullptr, TRUE);
}

void MainWindow::OpenSearch(const std::wstring& query) {
    ShowPage(2);
    search_->SetQuery(query);
}

void MainWindow::ShowPage(int idx) {
    if (idx < 0 || idx >= kNavCount) return;
    for (int i = 0; i < kNavCount; ++i)
        if (pages_[i]) ShowWindow(pages_[i]->hwnd(), i == idx ? SW_SHOW : SW_HIDE);
    page_ = idx;
    pages_[idx]->OnShow();
    if (nav_) InvalidateRect(nav_, nullptr, FALSE);
}

void MainWindow::BrowseTo(ScanNode* node) {
    ShowPage(1);
    analyzer_->NavigateTo(node);
}

// The header is only as tall as what it shows: a status line, plus a progress/stats line while scanning or after a scan,
// plus the basket row while the basket holds items.
int MainWindow::HeaderH() const {
    int h = scanning_ ? S(88) : GetWindowTextLengthW(stats_) ? S(72) : S(46);
    return basket_.empty() ? h : h + S(34);
}

void MainWindow::SetStatus(const std::wstring& s) { SetWindowTextW(status_, s.c_str()); }

// ------------------------------------------------------------------ toast, basket, window state, drag and drop

LRESULT CALLBACK MainWindow::ToastProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            RECT rc;
            GetClientRect(h, &rc);
            const Theme& t = Colors();
            HBRUSH b = CreateSolidBrush(t.accent);
            HPEN pen = CreatePen(PS_SOLID, 1, t.accent);
            HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, pen);
            FillRect(dc, &rc, BgBrush());  // corners outside the rounded rectangle
            int r = MulDiv(14, static_cast<int>(GetDpiForWindow(h)), 96);
            RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, r, r);
            SelectObject(dc, ob);
            SelectObject(dc, op);
            DeleteObject(b);
            DeleteObject(pen);
            wchar_t text[256];
            GetWindowTextW(h, text, 256);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, t.dark ? RGB(0, 28, 20) : RGB(255, 255, 255));
            HGDIOBJ of = SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(h, WM_GETFONT, 0, 0)));
            RECT tr = rc;
            InflateRect(&tr, -MulDiv(16, static_cast<int>(GetDpiForWindow(h)), 96), 0);
            DrawTextW(dc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            SelectObject(dc, of);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_TIMER:
            KillTimer(h, 1);
            ShowWindow(h, SW_HIDE);
            return 0;
        case WM_LBUTTONDOWN:
            ShowWindow(h, SW_HIDE);
            return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void MainWindow::Toast(const std::wstring& text) {
    if (!toast_) return;
    SetWindowTextW(toast_, text.c_str());
    SendMessageW(toast_, WM_SETFONT, reinterpret_cast<WPARAM>(bold_), FALSE);
    HDC dc = GetDC(toast_);
    HGDIOBJ of = SelectObject(dc, bold_);
    RECT calc{0, 0, 0, 0};
    DrawTextW(dc, text.c_str(), -1, &calc, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, of);
    ReleaseDC(toast_, dc);
    RECT rc;
    GetClientRect(hwnd_, &rc);
    int wd = std::min<int>(calc.right + S(48), rc.right - S(260)), ht = S(44);
    SetWindowPos(toast_, HWND_TOP, rc.right - wd - S(24), rc.bottom - ht - S(24), wd, ht, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    InvalidateRect(toast_, nullptr, TRUE);
    SetTimer(toast_, 1, 4500, nullptr);
}

void MainWindow::UpdateBasketUi() {
    basket_.erase(std::remove_if(basket_.begin(), basket_.end(), [](ScanNode* n) { return n->removed; }), basket_.end());
    std::unordered_set<ScanNode*> in(basket_.begin(), basket_.end());
    uint64_t total = 0;
    for (ScanNode* n : basket_) {  // an item inside another basket item is already counted by its parent
        bool nested = false;
        for (ScanNode* p = n->parent; p && !nested; p = p->parent) nested = in.count(p) != 0;
        if (!nested) total += n->size;
    }
    bool any = !basket_.empty();
    if (any)
        SetWindowTextW(basketText_, (L"Basket: " + FormatCount(basket_.size()) + (basket_.size() == 1 ? L" item, " : L" items, ") +
                                     FormatBytes(total) + L" selected for deletion")
                                        .c_str());
    for (HWND c : {basketText_, bBasketDel_, bBasketClear_}) ShowWindow(c, any ? SW_SHOW : SW_HIDE);
    EnableWindow(bBasketDel_, any && !busy());
    if (nav_) Layout();
}

void MainWindow::AddToBasket(const std::vector<ScanNode*>& nodes) {
    size_t before = basket_.size();
    int skipped = 0;
    for (ScanNode* n : nodes) {
        if (n->removed || std::find(basket_.begin(), basket_.end(), n) != basket_.end()) continue;
        if (prot_.Classify(BuildPath(n)).level >= ProtectionLevel::NoDelete) {  // protected items never enter the basket
            ++skipped;
            continue;
        }
        basket_.push_back(n);
    }
    UpdateBasketUi();
    size_t added = basket_.size() - before;
    if (added) Toast(L"Added " + FormatCount(added) + (added == 1 ? L" item" : L" items") + L" to the basket");
    else if (skipped) Toast(L"Protected items cannot be added to the basket");
}

void MainWindow::ClearBasket() {
    basket_.clear();
    UpdateBasketUi();
}

void MainWindow::DeleteBasket() {
    if (busy() || basket_.empty()) return;
    DeleteItems(basket_, DeleteMode::Ask);  // same protection checks and confirmations as any other delete
}

void MainWindow::SaveWindowState() {
    WINDOWPLACEMENT wp{sizeof wp};
    if (!GetWindowPlacement(hwnd_, &wp)) return;
    settings_.winX = wp.rcNormalPosition.left;
    settings_.winY = wp.rcNormalPosition.top;
    settings_.winW = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
    settings_.winH = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
    settings_.maximized = wp.showCmd == SW_SHOWMAXIMIZED;
    settings_.lastPage = page_ < 0 ? 0 : page_;
    settings_.Save();
}

void MainWindow::OnDropFiles(HDROP drop) {
    std::vector<std::wstring> dirs;
    UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    for (UINT i = 0; i < n; ++i) {
        UINT len = DragQueryFileW(drop, i, nullptr, 0);
        std::wstring p(len, L'\0');
        DragQueryFileW(drop, i, p.data(), len + 1);
        DWORD a = GetFileAttributesW(path::ToExtended(path::Canonicalize(p)).c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) dirs.push_back(p);
    }
    DragFinish(drop);
    if (dirs.empty()) {
        Toast(L"Drop a folder or drive to scan it");
        return;
    }
    if (busy()) {
        Toast(L"Please wait for the current operation to finish");
        return;
    }
    StartScan(dirs);
}

std::wstring MainWindow::EmptyStateText() const {
    if (scanning_) return L"Scanning... this page fills in when the scan finishes. Storage Analyzer and Treemap can already be browsed.";
    return lastCanceled_ ? L"Scan canceled." : L"No scan has been performed.";
}

void MainWindow::DataChanged() {
    UpdateBasketUi();
    for (auto& p : pages_)
        if (p) p->Reload();
}

void MainWindow::SettingsChanged() {
    settings_.Save();
    if (settings_.backgroundUpdates != bgOn_) {  // started or stopped only when the choice changes
        bgOn_ = settings_.backgroundUpdates;
        tray::Apply(bgOn_);
    }
    ApplyTheme();
    if (settings_.rememberScan != rememberOn_) {
        rememberOn_ = settings_.rememberScan;
        if (!rememberOn_) {  // switching it off also removes what was stored
            DeleteFileW(SnapshotPath().c_str());
            cleared_ = true;
        } else {
            cleared_ = false;
            treeDirty_ = true, ++treeRev_;  // saved again on exit
        }
    }
    if (!settings_.autoUpdate) {
        watcher_.Stop();
        tray::SetAppWatching(false);
        current_ = false;  // nothing keeps the results current any more
    } else if (scan_ && !watcher_.Running() && !busy()) {
        StartWatcher();
        StartRecheck();
    }
    DataChanged();
}

bool MainWindow::ResolveDark() const {
    if (settings_.theme == 2) return true;
    if (settings_.theme == 1) return false;
    DWORD v = 1, sz = sizeof v;  // follow Windows "app mode"
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                 RRF_RT_REG_DWORD, nullptr, &v, &sz);
    return v == 0;
}

void MainWindow::ApplyTheme() {
    bool dark = ResolveDark();
    SetAccent(static_cast<int>(settings_.accent));
    SetDarkTheme(dark);
    BOOL d = dark;
    DwmSetWindowAttribute(hwnd_, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &d, sizeof d);
    COLORREF cap = dark ? RGB(0, 0, 0) : 0xFFFFFFFF;  // 0xFFFFFFFF = DWMWA_COLOR_DEFAULT (restores Mica)
    COLORREF txt = dark ? RGB(255, 255, 255) : 0xFFFFFFFF;
    DwmSetWindowAttribute(hwnd_, 35 /*DWMWA_CAPTION_COLOR*/, &cap, sizeof cap);
    DwmSetWindowAttribute(hwnd_, 36 /*DWMWA_TEXT_COLOR*/, &txt, sizeof txt);
    DwmSetWindowAttribute(hwnd_, 34 /*DWMWA_BORDER_COLOR*/, &cap, sizeof cap);
    // dark context menus (undocumented uxtheme ordinals 135/136, present on Windows 10 1903+; skipped if missing)
    static HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);  // system copy only, never one next to the exe
    if (ux) {
        if (auto f = reinterpret_cast<int(WINAPI*)(int)>(GetProcAddress(ux, MAKEINTRESOURCEA(135)))) f(dark ? 2 : 3);
        if (auto g = reinterpret_cast<void(WINAPI*)()>(GetProcAddress(ux, MAKEINTRESOURCEA(136)))) g();
    }
    EnumChildWindows(
        hwnd_,
        [](HWND c, LPARAM l) -> BOOL {
            bool dk = l != 0;
            const Theme& t = Colors();
            wchar_t cls[64];
            GetClassNameW(c, cls, 64);
            if (!wcscmp(cls, L"SysListView32")) {
                SetWindowTheme(c, dk ? L"DarkMode_Explorer" : L"Explorer", nullptr);
                ListView_SetBkColor(c, t.panel);
                ListView_SetTextBkColor(c, t.panel);
                ListView_SetTextColor(c, t.text);
                if (HWND hdr = ListView_GetHeader(c)) SetWindowTheme(hdr, dk ? L"DarkMode_ItemsView" : L"Explorer", nullptr);
                SetWindowSubclass(c, ListHeaderSubclass, 1, 0);  // header custom-draw goes to the list, not to our page
            } else if (!wcscmp(cls, L"SSInfo")) {
                SendMessageW(c, WM_APP_INFO_THEME, 0, 0);
            } else if (!wcscmp(cls, L"SSView")) {
                SetWindowTheme(c, dk ? L"DarkMode_Explorer" : nullptr, nullptr);  // dark scrollbar on scrolling pages
            } else if (!wcscmp(cls, L"ComboBox") || !wcscmp(cls, L"Edit") || !wcscmp(cls, L"ListBox")) {
                SetWindowTheme(c, dk ? L"DarkMode_CFD" : nullptr, nullptr);
            } else if (!wcscmp(cls, L"Button") && (GetWindowLongW(c, GWL_STYLE) & BS_TYPEMASK) != BS_OWNERDRAW) {
                SetWindowTheme(c, dk ? L"DarkMode_Explorer" : nullptr, nullptr);
            }
            return TRUE;
        },
        dark ? 1 : 0);
    RedrawWindow(hwnd_, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_FRAME | RDW_UPDATENOW);
}

void MainWindow::DropReferences() {
    basket_.clear();  // the nodes are about to disappear
    UpdateBasketUi();
    for (auto& p : pages_)
        if (p) p->DropReferences();
}

// ------------------------------------------------------------------ dialogs

void MainWindow::ShowMessage(const std::wstring& heading, const std::wstring& body, bool warning) {
    Td(hwnd_, heading, body, warning ? TD_WARNING_ICON : TD_INFORMATION_ICON, TDCBF_OK_BUTTON, {}, IDOK);
}

bool MainWindow::Confirm(const std::wstring& heading, const std::wstring& body, const wchar_t* okLabel, bool danger,
                         const wchar_t* footer) {
    return Td(hwnd_, heading, body, danger ? TD_ERROR_ICON : TD_WARNING_ICON, TDCBF_CANCEL_BUTTON, {{201, okLabel}},
              danger ? IDCANCEL : 201, {}, 0, nullptr, footer, danger) == 201;
}

// ------------------------------------------------------------------ scanning

void MainWindow::StartScan(std::vector<std::wstring> roots) {
    if (busy() || roots.empty()) return;
    {   // roots that are (inside) an ignored folder or drive are never scanned
        std::vector<std::wstring> kept;
        for (auto& r : roots)
            if (!IsIgnoredPath(r)) kept.push_back(r);
        if (kept.empty()) {
            ShowMessage(L"This location is in your ignore list.",
                        L"Remove it under Settings > Ignored folders and drives if you want to scan it.", false);
            return;
        }
        roots = std::move(kept);
    }
    for (auto& r : roots)
        if (!prot_.CanScan(r)) {
            ShowMessage(L"This location cannot be scanned.", L"The path is not a valid local folder or drive.", true);
            return;
        }
    scanning_ = true;
    lastCanceled_ = false;
    live_ = nullptr;
    liveOn_ = false;
    expItems_ = 0;
    if (!refreshTarget_ && scan_ && scan_->root && !scan_->canceled) {  // the last scan knows how many entries these roots hold: the best yardstick
        uint64_t sum = 0;
        bool all = true;
        for (const auto& r : roots) {
            ScanNode* n = FindNodeByPath(scan_->root.get(), r);
            if (!n || n->type != NodeType::Directory) all = false;
            else sum += static_cast<uint64_t>(n->files) + n->dirs;
        }
        if (all && sum >= 1000) expItems_ = sum;
    }
    eta_.Reset(expItems_ == 0);  // a first scan only has the used space to go on: be careful
    for (auto& p : watcher_.TakeDirty(~static_cast<size_t>(0))) syncQueue_.push_back(std::move(p));  // kept if the scan is canceled
    watcher_.Stop();  // a scan reads everything anyway; the watcher restarts when it finishes
    tray::SetAppWatching(false);  // meanwhile the background helper records changes
    valThread_.request_stop();
    if (!refreshTarget_) lastRoots_ = roots;  // what the "Refresh" button on Large Files rescans
    {
        std::lock_guard lk(shared_);
        progress_ = ScanProgress{};
        progress_.currentPath = L"Starting...";
        pending_.reset();
    }
    Logger::Get().Info(L"scan start: roots=%zu", roots.size());
    unsigned fixedWorkers = settings_.workers;
    bool goLive = !refreshTarget_;  // a partial refresh is grafted into the finished tree: nothing to browse meanwhile
    double scale = settings_.scanRatio / 1000.0;
    scanThread_ = std::jthread([this, roots, fixedWorkers, goLive, scale, ignored = settings_.ignored](std::stop_token st) {
        DirectoryScanner ds;
        ScanOptions opt;
        opt.workers = fixedWorkers;  // 0 = the scanner decides per disk (one thread for a hard drive, several for an SSD)
        opt.ignored = ignored;
        opt.expectedScale = scale;
        ScanCallbacks cb;
        cb.onStarted = [this, goLive](ScanResult* r) {
            if (!goLive) return;
            {
                std::lock_guard lk(shared_);
                liveNew_ = r;
            }
            PostMessageW(hwnd_, WM_APP_SCAN_LIVE, 0, 0);
        };
        cb.onProgress = [this](const ScanProgress& p) {
            {
                std::lock_guard lk(shared_);
                progress_ = p;
            }
            PostMessageW(hwnd_, WM_APP_SCAN_PROGRESS, 0, 0);
        };
        cb.onFinished = [this](std::unique_ptr<ScanResult> r) {
            {
                std::lock_guard lk(shared_);
                pending_ = std::move(r);
            }
            PostMessageW(hwnd_, WM_APP_SCAN_COMPLETE, 0, 0);
        };
        ds.Scan(roots, opt, cb, st);
    });
    UpdateScanUi();
    OnScanProgress();
}

void MainWindow::StopScan() {
    if (scanning_) {
        scanThread_.request_stop();
        SetStatus(L"Stopping scan...");
        EnableWindow(stop_, FALSE);
    }
}

void MainWindow::RefreshFolder(ScanNode* dir) {
    if (busy() || !dir || dir->type != NodeType::Directory) return;
    refreshTarget_ = dir;
    StartScan({BuildPath(dir)});
    if (!scanning_) refreshTarget_ = nullptr;
}

void MainWindow::UpdateScanUi() {
    bool s = scanning_;
    EnableWindow(stop_, s);
    ShowWindow(stop_, s ? SW_SHOW : SW_HIDE);  // nothing to stop when idle
    ShowWindow(prog_, s ? SW_SHOW : SW_HIDE);
    ShowWindow(details_, s ? SW_SHOW : SW_HIDE);
    if (!s) {
        showDetails_ = false;
        SetWindowTextW(details_, L"View more");
    }
    if (s) {  // starts indeterminate; OnScanProgress switches to a percentage once the drive's used space is known
        SetWindowLongW(prog_, GWL_STYLE, GetWindowLongW(prog_, GWL_STYLE) | PBS_MARQUEE);
        SendMessageW(prog_, PBM_SETMARQUEE, TRUE, 30);
    } else {
        SendMessageW(prog_, PBM_SETMARQUEE, FALSE, 0);
    }
    for (auto& p : pages_)
        if (p) p->OnBusyChanged();
    if (nav_) Layout();  // the header grows while scanning
}

void MainWindow::OnScanProgress() {
    ScanProgress p;
    {
        std::lock_guard lk(shared_);
        p = progress_;
    }
    if (!scanning_) return;
    std::wstring pct, left;
    const uint64_t items = p.files + p.dirs;
    const bool byItems = expItems_ > 0;
    if (byItems || p.expected > 0) {  // an earlier scan (entries) or the drive's used space (bytes) gives a percentage and a time estimate
        // Time depends on how many files and folders there are, not on how big they are: a disk of many small files takes far longer
        // than the same amount of data in big files. So the entry count of the previous scan is used when there is one; the used space
        // is only the rough guide of a first scan. If the disk grew past the old count the yardstick grows with it.
        const double done = byItems ? static_cast<double>(items) : static_cast<double>(p.allocated);
        const double total = byItems ? std::max<double>(static_cast<double>(expItems_), items * 1.1) : static_cast<double>(p.expected);
        const EtaResult e = eta_.Update(p.elapsedMs, done, total);
        const double frac = e.frac;
        LONG st = GetWindowLongW(prog_, GWL_STYLE);
        if (st & PBS_MARQUEE) {
            SendMessageW(prog_, PBM_SETMARQUEE, FALSE, 0);
            SetWindowLongW(prog_, GWL_STYLE, st & ~PBS_MARQUEE);
            SendMessageW(prog_, PBM_SETRANGE32, 0, 1000);
        }
        SendMessageW(prog_, PBM_SETPOS, static_cast<WPARAM>(frac * 1000), 0);
        pct = L"Progress: " + std::to_wstring(static_cast<int>(frac * 100)) + L"%";
        if (frac >= 0.97) left = L"Almost done";
        else if (!e.ready) left = L"Time left: estimating...";
        else left = L"Time left: about " + FormatDuration(static_cast<uint64_t>(e.seconds * 1000.0)) + (byItems ? L"" : L" (rough: first scan)");
    }
    // Normally just the percentage and the time left. "View more" adds the folder being scanned and the running totals.
    std::wstring line = (byItems || p.expected > 0) ? pct + L"     " + left : L"Files found: " + FormatCount(p.files) + L"     Elapsed: " + FormatDuration(p.elapsedMs);
    if (showDetails_) {
        line += L"     |     Files: " + FormatCount(p.files) + L"     Folders: " + FormatCount(p.dirs) + L"     Size analyzed: " + FormatBytes(p.bytes) +
                L"     Elapsed: " + FormatDuration(p.elapsedMs);
        if (p.hdd) line += L"     |     Hard drive: one folder at a time, to keep it fast";
        SetStatus(L"Scanning folder: " + p.currentPath);  // a folder, never a file
    } else {
        SetStatus(L"Scanning...");
    }
    SetWindowTextW(stats_, line.c_str());
    if (liveOn_ && GetTickCount64() - lastLiveTick_ > 1000) {  // the page being browsed catches up with the scan about once a second
        lastLiveTick_ = GetTickCount64();
        if (page_ == 1) analyzer_->Reload();
        else if (page_ == 3) treemap_->Reload();
    }
}

void MainWindow::OnScanComplete() {
    std::unique_ptr<ScanResult> r;
    {
        std::lock_guard lk(shared_);
        r = std::move(pending_);
    }
    if (scanThread_.joinable()) scanThread_.join();
    scanning_ = false;
    bool wasLive = liveOn_;
    liveOn_ = false;  // the tree is handed over below (or dropped): nothing may keep browsing it as "live"
    live_ = nullptr;
    {
        std::lock_guard lk(shared_);
        liveNew_ = nullptr;
    }
    ScanNode* target = refreshTarget_;
    refreshTarget_ = nullptr;
    if (!r) {
        UpdateScanUi();
        return;
    }
    Logger::Get().Info(L"scan end: canceled=%d files=%llu dirs=%llu bytes=%llu inaccessible=%llu reparse_skipped=%llu ms=%llu slow_disk=%d estimated_sizes=%d",
                       r->canceled ? 1 : 0, r->files, r->dirs, r->bytes, r->errors, r->skippedReparse, r->elapsedMs, r->slowDisk ? 1 : 0, r->estimatedSizes ? 1 : 0);
    std::wstring stats = L"Files: " + FormatCount(r->files) + L"     Folders: " + FormatCount(r->dirs) +
                         L"     Size analyzed: " + FormatBytes(r->bytes) + L"     Elapsed: " + FormatDuration(r->elapsedMs);
    if (r->estimatedSizes) stats += L"     (sizes on disk of compressed files are estimated)";
    if (r->canceled) {
        lastCanceled_ = !scan_;
        SetStatus(L"Scan canceled.");
        SetWindowTextW(stats_, stats.c_str());
        Layout();
        if (wasLive) DropReferences();  // pages were showing the half-scanned tree that is freed now
        FreeInBackground(std::move(r));
        UpdateScanUi();
        DataChanged();
        StartWatcher();  // the previous results (if any) are still current
        return;
    }
    std::wstring name = r->root->type == NodeType::Virtual ? L"All local drives" : BuildPath(r->root.get());
    SetStatus(L"Scan complete: " + name);
    SetWindowTextW(stats_, stats.c_str());
    Layout();
    DropReferences();
    syncQueue_.clear();
    ++gen_;  // listings still in flight belong to the old tree
    updateFt_ = NowFileTime();
    if (target) {
        Graft(target, std::move(r));
        treeDirty_ = true, ++treeRev_;  // the saved file predates this partial refresh: saved on exit
        UpdateSummary();
        UpdateScanUi();
        DataChanged();
        analyzer_->NavigateTo(target);
        StartWatcher();
        return;
    }
    FreeInBackground(std::move(scan_));
    scan_ = std::move(r);
    dataFt_ = updateFt_;
    current_ = true;
    treeDirty_ = true, ++treeRev_;  // until the saved scan has been written (StartSave below; also written on exit)
    cleared_ = false;
    settings_.lastFullScanDay = static_cast<uint32_t>(dataFt_ / kFileTimeDay);
    if (scan_->expected > 0 && scan_->allocated > 0) {  // learn how much of a drive's "used space" is really files, for next time
        double unscaled = static_cast<double>(scan_->expected) / (settings_.scanRatio / 1000.0);
        double ratio = static_cast<double>(scan_->allocated) / unscaled;
        settings_.scanRatio = static_cast<uint32_t>(std::clamp((settings_.scanRatio + ratio * 1000.0) / 2.0, 300.0, 1100.0));
    }
    settings_.Save();
    UpdateSummary();
    UpdateScanUi();
    DataChanged();
    if (!(wasLive && (page_ == 1 || page_ == 3))) BrowseTo(scan_->root.get());  // someone browsing the live scan stays where they are
    StartWatcher();
    StartSave();
}

// Writes the saved scan in the background: the scan is already reported as finished. While it runs the app counts as busy, so nothing
// can change the tree under the writer (deletes and new scans wait a few seconds).
void MainWindow::StartSave() {
    if (!settings_.rememberScan || !scan_ || saving_) return;
    saving_ = true;
    for (auto& p : pages_)
        if (p) p->OnBusyChanged();
    ScanResult* tree = scan_.get();
    std::vector<std::wstring> roots = lastRoots_;
    uint64_t ignHash = HashIgnored(settings_.ignored);
    bool hidden = settings_.showHidden, appData = settings_.showAppData;
    saveThread_ = std::jthread([this, tree, roots, ignHash, hidden, appData] {
        ScanStats s = ComputeStats(tree->root.get(), hidden, false, 10, appData);
        saveOk_ = SaveSnapshot(*tree, roots, ignHash, s, SnapshotPath());
        PostMessageW(hwnd_, WM_APP_SAVE_DONE, 0, 0);
    });
}

void MainWindow::OnSaveDone() {
    if (saveThread_.joinable()) saveThread_.join();
    saving_ = false;
    if (saveOk_) treeDirty_ = false;
    for (auto& p : pages_)
        if (p) p->OnBusyChanged();
    UpdateScanUi();
    PumpSync();  // changes noticed while the file was being written
}

// The scan created its tree: the Storage Analyzer and Treemap switch to it and follow it while it fills.
void MainWindow::OnScanLive() {
    ScanResult* r = nullptr;
    {
        std::lock_guard lk(shared_);
        r = liveNew_;
        liveNew_ = nullptr;
    }
    if (!r || !scanning_) return;
    live_ = r;
    liveOn_ = true;
    lastLiveTick_ = GetTickCount64();
    DropReferences();  // the pages let go of the previous tree
    analyzer_->Reload();
    treemap_->Reload();
}

// Replaces the subtree below `t` with the freshly scanned one and fixes every ancestor's totals.
void MainWindow::Graft(ScanNode* t, std::unique_ptr<ScanResult> r) {
    ScanNode* nr = r->root.get();
    if (!nr || nr->type != NodeType::Directory || !nr->dir) {
        FreeInBackground(std::move(r));
        return;
    }
    std::unique_ptr<DirData> old = ReplaceSubtree(t, *nr);
    if (old) std::thread([o = std::move(old)]() mutable { o.reset(); }).detach();  // free the replaced nodes off-thread
}

// ------------------------------------------------------------------ deleting

bool MainWindow::InSystemLocation(const ScanNode& n) const {
    if (n.type != NodeType::Directory || !(n.scanRoot || (n.parent && n.parent->scanRoot))) return false;
    std::wstring p = BuildPath(&n);
    return !path::IsDriveRoot(p) && prot_.IsSystemLocation(p);
}

bool MainWindow::HiddenFromLists(const ScanNode& n) const {
    if (n.attrs & FILE_ATTRIBUTE_SYSTEM) return true;
    if (!settings_.showHidden && (n.attrs & FILE_ATTRIBUTE_HIDDEN)) return true;
    return n.type == NodeType::Directory && ((!settings_.showAppData && IsAppDataRoot(&n)) || InSystemLocation(n));
}

void MainWindow::DeleteItems(std::vector<ScanNode*> nodes, DeleteMode mode) {
    if (busy() || nodes.empty()) return;
    struct Hold {  // dialogs below run a message loop: no automatic tree edits while this function holds node pointers
        int& c;
        explicit Hold(int& x) : c(x) { ++c; }
        ~Hold() { --c; }
    } hold(syncHold_);
    std::unordered_set<ScanNode*> sel(nodes.begin(), nodes.end());
    std::vector<DelItem> items;
    int blocked = 0;
    bool warn = false;
    std::wstring reason;
    uint64_t total = 0;
    for (ScanNode* n : nodes) {
        bool nested = n->removed;
        for (ScanNode* p = n->parent; p && !nested; p = p->parent) nested = sel.count(p) != 0;  // parent already covers it
        if (nested) continue;
        std::wstring path = BuildPath(n);
        ProtectionInfo pi = prot_.Classify(path);  // layer 1 (the service re-checks again before acting)
        if (pi.level >= ProtectionLevel::NoDelete) {
            ++blocked;
            if (reason.empty()) reason = pi.reason;
            continue;
        }
        {   // deleting a folder would also delete an ignored folder inside it, which the user asked to leave alone
            std::wstring canon = path::Canonicalize(path);
            bool holdsIgnored = false;
            for (const auto& ig : settings_.ignored)
                if (!path::EqualsNoCase(ig, canon) && path::IsSameOrUnder(ig, canon)) holdsIgnored = true;
            if (holdsIgnored) {
                ++blocked;
                if (reason.empty())
                    reason = L"This folder contains a folder from your ignore list, and deleting it would delete that too. "
                             L"Remove the entry in Settings first, or delete items inside it instead.";
                continue;
            }
        }
        if (pi.level == ProtectionLevel::Caution) warn = true;
        total += n->size;
        items.push_back({n, path, n->size});
    }
    if (items.empty()) {
        ShowMessage(L"These items cannot be deleted.", reason.empty() ? L"They are protected." : reason, true);
        return;
    }

    std::wstring head = items.size() == 1 ? L"\"" + path::Leaf(items[0].path) + L"\"" : FormatCount(items.size()) + L" items";
    std::wstring extra;
    if (warn) extra += L"\n\nWarning: this location is in AppData/ProgramData and may contain important application data.";
    if (blocked) extra += L"\n\n" + Plural(static_cast<uint64_t>(blocked), L"protected item was", L"protected items were") + L" excluded.";

    bool permanent = false;
    if (mode == DeleteMode::Ask) {
        int radio = 0;
        int r = Td(hwnd_, L"Delete " + head + L"?",
                   Describe(items, total) + L"\n\nChoose how you want to remove " + (items.size() == 1 ? L"this item:" : L"these items:") + extra,
                   TD_WARNING_ICON, TDCBF_CANCEL_BUTTON, {{201, L"Continue"}}, 201,
                   {{101, L"Move to Recycle Bin"}, {102, L"Delete Permanently"}}, 101, &radio);
        if (r != 201) return;
        permanent = radio == 102;
        if (permanent && settings_.requireSecondPermanentConfirm) {
            if (!Confirm(L"Permanently delete " + (items.size() == 1 ? head : FormatCount(items.size()) + L" items") + L"?",
                         head + L"\n" + FormatBytes(total) + L"\n\nThis cannot be undone.", L"Delete Permanently\nThe items do not go to the Recycle Bin", true))
                return;
        }
    } else if (mode == DeleteMode::Recycle) {
        if (settings_.askBeforeRecycle &&
            !Confirm(L"Move " + (items.size() == 1 ? head : FormatCount(items.size()) + L" items") + L" to the Recycle Bin?",
                     Describe(items, total) + extra, L"Move to Recycle Bin", false,
                     L"Items in the Recycle Bin still use disk space until it is emptied."))
            return;
    } else {
        permanent = true;
        if (!Confirm(L"Permanently delete " + (items.size() == 1 ? L"this item" : FormatCount(items.size()) + L" items") + L"?",
                     head + L"\n" + FormatBytes(total) + extra + L"\n\nThis cannot be undone.", L"Delete Permanently\nThe items do not go to the Recycle Bin", true))
            return;
    }
    StartDelete(std::move(items), permanent);
}

void MainWindow::StartDelete(std::vector<DelItem> items, bool permanent) {
    auto job = std::make_shared<DelJob>();
    job->permanent = permanent;
    job->items = std::move(items);
    delJob_ = job;
    deleting_ = true;
    SetStatus(permanent ? L"Deleting..." : L"Moving to the Recycle Bin...");
    UpdateScanUi();
    delThread_ = std::jthread([this, job](std::stop_token) {
        std::vector<std::wstring> paths;
        for (auto& i : job->items) paths.push_back(i.path);
        FileOperationService svc(prot_);  // enforces protection again, independent of the UI
        job->result = job->permanent ? svc.PermanentlyDelete(paths) : svc.MoveToRecycleBin(paths, hwnd_);
        PostMessageW(hwnd_, WM_APP_DELETE_DONE, 0, 0);
    });
}

void MainWindow::OnDeleteDone() {
    if (delThread_.joinable()) delThread_.join();
    deleting_ = false;
    auto job = delJob_;
    if (!job) return;
    size_t ok = 0, gone = 0;
    uint64_t freed = 0;
    std::vector<std::wstring> parents;  // re-listed afterwards so the tree matches the disk, not just the delete result
    for (const auto& it : job->items) parents.push_back(path::Parent(path::Canonicalize(it.path)));
    std::sort(parents.begin(), parents.end());
    parents.erase(std::unique(parents.begin(), parents.end()), parents.end());
    for (size_t i = 0; i < job->items.size() && i < job->result.items.size(); ++i) {
        FileOperationError e = job->result.items[i].error;
        if (e == FileOperationError::None || e == FileOperationError::PathNotFound) {
            DetachFromTree(job->items[i].node);  // update parents / counts without rescanning
            if (e == FileOperationError::None) {
                ++ok;
                freed += job->items[i].size;
            } else {
                ++gone;
            }
        }
    }
    // Trust the disk, not the result code: an item reported as failed may be gone (recycled but reported an odd code),
    // and a folder that was only partly deleted needs a rescan to show its real size.
    std::vector<ScanNode*> leftovers;
    ScanNode* partial = nullptr;
    for (size_t i = 0; i < job->items.size() && i < job->result.items.size(); ++i) {
        FileOperationError e = job->result.items[i].error;
        if (e == FileOperationError::None || e == FileOperationError::PathNotFound) continue;
        leftovers.push_back(job->items[i].node);
    }
    PruneMissing(leftovers);
    for (ScanNode* n : leftovers)
        if (!n->removed && n->type == NodeType::Directory && job->permanent && !partial) partial = n;  // rescan just that folder
    std::wstring failures;
    for (FileOperationError e : {FileOperationError::AccessDenied, FileOperationError::FileInUse, FileOperationError::ProtectedPath,
                                 FileOperationError::DriveUnavailable, FileOperationError::Canceled, FileOperationError::Unknown}) {
        size_t n = job->result.CountOf(e);
        if (n) failures += Plural(n, L"item", L"items") + L" could not be deleted: " + ErrorText(e) + L".\n";
    }
    std::wstring done;
    if (ok) {
        done = (job->permanent ? L"Permanently deleted " : L"Moved ") + FormatCount(ok) + (ok == 1 ? L" item (" : L" items (") +
               FormatBytes(freed) + (job->permanent ? L" freed)." : L") to the Recycle Bin. Disk space is only released when the Recycle Bin is emptied.");
    }
    if (gone)
        done += (done.empty() ? L"" : L" ") + Plural(static_cast<uint64_t>(gone), L"item no longer existed and was", L"items no longer existed and were") +
                L" removed from the list.";
    if (done.empty()) done = L"Nothing was deleted.";
    SetStatus(done);
    DataChanged();
    if (ok && failures.empty()) Toast(job->permanent ? L"Deleted " + FormatCount(ok) + (ok == 1 ? L" item" : L" items") + L" (" + FormatBytes(freed) + L" freed)"
                                                     : L"Moved " + FormatCount(ok) + (ok == 1 ? L" item" : L" items") + L" to the Recycle Bin");
    if (!failures.empty()) ShowMessage(L"Some items could not be deleted.", failures + L"\nThe list is being refreshed.", true);
    delJob_.reset();
    UpdateScanUi();
    dash_->Reload();                       // drive free space changes
    if (partial) RefreshFolder(partial);   // some files of a folder were deleted, others (locked) were not
    treeDirty_ = true, ++treeRev_;
    if (settings_.autoUpdate) SyncPaths(std::move(parents));
}

bool MainWindow::IsIgnoredPath(const std::wstring& p) const {
    std::wstring c = path::Canonicalize(p);
    if (c.empty()) return false;
    for (const auto& ig : settings_.ignored)
        if (path::IsSameOrUnder(c, ig)) return true;
    return false;
}

// Called after the ignore list in Settings changed: save it and hide newly ignored folders from the results already on
// screen (no rescan needed). Removed entries come back with the next scan/refresh.
void MainWindow::IgnoreListChanged() {
    settings_.Save();
    if (!busy() && scan_ && !settings_.ignored.empty()) {
        DropReferences();
        HideIgnoredInTree();
        treeDirty_ = true, ++treeRev_;
    }
    if (scan_ && !busy()) StartWatcher();  // new ignore list
    DataChanged();
    Toast(settings_.ignored.empty() ? L"Ignore list is empty" : L"Ignore list updated: " + Plural(settings_.ignored.size(), L"entry", L"entries"));
}

void MainWindow::Rescan() {
    if (!busy() && !lastRoots_.empty()) StartScan(lastRoots_);
}

// ------------------------------------------------------------------ window procedures

LRESULT MainWindow::OnMessage(UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_CREATE:
            return OnCreate() ? 0 : -1;
        case WM_SIZE:
            if (w != SIZE_MINIMIZED && nav_) Layout();
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mi = reinterpret_cast<MINMAXINFO*>(l);
            mi->ptMinTrackSize = {S(920), S(600)};
            return 0;
        }
        case WM_DPICHANGED: {
            dpi_ = HIWORD(w);
            auto* r = reinterpret_cast<RECT*>(l);
            SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            MakeFonts();
            ApplyFont(hwnd_);
            Layout();
            DataChanged();
            return 0;
        }
        case WM_SETTINGCHANGE:
            if (l && settings_.theme == 0 && !wcscmp(reinterpret_cast<const wchar_t*>(l), L"ImmersiveColorSet")) ApplyTheme();
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd_, &ps);
            RECT rc;
            GetClientRect(hwnd_, &rc);
            RECT hdr{S(210), 0, rc.right, HeaderH()};
            FillRect(dc, &hdr, PanelBrush());
            HPEN pen = CreatePen(PS_SOLID, 1, Colors().border);
            HGDIOBJ old = SelectObject(dc, pen);
            MoveToEx(dc, hdr.left, hdr.bottom - 1, nullptr);
            LineTo(dc, hdr.right, hdr.bottom - 1);
            SelectObject(dc, old);
            DeleteObject(pen);
            EndPaint(hwnd_, &ps);
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            HDC dc = reinterpret_cast<HDC>(w);
            SetTextColor(dc, reinterpret_cast<HWND>(l) == stats_ ? Colors().muted : Colors().text);
            SetBkColor(dc, Colors().panel);
            return reinterpret_cast<LRESULT>(PanelBrush());
        }
        case WM_DRAWITEM:
            if (l && reinterpret_cast<DRAWITEMSTRUCT*>(l)->CtlType == ODT_BUTTON) {
                DrawFlatButton(reinterpret_cast<DRAWITEMSTRUCT*>(l));
                return TRUE;
            }
            break;
        case WM_COMMAND:
            if (LOWORD(w) == kStopId) StopScan();
            else if (LOWORD(w) == kDetailsId) {
                showDetails_ = !showDetails_;
                SetWindowTextW(details_, showDetails_ ? L"View less" : L"View more");
                InvalidateRect(details_, nullptr, TRUE);
                OnScanProgress();
            }
            else if (LOWORD(w) == kBasketDelId) DeleteBasket();
            else if (LOWORD(w) == kBasketClearId) ClearBasket();
            return 0;
        case WM_DROPFILES:
            OnDropFiles(reinterpret_cast<HDROP>(w));
            return 0;
        case WM_SETFOCUS:
            if (nav_) SetFocus(nav_);
            return 0;
        case WM_APP_SCAN_PROGRESS:
            OnScanProgress();
            return 0;
        case WM_APP_SCAN_LIVE:
            OnScanLive();
            return 0;
        case WM_APP_SAVE_DONE:
            OnSaveDone();
            return 0;
        case WM_APP_SCAN_COMPLETE:
            OnScanComplete();
            return 0;
        case WM_APP_DELETE_DONE:
            OnDeleteDone();
            return 0;
        case WM_APP_SNAPSHOT_LOADED:
            OnSnapshotLoaded();
            return 0;
        case WM_APP_VALIDATED:
            OnValidated();
            return 0;
        case WM_APP_SYNC_DONE:
            OnSyncDone();
            return 0;
        case WM_TIMER:
            if (w == 1) OnSyncTick();
            return 0;
        case WM_CLOSE:
            EndSession();
            DestroyWindow(hwnd_);
            return 0;
        case WM_ENDSESSION:  // Windows signs out or shuts down with the app open: no WM_CLOSE comes, and the process ends right after
            if (w) {
                ShutdownBlockReasonCreate(hwnd_, L"Saving the scan");
                EndSession();
                ShutdownBlockReasonDestroy(hwnd_);
            }
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd_, 1);
            Logger::Get().Info(L"application exit");
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd_, m, w, l);
}

namespace {
bool g_navKeyboard = false;  // the nav list was last used with the keyboard
}

void MainWindow::PaintNav(HWND h) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
    HGDIOBJ oldBmp = SelectObject(mem, bmp);
    {  // soft "glass" sheen: vertical gradient
        auto vtx = [](LONG x, LONG y, COLORREF c) {
            return TRIVERTEX{x, y, static_cast<COLOR16>(GetRValue(c) << 8), static_cast<COLOR16>(GetGValue(c) << 8),
                             static_cast<COLOR16>(GetBValue(c) << 8), 0};
        };
        TRIVERTEX tv[2] = {vtx(0, 0, Colors().navTop), vtx(rc.right, rc.bottom, Colors().navBot)};
        GRADIENT_RECT gr{0, 1};
        GradientFill(mem, tv, 2, &gr, 1, GRADIENT_FILL_RECT_V);
    }
    SetBkMode(mem, TRANSPARENT);

    HGDIOBJ oldFont = SelectObject(mem, title_);
    SetTextColor(mem, Colors().accent);
    RECT t{S(20), S(18), rc.right - S(8), S(60)};
    DrawTextW(mem, L"StorageScope", -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    int itemH = S(42), y0 = S(76);
    for (int i = 0; i < kNavCount; ++i) {
        RECT r{S(8), y0 + i * itemH, rc.right - S(8), y0 + (i + 1) * itemH - S(4)};
        bool sel = i == page_;
        if (sel) {
            HBRUSH b = CreateSolidBrush(Colors().accentSoft);
            FillRect(mem, &r, b);
            DeleteObject(b);
            RECT bar{r.left, r.top + S(8), r.left + S(3), r.bottom - S(8)};
            HBRUSH ab = CreateSolidBrush(Colors().accent);
            FillRect(mem, &bar, ab);
            DeleteObject(ab);
        }
        SelectObject(mem, sel ? bold_ : font_);
        SetTextColor(mem, Colors().text);
        RECT tr{r.left + S(16), r.top, r.right, r.bottom};
        DrawTextW(mem, kNavItems[i], -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        if (sel && GetFocus() == h && g_navKeyboard) {  // focus ring only after keyboard use; a mouse click needs none
            RECT fr = r;
            InflateRect(&fr, 1, 1);
            FillRoundRectAA(mem, fr, S(6), Colors().accentSoft, Colors().accent, 1.5f);
            SelectObject(mem, bold_);
            RECT tr2{r.left + S(16), r.top, r.right, r.bottom};
            SetTextColor(mem, Colors().text);
            DrawTextW(mem, kNavItems[i], -1, &tr2, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        }
    }
    SelectObject(mem, oldFont);
    // right border
    HPEN pen = CreatePen(PS_SOLID, 1, Colors().border);
    HGDIOBJ oldPen = SelectObject(mem, pen);
    MoveToEx(mem, rc.right - 1, 0, nullptr);
    LineTo(mem, rc.right - 1, rc.bottom);
    SelectObject(mem, oldPen);
    DeleteObject(pen);
    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(h, &ps);
}

LRESULT CALLBACK MainWindow::NavProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    MainWindow* self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    switch (m) {
        case WM_NCCREATE:
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
            break;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            if (self) self->PaintNav(h);
            return 0;
        case WM_GETDLGCODE:
            return DLGC_WANTARROWS;
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_LBUTTONDOWN:
            g_navKeyboard = false;
            if (self) {
                int i = (GET_Y_LPARAM(l) - self->S(76)) / self->S(42);
                if (GET_Y_LPARAM(l) >= self->S(76) && i >= 0 && i < kNavCount) self->ShowPage(i);
                SetFocus(h);
            }
            return 0;
        case WM_KEYDOWN:
            g_navKeyboard = true;
            InvalidateRect(h, nullptr, FALSE);
            if (self && (w == VK_UP || w == VK_DOWN)) {
                int i = self->page_ + (w == VK_DOWN ? 1 : -1);
                self->ShowPage(std::clamp(i, 0, kNavCount - 1));
                return 0;
            }
            break;
    }
    return DefWindowProcW(h, m, w, l);
}

}  // namespace ss
