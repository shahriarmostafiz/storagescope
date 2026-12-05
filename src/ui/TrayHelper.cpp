#include "ui/TrayHelper.h"

#include <shellapi.h>

#include <algorithm>
#include <unordered_set>

#include "app/Settings.h"
#include "filesystem/ChangeWatcher.h"
#include "filesystem/PathUtils.h"
#include "scanner/ScanSnapshot.h"
#include "utils/Logger.h"

namespace ss::tray {
namespace {

constexpr wchar_t kHelperMutex[] = L"Local\\StorageScopeTray";
constexpr wchar_t kAppMutex[] = L"Local\\StorageScopeApp";
constexpr wchar_t kHelperClass[] = L"StorageScopeTrayWnd";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"StorageScopeTray";
constexpr UINT kTrayMsg = WM_APP + 1;
constexpr UINT_PTR kTimer = 1;
constexpr size_t kMaxListed = 20000;  // beyond this the list says "too many, check everything" (about 3 MB of paths at most)

std::wstring JournalPath() { return Settings::AppDataDir() + L"\\changes.txt"; }
std::wstring WatchPath() { return Settings::AppDataDir() + L"\\watch.txt"; }        // helper: start time, state, roots
std::wstring AppEndPath() { return Settings::AppDataDir() + L"\\appwatch.txt"; }    // app: when it stopped watching with current data
std::wstring SnapPath() { return Settings::AppDataDir() + L"\\lastscan.bin"; }

uint64_t NowFt() {
    FILETIME f;
    GetSystemTimeAsFileTime(&f);
    return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
}

std::string Utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring Wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::vector<std::string> Lines(const std::wstring& file) {
    std::vector<std::string> out;
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER sz{};
    std::string data;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart < (64ll << 20)) {  // a list is small; refuse anything absurd
        data.resize(static_cast<size_t>(sz.QuadPart));
        DWORD got = 0;
        if (!ReadFile(h, data.data(), static_cast<DWORD>(data.size()), &got, nullptr)) got = 0;
        data.resize(got);
    }
    CloseHandle(h);
    size_t p = 0;
    while (p < data.size()) {
        size_t e = data.find('\n', p);
        if (e == std::string::npos) e = data.size();
        if (e > p) out.push_back(data.substr(p, e - p));
        p = e + 1;
    }
    return out;
}

bool AppendFile(const std::wstring& file, const std::string& text) {
    HANDLE h = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &w, nullptr) && w == text.size();
    FlushFileBuffers(h);  // also written while Windows shuts down
    CloseHandle(h);
    return ok;
}

bool WriteWhole(const std::wstring& file, const std::string& text) {  // temp file + rename: never half written
    std::wstring tmp = file + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD w = 0;
    bool ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &w, nullptr) && w == text.size();
    FlushFileBuffers(h);
    CloseHandle(h);
    return ok && MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

bool Exists(const wchar_t* mutexName) {
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, mutexName);
    if (!h) return false;
    CloseHandle(h);
    return true;
}

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

std::wstring ExePath() {
    wchar_t b[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, b, static_cast<DWORD>(std::size(b)));
    return std::wstring(b, n);
}

std::vector<std::wstring> CanonRoots(const std::vector<std::wstring>& roots) {
    std::vector<std::wstring> out;
    for (const auto& r : roots) {
        std::wstring c = path::Canonicalize(r);
        if (!c.empty()) out.push_back(c);
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return Lower(a) < Lower(b); });
    return out;
}

bool SameRoots(const std::vector<std::wstring>& a, const std::vector<std::wstring>& b) {  // both sorted by CanonRoots
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (Lower(a[i]) != Lower(b[i])) return false;
    return true;
}

// watch.txt: line 1 = FILETIME the watching began, line 2 = "running" or "ended" (ended by sign-out / shutdown), then the roots.
struct WatchInfo {
    uint64_t start = 0;
    bool ended = false;
    std::vector<std::wstring> roots;
};

