#pragma once
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace ss::tray {

// "Background updates": a second, tiny copy of this program (`StorageScope.exe /tray`) that holds no scan in memory. It only watches the
// scanned drives and writes the names of changed folders to %LOCALAPPDATA%\StorageScope\changes.txt. When the full app starts it
// applies that list to the saved scan, so even a hard drive is current at once without a slow re-check.
//
// When can the app trust that the list is complete? Only if something watched the drives the whole time since the app last stopped
// watching. The helper records when its watching began (watch.txt). A helper that ends because Windows signs out or shuts down hands
// over: the next helper keeps that start time (nothing can change files while nobody is signed in, apart from another OS or
// Windows' own work before sign-in). Any other end (crash, Pause, Turn off) leaves no hand-over, so the next start is not trusted.
int Run(HINSTANCE hi);  // the helper's whole life (message loop with a tray icon); returns at exit

// ---- called by the full app
void Apply(bool on);  // turn the helper on (start it now and at sign-in) or off (stop it, no longer started at sign-in)

// While the app's own watcher runs, the helper records nothing (it would only repeat what the app already sees).
void SetAppWatching(bool on);

// The app is closing (or Windows is ending the session). `current` = its tree matched the disk and the saved scan matches the tree,
// so the helper's list from now on is all that can change it. `pending` = changed folders the app had not applied yet: written to the
// list so they are not lost. Also releases SetAppWatching.
void AppSessionEnded(bool current, const std::vector<std::wstring>& pending);

struct Journal {
    std::vector<std::wstring> paths;  // folders that changed while the app was not watching (apply them in any case)
    bool overflow = false;            // too many changes to list: check everything instead
    bool trusted = false;             // the list is complete: nothing else changed since the app last stopped watching
    std::wstring why;                 // for the log: why it is or is not trusted
};
// Takes (reads and removes) the list. `roots` = the drives/folders of the loaded saved scan.
Journal TakeJournal(const std::vector<std::wstring>& roots);

}  // namespace ss::tray
