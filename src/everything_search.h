#pragma once

// ---------------------------------------------------------------------------
// Everything SDK adapter (Everything64.dll).
//
// Everything64.dll is an IPC *client*: it has no index of its own, it forwards
// the query to a running Everything.exe and copies the reply back. So this
// module has to cope with three "not there" cases (missing DLL, Everything not
// running, Everything running elevated while DoRun is not) and it must not
// become a hard dependency: DoRun keeps working when the feature is off or the
// DLL is absent.
//
// The DLL is loaded lazily (first real query) and only when the feature is
// enabled, so an unused build costs nothing at runtime. See g_state and the
// LoadFileSearchConfig / ShutdownFileSearch pair in main.cpp for the wiring.
//
// All calls are serialised by the SDK itself (it takes a critical section),
// but it also keeps one global "last result list", so this class must stay
// single-threaded from DoRun's point of view: only call it from the UI thread.
// DoRun creates exactly one instance (g_state.everythingClient).
// ---------------------------------------------------------------------------

#include <windows.h>

#include <string>
#include <string_view>
#include <vector>

namespace dorun {

// Where the DLL was looked up, so the debug log can say why it failed.
enum class EverythingSearchStatus {
    Ok,
    // No Everything64.dll anywhere: feature stays invisible.
    DllNotFound,
    // DLL is there, but Everything.exe is not running / not reachable.
    // Also covers an Everything that runs elevated while DoRun does not
    // (UIPI blocks the reply window).
    IpcUnavailable,
    // The query itself failed (bad regex, invalid request flags, ...).
    QueryFailed,
    // Everything is running but still loading its database / replaying the USN
    // journal. Transient: the next query may already succeed.
    IndexLoading,
};

struct EverythingHit {
    // Name and parent path as reported by the SDK, joined by the caller when it
    // needs a full path (see EverythingClient::JoinPath).
    std::wstring fileName;
    std::wstring parentPath;
    unsigned long long size = 0;
    FILETIME modified {};
    bool isFolder = false;
};

class EverythingClient {
public:
    EverythingClient() = default;
    ~EverythingClient();
    EverythingClient(const EverythingClient&) = delete;
    EverythingClient& operator=(const EverythingClient&) = delete;

    // Explicit override from DoRun.yaml. An empty string means "probe".
    void SetDllPath(std::wstring path);

    // Loads the DLL if it is not loaded yet. Returns false and fills *status
    // when loading (or resolving the exports) fails; the failure is remembered
    // so IsAvailable() stays false until Reload() is called again.
    bool Initialize(EverythingSearchStatus* status);

    // Drops the DLL (after the configured disabled / a config reload) and
    // forgets any previous failure so the next Initialize() probes again.
    void Reload();

    // Forgets a previous failure without unloading: used when Everything.exe
    // was just started by FILE_AUTOSTART_EVERYTHING so the next query retries.
    void ForgetIpcFailure();

    bool IsAvailable() const { return dll_ != nullptr && exportsResolved_; }
    bool IsDllLoaded() const { return dll_ != nullptr; }

    // The path the loaded (or to-be-loaded) DLL came from, for logging and for
    // the "which DLL is in use" diagnostics. Empty until a probe succeeds.
    const std::wstring& DllPath() const { return dllPath_; }

    // One synchronous IPC round trip. maxResults caps the reply; the SDK's own
    // syntax (ext:, regex:, |, !, ...) is passed through untouched, so a suffix
    // can just be appended to the query string by the caller.
    bool Query(std::wstring_view query,
               bool matchPath,
               bool matchCase,
               bool wholeWord,
               bool useRegex,
               unsigned int maxResults,
               std::vector<EverythingHit>* hits,
               EverythingSearchStatus* status,
               DWORD* sdkError);

    // Joins an EverythingHit into a full path without assuming a separator.
    static std::wstring JoinPath(const EverythingHit& hit);

    // Runs Everything.exe to bring up its background indexing, once. Returns
    // the process handle on success (caller closes it) or nullptr. The exe is
    // looked up next to the DLL / through the registry / on PATH.
    HANDLE StartEverythingBackground();

    // Runs Everything.exe with the given arguments (e.g. `-search "foo"`) so its
    // own window shows the query. Returns false when no Everything.exe could be
    // located or the process could not be started.
    bool RunEverythingExe(std::wstring_view arguments);

private:
    bool ProbeAndLoad(std::wstring_view explicitPath, std::wstring* loadedFrom, DWORD* win32Error);
    bool ResolveExports();
    void Unload();

    HMODULE dll_ = nullptr;
    bool exportsResolved_ = false;
    bool ipcFailure_ = false;
    // A failed LoadLibrary is remembered too: without this every keystroke would
    // retry the probe (the list is rebuilt on each debounced query).
    bool dllProbeFailed_ = false;
    std::wstring explicitDllPath_;
    std::wstring dllPath_;
};

}  // namespace dorun