bool ReadWatch(WatchInfo& wi) {
    auto l = Lines(WatchPath());
    if (l.size() < 2) return false;
    wi.start = _strtoui64(l[0].c_str(), nullptr, 10);
    wi.ended = l[1] == "ended";
    for (size_t i = 2; i < l.size(); ++i) wi.roots.push_back(Wide(l[i]));
    wi.roots = CanonRoots(wi.roots);
    return wi.start != 0;
}

bool WriteWatch(const WatchInfo& wi) {
    std::string s = std::to_string(wi.start) + "\n" + (wi.ended ? "ended" : "running") + "\n";
    for (const auto& r : wi.roots) s += Utf8(r) + "\n";
    return WriteWhole(WatchPath(), s);
}

// ------------------------------------------------------------------ the helper process

struct State {
    ChangeWatcher watcher;
    WatchInfo watch;  // what this helper wrote to watch.txt
    uint64_t snapMod = 0;
    bool configured = false, appWatching = false, sessionEnding = false;
    std::unordered_set<std::wstring> written;  // folders already in the list file (lower case)
    bool capped = false, overflowWritten = false;
    size_t appended = 0;
    HINSTANCE hi = nullptr;
    HWND wnd = nullptr;
    NOTIFYICONDATAW nid{};
    UINT taskbarCreated = 0;
} g;

void Configure() {  // follow the saved scan: watch the drives it covers
    Settings s;
    s.Load();
    if (!s.backgroundUpdates) {  // a sign-in entry left behind must not watch anything
        Logger::Get().Info(L"tray: background updates are off in Settings: exiting");
        DestroyWindow(g.wnd);
        return;
    }
    SnapshotSummary sum;
    std::vector<std::wstring> roots;
    if (ReadSnapshotSummary(SnapPath(), sum)) roots = CanonRoots(sum.roots);
    if (g.configured && SameRoots(roots, g.watch.roots)) return;
    bool first = !g.configured;
    g.configured = true;
    g.watcher.Stop();
    if (roots.empty()) {
        g.watch = {};
        DeleteFileW(WatchPath().c_str());
        Logger::Get().Info(L"tray: no saved scan: nothing to watch");
        return;
    }
    WatchInfo prev;
    bool handOver = first && ReadWatch(prev) && prev.ended && SameRoots(prev.roots, roots);
    g.watcher.Start(roots, s.ignored, [] {});  // polled by the timer
    g.watch.roots = roots;
    g.watch.ended = false;
    g.watch.start = handOver ? prev.start : NowFt();  // a fresh start: whatever happened before it is unknown
    WriteWatch(g.watch);
    Logger::Get().Info(L"tray: watching %zu root(s); %s", roots.size(),
                       handOver ? L"continuing from the previous session (ended by sign-out or shutdown)" : L"new start (earlier changes are unknown)");
}

void Record(bool force) {  // move what the watcher saw into the list file; `force`: also while the app watches (session end)
    bool app = Exists(kAppMutex);
    if (app != g.appWatching) {
        g.appWatching = app;
        Logger::Get().Info(app ? L"tray: the app is watching: pausing the list" : L"tray: the app stopped watching: recording changes");
    }
    if (app && !force) {  // the open app sees the same changes itself, and writes what it has not applied when it closes
        g.watcher.TakeDirty(~static_cast<size_t>(0));
        g.watcher.TakeOverflow();
        return;
    }
    if (GetFileAttributesW(JournalPath().c_str()) == INVALID_FILE_ATTRIBUTES) {  // the app took the file: start a new one
        g.written.clear();
        g.capped = g.overflowWritten = false;
    }
    std::string out;
    bool ov = g.watcher.TakeOverflow();
    size_t n = 0;
    for (const auto& p : g.watcher.TakeDirty(kMaxListed)) {
        if (g.capped) break;
        if (g.written.size() >= kMaxListed) {
            g.capped = ov = true;
            break;
        }
        if (g.written.insert(Lower(p)).second) {
            out += Utf8(p) + "\n";
            ++n;
        }
    }
    if (ov && !g.overflowWritten) {
        out += "!\n";
        g.overflowWritten = true;
        Logger::Get().Info(L"tray: too many changes to list one by one: the app will re-check everything");
    }
    if (!out.empty() && !AppendFile(JournalPath(), out)) Logger::Get().Error(L"tray: could not write the change list");
    g.appended += n;
}

