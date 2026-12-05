#include <windows.h>

#include <commctrl.h>
#include <objbase.h>

#include "app/Settings.h"
#include "ui/MainWindow.h"
#include "ui/TrayHelper.h"
#include "utils/Logger.h"

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR cmd, int nShow) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);  // no "insert disk" dialogs for empty drives
    ss::Logger::Get().Init(ss::Settings::AppDataDir() + L"\\logs");
    if (cmd && wcsstr(cmd, L"/tray")) return ss::tray::Run(hi);     // background helper: no window, no scan in memory
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return 1;
    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);
    int rc = ss::MainWindow::Run(hi, nShow);
    CoUninitialize();
    return rc;
}
