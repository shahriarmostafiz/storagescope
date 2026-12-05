#pragma once
#include <windows.h>
#include <shellapi.h>  // HDROP

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/Settings.h"
#include "filesystem/ChangeWatcher.h"
#include "operations/FileOperationService.h"
#include "safety/PathProtectionService.h"
#include "scanner/IScanner.h"
#include "scanner/ScanSnapshot.h"
#include "scanner/TreeSync.h"
#include "utils/EtaEstimator.h"

namespace ss {

class View;
class DashboardView;
class AnalyzerView;
class LargeFilesView;
class TempFilesView;
class SettingsView;
class TreemapView;
class SearchView;

enum class DeleteMode { Ask, Recycle, Permanent };

struct DelItem {
    ScanNode* node;
    std::wstring path;
    uint64_t size;
};
struct DelJob {
    bool permanent = false;
    std::vector<DelItem> items;
    DeleteResult result;
};

class MainWindow {
public:
    static int Run(HINSTANCE hi, int nShow);
    ~MainWindow();

    // --- services for the views
    HWND hwnd() const { return hwnd_; }
    int S(int v) const { return MulDiv(v, static_cast<int>(dpi_), 96); }
    HFONT font() const { return font_; }
    HFONT boldFont() const { return bold_; }
    HFONT titleFont() const { return title_; }
    Settings& settings() { return settings_; }
    const PathProtectionService& protection() const { return prot_; }
    // One rule for every list (Large Files, Old Files, Search, Duplicate Files). Windows and Program Files can only be the scan root or a
    // folder directly under it, so only those need asking.
    bool InSystemLocation(const ScanNode& n) const;
    std::wstring StaleScanNote() const;  // "" unless the scan is old and on a hard drive (no automatic re-check): results may miss newer files
    // Entries no list shows: system files, hidden files and app data (unless Settings turns them on), Windows and Program Files.
    bool HiddenFromLists(const ScanNode& n) const;
    ScanResult* scan() const { return scan_.get(); }
    uint64_t treeRev() const { return treeRev_; }
    // What the Storage Analyzer and Treemap show: the tree that is being scanned right now (browsable while it fills), else the finished scan.
    ScanResult* viewScan() const { return liveOn_ ? live_ : scan_.get(); }
    bool busy() const { return scanning_ || deleting_ || loading_ || saving_; }
    // Header of the remembered scan, while the full tree is still loading (the Dashboard shows its stats meanwhile).
    const SnapshotSummary* SavedSummary() const { return saved_.get(); }
    void ClearSavedScan();                    // deletes lastscan.bin
    std::wstring SavedScanInfo() const;       // "18.2 MB, saved 12.03.2026 10:15" / "No saved scan."
    bool scanning() const { return scanning_; }
    std::wstring EmptyStateText() const;      // "No scan has been performed." / "Scan canceled."
    std::wstring LastScanSummary() const { return summary_; }

    void ApplyFont(HWND root) const;
    void ShowPage(int idx);
    void OpenSearch(const std::wstring& query);  // Search page with this text already searched
    void BrowseTo(ScanNode* node);            // Storage Analyzer at `node`
    void SettingsChanged();                   // persist + reload views
    void DataChanged();                       // reload all views
    void SetStatus(const std::wstring& s);
    void Toast(const std::wstring& text);                  // short confirmation banner (bottom right, fades after a few seconds)

    // "Basket": items collected from Analyzer / Large Files / Treemap, deleted together with one confirmation.
    void AddToBasket(const std::vector<ScanNode*>& nodes);
    void ClearBasket();
    void DeleteBasket();
    size_t BasketSize() const { return basket_.size(); }

    void StartScan(std::vector<std::wstring> roots);
    void StopScan();
    void RefreshFolder(ScanNode* dir);
    bool IsIgnoredPath(const std::wstring& path) const;   // inside (or equal to) an entry of the ignore list
    void IgnoreListChanged();                             // persist + hide newly ignored folders from current results
    void Rescan();                                       // rescan whatever was last scanned
    int PruneMissing(const std::vector<ScanNode*>& nodes); // drop nodes whose file/folder no longer exists; returns how many
    void SyncFolder(ScanNode* dir);                      // re-list one folder's direct contents (new/removed/changed entries)
    void RefreshNodes(const std::vector<ScanNode*>& nodes); // re-check just these items: drop vanished ones, re-list their folders (no rescan)
    void DeleteItems(std::vector<ScanNode*> nodes, DeleteMode mode);

    // Native dialogs (TaskDialog)
    void ShowMessage(const std::wstring& heading, const std::wstring& body, bool warning = false);
    bool Confirm(const std::wstring& heading, const std::wstring& body, const wchar_t* okLabel, bool danger,
                 const wchar_t* footer = nullptr);

private:
    friend struct NavAccess;
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK NavProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK ToastProc(HWND, UINT, WPARAM, LPARAM);
    void UpdateBasketUi();
    void SaveWindowState();
    void OnDropFiles(HDROP drop);
    LRESULT OnMessage(UINT m, WPARAM w, LPARAM l);
    bool OnCreate();
    void MakeFonts();
    void Layout();
    int HeaderH() const;
    void PaintNav(HWND h);
    void UpdateScanUi();
    void OnScanProgress();
    void OnScanComplete();
    void OnDeleteDone();
    void Graft(ScanNode* target, std::unique_ptr<ScanResult> r);
    void DropReferences();
    void StartDelete(std::vector<DelItem> items, bool permanent);