void Tick() {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    uint64_t mod = 0;
    if (GetFileAttributesExW(SnapPath().c_str(), GetFileExInfoStandard, &d))
        mod = (static_cast<uint64_t>(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime;
    if (!g.configured || mod != g.snapMod) {
        g.snapMod = mod;
        Configure();
        if (!g.wnd || !IsWindow(g.wnd)) return;  // exited (turned off)
    }
    Record(false);
}

void OpenApp() {
    if (HWND w = FindWindowW(L"StorageScopeMain", nullptr)) {
        if (IsIconic(w)) ShowWindow(w, SW_RESTORE);
        SetForegroundWindow(w);
        return;
    }
    ShellExecuteW(nullptr, L"open", ExePath().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void AddIcon(HWND w) {
    g.nid = {sizeof g.nid};
    g.nid.hWnd = w;
    g.nid.uID = 1;
    g.nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g.nid.uCallbackMessage = kTrayMsg;
    g.nid.hIcon = static_cast<HICON>(LoadImageW(g.hi, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    wcscpy_s(g.nid.szTip, L"StorageScope");
    Shell_NotifyIconW(NIM_ADD, &g.nid);
}

LRESULT CALLBACK Proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == g.taskbarCreated && m) {  // Explorer restarted: the icon is gone
        AddIcon(w);
        return 0;
    }
    switch (m) {
        case WM_TIMER:
            Tick();
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:  // sign-out or shutdown: hand over to the next helper. The process may be ended right after this returns.
            if (wp && !g.sessionEnding && g.watch.start) {
                g.sessionEnding = true;
                Record(true);
                g.watch.ended = true;
                WriteWatch(g.watch);
                Logger::Get().Info(L"tray: Windows is ending the session: %zu folder(s) listed, handing over", g.appended);
            }
            return 0;
        case kTrayMsg:
            if (lp == WM_LBUTTONDBLCLK) OpenApp();
            else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                HMENU menu = CreatePopupMenu();
                AppendMenuW(menu, MF_STRING, 1, L"Open StorageScope");
                AppendMenuW(menu, MF_STRING, 2, L"Pause until next sign-in");
                AppendMenuW(menu, MF_STRING | (Exists(kAppMutex) ? MF_GRAYED : 0), 3, L"Turn off background updates");  // saved in Settings, so it must not race the open app
                POINT pt;
                GetCursorPos(&pt);
                SetForegroundWindow(w);  // so the menu closes when the user clicks elsewhere
                UINT cmd = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, w, nullptr));
                DestroyMenu(menu);
                if (cmd == 1) OpenApp();
                else if (cmd == 2) {
                    Logger::Get().Info(L"tray: paused by the user");
                    PostMessageW(w, WM_CLOSE, 0, 0);
                } else if (cmd == 3) {
                    Settings s;
                    s.Load();
                    s.backgroundUpdates = false;
                    s.Save();
                    Logger::Get().Info(L"tray: turned off by the user");
                    Apply(false);  // removes the sign-in entry and closes this helper
                }
            }
            return 0;
        case WM_CLOSE:
            DestroyWindow(w);
            return 0;
        case WM_DESTROY:
            KillTimer(w, kTimer);
            Shell_NotifyIconW(NIM_DELETE, &g.nid);
            g.watcher.Stop();
            if (!g.sessionEnding) DeleteFileW(WatchPath().c_str());  // stopped while the user is signed in: the next start is not trusted
            Logger::Get().Info(L"tray: exit");
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

HANDLE g_appMutex = nullptr;  // the full app's "I am watching" flag

}  // namespace

int Run(HINSTANCE hi) {
    HANDLE inst = CreateMutexW(nullptr, TRUE, kHelperMutex);
    if (!inst || GetLastError() == ERROR_ALREADY_EXISTS) return 0;  // one helper is enough
    Logger::Get().Info(L"tray: started (pid %lu)", GetCurrentProcessId());
    g.hi = hi;
    g.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = Proc;
    wc.hInstance = hi;
    wc.lpszClassName = kHelperClass;
    RegisterClassExW(&wc);
    // A hidden top-level window (not message-only): it receives TaskbarCreated and the sign-out / shutdown messages.
    g.wnd = CreateWindowExW(WS_EX_TOOLWINDOW, kHelperClass, L"StorageScope helper", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, hi, nullptr);
    if (!g.wnd) return 1;
    AddIcon(g.wnd);
    SetTimer(g.wnd, kTimer, 5000, nullptr);
    Tick();
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CloseHandle(inst);
    return 0;
}

// ------------------------------------------------------------------ the full app

void SetAppWatching(bool on) {
    if (on && !g_appMutex) g_appMutex = CreateMutexW(nullptr, FALSE, kAppMutex);
    if (!on && g_appMutex) {
        CloseHandle(g_appMutex);
        g_appMutex = nullptr;
    }
}

void AppSessionEnded(bool current, const std::vector<std::wstring>& pending) {
    std::string out;
    for (const auto& p : pending) out += Utf8(p) + "\n";
    bool ok = out.empty() || AppendFile(JournalPath(), out);
    if (current && ok) WriteWhole(AppEndPath(), std::to_string(NowFt()) + "\n");
    else DeleteFileW(AppEndPath().c_str());
    SetAppWatching(false);
    Logger::Get().Info(L"background updates: app stopped watching (%s, %zu pending folder(s) handed to the helper)",
                       current && ok ? L"data was current" : L"data may be out of date", pending.size());
}

void Apply(bool on) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        if (on) {
            std::wstring cmd = L"\"" + ExePath() + L"\" /tray";
            RegSetValueExW(k, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()), static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
        } else {
            RegDeleteValueW(k, kRunValue);
        }
        RegCloseKey(k);
    }
    if (on) {
        if (Exists(kHelperMutex)) return;
        std::wstring exe = ExePath(), cmd = L"\"" + exe + L"\" /tray";
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        // Break away from a job the app may run in (a launcher that ends its job would take the helper with it).
        BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS | CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &si, &pi);
        if (!ok) ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, nullptr, &si, &pi);
        if (ok) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        Logger::Get().Info(L"background updates: helper %s", ok ? L"started" : L"could not be started");
    } else {
        if (HWND w = FindWindowW(kHelperClass, nullptr)) PostMessageW(w, WM_CLOSE, 0, 0);
        DeleteFileW(JournalPath().c_str());
        DeleteFileW(WatchPath().c_str());
        DeleteFileW(AppEndPath().c_str());
    }
}

Journal TakeJournal(const std::vector<std::wstring>& roots) {
    Journal j;
    std::wstring taken = JournalPath() + L".taken";
    if (MoveFileExW(JournalPath().c_str(), taken.c_str(), MOVEFILE_REPLACE_EXISTING)) {  // atomic: the helper starts a new file
        for (const auto& l : Lines(taken)) {
            if (l == "!") j.overflow = true;
            else j.paths.push_back(Wide(l));
        }
        DeleteFileW(taken.c_str());
    }
    auto end = Lines(AppEndPath());
    DeleteFileW(AppEndPath().c_str());  // valid once: if this session ends badly, the next start must not trust an old mark
    uint64_t appEnd = end.empty() ? 0 : _strtoui64(end[0].c_str(), nullptr, 10);
    WatchInfo wi;
    if (!Exists(kHelperMutex)) j.why = L"the helper is not running";
    else if (!ReadWatch(wi) || wi.ended) j.why = L"the helper has not started watching yet";
    else if (!SameRoots(wi.roots, CanonRoots(roots))) j.why = L"the helper watches other drives than the saved scan";
    else if (!appEnd) j.why = L"the last session did not end with current data";
    else if (wi.start > appEnd) j.why = L"the helper started after the app last stopped watching";
    else if (j.overflow) j.why = L"there were too many changes to list";
    else {
        j.trusted = true;
        j.why = L"the helper watched the whole time";
    }
    return j;
}

}  // namespace ss::tray