    // --- remembered scan + automatic updates
    static std::wstring SnapshotPath();
    void LoadSavedScan();
    void OnSnapshotLoaded();
    bool SaveScanNow();  // on exit, if the tree changed since it was saved; true = the saved scan now matches the tree
    void StartWatcher();
    void StartRecheck();                      // compare folder times with the disk on a worker, then sync what changed
    void OnValidated();
    void SyncPaths(std::vector<std::wstring> paths);
    void PumpSync();
    void OnSyncDone();
    void OnSyncTick();
    void UpdateSummary();
    void FirstRunScan();
    void HideIgnoredInTree();                 // detach folders of the ignore list from the loaded tree

    HWND hwnd_ = nullptr, nav_ = nullptr, status_ = nullptr, stats_ = nullptr, prog_ = nullptr, stop_ = nullptr, details_ = nullptr;
    ScanResult* live_ = nullptr;     // the running scan's tree (owned by the scan thread, then by pending_); UI thread only
    bool liveOn_ = false;
    ScanResult* liveNew_ = nullptr;  // hand-over slot (guarded by shared_)
    ULONGLONG lastLiveTick_ = 0;
    EtaEstimator eta_;                           // percent and time left of the running scan
    uint64_t expItems_ = 0;                      // files + folders the previous scan found in these roots (0 = no earlier scan to learn from)
    void OnScanLive();
    bool showDetails_ = false;  // "More info" while scanning: show the folder being scanned
    UINT dpi_ = 96;
    HFONT font_ = nullptr, bold_ = nullptr, title_ = nullptr;
    int page_ = -1;
    bool ResolveDark() const;
    void ApplyTheme();

    Settings settings_;
    PathProtectionService prot_{PathProtectionService::ConfigFromEnvironment()};

    std::unique_ptr<View> pages_[11];
    DashboardView* dash_ = nullptr;
    TreemapView* treemap_ = nullptr;
    HWND toast_ = nullptr, basketText_ = nullptr, bBasketDel_ = nullptr, bBasketClear_ = nullptr;
    std::vector<ScanNode*> basket_;
    AnalyzerView* analyzer_ = nullptr;
    LargeFilesView* large_ = nullptr;
    SearchView* search_ = nullptr;
    TempFilesView* temp_ = nullptr;

    std::unique_ptr<ScanResult> scan_;
    std::wstring summary_;
    std::vector<std::wstring> lastRoots_;
    bool lastCanceled_ = false;
    ScanNode* refreshTarget_ = nullptr;
    std::atomic<bool> scanning_{false}, deleting_{false}, loading_{false}, syncing_{false};
    std::mutex shared_;  // guards progress_ + pending_ + the hand-over slots below
    ScanProgress progress_;
    std::unique_ptr<ScanResult> pending_;
    std::shared_ptr<DelJob> delJob_;

    std::unique_ptr<SnapshotSummary> saved_;
    std::unique_ptr<ScanResult> loaded_;                   // hand-over slot: load thread -> UI
    std::vector<std::wstring> validated_;                  // hand-over slot: re-check thread -> UI
    struct SyncResult {
        std::wstring path;
        std::vector<DirEntry> list;
        ListStatus st = ListStatus::Ok;
        uint64_t modified = 0;  // the folder's own time, read before listing
    };
    std::vector<SyncResult> syncOut_;                      // hand-over slot: listing thread -> UI
    std::vector<std::wstring> syncQueue_, syncJob_;        // UI thread only
    uint64_t gen_ = 0, syncGen_ = 0;                       // bumped whenever scan_ is replaced: late results are dropped
    int syncHold_ = 0;                                     // >0 while a dialog holds node pointers (no tree edits then)
    bool treeDirty_ = false, cleared_ = false, rememberOn_ = true, bgOn_ = false;
    // The tree is known to match the disk: set by a full scan, a completed re-check or a complete list from the background helper;
    // cleared when changes were lost. Only a current session tells the helper "trust your list from here on" when it ends.
    bool current_ = false, sessionEnded_ = false;
    void EndSession();  // on close and when Windows signs out or shuts down: save, hand pending changes to the helper
    uint64_t treeRev_ = 0;  // +1 every time the tree is changed (scan, delete, auto-update, ignore list)
    uint64_t dataFt_ = 0, updateFt_ = 0;                   // when the data was scanned / last confirmed current (FILETIME)
    ChangeWatcher watcher_;

    // Declared last: destroyed (stopped + joined) first.
    std::jthread scanThread_;
    std::jthread saveThread_;  // writes the saved scan after a full scan, so the scan itself is reported as done right away
    std::atomic<bool> saving_{false};
    bool saveOk_ = false;
    void StartSave();
    void OnSaveDone();
    std::jthread delThread_;
    std::jthread loadThread_;
    std::jthread valThread_;
    std::jthread syncThread_;
};

}  // namespace ss
