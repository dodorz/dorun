#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <imm.h>
#include <powrprof.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <exdisp.h>
#include <winsqlite/winsqlite3.h>

#include <algorithm>
#include <cstdlib>
#include <array>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <locale>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "resource.h"
#include "everything_search.h"

namespace {

struct HotkeyConfig {
    UINT modifiers = MOD_ALT;
    UINT vk = VK_SPACE;
    bool debugLoggingEnabled = false;
};

struct HistoryConfig {
    bool enabled = true;
    std::wstring databasePath;
    double rankSumLimit = 5000.0;
    double decayFactor = 0.9;
    double pruneBelow = 1.0;
    int maxRows = 5000;
    bool recencyEnabled = true;
    bool fuzzyEnabled = true;
};

struct ClipboardConfig {
    bool enabled = true;
    HotkeyConfig hotkey {};
    // Ctrl+E by default opens the selected entry in the configured EDITOR.
    HotkeyConfig editHotkey {};
    bool editHotkeyEnabled = true;
    int maxRows = 500;
    int visibleItemCount = 12;
    bool captureText = true;
    bool captureRichText = true;
    bool captureImages = true;
    bool captureFiles = true;
    // When set, rich text entries are restored as plain text only.
    bool richTextAsPlain = false;
    // Process names (glob patterns) whose clipboard content is not captured.
    std::vector<std::wstring> ignoredProcesses;
};

enum class ClipboardEntryKind {
    Text,
    RichText,
    Image,
    Files,
};

// One history entry mirrors the representations the source application put on
// the clipboard (Explorer copies files, Word copies RTF plus plain text, Paint
// copies a DIB). Text is kept inline; RTF and image payloads are stored as blob
// files inside the clipboard store, named after a content hash so an identical
// re-copy reuses the same blob.
struct ClipboardEntry {
    ClipboardEntryKind kind = ClipboardEntryKind::Text;
    // Plain-text payload; empty for file and image entries.
    std::wstring text;
    // CF_HDROP paths for file entries.
    std::vector<std::wstring> files;
    // Blob hash of the Rich Text Format payload, 0 when there is none.
    ULONGLONG rtfHash = 0;
    // Blob hash of the DIB payload, 0 when there is none.
    ULONGLONG imageHash = 0;
    // Clipboard identifier the image blob was captured from (CF_DIB or
    // CF_DIBV5) so it is restored under the same format.
    DWORD imageFormat = 0;
    int imageWidth = 0;
    int imageHeight = 0;
    // Pinned entries are kept at the top of the history and never dropped by the
    // row limit until every unpinned entry is gone.
    bool starred = false;
};

// Work item for the Ctrl+E editor round trip. Created on the UI thread, waited
// on by a worker, and consumed by the posted completion message.
struct ClipboardEditJob {
    HANDLE process = nullptr;
    std::wstring path;
    // The entry's identity, not its index: clipboard polling can insert new
    // entries while the editor is open, which would shift the index. The
    // original content is stored so the entry can be found again afterwards.
    ClipboardEntry snapshot {};
};

struct LauncherAppearanceConfig {
    int cornerRadius = 18;
    int opacity = 245;
    int visibleItemCount = 8;
    std::wstring searchFontFamily;
    std::wstring resultFontFamily;
    int searchFontPointSize = 0;
    int resultFontPointSize = 0;
    COLORREF backgroundColor = RGB(243, 246, 249);
    COLORREF borderColor = RGB(218, 224, 232);
    COLORREF textColor = RGB(28, 32, 38);
    COLORREF subtleTextColor = RGB(104, 113, 126);
    COLORREF accentColor = RGB(38, 102, 230);
    COLORREF searchBackgroundColor = RGB(252, 253, 255);
};

struct EditorConfig {
    std::wstring commandLine;
};

struct ViewerConfig {
    std::wstring commandLine;
};

// File search through the Everything SDK (see everything_search.h). The feature
// is off by default and costs nothing while it is off: the DLL is not loaded
// until the first actual query.
struct FileSearchConfig {
    bool enabled = false;
    // Load Everything64.dll at startup instead of on the first query.
    bool preload = false;
    // Explicit DLL override; empty means "probe the usual locations".
    std::wstring dllPath;
    // Result cap for one IPC round trip.
    int maxResults = 200;
    bool matchPath = false;
    bool matchCase = false;
    bool useRegex = false;
    // Always appended to the user query (Everything's own syntax, e.g.
    // `!\Temp` to exclude). Spaces mean AND there, so a plain suffix works.
    std::wstring querySuffix;
    // Start Everything.exe -startup once when a query finds it unreachable.
    bool autoStartEverything = false;
    // Launcher-scoped chord that opens Everything's own window with the query.
    HotkeyConfig openInEverythingHotkey {};
    bool openInEverythingHotkeyEnabled = true;
    // Command used by Ctrl+Enter to reveal the selected file. ${PATH} and
    // ${CWD} expand at launch time, so a Total Commander user can point it
    // somewhere else.
    std::wstring revealCommand = L"explorer.exe /select,\"${PATH}\"";
};

// Per-invocation aliasc stderr files. aliasc reports diagnostics such as a
// broken ShortcutMap YAML on stderr and still exits 0, so the text has to be
// captured and surfaced or the failure stays invisible.
struct AliasCompilerStderrPaths {
    std::wstring version;
    std::wstring powershell;
    std::wstring cmd;
    std::wstring posix;
    std::wstring list;
};

struct AliasSupportConfig {
    std::wstring sourcePath;
    std::wstring compilerCommand;
    std::wstring compilerPath;
    std::wstring cmdOutputPath;
    std::wstring cmdBootstrapPath;
    std::wstring powershellOutputPath;
    std::wstring powershellBootstrapPath;
    std::wstring powershellRunnerPath;
    std::wstring posixOutputPath;
    std::wstring posixBootstrapPath;
    bool compilerReady = false;
    int showCommand = SW_SHOWNORMAL;
    bool showDefinition = true;
    std::wstring shortcutMapPath;
    std::wstring configPath;
    std::wstring supportDirectory;
    AliasCompilerStderrPaths stderrPaths;
};

struct HistoryInfo {
    double rank = 0.0;
    int runCount = 0;
    std::wstring lastRunUtc;
};

enum class ItemSourceKind : int {
    ScannedFile = 0,
    CommandConf = 1,
    Synthetic = 2,
    AliasDsl = 3,
    Scoopx = 4,
};

enum class RunningProcessPolicy {
    Launch,
    Skip,
    Restart,
    Queue,
    QueueOnce,
};

// What DoRun does when an item it launched (and kept a handle to) exits.
// Off is the default: a launcher must not resurrect what the user closed.
enum class KeepAlivePolicy {
    Off,
    // Restart only when the process exited with a non-zero code. Closing a GUI
    // window normally reports 0, so the user's own "close" stays closed.
    CrashOnly,
    // Restart on any exit, including the user closing it on purpose.
    On,
};

enum class HotkeyBackend {
    RegisterHotKey,
    KeyboardHook,
};

struct LaunchItem {
    std::wstring name;
    std::wstring commandLine;
    std::wstring description;
    std::wstring inlineBatchScript;
    std::wstring workingDirectory;
    // Extra process environment for this item only (a scoopx package can need
    // env_set values and a PATH entry of its own; applying them here keeps the
    // launch a plain CreateProcessW instead of a shell round trip).
    std::vector<std::pair<std::wstring, std::wstring>> environmentVariables;
    // Directories prepended to PATH when the item launches.
    std::vector<std::wstring> environmentPathPrefixes;
    std::wstring hostFilter;
    std::wstring normalizedName;
    std::wstring normalizedCommandLine;
    std::wstring normalizedCommandBaseName;
    int showCommand = SW_SHOWNORMAL;
    DWORD priorityClass = NORMAL_PRIORITY_CLASS;
    RunningProcessPolicy runningProcessPolicy = RunningProcessPolicy::Launch;
    // Keep-alive (see KeepAlivePolicy): watched from an item property block,
    // so it also works for CRON, HOTKEY and STARTUP entries.
    KeepAlivePolicy keepAlivePolicy = KeepAlivePolicy::Off;
    // Seconds to wait after the exit before launching again. Doubles as the
    // debounce that keeps a crashing command from spinning the machine.
    int keepAliveDelaySeconds = 2;
    // Restarts allowed inside keepAliveWindowSeconds; 0 means no limit.
    int keepAliveMaxRestarts = 5;
    // Length of the window the restart budget is counted in.
    int keepAliveWindowSeconds = 600;
    ItemSourceKind sourceKind = ItemSourceKind::ScannedFile;
    std::wstring itemKey;
};

struct CronFieldSpec {
    bool wildcard = false;
    std::vector<bool> allowed;
};

struct CronTask {
    CronFieldSpec minute;
    CronFieldSpec hour;
    CronFieldSpec dayOfMonth;
    CronFieldSpec month;
    CronFieldSpec weekday;
    LaunchItem item;
    std::wstring lastRunMinuteKey;
    HANDLE runningProcess = nullptr;
    int queuedLaunchCount = 0;
};

// One-off task scheduled with /at. Unlike a cron task it has no config block:
// the queue is kept in at-tasks.txt and the task runs once, then disappears.
struct AtTask {
    int id = 0;
    // Local wall-clock time the task is due, with second precision. The timer
    // compares it against GetLocalTime(), so a DST change cannot shift a task
    // that was scheduled for the next morning.
    SYSTEMTIME dueTime {};
    std::wstring commandLine;
    // Working directory captured when the task was scheduled; empty means "the
    // directory DoRun itself runs in".
    std::wstring workingDirectory;
};

// One watch: the worker thread owns the handles, and the owner can stop the
// wait with the cancel event. A shared_ptr keeps the event alive until the
// worker has actually left, so cancelling never frees a handle mid-wait.
struct KeepAliveWatch {
    // Duplicated process handle, closed by the worker.
    HANDLE process = nullptr;
    // Manual-reset event that ends the wait early (config reload, /kill, quit).
    HANDLE cancel = nullptr;
};

// State of a keep-alive watchdog: the item is copied so a relaunch after a
// config reload keeps using the values the process was started with.
struct KeepAliveEntry {
    LaunchItem item;
    // Process id of the watch in flight. The watchdog holds no process handle on
    // the UI thread: the worker thread owns its duplicated handle.
    DWORD processId = 0;
    // Tick (GetTickCount64) times of the restarts inside the budget window.
    std::vector<ULONGLONG> restartTicks;
    // When the scheduled relaunch is due; 0 means "not scheduled".
    ULONGLONG relaunchDueTick = 0;
    // The watch in flight; empty when nothing is being waited on. The sweep
    // timer polls every entry, so no per-entry timer is needed.
    std::shared_ptr<KeepAliveWatch> watch;
    // The user stopped the process (see StopKeepAliveForImageName), so the
    // watchdog must not bring it back.
    bool stoppedByUser = false;
};

// Handed from the keep-alive worker thread to the UI thread.
struct KeepAliveExitReport {
    std::wstring itemKey;
    DWORD processId = 0;
    DWORD exitCode = 0;
};

struct ManagedHotkey {
    UINT id = 0;
    std::wstring spec;
    HotkeyConfig hotkey {};
    HotkeyBackend backend = HotkeyBackend::RegisterHotKey;
    bool armed = false;
    LaunchItem item;
};

struct HotkeyRegistrationFailure {
    std::wstring label;
    std::wstring spec;
    DWORD errorCode = 0;
};

struct SearchQueryState {
    std::wstring rawQuery;
    std::wstring normalizedQuery;
    std::vector<std::wstring> normalizedTokens;
    std::vector<size_t> matchedItemIndices;
    bool builtinQuery = false;
    bool findMode = false;
    bool valid = false;
};

struct MonitoredConfigFile {
    const wchar_t* fileName = nullptr;
    std::wstring path;
    std::filesystem::file_time_type lastWriteTime {};
    bool exists = false;
};

struct BuiltinCommandDefinition {
    const wchar_t* name;
    const wchar_t* description;
    const wchar_t* token;
};

struct ScanDirectoryConfig {
    std::wstring path;
    std::unordered_set<std::wstring> extensions;
    std::vector<std::wstring> excludedDirectories;
    bool recursive = true;
    // How many directory levels below `path` to descend. -1 = no limit, 0 = the
    // directory itself only. Only meaningful together with `recursive`.
    int maxDepth = -1;
};

struct AliasImportCache {
    std::wstring dependencySignature;
    std::vector<LaunchItem> items;
    bool valid = false;
};

// Optional Scoopx integration (SCOOPX in DoRun.yaml). scoopx keeps the packages
// it ran in %LOCALAPPDATA%\scoopx\cache; this block imports what those cached
// packages can run, so the launcher also searches software that is cached but
// not installed.
struct ScoopxConfig {
    // False unless the SCOOPX block exists and ENABLED is not 0.
    bool enabled = false;
    // Command to invoke. 'scoopx' resolves through PATH; a full path to
    // scoopx.bat also works.
    std::wstring bin = L"scoopx";
    // Optional --data-dir, for a cache root outside %LOCALAPPDATA%\scoopx.
    std::wstring dataDirectory;
    // How long an export stays usable before scoopx is asked again. 0 (the
    // default) re-runs only when the cache itself changed; a re-run costs about
    // two seconds, so a time-based refresh is opt-in.
    int refreshMinutes = 0;
    // 'direct' (default) runs the cached executable with the package's
    // environment; 'scoopx' re-enters scoopx, which also covers shims and
    // shell scripts but costs a process and a console window.
    std::wstring launchMode = L"direct";
    int showCommand = SW_SHOWNORMAL;
    // Show the package description in the preview line.
    bool showDescription = true;
};

struct ScoopxImportCache {
    // Which scoopx, which data dir, and when the cache was last modified. A
    // launch that changed nothing must not spawn scoopx again.
    std::wstring dependencySignature;
    std::vector<LaunchItem> items;
    bool valid = false;
    // Last successful export, used by REFRESH_MINUTES.
    ULONGLONG lastRunTick = 0;
    // Last attempted export (success or failure) and the signature it ran for.
    // A failure is not retried until the backoff passes: otherwise every
    // launcher open would block on a broken scoopx.
    std::wstring lastAttemptSignature;
    ULONGLONG lastAttemptTick = 0;
    // The data root the last export reported. scoopx resolves SCOOPX_DATA itself,
    // so this is the only reliable way to watch the right cache directory.
    std::wstring resolvedDataRoot;
};

struct AppState {
    HINSTANCE instance = nullptr;
    HHOOK keyboardHook = nullptr;
    HANDLE singletonMutex = nullptr;
    HWND hostWindow = nullptr;
    HWND launcherWindow = nullptr;
    HWND searchEdit = nullptr;
    HWND resultList = nullptr;
    HWND descriptionText = nullptr;
    WNDPROC editProc = nullptr;
    HFONT searchFont = nullptr;
    HFONT resultFont = nullptr;
    HFONT descriptionFont = nullptr;
    HBRUSH launcherBackgroundBrush = nullptr;
    HBRUSH searchBackgroundBrush = nullptr;
    int dpi = USER_DEFAULT_SCREEN_DPI;
    HotkeyConfig hotkey {};
    HotkeyConfig copyCommandHotkey {};
    bool copyCommandHotkeyEnabled = false;
    // Clipboard history (Ditto-like) state.
    ClipboardConfig clipboardConfig {};
    HWND clipboardWindow = nullptr;
    HWND clipboardList = nullptr;
    HWND clipboardPreview = nullptr;
    HWND clipboardHint = nullptr;
    WNDPROC clipboardListProc = nullptr;
    HFONT clipboardFont = nullptr;
    HFONT clipboardSelectedFont = nullptr;
    HFONT clipboardPreviewFont = nullptr;
    HBRUSH clipboardBackgroundBrush = nullptr;
    std::vector<ClipboardEntry> clipboardEntries;
    // Decoded image thumbnails keyed by blob hash, with insertion/recency order
    // for eviction. A single slot would re-decode the DIB of every image row on
    // each WM_DRAWITEM pass.
    std::unordered_map<ULONGLONG, HBITMAP> clipboardThumbnails;
    std::vector<ULONGLONG> clipboardThumbnailOrder;
    // Process that owns the clipboard, captured while it is open so the ignore
    // list can be evaluated after CloseClipboard().
    std::wstring clipboardSourceProcess;
    // True when the copy carries an "do not monitor" format.
    bool clipboardSourceExcluded = false;

    // Progressive search box under the history list.
    HWND clipboardSearch = nullptr;
    WNDPROC clipboardSearchProc = nullptr;
    // Space in the list toggles the star, but TranslateMessage still turns that
    // key into a WM_CHAR ' ' afterwards. The flag tells the WM_CHAR handler to
    // drop it so no stray space lands in the filter box.
    ULONGLONG clipboardSpaceConsumedTick = 0;
    // Indexes into clipboardEntries for the rows currently shown. Empty query
    // means "all entries", which is represented by an empty vector + a flag so
    // filtering does not have to copy the whole list.
    std::vector<size_t> clipboardFilteredIndexes;
    bool clipboardFilterActive = false;

    HWND clipboardReturnWindow = nullptr;
    // Where the popup was opened from when Ctrl+E started; restored after the
    // editor closes so a later Enter still pastes into the original window.
    HWND clipboardEditReturnWindow = nullptr;
    bool clipboardEditorWasOpen = false;

    // "Dialog follows the file manager": see ConfigureDialogFollowHook().
    bool dialogFollowEnabled = true;
    HWINEVENTHOOK dialogFollowHook = nullptr;
    // Explorer / Total Commander window that was activated after the last file
    // dialog; consumed when a file dialog becomes the foreground window again.
    HWND dialogFollowFileManager = nullptr;
    // The file dialog that was in front when the user switched to the file
    // manager; only a return to this same dialog navigates it.
    HWND dialogFollowSourceDialog = nullptr;
    // File name the dialog showed before it was navigated; put back shortly
    // afterwards so a Save dialog keeps the name the user typed.
    HWND dialogFollowRestoreEdit = nullptr;
    std::wstring dialogFollowRestoreText;
    DWORD lastClipboardSequenceNumber = 0;
    HotkeyBackend clipboardHotkeyBackend = HotkeyBackend::RegisterHotKey;
    HotkeyBackend clipboardUpHotkeyBackend = HotkeyBackend::RegisterHotKey;
    bool clipboardHotkeyArmed = false;
    bool clipboardUpHotkeyArmed = false;
    bool clipboardWindowActivated = false;
    int clipboardVisibilityTicks = 0;
    // Selection cycling: the popup was opened by the clipboard hotkey, so
    // repeated presses walk the list and the end of the sequence pastes.
    bool clipboardCycleActive = false;
    // Rejects the auto-repeat key-downs of a held hotkey key.
    bool clipboardCycleKeyHeld = false;
    ULONGLONG clipboardCycleLastPressTick = 0;
    // Set when the popup was dismissed with Esc while the hotkey chord is still
    // held. The paste on modifier release is the natural end of the cycle, so
    // that release must not paste anything; only a new hotkey press clears this.
    bool clipboardCycleCancelled = false;
    // While the hotkey chord is still held, Enter cannot inject Ctrl+V yet
    // (Ctrl is physically down). The requested variant is recorded here and the
    // release path honours it: 0 = none (release pastes the normal way),
    // 1 = paste the entry as-is, 2 = paste the plain-text variant.
    int clipboardCyclePasteRequest = 0;
    // When the sequence started, and whether the hotkey walked the selection.
    // Ditto decides on modifier release between "quick tap" (leave the popup up
    // for Enter / Shift+Enter) and "deliberate cycle" (paste immediately), and
    // these two values are that decision input.
    ULONGLONG clipboardCycleStartTick = 0;
    bool clipboardCycleMovedSelection = false;
    // Focus bookkeeping for closing the popup when the user clicks elsewhere.
    ULONGLONG clipboardShownTick = 0;
    int clipboardLostFocusTicks = 0;
    // The Shift+hotkey variant is only registered when the base hotkey does
    // not already include Shift.
    bool clipboardUpHotkeyRegistered = false;
    // Window that receives the injected Ctrl+V after the popup closes.
    HWND clipboardPasteTarget = nullptr;
    // Transient status text shown in the description line after a copy.
    std::wstring copyFeedbackText;
    HotkeyBackend launcherHotkeyBackend = HotkeyBackend::RegisterHotKey;
    bool launcherHotkeyArmed = false;
    bool suppressHookWinKeyUp = false;
    DWORD pendingHookWinKey = 0;
    std::vector<ScanDirectoryConfig> scanDirectories;
    // DIR entries whose resolved path is not a directory. Empty after a healthy
    // config; the last reported state is kept so a persistent typo is logged
    // once per config change instead of on every rescan.
    std::vector<std::wstring> unresolvedScanDirectories;
    std::vector<std::wstring> reportedUnresolvedScanDirectories;
    // DIR entries with an empty extension set. INDEX_EXTENSIONS has no default
    // any more, so a directory like that indexes nothing; it is reported for the
    // same reason a missing DIR path is - otherwise it looks like the launcher
    // quietly stopped indexing.
    std::vector<std::wstring> scanDirectoriesWithoutExtensions;
    std::vector<std::wstring> reportedScanDirectoriesWithoutExtensions;
    std::vector<LaunchItem> items;
    HistoryConfig historyConfig {};
    LauncherAppearanceConfig launcherAppearance {};
    EditorConfig editorConfig {};
    ViewerConfig viewerConfig {};
    AliasSupportConfig aliasSupport {};
    AliasImportCache aliasImportCache {};
    ScoopxConfig scoopxConfig {};
    ScoopxImportCache scoopxImportCache {};
    // scoopx import diagnostics reported to the user once, like the aliasc ones.
    std::wstring reportedScoopxDiagnostics;
    bool pendingScoopxNotice = false;
    std::unordered_map<std::wstring, std::wstring> commandVariables;
    std::unordered_map<std::wstring, LaunchItem> commandItemsByName;
    std::unordered_map<std::wstring, HistoryInfo> historyByKey;
    // File search through Everything: config, the lazily loaded SDK client, the
    // hits of the last query (the merged list is rebuilt from them) and the
    // status line text shown when Everything is missing or not running.
    FileSearchConfig fileSearchConfig {};
    dorun::EverythingClient everythingClient;
    std::vector<dorun::EverythingHit> fileResults;
    std::wstring fileResultsQuery;
    bool fileResultsValid = false;
    std::wstring fileSearchStatus;
    bool fileSearchAutoStarted = false;
    int fileSearchRetryCount = 0;
    // True when the retry timer is polling a process DoRun started itself, so
    // running out of retries means "it never came up" instead of "still loading".
    bool fileSearchRetryAfterAutoStart = false;
    bool fileSearchDllFailureLogged = false;
    std::vector<CronTask> cronTasks;
    // One-off /at tasks, newest last. Persisted to at-tasks.txt so a scheduled
    // command survives a DoRun restart; it still runs only while DoRun runs.
    std::vector<AtTask> atTasks;
    int atNextTaskId = 1;
    bool atTimerArmed = false;
    // Items with keep_alive: crash_only / on, keyed by itemKey. Only the UI
    // thread touches the vector; the worker threads only read the process
    // handle they were handed.
    std::vector<KeepAliveEntry> keepAliveEntries;
    // The keep-alive timer polls every entry for a due relaunch; this flag only
    // avoids re-arming it on every request.
    bool keepAliveTimerArmed = false;
    // keep_alive values that did not parse; reported once per distinct text.
    std::vector<std::wstring> reportedKeepAliveProblems;
    std::vector<ManagedHotkey> managedHotkeys;
    std::vector<HotkeyRegistrationFailure> hotkeyRegistrationFailures;
    // aliasc diagnostics (e.g. an unparsable ShortcutMap) that still need to be
    // shown; reported once per distinct text so a persistent error does not
    // pop up on every config reload.
    std::wstring reportedAliasDiagnostics;
    bool pendingAliasDiagnosticsNotice = false;
    std::array<MonitoredConfigFile, 2> monitoredConfigFiles {};
    // Periodic forced reload (CONFIG_AUTO_RELOAD_SECONDS). 0 disables it.
    int configAutoReloadSeconds = 0;
    SearchQueryState lastSearch {};
    ULONGLONG lastSearchInputTick = 0;
    bool deferredRefreshArmed = false;
    bool filesystemCachePrimed = false;
    bool filesystemCachePendingRescan = false;
    bool launcherDataLoaded = false;
    bool refreshScheduled = false;
    bool resultRebuildScheduled = false;
    bool pendingItemsRefresh = false;
    bool pendingHistoryRefresh = false;
    ULONGLONG lastItemsRefreshTick = 0;
    ULONGLONG lastHistoryRefreshTick = 0;
    bool startupMode = false;
    bool reloadMode = false;
    std::wstring groupRunName;
};

AppState g_state {};

constexpr wchar_t kHostClassName[] = L"DoRun.HostWindow";
constexpr wchar_t kLauncherClassName[] = L"DoRun.LauncherWindow";
constexpr wchar_t kClipboardClassName[] = L"DoRun.ClipboardWindow";
constexpr wchar_t kSingletonMutexName[] = L"Local\\DoRun.Singleton";
constexpr wchar_t kSingletonHostWindowTitle[] = L"DoRun.SingletonHost";
constexpr wchar_t kAppDirectoryName[] = L"DoRun";
constexpr wchar_t kConfigFileName[] = L"DoRun.yaml";
constexpr wchar_t kCommandFileName[] = L"Command.conf";
constexpr UINT_PTR kVisibilityTimerId = 1;
constexpr UINT_PTR kDeferredRefreshTimerId = 2;
constexpr UINT_PTR kCronTimerId = 3;
constexpr UINT_PTR kConfigWatchTimerId = 4;
constexpr UINT kVisibilityTimerIntervalMs = 100;
constexpr UINT kDeferredRefreshCheckIntervalMs = 300;
constexpr UINT kCronTimerIntervalMs = 30 * 1000;
constexpr UINT kConfigWatchTimerIntervalMs = 1000;
constexpr DWORD kCronRestartTerminateWaitMs = 5000;
constexpr ULONG_PTR kInjectedHotkeyExtraInfo = 0x44524E484B455955ULL;
constexpr UINT kMessageRefreshLauncherData = WM_APP + 1;
constexpr UINT kMessageRebuildResults = WM_APP + 2;
constexpr UINT kMessageSingletonShowLauncher = WM_APP + 3;
constexpr UINT kMessageSingletonRunGroup = WM_APP + 4;
constexpr UINT kMessageSingletonReload = WM_APP + 5;
// Posted by the editor worker thread once the editor process exits; lParam is a
// heap-allocated EditJob that the handler on the UI thread takes ownership of.
constexpr UINT kMessageClipboardEditDone = WM_APP + 6;
// Posted by the foreground WinEvent hook; wParam is the new foreground window.
constexpr UINT kMessageForegroundChanged = WM_APP + 7;
// Posted by the keep-alive worker once the watched process exited; lParam is a
// heap-allocated KeepAliveExitReport that the UI thread takes ownership of.
constexpr UINT kMessageKeepAliveExit = WM_APP + 8;
constexpr ULONGLONG kDeferredRefreshIdleDelayMs = 2000;
// File search: the launcher list mixes command items and Everything hits, so
// the two kinds are told apart by the tag stored in LB_SETITEMDATA. Command
// items keep their plain index; file hits store kFileResultItemDataBase + i.
constexpr LRESULT kFileResultItemDataBase = 0x20000000;

// LB_SETITEMDATA discriminator: plain launcher items store their small index,
// Everything rows store kFileResultItemDataBase + hit index. Comparing against
// the base (not a single bit) keeps a hypothetical huge item index from being
// mistaken for a file row.
inline bool IsFileResultItemData(LRESULT itemData) {
    return itemData != LB_ERR && itemData >= kFileResultItemDataBase;
}

inline size_t FileResultHitIndex(LRESULT itemData) {
    return static_cast<size_t>(itemData - kFileResultItemDataBase);
}

// Shortest file query worth an IPC round trip: one character matches nearly the
// whole disk and is never useful.
constexpr size_t kMinFileQueryLength = 2;
// The launcher-scoped chord that opens Everything's own window with the query.
constexpr wchar_t kDefaultOpenInEverythingHotkey[] = L"^f";
constexpr UINT_PTR kFileSearchRetryTimerId = 13;
constexpr UINT kFileSearchRetryIntervalMs = 700;
// 15 x 700 ms: Everything reads its database and catches up on the USN journal
// before it answers with real data.
constexpr int kFileSearchAutoStartRetryLimit = 15;
constexpr ULONGLONG kItemsRefreshIntervalMs = 5ULL * 60ULL * 1000ULL;
constexpr ULONGLONG kHistoryRefreshIntervalMs = 15ULL * 1000ULL;
constexpr ULONGLONG kRefreshBlockAfterInputMs = 3000;
constexpr UINT_PTR kSearchDebounceTimerId = 5;
constexpr UINT kSearchDebounceDelayMs = 50;
constexpr UINT_PTR kCopyFeedbackTimerId = 6;
constexpr UINT kCopyFeedbackDurationMs = 1500;
constexpr UINT_PTR kClipboardPollTimerId = 7;
constexpr UINT_PTR kClipboardVisibilityTimerId = 8;
// Polls the hotkey state to detect the end of a selection-cycling sequence.
constexpr UINT_PTR kClipboardCycleTimerId = 9;
// Delays the injected Ctrl+V slightly so focus has settled in the target app.
constexpr UINT_PTR kClipboardPasteTimerId = 10;
constexpr UINT_PTR kConfigAutoReloadTimerId = 11;
// Puts the original file name back into a dialog after it was navigated.
constexpr UINT_PTR kDialogFollowRestoreTimerId = 12;
// Fires the pending keep-alive relaunch after keep_alive_delay has passed.
constexpr UINT_PTR kKeepAliveTimerId = 14;
// Sweeps the one-off /at queue. A one-second tick gives the second precision
// /at accepts without waking up more often than cron already does.
constexpr UINT_PTR kAtTimerId = 15;
constexpr UINT kAtTimerIntervalMs = 1000;
// Bounds for the keep_alive_* values. The delay cap keeps a misconfigured
// "3000000" from parking a relaunch for a month, and the window cap keeps the
// tick arithmetic inside ULONGLONG.
constexpr int kKeepAliveMinDelaySeconds = 0;
constexpr int kKeepAliveMaxDelaySeconds = 3600;
constexpr int kKeepAliveMaxRestartCap = 1000;
constexpr int kKeepAliveMaxWindowSeconds = 7 * 24 * 60 * 60;
// Poll interval of the keep-alive timer. Any number of watches can be pending
// at once, so one periodic timer sweeping the entries is simpler than one
// timer per entry - and it bounds keep_alive_delay: 0 to half a second.
constexpr UINT kKeepAliveTimerIntervalMs = 500;
constexpr UINT kDialogFollowRestoreDelayMs = 300;
// Upper bound for every message sent to another process's window, so a hung
// dialog or file manager cannot freeze DoRun.
constexpr UINT kDialogFollowSendTimeoutMs = 1000;
constexpr int kDefaultConfigAutoReloadSeconds = 0;
// One week; only a sanity cap for absurd values in the config file.
constexpr int kMaxConfigAutoReloadSeconds = 7 * 24 * 60 * 60;
// Short retry while the user is typing in the launcher.
constexpr UINT kConfigAutoReloadRetryIntervalMs = 1000;
constexpr UINT kClipboardVisibilityTimerIntervalMs = 100;
// ~1.5s of retries for the popup to become the foreground window.
constexpr int kClipboardVisibilityGiveUpTicks = 15;
// Focus loss right after showing is usually the hotkey modifier bouncing in
// and out of menu mode, so it is ignored for this long.
constexpr ULONGLONG kClipboardFocusGraceMs = 400;
// Consecutive focus-loss checks before the popup closes (~600ms).
constexpr int kClipboardLostFocusTicks = 6;
// Fast enough to see a short key tap, so the next press is not mistaken for
// auto-repeat and a quick tap is never dropped.
constexpr UINT kClipboardCycleTimerIntervalMs = 15;
// Ditto's "did the user hold the chord long enough to mean it" threshold. A
// quick tap leaves the popup open so Enter / Shift+Enter can choose what to
// paste; holding past this, or walking the selection, pastes on release.
constexpr ULONGLONG kClipboardCycleHoldPasteMs = 1000;
// A hotkey without modifiers (e.g. an F-key) has no modifier release that ends
// the sequence, so a short idle gap between presses ends it instead.
constexpr ULONGLONG kClipboardCycleIdleMs = 700;
constexpr UINT kClipboardPasteDelayMs = 120;
constexpr UINT kClipboardPollIntervalMs = 400;
constexpr size_t kClipboardPreviewLength = 240;
constexpr size_t kClipboardPreviewPopupLimit = 1200;
// Very large text payloads (e.g. whole-document copies) are not worth
// persisting, but the matching RTF/image blob still is, so it has a separate
// and larger budget.
constexpr size_t kClipboardMaxEntryLength = 512 * 1024;
constexpr size_t kClipboardMaxBlobBytes = 16ULL * 1024ULL * 1024ULL;
constexpr size_t kClipboardMaxFileCount = 200;
// Shift+Enter pastes the contents of a file entry. A single file is capped so a
// stray multi-gigabyte log cannot stall the popup, and the total is capped too
// because all files are joined into one clipboard payload.
constexpr size_t kClipboardMaxFilePasteBytes = 2ULL * 1024ULL * 1024ULL;
constexpr size_t kClipboardMaxFilePasteTotalBytes = 4ULL * 1024ULL * 1024ULL;
// The history file itself, plus the blob directory next to it.
constexpr wchar_t kClipboardHistoryMagic[] = L"DoRunClipboardHistoryV2";
constexpr wchar_t kClipboardBlobDirectoryName[] = L"clipboard-blobs";
// "Rich Text Format" is the name Windows registers as CF_RTF.
constexpr wchar_t kClipboardRtfFormatName[] = L"Rich Text Format";
// "Preferred DropEffect" carries DROPEFFECT_COPY for file copies.
constexpr wchar_t kClipboardDropEffectFormatName[] = L"Preferred DropEffect";
// How many decoded thumbnails stay cached; one full popup page is plenty.
constexpr size_t kClipboardThumbnailCacheLimit = 12;
// Windows clipboard-history opt-out formats. Applications set these to keep a
// copy out of clipboard managers: password managers use the first one, and
// Windows itself sets them when an app is excluded from clipboard history.
constexpr wchar_t kClipboardExcludeMonitorFormatName[] = L"ExcludeClipboardContentFromMonitorProcessing";
constexpr wchar_t kClipboardCanIncludeFormatName[] = L"CanIncludeInClipboardHistory";
constexpr size_t kMaxDisplayedResults = 100;
constexpr wchar_t kBuiltinCommandPrefix[] = L"builtin:";
constexpr wchar_t kFilesystemCacheMagic[] = L"DoRunFilesystemCacheV2";

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif

#ifndef DWMWA_BORDER_COLOR
#define DWMWA_BORDER_COLOR 34
#endif

#ifndef DWMWCP_DEFAULT
#define DWMWCP_DEFAULT 0
#endif

#ifndef DWMWCP_DONOTROUND
#define DWMWCP_DONOTROUND 1
#endif

#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif

#ifndef DWMWCP_ROUNDSMALL
#define DWMWCP_ROUNDSMALL 3
#endif

#ifndef DWMWA_COLOR_NONE
#define DWMWA_COLOR_NONE 0xFFFFFFFE
#endif

constexpr BuiltinCommandDefinition kBuiltinCommands[] = {
    { L"/quit", L"Exit DoRun", L"quit" },
    { L"/reload", L"Reload configuration files", L"reload" },
    { L"/kill", L"Terminate a process by image name", L"kill" },
    { L"/reboot", L"Restart the computer", L"reboot" },
    { L"/poweroff", L"Shut down the computer", L"poweroff" },
    { L"/hibernate", L"Hibernate the computer", L"hibernate" },
    { L"/standby", L"Put the computer to sleep", L"standby" },
    { L"/config", L"Open DoRun.yaml", L"config" },
    { L"/cmdconfig", L"Open Command.conf", L"cmdconfig" },
    { L"/clipboard", L"Open clipboard history", L"clipboard" },
    { L"/find", L"Search files with Everything", L"find" },
    { L"/at", L"Schedule a one-off task", L"at" },
    { L"/atq", L"Show the one-off task queue", L"atq" },
};

void RebuildResultList();
void RequestResultListRebuild();
void CancelDeferredRefresh();
void RecordSearchInputActivity();
void LoadCronTasks();
void LoadAtQueue();
void LoadAtQueueItems();
void SaveAtQueue();
void StartAtTimer();
void StopAtTimer();
void RunAtTasks();
bool HandleAtCommand(std::wstring_view arguments);
void RequestLauncherDataRefresh(bool refreshItems, bool refreshHistory);
void LoadManagedHotkeys();
void LoadCopyCommandHotkeyConfig();
void LoadClipboardConfig();
void LoadFileSearchConfig();
void ApplyFileSearchConfig();
void ShutdownFileSearch();
void RefreshFileSearchResults(const std::wstring& query);
void ResetFileSearchResults();
bool LaunchFileSearchHit(size_t hitIndex);
void RevealFileSearchHit(size_t hitIndex);
void OpenQueryInEverything(std::wstring_view query);
bool HandleOpenInEverythingHotkeyKeyDown(WPARAM vkCode, LPARAM keyData);
void LoadConfigReloadConfig();
void LoadDialogFollowConfig();
void ConfigureDialogFollowHook();
void UninstallDialogFollowHook();
void HandleForegroundChangeForDialogFollow(HWND window);
void RestoreFileDialogText();
void StartConfigAutoReloadTimer();
void LoadClipboardEntriesFromFile();
void RegisterClipboardHotkey();
void UninstallClipboardHotkey();
void StartClipboardPolling();
void StopClipboardPolling();
void PollClipboardForChanges();
void ShowClipboardHistory();
void HideClipboardHistory();
void LayoutClipboardWindow();
void ReloadClipboardHistory();
void UpdateClipboardPreview();
void SelectFirstClipboardEntry();
void CopySelectedClipboardEntry(bool asPlainText = false);
void DeleteSelectedClipboardEntry();
void ClearClipboardHistory();
void HandleClipboardHotkeyPress(bool moveUp);
void StartClipboardCycleSequence();
void PollClipboardCycleSequence();
void EndClipboardCycleSequence();
void EndClipboardCycleKeepingWindow();
void CancelClipboardCycleSequence();
void DismissClipboardHistoryWithoutPaste();
void PasteSelectedClipboardEntry();
void PasteSelectedClipboardEntryAsText();
void InjectPasteKeystroke();
void InjectPasteIntoClipboardTarget();
void DrawClipboardListItem(const DRAWITEMSTRUCT& draw);
void DrawClipboardStar(HDC dc, const RECT& starRect, bool starred, COLORREF strokeColor, COLORREF fillColor);
void RebuildClipboardFilter();
size_t GetVisibleClipboardRowCount();
std::optional<size_t> ClipboardRowToEntryIndex(size_t row);
std::optional<size_t> ClipboardEntryIndexToRow(size_t entryIndex);
std::wstring BuildClipboardSearchHaystack(const ClipboardEntry& entry);
std::optional<size_t> GetSelectedClipboardEntryIndex();
std::wstring GetControlText(HWND window);
// True when the search box text selects the file-search-only ("/find ") mode.
// Declared here so HideLauncher can leave the mode; defined next to the parser.
bool IsLauncherQueryInFindMode(std::wstring_view query);
std::wstring FormatFileSize(unsigned long long bytes);
std::wstring FormatFileModified(const FILETIME& utc);
void ReplaceAllOccurrences(std::wstring& text, std::wstring_view needle, const std::wstring& value);
void AppendFileSearchRows(size_t availableSlots);
std::optional<size_t> GetSelectedFileResultIndex();
RECT ClipboardStarRectForRow(const RECT& row);
void SortClipboardEntries();
void ToggleClipboardEntryStar(size_t index);
bool DrawClipboardImageThumbnail(HDC dc, const ClipboardEntry& entry, RECT thumbnailRect);
HBITMAP LoadClipboardImageBitmap(const ClipboardEntry& entry);
std::wstring BuildClipboardEntryLabel(const ClipboardEntry& entry);
std::wstring BuildClipboardEntryDescription(const ClipboardEntry& entry);
std::wstring BuildClipboardImageSummary(int width, int height, DWORD format);
std::wstring GetClipboardEntriesPath();
std::wstring GetClipboardBlobDirectory();
void SaveClipboardEntriesToFile(bool pruneBlobs);
std::wstring ClipboardBlobPath(ULONGLONG hash, bool richText);
std::vector<char> ReadClipboardBlob(ULONGLONG hash, bool richText);
bool ClipboardEntriesMatch(const ClipboardEntry& left, const ClipboardEntry& right);
void PruneClipboardBlobs();
void ResetClipboardThumbnailCache();
std::vector<char> ConvertClipboardDibToBitmapInfoHeader(const std::vector<char>& dib);
size_t ClipboardDibHeaderBytes(const std::vector<char>& dib);
int ClipboardListItemHeight();
int ClipboardHintLineCount();
std::wstring BuildClipboardHintText();
HotkeyConfig MakeClipboardUpHotkey();
bool ClipboardUpHotkeyAvailable();
bool AreHotkeyRequiredModifiersHeld(UINT modifiers);
COLORREF BlendColor(COLORREF base, COLORREF overlay, int overlayWeightPercent);
bool IsClipboardWindow(HWND window);
bool CopyTextToClipboard(std::wstring_view text);
bool SetClipboardFormatData(UINT format, const void* data, size_t size);
bool SetClipboardUnicodeText(std::wstring_view text);
bool SetClipboardDropFiles(const std::vector<std::wstring>& files);
bool CopyClipboardEntryToClipboard(const ClipboardEntry& entry);
void AddClipboardEntry(ClipboardEntry entry);
void StoreClipboardEntry(ClipboardEntry entry, const std::vector<char>& rtfData, const std::vector<char>& imageData);
bool CaptureClipboardEntry(ClipboardEntry* entry, std::vector<char>* rtfData, std::vector<char>* imageData);
std::wstring GetClipboardSourceProcessName();
bool IsClipboardSourceIgnored(std::wstring_view processName);
bool IsClipboardCaptureExcludedBySource();
bool MatchesProcessPattern(std::wstring_view name, std::wstring_view pattern);
bool CopyClipboardEntryAsPlainText(const ClipboardEntry& entry);
bool CopyClipboardFileContents(const ClipboardEntry& entry, std::wstring* statusMessage);
bool CopyClipboardRichTextAsPlain(const ClipboardEntry& entry, std::wstring* statusMessage);
void EditSelectedClipboardEntry();
std::wstring BuildClipboardEditableText(const ClipboardEntry& entry);
std::wstring MakeClipboardEditFilePath();
bool LaunchEditorAndWaitForExit(const std::wstring& path, HANDLE* process);
bool PutPlainTextOnClipboard(const std::wstring& text);
bool ReadFileAsTextForPaste(const std::wstring& path, size_t byteBudget, std::wstring* text, std::wstring* reason);
void ApplyClipboardFonts();
void CopySelectedCommandLine();
void ClearCopyFeedback(bool refreshDescription = true);
void ShowCopyFeedback(std::wstring text);
bool HandleCopyCommandHotkeyKeyDown(WPARAM vkCode, LPARAM keyData);
bool ParseManagedHotkeySpec(std::wstring_view text, HotkeyConfig* hotkey);
std::wstring FormatHotkeyConfig(const HotkeyConfig& hotkey);
void AddHotkeyRegistrationFailure(std::wstring label, std::wstring spec, DWORD errorCode);
void ShowHotkeyRegistrationFailures();
void ReportAliasCompilerDiagnostics(const std::wstring& diagnostics);
std::wstring CollectAliasCompilerDiagnostics();
void ShowPendingAliasDiagnosticsNotice();
void ShowPendingScoopxNotice();
std::wstring GetScoopxCacheDirectory();
void AppendUtf8TextFile(const std::wstring& path, std::wstring_view content);
std::wstring FormatLocalTimestampPrefix();
void ConfigureKeyboardHook();
void ReloadAllConfiguration(bool hideLauncherOnSuccess);
void AppendHotkeyDebugLog(std::wstring_view line);
// Keep-alive: starts the watchdog for an item that has keep_alive enabled.
void WatchKeepAlive(const LaunchItem& item, HANDLE process);
void CancelKeepAliveEntry(KeepAliveEntry& entry);
void StopKeepAliveForImageName(std::wstring_view imageName);
void ClearKeepAliveEntries();
void ReportKeepAliveProblems(const std::vector<std::wstring>& problems);
void HandleKeepAliveExit(KeepAliveExitReport* report);
void ScheduleKeepAliveRelaunch(const LaunchItem& item);
void RunKeepAliveRelaunch();
bool ShouldKeepAliveRestart(const KeepAliveEntry& entry, DWORD exitCode);
KeepAliveEntry* FindKeepAliveEntry(const std::wstring& itemKey);
std::wstring GetKeepAliveNoticePath();
bool NotifyExistingInstanceAndExit();
std::wstring QuoteCommandLineArgument(std::wstring_view argument);
void UpdateLauncherBrushes();
bool LaunchProcessCommand(
    std::wstring_view commandLineText,
    std::wstring_view workingDirectoryText,
    int showCommand,
    DWORD priorityClass,
    DWORD extraCreationFlags = 0,
    HANDLE* launchedProcess = nullptr,
    // Per-item environment: a scoopx package can need env_set values and its own
    // PATH entry, and applying them here keeps the launch a plain CreateProcessW
    // instead of a shell round trip.
    const std::vector<std::pair<std::wstring, std::wstring>>* environmentVariables = nullptr,
    const std::vector<std::wstring>* environmentPathPrefixes = nullptr,
    // Called when keep_alive is enabled and the process had to be watched. The
    // caller keeps the process alive by passing launchedProcess.
    const LaunchItem* keepAliveItem = nullptr);

std::wstring ExpandRuntimeVariables(std::wstring_view text, std::wstring_view cmd, std::wstring_view cwd);

int Scale(int value) {
    return MulDiv(value, g_state.dpi, USER_DEFAULT_SCREEN_DPI);
}

std::wstring Trim(std::wstring_view text) {
    size_t start = 0;
    while (start < text.size() && iswspace(text[start]) != 0) {
        ++start;
    }
    size_t end = text.size();
    while (end > start && iswspace(text[end - 1]) != 0) {
        --end;
    }
    return std::wstring(text.substr(start, end - start));
}

std::wstring Lowercase(std::wstring_view text) {
    std::wstring value(text);
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(towlower(ch));
    });
    return value;
}

std::vector<std::wstring> SplitHostFilterTerms(std::wstring_view text) {
    std::vector<std::wstring> terms;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t separator = text.find(L'|', start);
        const std::wstring term = Trim(text.substr(start, separator == std::wstring_view::npos ? std::wstring_view::npos : separator - start));
        if (!term.empty()) {
            terms.push_back(Lowercase(term));
        }
        if (separator == std::wstring_view::npos) {
            break;
        }
        start = separator + 1;
    }
    return terms;
}

std::wstring GetComputerNameValue() {
    std::array<wchar_t, MAX_COMPUTERNAME_LENGTH + 1> buffer {};
    DWORD length = static_cast<DWORD>(buffer.size());
    if (GetComputerNameW(buffer.data(), &length) == FALSE || length == 0) {
        return L"";
    }
    return Lowercase(std::wstring_view(buffer.data(), length));
}

bool DoesCurrentHostMatchFilter(std::wstring_view hostFilter) {
    const std::wstring trimmedFilter = Trim(hostFilter);
    if (trimmedFilter.empty()) {
        return true;
    }

    bool negate = false;
    std::wstring_view filterText(trimmedFilter);
    if (!filterText.empty() && filterText.front() == L'!') {
        negate = true;
        filterText.remove_prefix(1);
        filterText = Trim(filterText);
    }

    const std::vector<std::wstring> terms = SplitHostFilterTerms(filterText);
    if (terms.empty()) {
        return true;
    }

    const std::wstring currentHost = GetComputerNameValue();
    const bool matched = std::find(terms.begin(), terms.end(), currentHost) != terms.end();
    return negate ? !matched : matched;
}

std::wstring Uppercase(std::wstring_view text) {
    std::wstring value(text);
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(towupper(ch));
    });
    return value;
}

bool ContainsInsensitive(std::wstring_view text, std::wstring_view query) {
    if (query.empty()) {
        return true;
    }
    const std::wstring lhs = Lowercase(text);
    const std::wstring rhs = Lowercase(query);
    return lhs.find(rhs) != std::wstring::npos;
}

std::wstring GetModuleDirectory() {
    std::array<wchar_t, MAX_PATH> buffer {};
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    return std::filesystem::path(std::wstring(buffer.data(), length)).parent_path().wstring();
}

std::wstring GetConfigPath(const wchar_t* fileName) {
    return (std::filesystem::path(GetModuleDirectory()) / fileName).wstring();
}

std::wstring GetAppDataDirectory() {
    PWSTR path = nullptr;
    const HRESULT result = SHGetKnownFolderPath(FOLDERID_RoamingAppData, KF_FLAG_DEFAULT, nullptr, &path);
    if (FAILED(result) || path == nullptr) {
        if (path != nullptr) {
            CoTaskMemFree(path);
        }
        return L"";
    }

    const std::filesystem::path appDataPath(path);
    CoTaskMemFree(path);
    return (appDataPath / kAppDirectoryName).wstring();
}

std::wstring GetLocalAppDataDirectory() {
    PWSTR path = nullptr;
    const HRESULT result = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &path);
    if (FAILED(result) || path == nullptr) {
        if (path != nullptr) {
            CoTaskMemFree(path);
        }
        return L"";
    }

    const std::filesystem::path appDataPath(path);
    CoTaskMemFree(path);
    return (appDataPath / kAppDirectoryName).wstring();
}

std::wstring FindConfigPath(const wchar_t* fileName) {
    const std::filesystem::path modulePath = std::filesystem::path(GetModuleDirectory()) / fileName;
    std::error_code error;
    if (std::filesystem::exists(modulePath, error)) {
        return modulePath.wstring();
    }

    const std::wstring appDataDirectory = GetAppDataDirectory();
    if (appDataDirectory.empty()) {
        return modulePath.wstring();
    }

    const std::filesystem::path appDataPath = std::filesystem::path(appDataDirectory) / fileName;
    error.clear();
    if (std::filesystem::exists(appDataPath, error)) {
        return appDataPath.wstring();
    }

    return modulePath.wstring();
}

std::wstring GetWritableConfigPath(const wchar_t* fileName) {
    const std::filesystem::path modulePath = std::filesystem::path(GetModuleDirectory()) / fileName;
    std::error_code error;
    if (std::filesystem::exists(modulePath, error)) {
        return modulePath.wstring();
    }

    const std::wstring appDataDirectory = GetAppDataDirectory();
    if (appDataDirectory.empty()) {
        return modulePath.wstring();
    }

    const std::filesystem::path appDataPath = std::filesystem::path(appDataDirectory);
    std::filesystem::create_directories(appDataPath, error);
    if (error) {
        return modulePath.wstring();
    }

    return (appDataPath / fileName).wstring();
}

std::wstring LoadUtf8TextFile(const std::wstring& path) {
    std::wifstream stream(path);
    if (!stream.is_open()) {
        return L"";
    }

    stream.imbue(std::locale(".UTF-8"));
    std::wstringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

bool SaveUtf8TextFile(const std::wstring& path, const std::wstring& content) {
    std::wofstream stream(path, std::ios::trunc);
    if (!stream.is_open()) {
        return false;
    }

    stream.imbue(std::locale(".UTF-8"));
    stream << content;
    return stream.good();
}

// Read a file written by the console (cmd.exe redirects stderr in the OEM code
// page, so a UTF-8 read turns a localized error message into mojibake).
std::wstring LoadOemTextFile(const std::wstring& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream.is_open()) {
        return L"";
    }
    const std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    if (bytes.empty()) {
        return L"";
    }

    const int wideLength = MultiByteToWideChar(
        CP_OEMCP,
        0,
        bytes.data(),
        static_cast<int>(bytes.size()),
        nullptr,
        0);
    if (wideLength <= 0) {
        return LoadUtf8TextFile(path);
    }
    std::wstring wide(static_cast<size_t>(wideLength), L'\0');
    MultiByteToWideChar(
        CP_OEMCP,
        0,
        bytes.data(),
        static_cast<int>(bytes.size()),
        wide.data(),
        wideLength);
    return wide;
}

// Minimal JSON reader for the one document DoRun consumes from another tool:
// `scoopx cache export --json`. It covers the whole grammar (objects, arrays,
// the full string escape set including surrogate pairs, numbers, booleans,
// null) in the same recursive-descent style as the YAML helpers below; a JSON
// dependency would be more code than the document shape justifies.
struct JsonValue {
    enum class Kind { Null, Boolean, Number, String, Array, Object };

    Kind kind = Kind::Null;
    bool boolean = false;
    double number = 0.0;
    std::wstring text;
    std::vector<JsonValue> elements;
    std::vector<std::pair<std::wstring, JsonValue>> members;

    const JsonValue* Find(std::wstring_view key) const {
        if (kind != Kind::Object) {
            return nullptr;
        }
        for (const auto& member : members) {
            if (member.first.size() == key.size() && _wcsnicmp(member.first.c_str(), key.data(), key.size()) == 0) {
                return &member.second;
            }
        }
        return nullptr;
    }

    std::wstring GetString(std::wstring_view key) const {
        const JsonValue* value = Find(key);
        return value != nullptr && value->kind == Kind::String ? value->text : std::wstring();
    }

    bool GetBool(std::wstring_view key, bool fallback) const {
        const JsonValue* value = Find(key);
        if (value == nullptr) {
            return fallback;
        }
        if (value->kind == Kind::Boolean) {
            return value->boolean;
        }
        if (value->kind == Kind::String) {
            const std::wstring lowered = Lowercase(Trim(value->text));
            return lowered == L"1" || lowered == L"true";
        }
        return fallback;
    }

    std::vector<std::wstring> GetStringArray(std::wstring_view key) const {
        std::vector<std::wstring> values;
        const JsonValue* value = Find(key);
        if (value == nullptr || value->kind != Kind::Array) {
            return values;
        }
        for (const JsonValue& element : value->elements) {
            if (element.kind == Kind::String && !element.text.empty()) {
                values.push_back(element.text);
            }
        }
        return values;
    }
};

void SkipJsonWhitespace(std::wstring_view text, size_t& position) {
    while (position < text.size()) {
        const wchar_t ch = text[position];
        if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') {
            return;
        }
        ++position;
    }
}

bool ParseJsonHex4(std::wstring_view text, size_t& position, unsigned& value) {
    if (position + 4 > text.size()) {
        return false;
    }
    unsigned result = 0;
    for (size_t index = 0; index < 4; ++index) {
        const wchar_t ch = text[position + index];
        result <<= 4;
        if (ch >= L'0' && ch <= L'9') {
            result |= static_cast<unsigned>(ch - L'0');
        } else if (ch >= L'a' && ch <= L'f') {
            result |= static_cast<unsigned>(ch - L'a' + 10);
        } else if (ch >= L'A' && ch <= L'F') {
            result |= static_cast<unsigned>(ch - L'A' + 10);
        } else {
            return false;
        }
    }
    position += 4;
    value = result;
    return true;
}

bool ParseJsonStringValue(std::wstring_view text, size_t& position, std::wstring& out) {
    if (position >= text.size() || text[position] != L'"') {
        return false;
    }
    ++position;
    out.clear();
    while (position < text.size()) {
        const wchar_t ch = text[position++];
        if (ch == L'"') {
            return true;
        }
        if (ch != L'\\') {
            out.push_back(ch);
            continue;
        }
        if (position >= text.size()) {
            return false;
        }
        const wchar_t escaped = text[position++];
        switch (escaped) {
        case L'"': out.push_back(L'"'); break;
        case L'\\': out.push_back(L'\\'); break;
        case L'/': out.push_back(L'/'); break;
        case L'b': out.push_back(L'\b'); break;
        case L'f': out.push_back(L'\f'); break;
        case L'n': out.push_back(L'\n'); break;
        case L'r': out.push_back(L'\r'); break;
        case L't': out.push_back(L'\t'); break;
        case L'u': {
            unsigned codePoint = 0;
            if (!ParseJsonHex4(text, position, codePoint)) {
                return false;
            }
            // A surrogate pair is two \u escapes; a lone one is kept as-is so a
            // broken producer cannot swallow the rest of the string.
            if (codePoint >= 0xD800 && codePoint <= 0xDBFF && position + 6 <= text.size() &&
                text[position] == L'\\' && text[position + 1] == L'u') {
                size_t lookahead = position + 2;
                unsigned low = 0;
                if (ParseJsonHex4(text, lookahead, low) && low >= 0xDC00 && low <= 0xDFFF) {
                    position = lookahead;
                    codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (low - 0xDC00);
                }
            }
            if (codePoint <= 0xFFFF) {
                out.push_back(static_cast<wchar_t>(codePoint));
            } else {
                out.push_back(static_cast<wchar_t>(0xD800 + ((codePoint - 0x10000) >> 10)));
                out.push_back(static_cast<wchar_t>(0xDC00 + ((codePoint - 0x10000) & 0x3FF)));
            }
            break;
        }
        default:
            return false;
        }
    }
    return false;
}

bool ParseJsonValue(std::wstring_view text, size_t& position, JsonValue& out, int depth = 0) {
    constexpr int kMaxJsonDepth = 64;
    if (depth > kMaxJsonDepth) {
        return false;
    }
    SkipJsonWhitespace(text, position);
    if (position >= text.size()) {
        return false;
    }

    const wchar_t ch = text[position];
    if (ch == L'{') {
        ++position;
        out.kind = JsonValue::Kind::Object;
        SkipJsonWhitespace(text, position);
        if (position < text.size() && text[position] == L'}') {
            ++position;
            return true;
        }
        while (true) {
            SkipJsonWhitespace(text, position);
            std::wstring key;
            if (!ParseJsonStringValue(text, position, key)) {
                return false;
            }
            SkipJsonWhitespace(text, position);
            if (position >= text.size() || text[position] != L':') {
                return false;
            }
            ++position;
            JsonValue value;
            if (!ParseJsonValue(text, position, value, depth + 1)) {
                return false;
            }
            out.members.emplace_back(std::move(key), std::move(value));
            SkipJsonWhitespace(text, position);
            if (position >= text.size()) {
                return false;
            }
            if (text[position] == L',') {
                ++position;
                continue;
            }
            if (text[position] == L'}') {
                ++position;
                return true;
            }
            return false;
        }
    }

    if (ch == L'[') {
        ++position;
        out.kind = JsonValue::Kind::Array;
        SkipJsonWhitespace(text, position);
        if (position < text.size() && text[position] == L']') {
            ++position;
            return true;
        }
        while (true) {
            JsonValue element;
            if (!ParseJsonValue(text, position, element, depth + 1)) {
                return false;
            }
            out.elements.push_back(std::move(element));
            SkipJsonWhitespace(text, position);
            if (position >= text.size()) {
                return false;
            }
            if (text[position] == L',') {
                ++position;
                continue;
            }
            if (text[position] == L']') {
                ++position;
                return true;
            }
            return false;
        }
    }

    if (ch == L'"') {
        out.kind = JsonValue::Kind::String;
        return ParseJsonStringValue(text, position, out.text);
    }

    if (text.compare(position, 4, L"true") == 0) {
        position += 4;
        out.kind = JsonValue::Kind::Boolean;
        out.boolean = true;
        return true;
    }
    if (text.compare(position, 5, L"false") == 0) {
        position += 5;
        out.kind = JsonValue::Kind::Boolean;
        out.boolean = false;
        return true;
    }
    if (text.compare(position, 4, L"null") == 0) {
        position += 4;
        out.kind = JsonValue::Kind::Null;
        return true;
    }

    // Number: the scanner only has to stop on the first byte that cannot be
    // part of one; the value itself stays a double because the document has no
    // integers DoRun needs exactly.
    const size_t numberStart = position;
    if (position < text.size() && (text[position] == L'-' || text[position] == L'+')) {
        ++position;
    }
    bool sawDigit = false;
    while (position < text.size()) {
        const wchar_t digit = text[position];
        if ((digit >= L'0' && digit <= L'9') || digit == L'.' || digit == L'e' || digit == L'E' || digit == L'+' || digit == L'-') {
            sawDigit = sawDigit || (digit >= L'0' && digit <= L'9');
            ++position;
            continue;
        }
        break;
    }
    if (!sawDigit) {
        return false;
    }
    out.kind = JsonValue::Kind::Number;
    out.number = _wtof(std::wstring(text.substr(numberStart, position - numberStart)).c_str());
    return true;
}

bool ParseJson(std::wstring_view text, JsonValue& out) {
    // A UTF-8 BOM reaches here as a leading character and is not part of JSON.
    size_t position = text.starts_with(L"\xFEFF") ? 1 : 0;
    if (!ParseJsonValue(text, position, out)) {
        return false;
    }
    SkipJsonWhitespace(text, position);
    return position >= text.size();
}

struct YamlLine {
    int indent = 0;
    std::wstring text;
};

std::wstring StripYamlComment(std::wstring_view line) {
    bool inSingleQuote = false;
    bool inDoubleQuote = false;
    std::wstring result;
    result.reserve(line.size());
    for (size_t index = 0; index < line.size(); ++index) {
        const wchar_t ch = line[index];
        if (ch == L'\'' && !inDoubleQuote) {
            inSingleQuote = !inSingleQuote;
            result.push_back(ch);
            continue;
        }
        if (ch == L'"' && !inSingleQuote) {
            inDoubleQuote = !inDoubleQuote;
            result.push_back(ch);
            continue;
        }
        if (ch == L'#' && !inSingleQuote && !inDoubleQuote) {
            break;
        }
        result.push_back(ch);
    }
    return result;
}

std::wstring RTrim(std::wstring value) {
    while (!value.empty() && iswspace(value.back()) != 0) {
        value.pop_back();
    }
    return value;
}

std::vector<YamlLine> ParseYamlLines(const std::wstring& content) {
    std::vector<YamlLine> lines;
    std::wstringstream stream(content);
    std::wstring rawLine;
    while (std::getline(stream, rawLine)) {
        if (!rawLine.empty() && rawLine.back() == L'\r') {
            rawLine.pop_back();
        }

        const std::wstring withoutComments = RTrim(StripYamlComment(rawLine));
        size_t offset = 0;
        while (offset < withoutComments.size() && withoutComments[offset] == L' ') {
            ++offset;
        }

        const std::wstring trimmed = withoutComments.substr(offset);
        if (trimmed.empty()) {
            continue;
        }

        lines.push_back({ static_cast<int>(offset), trimmed });
    }
    return lines;
}

bool MatchYamlKey(const std::wstring& text, std::wstring_view key, std::wstring* remainder) {
    if (!text.starts_with(key)) {
        return false;
    }
    const size_t keyLength = key.size();
    if (text.size() <= keyLength || text[keyLength] != L':') {
        return false;
    }
    if (remainder != nullptr) {
        *remainder = Trim(text.substr(keyLength + 1));
    }
    return true;
}

std::optional<std::wstring> ExtractYamlChildBlock(const std::wstring& content, std::wstring_view key) {
    const std::vector<YamlLine> lines = ParseYamlLines(content);
    for (size_t index = 0; index < lines.size(); ++index) {
        if (lines[index].indent != 0) {
            continue;
        }

        std::wstring remainder;
        if (!MatchYamlKey(lines[index].text, key, &remainder) || !remainder.empty()) {
            continue;
        }

        std::vector<YamlLine> children;
        int minIndent = (std::numeric_limits<int>::max)();
        for (size_t childIndex = index + 1; childIndex < lines.size(); ++childIndex) {
            if (lines[childIndex].indent <= lines[index].indent) {
                break;
            }
            children.push_back(lines[childIndex]);
            minIndent = std::min(minIndent, lines[childIndex].indent);
        }

        if (children.empty()) {
            return std::nullopt;
        }

        std::wstring block;
        for (const YamlLine& line : children) {
            block.append(static_cast<size_t>(line.indent - minIndent), L' ');
            block += line.text;
            block += L"\n";
        }
        return block;
    }
    return std::nullopt;
}

std::optional<std::wstring> ParseYamlRawValue(const std::wstring& content, std::wstring_view key) {
    const std::vector<YamlLine> lines = ParseYamlLines(content);
    for (const YamlLine& line : lines) {
        if (line.indent != 0) {
            continue;
        }

        std::wstring remainder;
        if (!MatchYamlKey(line.text, key, &remainder) || remainder.empty()) {
            continue;
        }
        return remainder;
    }
    return std::nullopt;
}

std::vector<std::wstring> ParseYamlSequenceMapBlocks(const std::wstring& content, std::wstring_view key) {
    std::vector<std::wstring> blocks;
    const std::optional<std::wstring> block = ExtractYamlChildBlock(content, key);
    if (!block) {
        return blocks;
    }

    const std::vector<YamlLine> lines = ParseYamlLines(*block);
    std::wstring currentBlock;
    // `- key: value` reports indent 0, but the key itself starts two columns in.
    // Continuation lines keep that source indentation, so every key of the block
    // besides the first one lands at column 2 and looks like a nested child to
    // ParseYamlRawValue / ParseYamlStringArray, which only read column 0. Strip
    // the offset the marker already consumed, or a DIR block silently ignores
    // INDEX_EXTENSIONS, INDEX_RECURSIVE, INDEX_MAX_DEPTH and INDEX_EXCLUDE_DIRS.
    int blockKeyIndent = 0;
    for (const YamlLine& line : lines) {
        if (line.indent == 0 && line.text.starts_with(L"- ")) {
            if (!currentBlock.empty()) {
                blocks.push_back(currentBlock);
                currentBlock.clear();
            }
            currentBlock += line.text.substr(2);
            currentBlock += L"\n";
            blockKeyIndent = line.indent + 2;
            continue;
        }

        if (currentBlock.empty()) {
            continue;
        }
        const int indent = (std::max)(0, line.indent - blockKeyIndent);
        currentBlock.append(static_cast<size_t>(indent), L' ');
        currentBlock += line.text;
        currentBlock += L"\n";
    }

    if (!currentBlock.empty()) {
        blocks.push_back(currentBlock);
    }
    return blocks;
}

std::optional<UINT> ParseYamlUInt(const std::wstring& content, std::wstring_view key) {
    const std::optional<std::wstring> rawValue = ParseYamlRawValue(content, key);
    if (!rawValue || rawValue->empty()) {
        return std::nullopt;
    }
    return static_cast<UINT>(_wtoi(rawValue->c_str()));
}

std::optional<int> ParseYamlInt(const std::wstring& content, std::wstring_view key) {
    const std::optional<std::wstring> rawValue = ParseYamlRawValue(content, key);
    if (!rawValue || rawValue->empty()) {
        return std::nullopt;
    }
    return _wtoi(rawValue->c_str());
}

std::optional<double> ParseYamlDouble(const std::wstring& content, std::wstring_view key) {
    const std::optional<std::wstring> rawValue = ParseYamlRawValue(content, key);
    if (!rawValue || rawValue->empty()) {
        return std::nullopt;
    }
    return _wtof(rawValue->c_str());
}

std::optional<std::wstring> ParseYamlString(const std::wstring& content, std::wstring_view key) {
    const std::optional<std::wstring> rawValue = ParseYamlRawValue(content, key);
    if (!rawValue) {
        return std::nullopt;
    }
    std::wstring value = *rawValue;
    if (value.size() >= 2 &&
        ((value.front() == L'"' && value.back() == L'"') || (value.front() == L'\'' && value.back() == L'\''))) {
        value = value.substr(1, value.size() - 2);
    }
    return value;
}

std::optional<COLORREF> ParseYamlColor(const std::wstring& content, std::wstring_view key) {
    const std::optional<std::wstring> rawValue = ParseYamlString(content, key);
    if (!rawValue) {
        return std::nullopt;
    }

    std::wstring value = Trim(*rawValue);
    if (value.empty()) {
        return std::nullopt;
    }
    if (value.front() == L'#') {
        value.erase(value.begin());
    }
    if (value.size() != 6) {
        return std::nullopt;
    }

    wchar_t* end = nullptr;
    const unsigned long parsed = wcstoul(value.c_str(), &end, 16);
    if (end == nullptr || *end != L'\0' || parsed > 0xFFFFFFUL) {
        return std::nullopt;
    }

    const BYTE red = static_cast<BYTE>((parsed >> 16) & 0xFF);
    const BYTE green = static_cast<BYTE>((parsed >> 8) & 0xFF);
    const BYTE blue = static_cast<BYTE>(parsed & 0xFF);
    return RGB(red, green, blue);
}

std::wstring ParseYamlScalarValue(std::wstring value) {
    value = Trim(std::move(value));
    if (value.size() >= 2 &&
        ((value.front() == L'"' && value.back() == L'"') || (value.front() == L'\'' && value.back() == L'\''))) {
        value = value.substr(1, value.size() - 2);
    }
    return value;
}

std::unordered_map<std::wstring, std::wstring> ParseYamlRootScalarMap(const std::wstring& content) {
    std::unordered_map<std::wstring, std::wstring> values;
    for (const YamlLine& line : ParseYamlLines(content)) {
        if (line.indent != 0) {
            continue;
        }

        const size_t separator = line.text.find(L':');
        if (separator == std::wstring::npos) {
            continue;
        }

        std::wstring key = Uppercase(Trim(line.text.substr(0, separator)));
        if (key.empty()) {
            continue;
        }

        const std::wstring rawValue = Trim(line.text.substr(separator + 1));
        if (rawValue.empty()) {
            continue;
        }

        std::wstring value = ParseYamlScalarValue(rawValue);
        values.insert_or_assign(std::move(key), std::move(value));
    }
    return values;
}

std::unordered_map<std::wstring, std::wstring> ParseYamlScalarMapBlock(const std::wstring& content, std::wstring_view key) {
    const std::optional<std::wstring> block = ExtractYamlChildBlock(content, key);
    if (!block) {
        return {};
    }
    return ParseYamlRootScalarMap(*block);
}

std::vector<std::wstring> ParseYamlStringArray(const std::wstring& content, std::wstring_view key) {
    std::vector<std::wstring> values;
    const std::optional<std::wstring> block = ExtractYamlChildBlock(content, key);
    if (!block) {
        return values;
    }

    for (const YamlLine& line : ParseYamlLines(*block)) {
        if (line.indent != 0 || !line.text.starts_with(L"- ")) {
            continue;
        }
        std::wstring value = Trim(line.text.substr(2));
        if (value.size() >= 2 &&
            ((value.front() == L'"' && value.back() == L'"') || (value.front() == L'\'' && value.back() == L'\''))) {
            value = value.substr(1, value.size() - 2);
        }
        values.push_back(std::move(value));
    }
    return values;
}

std::optional<bool> ParseYamlBool(const std::wstring& content, std::wstring_view key) {
    const std::optional<std::wstring> rawValue = ParseYamlRawValue(content, key);
    if (!rawValue || rawValue->empty()) {
        return std::nullopt;
    }

    const std::wstring value = Lowercase(Trim(*rawValue));
    if (value == L"1" || value == L"true") {
        return true;
    }
    if (value == L"0" || value == L"false") {
        return false;
    }
    return std::nullopt;
}

std::wstring ExpandEnvironmentVariables(std::wstring_view text) {
    if (text.empty()) {
        return L"";
    }

    const DWORD required = ExpandEnvironmentStringsW(std::wstring(text).c_str(), nullptr, 0);
    if (required == 0) {
        return std::wstring(text);
    }

    std::wstring expanded(static_cast<size_t>(required), L'\0');
    const DWORD written = ExpandEnvironmentStringsW(std::wstring(text).c_str(), expanded.data(), required);
    if (written == 0) {
        return std::wstring(text);
    }

    expanded.resize(wcsnlen_s(expanded.c_str(), expanded.size()));
    return expanded;
}

std::wstring ExpandCommandVariables(std::wstring_view text) {
    if (text.empty()) {
        return L"";
    }

    std::wstring expanded;
    expanded.reserve(text.size());

    for (size_t index = 0; index < text.size(); ++index) {
        if (text[index] != L'$' || (index + 1) >= text.size() || text[index + 1] != L'{') {
            expanded.push_back(text[index]);
            continue;
        }

        const size_t end = text.find(L'}', index + 2);
        if (end == std::wstring_view::npos) {
            expanded.push_back(text[index]);
            continue;
        }

        const std::wstring key = Uppercase(Trim(text.substr(index + 2, end - (index + 2))));
        if (const auto it = g_state.commandVariables.find(key); it != g_state.commandVariables.end()) {
            expanded += it->second;
        } else {
            expanded.append(text.substr(index, end - index + 1));
        }
        index = end;
    }

    return expanded;
}

std::wstring ResolvePathRelativeToFile(std::wstring_view pathText, const std::wstring& baseFilePath) {
    const std::wstring trimmedPath = Trim(std::wstring(pathText));
    if (trimmedPath.empty()) {
        return L"";
    }

    std::filesystem::path path(trimmedPath);
    if (path.is_relative()) {
        const std::filesystem::path baseDirectory = std::filesystem::path(baseFilePath).parent_path();
        if (!baseDirectory.empty()) {
            path = baseDirectory / path;
        }
    }

    std::error_code error;
    const std::filesystem::path normalized = path.lexically_normal();
    const std::filesystem::path absolute = std::filesystem::absolute(normalized, error);
    if (!error) {
        return absolute.wstring();
    }
    return normalized.wstring();
}

std::wstring ResolveConfiguredPath(std::wstring_view value, const std::wstring& configPath) {
    const std::wstring expanded = ExpandEnvironmentVariables(ExpandCommandVariables(value));
    return ResolvePathRelativeToFile(expanded, configPath);
}

std::wstring GetAliasSupportDirectory() {
    const std::wstring localAppDataDirectory = GetLocalAppDataDirectory();
    if (!localAppDataDirectory.empty()) {
        return (std::filesystem::path(localAppDataDirectory) / L"alias-support").wstring();
    }
    return (std::filesystem::path(GetModuleDirectory()) / L"alias-support").wstring();
}

bool RunProcessAndWaitHidden(std::wstring_view commandLineText, std::wstring_view workingDirectoryText = {}) {
    std::wstring commandLine(commandLineText);
    std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back(L'\0');

    std::wstring workingDirectory(workingDirectoryText);
    STARTUPINFOW startupInfo {};
    startupInfo.cb = sizeof(startupInfo);
    startupInfo.dwFlags = STARTF_USESHOWWINDOW;
    startupInfo.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION processInfo {};
    const wchar_t* workingDirectoryPtr = workingDirectory.empty() ? nullptr : workingDirectory.c_str();
    const BOOL ok = CreateProcessW(
        nullptr,
        mutableCommand.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
        nullptr,
        workingDirectoryPtr,
        &startupInfo,
        &processInfo);
    if (ok == FALSE) {
        return false;
    }

    WaitForSingleObject(processInfo.hProcess, INFINITE);

    DWORD exitCode = 1;
    GetExitCodeProcess(processInfo.hProcess, &exitCode);
    CloseHandle(processInfo.hThread);
    CloseHandle(processInfo.hProcess);
    return exitCode == 0;
}

std::wstring QuoteForShellScript(std::wstring_view text) {
    std::wstring quoted;
    quoted.reserve(text.size() + 2);
    quoted.push_back(L'\'');
    for (const wchar_t ch : text) {
        if (ch == L'\'') {
            quoted += L"'\\''";
        } else {
            quoted.push_back(ch);
        }
    }
    quoted.push_back(L'\'');
    return quoted;
}

std::wstring QuoteForPowerShellScript(std::wstring_view text) {
    std::wstring quoted;
    quoted.reserve(text.size() + 2);
    quoted.push_back(L'\'');
    for (const wchar_t ch : text) {
        if (ch == L'\'') {
            quoted += L"''";
        } else {
            quoted.push_back(ch);
        }
    }
    quoted.push_back(L'\'');
    return quoted;
}

std::wstring GetAliasCompilerCommand() {
    const std::filesystem::path installedCompiler(L"C:\\~\\Scoop\\apps\\aliasc\\current\\aliasc.exe");
    std::error_code error;
    if (std::filesystem::exists(installedCompiler, error) && !error) {
        return QuoteCommandLineArgument(installedCompiler.wstring());
    }
    return L"scoopx aliasc";
}

std::wstring BuildAliasCompilerArguments(
    std::wstring_view mode,
    std::wstring_view shell,
    std::wstring_view sourcePath,
    std::wstring_view outputPath = {},
    std::wstring_view platform = L"windows",
    std::wstring_view shortcutMapPath = {}) {
    std::wstring arguments = std::wstring(mode) +
        L" --shell " + std::wstring(shell) +
        L" --platform " + std::wstring(platform) +
        L" --distro auto --environment auto --source " +
        QuoteCommandLineArgument(std::wstring(sourcePath));
    if (!outputPath.empty()) {
        arguments += L" --output " + QuoteCommandLineArgument(std::wstring(outputPath));
    }
    if (!shortcutMapPath.empty()) {
        arguments += L" --shortcut-map " + QuoteCommandLineArgument(std::wstring(shortcutMapPath));
    }
    return arguments;
}

// aliasc exits 0 even when it drops an invalid ShortcutMap, so every invocation
// redirects stderr into a file that the import cycle reads back and reports.
bool RunAliasCompiler(
    std::wstring_view compilerCommand,
    std::wstring_view arguments,
    std::wstring_view workingDirectory,
    std::wstring_view stderrPath = {}) {
    std::wstring command = std::wstring(compilerCommand) + L" " + std::wstring(arguments);
    if (!stderrPath.empty()) {
        std::error_code error;
        std::filesystem::remove(std::wstring(stderrPath), error);
        command += L" 2> " + QuoteCommandLineArgument(std::wstring(stderrPath));
    }
    return RunProcessAndWaitHidden(L"cmd.exe /d /c \"" + command + L"\"", workingDirectory);
}

bool RunAliasCompilerToFile(
    std::wstring_view compilerCommand,
    std::wstring_view arguments,
    std::wstring_view outputPath,
    std::wstring_view workingDirectory,
    std::wstring_view stderrPath = {}) {
    std::wstring command = std::wstring(compilerCommand) + L" " + std::wstring(arguments) +
        L" > " + QuoteCommandLineArgument(std::wstring(outputPath));
    if (!stderrPath.empty()) {
        std::error_code error;
        std::filesystem::remove(std::wstring(stderrPath), error);
        command += L" 2> " + QuoteCommandLineArgument(std::wstring(stderrPath));
    }
    return RunProcessAndWaitHidden(L"cmd.exe /d /c \"" + command + L"\"", workingDirectory);
}

// The directory aliasc runs in. A missing alias source still imports the
// ShortcutMap, so fall back to the config directory and finally to the
// executable directory instead of handing CreateProcessW an invalid cwd.
std::wstring ResolveAliasWorkingDirectory() {
    std::error_code error;
    if (!g_state.aliasSupport.sourcePath.empty()) {
        const std::filesystem::path sourceDirectory =
            std::filesystem::path(g_state.aliasSupport.sourcePath).parent_path();
        if (!sourceDirectory.empty() && std::filesystem::is_directory(sourceDirectory, error) && !error) {
            return sourceDirectory.wstring();
        }
    }
    error.clear();
    if (!g_state.aliasSupport.configPath.empty()) {
        const std::filesystem::path configDirectory =
            std::filesystem::path(g_state.aliasSupport.configPath).parent_path();
        if (!configDirectory.empty() && std::filesystem::is_directory(configDirectory, error) && !error) {
            return configDirectory.wstring();
        }
    }
    return GetModuleDirectory();
}

// A ShortcutMap-only setup still needs a valid --source argument, so point
// aliasc at an empty file when the alias source is missing. It emits a
// "source does not exist" warning but keeps expanding the map.
std::wstring ResolveAliasSourceArgument() {
    if (!g_state.aliasSupport.sourcePath.empty()) {
        return g_state.aliasSupport.sourcePath;
    }
    const std::wstring emptySourcePath =
        (std::filesystem::path(g_state.aliasSupport.supportDirectory) / L"aliasc-empty-source").wstring();
    std::error_code error;
    if (!std::filesystem::exists(emptySourcePath, error) || error) {
        SaveUtf8TextFile(emptySourcePath, L"");
    }
    return emptySourcePath;
}

// aliasc's generated functions run the editor as `& $env:EDITOR <path>` (the
// POSIX variant uses ${EDITOR}). Those variables normally come from an
// interactive shell profile, but DoRun starts powershell.exe -NoProfile and
// bash without one, so an empty variable makes every Edit* item die with a
// "BadExpression" on a hidden window (SHOW_WINDOW: 0): that is what "the
// launcher matches the command but Enter does nothing" looks like.
// DoRun's own EDITOR (VARS.EDITOR or the legacy top-level EDITOR) therefore
// wins: the generated runner and bootstraps export it, and only an unset
// configuration leaves the inherited environment value as the fallback.
std::wstring GetAliasEditorExecutable() {
    const std::wstring configured = ExpandEnvironmentVariables(Trim(g_state.editorConfig.commandLine));
    if (configured.empty()) {
        return L"";
    }
    // `& $env:EDITOR <path>` needs one command name, so an argument list has to
    // be cut off here; keeping a single value in every shell also avoids a
    // different editor per shell.
    if (configured.front() == L'"') {
        const size_t closingQuote = configured.find(L'"', 1);
        return closingQuote == std::wstring::npos
            ? configured.substr(1)
            : configured.substr(1, closingQuote - 1);
    }
    const size_t firstSpace = configured.find_first_of(L" \t");
    return firstSpace == std::wstring::npos ? configured : configured.substr(0, firstSpace);
}

// The line goes after the runner's param() block: a PowerShell script may only
// start with param(), comments or using-statements.
// An empty return means DoRun has no EDITOR configured, which deliberately
// leaves $env:EDITOR untouched so the environment's value is used instead.
std::wstring BuildPowerShellEditorExport() {
    const std::wstring editor = GetAliasEditorExecutable();
    if (editor.empty()) {
        return L"";
    }
    return L"$env:EDITOR = " + QuoteForPowerShellScript(editor) + L"\r\n";
}

std::wstring BuildCmdEditorExport() {
    const std::wstring editor = GetAliasEditorExecutable();
    if (editor.empty()) {
        return L"";
    }
    // A batch file expands %name%, so a literal percent has to be doubled.
    // Assigning unconditionally keeps the configured editor the primary one;
    // %EDITOR% is only inherited when DoRun has no EDITOR of its own.
    // Generated functions run `call %EDITOR% ...`, so a path with spaces has to
    // stay quoted for that call to see a single token.
    const std::wstring callValue = editor.find_first_of(L" \t") == std::wstring::npos
        ? editor
        : L"\"" + editor + L"\"";
    std::wstring escaped;
    escaped.reserve(callValue.size() + 4);
    for (const wchar_t ch : callValue) {
        escaped += ch;
        if (ch == L'%') {
            escaped += L'%';
        }
    }
    return L"set \"EDITOR=" + escaped + L"\"\r\n";
}

std::wstring BuildPosixEditorExport() {
    const std::wstring editor = GetAliasEditorExecutable();
    if (editor.empty()) {
        return L"";
    }
    // The generated functions quote ${EDITOR}, so no word splitting happens and
    // the value has to be the bare executable.
    return L"EDITOR=" + QuoteForShellScript(editor) + L"; export EDITOR\n";
}

bool CompileAliasArtifacts() {
    if (!g_state.aliasSupport.compilerReady ||
        (g_state.aliasSupport.sourcePath.empty() && g_state.aliasSupport.shortcutMapPath.empty())) {
        return false;
    }

    const std::wstring workingDirectory = ResolveAliasWorkingDirectory();
    const std::wstring shortcutMapPath = g_state.aliasSupport.shortcutMapPath;
    const AliasCompilerStderrPaths& stderrPaths = g_state.aliasSupport.stderrPaths;
    const bool powershellCompiled = RunAliasCompiler(
        g_state.aliasSupport.compilerCommand,
        BuildAliasCompilerArguments(
            L"compile",
            L"powershell",
            ResolveAliasSourceArgument(),
            g_state.aliasSupport.powershellOutputPath,
            L"windows",
            shortcutMapPath),
        workingDirectory,
        stderrPaths.powershell);
    const bool cmdCompiled = RunAliasCompiler(
        g_state.aliasSupport.compilerCommand,
        BuildAliasCompilerArguments(
            L"compile",
            L"cmd",
            ResolveAliasSourceArgument(),
            g_state.aliasSupport.cmdOutputPath,
            L"windows",
            shortcutMapPath),
        workingDirectory,
        stderrPaths.cmd);
    const bool posixCompiled = RunAliasCompiler(
        g_state.aliasSupport.compilerCommand,
        BuildAliasCompilerArguments(
            L"compile",
            L"posix",
            ResolveAliasSourceArgument(),
            g_state.aliasSupport.posixOutputPath,
            L"auto",
            shortcutMapPath),
        workingDirectory,
        stderrPaths.posix);

    // The runner launches with SHOW_WINDOW: 0, so a failing alias leaves no
    // trace anywhere; keep its stderr in a file that holds the last run only.
    const std::wstring runnerStderrPath =
        (std::filesystem::path(g_state.aliasSupport.powershellRunnerPath).parent_path() /
         L"alias-runner.stderr.txt").wstring();

    if (cmdCompiled) {
        SaveUtf8TextFile(
            g_state.aliasSupport.cmdBootstrapPath,
            L"@echo off\r\n" + BuildCmdEditorExport() +
            L"doskey /macrofile=" + QuoteCommandLineArgument(g_state.aliasSupport.cmdOutputPath) + L"\r\n");
    }
    if (powershellCompiled) {
        SaveUtf8TextFile(
            g_state.aliasSupport.powershellBootstrapPath,
            BuildPowerShellEditorExport() +
            L". " + QuoteForPowerShellScript(g_state.aliasSupport.powershellOutputPath) + L"\r\n");
        SaveUtf8TextFile(
            g_state.aliasSupport.powershellRunnerPath,
            L"param(\r\n"
            L"    [Parameter(Mandatory=$true)][string]$AliasName,\r\n"
            L"    [Parameter(ValueFromRemainingArguments=$true)][string[]]$AliasArgs\r\n"
            L")\r\n" +
            BuildPowerShellEditorExport() +
            L"Remove-Item -LiteralPath " + QuoteForPowerShellScript(runnerStderrPath) +
            L" -ErrorAction SilentlyContinue\r\n"
            L". " + QuoteForPowerShellScript(g_state.aliasSupport.powershellOutputPath) + L"\r\n"
            L"& $AliasName @AliasArgs 2>> " + QuoteForPowerShellScript(runnerStderrPath) + L"\r\n"
            L"if ($null -ne $global:LASTEXITCODE) { exit $global:LASTEXITCODE }\r\n");
    }
    if (posixCompiled) {
        SaveUtf8TextFile(
            g_state.aliasSupport.posixBootstrapPath,
            BuildPosixEditorExport() +
            L". " + QuoteForShellScript(g_state.aliasSupport.posixOutputPath) + L"\n");
    }

    // Only a non-zero exit is reported here. A broken ShortcutMap still exits
    // 0, so it is caught after the list step instead.
    if (!powershellCompiled || !cmdCompiled || !posixCompiled) {
        ReportAliasCompilerDiagnostics(CollectAliasCompilerDiagnostics());
    }
    return powershellCompiled;
}

// aliasc writes diagnostics (broken ShortcutMap YAML, unreadable source, ...)
// to stderr while still exiting 0, so a bad ShortcutMap silently produces an
// import that is missing every mapped entry. Collect what the last cycle said.
std::wstring CollapseAliasDiagnosticText(const std::wstring& text) {
    // aliasc errors span several lines (message, source line, caret marker).
    // Keeping them on one line keeps the debug log greppable.
    std::wstring collapsed;
    collapsed.reserve(text.size());
    bool previousWasSeparator = false;
    for (const wchar_t ch : text) {
        const bool isSeparator = ch == L'\r' || ch == L'\n' || ch == L'\t';
        if (isSeparator) {
            if (!previousWasSeparator) {
                collapsed += L" | ";
            }
            previousWasSeparator = true;
            continue;
        }
        previousWasSeparator = false;
        collapsed += ch;
    }
    return Trim(collapsed);
}

std::wstring CollectAliasCompilerDiagnostics() {
    const AliasCompilerStderrPaths& paths = g_state.aliasSupport.stderrPaths;
    const std::wstring* diagnosticFiles[] = {
        &paths.list,
        &paths.powershell,
        &paths.cmd,
        &paths.posix,
        &paths.version,
    };

    std::wstring diagnostics;
    for (const std::wstring* path : diagnosticFiles) {
        if (path->empty()) {
            continue;
        }
        const std::wstring text = Trim(LoadUtf8TextFile(*path));
        if (text.empty() || diagnostics.find(text) != std::wstring::npos) {
            continue;
        }
        if (!diagnostics.empty()) {
            diagnostics += L"\n";
        }
        diagnostics += text;
    }
    return diagnostics;
}

void ReportAliasCompilerDiagnostics(const std::wstring& diagnostics) {
    const std::wstring diagnosticsLogPath =
        g_state.aliasSupport.supportDirectory.empty()
            ? std::wstring()
            : (std::filesystem::path(g_state.aliasSupport.supportDirectory) /
               L"aliasc-diagnostics.log").wstring();

    if (diagnostics.empty()) {
        if (!g_state.reportedAliasDiagnostics.empty()) {
            g_state.reportedAliasDiagnostics.clear();
            g_state.pendingAliasDiagnosticsNotice = false;
            if (!diagnosticsLogPath.empty()) {
                AppendUtf8TextFile(diagnosticsLogPath, FormatLocalTimestampPrefix() + L"[cleared]\n");
            }
            AppendHotkeyDebugLog(L"aliasc diagnostics cleared.");
        }
        return;
    }

    // A persistent error would otherwise be re-logged on every import cycle.
    if (diagnostics == g_state.reportedAliasDiagnostics) {
        return;
    }
    g_state.reportedAliasDiagnostics = diagnostics;

    // The hotkey debug log is opt-in, so the diagnostics also land in the
    // alias-support directory where they are discoverable after the fact.
    const std::wstring collapsed = CollapseAliasDiagnosticText(diagnostics);
    if (!diagnosticsLogPath.empty()) {
        AppendUtf8TextFile(diagnosticsLogPath, FormatLocalTimestampPrefix() + collapsed + L"\n");
    }
    AppendHotkeyDebugLog(L"aliasc diagnostics: " + collapsed);

    // Reloads run in the background while the user is typing, so the actual
    // message box is deferred until the launcher is shown next.
    g_state.pendingAliasDiagnosticsNotice = true;
}

// Called from ShowLauncher: the import may have failed long before the user
// opened the launcher, and a modal box at that point would steal focus.
void ShowPendingAliasDiagnosticsNotice() {
    if (!g_state.pendingAliasDiagnosticsNotice || g_state.reportedAliasDiagnostics.empty()) {
        return;
    }
    if (g_state.hostWindow == nullptr) {
        return;
    }

    g_state.pendingAliasDiagnosticsNotice = false;
    const std::wstring message =
        L"aliasc reported a problem while importing aliases and ShortcutMap entries:\n\n" +
        g_state.reportedAliasDiagnostics +
        L"\n\nEntries from the failed source are missing until this is fixed.\n"
        L"Details: " + g_state.aliasSupport.supportDirectory +
        L"\\aliasc-diagnostics.log";
    // The launcher is not visible yet, so the box has to claim the foreground
    // itself; otherwise a warning nobody sees is the only notification.
    MessageBoxW(
        g_state.launcherWindow != nullptr ? g_state.launcherWindow : g_state.hostWindow,
        message.c_str(),
        L"DoRun Alias Import",
        MB_OK | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST);
}

std::wstring MakeAliasRunnerCommandLine(std::wstring_view runnerPath, std::wstring_view aliasName) {
    return L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File " +
        QuoteCommandLineArgument(std::wstring(runnerPath)) +
        L" -AliasName " + QuoteCommandLineArgument(std::wstring(aliasName));
}

void SetAliasCommandVariable(const std::wstring& key, std::wstring value) {
    g_state.commandVariables.insert_or_assign(key, std::move(value));
}

void ClearAliasCommandVariables() {
    static constexpr const wchar_t* kAliasVariableNames[] = {
        L"ALIAS_FILE",
        L"ALIAS_WINDOWS_LOADER",
        L"ALIAS_BASH_LOADER",
        L"ALIASC_BIN",
        L"ALIASC_COMPILER",
        L"ALIASC_CMD_OUTPUT",
        L"ALIASC_CMD_MACROFILE",
        L"ALIASC_CMD_BOOTSTRAP",
        L"ALIASC_CMD_INIT",
        L"ALIASC_CMD_INNER",
        L"ALIASC_POWERSHELL_OUTPUT",
        L"ALIASC_POWERSHELL_BOOTSTRAP",
        L"ALIASC_POWERSHELL_RUNNER",
        L"ALIASC_POWERSHELL_INNER",
        L"ALIASC_PWSH_OUTPUT",
        L"ALIASC_PWSH_BOOTSTRAP",
        L"ALIASC_PWSH_INNER",
        L"ALIASC_POSIX_OUTPUT",
        L"ALIASC_POSIX_BOOTSTRAP",
        L"ALIASC_BASH_BOOTSTRAP",
        L"ALIASC_BASH_INNER",
        L"ALIAS_CMD_MACROFILE",
        L"ALIAS_CMD_BOOTSTRAP",
        L"ALIAS_CMD_INIT",
        L"ALIAS_CMD_INNER",
        L"ALIAS_POWERSHELL_BOOTSTRAP",
        L"ALIAS_POWERSHELL_INNER",
        L"ALIAS_PWSH_BOOTSTRAP",
        L"ALIAS_PWSH_INNER",
        L"ALIAS_BASH_BOOTSTRAP",
        L"ALIAS_BASH_INNER",
    };

    for (const wchar_t* name : kAliasVariableNames) {
        g_state.commandVariables.erase(name);
    }
}

void ConfigureAliasSupport(const std::wstring& configPath, const std::wstring& content) {
    g_state.aliasSupport = AliasSupportConfig {};
    ClearAliasCommandVariables();

    const std::unordered_map<std::wstring, std::wstring> aliasSettings = ParseYamlScalarMapBlock(content, L"ALIASES");
    auto getAliasSetting = [&](std::wstring_view scopedKey, std::wstring_view legacyKey) -> std::wstring {
        const std::wstring scoped = Uppercase(Trim(scopedKey));
        if (const auto it = aliasSettings.find(scoped); it != aliasSettings.end()) {
            return it->second;
        }
        const std::wstring legacy = Uppercase(Trim(legacyKey));
        if (const auto it = g_state.commandVariables.find(legacy); it != g_state.commandVariables.end()) {
            return it->second;
        }
        return L"";
    };

    g_state.aliasSupport.configPath = configPath;

    const std::wstring sourcePath = ResolveConfiguredPath(
        getAliasSetting(L"FILE", L"ALIAS_FILE"),
        configPath);

    // aliasc expands ShortcutMap on its own, so it is an independent alias source.
    std::error_code error;
    const std::wstring configuredShortcutMap = getAliasSetting(L"SHORTCUT_MAP", L"ALIAS_SHORTCUT_MAP");
    if (!configuredShortcutMap.empty()) {
        const std::wstring trimmedShortcutMap = Trim(configuredShortcutMap);
        if (!trimmedShortcutMap.empty()) {
            g_state.aliasSupport.shortcutMapPath = ResolveConfiguredPath(trimmedShortcutMap, configPath);
        }
    }

    if (sourcePath.empty() && g_state.aliasSupport.shortcutMapPath.empty()) {
        return;
    }

    // A stale ALIASES.FILE must not disable the ShortcutMap import: aliasc reports
    // a missing source but still expands the map, so keep the path as configured
    // and let the compiler decide.
    g_state.aliasSupport.sourcePath = sourcePath;
    const std::wstring configuredCompiler = ExpandEnvironmentVariables(ExpandCommandVariables(
        getAliasSetting(L"COMPILER", L"ALIASC_BIN")));
    if (configuredCompiler.empty()) {
        g_state.aliasSupport.compilerCommand = GetAliasCompilerCommand();
        error.clear();
        if (std::filesystem::exists(L"C:\\~\\Scoop\\apps\\aliasc\\current\\aliasc.exe", error) && !error) {
            g_state.aliasSupport.compilerPath = L"C:\\~\\Scoop\\apps\\aliasc\\current\\aliasc.exe";
        }
    } else {
        const std::wstring trimmedCompiler = Trim(configuredCompiler);
        const bool looksLikePath = trimmedCompiler.find_first_of(L"\\/") != std::wstring::npos ||
            Lowercase(trimmedCompiler).ends_with(L".exe");
        if (looksLikePath) {
            const std::wstring compilerPath = ResolveConfiguredPath(trimmedCompiler, configPath);
            g_state.aliasSupport.compilerPath = compilerPath;
            g_state.aliasSupport.compilerCommand = QuoteCommandLineArgument(compilerPath);
        } else {
            g_state.aliasSupport.compilerCommand = trimmedCompiler;
        }
    }

    const std::wstring showWindowSetting = getAliasSetting(L"SHOW_WINDOW", L"ALIAS_SHOW_WINDOW");
    if (!showWindowSetting.empty()) {
        g_state.aliasSupport.showCommand = _wtoi(Trim(showWindowSetting).c_str());
    }

    const std::wstring showDefinitionSetting = getAliasSetting(L"SHOW_DEFINITION", L"ALIAS_SHOW_DEFINITION");
    if (!showDefinitionSetting.empty()) {
        const std::wstring value = Lowercase(Trim(showDefinitionSetting));
        g_state.aliasSupport.showDefinition = !(value == L"0" || value == L"false");
    }

    const std::filesystem::path supportDirectory = GetAliasSupportDirectory();
    std::filesystem::create_directories(supportDirectory, error);
    if (error) {
        return;
    }

    g_state.aliasSupport.supportDirectory = supportDirectory.wstring();

    g_state.aliasSupport.cmdOutputPath = (supportDirectory / L"aliasc-cmd.mac").wstring();
    g_state.aliasSupport.cmdBootstrapPath = (supportDirectory / L"aliasc-cmd-bootstrap.cmd").wstring();
    g_state.aliasSupport.powershellOutputPath = (supportDirectory / L"aliasc-powershell.ps1").wstring();
    g_state.aliasSupport.powershellBootstrapPath = (supportDirectory / L"aliasc-powershell-bootstrap.ps1").wstring();
    g_state.aliasSupport.powershellRunnerPath = (supportDirectory / L"aliasc-powershell-runner.ps1").wstring();
    g_state.aliasSupport.posixOutputPath = (supportDirectory / L"aliasc-posix.sh").wstring();
    g_state.aliasSupport.posixBootstrapPath = (supportDirectory / L"aliasc-posix-bootstrap.sh").wstring();
    g_state.aliasSupport.stderrPaths.version = (supportDirectory / L"aliasc-version.stderr.txt").wstring();
    g_state.aliasSupport.stderrPaths.powershell = (supportDirectory / L"aliasc-powershell.stderr.txt").wstring();
    g_state.aliasSupport.stderrPaths.cmd = (supportDirectory / L"aliasc-cmd.stderr.txt").wstring();
    g_state.aliasSupport.stderrPaths.posix = (supportDirectory / L"aliasc-posix.stderr.txt").wstring();
    g_state.aliasSupport.stderrPaths.list = (supportDirectory / L"aliasc-list.stderr.txt").wstring();
    g_state.aliasSupport.compilerReady = RunAliasCompiler(
        g_state.aliasSupport.compilerCommand,
        L"--version",
        std::filesystem::path(configPath).parent_path().wstring(),
        g_state.aliasSupport.stderrPaths.version);
    if (!g_state.aliasSupport.compilerReady) {
        // A missing or broken aliasc disables the whole import; say so instead
        // of silently dropping every alias and ShortcutMap entry.
        std::wstring diagnostics = CollectAliasCompilerDiagnostics();
        if (diagnostics.empty()) {
            diagnostics = L"Compiler command failed: " + g_state.aliasSupport.compilerCommand;
        }
        ReportAliasCompilerDiagnostics(diagnostics);
        return;
    }

    SetAliasCommandVariable(L"ALIAS_FILE", g_state.aliasSupport.sourcePath);
    SetAliasCommandVariable(L"ALIASC_BIN", g_state.aliasSupport.compilerCommand);
    SetAliasCommandVariable(L"ALIASC_COMPILER", g_state.aliasSupport.compilerCommand);
    SetAliasCommandVariable(L"ALIASC_CMD_OUTPUT", g_state.aliasSupport.cmdOutputPath);
    SetAliasCommandVariable(L"ALIASC_CMD_MACROFILE", g_state.aliasSupport.cmdOutputPath);
    SetAliasCommandVariable(L"ALIASC_CMD_BOOTSTRAP", g_state.aliasSupport.cmdBootstrapPath);
    SetAliasCommandVariable(L"ALIASC_CMD_INIT", L"doskey /macrofile=" + QuoteCommandLineArgument(g_state.aliasSupport.cmdOutputPath));
    SetAliasCommandVariable(
        L"ALIASC_CMD_INNER",
        L"cmd.exe /k call " + QuoteCommandLineArgument(g_state.aliasSupport.cmdBootstrapPath));
    SetAliasCommandVariable(L"ALIASC_POWERSHELL_OUTPUT", g_state.aliasSupport.powershellOutputPath);
    SetAliasCommandVariable(L"ALIASC_POWERSHELL_BOOTSTRAP", g_state.aliasSupport.powershellBootstrapPath);
    SetAliasCommandVariable(L"ALIASC_POWERSHELL_RUNNER", g_state.aliasSupport.powershellRunnerPath);
    SetAliasCommandVariable(L"ALIASC_POWERSHELL_INNER",
        L"powershell.exe -NoExit -NoLogo -File " + QuoteCommandLineArgument(g_state.aliasSupport.powershellBootstrapPath));
    SetAliasCommandVariable(L"ALIASC_PWSH_OUTPUT", g_state.aliasSupport.powershellOutputPath);
    SetAliasCommandVariable(L"ALIASC_PWSH_BOOTSTRAP", g_state.aliasSupport.powershellBootstrapPath);
    SetAliasCommandVariable(L"ALIASC_PWSH_INNER",
        L"pwsh.exe -NoExit -NoLogo -File " + QuoteCommandLineArgument(g_state.aliasSupport.powershellBootstrapPath));
    SetAliasCommandVariable(L"ALIASC_POSIX_OUTPUT", g_state.aliasSupport.posixOutputPath);
    SetAliasCommandVariable(L"ALIASC_POSIX_BOOTSTRAP", g_state.aliasSupport.posixBootstrapPath);
    SetAliasCommandVariable(L"ALIASC_BASH_BOOTSTRAP", g_state.aliasSupport.posixBootstrapPath);
    SetAliasCommandVariable(L"ALIASC_BASH_INNER",
        L"bash --init-file " + QuoteCommandLineArgument(g_state.aliasSupport.posixBootstrapPath) + L" -i");

    // Preserve the old variable names as aliases for templates written before aliasc.
    SetAliasCommandVariable(L"ALIAS_CMD_MACROFILE", g_state.aliasSupport.cmdOutputPath);
    SetAliasCommandVariable(L"ALIAS_CMD_BOOTSTRAP", g_state.aliasSupport.cmdBootstrapPath);
    SetAliasCommandVariable(L"ALIAS_CMD_INIT", L"doskey /macrofile=" + QuoteCommandLineArgument(g_state.aliasSupport.cmdOutputPath));
    SetAliasCommandVariable(L"ALIAS_CMD_INNER", L"cmd.exe /k call " + QuoteCommandLineArgument(g_state.aliasSupport.cmdBootstrapPath));
    SetAliasCommandVariable(L"ALIAS_POWERSHELL_BOOTSTRAP", g_state.aliasSupport.powershellBootstrapPath);
    SetAliasCommandVariable(L"ALIAS_POWERSHELL_INNER",
        L"powershell.exe -NoExit -NoLogo -File " + QuoteCommandLineArgument(g_state.aliasSupport.powershellBootstrapPath));
    SetAliasCommandVariable(L"ALIAS_PWSH_BOOTSTRAP", g_state.aliasSupport.powershellBootstrapPath);
    SetAliasCommandVariable(L"ALIAS_PWSH_INNER",
        L"pwsh.exe -NoExit -NoLogo -File " + QuoteCommandLineArgument(g_state.aliasSupport.powershellBootstrapPath));
    SetAliasCommandVariable(L"ALIAS_BASH_BOOTSTRAP", g_state.aliasSupport.posixBootstrapPath);
    SetAliasCommandVariable(L"ALIAS_BASH_INNER",
        L"bash --init-file " + QuoteCommandLineArgument(g_state.aliasSupport.posixBootstrapPath) + L" -i");
}

std::wstring NormalizeHistoryField(std::wstring_view text) {
    return Lowercase(Trim(text));
}

std::wstring NormalizeCommandNameKey(std::wstring_view text) {
    return Lowercase(Trim(text));
}

std::wstring BuildItemKey(ItemSourceKind sourceKind, std::wstring_view commandLine, std::wstring_view workingDirectory) {
    return std::to_wstring(static_cast<int>(sourceKind)) + L"\n" +
        NormalizeHistoryField(commandLine) + L"\n" +
        NormalizeHistoryField(workingDirectory);
}

std::wstring BuildAliasImportDependencySignature() {
    if ((g_state.aliasSupport.sourcePath.empty() && g_state.aliasSupport.shortcutMapPath.empty()) ||
        g_state.aliasSupport.compilerCommand.empty()) {
        return L"";
    }

    std::vector<std::wstring> dependencyPaths;
    if (!g_state.aliasSupport.sourcePath.empty()) {
        dependencyPaths.push_back(g_state.aliasSupport.sourcePath);
    }
    if (!g_state.aliasSupport.compilerPath.empty()) {
        dependencyPaths.push_back(g_state.aliasSupport.compilerPath);
    }

    const std::filesystem::path sourcePath(g_state.aliasSupport.sourcePath);
    const std::filesystem::path sourceDirectory = sourcePath.parent_path();
    if (!sourceDirectory.empty()) {
        dependencyPaths.push_back((sourceDirectory / L"alias.local").wstring());
    }
    // Track every ShortcutMap location aliasc may read so a config reload
    // reimports when any of them changes: an explicit ALIASES.SHORTCUT_MAP,
    // the %USERPROFILE%\.config default (aliasc's preference), and the
    // source-adjacent fallback aliasc uses when the default is missing.
    if (!g_state.aliasSupport.shortcutMapPath.empty()) {
        dependencyPaths.push_back(g_state.aliasSupport.shortcutMapPath);
    }
    dependencyPaths.push_back(ExpandEnvironmentVariables(L"%USERPROFILE%\\.config\\ShortcutMap.yaml"));
    if (!sourceDirectory.empty()) {
        dependencyPaths.push_back((sourceDirectory / L"ShortcutMap.yaml").wstring());
    }

    std::sort(dependencyPaths.begin(), dependencyPaths.end());
    dependencyPaths.erase(std::unique(dependencyPaths.begin(), dependencyPaths.end()), dependencyPaths.end());

    std::wostringstream signature;
    signature << L"compiler=" << g_state.aliasSupport.compilerCommand << L'\n';
    signature << L"show_window=" << g_state.aliasSupport.showCommand << L'\n';
    signature << L"show_definition=" << (g_state.aliasSupport.showDefinition ? 1 : 0) << L'\n';
    // The generated runner/bootstrap scripts embed the editor fallback, so a
    // changed EDITOR has to regenerate them instead of waiting for another
    // dependency to move.
    signature << L"editor=" << GetAliasEditorExecutable() << L'\n';
    for (const std::wstring& path : dependencyPaths) {
        std::error_code error;
        const bool exists = std::filesystem::exists(path, error) && !error;
        long long tickCount = 0;
        if (exists) {
            error.clear();
            const auto lastWriteTime = std::filesystem::last_write_time(path, error);
            if (!error) {
                tickCount = static_cast<long long>(lastWriteTime.time_since_epoch().count());
            }
        }
        signature << path << L'|' << (exists ? 1 : 0) << L'|' << tickCount << L'\n';
    }

    return signature.str();
}

void AppendAliasItemsToCollections(const std::vector<LaunchItem>& aliasItems, bool appendToResultItems) {
    for (const LaunchItem& cachedItem : aliasItems) {
        LaunchItem item = cachedItem;
        const std::wstring nameKey = NormalizeCommandNameKey(item.name);
        if (!nameKey.empty()) {
            g_state.commandItemsByName.insert_or_assign(nameKey, item);
        }
        if (appendToResultItems) {
            g_state.items.push_back(std::move(item));
        }
    }
}

std::wstring BuildCommandIdentity(const LaunchItem& item) {
    if (!item.inlineBatchScript.empty()) {
        return L"inline-batch\n" + item.inlineBatchScript;
    }
    return item.commandLine;
}

std::wstring GetDefaultHistoryDatabasePath() {
    const std::wstring localAppDataDirectory = GetLocalAppDataDirectory();
    if (localAppDataDirectory.empty()) {
        return (std::filesystem::path(GetModuleDirectory()) / L"history.db").wstring();
    }
    return (std::filesystem::path(localAppDataDirectory) / L"history.db").wstring();
}

std::wstring GetHistoryDatabasePath() {
    if (!g_state.historyConfig.databasePath.empty()) {
        return ExpandEnvironmentVariables(g_state.historyConfig.databasePath);
    }
    return GetDefaultHistoryDatabasePath();
}

std::wstring GetFilesystemCachePath() {
    const std::wstring localAppDataDirectory = GetLocalAppDataDirectory();
    if (localAppDataDirectory.empty()) {
        return (std::filesystem::path(GetModuleDirectory()) / L"filesystem-cache.txt").wstring();
    }
    return (std::filesystem::path(localAppDataDirectory) / L"filesystem-cache.txt").wstring();
}

std::wstring GetHotkeyDebugLogPath() {
    const std::wstring localAppDataDirectory = GetLocalAppDataDirectory();
    if (localAppDataDirectory.empty()) {
        return (std::filesystem::path(GetModuleDirectory()) / L"hotkey-debug.log").wstring();
    }
    return (std::filesystem::path(localAppDataDirectory) / L"hotkey-debug.log").wstring();
}

// DIR paths that do not resolve are not fatal, so they never open a dialog, but
// they still have to be discoverable after the fact: unlike the opt-in hotkey
// log, this file is always written when a DIR PATH is unusable.
std::wstring GetScanDirectoryNoticePath() {
    const std::wstring localAppDataDirectory = GetLocalAppDataDirectory();
    if (localAppDataDirectory.empty()) {
        return (std::filesystem::path(GetModuleDirectory()) / L"scan-directories.log").wstring();
    }
    return (std::filesystem::path(localAppDataDirectory) / L"scan-directories.log").wstring();
}

std::wstring EscapeCacheField(std::wstring_view value) {
    std::wstring escaped;
    escaped.reserve(value.size());
    for (const wchar_t ch : value) {
        switch (ch) {
        case L'\\':
            escaped += L"\\\\";
            break;
        case L'\t':
            escaped += L"\\t";
            break;
        case L'\n':
            escaped += L"\\n";
            break;
        case L'\r':
            escaped += L"\\r";
            break;
        default:
            escaped.push_back(ch);
            break;
        }
    }
    return escaped;
}

std::wstring UnescapeCacheField(std::wstring_view value) {
    std::wstring unescaped;
    unescaped.reserve(value.size());
    bool escaped = false;
    for (const wchar_t ch : value) {
        if (!escaped) {
            if (ch == L'\\') {
                escaped = true;
            } else {
                unescaped.push_back(ch);
            }
            continue;
        }

        switch (ch) {
        case L't':
            unescaped.push_back(L'\t');
            break;
        case L'n':
            unescaped.push_back(L'\n');
            break;
        case L'r':
            unescaped.push_back(L'\r');
            break;
        case L'\\':
            unescaped.push_back(L'\\');
            break;
        default:
            unescaped.push_back(L'\\');
            unescaped.push_back(ch);
            break;
        }
        escaped = false;
    }
    if (escaped) {
        unescaped.push_back(L'\\');
    }
    return unescaped;
}

std::wstring NormalizePathForComparison(const std::filesystem::path& path) {
    std::wstring normalized = path.lexically_normal().wstring();
    while (normalized.size() > 3 && (normalized.back() == L'\\' || normalized.back() == L'/')) {
        normalized.pop_back();
    }
    return Lowercase(std::move(normalized));
}

std::wstring ResolveExcludedDirectoryPath(const std::wstring& root, const std::wstring& excludedDirectory) {
    std::filesystem::path path(Trim(excludedDirectory));
    if (path.empty()) {
        return L"";
    }
    if (path.is_relative()) {
        path = std::filesystem::path(root) / path;
    }
    return NormalizePathForComparison(path);
}

bool IsPathUnderDirectory(const std::wstring& normalizedPath, const std::wstring& normalizedDirectory) {
    if (normalizedPath == normalizedDirectory) {
        return true;
    }
    if (normalizedPath.size() <= normalizedDirectory.size() || !normalizedPath.starts_with(normalizedDirectory)) {
        return false;
    }
    const wchar_t separator = normalizedPath[normalizedDirectory.size()];
    return separator == L'\\' || separator == L'/';
}

bool IsExcludedScanPath(const ScanDirectoryConfig& directory, const std::filesystem::path& path) {
    if (directory.excludedDirectories.empty()) {
        return false;
    }

    const std::wstring normalizedPath = NormalizePathForComparison(path);
    for (const std::wstring& excludedDirectory : directory.excludedDirectories) {
        if (IsPathUnderDirectory(normalizedPath, excludedDirectory)) {
            return true;
        }
    }
    return false;
}

std::wstring BuildScanDirectorySignature() {
    std::vector<std::wstring> parts;
    parts.reserve(g_state.scanDirectories.size());
    for (const ScanDirectoryConfig& directory : g_state.scanDirectories) {
        std::vector<std::wstring> extensions(directory.extensions.begin(), directory.extensions.end());
        std::sort(extensions.begin(), extensions.end());
        std::wstring part = directory.path + L"|" + (directory.recursive ? L"1" : L"0") +
            L"|d" + std::to_wstring(directory.maxDepth);
        for (const std::wstring& extension : extensions) {
            part += L"|";
            part += extension;
        }
        std::vector<std::wstring> excludedDirectories = directory.excludedDirectories;
        std::sort(excludedDirectories.begin(), excludedDirectories.end());
        for (const std::wstring& excludedDirectory : excludedDirectories) {
            part += L"|!";
            part += excludedDirectory;
        }
        parts.push_back(std::move(part));
    }
    std::sort(parts.begin(), parts.end());

    std::wstring signature = kFilesystemCacheMagic;
    for (const std::wstring& part : parts) {
        signature += L"\n";
        signature += part;
    }
    return signature;
}

bool IsSubsequenceMatch(std::wstring_view text, std::wstring_view query) {
    if (query.empty()) {
        return true;
    }

    size_t queryIndex = 0;
    for (const wchar_t ch : text) {
        if (ch == query[queryIndex]) {
            ++queryIndex;
            if (queryIndex == query.size()) {
                return true;
            }
        }
    }
    return false;
}

std::vector<std::wstring> SplitQueryTokens(std::wstring_view query) {
    std::vector<std::wstring> tokens;
    std::wstringstream stream { std::wstring(query) };
    std::wstring token;
    while (stream >> token) {
        tokens.push_back(token);
    }
    return tokens;
}

int GetMatchScoreForText(std::wstring_view haystack, std::wstring_view needle, int exactScore, int prefixScore, int substringScore, int subsequenceScore) {
    if (needle.empty()) {
        return 1;
    }

    const std::wstring normalizedHaystack = Lowercase(haystack);
    const std::wstring normalizedNeedle = Lowercase(needle);
    if (normalizedHaystack == normalizedNeedle) {
        return exactScore;
    }
    if (normalizedHaystack.starts_with(normalizedNeedle)) {
        return prefixScore;
    }
    if (normalizedHaystack.find(normalizedNeedle) != std::wstring::npos) {
        return substringScore;
    }
    if (g_state.historyConfig.fuzzyEnabled && IsSubsequenceMatch(normalizedHaystack, normalizedNeedle)) {
        return subsequenceScore;
    }
    return -1;
}

int GetMatchScoreForNormalizedText(std::wstring_view normalizedHaystack, std::wstring_view normalizedNeedle, int exactScore, int prefixScore, int substringScore, int subsequenceScore) {
    if (normalizedNeedle.empty()) {
        return 1;
    }

    if (normalizedHaystack == normalizedNeedle) {
        return exactScore;
    }
    if (normalizedHaystack.starts_with(normalizedNeedle)) {
        return prefixScore;
    }
    if (normalizedHaystack.find(normalizedNeedle) != std::wstring::npos) {
        return substringScore;
    }
    if (g_state.historyConfig.fuzzyEnabled && IsSubsequenceMatch(normalizedHaystack, normalizedNeedle)) {
        return subsequenceScore;
    }
    return -1;
}

void PopulateSearchFields(LaunchItem& item) {
    item.normalizedName = Lowercase(item.name);
    item.normalizedCommandLine = Lowercase(item.commandLine);

    std::filesystem::path commandPath(item.commandLine);
    item.normalizedCommandBaseName = Lowercase(commandPath.stem().wstring());
}

int ComputeMatchScore(const LaunchItem& item, const std::vector<std::wstring>& normalizedTokens) {
    if (normalizedTokens.empty()) {
        return 1;
    }

    int score = 0;
    for (const std::wstring& normalizedToken : normalizedTokens) {
        const int nameScore = GetMatchScoreForNormalizedText(item.normalizedName, normalizedToken, 100, 90, 75, 60);
        const int commandBaseScore = GetMatchScoreForNormalizedText(item.normalizedCommandBaseName, normalizedToken, 55, 55, 50, 45);
        const int commandScore = GetMatchScoreForNormalizedText(item.normalizedCommandLine, normalizedToken, 40, 40, 40, 25);
        const int bestScore = std::max({nameScore, commandBaseScore, commandScore});
        if (bestScore < 0) {
            return -1;
        }
        score += bestScore;
    }

    return score;
}

std::wstring GetCurrentUtcTimestamp() {
    SYSTEMTIME utcNow {};
    GetSystemTime(&utcNow);

    wchar_t buffer[32] {};
    swprintf_s(
        buffer,
        L"%04u-%02u-%02uT%02u:%02u:%02uZ",
        utcNow.wYear,
        utcNow.wMonth,
        utcNow.wDay,
        utcNow.wHour,
        utcNow.wMinute,
        utcNow.wSecond);
    return buffer;
}

ULONGLONG SystemTimeToUnixLikeTicks(const SYSTEMTIME& systemTime) {
    FILETIME fileTime {};
    if (SystemTimeToFileTime(&systemTime, &fileTime) == FALSE) {
        return 0;
    }

    ULARGE_INTEGER value {};
    value.LowPart = fileTime.dwLowDateTime;
    value.HighPart = fileTime.dwHighDateTime;
    return value.QuadPart;
}

std::optional<SYSTEMTIME> ParseUtcTimestamp(std::wstring_view value) {
    SYSTEMTIME timestamp {};
    if (swscanf_s(
            std::wstring(value).c_str(),
            L"%hu-%hu-%huT%hu:%hu:%huZ",
            &timestamp.wYear,
            &timestamp.wMonth,
            &timestamp.wDay,
            &timestamp.wHour,
            &timestamp.wMinute,
            &timestamp.wSecond) != 6) {
        return std::nullopt;
    }
    return timestamp;
}

int ComputeRecencyBonus(const std::wstring& lastRunUtc, ULONGLONG nowTicks) {
    if (!g_state.historyConfig.recencyEnabled || lastRunUtc.empty()) {
        return 0;
    }

    const std::optional<SYSTEMTIME> lastRun = ParseUtcTimestamp(lastRunUtc);
    if (!lastRun) {
        return 0;
    }

    const ULONGLONG lastRunTicks = SystemTimeToUnixLikeTicks(*lastRun);
    if (nowTicks <= lastRunTicks) {
        return 30;
    }

    const double hoursSinceLastRun = static_cast<double>(nowTicks - lastRunTicks) / 10000000.0 / 3600.0;
    if (hoursSinceLastRun <= 24.0) {
        return 30;
    }
    if (hoursSinceLastRun <= 24.0 * 7.0) {
        return 20;
    }
    if (hoursSinceLastRun <= 24.0 * 30.0) {
        return 10;
    }
    if (hoursSinceLastRun <= 24.0 * 90.0) {
        return 5;
    }
    return 0;
}

HFONT CreateConfiguredUiFont(int dpi, std::wstring_view fontFamily, int pointSize, bool bold = false) {
    NONCLIENTMETRICSW metrics {};
    metrics.cbSize = sizeof(metrics);
    if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, static_cast<UINT>(dpi)) == FALSE) {
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0);
    }

    const std::wstring_view resolvedFamily = fontFamily.empty() ? std::wstring_view(L"Segoe UI") : fontFamily;
    wcsncpy_s(metrics.lfMessageFont.lfFaceName, resolvedFamily.data(), _TRUNCATE);

    if (pointSize > 0) {
        HDC screenDc = GetDC(nullptr);
        const int logPixelsY = screenDc != nullptr ? GetDeviceCaps(screenDc, LOGPIXELSY) : dpi;
        if (screenDc != nullptr) {
            ReleaseDC(nullptr, screenDc);
        }
        metrics.lfMessageFont.lfHeight = -MulDiv(pointSize, logPixelsY, 72);
    }
    if (bold) {
        metrics.lfMessageFont.lfWeight = FW_SEMIBOLD;
    }

    return CreateFontIndirectW(&metrics.lfMessageFont);
}

void UpdateLauncherBrushes() {
    if (g_state.launcherBackgroundBrush != nullptr) {
        DeleteObject(g_state.launcherBackgroundBrush);
        g_state.launcherBackgroundBrush = nullptr;
    }
    if (g_state.searchBackgroundBrush != nullptr) {
        DeleteObject(g_state.searchBackgroundBrush);
        g_state.searchBackgroundBrush = nullptr;
    }

    g_state.launcherBackgroundBrush = CreateSolidBrush(g_state.launcherAppearance.backgroundColor);
    g_state.searchBackgroundBrush = CreateSolidBrush(g_state.launcherAppearance.searchBackgroundColor);
}

void ApplyFont(HWND window, HFONT font) {
    if (window != nullptr && font != nullptr) {
        SendMessageW(window, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    }
}

int MeasureFontTextHeight(HFONT font) {
    if (font == nullptr) {
        return Scale(18);
    }

    HDC screenDc = GetDC(nullptr);
    if (screenDc == nullptr) {
        return Scale(18);
    }

    const HGDIOBJ oldFont = SelectObject(screenDc, font);
    TEXTMETRICW textMetric {};
    const BOOL ok = GetTextMetricsW(screenDc, &textMetric);
    SelectObject(screenDc, oldFont);
    ReleaseDC(nullptr, screenDc);

    if (ok == FALSE) {
        return Scale(18);
    }
    return textMetric.tmHeight;
}

void UpdateUiFont(int dpi) {
    g_state.dpi = dpi;
    if (g_state.searchFont != nullptr) {
        DeleteObject(g_state.searchFont);
        g_state.searchFont = nullptr;
    }
    if (g_state.resultFont != nullptr) {
        DeleteObject(g_state.resultFont);
        g_state.resultFont = nullptr;
    }
    if (g_state.descriptionFont != nullptr) {
        DeleteObject(g_state.descriptionFont);
        g_state.descriptionFont = nullptr;
    }

    g_state.searchFont = CreateConfiguredUiFont(dpi, g_state.launcherAppearance.searchFontFamily, g_state.launcherAppearance.searchFontPointSize);
    g_state.resultFont = CreateConfiguredUiFont(dpi, g_state.launcherAppearance.resultFontFamily, g_state.launcherAppearance.resultFontPointSize);
    const int descriptionPointSize = g_state.launcherAppearance.resultFontPointSize > 0
        ? std::max(6, g_state.launcherAppearance.resultFontPointSize - 2)
        : 8;
    g_state.descriptionFont = CreateConfiguredUiFont(dpi, g_state.launcherAppearance.resultFontFamily, descriptionPointSize);
}

bool TryApplyNativeRoundedCorners() {
    if (g_state.launcherWindow == nullptr) {
        return false;
    }

    const DWM_WINDOW_CORNER_PREFERENCE preference = static_cast<DWM_WINDOW_CORNER_PREFERENCE>(
        g_state.launcherAppearance.cornerRadius <= 0
            ? DWMWCP_DONOTROUND
            : (g_state.launcherAppearance.cornerRadius <= 12 ? DWMWCP_ROUNDSMALL : DWMWCP_ROUND));
    const HRESULT cornerResult = DwmSetWindowAttribute(
        g_state.launcherWindow,
        DWMWA_WINDOW_CORNER_PREFERENCE,
        &preference,
        sizeof(preference));
    if (FAILED(cornerResult)) {
        return false;
    }

    const COLORREF borderColor = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(
        g_state.launcherWindow,
        DWMWA_BORDER_COLOR,
        &borderColor,
        sizeof(borderColor));
    return true;
}

void ApplyLauncherAppearance() {
    if (g_state.launcherWindow == nullptr) {
        return;
    }

    LONG_PTR exStyle = GetWindowLongPtrW(g_state.launcherWindow, GWL_EXSTYLE);
    if (g_state.launcherAppearance.opacity < 255) {
        exStyle |= WS_EX_LAYERED;
        SetWindowLongPtrW(g_state.launcherWindow, GWL_EXSTYLE, exStyle);
        SetLayeredWindowAttributes(g_state.launcherWindow, 0, static_cast<BYTE>(g_state.launcherAppearance.opacity), LWA_ALPHA);
    } else {
        exStyle &= ~static_cast<LONG_PTR>(WS_EX_LAYERED);
        SetWindowLongPtrW(g_state.launcherWindow, GWL_EXSTYLE, exStyle);
    }

    if (TryApplyNativeRoundedCorners()) {
        SetWindowRgn(g_state.launcherWindow, nullptr, TRUE);
        InvalidateRect(g_state.launcherWindow, nullptr, TRUE);
        return;
    }

    if (g_state.launcherAppearance.cornerRadius <= 0) {
        SetWindowRgn(g_state.launcherWindow, nullptr, TRUE);
        InvalidateRect(g_state.launcherWindow, nullptr, TRUE);
        return;
    }

    RECT windowRect {};
    if (GetWindowRect(g_state.launcherWindow, &windowRect) == FALSE) {
        return;
    }

    const int width = windowRect.right - windowRect.left;
    const int height = windowRect.bottom - windowRect.top;
    if (width <= 0 || height <= 0) {
        return;
    }

    const int diameter = std::max(2, std::min(g_state.launcherAppearance.cornerRadius * 2, std::min(width, height)));
    HRGN region = CreateRoundRectRgn(0, 0, width + 1, height + 1, diameter, diameter);
    if (region == nullptr) {
        return;
    }

    if (SetWindowRgn(g_state.launcherWindow, region, TRUE) == 0) {
        DeleteObject(region);
    }
    InvalidateRect(g_state.launcherWindow, nullptr, TRUE);
}

void LayoutLauncher() {
    RECT workArea {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    const int width = Scale(780);
    const int margin = Scale(16);
    const int controlHeight = std::max(Scale(40), MeasureFontTextHeight(g_state.searchFont) + Scale(16));
    const int descriptionHeight = std::max(Scale(22), MeasureFontTextHeight(g_state.descriptionFont) + Scale(6));
    int listItemHeight = Scale(38);
    if (g_state.resultList != nullptr) {
        const LRESULT measuredHeight = SendMessageW(g_state.resultList, LB_GETITEMHEIGHT, 0, 0);
        if (measuredHeight > 0) {
            listItemHeight = static_cast<int>(measuredHeight);
        }
    }
    const int listHeight = listItemHeight * g_state.launcherAppearance.visibleItemCount;
    const int height = margin * 4 + controlHeight + listHeight + descriptionHeight;
    const int x = workArea.left + ((workArea.right - workArea.left) - width) / 2;
    const int y = workArea.top + ((workArea.bottom - workArea.top) - height) / 4;

    SetWindowPos(g_state.launcherWindow, HWND_TOPMOST, x, y, width, height, SWP_NOACTIVATE);
    MoveWindow(g_state.searchEdit, margin, margin, width - margin * 2, controlHeight, TRUE);
    MoveWindow(g_state.resultList, margin, margin * 2 + controlHeight, width - margin * 2, listHeight, TRUE);
    MoveWindow(g_state.descriptionText, margin, margin * 3 + controlHeight + listHeight, width - margin * 2, descriptionHeight, TRUE);
    ApplyLauncherAppearance();
}

void HideLauncher() {
    if (g_state.launcherWindow != nullptr) {
        KillTimer(g_state.launcherWindow, kVisibilityTimerId);
        KillTimer(g_state.launcherWindow, kSearchDebounceTimerId);
    }
    // Find mode is a one-shot mode, and its state is the "/find " prefix in the
    // search box. Left alone it survives closing the launcher, so the next
    // session would silently keep showing file rows only while the user types a
    // command. Dropping the prefix here (and the text with it, so the reopening
    // starts from the normal list) keeps the mode tied to one launcher session.
    if (g_state.searchEdit != nullptr &&
        IsLauncherQueryInFindMode(GetControlText(g_state.searchEdit))) {
        SetWindowTextW(g_state.searchEdit, L"");
        KillTimer(g_state.launcherWindow, kSearchDebounceTimerId);
    }
    ClearCopyFeedback(false);
    CancelDeferredRefresh();
    ShowWindow(g_state.launcherWindow, SW_HIDE);
}

bool IsChildOrSameWindow(HWND parent, HWND candidate) {
    return parent != nullptr && candidate != nullptr && (parent == candidate || IsChild(parent, candidate) != FALSE);
}

bool IsLauncherRelatedWindow(HWND window) {
    return IsChildOrSameWindow(g_state.launcherWindow, window);
}

void StartVisibilityTimer() {
    if (g_state.launcherWindow != nullptr) {
        SetTimer(g_state.launcherWindow, kVisibilityTimerId, kVisibilityTimerIntervalMs, nullptr);
    }
}

HKL GetEnglishKeyboardLayout() {
    HKL englishLayout = LoadKeyboardLayoutW(L"00000409", KLF_ACTIVATE | KLF_SUBSTITUTE_OK);
    if (englishLayout == nullptr) {
        englishLayout = LoadKeyboardLayoutW(L"00000409", KLF_SUBSTITUTE_OK);
    }
    return englishLayout;
}

void SetEnglishImeForWindow(HWND window) {
    const HKL englishLayout = GetEnglishKeyboardLayout();
    if (englishLayout != nullptr) {
        ActivateKeyboardLayout(englishLayout, 0);
        if (window != nullptr) {
            SendMessageW(window, WM_INPUTLANGCHANGEREQUEST, 0, reinterpret_cast<LPARAM>(englishLayout));
        }
        if (g_state.launcherWindow != nullptr && g_state.launcherWindow != window) {
            SendMessageW(g_state.launcherWindow, WM_INPUTLANGCHANGEREQUEST, 0, reinterpret_cast<LPARAM>(englishLayout));
        }
    }

    if (window == nullptr) {
        return;
    }

    HIMC inputContext = ImmGetContext(window);
    if (inputContext == nullptr) {
        return;
    }

    ImmSetOpenStatus(inputContext, FALSE);
    ImmReleaseContext(window, inputContext);
}

// The launcher's own hotkey, written in the same "^!+@" syntax every other
// hotkey in DoRun.yaml and Command.conf uses, so one format covers all of them.
constexpr wchar_t kDefaultLauncherHotkey[] = L"!space";

void EnsureDefaultHotkey() {
    HotkeyConfig parsed {};
    if (ParseManagedHotkeySpec(kDefaultLauncherHotkey, &parsed)) {
        g_state.hotkey.modifiers = parsed.modifiers;
        g_state.hotkey.vk = parsed.vk;
        return;
    }
    // Unreachable with a literal spec; kept so the launcher always has a hotkey.
    g_state.hotkey.modifiers = MOD_ALT;
    g_state.hotkey.vk = VK_SPACE;
}

void LoadHotkeyConfig() {
    EnsureDefaultHotkey();
    g_state.hotkey.debugLoggingEnabled = false;

    const std::wstring configPath = FindConfigPath(kConfigFileName);
    const std::wstring content = LoadUtf8TextFile(configPath);
    if (content.empty()) {
        return;
    }

    // One syntax for every hotkey in the project: `^` Ctrl, `!` Alt, `+` Shift,
    // `@` Win, then a key name - `!space`, `^!c`, `@F1`, `` !` ``. HOTKEY is the
    // launcher's own hotkey; it used to be spelled as two numbers
    // (HOTKEY_MODIFIERS + HOTKEY_VK), which are still read so an existing
    // DoRun.yaml keeps working, but only when HOTKEY is absent or invalid.
    bool configuredBySpec = false;
    if (const std::optional<std::wstring> spec = ParseYamlString(content, L"HOTKEY")) {
        const std::wstring trimmed = Trim(*spec);
        if (!trimmed.empty()) {
            HotkeyConfig parsed = g_state.hotkey;
            if (ParseManagedHotkeySpec(trimmed, &parsed)) {
                g_state.hotkey.modifiers = parsed.modifiers;
                g_state.hotkey.vk = parsed.vk;
                configuredBySpec = true;
            }
        }
    }

    std::optional<UINT> legacyModifiers;
    std::optional<UINT> legacyVk;
    if (!configuredBySpec) {
        legacyModifiers = ParseYamlUInt(content, L"HOTKEY_MODIFIERS");
        legacyVk = ParseYamlUInt(content, L"HOTKEY_VK");
        if (legacyModifiers) {
            g_state.hotkey.modifiers = *legacyModifiers;
        }
        if (legacyVk) {
            g_state.hotkey.vk = *legacyVk;
        }
    }

    if (const std::optional<bool> debugLoggingEnabled = ParseYamlBool(content, L"HOTKEY_DEBUG_LOG")) {
        g_state.hotkey.debugLoggingEnabled = *debugLoggingEnabled;
    }

    // One line in the debug log instead of a dialog: the numbers still work, but
    // they are the only place left where a hotkey is not a spec string. The
    // suggestion is the exact equivalent, so migrating is a copy and paste.
    if (legacyModifiers || legacyVk) {
        AppendHotkeyDebugLog(
            L"HOTKEY_MODIFIERS/HOTKEY_VK are the old numeric form; use HOTKEY: '" +
            FormatHotkeyConfig(g_state.hotkey) + L"' instead");
    } else if (configuredBySpec &&
               (ParseYamlUInt(content, L"HOTKEY_MODIFIERS") || ParseYamlUInt(content, L"HOTKEY_VK"))) {
        // Silence here would look like the numeric keys stopped working for no
        // reason; say why they have no effect.
        AppendHotkeyDebugLog(
            L"HOTKEY_MODIFIERS/HOTKEY_VK ignored: HOTKEY takes precedence ('" +
            FormatHotkeyConfig(g_state.hotkey) + L"')");
    }

    if (g_state.hotkey.vk == 0U) {
        g_state.hotkey.vk = VK_SPACE;
    }
}

// Periodic forced reload of DoRun.yaml and Command.conf.
//
// `CONFIG_AUTO_RELOAD_SECONDS` is the interval in seconds; 0 disables the
// periodic reload entirely. Negative values are treated as 0.
void LoadConfigReloadConfig() {
    g_state.configAutoReloadSeconds = kDefaultConfigAutoReloadSeconds;

    const std::wstring configPath = FindConfigPath(kConfigFileName);
    const std::wstring content = LoadUtf8TextFile(configPath);
    if (content.empty()) {
        return;
    }

    if (const std::optional<int> seconds = ParseYamlInt(content, L"CONFIG_AUTO_RELOAD_SECONDS")) {
        g_state.configAutoReloadSeconds = std::clamp(*seconds, 0, kMaxConfigAutoReloadSeconds);
    }
}

// DIALOG_FOLLOW_FILE_MANAGER (default true): a file open/save/folder dialog
// jumps to the folder of the Explorer or Total Commander window the user just
// switched away from.
void LoadDialogFollowConfig() {
    g_state.dialogFollowEnabled = true;

    const std::wstring configPath = FindConfigPath(kConfigFileName);
    const std::wstring content = LoadUtf8TextFile(configPath);
    if (content.empty()) {
        return;
    }
    if (const std::optional<bool> enabled = ParseYamlBool(content, L"DIALOG_FOLLOW_FILE_MANAGER")) {
        g_state.dialogFollowEnabled = *enabled;
    }
}

// What DoRun uses when COPY_COMMAND_HOTKEY is missing from DoRun.yaml.
constexpr wchar_t kDefaultCopyCommandHotkey[] = L"^+c";

// Optional hotkey that copies the command line of the currently selected result
// to the clipboard while the launcher is open, e.g. `COPY_COMMAND_HOTKEY: '^+c'`.
// The chord is handled locally inside the launcher window so it is not taken
// away from other applications.
void LoadCopyCommandHotkeyConfig() {
    g_state.copyCommandHotkey = HotkeyConfig {};
    g_state.copyCommandHotkeyEnabled = ParseManagedHotkeySpec(kDefaultCopyCommandHotkey, &g_state.copyCommandHotkey);

    const std::wstring configPath = FindConfigPath(kConfigFileName);
    const std::wstring content = LoadUtf8TextFile(configPath);
    if (content.empty()) {
        return;
    }

    const std::optional<std::wstring> spec = ParseYamlString(content, L"COPY_COMMAND_HOTKEY");
    if (!spec) {
        return;
    }

    const std::wstring trimmedSpec = Trim(*spec);
    const std::wstring lowercaseSpec = Lowercase(trimmedSpec);
    if (trimmedSpec.empty() ||
        trimmedSpec == L"0" ||
        lowercaseSpec == L"none" ||
        lowercaseSpec == L"off" ||
        lowercaseSpec == L"disabled") {
        g_state.copyCommandHotkey = HotkeyConfig {};
        g_state.copyCommandHotkeyEnabled = false;
        return;
    }

    HotkeyConfig parsed {};
    if (!ParseManagedHotkeySpec(trimmedSpec, &parsed)) {
        AppendHotkeyDebugLog(L"Ignoring invalid COPY_COMMAND_HOTKEY: " + trimmedSpec);
        g_state.copyCommandHotkey = HotkeyConfig {};
        g_state.copyCommandHotkeyEnabled = false;
        return;
    }

    g_state.copyCommandHotkey = parsed;
    g_state.copyCommandHotkeyEnabled = true;
}

// Ditto-like clipboard history.
//
// `CLIPBOARD_HISTORY_ENABLED` toggles the whole feature. `CLIPBOARD_HOTKEY`
// uses the same syntax as Command.conf hotkeys and defaults to Ctrl+Backtick.
constexpr wchar_t kDefaultClipboardHotkey[] = L"^BACKTICK";
// Ctrl+E opens the selected history entry in EDITOR for editing.
constexpr wchar_t kDefaultClipboardEditHotkey[] = L"^e";

// A disabled hotkey is represented by vk == 0; the modifiers are cleared too so
// nothing (e.g. the "does this use Shift/Win" checks) can see a stale chord.
void DisableClipboardHotkey() {
    g_state.clipboardConfig.hotkey = HotkeyConfig {};
    g_state.clipboardConfig.hotkey.modifiers = 0;
    g_state.clipboardConfig.hotkey.vk = 0;
}

void LoadClipboardConfig() {
    g_state.clipboardConfig = ClipboardConfig {};

    HotkeyConfig defaultHotkey {};
    if (ParseManagedHotkeySpec(kDefaultClipboardHotkey, &defaultHotkey)) {
        g_state.clipboardConfig.hotkey = defaultHotkey;
    } else {
        DisableClipboardHotkey();
    }

    const std::wstring configPath = FindConfigPath(kConfigFileName);
    const std::wstring content = LoadUtf8TextFile(configPath);
    if (content.empty()) {
        return;
    }

    if (const std::optional<bool> enabled = ParseYamlBool(content, L"CLIPBOARD_HISTORY_ENABLED")) {
        g_state.clipboardConfig.enabled = *enabled;
    }
    if (const std::optional<int> maxRows = ParseYamlInt(content, L"CLIPBOARD_HISTORY_MAX_ROWS")) {
        g_state.clipboardConfig.maxRows = std::clamp(*maxRows, 1, 5000);
    }
    if (const std::optional<int> visibleItemCount = ParseYamlInt(content, L"CLIPBOARD_VISIBLE_ITEM_COUNT")) {
        g_state.clipboardConfig.visibleItemCount = std::clamp(*visibleItemCount, 1, 40);
    }
    if (const std::optional<bool> captureText = ParseYamlBool(content, L"CLIPBOARD_CAPTURE_TEXT")) {
        g_state.clipboardConfig.captureText = *captureText;
    }
    if (const std::optional<bool> captureRichText = ParseYamlBool(content, L"CLIPBOARD_CAPTURE_RICH_TEXT")) {
        g_state.clipboardConfig.captureRichText = *captureRichText;
    }
    if (const std::optional<bool> captureImages = ParseYamlBool(content, L"CLIPBOARD_CAPTURE_IMAGES")) {
        g_state.clipboardConfig.captureImages = *captureImages;
    }
    if (const std::optional<bool> captureFiles = ParseYamlBool(content, L"CLIPBOARD_CAPTURE_FILES")) {
        g_state.clipboardConfig.captureFiles = *captureFiles;
    }
    if (const std::optional<bool> richTextAsPlain = ParseYamlBool(content, L"CLIPBOARD_RICH_TEXT_AS_PLAIN")) {
        g_state.clipboardConfig.richTextAsPlain = *richTextAsPlain;
    }

    // Ignore list: process file names with `*`/`?` wildcards, for the apps that
    // must never reach the history (password managers, banking clients, ...).
    g_state.clipboardConfig.ignoredProcesses.clear();
    for (const std::wstring& rawPattern : ParseYamlStringArray(content, L"CLIPBOARD_HISTORY_IGNORE_PROCESSES")) {
        const std::wstring pattern = Trim(rawPattern);
        if (pattern.empty()) {
            continue;
        }
        // Allow a full path in the config; matching uses the bare file name.
        const std::filesystem::path asPath(pattern);
        const std::wstring fileName = asPath.filename().wstring();
        if (!fileName.empty()) {
            g_state.clipboardConfig.ignoredProcesses.push_back(fileName);
        } else {
            g_state.clipboardConfig.ignoredProcesses.push_back(pattern);
        }
    }

    // Ctrl+E editing. Parsed before the clipboard hotkey because the latter's
    // early returns below would skip it.
    g_state.clipboardConfig.editHotkey = HotkeyConfig {};
    g_state.clipboardConfig.editHotkeyEnabled = ParseManagedHotkeySpec(kDefaultClipboardEditHotkey, &g_state.clipboardConfig.editHotkey);
    if (const std::optional<std::wstring> editSpec = ParseYamlString(content, L"CLIPBOARD_EDIT_HOTKEY")) {
        const std::wstring trimmedEditSpec = Trim(*editSpec);
        const std::wstring lowercaseEditSpec = Lowercase(trimmedEditSpec);
        if (trimmedEditSpec.empty() ||
            trimmedEditSpec == L"0" ||
            lowercaseEditSpec == L"none" ||
            lowercaseEditSpec == L"off" ||
            lowercaseEditSpec == L"disabled") {
            g_state.clipboardConfig.editHotkey = HotkeyConfig {};
            g_state.clipboardConfig.editHotkeyEnabled = false;
        } else {
            HotkeyConfig parsedEdit {};
            if (ParseManagedHotkeySpec(trimmedEditSpec, &parsedEdit)) {
                g_state.clipboardConfig.editHotkey = parsedEdit;
                g_state.clipboardConfig.editHotkeyEnabled = true;
            } else {
                AppendHotkeyDebugLog(L"Ignoring invalid CLIPBOARD_EDIT_HOTKEY: " + trimmedEditSpec);
                g_state.clipboardConfig.editHotkey = HotkeyConfig {};
                g_state.clipboardConfig.editHotkeyEnabled = false;
            }
        }
    }

    const std::optional<std::wstring> hotkeySpec = ParseYamlString(content, L"CLIPBOARD_HOTKEY");
    if (!hotkeySpec) {
        return;
    }

    const std::wstring trimmedSpec = Trim(*hotkeySpec);
    const std::wstring lowercaseSpec = Lowercase(trimmedSpec);
    if (trimmedSpec.empty() ||
        trimmedSpec == L"0" ||
        lowercaseSpec == L"none" ||
        lowercaseSpec == L"off" ||
        lowercaseSpec == L"disabled") {
        DisableClipboardHotkey();
        return;
    }

    HotkeyConfig parsed {};
    if (!ParseManagedHotkeySpec(trimmedSpec, &parsed)) {
        AppendHotkeyDebugLog(L"Ignoring invalid CLIPBOARD_HOTKEY: " + trimmedSpec);
        DisableClipboardHotkey();
        return;
    }
    g_state.clipboardConfig.hotkey = parsed;
}

// File search through Everything. Everything in this function only parses text:
// the DLL is not touched here, so a disabled feature costs nothing at startup.
// ApplyFileSearchConfig() (called after this) does the loading/unloading.
void LoadFileSearchConfig() {
    g_state.fileSearchConfig = FileSearchConfig {};

    HotkeyConfig defaultHotkey {};
    if (ParseManagedHotkeySpec(kDefaultOpenInEverythingHotkey, &defaultHotkey)) {
        g_state.fileSearchConfig.openInEverythingHotkey = defaultHotkey;
        g_state.fileSearchConfig.openInEverythingHotkeyEnabled = true;
    } else {
        g_state.fileSearchConfig.openInEverythingHotkeyEnabled = false;
    }

    const std::wstring content = LoadUtf8TextFile(FindConfigPath(kConfigFileName));
    if (content.empty()) {
        return;
    }

    if (const std::optional<bool> enabled = ParseYamlBool(content, L"FILE_SEARCH_ENABLED")) {
        g_state.fileSearchConfig.enabled = *enabled;
    }
    if (const std::optional<bool> preload = ParseYamlBool(content, L"FILE_SEARCH_PRELOAD")) {
        g_state.fileSearchConfig.preload = *preload;
    }
    if (const std::optional<std::wstring> dllPath = ParseYamlString(content, L"EVERYTHING_DLL")) {
        g_state.fileSearchConfig.dllPath = ExpandEnvironmentVariables(Trim(*dllPath));
    }
    if (const std::optional<int> maxResults = ParseYamlInt(content, L"FILE_SEARCH_MAX_RESULTS")) {
        g_state.fileSearchConfig.maxResults = std::clamp(*maxResults, 1, 1000);
    }
    if (const std::optional<bool> matchPath = ParseYamlBool(content, L"FILE_SEARCH_MATCH_PATH")) {
        g_state.fileSearchConfig.matchPath = *matchPath;
    }
    if (const std::optional<bool> matchCase = ParseYamlBool(content, L"FILE_SEARCH_MATCH_CASE")) {
        g_state.fileSearchConfig.matchCase = *matchCase;
    }
    if (const std::optional<bool> useRegex = ParseYamlBool(content, L"FILE_SEARCH_REGEX")) {
        g_state.fileSearchConfig.useRegex = *useRegex;
    }
    if (const std::optional<std::wstring> suffix = ParseYamlString(content, L"FILE_SEARCH_QUERY_SUFFIX")) {
        g_state.fileSearchConfig.querySuffix = Trim(*suffix);
    }
    if (const std::optional<bool> autoStart = ParseYamlBool(content, L"FILE_AUTOSTART_EVERYTHING")) {
        g_state.fileSearchConfig.autoStartEverything = *autoStart;
    }
    if (const std::optional<std::wstring> reveal = ParseYamlString(content, L"FILE_SEARCH_REVEAL_COMMAND")) {
        const std::wstring trimmed = Trim(*reveal);
        if (!trimmed.empty()) {
            g_state.fileSearchConfig.revealCommand = trimmed;
        }
    }

    if (const std::optional<std::wstring> spec = ParseYamlString(content, L"OPEN_IN_EVERYTHING_HOTKEY")) {
        const std::wstring trimmed = Trim(*spec);
        const std::wstring lowercaseSpec = Lowercase(trimmed);
        if (trimmed.empty() ||
            trimmed == L"0" ||
            lowercaseSpec == L"none" ||
            lowercaseSpec == L"off" ||
            lowercaseSpec == L"disabled") {
            g_state.fileSearchConfig.openInEverythingHotkey = HotkeyConfig {};
            g_state.fileSearchConfig.openInEverythingHotkeyEnabled = false;
        } else {
            HotkeyConfig parsed {};
            if (ParseManagedHotkeySpec(trimmed, &parsed)) {
                g_state.fileSearchConfig.openInEverythingHotkey = parsed;
                g_state.fileSearchConfig.openInEverythingHotkeyEnabled = true;
            } else {
                AppendHotkeyDebugLog(L"Ignoring invalid OPEN_IN_EVERYTHING_HOTKEY: " + trimmed);
                g_state.fileSearchConfig.openInEverythingHotkeyEnabled = false;
            }
        }
    }
}

// Applies the parsed config: the only place that loads or unloads the SDK DLL.
// Called after LoadFileSearchConfig() on startup and on every /reload, so
// FILE_SEARCH_ENABLED: false always ends with the DLL unloaded and the lazy
// property intact.
void ApplyFileSearchConfig() {
    g_state.everythingClient.SetDllPath(g_state.fileSearchConfig.dllPath);

    if (!g_state.fileSearchConfig.enabled) {
        ShutdownFileSearch();
        return;
    }

    // A new DLL path (config change) or a previously failed load must retry.
    g_state.everythingClient.Reload();
    g_state.fileSearchDllFailureLogged = false;

    if (g_state.fileSearchConfig.preload) {
        dorun::EverythingSearchStatus status = dorun::EverythingSearchStatus::Ok;
        if (g_state.everythingClient.Initialize(&status)) {
            std::wstring line = L"File search: DLL loaded (preload) ";
            line += g_state.everythingClient.DllPath();
            AppendHotkeyDebugLog(line);
        } else {
            g_state.fileSearchDllFailureLogged = true;
            AppendHotkeyDebugLog(L"File search: preload failed; the DLL will be retried on the first query.");
        }
    }
}

void ShutdownFileSearch() {
    if (g_state.launcherWindow != nullptr) {
        KillTimer(g_state.launcherWindow, kFileSearchRetryTimerId);
    }
    g_state.everythingClient.Reload();
    ResetFileSearchResults();
    g_state.fileSearchAutoStarted = false;
    g_state.fileSearchRetryCount = 0;
    g_state.fileSearchDllFailureLogged = false;
}

void LoadHistoryConfig() {
    g_state.historyConfig = HistoryConfig {};

    const std::wstring configPath = FindConfigPath(kConfigFileName);
    const std::wstring content = LoadUtf8TextFile(configPath);
    if (content.empty()) {
        return;
    }

    if (const std::optional<UINT> enabled = ParseYamlUInt(content, L"HISTORY_ENABLED")) {
        g_state.historyConfig.enabled = *enabled != 0U;
    }
    if (const std::optional<std::wstring> databasePath = ParseYamlString(content, L"HISTORY_DB_PATH")) {
        g_state.historyConfig.databasePath = *databasePath;
    }
    if (const std::optional<double> rankSumLimit = ParseYamlDouble(content, L"HISTORY_RANK_SUM_LIMIT")) {
        g_state.historyConfig.rankSumLimit = std::max(1.0, *rankSumLimit);
    }
    if (const std::optional<double> decayFactor = ParseYamlDouble(content, L"HISTORY_DECAY_FACTOR")) {
        g_state.historyConfig.decayFactor = std::clamp(*decayFactor, 0.01, 0.999);
    }
    if (const std::optional<double> pruneBelow = ParseYamlDouble(content, L"HISTORY_PRUNE_BELOW")) {
        g_state.historyConfig.pruneBelow = std::max(0.0, *pruneBelow);
    }
    if (const std::optional<int> maxRows = ParseYamlInt(content, L"HISTORY_MAX_ROWS")) {
        g_state.historyConfig.maxRows = std::max(1, *maxRows);
    }
    if (const std::optional<UINT> recencyEnabled = ParseYamlUInt(content, L"HISTORY_RECENCY_ENABLED")) {
        g_state.historyConfig.recencyEnabled = *recencyEnabled != 0U;
    }
    if (const std::optional<UINT> fuzzyEnabled = ParseYamlUInt(content, L"HISTORY_FUZZY_ENABLED")) {
        g_state.historyConfig.fuzzyEnabled = *fuzzyEnabled != 0U;
    }
}

void LoadLauncherAppearanceConfig() {
    g_state.launcherAppearance = LauncherAppearanceConfig {};

    const std::wstring configPath = FindConfigPath(kConfigFileName);
    const std::wstring content = LoadUtf8TextFile(configPath);
    if (content.empty()) {
        return;
    }

    if (const std::optional<int> cornerRadius = ParseYamlInt(content, L"LAUNCHER_CORNER_RADIUS")) {
        g_state.launcherAppearance.cornerRadius = std::clamp(*cornerRadius, 0, 96);
    }
    if (const std::optional<int> opacity = ParseYamlInt(content, L"LAUNCHER_OPACITY")) {
        g_state.launcherAppearance.opacity = std::clamp(*opacity, 32, 255);
    }
    if (const std::optional<int> visibleItemCount = ParseYamlInt(content, L"LAUNCHER_VISIBLE_ITEM_COUNT")) {
        g_state.launcherAppearance.visibleItemCount = std::clamp(*visibleItemCount, 1, 20);
    }
    if (const std::optional<std::wstring> searchFontFamily = ParseYamlString(content, L"LAUNCHER_SEARCH_FONT_FAMILY")) {
        g_state.launcherAppearance.searchFontFamily = Trim(*searchFontFamily);
    }
    if (const std::optional<std::wstring> resultFontFamily = ParseYamlString(content, L"LAUNCHER_RESULT_FONT_FAMILY")) {
        g_state.launcherAppearance.resultFontFamily = Trim(*resultFontFamily);
    }
    if (const std::optional<int> searchFontPointSize = ParseYamlInt(content, L"LAUNCHER_SEARCH_FONT_SIZE")) {
        g_state.launcherAppearance.searchFontPointSize = std::clamp(*searchFontPointSize, 0, 72);
    }
    if (const std::optional<int> resultFontPointSize = ParseYamlInt(content, L"LAUNCHER_RESULT_FONT_SIZE")) {
        g_state.launcherAppearance.resultFontPointSize = std::clamp(*resultFontPointSize, 0, 72);
    }
    if (const std::optional<COLORREF> backgroundColor = ParseYamlColor(content, L"LAUNCHER_BG_COLOR")) {
        g_state.launcherAppearance.backgroundColor = *backgroundColor;
    }
    if (const std::optional<COLORREF> borderColor = ParseYamlColor(content, L"LAUNCHER_BORDER_COLOR")) {
        g_state.launcherAppearance.borderColor = *borderColor;
    }
    if (const std::optional<COLORREF> textColor = ParseYamlColor(content, L"LAUNCHER_TEXT_COLOR")) {
        g_state.launcherAppearance.textColor = *textColor;
    }
    if (const std::optional<COLORREF> subtleTextColor = ParseYamlColor(content, L"LAUNCHER_SUBTLE_TEXT_COLOR")) {
        g_state.launcherAppearance.subtleTextColor = *subtleTextColor;
    }
    if (const std::optional<COLORREF> accentColor = ParseYamlColor(content, L"LAUNCHER_ACCENT_COLOR")) {
        g_state.launcherAppearance.accentColor = *accentColor;
    }
    if (const std::optional<COLORREF> searchBackgroundColor = ParseYamlColor(content, L"LAUNCHER_SEARCH_BG_COLOR")) {
        g_state.launcherAppearance.searchBackgroundColor = *searchBackgroundColor;
    }
    UpdateLauncherBrushes();
}

// Locate scoopx on PATH. The cache import needs a command to call, and a bare
// name is only useful if cmd.exe can resolve it.
std::wstring FindScoopxOnPath() {
    const wchar_t* candidates[] = { L"scoopx", L"scoopx.bat", L"scoopx.cmd", L"scoopx.exe" };
    std::array<wchar_t, 32768> buffer {};
    for (const wchar_t* name : candidates) {
        buffer.fill(L'\0');
        const DWORD length = SearchPathW(
            nullptr,
            name,
            nullptr,
            static_cast<DWORD>(buffer.size()),
            buffer.data(),
            nullptr);
        if (length == 0 || length >= buffer.size()) {
            continue;
        }
        std::error_code error;
        const std::wstring found(buffer.data(), length);
        if (std::filesystem::is_regular_file(found, error) && !error) {
            return found;
        }
    }
    return L"";
}

// SCOOPX in DoRun.yaml: import what scoopx has cached so the launcher also
// searches software that was run once but never installed.
//
// SCOOPX:
//   BIN: 'scoopx'                 # or a full path to scoopx.bat
//   DATA_DIR: ''                  # optional --data-dir
//   ENABLED: 1
//   REFRESH_MINUTES: 10
//   LAUNCH_MODE: 'direct'         # or 'scoopx'
//   SHOW_WINDOW: 1
//   SHOW_DESCRIPTION: 1
//
// Without a SCOOPX block the feature turns itself on when both scoopx and its
// cache are present, so a machine that already uses scoopx needs no config.
void ConfigureScoopxSupport(const std::wstring& configPath, const std::wstring& content) {
    g_state.scoopxConfig = ScoopxConfig {};

    const std::optional<std::wstring> block = ExtractYamlChildBlock(content, L"SCOOPX");
    if (!block) {
        // Nothing configured: adopt the cache only when it exists and there is a
        // scoopx to ask. No block and no cache means the feature stays inert.
        const std::wstring cacheDirectory = GetScoopxCacheDirectory();
        if (cacheDirectory.empty()) {
            return;
        }
        const std::wstring detectedBin = FindScoopxOnPath();
        if (detectedBin.empty()) {
            AppendHotkeyDebugLog(L"scoopx: cache found at " + cacheDirectory + L" but scoopx is not on PATH");
            return;
        }
        g_state.scoopxConfig.enabled = true;
        g_state.scoopxConfig.bin = detectedBin;
        AppendHotkeyDebugLog(L"scoopx: using " + detectedBin + L" for " + cacheDirectory);
        return;
    }

    const std::unordered_map<std::wstring, std::wstring> settings = ParseYamlRootScalarMap(*block);
    auto getSetting = [&](std::wstring_view key) -> std::wstring {
        const auto it = settings.find(Uppercase(Trim(key)));
        return it == settings.end() ? std::wstring() : it->second;
    };

    // A SCOOPX block that exists is on, unless ENABLED says otherwise: an empty
    // block (`SCOOPX:` alone) means "use the defaults".
    g_state.scoopxConfig.enabled = true;
    if (const std::wstring enabledSetting = Lowercase(Trim(getSetting(L"ENABLED"))); !enabledSetting.empty()) {
        g_state.scoopxConfig.enabled = !(enabledSetting == L"0" || enabledSetting == L"false");
    }

    const std::wstring configuredBin = Trim(ExpandEnvironmentVariables(ExpandCommandVariables(getSetting(L"BIN"))));
    if (!configuredBin.empty()) {
        // A bare name goes through PATH; anything with a path separator or an
        // .bat suffix is resolved against DoRun.yaml so a relative path works.
        const bool looksLikePath = configuredBin.find_first_of(L"\\/") != std::wstring::npos ||
            Lowercase(configuredBin).ends_with(L".bat") ||
            Lowercase(configuredBin).ends_with(L".cmd") ||
            Lowercase(configuredBin).ends_with(L".exe");
        g_state.scoopxConfig.bin = looksLikePath ? ResolveConfiguredPath(configuredBin, configPath) : configuredBin;
    }

    const std::wstring configuredDataDirectory =
        Trim(ExpandEnvironmentVariables(ExpandCommandVariables(getSetting(L"DATA_DIR"))));
    if (!configuredDataDirectory.empty()) {
        g_state.scoopxConfig.dataDirectory = ResolveConfiguredPath(configuredDataDirectory, configPath);
    }

    if (const std::wstring refresh = Trim(getSetting(L"REFRESH_MINUTES")); !refresh.empty()) {
        g_state.scoopxConfig.refreshMinutes = std::clamp(_wtoi(refresh.c_str()), 0, 1440);
    }

    if (const std::wstring mode = Lowercase(Trim(getSetting(L"LAUNCH_MODE"))); !mode.empty()) {
        g_state.scoopxConfig.launchMode = mode == L"scoopx" ? L"scoopx" : L"direct";
    }

    if (const std::wstring showWindow = Trim(getSetting(L"SHOW_WINDOW")); !showWindow.empty()) {
        g_state.scoopxConfig.showCommand = _wtoi(showWindow.c_str());
    }

    if (const std::wstring showDescription = Lowercase(Trim(getSetting(L"SHOW_DESCRIPTION"))); !showDescription.empty()) {
        g_state.scoopxConfig.showDescription = !(showDescription == L"0" || showDescription == L"false");
    }
}

void LoadCommandVariables() {
    g_state.editorConfig = EditorConfig {};
    g_state.viewerConfig = ViewerConfig {};
    g_state.aliasSupport = AliasSupportConfig {};
    g_state.commandVariables.clear();

    const std::wstring configPath = FindConfigPath(kConfigFileName);
    const std::wstring content = LoadUtf8TextFile(configPath);
    if (content.empty()) {
        // No DoRun.yaml at all: still pick up a scoopx cache when both sides are
        // present, so the feature works without a config file.
        ConfigureScoopxSupport(configPath, content);
        return;
    }

    g_state.commandVariables = ParseYamlRootScalarMap(content);
    for (auto& [key, value] : ParseYamlScalarMapBlock(content, L"VARS")) {
        g_state.commandVariables.insert_or_assign(std::move(key), std::move(value));
    }
    ConfigureAliasSupport(configPath, content);
    ConfigureScoopxSupport(configPath, content);
    if (const auto it = g_state.commandVariables.find(L"EDITOR"); it != g_state.commandVariables.end()) {
        g_state.editorConfig.commandLine = Trim(ExpandCommandVariables(it->second));
    }
    if (const auto it = g_state.commandVariables.find(L"VIEWER"); it != g_state.commandVariables.end()) {
        g_state.viewerConfig.commandLine = Trim(ExpandCommandVariables(it->second));
    }
}

bool IsModifierDown(UINT genericVk, UINT leftVk, UINT rightVk) {
    return (GetAsyncKeyState(static_cast<int>(genericVk)) & 0x8000) != 0 ||
        (GetAsyncKeyState(static_cast<int>(leftVk)) & 0x8000) != 0 ||
        (GetAsyncKeyState(static_cast<int>(rightVk)) & 0x8000) != 0;
}

bool IsWindowsKeyDown() {
    return (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 || (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
}

bool AreHotkeyModifiersPressed(UINT modifiers, bool winDown) {
    const bool ctrlDown = IsModifierDown(VK_CONTROL, VK_LCONTROL, VK_RCONTROL);
    const bool altDown = IsModifierDown(VK_MENU, VK_LMENU, VK_RMENU);
    const bool shiftDown = IsModifierDown(VK_SHIFT, VK_LSHIFT, VK_RSHIFT);

    return ctrlDown == ((modifiers & MOD_CONTROL) != 0U) &&
        altDown == ((modifiers & MOD_ALT) != 0U) &&
        shiftDown == ((modifiers & MOD_SHIFT) != 0U) &&
        winDown == ((modifiers & MOD_WIN) != 0U);
}

bool AreHotkeyModifiersPressed(UINT modifiers) {
    return AreHotkeyModifiersPressed(modifiers, IsWindowsKeyDown());
}

// Unlike AreHotkeyModifiersPressed this ignores extra modifiers. The clipboard
// popup needs that: the hotkey modifier has to stay down, and pressing Shift on
// top of it (move selection up) must not look like a release.
bool AreHotkeyRequiredModifiersHeld(UINT modifiers) {
    if ((modifiers & MOD_CONTROL) != 0U && !IsModifierDown(VK_CONTROL, VK_LCONTROL, VK_RCONTROL)) {
        return false;
    }
    if ((modifiers & MOD_ALT) != 0U && !IsModifierDown(VK_MENU, VK_LMENU, VK_RMENU)) {
        return false;
    }
    if ((modifiers & MOD_SHIFT) != 0U && !IsModifierDown(VK_SHIFT, VK_LSHIFT, VK_RSHIFT)) {
        return false;
    }
    if ((modifiers & MOD_WIN) != 0U && !IsWindowsKeyDown()) {
        return false;
    }
    return true;
}

bool IsKeyboardModifierKey(DWORD vkCode) {
    return vkCode == VK_LCONTROL || vkCode == VK_RCONTROL ||
        vkCode == VK_LMENU || vkCode == VK_RMENU ||
        vkCode == VK_LSHIFT || vkCode == VK_RSHIFT;
}

bool AnyHotkeysUseWindowsKey() {
    if ((g_state.hotkey.modifiers & MOD_WIN) != 0U) {
        return true;
    }
    if (g_state.clipboardConfig.enabled && (g_state.clipboardConfig.hotkey.modifiers & MOD_WIN) != 0U) {
        return true;
    }
    return std::any_of(g_state.managedHotkeys.begin(), g_state.managedHotkeys.end(), [](const ManagedHotkey& hotkey) {
        return (hotkey.hotkey.modifiers & MOD_WIN) != 0U;
    });
}

bool IsWindowsHotkeyCandidate(DWORD vkCode) {
    if ((g_state.hotkey.modifiers & MOD_WIN) != 0U && g_state.hotkey.vk == vkCode) {
        return true;
    }
    if (g_state.clipboardConfig.enabled &&
        (g_state.clipboardConfig.hotkey.modifiers & MOD_WIN) != 0U &&
        g_state.clipboardConfig.hotkey.vk == vkCode) {
        return true;
    }
    return std::any_of(g_state.managedHotkeys.begin(), g_state.managedHotkeys.end(), [vkCode](const ManagedHotkey& hotkey) {
        return (hotkey.hotkey.modifiers & MOD_WIN) != 0U && hotkey.hotkey.vk == vkCode;
    });
}

bool AnyHotkeysUseKeyboardHook() {
    // RegisterHotKey delivers WM_HOTKEY but does not consume the Windows-key
    // input.  A low-level hook is therefore also required for registered
    // Win+key hotkeys, otherwise releasing Win can open the Start menu.
    if (g_state.launcherHotkeyBackend == HotkeyBackend::KeyboardHook ||
        g_state.clipboardHotkeyBackend == HotkeyBackend::KeyboardHook ||
        g_state.clipboardUpHotkeyBackend == HotkeyBackend::KeyboardHook ||
        AnyHotkeysUseWindowsKey()) {
        return true;
    }
    return std::any_of(g_state.managedHotkeys.begin(), g_state.managedHotkeys.end(), [](const ManagedHotkey& hotkey) {
        return hotkey.backend == HotkeyBackend::KeyboardHook;
    });
}

void RegisterLauncherHotkey() {
    UnregisterHotKey(g_state.hostWindow, ID_HOTKEY_LAUNCH);
    g_state.launcherHotkeyBackend = HotkeyBackend::RegisterHotKey;
    g_state.launcherHotkeyArmed = false;
    if ((g_state.hotkey.modifiers & MOD_WIN) != 0U) {
        // The Win key must be swallowed before Explorer sees its key-down
        // event. RegisterHotKey cannot provide that guarantee, so use the
        // low-level hook and post WM_HOTKEY ourselves for Win+key bindings.
        g_state.launcherHotkeyBackend = HotkeyBackend::KeyboardHook;
        AppendHotkeyDebugLog(L"Launcher Win hotkey uses keyboard hook: " + FormatHotkeyConfig(g_state.hotkey));
    } else if (RegisterHotKey(g_state.hostWindow, ID_HOTKEY_LAUNCH, g_state.hotkey.modifiers, g_state.hotkey.vk) == FALSE) {
        g_state.launcherHotkeyBackend = HotkeyBackend::KeyboardHook;
        AppendHotkeyDebugLog(L"Launcher hotkey fell back to keyboard hook: " + FormatHotkeyConfig(g_state.hotkey));
    } else {
        AppendHotkeyDebugLog(L"Launcher hotkey registered via RegisterHotKey: " + FormatHotkeyConfig(g_state.hotkey));
    }
}

void UnregisterManagedHotkeys() {
    if (g_state.hostWindow == nullptr) {
        return;
    }

    for (const ManagedHotkey& hotkey : g_state.managedHotkeys) {
        if (hotkey.id != 0U) {
            UnregisterHotKey(g_state.hostWindow, hotkey.id);
        }
    }
}

void RegisterManagedHotkeys() {
    UnregisterManagedHotkeys();
    if (g_state.hostWindow == nullptr) {
        return;
    }

    for (size_t index = 0; index < g_state.managedHotkeys.size(); ++index) {
        ManagedHotkey& hotkey = g_state.managedHotkeys[index];
        hotkey.id = ID_HOTKEY_COMMAND_BASE + static_cast<UINT>(index);
        hotkey.backend = HotkeyBackend::RegisterHotKey;
        hotkey.armed = false;
        if ((hotkey.hotkey.modifiers & MOD_WIN) != 0U) {
            // See RegisterLauncherHotkey: RegisterHotKey does not reliably
            // prevent Explorer from handling the Windows key itself.
            hotkey.backend = HotkeyBackend::KeyboardHook;
            AppendHotkeyDebugLog(L"Managed Win hotkey uses keyboard hook: " + hotkey.spec + L" -> " + hotkey.item.commandLine);
        } else if (RegisterHotKey(g_state.hostWindow, hotkey.id, hotkey.hotkey.modifiers, hotkey.hotkey.vk) == FALSE) {
            hotkey.backend = HotkeyBackend::KeyboardHook;
            AppendHotkeyDebugLog(L"Managed hotkey fell back to keyboard hook: " + hotkey.spec + L" -> " + hotkey.item.commandLine);
        } else {
            AppendHotkeyDebugLog(L"Managed hotkey registered via RegisterHotKey: " + hotkey.spec + L" -> " + hotkey.item.commandLine);
        }
    }
}

void UninstallKeyboardHook() {
    if (g_state.keyboardHook != nullptr) {
        UnhookWindowsHookEx(g_state.keyboardHook);
        g_state.keyboardHook = nullptr;
    }
    g_state.launcherHotkeyArmed = false;
    g_state.clipboardHotkeyArmed = false;
    g_state.clipboardUpHotkeyArmed = false;
    g_state.suppressHookWinKeyUp = false;
    g_state.pendingHookWinKey = 0;
    for (ManagedHotkey& hotkey : g_state.managedHotkeys) {
        hotkey.armed = false;
    }
}

void AddKeyboardHookRegistrationFailures(DWORD errorCode) {
    if (g_state.launcherHotkeyBackend == HotkeyBackend::KeyboardHook) {
        AddHotkeyRegistrationFailure(L"Launcher hotkey", FormatHotkeyConfig(g_state.hotkey), errorCode);
    }
    if (g_state.clipboardConfig.enabled &&
        (g_state.clipboardHotkeyBackend == HotkeyBackend::KeyboardHook ||
         g_state.clipboardUpHotkeyBackend == HotkeyBackend::KeyboardHook)) {
        AddHotkeyRegistrationFailure(L"Clipboard hotkey", FormatHotkeyConfig(g_state.clipboardConfig.hotkey), errorCode);
    }
    for (const ManagedHotkey& hotkey : g_state.managedHotkeys) {
        if (hotkey.backend == HotkeyBackend::KeyboardHook) {
            AddHotkeyRegistrationFailure(L"Managed hotkey", hotkey.spec, errorCode);
        }
    }
}

MonitoredConfigFile BuildMonitoredConfigFile(const wchar_t* fileName) {
    MonitoredConfigFile file {};
    file.fileName = fileName;
    file.path = FindConfigPath(fileName);

    std::error_code error;
    file.exists = std::filesystem::exists(file.path, error);
    if (!error && file.exists) {
        file.lastWriteTime = std::filesystem::last_write_time(file.path, error);
        if (error) {
            file.exists = false;
            file.lastWriteTime = {};
        }
    }
    return file;
}

void RefreshMonitoredConfigFiles() {
    g_state.monitoredConfigFiles[0] = BuildMonitoredConfigFile(kConfigFileName);
    g_state.monitoredConfigFiles[1] = BuildMonitoredConfigFile(kCommandFileName);
}

bool DidMonitoredConfigFilesChange() {
    for (MonitoredConfigFile& monitored : g_state.monitoredConfigFiles) {
        MonitoredConfigFile current = BuildMonitoredConfigFile(monitored.fileName);
        const bool changed =
            current.path != monitored.path ||
            current.exists != monitored.exists ||
            (current.exists && monitored.exists && current.lastWriteTime != monitored.lastWriteTime);
        if (changed) {
            monitored = std::move(current);
            return true;
        }
    }
    return false;
}

void InjectWindowsKeyEvent(DWORD vkCode, DWORD flags) {
    INPUT input {};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = static_cast<WORD>(vkCode);
    input.ki.dwFlags = flags;
    input.ki.dwExtraInfo = kInjectedHotkeyExtraInfo;
    SendInput(1, &input, sizeof(input));
}

void InjectWindowsKeyDown(DWORD vkCode) {
    InjectWindowsKeyEvent(vkCode, 0);
}

void InjectWindowsKeyUp(DWORD vkCode) {
    InjectWindowsKeyEvent(vkCode, KEYEVENTF_KEYUP);
}

bool HandleHookHotkeyKeyRelease(DWORD vkCode) {
    if (g_state.launcherHotkeyBackend == HotkeyBackend::KeyboardHook &&
        g_state.launcherHotkeyArmed &&
        vkCode == g_state.hotkey.vk) {
        g_state.launcherHotkeyArmed = false;
    }

    if (g_state.clipboardHotkeyBackend == HotkeyBackend::KeyboardHook &&
        g_state.clipboardHotkeyArmed &&
        vkCode == g_state.clipboardConfig.hotkey.vk) {
        g_state.clipboardHotkeyArmed = false;
    }
    if (g_state.clipboardHotkeyBackend == HotkeyBackend::KeyboardHook &&
        g_state.clipboardUpHotkeyArmed &&
        vkCode == g_state.clipboardConfig.hotkey.vk) {
        g_state.clipboardUpHotkeyArmed = false;
    }

    for (ManagedHotkey& hotkey : g_state.managedHotkeys) {
        if (hotkey.backend == HotkeyBackend::KeyboardHook &&
            hotkey.armed &&
            vkCode == hotkey.hotkey.vk) {
            hotkey.armed = false;
        }
    }

    if (vkCode != VK_LWIN && vkCode != VK_RWIN) {
        return false;
    }

    if (g_state.pendingHookWinKey == 0) {
        return false;
    }

    const bool matchedHotkey = g_state.suppressHookWinKeyUp;
    const DWORD pendingWinKey = g_state.pendingHookWinKey;
    g_state.pendingHookWinKey = 0;
    g_state.suppressHookWinKeyUp = false;
    if (!matchedHotkey) {
        // The physical Win key-down was held back while we waited to see if
        // this was one of DoRun's Win+key combinations. Replay a complete
        // press for a plain Win key so normal Start-menu behavior is kept.
        InjectWindowsKeyDown(pendingWinKey);
        InjectWindowsKeyUp(pendingWinKey);
    }
    // For a matched hotkey, no Win key-down was delivered to Explorer, so do
    // not inject a key-up: doing so can itself open the Start menu.
    return true;
}

bool HandleHookHotkeyKeyDown(DWORD vkCode, bool winDown) {
    bool suppress = false;
    const bool launcherHotkeyMatches =
        vkCode == g_state.hotkey.vk && AreHotkeyModifiersPressed(g_state.hotkey.modifiers, winDown);

    if (g_state.launcherHotkeyBackend == HotkeyBackend::KeyboardHook &&
        launcherHotkeyMatches) {
        suppress = true;
        if (!g_state.launcherHotkeyArmed) {
            g_state.launcherHotkeyArmed = true;
            AppendHotkeyDebugLog(L"Keyboard hook matched launcher hotkey: " + FormatHotkeyConfig(g_state.hotkey));
            PostMessageW(g_state.hostWindow, WM_HOTKEY, ID_HOTKEY_LAUNCH, 0);
        }
        if ((g_state.hotkey.modifiers & MOD_WIN) != 0U) {
            g_state.suppressHookWinKeyUp = true;
        }
    }

    if (g_state.clipboardHotkeyBackend == HotkeyBackend::KeyboardHook &&
        g_state.clipboardConfig.enabled &&
        g_state.clipboardConfig.hotkey.vk != 0U &&
        vkCode == g_state.clipboardConfig.hotkey.vk &&
        AreHotkeyModifiersPressed(g_state.clipboardConfig.hotkey.modifiers, winDown)) {
        suppress = true;
        if (!g_state.clipboardHotkeyArmed) {
            g_state.clipboardHotkeyArmed = true;
            AppendHotkeyDebugLog(L"Keyboard hook matched clipboard hotkey: " + FormatHotkeyConfig(g_state.clipboardConfig.hotkey));
            PostMessageW(g_state.hostWindow, WM_HOTKEY, ID_HOTKEY_CLIPBOARD, 0);
        }
        if ((g_state.clipboardConfig.hotkey.modifiers & MOD_WIN) != 0U) {
            g_state.suppressHookWinKeyUp = true;
        }
    } else if (g_state.clipboardHotkeyBackend == HotkeyBackend::KeyboardHook &&
        g_state.clipboardUpHotkeyRegistered &&
        g_state.clipboardConfig.enabled &&
        vkCode == g_state.clipboardConfig.hotkey.vk &&
        AreHotkeyModifiersPressed(MakeClipboardUpHotkey().modifiers, winDown)) {
        // Same key with Shift on top walks the selection upwards.
        suppress = true;
        if (!g_state.clipboardUpHotkeyArmed) {
            g_state.clipboardUpHotkeyArmed = true;
            AppendHotkeyDebugLog(L"Keyboard hook matched clipboard hotkey (Shift): " + FormatHotkeyConfig(MakeClipboardUpHotkey()));
            PostMessageW(g_state.hostWindow, WM_HOTKEY, ID_HOTKEY_CLIPBOARD_UP, 0);
        }
        if ((g_state.clipboardConfig.hotkey.modifiers & MOD_WIN) != 0U) {
            g_state.suppressHookWinKeyUp = true;
        }
    }

    for (ManagedHotkey& hotkey : g_state.managedHotkeys) {
        if (hotkey.backend != HotkeyBackend::KeyboardHook || vkCode != hotkey.hotkey.vk) {
            continue;
        }
        if (!AreHotkeyModifiersPressed(hotkey.hotkey.modifiers, winDown)) {
            continue;
        }

        suppress = true;
        if (!hotkey.armed) {
            hotkey.armed = true;
            AppendHotkeyDebugLog(L"Keyboard hook matched managed hotkey: " + hotkey.spec + L" -> " + hotkey.item.commandLine);
            PostMessageW(g_state.hostWindow, WM_HOTKEY, hotkey.id, 0);
        }
        if ((hotkey.hotkey.modifiers & MOD_WIN) != 0U) {
            g_state.suppressHookWinKeyUp = true;
        }
    }

    return suppress;
}

LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code < 0 || lParam == 0) {
        return CallNextHookEx(g_state.keyboardHook, code, wParam, lParam);
    }

    const KBDLLHOOKSTRUCT* hookData = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
    if (hookData->dwExtraInfo == kInjectedHotkeyExtraInfo) {
        return CallNextHookEx(g_state.keyboardHook, code, wParam, lParam);
    }
    const DWORD vkCode = hookData->vkCode;

    bool suppress = false;
    if (wParam == WM_KEYUP || wParam == WM_SYSKEYUP) {
        suppress = HandleHookHotkeyKeyRelease(vkCode);
    } else if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
        if ((vkCode == VK_LWIN || vkCode == VK_RWIN) &&
            g_state.pendingHookWinKey == 0 && AnyHotkeysUseWindowsKey()) {
            // Do not let Explorer see Win-down until we know whether the next
            // key completes one of DoRun's Win hotkeys. This is the important
            // difference from merely replacing Win-key-up: Explorer can open
            // Start from the original Win-down/up pair itself.
            g_state.pendingHookWinKey = vkCode;
            return 1;
        }
        if (vkCode == VK_LWIN || vkCode == VK_RWIN) {
            // Ignore auto-repeat or an overlapping second Windows key while
            // the first one is being resolved.
            return 1;
        }
        if (g_state.pendingHookWinKey != 0 && g_state.suppressHookWinKeyUp) {
            // A matched Win hotkey owns the whole chord until Win is released.
            // Do not replay Win-down if another key is pressed meanwhile.
            return 1;
        }

        const bool winDown = g_state.pendingHookWinKey != 0 || IsWindowsKeyDown();
        suppress = HandleHookHotkeyKeyDown(vkCode, winDown);
        if (g_state.pendingHookWinKey != 0 && !suppress && !IsKeyboardModifierKey(vkCode)) {
            if (IsWindowsHotkeyCandidate(vkCode)) {
                // The key belongs to a configured Win hotkey, but an extra
                // modifier may have made the exact combination invalid. It
                // must still not leak a Win press to Explorer.
                g_state.suppressHookWinKeyUp = true;
                suppress = true;
            } else {
                const DWORD pendingWinKey = g_state.pendingHookWinKey;
                g_state.pendingHookWinKey = 0;
                InjectWindowsKeyDown(pendingWinKey);
            }
        }
    }

    if (suppress) {
        return 1;
    }
    return CallNextHookEx(g_state.keyboardHook, code, wParam, lParam);
}

void ConfigureKeyboardHook() {
    UninstallKeyboardHook();
    if (!AnyHotkeysUseKeyboardHook()) {
        AppendHotkeyDebugLog(L"Keyboard hook not needed.");
        return;
    }

    g_state.keyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, g_state.instance, 0);
    if (g_state.keyboardHook == nullptr) {
        AddKeyboardHookRegistrationFailures(GetLastError());
        AppendHotkeyDebugLog(L"Failed to install keyboard hook.");
    } else {
        AppendHotkeyDebugLog(L"Installed low-level keyboard hook.");
    }
}

std::wstring NormalizeExtension(std::wstring value) {
    value = Lowercase(Trim(value));
    if (!value.empty() && value.front() != L'.') {
        value.insert(value.begin(), L'.');
    }
    return value;
}

std::unordered_set<std::wstring> LoadExecutableExtensionsFromPathExt() {
    std::unordered_set<std::wstring> extensions;
    std::array<wchar_t, 32767> buffer {};
    const DWORD length = GetEnvironmentVariableW(L"PATHEXT", buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length > 0 && length < buffer.size()) {
        std::wstringstream stream(buffer.data());
        std::wstring token;
        while (std::getline(stream, token, L';')) {
            token = NormalizeExtension(token);
            if (!token.empty()) {
                extensions.insert(token);
            }
        }
    }
    return extensions;
}

std::unordered_set<std::wstring> BuildExecutableExtensions(bool includePathExt, const std::vector<std::wstring>& configuredExtensions) {
    std::unordered_set<std::wstring> extensions = includePathExt
        ? LoadExecutableExtensionsFromPathExt()
        : std::unordered_set<std::wstring> {};

    for (std::wstring extension : configuredExtensions) {
        extension = NormalizeExtension(std::move(extension));
        if (!extension.empty()) {
            extensions.insert(extension);
        }
    }
    return extensions;
}

std::unordered_set<std::wstring> LoadExecutableExtensions(const std::wstring& content) {
    // No implicit extension list: what DoRun indexes is exactly what
    // INDEX_EXTENSIONS names, plus PATHEXT when INDEX_INCLUDE_PATHEXT is
    // explicitly turned on. The old `.exe`/`.lnk` fallback meant a config that
    // forgot the key silently indexed one set of files and not another; now an
    // empty list indexes nothing and is reported as such.
    bool includePathExt = false;
    if (!content.empty()) {
        if (const std::optional<bool> configured = ParseYamlBool(content, L"INDEX_INCLUDE_PATHEXT")) {
            includePathExt = *configured;
        }
    }

    const std::vector<std::wstring> configuredExtensions = content.empty()
        ? std::vector<std::wstring> {}
        : ParseYamlStringArray(content, L"INDEX_EXTENSIONS");

    return BuildExecutableExtensions(includePathExt, configuredExtensions);
}

void EnsureDefaultDirectories() {
    if (!g_state.scanDirectories.empty()) {
        return;
    }
    g_state.scanDirectories = {
        { L"C:\\Windows\\System32" },
        { L"C:\\Program Files" },
        { L"C:\\Program Files (x86)" },
    };
}

// Kept next to the parser that clamps it: deep enough for any real tree, small
// enough that a typo (INDEX_MAX_DEPTH: 999999999) cannot turn into a hang.
constexpr int kMaxScanDepth = 255;

void LoadScanDirectories(const std::wstring& content) {
    g_state.scanDirectories.clear();
    g_state.unresolvedScanDirectories.clear();
    g_state.scanDirectoriesWithoutExtensions.clear();
    const std::unordered_set<std::wstring> globalExtensions = LoadExecutableExtensions(content);
    bool globalRecursive = true;
    if (!content.empty()) {
        if (const std::optional<bool> configured = ParseYamlBool(content, L"INDEX_RECURSIVE")) {
            globalRecursive = *configured;
        }
    }
    int globalMaxDepth = -1;
    if (!content.empty()) {
        if (const std::optional<int> configured = ParseYamlInt(content, L"INDEX_MAX_DEPTH")) {
            globalMaxDepth = std::clamp(*configured, -1, kMaxScanDepth);
        }
    }

    auto applyDefaults = [&](ScanDirectoryConfig& config) {
        config.extensions = globalExtensions;
        config.recursive = globalRecursive;
        config.maxDepth = globalMaxDepth;
    };

    if (content.empty()) {
        EnsureDefaultDirectories();
        for (ScanDirectoryConfig& directory : g_state.scanDirectories) {
            applyDefaults(directory);
        }
    } else {
        // DIR entries are configured paths like any other: `%APPDATA%` and
        // `${VARS}` have to expand, or a literal `%APPDATA%\...\Start Menu\` is
        // never a directory and the whole block is skipped without a word. A
        // relative PATH resolves against the config file, matching ALIASES.FILE.
        const std::wstring configPath = FindConfigPath(kConfigFileName);
        for (const std::wstring& block : ParseYamlSequenceMapBlocks(content, L"DIR")) {
            const std::optional<std::wstring> path = ParseYamlString(block, L"PATH");
            if (!path || path->empty()) {
                continue;
            }

            ScanDirectoryConfig directory {};
            directory.path = ResolveConfiguredPath(*path, configPath);
            if (directory.path.empty()) {
                directory.path = Trim(*path);
            }
            applyDefaults(directory);
            if (const std::optional<bool> recursive = ParseYamlBool(block, L"INDEX_RECURSIVE")) {
                directory.recursive = *recursive;
            }
            if (const std::optional<int> maxDepth = ParseYamlInt(block, L"INDEX_MAX_DEPTH")) {
                directory.maxDepth = std::clamp(*maxDepth, -1, kMaxScanDepth);
            }
            // A DIR block that names its own extensions replaces the global list
            // instead of extending it: this is the only way to give one folder
            // (e.g. a Start Menu tree) a different set than the defaults, and it
            // keeps "what is indexed here" readable in one place. PATHEXT is only
            // added when the block asks for it.
            const std::vector<std::wstring> directoryExtensions = ParseYamlStringArray(block, L"INDEX_EXTENSIONS");
            const std::optional<bool> includePathExt = ParseYamlBool(block, L"INDEX_INCLUDE_PATHEXT");
            if (includePathExt || !directoryExtensions.empty()) {
                directory.extensions = BuildExecutableExtensions(includePathExt.value_or(false), directoryExtensions);
            }
            for (const std::wstring& excludedDirectory : ParseYamlStringArray(block, L"INDEX_EXCLUDE_DIRS")) {
                const std::wstring expandedExcludedDirectory =
                    ExpandEnvironmentVariables(ExpandCommandVariables(excludedDirectory));
                std::wstring normalizedExcludedDirectory = ResolveExcludedDirectoryPath(directory.path, expandedExcludedDirectory);
                if (!normalizedExcludedDirectory.empty()) {
                    directory.excludedDirectories.push_back(std::move(normalizedExcludedDirectory));
                }
            }
            // Remember directories that are missing so the scan can report them once.
            // Skipping them silently is what made a broken PATH look like "the
            // launcher stopped indexing the Start Menu".
            std::error_code pathError;
            if (!std::filesystem::is_directory(directory.path, pathError) || pathError) {
                g_state.unresolvedScanDirectories.push_back(directory.path);
            }
            g_state.scanDirectories.push_back(std::move(directory));
        }

        if (g_state.scanDirectories.empty()) {
            // A config that names no DIR still indexes the default places; their
            // extensions, recursion and depth come from the global keys.
            EnsureDefaultDirectories();
            for (ScanDirectoryConfig& directory : g_state.scanDirectories) {
                applyDefaults(directory);
            }
        }
    }

    for (const ScanDirectoryConfig& directory : g_state.scanDirectories) {
        if (directory.extensions.empty()) {
            g_state.scanDirectoriesWithoutExtensions.push_back(directory.path);
        }
    }

    // Two ways a DIR can end up indexing nothing, both of which used to look
    // like "the launcher stopped indexing": a PATH that is not a directory, and
    // an empty extension list (INDEX_EXTENSIONS has no default any more). Report
    // each distinct set once: a rescan repeats the same list, a config fix
    // changes it, and the message then stops appearing.
    auto reportScanProblem = [](const std::vector<std::wstring>& current,
                                std::vector<std::wstring>& reported,
                                std::wstring_view linePrefix,
                                std::wstring_view clearedMessage) {
        if (current == reported) {
            return;
        }
        const bool cleared = current.empty() && !reported.empty();
        std::wstring outline;
        for (const std::wstring& entry : current) {
            const std::wstring line = std::wstring(linePrefix) + entry;
            AppendHotkeyDebugLog(line);
            outline += FormatLocalTimestampPrefix() + line + L"\n";
        }
        if (!outline.empty()) {
            AppendUtf8TextFile(GetScanDirectoryNoticePath(), outline);
        }
        if (cleared) {
            AppendHotkeyDebugLog(clearedMessage);
            AppendUtf8TextFile(
                GetScanDirectoryNoticePath(),
                FormatLocalTimestampPrefix() + L"[cleared] " + std::wstring(clearedMessage) + L"\n");
        }
        reported = current;
    };

    reportScanProblem(
        g_state.unresolvedScanDirectories,
        g_state.reportedUnresolvedScanDirectories,
        L"DIR path is not a directory, skipping: ",
        L"Every DIR path resolves to a directory again.");
    reportScanProblem(
        g_state.scanDirectoriesWithoutExtensions,
        g_state.reportedScanDirectoriesWithoutExtensions,
        // The whole message, so the log explains itself when read later.
        L"DIR has no extensions (add INDEX_EXTENSIONS, or INDEX_INCLUDE_PATHEXT: true), nothing will be indexed: ",
        L"Every DIR path has an extension list again.");
}

bool OpenHistoryDatabase(sqlite3** database) {
    if (database == nullptr) {
        return false;
    }
    *database = nullptr;

    const std::wstring databasePath = GetHistoryDatabasePath();
    std::error_code error;
    const std::filesystem::path databaseDirectory = std::filesystem::path(databasePath).parent_path();
    if (!databaseDirectory.empty()) {
        std::filesystem::create_directories(databaseDirectory, error);
        if (error) {
            return false;
        }
    }

    if (sqlite3_open16(databasePath.c_str(), database) != SQLITE_OK || *database == nullptr) {
        if (*database != nullptr) {
            sqlite3_close(*database);
            *database = nullptr;
        }
        return false;
    }

    const char* initSql =
        "PRAGMA journal_mode=WAL;"
        "PRAGMA synchronous=NORMAL;"
        "PRAGMA foreign_keys=ON;"
        "CREATE TABLE IF NOT EXISTS launch_history ("
        "    id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "    item_key TEXT NOT NULL UNIQUE,"
        "    display_name TEXT NOT NULL,"
        "    command_line TEXT NOT NULL,"
        "    working_directory TEXT NOT NULL DEFAULT '',"
        "    source_kind INTEGER NOT NULL DEFAULT 0,"
        "    run_count INTEGER NOT NULL DEFAULT 0,"
        "    rank REAL NOT NULL DEFAULT 0,"
        "    last_run_utc TEXT NOT NULL DEFAULT '',"
        "    created_utc TEXT NOT NULL DEFAULT '',"
        "    updated_utc TEXT NOT NULL DEFAULT ''"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_launch_history_rank ON launch_history(rank DESC);"
        "CREATE INDEX IF NOT EXISTS idx_launch_history_last_run ON launch_history(last_run_utc DESC);"
        "CREATE INDEX IF NOT EXISTS idx_launch_history_display_name ON launch_history(display_name);";

    if (sqlite3_exec(*database, initSql, nullptr, nullptr, nullptr) != SQLITE_OK) {
        sqlite3_close(*database);
        *database = nullptr;
        return false;
    }

    return true;
}

bool EnsureParentDirectoryForFile(const std::wstring& path) {
    std::error_code error;
    const std::filesystem::path directory = std::filesystem::path(path).parent_path();
    if (directory.empty()) {
        return true;
    }
    std::filesystem::create_directories(directory, error);
    return !error;
}

void AppendUtf8TextFile(const std::wstring& path, std::wstring_view content) {
    if (!EnsureParentDirectoryForFile(path)) {
        return;
    }

    std::wofstream stream(path, std::ios::app);
    if (!stream.is_open()) {
        return;
    }

    stream.imbue(std::locale(".UTF-8"));
    stream << content;
}

bool EnsureFileExists(const std::wstring& path) {
    std::error_code error;
    if (std::filesystem::exists(path, error)) {
        return true;
    }
    if (!EnsureParentDirectoryForFile(path)) {
        return false;
    }
    return SaveUtf8TextFile(path, L"");
}

bool OpenPathInShell(const std::wstring& path) {
    const HINSTANCE result = ShellExecuteW(g_state.launcherWindow, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(result) > 32;
}

std::wstring ResolveShortcutCommandLine(const std::wstring& path) {
    IShellLinkW* shellLink = nullptr;
    HRESULT result = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shellLink));
    if (FAILED(result) || shellLink == nullptr) {
        return L"";
    }

    IPersistFile* persistFile = nullptr;
    result = shellLink->QueryInterface(IID_PPV_ARGS(&persistFile));
    if (FAILED(result) || persistFile == nullptr) {
        shellLink->Release();
        return L"";
    }

    std::wstring commandLine;
    result = persistFile->Load(path.c_str(), STGM_READ);
    if (SUCCEEDED(result)) {
        std::array<wchar_t, INFOTIPSIZE> targetPath {};
        std::array<wchar_t, INFOTIPSIZE> arguments {};
        WIN32_FIND_DATAW findData {};
        if (SUCCEEDED(shellLink->GetPath(targetPath.data(), static_cast<int>(targetPath.size()), &findData, SLGP_UNCPRIORITY)) && targetPath[0] != L'\0') {
            commandLine = targetPath.data();
            if (SUCCEEDED(shellLink->GetArguments(arguments.data(), static_cast<int>(arguments.size()))) && arguments[0] != L'\0') {
                commandLine += L" ";
                commandLine += arguments.data();
            }
        }
    }

    persistFile->Release();
    shellLink->Release();
    return commandLine;
}

std::wstring GetTempBatchDirectory() {
    const std::wstring localAppDataDirectory = GetLocalAppDataDirectory();
    if (!localAppDataDirectory.empty()) {
        return (std::filesystem::path(localAppDataDirectory) / L"temp").wstring();
    }

    std::array<wchar_t, MAX_PATH> buffer {};
    const DWORD length = GetTempPathW(static_cast<DWORD>(buffer.size()), buffer.data());
    if (length == 0 || length >= buffer.size()) {
        return GetModuleDirectory();
    }
    return std::wstring(buffer.data(), length);
}

std::wstring MakeInlineBatchFilePath() {
    std::error_code error;
    const std::filesystem::path directory = GetTempBatchDirectory();
    std::filesystem::create_directories(directory, error);

    const DWORD processId = GetCurrentProcessId();
    const ULONGLONG tickCount = GetTickCount64();
    const std::wstring fileName = L"DoRun-inline-" + std::to_wstring(processId) + L"-" + std::to_wstring(tickCount) + L".bat";
    return (directory / fileName).wstring();
}

// `watchKeepAlive` is false only on a keep-alive relaunch: that path installs
// the new watch itself, and letting LaunchProcessCommand install a second one
// for the same process would leave two threads waiting on the same item.
bool LaunchInlineBatchScript(
    const LaunchItem& item,
    HANDLE* launchedProcess = nullptr,
    std::optional<int> showCommandOverride = std::nullopt,
    bool watchKeepAlive = true) {
    const std::wstring batchPath = MakeInlineBatchFilePath();
    const std::wstring rawCommand = item.commandLine;
    const std::wstring rawWorkingDir = item.workingDirectory;
    std::wstring script = ExpandCommandVariables(item.inlineBatchScript);
    script = ExpandRuntimeVariables(script, rawCommand, rawWorkingDir);
    if (!script.ends_with(L"\n")) {
        script += L"\n";
    }
    if (!SaveUtf8TextFile(batchPath, script)) {
        return false;
    }

    const std::wstring commandLine = L"cmd.exe /c " + QuoteCommandLineArgument(batchPath);
    const std::wstring cwdText = ExpandRuntimeVariables(item.workingDirectory, rawCommand, rawWorkingDir);
    const int effectiveShowCommand = showCommandOverride.value_or(item.showCommand);
    const DWORD extraCreationFlags = effectiveShowCommand == SW_HIDE ? CREATE_NO_WINDOW : 0;
    return LaunchProcessCommand(
        commandLine,
        cwdText,
        effectiveShowCommand,
        item.priorityClass,
        extraCreationFlags,
        launchedProcess,
        &item.environmentVariables,
        &item.environmentPathPrefixes,
        watchKeepAlive ? &item : nullptr);
}

std::optional<UINT> ParseHotkeyVirtualKey(std::wstring_view text) {
    const std::wstring value = Uppercase(Trim(text));
    if (value.empty()) {
        return std::nullopt;
    }

    if (value.size() == 1) {
        const wchar_t ch = value.front();
        if ((ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9')) {
            return static_cast<UINT>(ch);
        }
    }

    if (value[0] == L'F' && value.size() <= 3) {
        const int functionIndex = _wtoi(value.c_str() + 1);
        if (functionIndex >= 1 && functionIndex <= 24) {
            return static_cast<UINT>(VK_F1 + functionIndex - 1);
        }
    }

    static const std::unordered_map<std::wstring, UINT> kNamedVirtualKeys = {
        { L"SPACE", VK_SPACE },
        { L"TAB", VK_TAB },
        { L"ENTER", VK_RETURN },
        { L"RETURN", VK_RETURN },
        { L"ESC", VK_ESCAPE },
        { L"ESCAPE", VK_ESCAPE },
        { L"UP", VK_UP },
        { L"DOWN", VK_DOWN },
        { L"LEFT", VK_LEFT },
        { L"RIGHT", VK_RIGHT },
        { L"HOME", VK_HOME },
        { L"END", VK_END },
        { L"PGUP", VK_PRIOR },
        { L"PRIOR", VK_PRIOR },
        { L"PAGEUP", VK_PRIOR },
        { L"PGDN", VK_NEXT },
        { L"NEXTPAGE", VK_NEXT },
        { L"PAGEDOWN", VK_NEXT },
        { L"INSERT", VK_INSERT },
        { L"INS", VK_INSERT },
        { L"DELETE", VK_DELETE },
        { L"DEL", VK_DELETE },
        { L"BACKSPACE", VK_BACK },
        { L"BS", VK_BACK },
        { L"CAPSLOCK", VK_CAPITAL },
        { L"PRINTSCREEN", VK_SNAPSHOT },
        { L"PRTSC", VK_SNAPSHOT },
        { L"SCROLLLOCK", VK_SCROLL },
        { L"PAUSE", VK_PAUSE },
        { L"APPS", VK_APPS },
        { L"BACKTICK", VK_OEM_3 },
        { L"`", VK_OEM_3 },
        { L"OEM_3", VK_OEM_3 },
        { L"MINUS", VK_OEM_MINUS },
        { L"EQUAL", VK_OEM_PLUS },
        { L"COMMA", VK_OEM_COMMA },
        { L"PERIOD", VK_OEM_PERIOD },
        { L"SLASH", VK_OEM_2 },
        { L"SEMICOLON", VK_OEM_1 },
        { L"QUOTE", VK_OEM_7 },
        { L"LBRACKET", VK_OEM_4 },
        { L"RBRACKET", VK_OEM_6 },
        { L"BACKSLASH", VK_OEM_5 },
    };

    const auto it = kNamedVirtualKeys.find(value);
    if (it == kNamedVirtualKeys.end()) {
        return std::nullopt;
    }
    return it->second;
}

bool ParseManagedHotkeySpec(std::wstring_view text, HotkeyConfig* hotkey) {
    if (hotkey == nullptr) {
        return false;
    }

    const std::wstring trimmed = Trim(text);
    if (trimmed.empty()) {
        return false;
    }

    UINT modifiers = 0;
    size_t index = 0;
    while (index < trimmed.size()) {
        const wchar_t ch = trimmed[index];
        UINT modifier = 0;
        if (ch == L'^') {
            modifier = MOD_CONTROL;
        } else if (ch == L'!') {
            modifier = MOD_ALT;
        } else if (ch == L'+') {
            modifier = MOD_SHIFT;
        } else if (ch == L'@') {
            modifier = MOD_WIN;
        } else {
            break;
        }
        modifiers |= modifier;
        ++index;
    }

    const std::optional<UINT> vk = ParseHotkeyVirtualKey(trimmed.substr(index));
    if (!vk || *vk == 0U) {
        return false;
    }

    hotkey->modifiers = modifiers;
    hotkey->vk = *vk;
    return true;
}

std::wstring FormatHotkeyVirtualKey(UINT vk);

// Key name for UI text: printable OEM keys become their character, everything
// else uses the same names as the configuration format.
std::wstring FormatHotkeyKeyForDisplay(UINT vk) {
    switch (vk) {
    case VK_OEM_3:
        return L"`";
    case VK_OEM_MINUS:
        return L"-";
    case VK_OEM_PLUS:
        return L"=";
    case VK_OEM_COMMA:
        return L",";
    case VK_OEM_PERIOD:
        return L".";
    case VK_OEM_2:
        return L"/";
    case VK_OEM_1:
        return L";";
    case VK_OEM_7:
        return L"'";
    case VK_OEM_4:
        return L"[";
    case VK_OEM_6:
        return L"]";
    case VK_OEM_5:
        return L"\\";
    default:
        return FormatHotkeyVirtualKey(vk);
    }
}

// User-facing hotkey text, e.g. "Ctrl+`" instead of the config syntax "^BACKTICK".
std::wstring FormatHotkeyForDisplay(const HotkeyConfig& hotkey) {
    std::wstring text;
    if ((hotkey.modifiers & MOD_CONTROL) != 0U) {
        text += L"Ctrl+";
    }
    if ((hotkey.modifiers & MOD_ALT) != 0U) {
        text += L"Alt+";
    }
    if ((hotkey.modifiers & MOD_SHIFT) != 0U) {
        text += L"Shift+";
    }
    if ((hotkey.modifiers & MOD_WIN) != 0U) {
        text += L"Win+";
    }
    text += FormatHotkeyKeyForDisplay(hotkey.vk);
    return text;
}

std::wstring FormatHotkeyVirtualKey(UINT vk) {
    if ((vk >= L'A' && vk <= L'Z') || (vk >= L'0' && vk <= L'9')) {
        return std::wstring(1, static_cast<wchar_t>(vk));
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        return L"F" + std::to_wstring(vk - VK_F1 + 1);
    }

    switch (vk) {
    case VK_SPACE:
        return L"SPACE";
    case VK_TAB:
        return L"TAB";
    case VK_RETURN:
        return L"ENTER";
    case VK_ESCAPE:
        return L"ESC";
    case VK_UP:
        return L"UP";
    case VK_DOWN:
        return L"DOWN";
    case VK_LEFT:
        return L"LEFT";
    case VK_RIGHT:
        return L"RIGHT";
    case VK_HOME:
        return L"HOME";
    case VK_END:
        return L"END";
    case VK_PRIOR:
        return L"PGUP";
    case VK_NEXT:
        return L"PGDN";
    case VK_INSERT:
        return L"INSERT";
    case VK_DELETE:
        return L"DELETE";
    case VK_BACK:
        return L"BACKSPACE";
    case VK_CAPITAL:
        return L"CAPSLOCK";
    case VK_SNAPSHOT:
        return L"PRTSC";
    case VK_SCROLL:
        return L"SCROLLLOCK";
    case VK_PAUSE:
        return L"PAUSE";
    case VK_APPS:
        return L"APPS";
    case VK_OEM_3:
        return L"BACKTICK";
    case VK_OEM_MINUS:
        return L"MINUS";
    case VK_OEM_PLUS:
        return L"EQUAL";
    case VK_OEM_COMMA:
        return L"COMMA";
    case VK_OEM_PERIOD:
        return L"PERIOD";
    case VK_OEM_2:
        return L"SLASH";
    case VK_OEM_1:
        return L"SEMICOLON";
    case VK_OEM_7:
        return L"QUOTE";
    case VK_OEM_4:
        return L"LBRACKET";
    case VK_OEM_6:
        return L"RBRACKET";
    case VK_OEM_5:
        return L"BACKSLASH";
    default:
        return L"VK(" + std::to_wstring(vk) + L")";
    }
}

std::wstring FormatHotkeyConfig(const HotkeyConfig& hotkey) {
    std::wstring text;
    if ((hotkey.modifiers & MOD_CONTROL) != 0U) {
        text += L"^";
    }
    if ((hotkey.modifiers & MOD_ALT) != 0U) {
        text += L"!";
    }
    if ((hotkey.modifiers & MOD_SHIFT) != 0U) {
        text += L"+";
    }
    if ((hotkey.modifiers & MOD_WIN) != 0U) {
        text += L"@";
    }
    text += FormatHotkeyVirtualKey(hotkey.vk);
    return text;
}

// Shared timestamp prefix so the hotkey debug log and the alias diagnostics log
// can be compared line by line.
std::wstring FormatLocalTimestampPrefix() {
    SYSTEMTIME localTime {};
    GetLocalTime(&localTime);

    wchar_t prefix[64] {};
    swprintf_s(
        prefix,
        L"[%04u-%02u-%02u %02u:%02u:%02u.%03u] ",
        localTime.wYear,
        localTime.wMonth,
        localTime.wDay,
        localTime.wHour,
        localTime.wMinute,
        localTime.wSecond,
        localTime.wMilliseconds);
    return prefix;
}

void AppendHotkeyDebugLog(std::wstring_view line) {
    if (!g_state.hotkey.debugLoggingEnabled) {
        return;
    }

    std::wstring message = FormatLocalTimestampPrefix();
    message += line;
    message += L"\n";
    AppendUtf8TextFile(GetHotkeyDebugLogPath(), message);
}

std::wstring DescribeSystemError(DWORD errorCode) {
    if (errorCode == 0) {
        return L"Unknown error.";
    }

    LPWSTR buffer = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD length = FormatMessageW(flags, nullptr, errorCode, 0, reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    std::wstring message;
    if (length > 0 && buffer != nullptr) {
        message.assign(buffer, length);
        while (!message.empty() && (message.back() == L'\r' || message.back() == L'\n' || iswspace(message.back()) != 0)) {
            message.pop_back();
        }
        LocalFree(buffer);
    }
    if (message.empty()) {
        message = L"Error code " + std::to_wstring(errorCode);
    } else {
        message += L" (code ";
        message += std::to_wstring(errorCode);
        message += L")";
    }
    return message;
}

void AddHotkeyRegistrationFailure(std::wstring label, std::wstring spec, DWORD errorCode) {
    HotkeyRegistrationFailure failure {};
    failure.label = std::move(label);
    failure.spec = std::move(spec);
    failure.errorCode = errorCode;
    g_state.hotkeyRegistrationFailures.push_back(std::move(failure));
}

void ShowHotkeyRegistrationFailures() {
    if (g_state.hotkeyRegistrationFailures.empty()) {
        return;
    }

    std::wstring message = L"Some hotkeys could not be registered.\n\n";
    for (const HotkeyRegistrationFailure& failure : g_state.hotkeyRegistrationFailures) {
        message += L"- ";
        message += failure.label;
        if (!failure.spec.empty()) {
            message += L" [";
            message += failure.spec;
            message += L"]";
        }
        message += L": ";
        message += DescribeSystemError(failure.errorCode);
        message += L"\n";
    }
    message += L"\nThis usually means the hotkey is already occupied by another program.";

    MessageBoxW(
        g_state.launcherWindow != nullptr ? g_state.launcherWindow : g_state.hostWindow,
        message.c_str(),
        L"DoRun Hotkey Registration",
        MB_OK | MB_ICONWARNING);
}

bool RunShellCommand(const wchar_t* file, const wchar_t* parameters, int showCommand = SW_HIDE) {
    const HINSTANCE result = ShellExecuteW(g_state.launcherWindow, L"open", file, parameters, nullptr, showCommand);
    return reinterpret_cast<INT_PTR>(result) > 32;
}

bool SuspendSystem(bool hibernate) {
    return SetSuspendState(hibernate ? TRUE : FALSE, FALSE, FALSE) != FALSE;
}

std::wstring QuoteCommandLineArgument(std::wstring_view argument) {
    std::wstring quoted;
    quoted.reserve(argument.size() + 2);
    quoted.push_back(L'"');
    quoted.append(argument);
    quoted.push_back(L'"');
    return quoted;
}

// Build a CREATE_UNICODE_ENVIRONMENT block from the process environment plus
// per-item overrides. PATH prefixes are prepended, which is what a package's
// env_add_path means; every other override replaces the inherited value.
std::vector<wchar_t> BuildItemEnvironmentBlock(
    const std::vector<std::pair<std::wstring, std::wstring>>& overrides,
    const std::vector<std::wstring>& pathPrefixes) {
    std::vector<std::pair<std::wstring, std::wstring>> entries;
    if (LPWCH block = GetEnvironmentStringsW(); block != nullptr) {
        for (const wchar_t* entry = block; *entry != L'\0'; entry += wcslen(entry) + 1) {
            const std::wstring line(entry);
            // An entry starting with '=' is a per-drive current directory; keep
            // it intact instead of parsing it as name=value.
            const size_t separator = line.find(L'=', line.starts_with(L"=") ? 1 : 0);
            if (separator == std::wstring::npos) {
                continue;
            }
            entries.emplace_back(line.substr(0, separator), line.substr(separator + 1));
        }
        FreeEnvironmentStringsW(block);
    }

    auto findEntry = [&entries](std::wstring_view name) -> std::pair<std::wstring, std::wstring>* {
        for (auto& entry : entries) {
            if (entry.first.size() == name.size() &&
                _wcsnicmp(entry.first.c_str(), name.data(), name.size()) == 0) {
                return &entry;
            }
        }
        return nullptr;
    };

    if (!pathPrefixes.empty()) {
        std::wstring prefix;
        for (const std::wstring& directory : pathPrefixes) {
            if (directory.empty()) {
                continue;
            }
            if (!prefix.empty()) {
                prefix += L';';
            }
            prefix += directory;
        }
        if (!prefix.empty()) {
            if (auto* existing = findEntry(L"PATH")) {
                existing->second = prefix + L';' + existing->second;
            } else {
                entries.emplace_back(L"Path", std::move(prefix));
            }
        }
    }

    for (const auto& [name, value] : overrides) {
        if (name.empty() || name.find(L'=') != std::wstring::npos) {
            continue;
        }
        if (auto* existing = findEntry(name)) {
            existing->second = value;
        } else {
            entries.emplace_back(name, value);
        }
    }

    std::vector<wchar_t> result;
    result.reserve(entries.size() * 32 + 1);
    for (const auto& entry : entries) {
        const std::wstring line = entry.first + L"=" + entry.second;
        result.insert(result.end(), line.begin(), line.end());
        result.push_back(L'\0');
    }
    result.push_back(L'\0');
    return result;
}

bool LaunchProcessCommand(
    std::wstring_view commandLineText,
    std::wstring_view workingDirectoryText,
    int showCommand,
    DWORD priorityClass,
    DWORD extraCreationFlags,
    HANDLE* launchedProcess,
    const std::vector<std::pair<std::wstring, std::wstring>>* environmentVariables,
    const std::vector<std::wstring>* environmentPathPrefixes,
    const LaunchItem* keepAliveItem) {
    if (launchedProcess != nullptr) {
        *launchedProcess = nullptr;
    }

    // Only build a block when the item actually carries something: every other
    // launch keeps inheriting the process environment as before.
    std::vector<wchar_t> environmentBlock;
    if ((environmentVariables != nullptr && !environmentVariables->empty()) ||
        (environmentPathPrefixes != nullptr && !environmentPathPrefixes->empty())) {
        environmentBlock = BuildItemEnvironmentBlock(
            environmentVariables != nullptr ? *environmentVariables : std::vector<std::pair<std::wstring, std::wstring>> {},
            environmentPathPrefixes != nullptr ? *environmentPathPrefixes : std::vector<std::wstring> {});
    }

    std::wstring commandLine = ExpandEnvironmentVariables(commandLineText);
    std::wstring workingDirectoryBuffer = ExpandEnvironmentVariables(workingDirectoryText);
    std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back(L'\0');

    STARTUPINFOW startupInfo {};
    startupInfo.cb = sizeof(startupInfo);
    startupInfo.dwFlags = STARTF_USESHOWWINDOW;
    startupInfo.wShowWindow = static_cast<WORD>(showCommand);

    PROCESS_INFORMATION processInfo {};
    const wchar_t* workingDirectory = workingDirectoryBuffer.empty() ? nullptr : workingDirectoryBuffer.c_str();
    const DWORD creationFlags = CREATE_UNICODE_ENVIRONMENT | priorityClass | extraCreationFlags;
    LPVOID environmentPtr = environmentBlock.empty() ? nullptr : static_cast<LPVOID>(environmentBlock.data());
    const BOOL ok = CreateProcessW(nullptr, mutableCommand.data(), nullptr, nullptr, FALSE, creationFlags, environmentPtr, workingDirectory, &startupInfo, &processInfo);
    if (ok == FALSE) {
        if (showCommand == SW_HIDE) {
            return false;
        }
        SHELLEXECUTEINFOW executeInfo {};
        executeInfo.cbSize = sizeof(executeInfo);
        executeInfo.fMask = SEE_MASK_NOCLOSEPROCESS;
        executeInfo.hwnd = g_state.launcherWindow;
        executeInfo.lpVerb = L"open";
        executeInfo.lpFile = commandLine.c_str();
        executeInfo.lpDirectory = workingDirectory;
        executeInfo.nShow = showCommand;
        if (ShellExecuteExW(&executeInfo) == FALSE || reinterpret_cast<INT_PTR>(executeInfo.hInstApp) <= 32) {
            return false;
        }
        if (keepAliveItem != nullptr && keepAliveItem->keepAlivePolicy != KeepAlivePolicy::Off &&
            executeInfo.hProcess != nullptr) {
            // ShellExecuteEx also hands out a process handle, so the
            // watchdog path is identical here.
            WatchKeepAlive(*keepAliveItem, executeInfo.hProcess);
        }
        if (launchedProcess != nullptr) {
            *launchedProcess = executeInfo.hProcess;
        } else if (executeInfo.hProcess != nullptr) {
            CloseHandle(executeInfo.hProcess);
        }
        return true;
    }

    CloseHandle(processInfo.hThread);
    if (keepAliveItem != nullptr && keepAliveItem->keepAlivePolicy != KeepAlivePolicy::Off) {
        // The watchdog duplicates the handle for its own wait, so the caller
        // keeps full ownership of its copy: an on_running policy can still
        // track the process, and neither side closes the other's handle.
        WatchKeepAlive(*keepAliveItem, processInfo.hProcess);
    }
    if (launchedProcess != nullptr) {
        *launchedProcess = processInfo.hProcess;
    } else {
        CloseHandle(processInfo.hProcess);
    }
    return true;
}

std::wstring GetKeepAliveNoticePath() {
    const std::wstring localAppDataDirectory = GetLocalAppDataDirectory();
    if (localAppDataDirectory.empty()) {
        return (std::filesystem::path(GetModuleDirectory()) / L"keep-alive.log").wstring();
    }
    return (std::filesystem::path(localAppDataDirectory) / L"keep-alive.log").wstring();
}

// Reports every keep_alive value that did not parse, once per distinct set, so
// a config typo is visible after the fact instead of looking like a watchdog
// that silently does nothing. Follows the DIR/INDEX_EXTENSIONS notice pattern.
void ReportKeepAliveProblems(const std::vector<std::wstring>& problems) {
    static std::vector<std::wstring> reported;
    if (problems == reported) {
        return;
    }

    const bool cleared = problems.empty() && !reported.empty();
    std::wstring outline;
    for (const std::wstring& problem : problems) {
        const std::wstring line = L"[keep_alive] " + problem;
        AppendHotkeyDebugLog(line);
        outline += FormatLocalTimestampPrefix() + line + L"\n";
    }
    if (!outline.empty()) {
        AppendUtf8TextFile(GetKeepAliveNoticePath(), outline);
    }
    if (cleared) {
        AppendHotkeyDebugLog(L"[keep_alive] problems cleared.");
        AppendUtf8TextFile(
            GetKeepAliveNoticePath(),
            FormatLocalTimestampPrefix() + L"[cleared] keep_alive problems cleared\n");
    }
    reported = problems;
}

bool ShouldKeepAliveRestart(const KeepAliveEntry& entry, DWORD exitCode) {
    if (entry.stoppedByUser || entry.item.keepAlivePolicy == KeepAlivePolicy::Off) {
        return false;
    }
    if (entry.item.keepAlivePolicy == KeepAlivePolicy::CrashOnly) {
        // Closing a GUI window normally exits 0; only a non-zero exit counts as
        // a crash. This is a heuristic, see the Command.conf notes.
        return exitCode != 0;
    }
    return true;
}

// Drops the restarts that fell out of the budget window. Restart times are
// appended in order, so a prefix is enough.
void PruneKeepAliveRestarts(KeepAliveEntry* entry, ULONGLONG now) {
    if (entry == nullptr) {
        return;
    }
    const ULONGLONG windowMs = static_cast<ULONGLONG>(entry->item.keepAliveWindowSeconds) * 1000ULL;
    const auto firstInside = std::upper_bound(
        entry->restartTicks.begin(),
        entry->restartTicks.end(),
        now >= windowMs ? now - windowMs : 0ULL);
    entry->restartTicks.erase(entry->restartTicks.begin(), firstInside);
}

// Ends the wait in flight without touching its handles: the worker still owns
// them and closes them when it sees the cancel event. The stale exit report it
// posts is dropped by the processId check in HandleKeepAliveExit.
void CancelKeepAliveEntry(KeepAliveEntry& entry) {
    if (entry.watch != nullptr && entry.watch->cancel != nullptr) {
        SetEvent(entry.watch->cancel);
    }
    entry.watch.reset();
    entry.processId = 0;
    entry.relaunchDueTick = 0;
}

KeepAliveEntry* FindKeepAliveEntry(const std::wstring& itemKey) {
    if (itemKey.empty()) {
        return nullptr;
    }
    for (KeepAliveEntry& entry : g_state.keepAliveEntries) {
        if (entry.item.itemKey == itemKey) {
            return &entry;
        }
    }
    return nullptr;
}

// Notes when the relaunch is due and makes sure the sweep timer is running.
// Every entry carries its own due tick, so two crashes a second apart are both
// honoured - a single pending slot would silently drop the second one.
void ScheduleKeepAliveRelaunch(const LaunchItem& item) {
    KeepAliveEntry* entry = FindKeepAliveEntry(item.itemKey);
    if (entry == nullptr || entry->stoppedByUser || g_state.hostWindow == nullptr) {
        return;
    }
    const ULONGLONG delay = static_cast<ULONGLONG>(item.keepAliveDelaySeconds) * 1000ULL;
    entry->relaunchDueTick = GetTickCount64() + delay;
    if (!g_state.keepAliveTimerArmed) {
        SetTimer(g_state.hostWindow, kKeepAliveTimerId, kKeepAliveTimerIntervalMs, nullptr);
        g_state.keepAliveTimerArmed = true;
    }
}

void ClearKeepAliveEntries() {
    if (g_state.hostWindow != nullptr) {
        KillTimer(g_state.hostWindow, kKeepAliveTimerId);
    }
    g_state.keepAliveTimerArmed = false;
    for (KeepAliveEntry& entry : g_state.keepAliveEntries) {
        CancelKeepAliveEntry(entry);
    }
    g_state.keepAliveEntries.clear();
}


// Stops watching items whose command line names the image /kill is about to
// taskkill: otherwise a crash_only watchdog would bring back the process the
// user just asked to be rid of.
void StopKeepAliveForImageName(std::wstring_view imageName) {
    std::wstring name = Lowercase(Trim(imageName));
    if (name.empty()) {
        return;
    }
    if (name.ends_with(L".exe")) {
        name.resize(name.size() - 4);
    }
    for (KeepAliveEntry& entry : g_state.keepAliveEntries) {
        if (entry.item.normalizedCommandBaseName == name) {
            entry.stoppedByUser = true;
            AppendHotkeyDebugLog(L"keep_alive stopped by /kill: " + entry.item.name);
        }
    }
}

// Starts watching an item's process. The caller keeps ownership of the handle
// it passed in; the watchdog duplicates it for its own wait, so a re-launch can
// flow straight into WatchKeepAlive while an on_running policy keeps using the
// original handle.
void WatchKeepAlive(const LaunchItem& item, HANDLE process) {
    if (process == nullptr || item.keepAlivePolicy == KeepAlivePolicy::Off) {
        return;
    }

    const DWORD processId = GetProcessId(process);
    if (processId == 0) {
        return;
    }

    HANDLE watchedProcess = nullptr;
    if (DuplicateHandle(
            GetCurrentProcess(),
            process,
            GetCurrentProcess(),
            &watchedProcess,
            SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
            FALSE,
            0) == FALSE) {
        AppendHotkeyDebugLog(
            L"keep_alive: DuplicateHandle failed for " + item.name + L", error " +
            std::to_wstring(GetLastError()));
        return;
    }

    HANDLE cancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (cancelEvent == nullptr) {
        CloseHandle(watchedProcess);
        return;
    }

    // FindKeepAliveEntry returns a pointer into the vector, so the entry is
    // written through that pointer and never through a new back() reference:
    // pushing a new entry can reallocate the vector.
    KeepAliveEntry* entry = FindKeepAliveEntry(item.itemKey);
    if (entry == nullptr) {
        g_state.keepAliveEntries.push_back(KeepAliveEntry {});
        entry = &g_state.keepAliveEntries.back();
    } else {
        entry->relaunchDueTick = 0;
        entry->stoppedByUser = false;
    }

    entry->item = item;
    entry->processId = processId;
    entry->relaunchDueTick = 0;

    // A previous watch of the same item (the process was launched again while
    // the old one was still exiting) is ended here, not leaked.
    if (entry->watch != nullptr && entry->watch->cancel != nullptr) {
        SetEvent(entry->watch->cancel);
    }

    auto watch = std::make_shared<KeepAliveWatch>();
    watch->process = watchedProcess;
    watch->cancel = cancelEvent;
    entry->watch = watch;

    KeepAliveExitReport* report = new KeepAliveExitReport();
    report->itemKey = item.itemKey;
    report->processId = processId;

    // Same shape as the Ctrl+E editor round trip: a worker waits on its own
    // handle copy and posts the result back. It closes both handles when it
    // leaves, and waits on the cancel event too so a reload or /kill does not
    // leave a thread parked on a process that may run for days.
    std::thread([report, watch]() {
        HANDLE handles[2] = { watch->process, watch->cancel };
        const DWORD waitResult = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        DWORD exitCode = 0;
        if (waitResult == WAIT_OBJECT_0 && GetExitCodeProcess(watch->process, &exitCode) == FALSE) {
            exitCode = 0;
        }
        CloseHandle(watch->process);
        CloseHandle(watch->cancel);
        watch->process = nullptr;
        watch->cancel = nullptr;
        if (waitResult != WAIT_OBJECT_0) {
            // Cancelled: nothing to report, and the entry it belonged to is
            // already gone or re-pointed at another watch.
            delete report;
            return;
        }
        report->exitCode = exitCode;
        PostMessageW(g_state.hostWindow, kMessageKeepAliveExit, 0, reinterpret_cast<LPARAM>(report));
    }).detach();
}

void HandleKeepAliveExit(KeepAliveExitReport* report) {
    std::unique_ptr<KeepAliveExitReport> owned(report);
    if (!owned || g_state.hostWindow == nullptr) {
        return;
    }

    KeepAliveEntry* entry = FindKeepAliveEntry(owned->itemKey);
    if (entry == nullptr) {
        // A config reload replaced the watch, or the entry was cancelled.
        return;
    }
    // The watch for this process is finished: the worker already closed both of
    // its handles, so only the bookkeeping is left. A stale report (cancelled
    // watch, config reload) is dropped by the id check.
    if (entry->processId != owned->processId) {
        return;
    }
    entry->watch.reset();
    entry->processId = 0;

    if (!ShouldKeepAliveRestart(*entry, owned->exitCode)) {
        AppendHotkeyDebugLog(
            L"keep_alive: " + entry->item.name + L" exited with " + std::to_wstring(owned->exitCode) + L", not restarting");
        return;
    }

    const ULONGLONG now = GetTickCount64();
    PruneKeepAliveRestarts(entry, now);
    if (entry->item.keepAliveMaxRestarts > 0 &&
        static_cast<int>(entry->restartTicks.size()) >= entry->item.keepAliveMaxRestarts) {
        AppendHotkeyDebugLog(
            L"keep_alive: " + entry->item.name + L" hit the restart budget (" +
            std::to_wstring(entry->item.keepAliveMaxRestarts) + L" in " +
            std::to_wstring(entry->item.keepAliveWindowSeconds) + L"s), going quiet");
        return;
    }

    AppendHotkeyDebugLog(
        L"keep_alive: " + entry->item.name + L" exited with " + std::to_wstring(owned->exitCode) + L", restarting in " +
        std::to_wstring(entry->item.keepAliveDelaySeconds) + L"s");
    ScheduleKeepAliveRelaunch(entry->item);
}

// Launches the item again after keep_alive_delay. Called from the keep-alive
// timer, on the UI thread. A relaunch changes g_state.keepAliveEntries through
// WatchKeepAlive, so the sweep works on indices and re-checks the size instead
// of holding an iterator a push_back could invalidate.
void RunKeepAliveRelaunch() {
    const ULONGLONG now = GetTickCount64();
    for (size_t index = 0; index < g_state.keepAliveEntries.size(); ++index) {
        KeepAliveEntry* entry = &g_state.keepAliveEntries[index];
        if (entry->relaunchDueTick == 0 || now < entry->relaunchDueTick) {
            continue;
        }
        entry->relaunchDueTick = 0;
        if (entry->stoppedByUser || entry->item.keepAlivePolicy == KeepAlivePolicy::Off) {
            continue;
        }
        if (entry->processId != 0) {
            // Already running again (an on_running path won the race).
            continue;
        }

        entry->restartTicks.push_back(now);

        // Same command construction as the first launch, so ${CMD} / ${CWD}
        // keep expanding to the values captured when the item was loaded.
        HANDLE relaunchedProcess = nullptr;
        bool launched = false;
        if (entry->item.inlineBatchScript.empty()) {
            const std::wstring rawCommand = entry->item.commandLine;
            const std::wstring cmdText = ExpandRuntimeVariables(rawCommand, rawCommand, entry->item.workingDirectory);
            const std::wstring cwdText = ExpandRuntimeVariables(entry->item.workingDirectory, rawCommand, entry->item.workingDirectory);
            launched = LaunchProcessCommand(
                cmdText,
                cwdText,
                entry->item.showCommand,
                entry->item.priorityClass,
                0,
                &relaunchedProcess,
                &entry->item.environmentVariables,
                &entry->item.environmentPathPrefixes);
        } else {
            // watchKeepAlive = false: the relaunch installs the watch itself below.
            launched = LaunchInlineBatchScript(entry->item, &relaunchedProcess, std::nullopt, false);
        }

        if (!launched || relaunchedProcess == nullptr) {
            CloseHandle(relaunchedProcess);
            AppendHotkeyDebugLog(L"keep_alive: relaunch failed for " + entry->item.name);
            continue;
        }

        // The relaunch must not re-enter the watchdog through the launch helper:
        // it is installed once, here, after the process exists.
        AppendHotkeyDebugLog(L"keep_alive: relaunched " + entry->item.name);
        // WatchKeepAlive finds the entry by itemKey and keeps its restartTicks,
        // so the budget carries over the relaunch. The item is copied first
        // because the call may push into the vector, which would otherwise
        // invalidate `entry`.
        const LaunchItem itemCopy = entry->item;
        WatchKeepAlive(itemCopy, relaunchedProcess);
        // The relaunched process still needs its caller's handle closed.
        CloseHandle(relaunchedProcess);
        // A push_back inside WatchKeepAlive may have reallocated the vector, so
        // the loop re-reads keepAliveEntries.size() instead of holding iterators.
    }
}

bool OpenPathWithConfiguredEditor(const std::wstring& path) {
    if (g_state.editorConfig.commandLine.empty()) {
        return OpenPathInShell(path);
    }

    const std::wstring commandLine = g_state.editorConfig.commandLine + L" " + QuoteCommandLineArgument(path);
    return LaunchProcessCommand(commandLine, L"", SW_SHOWNORMAL, NORMAL_PRIORITY_CLASS);
}

bool OpenPathWithConfiguredViewer(const std::wstring& path) {
    if (!g_state.viewerConfig.commandLine.empty()) {
        const std::wstring commandLine = g_state.viewerConfig.commandLine + L" " + QuoteCommandLineArgument(path);
        return LaunchProcessCommand(commandLine, L"", SW_SHOWNORMAL, NORMAL_PRIORITY_CLASS);
    }
    return OpenPathWithConfiguredEditor(path);
}

std::wstring ExpandRuntimeVariables(std::wstring_view text, std::wstring_view cmd, std::wstring_view cwd) {
    std::wstring expanded;
    expanded.reserve(text.size() + cmd.size() + cwd.size());

    for (size_t index = 0; index < text.size(); ++index) {
        if (text[index] != L'$' || (index + 1) >= text.size() || text[index + 1] != L'{') {
            expanded.push_back(text[index]);
            continue;
        }

        const size_t end = text.find(L'}', index + 2);
        if (end == std::wstring_view::npos) {
            expanded.push_back(text[index]);
            continue;
        }

        const std::wstring key = Uppercase(Trim(text.substr(index + 2, end - (index + 2))));
        if (key == L"CMD") {
            expanded += cmd;
        } else if (key == L"CWD") {
            expanded += cwd;
        } else {
            expanded.append(text.substr(index, end - index + 1));
        }
        index = end;
    }

    return expanded;
}

bool ExecuteSql(sqlite3* database, const char* sql) {
    return database != nullptr && sqlite3_exec(database, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

bool PrepareStatement(sqlite3* database, const wchar_t* sql, sqlite3_stmt** statement) {
    if (database == nullptr || statement == nullptr) {
        return false;
    }
    *statement = nullptr;
    return sqlite3_prepare16_v2(database, sql, -1, statement, nullptr) == SQLITE_OK && *statement != nullptr;
}

void FinalizeStatement(sqlite3_stmt* statement) {
    if (statement != nullptr) {
        sqlite3_finalize(statement);
    }
}

bool BindText(sqlite3_stmt* statement, int index, const std::wstring& value) {
    return sqlite3_bind_text16(statement, index, value.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK;
}

void LoadHistoryCache() {
    g_state.historyByKey.clear();
    if (!g_state.historyConfig.enabled) {
        return;
    }

    sqlite3* database = nullptr;
    if (!OpenHistoryDatabase(&database)) {
        return;
    }

    sqlite3_stmt* statement = nullptr;
    const wchar_t* sql = L"SELECT item_key, rank, run_count, last_run_utc FROM launch_history;";
    if (!PrepareStatement(database, sql, &statement)) {
        sqlite3_close(database);
        return;
    }

    while (sqlite3_step(statement) == SQLITE_ROW) {
        const void* itemKeyText = sqlite3_column_text16(statement, 0);
        const void* lastRunText = sqlite3_column_text16(statement, 3);

        HistoryInfo info {};
        info.rank = sqlite3_column_double(statement, 1);
        info.runCount = sqlite3_column_int(statement, 2);
        if (lastRunText != nullptr) {
            info.lastRunUtc = static_cast<const wchar_t*>(lastRunText);
        }

        if (itemKeyText != nullptr) {
            g_state.historyByKey.emplace(static_cast<const wchar_t*>(itemKeyText), std::move(info));
        }
    }

    FinalizeStatement(statement);
    sqlite3_close(database);
}


// ---------------------------------------------------------------------------
// Clipboard history storage
//
// The history is an index file (one entry per line, newest first) plus a blob
// directory holding the Rich Text Format and image payloads. Blobs are named
// after a content hash, so an identical re-copy reuses the existing file and
// entries only carry the hash instead of megabytes of DIB bytes.
// ---------------------------------------------------------------------------

std::wstring GetClipboardStoreDirectory() {
    const std::wstring localAppDataDirectory = GetLocalAppDataDirectory();
    if (localAppDataDirectory.empty()) {
        return GetModuleDirectory();
    }
    return localAppDataDirectory;
}

std::wstring GetClipboardEntriesPath() {
    return (std::filesystem::path(GetClipboardStoreDirectory()) / L"clipboard-history.txt").wstring();
}

std::wstring GetClipboardBlobDirectory() {
    return (std::filesystem::path(GetClipboardStoreDirectory()) / kClipboardBlobDirectoryName).wstring();
}

std::wstring ClipboardBlobFileName(ULONGLONG hash, bool richText) {
    wchar_t buffer[32] {};
    swprintf_s(buffer, L"%016llX", static_cast<unsigned long long>(hash));
    return std::wstring(buffer) + (richText ? L".rtf" : L".dib");
}

std::wstring ClipboardBlobPath(ULONGLONG hash, bool richText) {
    return (std::filesystem::path(GetClipboardBlobDirectory()) / ClipboardBlobFileName(hash, richText)).wstring();
}

// FNV-1a 64-bit: stable across runs, which is all the blob names need. A zero
// hash is reserved for "no blob", so it is remapped. The distinct high bits are
// also mixed in at the end so two different payloads cannot collide after a
// single multiply step.
ULONGLONG HashClipboardBytes(const void* data, size_t size) {
    ULONGLONG hash = 1469598103934665603ULL;
    const unsigned char* bytes = static_cast<const unsigned char*>(data);
    for (size_t index = 0; index < size; ++index) {
        hash ^= bytes[index];
        hash *= 1099511628211ULL;
    }
    hash ^= hash >> 32;
    hash *= 0x9E3779B97F4A7C15ULL;
    hash ^= hash >> 29;
    return hash == 0 ? 1 : hash;
}

bool WriteClipboardBlob(ULONGLONG hash, bool richText, const std::vector<char>& data) {
    if (hash == 0 || data.empty()) {
        return false;
    }
    const std::wstring path = ClipboardBlobPath(hash, richText);
    std::error_code error;
    if (std::filesystem::exists(path, error)) {
        // Same content hash: the existing blob is byte-identical.
        return true;
    }

    const std::filesystem::path directory = std::filesystem::path(path).parent_path();
    if (!directory.empty()) {
        std::filesystem::create_directories(directory, error);
        if (error) {
            return false;
        }
    }

    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream.is_open()) {
        return false;
    }
    stream.write(data.data(), static_cast<std::streamsize>(data.size()));
    return stream.good();
}

std::vector<char> ReadClipboardBlob(ULONGLONG hash, bool richText) {
    std::vector<char> data;
    if (hash == 0) {
        return data;
    }
    std::ifstream stream(ClipboardBlobPath(hash, richText), std::ios::binary);
    if (!stream.is_open()) {
        return data;
    }
    data.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    return data;
}

// Deletes blobs that no history entry references any more.
void PruneClipboardBlobs() {
    const std::wstring directory = GetClipboardBlobDirectory();
    std::error_code error;
    if (!std::filesystem::exists(directory, error)) {
        return;
    }

    std::unordered_set<std::wstring> referenced;
    for (const ClipboardEntry& entry : g_state.clipboardEntries) {
        if (entry.rtfHash != 0) {
            referenced.insert(ClipboardBlobFileName(entry.rtfHash, true));
        }
        if (entry.imageHash != 0) {
            referenced.insert(ClipboardBlobFileName(entry.imageHash, false));
        }
    }

    for (const auto& item : std::filesystem::directory_iterator(directory, error)) {
        if (error) {
            return;
        }
        const std::wstring fileName = item.path().filename().wstring();
        if (referenced.find(fileName) != referenced.end()) {
            continue;
        }
        std::error_code removeError;
        std::filesystem::remove(item.path(), removeError);
    }
}

const wchar_t* ClipboardEntryKindToken(ClipboardEntryKind kind) {
    switch (kind) {
    case ClipboardEntryKind::RichText:
        return L"rtf";
    case ClipboardEntryKind::Image:
        return L"image";
    case ClipboardEntryKind::Files:
        return L"files";
    case ClipboardEntryKind::Text:
    default:
        return L"text";
    }
}

bool ParseClipboardEntryKind(std::wstring_view token, ClipboardEntryKind* kind) {
    if (kind == nullptr) {
        return false;
    }
    if (token == L"rtf") {
        *kind = ClipboardEntryKind::RichText;
    } else if (token == L"image") {
        *kind = ClipboardEntryKind::Image;
    } else if (token == L"files") {
        *kind = ClipboardEntryKind::Files;
    } else if (token == L"text") {
        *kind = ClipboardEntryKind::Text;
    } else {
        return false;
    }
    return true;
}

// True when both entries describe the same clipboard payload. Blob payloads are
// compared by their content hash, so nothing has to be read from disk.
bool ClipboardEntriesMatch(const ClipboardEntry& left, const ClipboardEntry& right) {
    return left.kind == right.kind &&
        left.text == right.text &&
        left.files == right.files &&
        left.rtfHash == right.rtfHash &&
        left.imageHash == right.imageHash;
}

std::wstring JoinClipboardPaths(const std::vector<std::wstring>& paths) {
    std::wstring joined;
    for (size_t index = 0; index < paths.size(); ++index) {
        if (index > 0) {
            // Paths never contain control characters, so a unit separator is
            // safe once the whole field has been escaped.
            joined.push_back(static_cast<wchar_t>(0x1F));
        }
        joined += paths[index];
    }
    return joined;
}

std::vector<std::wstring> SplitClipboardPaths(std::wstring_view joined) {
    std::vector<std::wstring> paths;
    size_t start = 0;
    while (start <= joined.size()) {
        size_t end = joined.find(static_cast<wchar_t>(0x1F), start);
        if (end == std::wstring_view::npos) {
            end = joined.size();
        }
        if (end > start) {
            paths.push_back(std::wstring(joined.substr(start, end - start)));
        }
        if (end >= joined.size()) {
            break;
        }
        start = end + 1;
    }
    return paths;
}

// Hash and dimension fields are written with std::to_wstring, so only plain
// decimal digits are expected back. Any other input is treated as absent.
ULONGLONG ParseClipboardHash(std::wstring_view text) {
    if (text.empty()) {
        return 0;
    }
    unsigned long long value = 0;
    for (const wchar_t ch : text) {
        if (ch < L'0' || ch > L'9') {
            return 0;
        }
        const unsigned long long digit = static_cast<unsigned long long>(ch - L'0');
        if (value > (std::numeric_limits<unsigned long long>::max() - digit) / 10) {
            return 0;
        }
        value = value * 10 + digit;
    }
    return static_cast<ULONGLONG>(value);
}

int ParseClipboardInt(std::wstring_view text) {
    if (text.empty()) {
        return 0;
    }
    long value = 0;
    for (const wchar_t ch : text) {
        if (ch < L'0' || ch > L'9') {
            return 0;
        }
        const int digit = static_cast<int>(ch - L'0');
        if (value > (static_cast<long>(std::numeric_limits<int>::max()) - digit) / 10) {
            return 0;
        }
        value = value * 10 + digit;
    }
    return static_cast<int>(value);
}

void SaveClipboardEntriesToFile(bool pruneBlobs) {
    std::wstring content = kClipboardHistoryMagic;
    content += L"\n";
    for (const ClipboardEntry& entry : g_state.clipboardEntries) {
        content += ClipboardEntryKindToken(entry.kind);
        content += L"\t";
        content += EscapeCacheField(entry.text);
        content += L"\t";
        content += EscapeCacheField(JoinClipboardPaths(entry.files));
        content += L"\t";
        content += std::to_wstring(entry.imageFormat);
        content += L"\t";
        content += std::to_wstring(entry.imageWidth);
        content += L"\t";
        content += std::to_wstring(entry.imageHeight);
        content += L"\t";
        content += std::to_wstring(entry.rtfHash);
        content += L"\t";
        content += std::to_wstring(entry.imageHash);
        content += L"\t";
        content += entry.starred ? L"1" : L"0";
        content += L"\n";
    }

    const std::wstring path = GetClipboardEntriesPath();
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), error);
    // The store directory also holds the blob folder, which pruning may need to
    // walk even when the index itself is unchanged.
    std::filesystem::create_directories(GetClipboardBlobDirectory(), error);
    SaveUtf8TextFile(path, content);
    if (pruneBlobs) {
        // Only expired entries need this; saving on every copy would scan the
        // blob directory needlessly.
        PruneClipboardBlobs();
    }
}

// Keeps starred entries before unstarred ones, preserving the newest-first order
// inside each group. std::stable_sort is used so equal keys stay in place.
void SortClipboardEntries() {
    std::stable_sort(
        g_state.clipboardEntries.begin(),
        g_state.clipboardEntries.end(),
        [](const ClipboardEntry& left, const ClipboardEntry& right) {
            return left.starred && !right.starred;
        });
}

// Enforces CLIPBOARD_HISTORY_MAX_ROWS. Starred entries are the last thing to go:
// unstarred entries are dropped from the oldest end first, and only when nothing
// unstarred is left are starred entries themselves evicted.
void TrimClipboardEntries() {
    const size_t limit = static_cast<size_t>(std::clamp(g_state.clipboardConfig.maxRows, 1, 5000));

    // Remove the oldest unstarred entry until the history fits or only starred
    // entries remain.
    for (size_t index = g_state.clipboardEntries.size(); index > limit;) {
        size_t victim = g_state.clipboardEntries.size();
        for (size_t candidate = g_state.clipboardEntries.size(); candidate > 0; --candidate) {
            if (!g_state.clipboardEntries[candidate - 1].starred) {
                victim = candidate - 1;
                break;
            }
        }
        if (victim >= g_state.clipboardEntries.size()) {
            break;
        }
        using EntryDifference = std::vector<ClipboardEntry>::difference_type;
        g_state.clipboardEntries.erase(g_state.clipboardEntries.begin() + static_cast<EntryDifference>(victim));
        index = g_state.clipboardEntries.size();
    }

    // Starred entries outnumber the limit: fall back to plain truncation.
    if (g_state.clipboardEntries.size() > limit) {
        g_state.clipboardEntries.resize(limit);
    }
    SortClipboardEntries();
}

// Loads the v2 index. Files written by older DoRun versions are plain text, one
// entry per line, and are migrated in place.
void LoadClipboardEntriesFromFile() {
    g_state.clipboardEntries.clear();
    ResetClipboardThumbnailCache();

    const std::wstring content = LoadUtf8TextFile(GetClipboardEntriesPath());
    if (content.empty()) {
        return;
    }

    std::vector<std::wstring> lines;
    for (size_t index = 0; index < content.size();) {
        size_t end = content.find(L'\n', index);
        if (end == std::wstring::npos) {
            end = content.size();
        }
        std::wstring line = content.substr(index, end - index);
        index = end + 1;
        if (!line.empty() && line.back() == L'\r') {
            line.pop_back();
        }
        lines.push_back(std::move(line));
    }

    const bool currentFormat = !lines.empty() && lines.front() == kClipboardHistoryMagic;
    const size_t firstLine = currentFormat ? 1 : 0;

    for (size_t lineIndex = firstLine; lineIndex < lines.size(); ++lineIndex) {
        const std::wstring& line = lines[lineIndex];
        if (line.empty()) {
            continue;
        }

        if (!currentFormat) {
            // Legacy plain-text entry: the whole line is one escaped text.
            std::wstring text = UnescapeCacheField(line);
            if (text.empty() || text.size() > kClipboardMaxEntryLength) {
                continue;
            }
            ClipboardEntry legacyEntry {};
            legacyEntry.kind = ClipboardEntryKind::Text;
            legacyEntry.text = std::move(text);
            g_state.clipboardEntries.push_back(std::move(legacyEntry));
            continue;
        }

        std::vector<std::wstring> fields;
        std::wstring current;
        bool escaped = false;
        for (const wchar_t ch : line) {
            if (!escaped && ch == L'\t') {
                fields.push_back(std::move(current));
                current.clear();
                continue;
            }
            current.push_back(ch);
            if (escaped) {
                escaped = false;
            } else if (ch == L'\\') {
                escaped = true;
            }
        }
        fields.push_back(std::move(current));

        ClipboardEntry entry {};
        if (fields.size() < 2 || !ParseClipboardEntryKind(fields[0], &entry.kind)) {
            continue;
        }
        entry.text = UnescapeCacheField(fields[1]);
        if (fields.size() > 2) {
            entry.files = SplitClipboardPaths(UnescapeCacheField(fields[2]));
        }
        if (fields.size() > 3) {
            entry.imageFormat = static_cast<DWORD>(ParseClipboardInt(fields[3]));
        }
        if (fields.size() > 4) {
            entry.imageWidth = ParseClipboardInt(fields[4]);
        }
        if (fields.size() > 5) {
            entry.imageHeight = ParseClipboardInt(fields[5]);
        }
        if (fields.size() > 6) {
            entry.rtfHash = ParseClipboardHash(fields[6]);
        }
        if (fields.size() > 7) {
            entry.imageHash = ParseClipboardHash(fields[7]);
        }
        // Fields after imageHash were added later; an index written before the
        // star feature simply has fewer columns and reads as "not starred".
        if (fields.size() > 8) {
            entry.starred = fields[8] == L"1";
        }

        const bool empty = entry.text.empty() && entry.files.empty() && entry.rtfHash == 0 && entry.imageHash == 0;
        if (empty) {
            continue;
        }
        if (entry.text.size() > kClipboardMaxEntryLength) {
            entry.text.clear();
        }
        g_state.clipboardEntries.push_back(std::move(entry));
    }

    TrimClipboardEntries();
    if (!currentFormat && !g_state.clipboardEntries.empty()) {
        // Migrated from the legacy format, so rewrite the index now.
        SaveClipboardEntriesToFile(false);
    }
}

// Adds an entry to the history. Blobs must already be on disk; re-copying an
// existing payload moves that entry back to the top instead of duplicating it.
void AddClipboardEntry(ClipboardEntry entry) {
    if (entry.text.size() > kClipboardMaxEntryLength) {
        entry.text.clear();
    }
    const bool empty = entry.text.empty() && entry.files.empty() && entry.rtfHash == 0 && entry.imageHash == 0;
    if (empty) {
        return;
    }

    // Recency is tracked inside the starred and unstarred groups separately, so
    // the insert position is the first unstarred entry (the starred block comes
    // first). Re-copying the very newest unstarred entry is a no-op so polling
    // does not churn the list; a re-copy of an older entry moves it there.
    const auto firstUnstarred = std::find_if(
        g_state.clipboardEntries.begin(),
        g_state.clipboardEntries.end(),
        [](const ClipboardEntry& candidate) { return !candidate.starred; });

    const auto existing = std::find_if(
        firstUnstarred,
        g_state.clipboardEntries.end(),
        [&entry](const ClipboardEntry& candidate) { return ClipboardEntriesMatch(candidate, entry); });
    if (existing != g_state.clipboardEntries.end()) {
        // Preserve the star when the same payload is copied again.
        entry.starred = existing->starred;
        if (existing == firstUnstarred) {
            return;
        }
        ClipboardEntry moved = std::move(*existing);
        g_state.clipboardEntries.erase(existing);
        g_state.clipboardEntries.insert(firstUnstarred, std::move(moved));
        SaveClipboardEntriesToFile(false);
        return;
    }

    // Copying a payload whose starred twin exists refreshes the starred entry
    // rather than creating an unstarred duplicate.
    const auto starredTwin = std::find_if(
        g_state.clipboardEntries.begin(),
        firstUnstarred,
        [&entry](const ClipboardEntry& candidate) { return ClipboardEntriesMatch(candidate, entry); });
    if (starredTwin != firstUnstarred) {
        ClipboardEntry moved = std::move(*starredTwin);
        g_state.clipboardEntries.erase(starredTwin);
        g_state.clipboardEntries.insert(g_state.clipboardEntries.begin(), std::move(moved));
        SaveClipboardEntriesToFile(false);
        return;
    }

    g_state.clipboardEntries.insert(firstUnstarred, std::move(entry));
    const size_t previousCount = g_state.clipboardEntries.size();
    TrimClipboardEntries();
    SaveClipboardEntriesToFile(g_state.clipboardEntries.size() != previousCount);
}

// Persists the entry's blobs (reusing byte-identical ones already on disk) and
// then adds it to the history.
void StoreClipboardEntry(ClipboardEntry entry, const std::vector<char>& rtfData, const std::vector<char>& imageData) {
    if (entry.rtfHash != 0 && !rtfData.empty()) {
        WriteClipboardBlob(entry.rtfHash, true, rtfData);
    }
    if (entry.imageHash != 0 && !imageData.empty()) {
        WriteClipboardBlob(entry.imageHash, false, imageData);
    }
    AddClipboardEntry(std::move(entry));
}

// Copies a global-memory clipboard payload into a byte vector. Returns false
// when the handle is missing, empty, or larger than the blob budget.
bool ReadClipboardBlobData(HANDLE handle, std::vector<char>* data) {
    if (handle == nullptr || data == nullptr) {
        return false;
    }
    const size_t size = GlobalSize(handle);
    if (size == 0 || size > kClipboardMaxBlobBytes) {
        return false;
    }
    const void* pointer = GlobalLock(handle);
    if (pointer == nullptr) {
        return false;
    }
    data->assign(static_cast<const char*>(pointer), static_cast<const char*>(pointer) + size);
    GlobalUnlock(handle);
    return true;
}

bool ReadClipboardTextData(HANDLE handle, std::wstring* text) {
    if (handle == nullptr || text == nullptr) {
        return false;
    }
    const wchar_t* data = static_cast<const wchar_t*>(GlobalLock(handle));
    if (data == nullptr) {
        return false;
    }
    // CF_UNICODETEXT is NUL terminated, but GlobalSize bounds the scan in case
    // the producer forgot the terminator.
    const size_t maxLength = GlobalSize(handle) / sizeof(wchar_t);
    size_t length = 0;
    while (length < maxLength && data[length] != L'\0') {
        ++length;
    }
    text->assign(data, length);
    GlobalUnlock(handle);
    return true;
}

// CF_HDROP wraps a DROPFILES header followed by the file list. The paths are
// enumerated with DragQueryFileW, which also copes with long names.
std::vector<std::wstring> ReadClipboardDropFiles(HANDLE handle) {
    std::vector<std::wstring> paths;
    if (handle == nullptr) {
        return paths;
    }
    // A CF_HDROP value *is* an HGLOBAL holding a DROPFILES header plus the path
    // list, and DragQueryFileW expects exactly that handle, not a locked
    // pointer, so the handle is passed through unchanged.
    const HDROP drop = reinterpret_cast<HDROP>(handle);
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    const UINT limit = static_cast<UINT>(std::min<size_t>(count, kClipboardMaxFileCount));
    for (UINT index = 0; index < limit; ++index) {
        const UINT length = DragQueryFileW(drop, index, nullptr, 0);
        if (length == 0) {
            continue;
        }
        std::vector<wchar_t> buffer(static_cast<size_t>(length) + 1);
        if (DragQueryFileW(drop, index, buffer.data(), length + 1) != 0) {
            paths.emplace_back(buffer.data());
        }
    }
    return paths;
}

// Reads the DIB header so the entry can show its pixel size; a raw DIB carries
// no compression/format label beyond the header flags.
void ReadClipboardImageSize(const std::vector<char>& dib, int* width, int* height) {
    if (width == nullptr || height == nullptr) {
        return;
    }
    *width = 0;
    *height = 0;
    if (dib.size() < sizeof(BITMAPINFOHEADER)) {
        return;
    }
    const BITMAPINFOHEADER* header = reinterpret_cast<const BITMAPINFOHEADER*>(dib.data());
    if (header->biSize < sizeof(BITMAPINFOHEADER)) {
        return;
    }
    *width = static_cast<int>(header->biWidth);
    *height = static_cast<int>(header->biHeight < 0 ? -header->biHeight : header->biHeight);
}

// A one-line description shown in the preview pane for non-text entries.
std::wstring BuildClipboardImageSummary(int width, int height, DWORD format) {
    std::wstring summary = L"Image";
    if (width > 0 && height > 0) {
        summary += L" " + std::to_wstring(width) + L"x" + std::to_wstring(height);
    }
    summary += format == CF_DIBV5 ? L" (32-bit DIB)" : L" (DIB)";
    return summary;
}

void StartClipboardPolling() {
    if (g_state.hostWindow == nullptr) {
        return;
    }
    if (g_state.lastClipboardSequenceNumber == 0) {
        // Skip whatever was on the clipboard before the feature started.
        g_state.lastClipboardSequenceNumber = GetClipboardSequenceNumber();
    }
    SetTimer(g_state.hostWindow, kClipboardPollTimerId, kClipboardPollIntervalMs, nullptr);
}

void StopClipboardPolling() {
    if (g_state.hostWindow != nullptr) {
        KillTimer(g_state.hostWindow, kClipboardPollTimerId);
    }
}

// Lower-cased file name of the process that owns the given window, e.g.
// "keepassxc.exe". An empty result means the name could not be determined, in
// which case callers must not treat it as a match.
std::wstring GetProcessImageNameForWindow(HWND window) {
    if (window == nullptr) {
        return L"";
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(window, &processId);
    if (processId == 0) {
        return L"";
    }

    // PROCESS_QUERY_LIMITED_INFORMATION works for elevated processes too, unlike
    // PROCESS_QUERY_INFORMATION.
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (process == nullptr) {
        return L"";
    }

    wchar_t buffer[MAX_PATH * 2] {};
    DWORD size = static_cast<DWORD>(std::size(buffer));
    const bool queried = QueryFullProcessImageNameW(process, 0, buffer, &size) != FALSE;
    CloseHandle(process);
    if (!queried || size == 0) {
        return L"";
    }
    return Lowercase(std::filesystem::path(buffer).filename().wstring());
}

// Process name of the clipboard owner. GetClipboardOwner() returns NULL while
// the source process is still alive, so a handle-based query is only attempted
// when the clipboard is open; the foreground window is used as a fallback
// because that is usually the application the user copied from.
std::wstring GetClipboardSourceProcessName() {
    const HWND owner = GetClipboardOwner();
    if (owner != nullptr) {
        const std::wstring ownerName = GetProcessImageNameForWindow(owner);
        if (!ownerName.empty()) {
            return ownerName;
        }
    }
    return GetProcessImageNameForWindow(GetForegroundWindow());
}

// Glob matching for the ignore list: `*` matches any run of characters, `?`
// matches exactly one. Matching is case-insensitive and works on the bare
// process file name ("keepassxc.exe"), so a pattern rarely needs a full path.
bool MatchesProcessPattern(std::wstring_view name, std::wstring_view pattern) {
    const std::wstring loweredName = Lowercase(name);
    const std::wstring loweredPattern = Lowercase(pattern);

    // Iterative backtracking glob match: no recursion, no regex compile cost.
    size_t nameIndex = 0;
    size_t patternIndex = 0;
    size_t starPatternIndex = std::wstring_view::npos;
    size_t starNameIndex = 0;
    while (nameIndex < loweredName.size()) {
        if (patternIndex < loweredPattern.size() &&
            (loweredPattern[patternIndex] == L'?' || loweredPattern[patternIndex] == loweredName[nameIndex])) {
            ++nameIndex;
            ++patternIndex;
            continue;
        }
        if (patternIndex < loweredPattern.size() && loweredPattern[patternIndex] == L'*') {
            starPatternIndex = patternIndex++;
            starNameIndex = nameIndex;
            continue;
        }
        if (starPatternIndex == std::wstring_view::npos) {
            return false;
        }
        patternIndex = starPatternIndex + 1;
        nameIndex = ++starNameIndex;
    }
    while (patternIndex < loweredPattern.size() && loweredPattern[patternIndex] == L'*') {
        ++patternIndex;
    }
    return patternIndex == loweredPattern.size();
}

// True when the source application is on CLIPBOARD_HISTORY_IGNORE_PROCESSES.
bool IsClipboardSourceIgnored(std::wstring_view processName) {
    if (processName.empty()) {
        return false;
    }
    for (const std::wstring& pattern : g_state.clipboardConfig.ignoredProcesses) {
        if (!pattern.empty() && MatchesProcessPattern(processName, pattern)) {
            return true;
        }
    }
    return false;
}

// True when the copy itself asks clipboard managers not to record it.
bool IsClipboardCaptureExcludedBySource() {
    const UINT excludeFormat = RegisterClipboardFormatW(kClipboardExcludeMonitorFormatName);
    if (excludeFormat != 0 && GetClipboardData(excludeFormat) != nullptr) {
        return true;
    }
    const UINT canIncludeFormat = RegisterClipboardFormatW(kClipboardCanIncludeFormatName);
    if (canIncludeFormat != 0) {
        const HANDLE handle = GetClipboardData(canIncludeFormat);
        if (handle != nullptr) {
            const DWORD* value = static_cast<const DWORD*>(GlobalLock(handle));
            if (value != nullptr) {
                const DWORD allowed = *value;
                GlobalUnlock(handle);
                return allowed == 0;
            }
        }
    }
    return false;
}

// Reads the whole clipboard once and turns it into a history entry. Returns
// false only when the clipboard could not be opened (another process is
// holding it), so the poller can retry that tick instead of skipping the
// payload; a true return with an empty entry means nothing worth storing.
//
// Files win over everything else because Explorer puts CF_HDROP on the
// clipboard together with the file names as text, and the user copied files.
bool CaptureClipboardEntry(ClipboardEntry* entry, std::vector<char>* rtfData, std::vector<char>* imageData) {
    if (entry == nullptr || rtfData == nullptr || imageData == nullptr) {
        return false;
    }
    entry->rtfHash = 0;
    entry->imageHash = 0;
    rtfData->clear();
    imageData->clear();

    if (OpenClipboard(g_state.hostWindow) == FALSE) {
        return false;
    }

    const ClipboardConfig& config = g_state.clipboardConfig;

    // Owner window and the opt-out formats are only readable while the
    // clipboard is open, so both are recorded here and acted on by the poller.
    g_state.clipboardSourceExcluded = IsClipboardCaptureExcludedBySource();
    if (!g_state.clipboardSourceExcluded) {
        g_state.clipboardSourceProcess = GetClipboardSourceProcessName();
    }

    // The clipboard is already open here, so IsClipboardFormatAvailable() (which
    // opens it on its own) must not be used; a missing format simply makes
    // GetClipboardData() return NULL.
    if (config.captureFiles) {
        entry->files = ReadClipboardDropFiles(GetClipboardData(CF_HDROP));
        if (!entry->files.empty()) {
            entry->kind = ClipboardEntryKind::Files;
            CloseClipboard();
            return true;
        }
    }

    if (config.captureImages) {
        // CF_DIBV5 first: it keeps the alpha channel and colour space that a
        // plain CF_DIB conversion would flatten.
        for (const UINT format : { static_cast<UINT>(CF_DIBV5), static_cast<UINT>(CF_DIB) }) {
            if (!ReadClipboardBlobData(GetClipboardData(format), imageData)) {
                continue;
            }
            entry->kind = ClipboardEntryKind::Image;
            entry->imageFormat = format;
            entry->imageHash = HashClipboardBytes(imageData->data(), imageData->size());
            ReadClipboardImageSize(*imageData, &entry->imageWidth, &entry->imageHeight);
            // The summary doubles as the stored text, so an image entry is
            // comparable with itself and readable in the preview pane.
            entry->text = BuildClipboardImageSummary(entry->imageWidth, entry->imageHeight, entry->imageFormat);
            CloseClipboard();
            return true;
        }
    }

    const bool wantsText = config.captureText || config.captureRichText;
    if (wantsText) {
        ReadClipboardTextData(GetClipboardData(CF_UNICODETEXT), &entry->text);
    }

    if (config.captureRichText) {
        // Word, WordPad, and most browsers publish the registered
        // "Rich Text Format" clipboard format alongside plain text.
        const UINT rtfFormat = RegisterClipboardFormatW(kClipboardRtfFormatName);
        if (rtfFormat != 0 &&
            ReadClipboardBlobData(GetClipboardData(rtfFormat), rtfData) && !rtfData->empty()) {
            entry->kind = ClipboardEntryKind::RichText;
            entry->rtfHash = HashClipboardBytes(rtfData->data(), rtfData->size());
        }
    }

    if (entry->kind != ClipboardEntryKind::RichText) {
        entry->kind = ClipboardEntryKind::Text;
    }
    CloseClipboard();
    return true;
}

void PollClipboardForChanges() {
    if (!g_state.clipboardConfig.enabled) {
        return;
    }

    // Reading the clipboard is relatively expensive and holds a global lock,
    // so only do it when Windows reports that its contents changed.
    const DWORD sequenceNumber = GetClipboardSequenceNumber();
    if (sequenceNumber == g_state.lastClipboardSequenceNumber) {
        return;
    }

    ClipboardEntry entry {};
    std::vector<char> rtfData;
    std::vector<char> imageData;
    if (!CaptureClipboardEntry(&entry, &rtfData, &imageData)) {
        return;
    }
    // The sequence number is consumed even when the payload is not worth
    // storing, otherwise every tick would retry the same clipboard.
    g_state.lastClipboardSequenceNumber = sequenceNumber;

    // Source-side opt-outs are checked after the read so the sequence number is
    // still consumed; otherwise every tick would re-read the same clipboard.
    // Both values were captured while the clipboard was open, because
    // GetClipboardOwner() and the opt-out formats are only valid then.
    if (g_state.clipboardSourceExcluded) {
        g_state.clipboardSourceExcluded = false;
        g_state.clipboardSourceProcess.clear();
        AppendHotkeyDebugLog(L"Clipboard capture skipped: the source opted out of clipboard history.");
        return;
    }
    const bool ignored = IsClipboardSourceIgnored(g_state.clipboardSourceProcess);
    if (ignored) {
        AppendHotkeyDebugLog(L"Clipboard capture skipped for ignored process: " + g_state.clipboardSourceProcess);
    }
    g_state.clipboardSourceProcess.clear();
    if (ignored) {
        return;
    }

    const ClipboardEntryKind kind = entry.kind;
    const bool hasText = !entry.text.empty() && (g_state.clipboardConfig.captureText || kind == ClipboardEntryKind::RichText);
    const bool hasRichText = entry.rtfHash != 0 && g_state.clipboardConfig.captureRichText;
    const bool hasImage = entry.imageHash != 0 && g_state.clipboardConfig.captureImages;
    const bool hasFiles = !entry.files.empty() && g_state.clipboardConfig.captureFiles;
    if (!hasText && !hasRichText && !hasImage && !hasFiles) {
        return;
    }
    if (!g_state.clipboardEntries.empty() && ClipboardEntriesMatch(g_state.clipboardEntries.front(), entry)) {
        return;
    }

    StoreClipboardEntry(std::move(entry), rtfData, imageData);
    if (IsWindowVisible(g_state.clipboardWindow) != FALSE) {
        ReloadClipboardHistory();
    }
}

// Collapses newlines/tabs into single spaces for the compact list labels. Only
// a bounded prefix is scanned: rows are repainted often and entries can hold
// hundreds of kilobytes of text.
std::wstring BuildClipboardPreviewText(std::wstring_view text) {
    constexpr size_t scanLimit = kClipboardPreviewLength * 4;
    const std::wstring_view scan = text.size() > scanLimit ? text.substr(0, scanLimit) : text;
    const bool truncated = text.size() > scanLimit;

    std::wstring preview;
    preview.reserve(std::min(scan.size(), kClipboardPreviewLength));
    bool previousWasSpace = false;
    for (const wchar_t ch : scan) {
        const bool isSpace = ch == L'\r' || ch == L'\n' || ch == L'\t' || ch == L' ';
        if (isSpace) {
            if (!previousWasSpace && !preview.empty()) {
                preview.push_back(L' ');
            }
            previousWasSpace = true;
            continue;
        }
        previousWasSpace = false;
        preview.push_back(ch);
        if (preview.size() >= kClipboardPreviewLength) {
            break;
        }
    }
    preview = Trim(preview);
    if (preview.empty()) {
        return L"(whitespace only)";
    }
    if (preview.size() >= kClipboardPreviewLength || truncated) {
        preview.resize(std::min(preview.size(), kClipboardPreviewLength));
        preview += L"...";
    }
    return preview;
}

// Badge shown in front of every list row, so the kind is obvious while cycling.
const wchar_t* ClipboardEntryBadge(ClipboardEntryKind kind) {
    switch (kind) {
    case ClipboardEntryKind::RichText:
        return L"[RTF]";
    case ClipboardEntryKind::Image:
        return L"[IMG]";
    case ClipboardEntryKind::Files:
        return L"[FILE]";
    case ClipboardEntryKind::Text:
    default:
        return L"[TEXT]";
    }
}

// One-line label for a list row: a kind badge plus a short description of the
// payload (file count, image size, collapsed text).
std::wstring BuildClipboardEntryLabel(const ClipboardEntry& entry) {
    std::wstring label = ClipboardEntryBadge(entry.kind);
    label += L" ";

    switch (entry.kind) {
    case ClipboardEntryKind::Files: {
        if (entry.files.empty()) {
            return label + L"(no files)";
        }
        const std::wstring firstName = std::filesystem::path(entry.files.front()).filename().wstring();
        label += firstName.empty() ? entry.files.front() : firstName;
        if (entry.files.size() > 1) {
            label += L" +" + std::to_wstring(entry.files.size() - 1) + L" more";
        }
        return label;
    }
    case ClipboardEntryKind::Image: {
        std::wstring summary = L"Image";
        if (entry.imageWidth > 0 && entry.imageHeight > 0) {
            summary += L" " + std::to_wstring(entry.imageWidth) + L"x" + std::to_wstring(entry.imageHeight);
        }
        return label + summary;
    }
    case ClipboardEntryKind::RichText:
    case ClipboardEntryKind::Text:
    default:
        if (entry.text.empty()) {
            return entry.kind == ClipboardEntryKind::RichText ? label + L"(rich text)" : label + L"(empty)";
        }
        return label + BuildClipboardPreviewText(entry.text);
    }
}

// Multi-line description for the preview pane below the list.
std::wstring BuildClipboardEntryDescription(const ClipboardEntry& entry) {
    switch (entry.kind) {
    case ClipboardEntryKind::Files: {
        std::wstring description = entry.files.size() == 1
            ? L"1 file\r\n"
            : std::to_wstring(entry.files.size()) + L" files\r\n";
        size_t shown = 0;
        for (const std::wstring& path : entry.files) {
            if (shown >= 6) {
                description += L"...";
                break;
            }
            description += path;
            description += L"\r\n";
            ++shown;
        }
        return Trim(description);
    }
    case ClipboardEntryKind::Image:
        return BuildClipboardImageSummary(entry.imageWidth, entry.imageHeight, entry.imageFormat) +
            L"\r\nStored as a raw device-independent bitmap; pasting restores it as an image.";
    case ClipboardEntryKind::RichText: {
        std::wstring description = L"Rich text (RTF)";
        if (!entry.text.empty()) {
            std::wstring plain = entry.text;
            if (plain.size() > kClipboardPreviewPopupLimit) {
                plain.resize(kClipboardPreviewPopupLimit);
                plain += L"...";
            }
            description += L"\r\n\r\n" + plain;
        }
        return description;
    }
    case ClipboardEntryKind::Text:
    default: {
        std::wstring text = entry.text;
        if (text.size() > kClipboardPreviewPopupLimit) {
            text.resize(kClipboardPreviewPopupLimit);
            text += L"...";
        }
        return text;
    }
    }
}

void MoveClipboardSelection(int delta) {
    if (g_state.clipboardList == nullptr) {
        return;
    }
    const LRESULT count = SendMessageW(g_state.clipboardList, LB_GETCOUNT, 0, 0);
    if (count <= 0) {
        return;
    }

    const LRESULT previousSelection = SendMessageW(g_state.clipboardList, LB_GETCURSEL, 0, 0);
    LRESULT selected = previousSelection;
    if (selected == LB_ERR) {
        // Nothing selected yet: land on the first entry regardless of direction.
        selected = 0;
    } else {
        selected += delta;
        if (selected < 0) {
            selected = 0;
        }
        if (selected >= count) {
            selected = count - 1;
        }
    }
    SendMessageW(g_state.clipboardList, LB_SETCURSEL, static_cast<WPARAM>(selected), 0);

    // Keep the selection visible while the hotkey walks through the list. An
    // owner-drawn listbox does not scroll itself when LB_SETCURSEL is used.
    RECT listRect {};
    GetClientRect(g_state.clipboardList, &listRect);
    const LRESULT measuredItemHeight = SendMessageW(g_state.clipboardList, LB_GETITEMHEIGHT, 0, 0);
    const int itemHeight = measuredItemHeight > 0 ? static_cast<int>(measuredItemHeight) : std::max(1, ClipboardListItemHeight());
    const LRESULT pageSize = std::max<LRESULT>(1, (listRect.bottom - listRect.top) / itemHeight);
    const LRESULT topIndex = SendMessageW(g_state.clipboardList, LB_GETTOPINDEX, 0, 0);
    if (selected < topIndex) {
        SendMessageW(g_state.clipboardList, LB_SETTOPINDEX, static_cast<WPARAM>(selected), 0);
    } else if (selected >= topIndex + pageSize) {
        SendMessageW(g_state.clipboardList, LB_SETTOPINDEX, static_cast<WPARAM>(std::max<LRESULT>(0, selected - pageSize + 1)), 0);
    }

    // Only the two affected rows need repainting; rows are fully painted by
    // DrawClipboardListItem, so no background erase is needed.
    const auto invalidateRow = [](LRESULT row) {
        if (row < 0) {
            return;
        }
        RECT rowRect {};
        const LRESULT firstVisible = SendMessageW(g_state.clipboardList, LB_GETTOPINDEX, 0, 0);
        if (row < firstVisible) {
            return;
        }
        if (SendMessageW(g_state.clipboardList, LB_GETITEMRECT, static_cast<WPARAM>(row), reinterpret_cast<LPARAM>(&rowRect)) != LB_ERR) {
            InvalidateRect(g_state.clipboardList, &rowRect, FALSE);
        }
    };
    if (previousSelection != LB_ERR) {
        invalidateRow(previousSelection);
    }
    invalidateRow(selected);
    UpdateClipboardPreview();
}

void SelectFirstClipboardEntry() {
    if (g_state.clipboardList == nullptr) {
        return;
    }
    if (SendMessageW(g_state.clipboardList, LB_GETCOUNT, 0, 0) <= 0) {
        return;
    }
    SendMessageW(g_state.clipboardList, LB_SETCURSEL, 0, 0);
    SendMessageW(g_state.clipboardList, LB_SETTOPINDEX, 0, 0);
    InvalidateRect(g_state.clipboardList, nullptr, FALSE);
    UpdateClipboardPreview();
}

std::optional<size_t> GetSelectedClipboardEntryIndex() {
    if (g_state.clipboardList == nullptr) {
        return std::nullopt;
    }
    const LRESULT selected = SendMessageW(g_state.clipboardList, LB_GETCURSEL, 0, 0);
    if (selected == LB_ERR) {
        return std::nullopt;
    }
    const LRESULT itemIndex = SendMessageW(g_state.clipboardList, LB_GETITEMDATA, static_cast<WPARAM>(selected), 0);
    if (itemIndex == LB_ERR || static_cast<size_t>(itemIndex) >= g_state.clipboardEntries.size()) {
        return std::nullopt;
    }
    return static_cast<size_t>(itemIndex);
}

void UpdateClipboardPreview() {
    if (g_state.clipboardPreview == nullptr) {
        return;
    }

    const std::optional<size_t> index = GetSelectedClipboardEntryIndex();
    if (!index) {
        std::wstring message;
        if (g_state.clipboardEntries.empty()) {
            message = L"Clipboard history is empty. Copy text, images, rich text, or files to start collecting entries.";
        } else if (g_state.clipboardFilterActive) {
            message = L"No entry matches the filter. Press Esc to clear it.";
        }
        SetWindowTextW(g_state.clipboardPreview, message.c_str());
        return;
    }


    const std::wstring description = BuildClipboardEntryDescription(g_state.clipboardEntries[*index]);
    SetWindowTextW(g_state.clipboardPreview, description.c_str());
}

// Text that the progressive filter searches: the list label (which already
// contains the kind badge and a collapsed preview), the file paths, and the
// long text behind the label. Searching the full text matters for entries whose
// match is beyond the 24-character preview.
std::wstring BuildClipboardSearchHaystack(const ClipboardEntry& entry) {
    std::wstring haystack = BuildClipboardEntryLabel(entry);
    if (!entry.text.empty()) {
        haystack += L"\n";
        haystack += entry.text;
    }
    for (const std::wstring& path : entry.files) {
        haystack += L"\n";
        haystack += path;
    }
    return Lowercase(haystack);
}

// Progressive filter: every whitespace separated token must appear as a
// case-insensitive substring of the entry. Substring (not fuzzy) matching keeps
// the result predictable while typing: a subsequence match would happily match
// "report" inside "hello world from notepad", which is not what a filter should
// do. An empty query clears the filter so every entry shows again.
void RebuildClipboardFilter() {
    g_state.clipboardFilteredIndexes.clear();
    g_state.clipboardFilterActive = false;
    if (g_state.clipboardSearch == nullptr) {
        return;
    }

    const std::wstring query = Trim(GetControlText(g_state.clipboardSearch));
    if (query.empty()) {
        return;
    }

    const std::vector<std::wstring> tokens = SplitQueryTokens(Lowercase(query));
    if (tokens.empty()) {
        return;
    }

    g_state.clipboardFilterActive = true;
    for (size_t index = 0; index < g_state.clipboardEntries.size(); ++index) {
        const std::wstring haystack = BuildClipboardSearchHaystack(g_state.clipboardEntries[index]);
        const bool matchesAll = std::all_of(
            tokens.begin(),
            tokens.end(),
            [&haystack](const std::wstring& token) {
                return haystack.find(token) != std::wstring::npos;
            });
        if (matchesAll) {
            g_state.clipboardFilteredIndexes.push_back(index);
        }
    }
}

// Number of rows the list should show right now (filtered or not).
size_t GetVisibleClipboardRowCount() {
    return g_state.clipboardFilterActive ? g_state.clipboardFilteredIndexes.size() : g_state.clipboardEntries.size();
}

// Maps a listbox row back to the entry index in clipboardEntries.
std::optional<size_t> ClipboardRowToEntryIndex(size_t row) {
    if (g_state.clipboardFilterActive) {
        if (row >= g_state.clipboardFilteredIndexes.size()) {
            return std::nullopt;
        }
        return g_state.clipboardFilteredIndexes[row];
    }
    if (row >= g_state.clipboardEntries.size()) {
        return std::nullopt;
    }
    return row;
}

// Reverse of ClipboardRowToEntryIndex: where an entry is shown right now, or
// nullopt when the current filter hides it.
std::optional<size_t> ClipboardEntryIndexToRow(size_t entryIndex) {
    if (!g_state.clipboardFilterActive) {
        return entryIndex < g_state.clipboardEntries.size()
            ? std::optional<size_t>(entryIndex)
            : std::nullopt;
    }
    const auto found = std::find(
        g_state.clipboardFilteredIndexes.begin(),
        g_state.clipboardFilteredIndexes.end(),
        entryIndex);
    if (found == g_state.clipboardFilteredIndexes.end()) {
        return std::nullopt;
    }
    return static_cast<size_t>(std::distance(g_state.clipboardFilteredIndexes.begin(), found));
}

void ReloadClipboardHistory() {
    ResetClipboardThumbnailCache();
    if (g_state.clipboardList == nullptr) {
        return;
    }

    RebuildClipboardFilter();

    const LRESULT previousSelection = SendMessageW(g_state.clipboardList, LB_GETCURSEL, 0, 0);
    SendMessageW(g_state.clipboardList, WM_SETREDRAW, FALSE, 0);
    SendMessageW(g_state.clipboardList, LB_RESETCONTENT, 0, 0);

    const size_t rowCount = GetVisibleClipboardRowCount();
    for (size_t row = 0; row < rowCount; ++row) {
        const std::optional<size_t> entryIndex = ClipboardRowToEntryIndex(row);
        if (!entryIndex) {
            continue;
        }
        const std::wstring label = BuildClipboardEntryLabel(g_state.clipboardEntries[*entryIndex]);
        const LRESULT inserted = SendMessageW(g_state.clipboardList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        if (inserted >= 0) {
            SendMessageW(g_state.clipboardList, LB_SETITEMDATA, static_cast<WPARAM>(inserted), static_cast<LPARAM>(*entryIndex));
        }
    }

    const LRESULT count = SendMessageW(g_state.clipboardList, LB_GETCOUNT, 0, 0);
    if (count > 0) {
        LRESULT selection = previousSelection;
        if (selection == LB_ERR || selection >= count) {
            selection = 0;
        }
        SendMessageW(g_state.clipboardList, LB_SETCURSEL, static_cast<WPARAM>(selection), 0);
    }

    // Image entries make every row taller, so the height is re-pushed and the
    // popup re-laid out whenever the content (or the fonts) change.
    const int itemHeight = ClipboardListItemHeight();
    const LRESULT currentHeight = SendMessageW(g_state.clipboardList, LB_GETITEMHEIGHT, 0, 0);
    if (currentHeight <= 0 || static_cast<int>(currentHeight) != itemHeight) {
        SendMessageW(g_state.clipboardList, LB_SETITEMHEIGHT, 0, static_cast<LPARAM>(itemHeight));
        if (IsWindowVisible(g_state.clipboardWindow) != FALSE) {
            LayoutClipboardWindow();
        }
    }

    SendMessageW(g_state.clipboardList, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_state.clipboardList, nullptr, TRUE);
    UpdateClipboardPreview();
}

void ApplyClipboardFonts() {
    if (g_state.clipboardFont != nullptr) {
        DeleteObject(g_state.clipboardFont);
        g_state.clipboardFont = nullptr;
    }
    if (g_state.clipboardSelectedFont != nullptr) {
        DeleteObject(g_state.clipboardSelectedFont);
        g_state.clipboardSelectedFont = nullptr;
    }
    if (g_state.clipboardPreviewFont != nullptr) {
        DeleteObject(g_state.clipboardPreviewFont);
        g_state.clipboardPreviewFont = nullptr;
    }

    g_state.clipboardFont = CreateConfiguredUiFont(
        g_state.dpi,
        g_state.launcherAppearance.resultFontFamily,
        g_state.launcherAppearance.resultFontPointSize);
    // Semi-bold variant for the selected row; the list is owner-drawn, so the
    // control font itself is only used for measuring.
    g_state.clipboardSelectedFont = CreateConfiguredUiFont(
        g_state.dpi,
        g_state.launcherAppearance.resultFontFamily,
        g_state.launcherAppearance.resultFontPointSize,
        true);
    const int previewPointSize = g_state.launcherAppearance.resultFontPointSize > 0
        ? std::max(6, g_state.launcherAppearance.resultFontPointSize - 2)
        : 9;
    g_state.clipboardPreviewFont = CreateConfiguredUiFont(
        g_state.dpi,
        g_state.launcherAppearance.resultFontFamily,
        previewPointSize);

    ApplyFont(g_state.clipboardList, g_state.clipboardFont);
    ApplyFont(g_state.clipboardSearch, g_state.clipboardFont);
    ApplyFont(g_state.clipboardPreview, g_state.clipboardPreviewFont);
    ApplyFont(g_state.clipboardHint, g_state.clipboardPreviewFont);
    if (g_state.clipboardHint != nullptr) {
        // Depends on the configured hotkey, so it is rebuilt with the fonts.
        SetWindowTextW(g_state.clipboardHint, BuildClipboardHintText().c_str());
    }

    // Fixed-height owner-draw list: one height applies to every row, but it has
    // to be pushed again after a font/DPI change.
    if (g_state.clipboardList != nullptr) {
        SendMessageW(g_state.clipboardList, LB_SETITEMHEIGHT, 0, static_cast<LPARAM>(ClipboardListItemHeight()));
    }
}

// SetForegroundWindow can be refused because of the foreground lock; attaching
// to the current foreground thread first lifts that restriction. Callers retry
// on a timer, because detaching again may hand the foreground back.
bool ForceForegroundWindow(HWND window) {
    if (window == nullptr) {
        return false;
    }
    if (GetForegroundWindow() == window) {
        return true;
    }

    const HWND foreground = GetForegroundWindow();
    const DWORD foregroundThread = foreground != nullptr ? GetWindowThreadProcessId(foreground, nullptr) : 0;
    const DWORD currentThread = GetCurrentThreadId();
    const bool attached = foregroundThread != 0 && foregroundThread != currentThread &&
        AttachThreadInput(currentThread, foregroundThread, TRUE) != FALSE;

    BringWindowToTop(window);
    SetForegroundWindow(window);
    SetActiveWindow(window);

    if (attached) {
        AttachThreadInput(currentThread, foregroundThread, FALSE);
    }
    return GetForegroundWindow() == window;
}

// Blends overlay into base, overlayWeightPercent percent of the way (0..100).
COLORREF BlendColor(COLORREF base, COLORREF overlay, int overlayWeightPercent) {
    const int weight = std::clamp(overlayWeightPercent, 0, 100);
    const auto mix = [weight](int from, int to) {
        return static_cast<int>((from * (100 - weight) + to * weight) / 100);
    };
    return RGB(
        mix(GetRValue(base), GetRValue(overlay)),
        mix(GetGValue(base), GetGValue(overlay)),
        mix(GetBValue(base), GetBValue(overlay)));
}

// Number of lines BuildClipboardHintText() produces: two action lines plus the
// cycling line when a clipboard hotkey is configured.
int ClipboardHintLineCount() {
    return g_state.clipboardConfig.hotkey.vk == 0U ? 2 : 3;
}

// Help text under the list. The first line documents the hotkey cycling when a
// clipboard hotkey is configured.
std::wstring BuildClipboardHintText() {
    // Two action lines: the paste/copy keys first, the destructive keys second.
    const std::wstring actions =
        L"Enter / double-click paste    Shift+Enter paste as text (file contents for files)\r\n"
        L"Ctrl+C copy    Ctrl+E edit in EDITOR    Type to filter    Space / star pins    Del remove    Esc no paste";
    if (g_state.clipboardConfig.hotkey.vk == 0U) {
        return actions;
    }

    // Describe the two modes: a quick tap keeps the popup for Enter, while
    // walking the selection (or holding the chord) pastes on release.
    std::wstring cycling = L"Tap " + FormatHotkeyForDisplay(g_state.clipboardConfig.hotkey) + L" again to step down";
    if (ClipboardUpHotkeyAvailable()) {
        cycling += L", " + FormatHotkeyForDisplay(MakeClipboardUpHotkey()) + L" to step up";
    }
    cycling += L"; then release pastes. A quick tap keeps the window for Enter";
    return cycling + L"\r\n" + actions;
}

// Owner-drawn rows: fixed height across the whole list. Image entries get a
// taller row so their thumbnail stays legible; the height is pushed to the
// listbox again whenever the history content changes.
int ClipboardListItemHeight() {
    const int textHeight = MeasureFontTextHeight(g_state.clipboardFont);
    int height = std::max(Scale(34), textHeight + Scale(16));
    const bool hasImage = std::any_of(
        g_state.clipboardEntries.begin(),
        g_state.clipboardEntries.end(),
        [](const ClipboardEntry& entry) { return entry.kind == ClipboardEntryKind::Image; });
    if (hasImage) {
        height = std::max(height, Scale(52));
    }
    return height;
}

// Square box reserved for the star button at the right end of a row.
RECT ClipboardStarRectForRow(const RECT& row) {
    const int edge = Scale(20);
    const int rightPadding = Scale(10);
    const int top = row.top + ((row.bottom - row.top) - edge) / 2;
    RECT starRect {};
    starRect.right = row.right - rightPadding;
    starRect.left = starRect.right - edge;
    starRect.top = top;
    starRect.bottom = top + edge;
    return starRect;
}

// Draws a five-pointed star. Hollow (outlined, unfilled) means "not pinned yet",
// filled means pinned. Both states use the same geometry so the click target and
// the visible shape always agree.
void DrawClipboardStar(HDC dc, const RECT& starRect, bool starred, COLORREF strokeColor, COLORREF fillColor) {
    if (dc == nullptr) {
        return;
    }

    const double centerX = (starRect.left + starRect.right) / 2.0;
    const double centerY = (starRect.top + starRect.bottom) / 2.0;
    const double outerRadius = (starRect.right - starRect.left) / 2.0 - Scale(1);
    if (outerRadius <= 1.0) {
        return;
    }
    // A classic five-pointed star has an inner/outer radius ratio of about 0.382.
    const double innerRadius = outerRadius * 0.42;

    // Ten vertices, outer and inner alternating, starting at the top point.
    std::array<POINT, 10> points {};
    for (size_t index = 0; index < points.size(); ++index) {
        const double angle = -3.14159265358979323846 / 2.0 + static_cast<double>(index) * 3.14159265358979323846 / 5.0;
        const double radius = (index % 2 == 0) ? outerRadius : innerRadius;
        points[index].x = static_cast<LONG>(centerX + radius * std::cos(angle));
        points[index].y = static_cast<LONG>(centerY + radius * std::sin(angle));
    }

    HPEN pen = CreatePen(PS_SOLID, std::max(1, Scale(1)), strokeColor);
    HBRUSH brush = nullptr;
    if (starred) {
        brush = CreateSolidBrush(fillColor);
    } else {
        // Hollow star: no fill, so only the outline is painted.
        brush = static_cast<HBRUSH>(GetStockObject(NULL_BRUSH));
    }
    if (pen == nullptr || brush == nullptr) {
        if (pen != nullptr) {
            DeleteObject(pen);
        }
        if (brush != nullptr && brush != GetStockObject(NULL_BRUSH)) {
            DeleteObject(brush);
        }
        return;
    }

    const HGDIOBJ oldPen = SelectObject(dc, pen);
    const HGDIOBJ oldBrush = SelectObject(dc, brush);
    const int oldFillMode = SetPolyFillMode(dc, WINDING);
    Polygon(dc, points.data(), static_cast<int>(points.size()));
    SetPolyFillMode(dc, oldFillMode);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);

    if (brush != GetStockObject(NULL_BRUSH)) {
        DeleteObject(brush);
    }
    DeleteObject(pen);
}

// Flips the star of one entry, re-sorts the list and persists the change.
void ToggleClipboardEntryStar(size_t index) {
    if (index >= g_state.clipboardEntries.size()) {
        return;
    }
    g_state.clipboardEntries[index].starred = !g_state.clipboardEntries[index].starred;

    // Remember the toggled entry so the reload below keeps the selection on it
    // instead of jumping to whatever row happened to be selected before.
    const ClipboardEntry toggled = g_state.clipboardEntries[index];
    SortClipboardEntries();
    SaveClipboardEntriesToFile(false);

    const auto newIndex = std::find_if(
        g_state.clipboardEntries.begin(),
        g_state.clipboardEntries.end(),
        [&toggled](const ClipboardEntry& candidate) { return ClipboardEntriesMatch(candidate, toggled); });
    const size_t newEntryIndex = newIndex == g_state.clipboardEntries.end()
        ? 0
        : static_cast<size_t>(std::distance(g_state.clipboardEntries.begin(), newIndex));

    // Reloading rebuilds the (possibly filtered) rows, so the row to select is
    // looked up afterwards from the entry index rather than reused directly.
    ReloadClipboardHistory();
    if (g_state.clipboardList != nullptr) {
        const std::optional<size_t> newRow = ClipboardEntryIndexToRow(newEntryIndex);
        const LRESULT row = newRow ? static_cast<LRESULT>(*newRow) : 0;
        SendMessageW(g_state.clipboardList, LB_SETCURSEL, static_cast<WPARAM>(row), 0);
        SendMessageW(g_state.clipboardList, LB_SETTOPINDEX, static_cast<WPARAM>(row), 0);
        InvalidateRect(g_state.clipboardList, nullptr, FALSE);
        UpdateClipboardPreview();
    }
}

// Subclass for the history search box. Typing filters the list on every change
// (via EN_CHANGE in the parent), so this only has to route the navigation keys
// the list itself would otherwise never see.
LRESULT CALLBACK ClipboardSearchProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_SETFOCUS) {
        SetEnglishImeForWindow(window);
    }
    if (message == WM_KEYDOWN) {
        if (wParam == VK_ESCAPE) {
            // Esc in the search box clears it first; a second Esc closes the
            // popup, which is what the user expects after typing a query.
            if (!GetControlText(window).empty()) {
                SetWindowTextW(window, L"");
                return 0;
            }
            DismissClipboardHistoryWithoutPaste();
            return 0;
        }
        if (wParam == VK_DOWN || wParam == VK_UP) {
            // Move into the list and keep the query, so the filtered view stays.
            SetFocus(g_state.clipboardList);
            if (g_state.clipboardList != nullptr) {
                const LRESULT count = SendMessageW(g_state.clipboardList, LB_GETCOUNT, 0, 0);
                if (count > 0 && SendMessageW(g_state.clipboardList, LB_GETCURSEL, 0, 0) == LB_ERR) {
                    SendMessageW(g_state.clipboardList, LB_SETCURSEL, 0, 0);
                    UpdateClipboardPreview();
                }
            }
            return 0;
        }
        if (wParam == VK_TAB) {
            if (g_state.clipboardList != nullptr) {
                SetFocus(g_state.clipboardList);
            }
            return 0;
        }
        if (wParam == VK_RETURN) {
            // Enter in the search box pastes the first (best) match, matching
            // the list's Enter; Shift+Enter applies the text variant there too.
            const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const LRESULT count = g_state.clipboardList != nullptr
                ? SendMessageW(g_state.clipboardList, LB_GETCOUNT, 0, 0)
                : 0;
            if (count > 0) {
                SendMessageW(g_state.clipboardList, LB_SETCURSEL, 0, 0);
                UpdateClipboardPreview();
                if (g_state.clipboardCycleActive) {
                    // Same deferral as the list: the chord's release pastes.
                    g_state.clipboardCyclePasteRequest = shiftDown ? 2 : 1;
                    g_state.clipboardCycleLastPressTick = GetTickCount64();
                    return 0;
                }
                CancelClipboardCycleSequence();
                if (shiftDown) {
                    PasteSelectedClipboardEntryAsText();
                } else {
                    PasteSelectedClipboardEntry();
                }
            }
            return 0;
        }
        if (wParam == 'C' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
            // Ctrl+C in the filter box copies the first match without pasting.
            const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (g_state.clipboardList != nullptr) {
                SendMessageW(g_state.clipboardList, LB_SETCURSEL, 0, 0);
            }
            CancelClipboardCycleSequence();
            CopySelectedClipboardEntry(shiftDown);
            return 0;
        }
        if (g_state.clipboardConfig.editHotkeyEnabled &&
            g_state.clipboardConfig.editHotkey.vk != 0U &&
            wParam == g_state.clipboardConfig.editHotkey.vk &&
            AreHotkeyModifiersPressed(g_state.clipboardConfig.editHotkey.modifiers)) {
            // The same chord from the filter box edits the first match.
            if (g_state.clipboardList != nullptr && SendMessageW(g_state.clipboardList, LB_GETCOUNT, 0, 0) > 0) {
                SendMessageW(g_state.clipboardList, LB_SETCURSEL, 0, 0);
            }
            CancelClipboardCycleSequence();
            EditSelectedClipboardEntry();
            return 0;
        }
    }
    return CallWindowProcW(g_state.clipboardSearchProc, window, message, wParam, lParam);
}

// Draws one history row: a separator line between entries, a filled highlight
// with a left accent bar for the selected row.
void DrawClipboardListItem(const DRAWITEMSTRUCT& draw) {
    if (draw.hDC == nullptr) {
        return;
    }

    // itemID is (UINT)-1 when the listbox draws an empty-area focus indicator
    // instead of an entry.
    const bool hasEntry =
        draw.itemID != static_cast<UINT>(-1) &&
        static_cast<size_t>(draw.itemData) < g_state.clipboardEntries.size();
    const size_t itemIndex = hasEntry ? static_cast<size_t>(draw.itemData) : size_t {0};
    const bool selected = (draw.itemState & ODS_SELECTED) != 0;
    const COLORREF background = g_state.launcherAppearance.backgroundColor;
    const COLORREF textColor = selected ? RGB(255, 255, 255) : g_state.launcherAppearance.textColor;
    const COLORREF selectedBackground = g_state.launcherAppearance.accentColor;

    RECT row = draw.rcItem;
    const HBRUSH backgroundBrush = CreateSolidBrush(
        selected ? selectedBackground : BlendColor(background, g_state.launcherAppearance.searchBackgroundColor, 55));
    if (backgroundBrush != nullptr) {
        FillRect(draw.hDC, &row, backgroundBrush);
        DeleteObject(backgroundBrush);
    }

    if (selected) {
        // Left accent bar makes the selected row unmistakable.
        RECT accentBar = row;
        accentBar.right = accentBar.left + Scale(4);
        const HBRUSH accentBrush = CreateSolidBrush(BlendColor(selectedBackground, RGB(255, 255, 255), 35));
        if (accentBrush != nullptr) {
            FillRect(draw.hDC, &accentBar, accentBrush);
            DeleteObject(accentBrush);
        }
    } else if (hasEntry && itemIndex + 1 < g_state.clipboardEntries.size()) {
        // Separator between entries (but not under the last one).
        const HPEN separatorPen = CreatePen(PS_SOLID, 1, g_state.launcherAppearance.borderColor);
        if (separatorPen != nullptr) {
            const HGDIOBJ oldPen = SelectObject(draw.hDC, separatorPen);
            MoveToEx(draw.hDC, row.left, row.bottom - 1, nullptr);
            LineTo(draw.hDC, row.right, row.bottom - 1);
            SelectObject(draw.hDC, oldPen);
            DeleteObject(separatorPen);
        }
    }

    // No ODS_FOCUS rectangle: the filled highlight, the accent bar and the
    // bold font already make the selected row unmistakable.

    if (!hasEntry) {
        return;
    }

    HFONT font = selected ? g_state.clipboardSelectedFont : g_state.clipboardFont;
    if (font == nullptr) {
        font = g_state.clipboardFont;
    }
    const HGDIOBJ oldFont = font != nullptr ? SelectObject(draw.hDC, font) : nullptr;
    const int oldBkMode = SetBkMode(draw.hDC, TRANSPARENT);
    const COLORREF oldTextColor = SetTextColor(draw.hDC, textColor);

    const ClipboardEntry& entry = g_state.clipboardEntries[itemIndex];
    const RECT starRect = ClipboardStarRectForRow(row);

    RECT textRect = row;
    textRect.left += Scale(14);
    // The star button owns the right end of every row; the rank hint of the
    // selected row sits just inside it.
    textRect.right = starRect.left - Scale(6);
    // Thumbnail for image entries, drawn between the accent bar and the label.
    if (entry.kind == ClipboardEntryKind::Image) {
        const int thumbEdge = row.bottom - row.top - Scale(8);
        RECT thumbRect { textRect.left, row.top + Scale(4), textRect.left + thumbEdge, row.top + Scale(4) + thumbEdge };
        if (DrawClipboardImageThumbnail(draw.hDC, entry, thumbRect)) {
            textRect.left = thumbRect.right + Scale(10);
        }
    }

    // The star paints its own column, so the label never overlaps it.
    RECT labelRect = textRect;
    if (selected) {
        // Rank hint left of the star, so the order is obvious while cycling.
        const std::wstring rank = L"#" + std::to_wstring(itemIndex + 1);
        RECT rankRect = textRect;
        rankRect.left = rankRect.right - Scale(40);
        labelRect.right = rankRect.left - Scale(6);
        SetTextColor(draw.hDC, BlendColor(selectedBackground, RGB(255, 255, 255), 70));
        DrawTextW(draw.hDC, rank.c_str(), static_cast<int>(rank.size()), &rankRect, DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_NOPREFIX);
        SetTextColor(draw.hDC, textColor);
    }

    const std::wstring label = BuildClipboardEntryLabel(entry);
    DrawTextW(draw.hDC, label.c_str(), static_cast<int>(label.size()), &labelRect, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);

    // Star: filled when pinned, hollow outline otherwise.
    const COLORREF starStroke = selected
        ? BlendColor(selectedBackground, RGB(255, 255, 255), 85)
        : g_state.launcherAppearance.subtleTextColor;
    const COLORREF starFill = selected
        ? RGB(255, 255, 255)
        : g_state.launcherAppearance.accentColor;
    DrawClipboardStar(draw.hDC, starRect, entry.starred, starStroke, starFill);

    SetTextColor(draw.hDC, oldTextColor);
    SetBkMode(draw.hDC, oldBkMode);
    if (oldFont != nullptr) {
        SelectObject(draw.hDC, oldFont);
    }
}

// Loads a history image into an HBITMAP for the row thumbnail. The blob is a
// raw DIB (the CF_DIB layout), which CreateDIBitmap can consume directly. When
// the DIB is taller than the thumbnail box the bitmap is stretched on draw.
// Byte offset of the pixel bits inside a packed DIB, and how many bytes the
// header/palette/mask block occupies. Both are needed to hand the DIB to
// CreateDIBitmap with a correctly shaped BITMAPINFO.
// Re-packs a packed DIB that uses a V4/V5 header into the 40-byte
// BITMAPINFOHEADER layout that CF_DIB consumers understand. The pixel bits are
// copied unchanged; only the header, masks, and palette are laid out anew.
std::vector<char> ConvertClipboardDibToBitmapInfoHeader(const std::vector<char>& dib) {
    std::vector<char> result;
    if (dib.size() < sizeof(BITMAPV5HEADER)) {
        return result;
    }

    const BITMAPV5HEADER* source = reinterpret_cast<const BITMAPV5HEADER*>(dib.data());
    if (source->bV5Size < sizeof(BITMAPINFOHEADER) || source->bV5Width <= 0 || source->bV5BitCount == 0) {
        return result;
    }
    const size_t sourceHeaderBytes = ClipboardDibHeaderBytes(dib);
    if (sourceHeaderBytes == 0) {
        return result;
    }

    BITMAPINFOHEADER header {};
    header.biSize = sizeof(BITMAPINFOHEADER);
    header.biWidth = source->bV5Width;
    header.biHeight = source->bV5Height;
    header.biPlanes = source->bV5Planes;
    header.biBitCount = source->bV5BitCount;
    header.biCompression = source->bV5Compression;
    header.biSizeImage = source->bV5SizeImage;
    header.biXPelsPerMeter = source->bV5XPelsPerMeter;
    header.biYPelsPerMeter = source->bV5YPelsPerMeter;
    header.biClrUsed = source->bV5ClrUsed;
    header.biClrImportant = source->bV5ClrImportant;

    // A V5 header carries the colour masks inline; the 40-byte layout expects
    // them right after the header instead, so the compression flag is kept and
    // the masks are appended below.
    result.resize(sizeof(BITMAPINFOHEADER), 0);
    std::memcpy(result.data(), &header, sizeof(header));

    if (header.biCompression == BI_BITFIELDS && header.biBitCount >= 16) {
        const DWORD masks[3] = { source->bV5RedMask, source->bV5GreenMask, source->bV5BlueMask };
        const char* maskBytes = reinterpret_cast<const char*>(masks);
        result.insert(result.end(), maskBytes, maskBytes + sizeof(masks));
    } else if (header.biBitCount <= 8) {
        const size_t paletteEntries = header.biClrUsed != 0
            ? static_cast<size_t>(header.biClrUsed)
            : (static_cast<size_t>(1) << header.biBitCount);
        const size_t paletteBytes = paletteEntries * sizeof(RGBQUAD);
        if (sourceHeaderBytes < sizeof(BITMAPV5HEADER) + paletteBytes) {
            result.clear();
            return result;
        }
        result.insert(
            result.end(),
            dib.begin() + static_cast<ptrdiff_t>(sizeof(BITMAPV5HEADER)),
            dib.begin() + static_cast<ptrdiff_t>(sizeof(BITMAPV5HEADER) + paletteBytes));
    }

    // Everything after the source header block is the pixel data (plus any
    // trailing colour profile, which loose CF_DIB readers ignore).
    result.insert(result.end(), dib.begin() + static_cast<ptrdiff_t>(sourceHeaderBytes), dib.end());
    return result;
}

size_t ClipboardDibHeaderBytes(const std::vector<char>& dib) {
    if (dib.size() < sizeof(BITMAPINFOHEADER)) {
        return 0;
    }
    const BITMAPINFOHEADER* header = reinterpret_cast<const BITMAPINFOHEADER*>(dib.data());
    if (header->biSize < sizeof(BITMAPINFOHEADER) || header->biSize > dib.size() || header->biWidth <= 0) {
        return 0;
    }
    if (header->biHeight == 0) {
        return 0;
    }

    size_t offset = header->biSize;
    if (header->biBitCount <= 8) {
        // A palette follows the header; biClrUsed overrides the implied size.
        const size_t paletteEntries = header->biClrUsed != 0
            ? static_cast<size_t>(header->biClrUsed)
            : (static_cast<size_t>(1) << header->biBitCount);
        offset += paletteEntries * sizeof(RGBQUAD);
    } else if (header->biCompression == BI_BITFIELDS && header->biSize == sizeof(BITMAPINFOHEADER)) {
        // Pre-V4 headers keep the three colour masks right after the header.
        offset += 3 * sizeof(DWORD);
    }
    return offset < dib.size() ? offset : 0;
}

// Creates a bitmap from a packed DIB. Compressed DIBs (BI_JPEG/BI_PNG) and
// top-down DIBs (negative height) are normalised to a bottom-up BI_RGB/BITFIELDS
// layout first, which CreateDIBitmap understands.
HBITMAP CreateBitmapFromClipboardDib(const std::vector<char>& dib, int* outWidth, int* outHeight) {
    const size_t headerBytes = ClipboardDibHeaderBytes(dib);
    if (headerBytes == 0) {
        return nullptr;
    }
    const size_t pixelOffset = headerBytes;

    const BITMAPINFOHEADER* sourceHeader = reinterpret_cast<const BITMAPINFOHEADER*>(dib.data());
    const int width = static_cast<int>(sourceHeader->biWidth);
    const int sourceHeight = sourceHeader->biHeight < 0 ? -sourceHeader->biHeight : sourceHeader->biHeight;
    if (width <= 0 || sourceHeight <= 0) {
        return nullptr;
    }

    // Reinterpret the header block as BITMAPINFO: for a 40-byte header the
    // trailing masks/palette live exactly where bmiColors expects them.
    std::vector<char> infoBytes(dib.begin(), dib.begin() + static_cast<ptrdiff_t>(headerBytes));

    std::vector<char> pixels;
    const size_t available = dib.size() - pixelOffset;
    if (sourceHeader->biHeight > 0) {
        pixels.assign(dib.begin() + static_cast<ptrdiff_t>(pixelOffset), dib.end());
    } else {
        // Top-down DIB: flip the rows into the bottom-up layout.
        const int bitCount = static_cast<int>(sourceHeader->biBitCount);
        const size_t stride = ((static_cast<size_t>(width) * static_cast<size_t>(bitCount) + 31) / 32) * 4;
        const size_t imageBytes = stride * static_cast<size_t>(sourceHeight);
        if (imageBytes > available) {
            return nullptr;
        }
        pixels.resize(imageBytes);
        for (int row = 0; row < sourceHeight; ++row) {
            const size_t sourceRow = static_cast<size_t>(row) * stride;
            const size_t targetRow = static_cast<size_t>(sourceHeight - 1 - row) * stride;
            std::memcpy(pixels.data() + targetRow, dib.data() + pixelOffset + sourceRow, stride);
        }
    }
    if (pixels.empty()) {
        return nullptr;
    }

    // Force a positive height: the pixel buffer was normalised above.
    reinterpret_cast<BITMAPINFOHEADER*>(infoBytes.data())->biHeight = sourceHeight;

    HDC screenDc = GetDC(nullptr);
    if (screenDc == nullptr) {
        return nullptr;
    }
    HBITMAP bitmap = CreateDIBitmap(
        screenDc,
        reinterpret_cast<const BITMAPINFOHEADER*>(infoBytes.data()),
        CBM_INIT,
        pixels.data(),
        reinterpret_cast<const BITMAPINFO*>(infoBytes.data()),
        DIB_RGB_COLORS);
    ReleaseDC(nullptr, screenDc);

    if (bitmap != nullptr && outWidth != nullptr && outHeight != nullptr) {
        *outWidth = width;
        *outHeight = sourceHeight;
    }
    return bitmap;
}

HBITMAP LoadClipboardImageBitmap(const ClipboardEntry& entry) {
    if (entry.kind != ClipboardEntryKind::Image || entry.imageHash == 0) {
        return nullptr;
    }
    const auto cached = g_state.clipboardThumbnails.find(entry.imageHash);
    if (cached != g_state.clipboardThumbnails.end()) {
        // Touch the entry so it survives the next eviction.
        auto order = std::find(g_state.clipboardThumbnailOrder.begin(), g_state.clipboardThumbnailOrder.end(), entry.imageHash);
        if (order != g_state.clipboardThumbnailOrder.end()) {
            g_state.clipboardThumbnailOrder.erase(order);
        }
        g_state.clipboardThumbnailOrder.push_back(entry.imageHash);
        return cached->second;
    }

    const std::vector<char> dib = ReadClipboardBlob(entry.imageHash, false);
    int width = 0;
    int height = 0;
    HBITMAP bitmap = CreateBitmapFromClipboardDib(dib, &width, &height);
    if (bitmap == nullptr) {
        return nullptr;
    }

    if (g_state.clipboardThumbnailOrder.size() >= kClipboardThumbnailCacheLimit) {
        const ULONGLONG oldest = g_state.clipboardThumbnailOrder.front();
        g_state.clipboardThumbnailOrder.erase(g_state.clipboardThumbnailOrder.begin());
        const auto victim = g_state.clipboardThumbnails.find(oldest);
        if (victim != g_state.clipboardThumbnails.end()) {
            DeleteObject(victim->second);
            g_state.clipboardThumbnails.erase(victim);
        }
    }
    g_state.clipboardThumbnails.emplace(entry.imageHash, bitmap);
    g_state.clipboardThumbnailOrder.push_back(entry.imageHash);
    return bitmap;
}

// Drops the cached thumbnails. Called whenever the history content changes, so a
// deleted entry never leaves a bitmap pointing at a pruned blob.
void ResetClipboardThumbnailCache() {
    for (auto& item : g_state.clipboardThumbnails) {
        DeleteObject(item.second);
    }
    g_state.clipboardThumbnails.clear();
    g_state.clipboardThumbnailOrder.clear();
}

// Draws the image thumbnail inside thumbnailRect, preserving the aspect ratio.
// Returns false when the entry has no usable image, so the caller can fall back
// to a text-only row.
bool DrawClipboardImageThumbnail(HDC dc, const ClipboardEntry& entry, RECT thumbnailRect) {
    if (dc == nullptr || entry.kind != ClipboardEntryKind::Image) {
        return false;
    }
    HBITMAP bitmap = LoadClipboardImageBitmap(entry);
    if (bitmap == nullptr) {
        return false;
    }

    HDC memoryDc = CreateCompatibleDC(dc);
    if (memoryDc == nullptr) {
        // The cache still owns the bitmap, so it is left alive here.
        return false;
    }
    const HGDIOBJ oldBitmap = SelectObject(memoryDc, bitmap);

    const int boxWidth = thumbnailRect.right - thumbnailRect.left;
    const int boxHeight = thumbnailRect.bottom - thumbnailRect.top;
    // The DIB header records the pixel size of every cached bitmap, so this is
    // authoritative even when several images are on screen at once.
    const int sourceWidth = entry.imageWidth > 0 ? entry.imageWidth : boxWidth;
    const int sourceHeight = entry.imageHeight > 0 ? entry.imageHeight : boxHeight;
    int drawWidth = boxWidth;
    int drawHeight = boxHeight;
    if (sourceWidth > 0 && sourceHeight > 0) {
        if (sourceWidth >= sourceHeight) {
            drawHeight = std::max(1, MulDiv(boxWidth, sourceHeight, sourceWidth));
        } else {
            drawWidth = std::max(1, MulDiv(boxHeight, sourceWidth, sourceHeight));
        }
    }

    RECT targetRect = thumbnailRect;
    targetRect.left = thumbnailRect.left + (boxWidth - drawWidth) / 2;
    targetRect.top = thumbnailRect.top + (boxHeight - drawHeight) / 2;
    targetRect.right = targetRect.left + drawWidth;
    targetRect.bottom = targetRect.top + drawHeight;

    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    StretchBlt(dc, targetRect.left, targetRect.top, targetRect.right - targetRect.left, targetRect.bottom - targetRect.top,
        memoryDc, 0, 0, sourceWidth, sourceHeight, SRCCOPY);

    SelectObject(memoryDc, oldBitmap);
    DeleteDC(memoryDc);
    // LoadClipboardImageBitmap() already owns and caches the bitmap.
    return true;
}

void ApplyClipboardAppearance() {
    if (g_state.clipboardWindow == nullptr) {
        return;
    }

    if (g_state.clipboardBackgroundBrush != nullptr) {
        DeleteObject(g_state.clipboardBackgroundBrush);
        g_state.clipboardBackgroundBrush = nullptr;
    }
    g_state.clipboardBackgroundBrush = CreateSolidBrush(g_state.launcherAppearance.backgroundColor);

    const DWM_WINDOW_CORNER_PREFERENCE preference = static_cast<DWM_WINDOW_CORNER_PREFERENCE>(
        g_state.launcherAppearance.cornerRadius <= 0
            ? DWMWCP_DONOTROUND
            : (g_state.launcherAppearance.cornerRadius <= 12 ? DWMWCP_ROUNDSMALL : DWMWCP_ROUND));
    DwmSetWindowAttribute(g_state.clipboardWindow, DWMWA_WINDOW_CORNER_PREFERENCE, &preference, sizeof(preference));
    const COLORREF borderColor = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(g_state.clipboardWindow, DWMWA_BORDER_COLOR, &borderColor, sizeof(borderColor));

    InvalidateRect(g_state.clipboardWindow, nullptr, TRUE);
}

void LayoutClipboardWindow() {
    if (g_state.clipboardWindow == nullptr) {
        return;
    }

    RECT workArea {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);

    const int width = Scale(760);
    const int margin = Scale(16);
    // The row height is fixed by the owner-drawn list, so the popup always shows
    // exactly the configured number of entries.
    int listItemHeight = ClipboardListItemHeight();
    if (g_state.clipboardList != nullptr) {
        const LRESULT measuredHeight = SendMessageW(g_state.clipboardList, LB_GETITEMHEIGHT, 0, 0);
        if (measuredHeight > 0) {
            listItemHeight = static_cast<int>(measuredHeight);
        }
    }
    const int listHeight = listItemHeight * g_state.clipboardConfig.visibleItemCount;
    // The filter box sits right below the list; its height follows the font so
    // it scales with DPI like everything else.
    const int searchHeight = std::max(Scale(26), MeasureFontTextHeight(g_state.clipboardFont) + Scale(10));
    const int previewHeight = Scale(96);
    const int hintHeight = std::max(
        Scale(20),
        MeasureFontTextHeight(g_state.clipboardPreviewFont) * ClipboardHintLineCount() + Scale(6));
    const int height = margin * 5 + listHeight + searchHeight + previewHeight + hintHeight;
    const int x = workArea.left + ((workArea.right - workArea.left) - width) / 2;
    const int y = workArea.top + ((workArea.bottom - workArea.top) - height) / 6;

    SetWindowPos(g_state.clipboardWindow, HWND_TOPMOST, x, y, width, height, SWP_NOACTIVATE);
    MoveWindow(g_state.clipboardList, margin, margin, width - margin * 2, listHeight, TRUE);
    const int searchTop = margin * 2 + listHeight;
    if (g_state.clipboardSearch != nullptr) {
        MoveWindow(g_state.clipboardSearch, margin, searchTop, width - margin * 2, searchHeight, TRUE);
    }
    const int previewTop = searchTop + searchHeight + margin;
    MoveWindow(g_state.clipboardPreview, margin, previewTop, width - margin * 2, previewHeight, TRUE);
    MoveWindow(g_state.clipboardHint, margin, previewTop + previewHeight + margin, width - margin * 2, hintHeight, TRUE);
    ApplyClipboardAppearance();
}

void HideClipboardHistory() {
    // An editor is in front: the popup is hidden deliberately for it, so the
    // paste target and the "editor is open" marker survive this hide.
    const bool editorOpen = g_state.clipboardEditorWasOpen;
    // Callers that want focus restored capture clipboardReturnWindow before
    // hiding; clearing it here avoids stealing focus on a later unrelated hide.
    if (!editorOpen) {
        g_state.clipboardReturnWindow = nullptr;
    }
    g_state.clipboardCycleActive = false;
    g_state.clipboardCycleKeyHeld = false;
    g_state.clipboardCycleLastPressTick = 0;
    g_state.clipboardShownTick = 0;
    g_state.clipboardLostFocusTicks = 0;
    // PasteSelectedClipboardEntry() sets this again after hiding, so hiding on
    // its own (Esc, focus loss) discards any pending paste.
    g_state.clipboardPasteTarget = nullptr;
    if (g_state.clipboardWindow != nullptr) {
        KillTimer(g_state.clipboardWindow, kClipboardVisibilityTimerId);
        KillTimer(g_state.clipboardWindow, kClipboardCycleTimerId);
        KillTimer(g_state.clipboardWindow, kClipboardPasteTimerId);
    }
    if (g_state.clipboardWindow == nullptr || IsWindowVisible(g_state.clipboardWindow) == FALSE) {
        return;
    }
    ShowWindow(g_state.clipboardWindow, SW_HIDE);
}

void ShowClipboardHistory() {
    if (g_state.clipboardWindow == nullptr || !g_state.clipboardConfig.enabled) {
        return;
    }

    // Remember who had focus so the copied entry can be pasted straight away.
    const HWND foreground = GetForegroundWindow();
    const bool returnedWindowIsOurs =
        foreground == nullptr || IsClipboardWindow(foreground) || IsChildOrSameWindow(g_state.launcherWindow, foreground);

    HideLauncher();
    g_state.clipboardReturnWindow = returnedWindowIsOurs ? nullptr : foreground;

    g_state.clipboardWindowActivated = false;
    g_state.clipboardVisibilityTicks = 0;
    g_state.clipboardLostFocusTicks = 0;
    g_state.clipboardShownTick = GetTickCount64();
    g_state.clipboardCycleActive = false;
    g_state.clipboardCycleKeyHeld = false;
    g_state.clipboardCycleLastPressTick = 0;
    g_state.clipboardCycleStartTick = 0;
    g_state.clipboardCycleMovedSelection = false;
    g_state.clipboardCyclePasteRequest = 0;
    g_state.clipboardEditorWasOpen = false;
    g_state.clipboardEditReturnWindow = nullptr;
    // A fresh popup clears an earlier Esc dismissal (that flag only exists to
    // suppress the paste of the sequence it interrupted).
    g_state.clipboardCycleCancelled = false;
    // Clear GetAsyncKeyState's "pressed since last query" bit for Esc, so a tap
    // that happened before the popup opened cannot dismiss it 15 ms later.
    GetAsyncKeyState(VK_ESCAPE);
    // Each open starts from the unfiltered history.
    if (g_state.clipboardSearch != nullptr) {
        SetWindowTextW(g_state.clipboardSearch, L"");
    }
    ReloadClipboardHistory();
    // The popup always starts on the newest entry, so a single hotkey press can
    // already paste it.
    SelectFirstClipboardEntry();
    LayoutClipboardWindow();
    ShowWindow(g_state.clipboardWindow, SW_SHOW);
    if (ForceForegroundWindow(g_state.clipboardWindow)) {
        g_state.clipboardWindowActivated = true;
    }
    SetFocus(g_state.clipboardList);
    // Fallback for the case where the foreground lock refuses the activation
    // and WM_ACTIVATE never arrives: once the popup has been active, close it
    // as soon as focus moves elsewhere.
    SetTimer(g_state.clipboardWindow, kClipboardVisibilityTimerId, kClipboardVisibilityTimerIntervalMs, nullptr);
}

// ---------------------------------------------------------------------------
// Clipboard hotkey cycling
//
// The hotkey opens the popup on the newest entry. Pressing it again while the
// popup is open walks down the list; the sequence ends when the hotkey's
// modifiers are released (for chords) or when a modifier-less hotkey goes idle,
// and that end pastes the entry that ended up selected.
// ---------------------------------------------------------------------------

// Hotkey chord that moves the selection up: the base hotkey plus Shift. It is
// only usable when the base hotkey does not already contain Shift.
HotkeyConfig MakeClipboardUpHotkey() {
    HotkeyConfig upHotkey = g_state.clipboardConfig.hotkey;
    upHotkey.modifiers |= MOD_SHIFT;
    return upHotkey;
}

// Shift+hotkey moves the selection up, but only when Shift is not already part
// of the base hotkey; otherwise both chords would be identical.
bool ClipboardUpHotkeyAvailable() {
    return (g_state.clipboardConfig.hotkey.modifiers & MOD_SHIFT) == 0U;
}

// Starts watching for the end of the current press sequence. The press that
// opened the popup only starts the sequence; it does not move the selection.
void StartClipboardCycleSequence() {
    g_state.clipboardCycleActive = true;
    g_state.clipboardCycleKeyHeld = true;
    g_state.clipboardCycleLastPressTick = GetTickCount64();
    g_state.clipboardCycleStartTick = g_state.clipboardCycleLastPressTick;
    g_state.clipboardCycleMovedSelection = false;
    // A fresh sequence has no deferred Enter request yet.
    g_state.clipboardCyclePasteRequest = 0;
    if (g_state.clipboardWindow != nullptr) {
        SetTimer(g_state.clipboardWindow, kClipboardCycleTimerId, kClipboardCycleTimerIntervalMs, nullptr);
    }
}

void EndClipboardCycleSequence() {
    if (g_state.clipboardWindow != nullptr) {
        KillTimer(g_state.clipboardWindow, kClipboardCycleTimerId);
    }
    g_state.clipboardCycleActive = false;
    g_state.clipboardCycleKeyHeld = false;
    g_state.clipboardCycleLastPressTick = 0;
    // Esc closed the popup while the chord was held, so the release that ends
    // the sequence must not paste.
    if (g_state.clipboardCycleCancelled) {
        AppendHotkeyDebugLog(L"Clipboard cycle ended after an Esc dismissal; not pasting.");
        g_state.clipboardPasteTarget = nullptr;
        HideClipboardHistory();
        return;
    }
    // The user may have pressed Enter while the chord was still held; Ctrl was
    // physically down then, so the injection was deferred to this release. Honour
    // the variant they asked for.
    const int requestedVariant = g_state.clipboardCyclePasteRequest;
    g_state.clipboardCyclePasteRequest = 0;
    if (requestedVariant == 2) {
        // PasteSelectedClipboardEntryAsText() re-activates the return window and
        // only injects Ctrl+V once it really has the foreground.
        PasteSelectedClipboardEntryAsText();
        return;
    }
    // PasteSelectedClipboardEntry() re-activates the window the popup was
    // opened from and only injects Ctrl+V once it really has the foreground.
    PasteSelectedClipboardEntry();
}

// Closes the popup and guarantees that the pending paste does not fire, even
// when the hotkey chord (Ctrl/Alt/Shift/Win) is still held down. The cycle
// sequence is cancelled and a flag keeps the modifier-release path from
// pasting: PollClipboardCycleSequence() only runs while the sequence is active,
// but the press that opened the popup would still end in a paste on release.
void DismissClipboardHistoryWithoutPaste() {
    CancelClipboardCycleSequence();
    g_state.clipboardCycleCancelled = true;
    g_state.clipboardCyclePasteRequest = 0;
    g_state.clipboardPasteTarget = nullptr;
    if (g_state.clipboardWindow != nullptr) {
        KillTimer(g_state.clipboardWindow, kClipboardPasteTimerId);
    }
    HideClipboardHistory();
}

// Ends the cycle without pasting and leaves the popup on screen. This is what a
// quick hotkey tap does: the popup stays up so Enter / Shift+Enter / Ctrl+C can
// decide what happens, exactly like Ditto leaves its window open when the chord
// is released early.
void EndClipboardCycleKeepingWindow() {
    if (g_state.clipboardWindow != nullptr) {
        KillTimer(g_state.clipboardWindow, kClipboardCycleTimerId);
    }
    g_state.clipboardCycleActive = false;
    g_state.clipboardCycleKeyHeld = false;
    g_state.clipboardCycleLastPressTick = 0;
    g_state.clipboardCycleStartTick = 0;
    g_state.clipboardCycleMovedSelection = false;
    g_state.clipboardCyclePasteRequest = 0;
    // The return window is kept: Enter / Shift+Enter still paste into it.
    AppendHotkeyDebugLog(L"Clipboard cycle ended without pasting (quick tap); popup kept open.");
}

// Abandons the current sequence without pasting: the user took over with the
// keyboard/mouse or closed the popup.
void CancelClipboardCycleSequence() {
    if (g_state.clipboardWindow != nullptr) {
        KillTimer(g_state.clipboardWindow, kClipboardCycleTimerId);
    }
    g_state.clipboardCycleActive = false;
    g_state.clipboardCycleKeyHeld = false;
    g_state.clipboardCycleLastPressTick = 0;
    // An abandoned sequence must not carry a deferred Enter request over.
    g_state.clipboardCyclePasteRequest = 0;
}

// Called for every clipboard-hotkey press; moveUp is true for the Shift variant.
void HandleClipboardHotkeyPress(bool moveUp) {
    // A new hotkey press starts a fresh intent, so an earlier Esc no longer
    // suppresses anything.
    g_state.clipboardCycleCancelled = false;
    const bool visible = g_state.clipboardWindow != nullptr && IsWindowVisible(g_state.clipboardWindow) != FALSE;
    if (!visible) {
        ShowClipboardHistory();
        if (g_state.clipboardWindow == nullptr || IsWindowVisible(g_state.clipboardWindow) == FALSE) {
            return;
        }
        // The popup opens on the newest entry. A quick tap leaves it there for
        // Enter / Shift+Enter; holding the chord or walking the selection pastes
        // on release (the decision lives in PollClipboardCycleSequence).
        StartClipboardCycleSequence();
        return;
    }

    if (!g_state.clipboardCycleActive) {
        // The popup is up but no sequence is armed. That happens when it was
        // opened from the launcher (/clipboard), or after a quick hotkey tap
        // left it open on purpose (see EndClipboardCycleKeepingWindow). A press
        // here is the "walk the selection" gesture, matching Ditto, so it moves
        // down one entry and release pastes it.
        StartClipboardCycleSequence();
        g_state.clipboardCycleMovedSelection = true;
        MoveClipboardSelection(moveUp ? -1 : 1);
        return;
    }

    // Auto-repeat of a held key must not walk the list. A repeat only happens
    // while the key is physically down, so a press that arrives while the key
    // reads "up" is a genuine new press even if the 15 ms poller has not
    // noticed the release yet.
    if (g_state.clipboardCycleKeyHeld &&
        (GetAsyncKeyState(static_cast<int>(g_state.clipboardConfig.hotkey.vk)) & 0x8000) != 0) {
        return;
    }

    g_state.clipboardCycleKeyHeld = true;
    g_state.clipboardCycleLastPressTick = GetTickCount64();
    g_state.clipboardCycleMovedSelection = true;
    MoveClipboardSelection(moveUp ? -1 : 1);
    if (g_state.clipboardWindow != nullptr) {
        SetTimer(g_state.clipboardWindow, kClipboardCycleTimerId, kClipboardCycleTimerIntervalMs, nullptr);
    }
}

// Called from the cycle timer: detects the end of the press sequence.
//
// Chord hotkeys (Ctrl/Alt/Shift/Win) keep the sequence alive while any of their
// modifiers is held; releasing them pastes the selected entry. A modifier-less
// hotkey (e.g. an F-key) has nothing to watch, so its sequence ends once no new
// press arrived within kClipboardCycleIdleMs.
void PollClipboardCycleSequence() {
    if (!g_state.clipboardCycleActive) {
        if (g_state.clipboardWindow != nullptr) {
            KillTimer(g_state.clipboardWindow, kClipboardCycleTimerId);
        }
        return;
    }

    // Esc closes the popup without pasting, even while the hotkey chord is
    // still held: the modifier release that normally ends the sequence would
    // otherwise paste the selected entry.
    //
    // The list and the filter box handle their own WM_KEYDOWN, but Ctrl+Esc is
    // a shell chord that Windows consumes before any of our windows see it. The
    // physical key is therefore also polled here: 0x8000 is "held right now" and
    // 0x0001 is "pressed since the last query", which also catches a tap shorter
    // than this 15 ms timer. ShowClipboardHistory() clears the 0x0001 bit when
    // the popup opens so a stale press cannot dismiss it immediately.
    if ((GetAsyncKeyState(VK_ESCAPE) & 0x8001) != 0) {
        DismissClipboardHistoryWithoutPaste();
        return;
    }

    const bool keyDown = (GetAsyncKeyState(static_cast<int>(g_state.clipboardConfig.hotkey.vk)) & 0x8000) != 0;
    if (!keyDown) {
        g_state.clipboardCycleKeyHeld = false;
    }

    // The injected Ctrl+V must not be combined with anything the user is still
    // holding, so the chord (and Shift, which only steers the direction) has to
    // be fully released first. A modifier-less hotkey has no chord to watch.
    const bool requiredModifiersHeld =
        g_state.clipboardConfig.hotkey.modifiers != 0U &&
        AreHotkeyRequiredModifiersHeld(g_state.clipboardConfig.hotkey.modifiers);
    const bool shiftHeld = IsModifierDown(VK_SHIFT, VK_LSHIFT, VK_RSHIFT);
    if (keyDown || requiredModifiersHeld || shiftHeld) {
        return;
    }

    if (g_state.clipboardConfig.hotkey.modifiers == 0U &&
        (GetTickCount64() - g_state.clipboardCycleLastPressTick) < kClipboardCycleIdleMs) {
        return;
    }

    // Ditto's decision on release. Pasting straight away is what a deliberate
    // cycle means, but a quick tap should leave the popup up so Enter and
    // Shift+Enter can choose the variant:
    //   * the user asked explicitly (Enter / Shift+Enter while the chord was
    //     held) -> paste that variant,
    //   * the hotkey walked the selection -> the cycling gesture, so paste,
    //   * the chord was held past the threshold -> also a deliberate cycle,
    //   * otherwise a quick tap -> keep the popup open, no paste.
    const bool explicitRequest = g_state.clipboardCyclePasteRequest != 0;
    const bool walkedSelection = g_state.clipboardCycleMovedSelection;
    const bool heldLongEnough =
        g_state.clipboardCycleStartTick != 0 &&
        (GetTickCount64() - g_state.clipboardCycleStartTick) >= kClipboardCycleHoldPasteMs;
    if (explicitRequest || walkedSelection || heldLongEnough) {
        EndClipboardCycleSequence();
        return;
    }

    EndClipboardCycleKeepingWindow();
}

// asPlainText forces a text-only copy; otherwise the entry keeps every format
// it was captured with.
void CopySelectedClipboardEntry(bool asPlainText) {
    const std::optional<size_t> index = GetSelectedClipboardEntryIndex();
    const HWND returnWindow = g_state.clipboardReturnWindow;
    if (!index) {
        HideClipboardHistory();
        return;
    }

    const ClipboardEntry entry = g_state.clipboardEntries[*index];
    // Hide before copying: the copy path refreshes the history, which would
    // otherwise flicker the still-visible list while the popup closes.
    HideClipboardHistory();
    const bool copied = asPlainText
        ? CopyClipboardEntryAsPlainText(entry)
        : CopyClipboardEntryToClipboard(entry);
    if (!copied) {
        return;
    }

    // Return focus to the window that opened the popup so the user can paste
    // right away with Ctrl+V.
    if (returnWindow != nullptr && IsWindow(returnWindow) != FALSE) {
        ForceForegroundWindow(returnWindow);
    }
}

// The text handed to the editor: the entry's plain text, or one path per line
// for a file entry. The comparison after editing uses the same text, so "no
// change" is detected without duplicating the join logic.
std::wstring BuildClipboardEditableText(const ClipboardEntry& entry) {
    if (entry.kind == ClipboardEntryKind::Files) {
        std::wstring joined;
        for (size_t i = 0; i < entry.files.size(); ++i) {
            if (i > 0) {
                joined += L"\r\n";
            }
            joined += entry.files[i];
        }
        return joined;
    }
    return entry.text;
}

// Ctrl+E: dump the selected entry to a scratch file, open EDITOR on it, and when
// the editor exits replace the entry's content with whatever was saved.
//
// The wait happens on a worker thread so the popup stays responsive and the
// message loop keeps running; the completion is marshalled back with a posted
// message. Only text-ish entries are editable: an image has no text form, and a
// file entry's content is the file list (editing that makes sense, so file
// entries edit their path list, one path per line).
void EditSelectedClipboardEntry() {
    const std::optional<size_t> index = GetSelectedClipboardEntryIndex();
    if (!index) {
        return;
    }

    const ClipboardEntry entry = g_state.clipboardEntries[*index];
    if (entry.kind == ClipboardEntryKind::Image) {
        AppendHotkeyDebugLog(L"Ctrl+E ignored: image entries have no editable text.");
        ShowCopyFeedback(L"Image entries cannot be edited as text.");
        return;
    }

    const std::wstring editable = BuildClipboardEditableText(entry);
    if (editable.empty()) {
        ShowCopyFeedback(L"That entry has no text to edit.");
        return;
    }

    const std::wstring path = MakeClipboardEditFilePath();
    if (!SaveUtf8TextFile(path, editable)) {
        AppendHotkeyDebugLog(L"Ctrl+E failed to write the scratch file: " + path);
        ShowCopyFeedback(L"Could not write the scratch file for editing.");
        return;
    }

    HANDLE editorProcess = nullptr;
    if (!LaunchEditorAndWaitForExit(path, &editorProcess)) {
        AppendHotkeyDebugLog(L"Ctrl+E failed to start the editor.");
        ShowCopyFeedback(L"Could not start the configured editor.");
        std::error_code removeError;
        std::filesystem::remove(path, removeError);
        return;
    }

    // Remember who to paste back into: HideClipboardHistory() clears the return
    // window, but Enter/Shift+Enter after the edit must still target the window
    // the popup was originally opened from.
    const HWND returnWindow = g_state.clipboardReturnWindow;

    // Hide the popup while the editor is in front; it would otherwise sit on top
    // of the editor and steal the focus back.
    HideClipboardHistory();
    g_state.clipboardReturnWindow = returnWindow;
    g_state.clipboardEditReturnWindow = returnWindow;
    g_state.clipboardEditorWasOpen = true;
    ShowCopyFeedback(L"Editing in the configured editor…");

    if (editorProcess == nullptr) {
        std::error_code removeError;
        std::filesystem::remove(path, removeError);
        return;
    }

    // The editor is a separate process; wait for it without blocking the UI.
    auto* job = new ClipboardEditJob();
    job->process = editorProcess;
    job->path = path;
    job->snapshot = entry;

    std::thread([job]() {
        WaitForSingleObject(job->process, INFINITE);
        CloseHandle(job->process);
        job->process = nullptr;
        PostMessageW(g_state.hostWindow, kMessageClipboardEditDone, 0, reinterpret_cast<LPARAM>(job));
    }).detach();
}

void DeleteSelectedClipboardEntry() {
    const std::optional<size_t> index = GetSelectedClipboardEntryIndex();
    if (!index) {
        return;
    }

    using EntryDifference = std::vector<ClipboardEntry>::difference_type;
    g_state.clipboardEntries.erase(
        g_state.clipboardEntries.begin() + static_cast<EntryDifference>(*index));
    SaveClipboardEntriesToFile(true);
    ReloadClipboardHistory();
}

void ClearClipboardHistory() {
    g_state.clipboardEntries.clear();
    SaveClipboardEntriesToFile(true);
    ReloadClipboardHistory();
}

// Sends Ctrl+V to whatever window regains the foreground. The keystroke is
// injected through SendInput so it goes through the normal input queue (a
// PostMessage of WM_KEYDOWN is ignored by most applications).
void InjectPasteKeystroke() {
    INPUT inputs[4] {};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = static_cast<WORD>(VK_CONTROL);
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = static_cast<WORD>('V');
    inputs[2].type = INPUT_KEYBOARD;
    inputs[2].ki.wVk = static_cast<WORD>('V');
    inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
    inputs[3].type = INPUT_KEYBOARD;
    inputs[3].ki.wVk = static_cast<WORD>(VK_CONTROL);
    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
    for (INPUT& input : inputs) {
        input.ki.dwExtraInfo = kInjectedHotkeyExtraInfo;
    }
    SendInput(static_cast<UINT>(std::size(inputs)), inputs, sizeof(INPUT));
}

// Shift+Enter variant: text-ish entries paste their plain text, file entries
// paste the file's *contents* instead of the file. Everything else falls back to
// the normal paste so the key is never a no-op.
void PasteSelectedClipboardEntryAsText() {
    if (g_state.clipboardCycleCancelled) {
        g_state.clipboardPasteTarget = nullptr;
        HideClipboardHistory();
        return;
    }
    const std::optional<size_t> index = GetSelectedClipboardEntryIndex();
    const HWND returnWindow = g_state.clipboardReturnWindow;
    if (!index) {
        HideClipboardHistory();
        return;
    }

    const ClipboardEntry entry = g_state.clipboardEntries[*index];
    HideClipboardHistory();

    std::wstring status;
    bool prepared = false;
    switch (entry.kind) {
    case ClipboardEntryKind::RichText:
        prepared = CopyClipboardRichTextAsPlain(entry, &status);
        break;
    case ClipboardEntryKind::Files:
        prepared = CopyClipboardFileContents(entry, &status);
        break;
    case ClipboardEntryKind::Image:
    case ClipboardEntryKind::Text:
    default:
        // Text is already plain, and an image has no text form: use the plain
        // text variant, which falls back to the entry's description.
        prepared = CopyClipboardEntryAsPlainText(entry);
        break;
    }
    if (!prepared) {
        if (!status.empty()) {
            AppendHotkeyDebugLog(L"Shift+Enter: " + status);
            ShowCopyFeedback(status);
        }
        return;
    }
    if (!status.empty()) {
        AppendHotkeyDebugLog(L"Shift+Enter: " + status);
    }

    if (returnWindow == nullptr || IsWindow(returnWindow) == FALSE) {
        AppendHotkeyDebugLog(L"No return window for clipboard paste; entry left on the clipboard.");
        return;
    }

    ForceForegroundWindow(returnWindow);
    g_state.clipboardPasteTarget = returnWindow;
    if (g_state.clipboardWindow != nullptr) {
        SetTimer(g_state.clipboardWindow, kClipboardPasteTimerId, kClipboardPasteDelayMs, nullptr);
    } else {
        InjectPasteIntoClipboardTarget();
    }
}

void PasteSelectedClipboardEntry() {
    if (g_state.clipboardCycleCancelled) {
        // Belts and braces: no path may paste after an Esc dismissal.
        g_state.clipboardPasteTarget = nullptr;
        HideClipboardHistory();
        return;
    }
    const std::optional<size_t> index = GetSelectedClipboardEntryIndex();
    const HWND returnWindow = g_state.clipboardReturnWindow;
    if (!index) {
        HideClipboardHistory();
        return;
    }

    // Copy what was selected before hiding: HideClipboardHistory() clears the
    // return window, and copying while visible would refresh (and flicker) the
    // list that is already on its way out.
    const ClipboardEntry entry = g_state.clipboardEntries[*index];
    HideClipboardHistory();
    if (!CopyClipboardEntryToClipboard(entry)) {
        return;
    }

    if (returnWindow == nullptr || IsWindow(returnWindow) == FALSE) {
        // Nothing to paste into (for example the popup was opened from the
        // launcher with /clipboard). The entry is on the clipboard, so say so
        // in the debug log instead of pasting into an unknown window.
        AppendHotkeyDebugLog(L"No return window for clipboard paste; entry left on the clipboard.");
        return;
    }

    // Return focus to the window the popup was opened from, then paste there.
    ForceForegroundWindow(returnWindow);
    g_state.clipboardPasteTarget = returnWindow;

    if (g_state.clipboardWindow != nullptr) {
        // Give the target a moment to finish taking the foreground, then paste.
        SetTimer(g_state.clipboardWindow, kClipboardPasteTimerId, kClipboardPasteDelayMs, nullptr);
    } else {
        InjectPasteIntoClipboardTarget();
    }
}

void InjectPasteIntoClipboardTarget() {
    const HWND target = g_state.clipboardPasteTarget;
    g_state.clipboardPasteTarget = nullptr;
    if (target == nullptr || IsWindow(target) == FALSE) {
        return;
    }
    if (GetForegroundWindow() != target) {
        ForceForegroundWindow(target);
        if (GetForegroundWindow() != target) {
            AppendHotkeyDebugLog(L"Skipped pasting: the target window did not take the foreground.");
            return;
        }
    }
    InjectPasteKeystroke();
}

bool IsClipboardWindow(HWND window) {
    return IsChildOrSameWindow(g_state.clipboardWindow, window);
}

// The clipboard hotkey is registered globally, so it is consumed by the system
// (or by the low-level hook) and never reaches this list box; toggling while
// the popup is open is handled by the WM_HOTKEY path instead.
LRESULT CALLBACK ClipboardListProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    // Clicking the list takes over from the hotkey sequence.
    if (message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN || message == WM_MOUSEWHEEL) {
        CancelClipboardCycleSequence();
    }

    // A click on the star column toggles the pin without moving the selection.
    // The hit test has to happen here: the listbox would otherwise just select
    // the row under the cursor.
    if (message == WM_LBUTTONDOWN) {
        const LRESULT hit = SendMessageW(window, LB_ITEMFROMPOINT, 0, lParam);
        const int row = static_cast<int>(LOWORD(hit));
        if (HIWORD(hit) == 0 && row >= 0) {
            RECT rowRect {};
            if (SendMessageW(window, LB_GETITEMRECT, static_cast<WPARAM>(row), reinterpret_cast<LPARAM>(&rowRect)) != LB_ERR) {
                const RECT starRect = ClipboardStarRectForRow(rowRect);
                const POINT click { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                // A slightly larger hit box than the drawn star keeps the target
                // comfortable at high DPI without stealing row clicks.
                RECT hitBox = starRect;
                InflateRect(&hitBox, Scale(4), Scale(4));
                if (PtInRect(&hitBox, click) != FALSE) {
                    const LRESULT itemIndex = SendMessageW(window, LB_GETITEMDATA, static_cast<WPARAM>(row), 0);
                    if (itemIndex != LB_ERR && static_cast<size_t>(itemIndex) < g_state.clipboardEntries.size()) {
                        ToggleClipboardEntryStar(static_cast<size_t>(itemIndex));
                    }
                    return 0;
                }
            }
        }
    }
    // The hotkey may be an Alt chord; swallow the system-key messages of that
    // key so the popup never enters menu mode (which would beep and could steal
    // focus). Anything else, e.g. Alt+F4, still goes through.
    if (message == WM_SYSCHAR) {
        // No menu here, so this only exists to beep.
        return 0;
    }
    if ((message == WM_SYSKEYDOWN || message == WM_SYSKEYUP) &&
        (wParam == g_state.clipboardConfig.hotkey.vk || wParam == VK_MENU)) {
        // Swallowing Alt itself keeps the popup out of the (blocking) menu
        // mode loop, which would otherwise start on a plain Alt press.
        return 0;
    }
    // A printable character typed while the list has focus starts a search:
    // the keystroke is forwarded to the filter box so typing anywhere in the
    // popup narrows the list. The listbox's own type-ahead never runs because
    // this branch consumes the WM_CHAR first.
    if (message == WM_CHAR) {
        const wchar_t typed = static_cast<wchar_t>(wParam);
        const bool spaceAlreadyUsed = typed == L' ' &&
            (GetTickCount64() - g_state.clipboardSpaceConsumedTick) < 250ULL;
        if (typed >= 0x20 && typed != 0x7F && !spaceAlreadyUsed &&
            (GetKeyState(VK_CONTROL) & 0x8000) == 0 &&
            (GetKeyState(VK_MENU) & 0x8000) == 0) {
            if (g_state.clipboardSearch != nullptr) {
                SetFocus(g_state.clipboardSearch);
                SendMessageW(g_state.clipboardSearch, EM_SETSEL, static_cast<WPARAM>(-1), static_cast<LPARAM>(-1));
                PostMessageW(g_state.clipboardSearch, WM_CHAR, wParam, lParam);
            }
            return 0;
        }
    }
    if (message == WM_KEYDOWN) {
        const bool controlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        // Any manual navigation cancels the hotkey sequence, otherwise the
        // pending paste would still fire while the user browses by hand.
        if (wParam == VK_UP) {
            CancelClipboardCycleSequence();
            MoveClipboardSelection(-1);
            return 0;
        }
        if (wParam == VK_DOWN) {
            CancelClipboardCycleSequence();
            MoveClipboardSelection(1);
            return 0;
        }
        // Ditto semantics: Enter pastes the selection straight into the window
        // the popup was opened from, while Ctrl+C only puts it on the clipboard.
        // Ctrl+Shift+C (or Ctrl+T) copies it as plain text.
        if (wParam == VK_RETURN) {
            const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (g_state.clipboardCycleActive) {
                // The chord is still held, so injecting Ctrl+V now would mix
                // with the physical Ctrl. Record what the user asked for and
                // let the release path perform it.
                g_state.clipboardCyclePasteRequest = shiftDown ? 2 : 1;
                g_state.clipboardCycleLastPressTick = GetTickCount64();
                return 0;
            }
            if (shiftDown) {
                // Shift+Enter: rich text pastes as plain text, a file entry
                // pastes the file's contents instead of the file.
                PasteSelectedClipboardEntryAsText();
            } else {
                PasteSelectedClipboardEntry();
            }
            return 0;
        }
        if (controlDown && wParam == 'C') {
            const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            CancelClipboardCycleSequence();
            CopySelectedClipboardEntry(shiftDown);
            return 0;
        }
        if (controlDown && wParam == 'T') {
            CancelClipboardCycleSequence();
            CopySelectedClipboardEntry(true);
            return 0;
        }
        // CLIPBOARD_EDIT_HOTKEY (Ctrl+E by default) opens the selected entry in
        // the configured EDITOR; the popup hides while the editor is in front
        // and the entry is replaced by whatever the editor saved.
        if (g_state.clipboardConfig.editHotkeyEnabled &&
            g_state.clipboardConfig.editHotkey.vk != 0U &&
            wParam == g_state.clipboardConfig.editHotkey.vk &&
            AreHotkeyModifiersPressed(g_state.clipboardConfig.editHotkey.modifiers)) {
            CancelClipboardCycleSequence();
            EditSelectedClipboardEntry();
            return 0;
        }
        if (wParam == VK_SPACE) {
            // Space pins/unpins the selected entry, matching the star click.
            const std::optional<size_t> index = GetSelectedClipboardEntryIndex();
            if (index) {
                CancelClipboardCycleSequence();
                ToggleClipboardEntryStar(*index);
            }
            // The matching WM_CHAR ' ' arrives right after this handler; claim
            // it so the star shortcut does not also start a filter query.
            g_state.clipboardSpaceConsumedTick = GetTickCount64();
            return 0;
        }
        // Tab moves focus between the filter box and the list; the popup is not
        // a dialog, so the system does not do it for us.
        if (wParam == VK_TAB) {
            CancelClipboardCycleSequence();
            if (g_state.clipboardSearch != nullptr) {
                SetFocus(g_state.clipboardSearch);
            }
            return 0;
        }
        if (wParam == VK_ESCAPE) {
            // Esc undoes the filter first; only an unfiltered popup closes.
            if (g_state.clipboardFilterActive) {
                CancelClipboardCycleSequence();
                if (g_state.clipboardSearch != nullptr) {
                    SetWindowTextW(g_state.clipboardSearch, L"");
                }
                return 0;
            }
            DismissClipboardHistoryWithoutPaste();
            return 0;
        }
        if (wParam == VK_DELETE) {
            CancelClipboardCycleSequence();
            if (controlDown) {
                ClearClipboardHistory();
            } else {
                DeleteSelectedClipboardEntry();
            }
            return 0;
        }
    }
    return CallWindowProcW(g_state.clipboardListProc, window, message, wParam, lParam);
}

LRESULT CALLBACK ClipboardWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE:
        // Owner-drawn so entries can be separated visually and the selected row
        // can be highlighted; LBS_HASSTRINGS keeps LB_GETTEXT working.
        g_state.clipboardList = CreateWindowExW(
            0,
            L"LISTBOX",
            nullptr,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | WS_VSCROLL |
                LBS_OWNERDRAWFIXED | LBS_HASSTRINGS,
            0,
            0,
            0,
            0,
            window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CLIPBOARD_LIST)),
            g_state.instance,
            nullptr);
        g_state.clipboardPreview = CreateWindowExW(0, L"STATIC", nullptr, WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, 0, 0, 0, 0, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CLIPBOARD_PREVIEW)), g_state.instance, nullptr);
        g_state.clipboardHint = CreateWindowExW(
            0,
            L"STATIC",
            BuildClipboardHintText().c_str(),
            WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX,
            0,
            0,
            0,
            0,
            window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CLIPBOARD_HINT)),
            g_state.instance,
            nullptr);
        // Progressive filter box under the list. ES_AUTOHSCROLL keeps long
        // queries on one line; the cue banner works because the manifest pulls
        // in common controls 6.
        g_state.clipboardSearch = CreateWindowExW(
            WS_EX_CLIENTEDGE,
            L"EDIT",
            nullptr,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
            0,
            0,
            0,
            0,
            window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CLIPBOARD_SEARCH)),
            g_state.instance,
            nullptr);
        if (g_state.clipboardSearch != nullptr) {
            SendMessageW(g_state.clipboardSearch, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Filter history"));
            g_state.clipboardSearchProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_state.clipboardSearch, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(ClipboardSearchProc)));
        }
        // Creates the fonts, applies them to all controls, rebuilds the hint
        // text and pushes the owner-draw row height.
        ApplyClipboardFonts();
        g_state.clipboardListProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_state.clipboardList, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(ClipboardListProc)));
        LayoutClipboardWindow();
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps {};
        HDC dc = BeginPaint(window, &ps);
        RECT clientRect {};
        GetClientRect(window, &clientRect);
        if (g_state.clipboardBackgroundBrush != nullptr) {
            FillRect(dc, &clientRect, g_state.clipboardBackgroundBrush);
        }
        HPEN borderPen = CreatePen(PS_SOLID, 1, g_state.launcherAppearance.borderColor);
        if (borderPen != nullptr) {
            const HGDIOBJ oldPen = SelectObject(dc, borderPen);
            const HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
            Rectangle(dc, clientRect.left, clientRect.top, clientRect.right, clientRect.bottom);
            SelectObject(dc, oldBrush);
            SelectObject(dc, oldPen);
            DeleteObject(borderPen);
        }
        EndPaint(window, &ps);
        return 0;
    }
    case WM_MEASUREITEM: {
        MEASUREITEMSTRUCT* measure = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
        if (measure != nullptr && measure->CtlID == static_cast<UINT>(IDC_CLIPBOARD_LIST)) {
            measure->itemHeight = static_cast<UINT>(ClipboardListItemHeight());
            return TRUE;
        }
        break;
    }
    case WM_DRAWITEM: {
        const DRAWITEMSTRUCT* draw = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (draw != nullptr && draw->CtlID == static_cast<UINT>(IDC_CLIPBOARD_LIST)) {
            DrawClipboardListItem(*draw);
            return TRUE;
        }
        break;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == IDC_CLIPBOARD_SEARCH && HIWORD(wParam) == EN_CHANGE) {
            // Progressive search: refilter and rebuild on every keystroke.
            ReloadClipboardHistory();
            if (g_state.clipboardList != nullptr && SendMessageW(g_state.clipboardList, LB_GETCOUNT, 0, 0) > 0) {
                SendMessageW(g_state.clipboardList, LB_SETCURSEL, 0, 0);
                SendMessageW(g_state.clipboardList, LB_SETTOPINDEX, 0, 0);
                UpdateClipboardPreview();
            }
            return 0;
        }
        if (LOWORD(wParam) == IDC_CLIPBOARD_LIST && HIWORD(wParam) == LBN_SELCHANGE) {
            UpdateClipboardPreview();
            return 0;
        }
        if (LOWORD(wParam) == IDC_CLIPBOARD_LIST && HIWORD(wParam) == LBN_DBLCLK) {
            // Double-click pastes, like Enter; Ctrl+C stays the copy-only path.
            // A mouse click cancels the sequence, so the chord release no longer
            // pastes and this has to perform it directly. Shift decides the
            // variant, matching Shift+Enter.
            const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            CancelClipboardCycleSequence();
            g_state.clipboardCyclePasteRequest = 0;
            if (shiftDown) {
                PasteSelectedClipboardEntryAsText();
            } else {
                PasteSelectedClipboardEntry();
            }
            return 0;
        }
        break;
    case WM_CTLCOLORLISTBOX: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkMode(dc, TRANSPARENT);
        SetBkColor(dc, g_state.launcherAppearance.backgroundColor);
        SetTextColor(dc, g_state.launcherAppearance.textColor);
        return reinterpret_cast<LRESULT>(g_state.clipboardBackgroundBrush != nullptr ? g_state.clipboardBackgroundBrush : static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkMode(dc, TRANSPARENT);
        SetBkColor(dc, g_state.launcherAppearance.searchBackgroundColor);
        SetTextColor(dc, g_state.launcherAppearance.textColor);
        return reinterpret_cast<LRESULT>(g_state.clipboardBackgroundBrush != nullptr ? g_state.clipboardBackgroundBrush : static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        HWND control = reinterpret_cast<HWND>(lParam);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, control == g_state.clipboardHint ? g_state.launcherAppearance.subtleTextColor : g_state.launcherAppearance.textColor);
        return reinterpret_cast<LRESULT>(g_state.clipboardBackgroundBrush != nullptr ? g_state.clipboardBackgroundBrush : static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
    }
    case WM_SYSCHAR:
        // See ClipboardListProc: no menu, so there is nothing to beep about.
        return 0;
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        // See ClipboardListProc: Alt is a valid hotkey modifier here.
        if (wParam == g_state.clipboardConfig.hotkey.vk || wParam == VK_MENU) {
            return 0;
        }
        break;
    // Activation is tracked from GetForegroundWindow in the visibility timer
    // instead of handling WM_ACTIVATE: the hotkey modifier going in and out of
    // menu mode can deactivate the popup right after it opens, while a click
    // elsewhere must still close it.
    case WM_TIMER:
        if (wParam == kClipboardCycleTimerId) {
            PollClipboardCycleSequence();
            return 0;
        }
        if (wParam == kClipboardPasteTimerId) {
            KillTimer(window, kClipboardPasteTimerId);
            InjectPasteIntoClipboardTarget();
            return 0;
        }
        if (wParam == kClipboardVisibilityTimerId) {
            const HWND foregroundWindow = GetForegroundWindow();
            if (foregroundWindow != nullptr && IsClipboardWindow(foregroundWindow)) {
                g_state.clipboardWindowActivated = true;
                g_state.clipboardLostFocusTicks = 0;
                return 0;
            }

            // Until the popup has held the foreground once, keep retrying: the
            // foreground lock can reject the first activation attempt.
            if (!g_state.clipboardWindowActivated) {
                ++g_state.clipboardVisibilityTicks;
                if (ForceForegroundWindow(window)) {
                    g_state.clipboardWindowActivated = true;
                    SetFocus(g_state.clipboardList);
                } else if (g_state.clipboardVisibilityTicks >= kClipboardVisibilityGiveUpTicks) {
                    // Leave the popup usable (the user can still click it); just
                    // stop polling for activation.
                    KillTimer(window, kClipboardVisibilityTimerId);
                }
                return 0;
            }

            // It had the foreground and lost it. Ignore transient focus loss
            // right after showing, and while the hotkey chord is still held:
            // Alt/Ctrl can push the popup out of the foreground for a moment
            // and an in-progress cycle must survive that. A modifier-less
            // hotkey has no chord to hold, so focus loss always wins there.
            if (g_state.clipboardCycleActive &&
                g_state.clipboardConfig.hotkey.modifiers != 0U &&
                AreHotkeyRequiredModifiersHeld(g_state.clipboardConfig.hotkey.modifiers)) {
                g_state.clipboardLostFocusTicks = 0;
                return 0;
            }
            if ((GetTickCount64() - g_state.clipboardShownTick) < kClipboardFocusGraceMs) {
                g_state.clipboardLostFocusTicks = 0;
                return 0;
            }
            if (++g_state.clipboardLostFocusTicks >= kClipboardLostFocusTicks) {
                // Focus loss while the hotkey chord is still held must not paste
                // either: treat it like an explicit dismissal so the release
                // path cannot put anything on the clipboard.
                if (g_state.clipboardCycleActive) {
                    DismissClipboardHistoryWithoutPaste();
                } else {
                    HideClipboardHistory();
                }
            }
            return 0;
        }
        break;
    case WM_DPICHANGED:
        UpdateUiFont(HIWORD(wParam));
        ApplyClipboardFonts();
        LayoutClipboardWindow();
        return 0;
    case WM_CLOSE:
        DismissClipboardHistoryWithoutPaste();
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void UninstallClipboardHotkey() {
    if (g_state.hostWindow != nullptr) {
        UnregisterHotKey(g_state.hostWindow, ID_HOTKEY_CLIPBOARD);
        UnregisterHotKey(g_state.hostWindow, ID_HOTKEY_CLIPBOARD_UP);
    }
    g_state.clipboardHotkeyBackend = HotkeyBackend::RegisterHotKey;
    g_state.clipboardUpHotkeyBackend = HotkeyBackend::RegisterHotKey;
    g_state.clipboardHotkeyArmed = false;
    g_state.clipboardUpHotkeyArmed = false;
    g_state.clipboardUpHotkeyRegistered = false;
}

void RegisterClipboardHotkey() {
    UninstallClipboardHotkey();
    if (g_state.hostWindow == nullptr || !g_state.clipboardConfig.enabled) {
        return;
    }
    if (g_state.clipboardConfig.hotkey.vk == 0U) {
        return;
    }

    const bool shiftVariant = ClipboardUpHotkeyAvailable();
    const HotkeyConfig upHotkey = MakeClipboardUpHotkey();

    if ((g_state.clipboardConfig.hotkey.modifiers & MOD_WIN) != 0U) {
        // See RegisterLauncherHotkey: the low-level hook is the only reliable
        // way to stop Explorer from acting on Win+key chords. The hook handles
        // both the base chord and its Shift variant.
        g_state.clipboardHotkeyBackend = HotkeyBackend::KeyboardHook;
        g_state.clipboardUpHotkeyBackend = HotkeyBackend::KeyboardHook;
        g_state.clipboardUpHotkeyRegistered = shiftVariant;
        AppendHotkeyDebugLog(L"Clipboard Win hotkey uses keyboard hook: " + FormatHotkeyConfig(g_state.clipboardConfig.hotkey));
        return;
    }

    // The Shift variant (selection up) is a second global registration with
    // the same key and one extra modifier.
    const bool baseRegistered = RegisterHotKey(
        g_state.hostWindow,
        ID_HOTKEY_CLIPBOARD,
        g_state.clipboardConfig.hotkey.modifiers,
        g_state.clipboardConfig.hotkey.vk) != FALSE;
    const bool upRegistered = shiftVariant &&
        RegisterHotKey(
            g_state.hostWindow,
            ID_HOTKEY_CLIPBOARD_UP,
            upHotkey.modifiers,
            upHotkey.vk) != FALSE;

    if (!baseRegistered) {
        // RegisterHotKey failed (chord taken by another app): fall back to the
        // low-level hook, which also covers the Shift variant.
        UnregisterHotKey(g_state.hostWindow, ID_HOTKEY_CLIPBOARD);
        UnregisterHotKey(g_state.hostWindow, ID_HOTKEY_CLIPBOARD_UP);
        g_state.clipboardHotkeyBackend = HotkeyBackend::KeyboardHook;
        g_state.clipboardUpHotkeyBackend = HotkeyBackend::KeyboardHook;
        g_state.clipboardUpHotkeyRegistered = shiftVariant;
        // Not reported as a failure yet: the hook path below works too, and
        // ConfigureKeyboardHook() reports it only if the hook cannot be
        // installed either.
        AppendHotkeyDebugLog(L"Clipboard hotkey fell back to keyboard hook: " + FormatHotkeyConfig(g_state.clipboardConfig.hotkey));
        return;
    }

    if (shiftVariant && !upRegistered) {
        // The base chord works, but Shift+chord is taken. Selection can still
        // move up with the arrow keys inside the popup.
        AppendHotkeyDebugLog(L"Clipboard Shift variant could not be registered: " + FormatHotkeyConfig(upHotkey));
    }
    g_state.clipboardUpHotkeyRegistered = upRegistered;
    AppendHotkeyDebugLog(
        L"Clipboard hotkey registered via RegisterHotKey: " + FormatHotkeyConfig(g_state.clipboardConfig.hotkey) +
        (upRegistered ? L" (+Shift " + FormatHotkeyConfig(upHotkey) + L")" : L""));
}

std::vector<std::wstring> SplitCommandFields(std::wstring_view line) {
    std::vector<std::wstring> fields;
    std::wstring current;
    bool inQuotes = false;
    bool escaped = false;
    auto isEscapableChar = [](wchar_t ch) {
        return ch == L'\\' || ch == L':' || ch == L'"' || ch == L';' || ch == L'#';
    };
    auto isSchemeName = [](std::wstring_view value) {
        return !value.empty() && std::all_of(value.begin(), value.end(), [](wchar_t ch) { return iswalpha(ch) != 0; });
    };

    for (size_t index = 0; index < line.size(); ++index) {
        const wchar_t ch = line[index];
        if (escaped) {
            if (isEscapableChar(ch)) {
                current.push_back(ch);
            } else {
                current.push_back(L'\\');
                current.push_back(ch);
            }
            escaped = false;
            continue;
        }
        if (ch == L'\\') {
            escaped = true;
            continue;
        }
        if (ch == L'"') {
            inQuotes = !inQuotes;
            current.push_back(ch);
        } else if (ch == L':' && !inQuotes) {
            const bool isDriveLetter = !fields.empty() && current.size() == 1 && iswalpha(current[0]) != 0 &&
                index + 1 < line.size() && (line[index + 1] == L'\\' || line[index + 1] == L'/');
            const bool isUriScheme = !fields.empty() && isSchemeName(current) &&
                ((index + 2 < line.size() && line[index + 1] == L'/' && line[index + 2] == L'/') ||
                 (current == L"shell"));
            if (isDriveLetter || isUriScheme) {
                current.push_back(ch);
                continue;
            }
            fields.push_back(Trim(current));
            current.clear();
        } else {
            current.push_back(ch);
        }
    }
    if (escaped) {
        current.push_back(L'\\');
    }
    fields.push_back(Trim(current));
    return fields;
}

bool IsCommandCommentLine(std::wstring_view line) {
    if (line.empty()) {
        return true;
    }
    if (line.front() == L'"') {
        return false;
    }
    if (line.size() >= 2 && line.front() == L'\\' && (line[1] == L';' || line[1] == L'#')) {
        return false;
    }
    return line.front() == L'#' || line.front() == L';';
}

std::wstring UnescapeCommandField(std::wstring_view text) {
    std::wstring value;
    value.reserve(text.size());
    bool escaped = false;
    auto isEscapableChar = [](wchar_t ch) {
        return ch == L'\\' || ch == L':' || ch == L'"' || ch == L';' || ch == L'#';
    };
    for (const wchar_t ch : text) {
        if (escaped) {
            if (isEscapableChar(ch)) {
                value.push_back(ch);
            } else {
                value.push_back(L'\\');
                value.push_back(ch);
            }
            escaped = false;
            continue;
        }
        if (ch == L'\\') {
            escaped = true;
            continue;
        }
        value.push_back(ch);
    }
    if (escaped) {
        value.push_back(L'\\');
    }
    return value;
}

std::wstring StripOuterQuotes(std::wstring value) {
    if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"') {
        return value.substr(1, value.size() - 2);
    }
    return value;
}

bool IsCommandBlockStart(std::wstring_view text, std::wstring_view blockName) {
    if (!text.starts_with(blockName)) {
        return false;
    }
    const size_t suffixIndex = blockName.size();
    if (text.size() == suffixIndex + 1 && text[suffixIndex] == L'{') {
        return true;
    }
    return text.size() == suffixIndex + 2 && text[suffixIndex] == L' ' && text[suffixIndex + 1] == L'{';
}

void SkipCommandBlock(std::wistream& stream) {
    std::wstring line;
    int depth = 1;
    while (std::getline(stream, line)) {
        const std::wstring trimmedLine = Trim(line);
        if (IsCommandCommentLine(trimmedLine)) {
            continue;
        }
        if (trimmedLine == L"}") {
            --depth;
            if (depth <= 0) {
                return;
            }
            continue;
        }
        if (trimmedLine == L"{" || trimmedLine.ends_with(L"{")) {
            ++depth;
        }
    }
}

// SkipCommandBlock for a line list: returns the index of the closing `}` (or the
// end of the list) so the caller's ++ moves past the block. Same depth rules as
// the stream version above.
size_t SkipCommandBlockAt(const std::vector<std::wstring>& lines, size_t index) {
    int depth = 1;
    while (index + 1 < lines.size()) {
        ++index;
        const std::wstring trimmedLine = Trim(lines[index]);
        if (IsCommandCommentLine(trimmedLine)) {
            continue;
        }
        if (trimmedLine == L"}") {
            --depth;
            if (depth <= 0) {
                return index;
            }
            continue;
        }
        if (trimmedLine == L"{" || trimmedLine.ends_with(L"{")) {
            ++depth;
        }
    }
    return index + 1;
}

std::vector<std::wstring> ReadNestedCommandBlock(std::wistream& stream) {
    std::vector<std::wstring> lines;
    std::wstring line;
    int depth = 1;
    while (std::getline(stream, line)) {
        const std::wstring trimmedLine = Trim(line);
        if (IsCommandCommentLine(trimmedLine)) {
            lines.push_back(line);
            continue;
        }
        if (trimmedLine == L"}") {
            --depth;
            if (depth <= 0) {
                break;
            }
            lines.push_back(line);
            continue;
        }

        if (trimmedLine == L"{" || trimmedLine.ends_with(L"{")) {
            ++depth;
        }
        lines.push_back(line);
    }
    return lines;
}

bool StripTrailingCommandPropertyBlockStart(std::wstring* line) {
    if (line == nullptr) {
        return false;
    }

    std::wstring trimmedLine = Trim(*line);
    if (trimmedLine.empty() || trimmedLine == L"{") {
        return false;
    }
    if (!trimmedLine.ends_with(L"{")) {
        return false;
    }

    trimmedLine.pop_back();
    *line = Trim(trimmedLine);
    return true;
}

std::optional<std::pair<std::wstring, std::wstring>> ParseCommandPropertyLine(std::wstring_view line) {
    const std::wstring trimmedLine = Trim(line);
    const size_t colonIndex = trimmedLine.find(L':');
    const size_t equalsIndex = trimmedLine.find(L'=');
    size_t separatorIndex = std::wstring::npos;
    if (colonIndex == std::wstring::npos) {
        separatorIndex = equalsIndex;
    } else if (equalsIndex == std::wstring::npos) {
        separatorIndex = colonIndex;
    } else {
        separatorIndex = (std::min)(colonIndex, equalsIndex);
    }

    if (separatorIndex == std::wstring::npos || separatorIndex == 0) {
        return std::nullopt;
    }

    std::wstring key = Lowercase(Trim(trimmedLine.substr(0, separatorIndex)));
    std::wstring value = Trim(trimmedLine.substr(separatorIndex + 1));
    if (key.empty()) {
        return std::nullopt;
    }
    return std::make_pair(std::move(key), std::move(value));
}

// Which characters of a command line sit inside a double-quoted argument. A
// quote escaped with `\` does not toggle, so a quoted argument keeps its braces
// out of the property-block detection below.
std::vector<bool> BuildCommandQuoteMask(std::wstring_view text) {
    std::vector<bool> quoted(text.size(), false);
    bool inQuotes = false;
    bool escaped = false;
    for (size_t index = 0; index < text.size(); ++index) {
        quoted[index] = inQuotes;
        const wchar_t ch = text[index];
        if (escaped) {
            escaped = false;
            continue;
        }
        if (ch == L'\\') {
            escaped = true;
            continue;
        }
        if (ch == L'"') {
            inQuotes = !inQuotes;
        }
    }
    return quoted;
}

// Splits a trailing `{ ... }` property block off an item line, so
// `TunnelExpert:ssh -fN tunnel-expert{ keep_alive: crash_only }` stays an item
// with a watchdog instead of a command that ends in braces. The text counts as
// a block only when the whole brace group closes at the end of the line and
// every `;`-separated piece parses as `key: value`, so a command that happens to
// use braces keeps its text.
bool SplitTrailingInlinePropertyBlock(std::wstring* line, std::vector<std::wstring>* propertyLines) {
    if (line == nullptr) {
        return false;
    }
    const std::wstring text = *line;
    const std::vector<bool> quoted = BuildCommandQuoteMask(text);

    // The last brace group that opens at depth 0 and closes on the last character
    // is the candidate; anything before it stays the command line.
    size_t openIndex = std::wstring::npos;
    size_t closeIndex = std::wstring::npos;
    size_t currentOpen = std::wstring::npos;
    int depth = 0;
    for (size_t index = 0; index < text.size(); ++index) {
        if (quoted[index]) {
            continue;
        }
        if (text[index] == L'{') {
            if (depth == 0) {
                currentOpen = index;
            }
            ++depth;
        } else if (text[index] == L'}') {
            if (depth == 0) {
                return false;
            }
            --depth;
            if (depth == 0) {
                openIndex = currentOpen;
                closeIndex = index;
            }
        }
    }
    if (depth != 0 || openIndex == std::wstring::npos || closeIndex + 1 != text.size()) {
        return false;
    }

    const std::wstring content = text.substr(openIndex + 1, closeIndex - openIndex - 1);
    const std::vector<bool> contentQuoted = BuildCommandQuoteMask(content);
    std::vector<std::wstring> pieces;
    std::wstring current;
    for (size_t index = 0; index < content.size(); ++index) {
        const wchar_t ch = content[index];
        if (!contentQuoted[index] && (ch == L';' || ch == L'\n')) {
            pieces.push_back(Trim(current));
            current.clear();
            continue;
        }
        current.push_back(ch);
    }
    pieces.push_back(Trim(current));

    bool sawProperty = false;
    for (const std::wstring& piece : pieces) {
        if (piece.empty()) {
            continue;
        }
        if (!ParseCommandPropertyLine(piece)) {
            return false;
        }
        sawProperty = true;
    }
    if (!sawProperty) {
        return false;
    }

    *line = Trim(text.substr(0, openIndex));
    if (propertyLines != nullptr) {
        *propertyLines = std::move(pieces);
    }
    return true;
}

std::optional<RunningProcessPolicy> ParseRunningProcessPolicy(std::wstring_view text) {
    const std::wstring value = Lowercase(Trim(text));
    if (value == L"launch" || value == L"start" || value == L"normal" || value == L"parallel") {
        return RunningProcessPolicy::Launch;
    }
    if (value == L"skip" || value == L"ignore" || value == L"do_not_start" || value == L"no_start") {
        return RunningProcessPolicy::Skip;
    }
    if (value == L"restart" || value == L"terminate" || value == L"terminate_previous" || value == L"kill_previous") {
        return RunningProcessPolicy::Restart;
    }
    if (value == L"queue" || value == L"wait" || value == L"wait_previous") {
        return RunningProcessPolicy::Queue;
    }
    if (value == L"queue_once" || value == L"queueonce" || value == L"wait_once" || value == L"wait_once_previous") {
        return RunningProcessPolicy::QueueOnce;
    }
    return std::nullopt;
}

std::optional<KeepAlivePolicy> ParseKeepAlivePolicy(std::wstring_view text) {
    const std::wstring value = Lowercase(Trim(text));
    if (value.empty() || value == L"none" || value == L"off" || value == L"false" || value == L"0") {
        return KeepAlivePolicy::Off;
    }
    if (value == L"crash_only" || value == L"crash") {
        return KeepAlivePolicy::CrashOnly;
    }
    if (value == L"on" || value == L"always") {
        return KeepAlivePolicy::On;
    }
    // No synonyms beyond the three groups above: "restart" would read like
    // on_running: restart and silently mean something else.
    return std::nullopt;
}

// Parses one of the keep_alive_* numbers and clamps it to a sane range. An
// unparsable value is reported rather than silently ignored, because the user
// believes the watchdog is configured at that point.
bool ParseKeepAliveSeconds(std::wstring_view text, int minimum, int maximum, int* target, std::wstring_view keyName) {
    const std::wstring value = Trim(text);
    if (value.empty()) {
        return true;
    }
    wchar_t* end = nullptr;
    const long parsed = wcstol(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != L'\0') {
        g_state.reportedKeepAliveProblems.push_back(
            std::wstring(keyName) + L": not a number: '" + std::wstring(text) + L"'");
        return false;
    }
    const long clamped = std::clamp(parsed, static_cast<long>(minimum), static_cast<long>(maximum));
    if (clamped != parsed) {
        g_state.reportedKeepAliveProblems.push_back(
            std::wstring(keyName) + L": " + std::to_wstring(parsed) + L" is outside " +
            std::to_wstring(minimum) + L".." + std::to_wstring(maximum) + L", using " + std::to_wstring(clamped));
    }
    if (target != nullptr) {
        *target = static_cast<int>(clamped);
    }
    return true;
}

std::wstring DecodeCommandConfigValue(std::wstring_view value) {
    return ExpandCommandVariables(UnescapeCommandField(StripOuterQuotes(std::wstring(value))));
}

bool TryApplyCommandItemReference(LaunchItem& item, std::wstring_view commandName) {
    const std::wstring resolvedName = DecodeCommandConfigValue(commandName);
    const std::wstring key = NormalizeCommandNameKey(resolvedName);
    if (key.empty()) {
        return false;
    }

    const auto it = g_state.commandItemsByName.find(key);
    if (it == g_state.commandItemsByName.end()) {
        return false;
    }

    item = it->second;
    return true;
}

void ApplyCommandProperty(LaunchItem& item, const std::wstring& key, const std::wstring& rawValue) {
    const std::wstring value = DecodeCommandConfigValue(rawValue);
    if (key == L"command_line" || key == L"command") {
        if (!TryApplyCommandItemReference(item, rawValue)) {
            item.commandLine = value;
            item.description = item.commandLine;
        }
    } else if (key == L"working_directory" || key == L"cwd") {
        item.workingDirectory = value;
    } else if (key == L"host_filter" || key == L"host" || key == L"hostname") {
        item.hostFilter = value;
    } else if (key == L"show_window") {
        if (!value.empty()) {
            item.showCommand = _wtoi(value.c_str());
        }
    } else if (key == L"priority_class") {
        if (!value.empty()) {
            item.priorityClass = static_cast<DWORD>(_wtoi(value.c_str()));
        }
    } else if (key == L"on_running" || key == L"running_policy" || key == L"previous_process") {
        if (const std::optional<RunningProcessPolicy> policy = ParseRunningProcessPolicy(value)) {
            item.runningProcessPolicy = *policy;
        }
    } else if (key == L"keep_alive") {
        if (const std::optional<KeepAlivePolicy> policy = ParseKeepAlivePolicy(rawValue)) {
            item.keepAlivePolicy = *policy;
        } else {
            // A typo must not look like a configured watchdog.
            item.keepAlivePolicy = KeepAlivePolicy::Off;
            g_state.reportedKeepAliveProblems.push_back(
                L"keep_alive: unknown value '" + Trim(rawValue) + L"' (use none, crash_only or on)");
        }
    } else if (key == L"keep_alive_delay") {
        ParseKeepAliveSeconds(value, kKeepAliveMinDelaySeconds, kKeepAliveMaxDelaySeconds, &item.keepAliveDelaySeconds, L"keep_alive_delay");
    } else if (key == L"keep_alive_max") {
        ParseKeepAliveSeconds(value, 0, kKeepAliveMaxRestartCap, &item.keepAliveMaxRestarts, L"keep_alive_max");
    } else if (key == L"keep_alive_window") {
        ParseKeepAliveSeconds(value, 1, kKeepAliveMaxWindowSeconds, &item.keepAliveWindowSeconds, L"keep_alive_window");
    }
}

void ApplyCommandPropertyBlock(LaunchItem& item, const std::vector<std::wstring>& lines, size_t* index) {
    if (index == nullptr) {
        return;
    }

    while (*index < lines.size()) {
        const std::wstring propertyLine = Trim(lines[*index]);
        ++(*index);
        if (propertyLine == L"}") {
            return;
        }
        if (IsCommandCommentLine(propertyLine)) {
            continue;
        }

        const std::optional<std::pair<std::wstring, std::wstring>> property = ParseCommandPropertyLine(propertyLine);
        if (!property) {
            continue;
        }
        ApplyCommandProperty(item, property->first, property->second);
    }
}

std::vector<std::wstring> SplitStartupCommandFields(std::wstring_view line) {
    std::vector<std::wstring> fields;
    std::wstring current;
    bool inQuotes = false;
    bool escaped = false;
    auto isEscapableChar = [](wchar_t ch) {
        return ch == L'\\' || ch == L':' || ch == L'"' || ch == L';' || ch == L'#';
    };
    auto isSchemeName = [](std::wstring_view value) {
        return !value.empty() && std::all_of(value.begin(), value.end(), [](wchar_t ch) { return iswalpha(ch) != 0; });
    };

    for (size_t index = 0; index < line.size(); ++index) {
        const wchar_t ch = line[index];
        if (escaped) {
            if (isEscapableChar(ch)) {
                current.push_back(ch);
            } else {
                current.push_back(L'\\');
                current.push_back(ch);
            }
            escaped = false;
            continue;
        }
        if (ch == L'\\') {
            escaped = true;
            continue;
        }
        if (ch == L'"') {
            inQuotes = !inQuotes;
            current.push_back(ch);
        } else if (ch == L':' && !inQuotes) {
            const bool isDriveLetter = current.size() == 1 && iswalpha(current[0]) != 0 &&
                index + 1 < line.size() && (line[index + 1] == L'\\' || line[index + 1] == L'/');
            const bool isUriScheme = isSchemeName(current) &&
                ((index + 2 < line.size() && line[index + 1] == L'/' && line[index + 2] == L'/') ||
                 (current == L"shell"));
            if (isDriveLetter || isUriScheme) {
                current.push_back(ch);
                continue;
            }
            fields.push_back(Trim(current));
            current.clear();
        } else {
            current.push_back(ch);
        }
    }
    if (escaped) {
        current.push_back(L'\\');
    }
    fields.push_back(Trim(current));
    return fields;
}

bool ApplyCommandOptionsFromFields(LaunchItem& item, const std::vector<std::wstring>& fields, size_t commandFieldIndex) {
    if (commandFieldIndex >= fields.size()) {
        return false;
    }

    if (!TryApplyCommandItemReference(item, fields[commandFieldIndex])) {
        item.commandLine = DecodeCommandConfigValue(fields[commandFieldIndex]);
        item.description = item.commandLine;
    }
    const size_t workingDirectoryFieldIndex = commandFieldIndex + 1;
    if (fields.size() > workingDirectoryFieldIndex) {
        item.workingDirectory = DecodeCommandConfigValue(fields[workingDirectoryFieldIndex]);
    }
    const size_t showCommandFieldIndex = commandFieldIndex + 2;
    if (fields.size() > showCommandFieldIndex && !fields[showCommandFieldIndex].empty()) {
        item.showCommand = _wtoi(fields[showCommandFieldIndex].c_str());
    }
    const size_t priorityClassFieldIndex = commandFieldIndex + 3;
    if (fields.size() > priorityClassFieldIndex && !fields[priorityClassFieldIndex].empty()) {
        item.priorityClass = static_cast<DWORD>(_wtoi(fields[priorityClassFieldIndex].c_str()));
    }
    return !item.commandLine.empty();
}

struct CronLineParts {
    std::wstring minute;
    std::wstring hour;
    std::wstring dayOfMonth;
    std::wstring month;
    std::wstring weekday;
    std::wstring command;
};

std::optional<int> ParseCronInteger(std::wstring_view text) {
    std::wstring value = Trim(text);
    if (value.empty()) {
        return std::nullopt;
    }

    wchar_t* end = nullptr;
    const long parsed = wcstol(value.c_str(), &end, 10);
    if (end == value.c_str() || *end != L'\0') {
        return std::nullopt;
    }
    if (parsed < (std::numeric_limits<int>::min)() || parsed > (std::numeric_limits<int>::max)()) {
        return std::nullopt;
    }
    return static_cast<int>(parsed);
}

std::wstring NormalizeCronMinuteKey(const SYSTEMTIME& time) {
    wchar_t buffer[32] {};
    swprintf_s(
        buffer,
        L"%04u%02u%02u%02u%02u",
        time.wYear,
        time.wMonth,
        time.wDay,
        time.wHour,
        time.wMinute);
    return buffer;
}

std::optional<CronLineParts> ParseCronLineParts(std::wstring_view line) {
    CronLineParts parts {};
    size_t position = 0;
    auto readToken = [&](std::wstring* target) -> bool {
        while (position < line.size() && iswspace(line[position]) != 0) {
            ++position;
        }
        if (position >= line.size()) {
            return false;
        }
        const size_t start = position;
        while (position < line.size() && iswspace(line[position]) == 0) {
            ++position;
        }
        *target = std::wstring(line.substr(start, position - start));
        return true;
    };

    if (!readToken(&parts.minute) ||
        !readToken(&parts.hour) ||
        !readToken(&parts.dayOfMonth) ||
        !readToken(&parts.month) ||
        !readToken(&parts.weekday)) {
        return std::nullopt;
    }

    while (position < line.size() && iswspace(line[position]) != 0) {
        ++position;
    }
    if (position >= line.size()) {
        return std::nullopt;
    }

    parts.command = Trim(line.substr(position));
    if (parts.command.empty()) {
        return std::nullopt;
    }
    return parts;
}

bool TrySetCronValue(std::vector<bool>& allowed, int minValue, int maxValue, int value) {
    if (value < minValue || value > maxValue) {
        return false;
    }
    if (value >= static_cast<int>(allowed.size())) {
        return false;
    }
    allowed[static_cast<size_t>(value)] = true;
    return true;
}

bool ParseCronFieldSpec(std::wstring_view text, int minValue, int maxValue, bool sundaySevenAlias, CronFieldSpec* spec) {
    if (spec == nullptr) {
        return false;
    }

    spec->wildcard = false;
    spec->allowed.assign(static_cast<size_t>(maxValue + 1), false);

    const std::wstring value = Trim(text);
    if (value.empty()) {
        return false;
    }

    size_t segmentStart = 0;
    auto normalizeValue = [&](int rawValue) -> std::optional<int> {
        if (sundaySevenAlias && rawValue == 7) {
            return 0;
        }
        if (rawValue < minValue || rawValue > maxValue) {
            return std::nullopt;
        }
        return rawValue;
    };

    while (segmentStart <= value.size()) {
        const size_t segmentEnd = value.find(L',', segmentStart);
        const std::wstring segment = Trim(value.substr(segmentStart, segmentEnd == std::wstring::npos ? std::wstring::npos : segmentEnd - segmentStart));
        if (segment.empty()) {
            return false;
        }

        if (segment == L"*" || segment == L"?") {
            spec->wildcard = true;
            spec->allowed.assign(static_cast<size_t>(maxValue + 1), true);
            return true;
        }

        const size_t slashIndex = segment.find(L'/');
        const std::wstring basePart = Trim(segment.substr(0, slashIndex));
        const std::wstring stepPart = slashIndex == std::wstring::npos ? L"" : Trim(segment.substr(slashIndex + 1));

        int step = 1;
        if (!stepPart.empty()) {
            const std::optional<int> parsedStep = ParseCronInteger(stepPart);
            if (!parsedStep || *parsedStep <= 0) {
                return false;
            }
            step = *parsedStep;
        }

        int rangeStart = minValue;
        int rangeEnd = maxValue;
        if (basePart != L"*") {
            const size_t dashIndex = basePart.find(L'-');
            if (dashIndex == std::wstring::npos) {
                const std::optional<int> parsedValue = ParseCronInteger(basePart);
                if (!parsedValue) {
                    return false;
                }
                const std::optional<int> normalized = normalizeValue(*parsedValue);
                if (!normalized) {
                    return false;
                }
                rangeStart = *normalized;
                rangeEnd = stepPart.empty() ? rangeStart : maxValue;
            } else {
                const std::wstring startPart = Trim(basePart.substr(0, dashIndex));
                const std::wstring endPart = Trim(basePart.substr(dashIndex + 1));
                const std::optional<int> parsedStart = ParseCronInteger(startPart);
                const std::optional<int> parsedEnd = ParseCronInteger(endPart);
                if (!parsedStart || !parsedEnd) {
                    return false;
                }
                if (sundaySevenAlias && (*parsedStart == 7 || *parsedEnd == 7)) {
                    return false;
                }
                rangeStart = *parsedStart;
                rangeEnd = *parsedEnd;
                if (rangeStart < minValue || rangeStart > maxValue || rangeEnd < minValue || rangeEnd > maxValue || rangeStart > rangeEnd) {
                    return false;
                }
            }
        }

        for (int valueIndex = rangeStart; valueIndex <= rangeEnd; valueIndex += step) {
            if (!TrySetCronValue(spec->allowed, minValue, maxValue, valueIndex)) {
                return false;
            }
        }

        if (segmentEnd == std::wstring::npos) {
            break;
        }
        segmentStart = segmentEnd + 1;
    }

    return true;
}

bool CronFieldMatches(const CronFieldSpec& spec, int value) {
    if (spec.wildcard) {
        return true;
    }
    if (value < 0 || value >= static_cast<int>(spec.allowed.size())) {
        return false;
    }
    return spec.allowed[static_cast<size_t>(value)];
}

bool CronTaskMatchesTime(const CronTask& task, const SYSTEMTIME& time) {
    const int weekday = static_cast<int>(time.wDayOfWeek);
    const bool minuteMatches = CronFieldMatches(task.minute, static_cast<int>(time.wMinute));
    const bool hourMatches = CronFieldMatches(task.hour, static_cast<int>(time.wHour));
    const bool monthMatches = CronFieldMatches(task.month, static_cast<int>(time.wMonth));
    const bool dayOfMonthMatches = CronFieldMatches(task.dayOfMonth, static_cast<int>(time.wDay));
    const bool weekdayMatches = CronFieldMatches(task.weekday, weekday);

    const bool dayOfMonthWildcard = task.dayOfMonth.wildcard;
    const bool weekdayWildcard = task.weekday.wildcard;
    bool dayMatches = false;
    if (dayOfMonthWildcard && weekdayWildcard) {
        dayMatches = true;
    } else if (dayOfMonthWildcard) {
        dayMatches = weekdayMatches;
    } else if (weekdayWildcard) {
        dayMatches = dayOfMonthMatches;
    } else {
        dayMatches = dayOfMonthMatches || weekdayMatches;
    }

    return minuteMatches && hourMatches && monthMatches && dayMatches;
}

void CloseProcessHandle(HANDLE* process) {
    if (process != nullptr && *process != nullptr) {
        CloseHandle(*process);
        *process = nullptr;
    }
}

bool IsProcessStillRunning(HANDLE process) {
    return process != nullptr && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
}

void RefreshCronTaskProcessState(CronTask& task) {
    if (task.runningProcess != nullptr && !IsProcessStillRunning(task.runningProcess)) {
        CloseProcessHandle(&task.runningProcess);
    }
}

void CloseCronTaskProcessHandles() {
    for (CronTask& task : g_state.cronTasks) {
        CloseProcessHandle(&task.runningProcess);
        task.queuedLaunchCount = 0;
    }
}

bool LaunchCronTask(CronTask& task) {
    if (!DoesCurrentHostMatchFilter(task.item.hostFilter)) {
        return true;
    }

    HANDLE launchedProcess = nullptr;
    const bool shouldTrackProcess = task.item.runningProcessPolicy != RunningProcessPolicy::Launch;
    HANDLE* launchedProcessTarget = shouldTrackProcess ? &launchedProcess : nullptr;
    bool launched = false;
    if (task.item.inlineBatchScript.empty()) {
        launched = LaunchProcessCommand(
            task.item.commandLine,
            task.item.workingDirectory,
            task.item.showCommand,
            task.item.priorityClass,
            0,
            launchedProcessTarget,
            &task.item.environmentVariables,
            &task.item.environmentPathPrefixes,
            &task.item);
    } else {
        launched = LaunchInlineBatchScript(task.item, launchedProcessTarget);
    }
    if (!launched) {
        CloseProcessHandle(&launchedProcess);
        return false;
    }

    if (shouldTrackProcess) {
        CloseProcessHandle(&task.runningProcess);
        task.runningProcess = launchedProcess;
    }
    return true;
}

void RunQueuedCronLaunches(CronTask& task) {
    while (task.queuedLaunchCount > 0) {
        RefreshCronTaskProcessState(task);
        if (IsProcessStillRunning(task.runningProcess)) {
            return;
        }

        --task.queuedLaunchCount;
        if (!LaunchCronTask(task)) {
            task.queuedLaunchCount = 0;
            return;
        }
    }
}

void RequestCronTaskLaunch(CronTask& task) {
    RefreshCronTaskProcessState(task);
    if (!IsProcessStillRunning(task.runningProcess)) {
        LaunchCronTask(task);
        return;
    }

    if (task.item.runningProcessPolicy == RunningProcessPolicy::Launch) {
        LaunchCronTask(task);
    } else if (task.item.runningProcessPolicy == RunningProcessPolicy::Skip) {
        return;
    } else if (task.item.runningProcessPolicy == RunningProcessPolicy::Restart) {
        // An intentional restart must not be undone by a keep_alive watchdog:
        // end the watch first, then let the fresh launch install a new one.
        if (KeepAliveEntry* entry = FindKeepAliveEntry(task.item.itemKey)) {
            CancelKeepAliveEntry(*entry);
        }
        TerminateProcess(task.runningProcess, 1);
        WaitForSingleObject(task.runningProcess, kCronRestartTerminateWaitMs);
        CloseProcessHandle(&task.runningProcess);
        LaunchCronTask(task);
    } else if (task.item.runningProcessPolicy == RunningProcessPolicy::QueueOnce) {
        if (task.queuedLaunchCount == 0) {
            task.queuedLaunchCount = 1;
        }
    } else if (task.item.runningProcessPolicy == RunningProcessPolicy::Queue) {
        ++task.queuedLaunchCount;
    }
}

std::wstring BuildAliasPreviewText(std::wstring_view body) {
    std::wstring preview(body);
    for (wchar_t& ch : preview) {
        if (ch == L'\r' || ch == L'\n' || ch == L'\t') {
            ch = L' ';
        }
    }
    constexpr size_t kMaxAliasPreviewLength = 500;
    if (preview.size() > kMaxAliasPreviewLength) {
        preview.resize(kMaxAliasPreviewLength);
        preview += L"...";
    }
    return preview;
}

void LoadAliasCommandItems(bool appendToResultItems) {
    if ((g_state.aliasSupport.sourcePath.empty() && g_state.aliasSupport.shortcutMapPath.empty()) ||
        g_state.aliasSupport.compilerCommand.empty() ||
        !g_state.aliasSupport.compilerReady) {
        return;
    }

    // A missing alias file is not fatal: aliasc still expands ShortcutMap, which
    // the dependency signature and the compiler arguments both track.
    std::error_code error;

    const std::wstring dependencySignature = BuildAliasImportDependencySignature();
    if (g_state.aliasImportCache.valid &&
        g_state.aliasImportCache.dependencySignature == dependencySignature &&
        std::filesystem::exists(g_state.aliasSupport.powershellOutputPath, error) && !error &&
        std::filesystem::exists(g_state.aliasSupport.powershellRunnerPath, error) && !error &&
        std::filesystem::exists(g_state.aliasSupport.cmdOutputPath, error) && !error &&
        std::filesystem::exists(g_state.aliasSupport.posixOutputPath, error) && !error) {
        AppendAliasItemsToCollections(g_state.aliasImportCache.items, appendToResultItems);
        return;
    }

    if (!CompileAliasArtifacts()) {
        if (g_state.aliasImportCache.valid) {
            AppendAliasItemsToCollections(g_state.aliasImportCache.items, appendToResultItems);
        }
        return;
    }

    const std::filesystem::path supportDirectory = GetAliasSupportDirectory();
    const std::wstring listFilePath = (supportDirectory / L"aliasc-powershell-list.txt").wstring();
    const std::wstring plainListArguments = BuildAliasCompilerArguments(
        L"list",
        L"powershell",
        ResolveAliasSourceArgument(),
        {},
        L"windows",
        g_state.aliasSupport.shortcutMapPath);
    const std::wstring workingDirectory = ResolveAliasWorkingDirectory();
    // Ask for the richer output that carries each definition body. Older aliasc
    // builds do not understand --format, so fall back to the name-only list.
    bool listed = false;
    if (g_state.aliasSupport.showDefinition) {
        listed = RunAliasCompilerToFile(
            g_state.aliasSupport.compilerCommand,
            plainListArguments + L" --format tsv",
            listFilePath,
            workingDirectory,
            g_state.aliasSupport.stderrPaths.list);
    }
    if (!listed) {
        listed = RunAliasCompilerToFile(
            g_state.aliasSupport.compilerCommand,
            plainListArguments,
            listFilePath,
            workingDirectory,
            g_state.aliasSupport.stderrPaths.list);
    }
    if (!listed) {
        // Even a failed list can carry the reason (e.g. an unreadable source),
        // so report what ran before bailing out.
        ReportAliasCompilerDiagnostics(CollectAliasCompilerDiagnostics());
        if (g_state.aliasImportCache.valid) {
            AppendAliasItemsToCollections(g_state.aliasImportCache.items, appendToResultItems);
        }
        return;
    }
    // The list step is where an invalid ShortcutMap turns into a silently
    // short import (aliasc still exits 0), so surface its stderr before the
    // shortened item list is cached.
    ReportAliasCompilerDiagnostics(CollectAliasCompilerDiagnostics());

    std::wstringstream stream(LoadUtf8TextFile(listFilePath));
    std::wstring line;
    std::vector<LaunchItem> importedItems;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == L'\r') {
            line.pop_back();
        }
        const size_t separator = line.find(L'\t');
        std::wstring name = separator == std::wstring::npos ? line : line.substr(0, separator);
        name = Trim(name);
        if (name.empty()) {
            continue;
        }
        const std::wstring definitionBody = separator == std::wstring::npos
            ? std::wstring()
            : UnescapeCacheField(line.substr(separator + 1));

        LaunchItem item {};
        item.name = name;
        item.commandLine = MakeAliasRunnerCommandLine(
            g_state.aliasSupport.powershellRunnerPath,
            name);
        if (g_state.aliasSupport.showDefinition && !definitionBody.empty()) {
            item.description = BuildAliasPreviewText(definitionBody);
        } else {
            item.description = L"aliasc PowerShell alias: " + name;
        }
        item.sourceKind = ItemSourceKind::AliasDsl;
        item.showCommand = g_state.aliasSupport.showCommand;
        if (item.name.empty() || item.commandLine.empty()) {
            continue;
        }

        PopulateSearchFields(item);
        item.itemKey = BuildItemKey(item.sourceKind, BuildCommandIdentity(item), item.workingDirectory);
        importedItems.push_back(std::move(item));
    }

    g_state.aliasImportCache.dependencySignature = dependencySignature;
    g_state.aliasImportCache.items = importedItems;
    g_state.aliasImportCache.valid = true;
    AppendAliasItemsToCollections(g_state.aliasImportCache.items, appendToResultItems);
}

// ----------------------------------------------------------------------------
// Scoopx: search software that scoopx has cached but never installed
// ----------------------------------------------------------------------------

std::wstring GetScoopxSupportDirectory() {
    const std::wstring localAppDataDirectory = GetLocalAppDataDirectory();
    if (!localAppDataDirectory.empty()) {
        return (std::filesystem::path(localAppDataDirectory) / L"scoopx-support").wstring();
    }
    return (std::filesystem::path(GetModuleDirectory()) / L"scoopx-support").wstring();
}

std::wstring GetScoopxExportPath() {
    return (std::filesystem::path(GetScoopxSupportDirectory()) / L"scoopx-export.json").wstring();
}

std::wstring GetScoopxStderrPath() {
    return (std::filesystem::path(GetScoopxSupportDirectory()) / L"scoopx-export.stderr.txt").wstring();
}

std::wstring GetScoopxDiagnosticsLogPath() {
    return (std::filesystem::path(GetScoopxSupportDirectory()) / L"scoopx-diagnostics.log").wstring();
}

// The cache root scoopx would use. Only needed to notice that a new package was
// cached; index.json alone would miss a purge that removed a root on disk.
std::wstring GetScoopxCacheDirectory() {
    std::error_code error;
    std::wstring dataDirectory = g_state.scoopxConfig.dataDirectory;
    if (dataDirectory.empty()) {
        // What the last export reported (it honours $env:SCOOPX_DATA on its own),
        // then the default location.
        dataDirectory = g_state.scoopxImportCache.resolvedDataRoot;
    }
    if (dataDirectory.empty()) {
        // GetLocalAppDataDirectory() already appends DoRun's own folder, so the
        // scoopx root has to be read from the environment instead.
        std::array<wchar_t, MAX_PATH> buffer {};
        const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0 || length >= buffer.size()) {
            return L"";
        }
        dataDirectory = (std::filesystem::path(std::wstring(buffer.data(), length)) / L"scoopx").wstring();
    }
    std::wstring cacheDirectory = (std::filesystem::path(dataDirectory) / L"cache").wstring();
    if (!std::filesystem::is_directory(cacheDirectory, error) || error) {
        return L"";
    }
    return cacheDirectory;
}

void AppendSignatureEntry(std::wostringstream& signature, const std::wstring& label, std::wstring_view path) {
    std::error_code error;
    const bool exists = !path.empty() && std::filesystem::exists(std::wstring(path), error) && !error;
    long long tickCount = 0;
    if (exists) {
        error.clear();
        const auto lastWriteTime = std::filesystem::last_write_time(std::wstring(path), error);
        if (!error) {
            tickCount = static_cast<long long>(lastWriteTime.time_since_epoch().count());
        }
    }
    signature << label << L'=' << path << L'|' << (exists ? 1 : 0) << L'|' << tickCount << L'\n';
}

std::wstring BuildScoopxImportDependencySignature() {
    if (!g_state.scoopxConfig.enabled || g_state.scoopxConfig.bin.empty()) {
        return L"";
    }

    std::wostringstream signature;
    signature << L"bin=" << g_state.scoopxConfig.bin << L'\n';
    signature << L"data=" << g_state.scoopxConfig.dataDirectory << L'\n';
    signature << L"mode=" << g_state.scoopxConfig.launchMode << L'\n';
    signature << L"show=" << g_state.scoopxConfig.showCommand << L'\n';
    signature << L"description=" << (g_state.scoopxConfig.showDescription ? 1 : 0) << L'\n';

    // A newly cached package changes the cache directory's mtime, and a purge
    // changes it too; index.json is the second half (a re-install of the same
    // package rewrites it without touching the directory listing).
    if (const std::wstring cacheDirectory = GetScoopxCacheDirectory(); !cacheDirectory.empty()) {
        AppendSignatureEntry(signature, L"cache", cacheDirectory);
        AppendSignatureEntry(signature, L"index",
            (std::filesystem::path(cacheDirectory).parent_path() / L"index.json").wstring());
    }

    // A scoopx update can change the export without touching the cache (an
    // older build has no `cache export` at all), so the script's mtime counts.
    const std::wstring binPath = std::filesystem::path(g_state.scoopxConfig.bin).has_parent_path()
        ? g_state.scoopxConfig.bin
        : FindScoopxOnPath();
    if (!binPath.empty()) {
        AppendSignatureEntry(signature, L"binfile", binPath);
    }
    return signature.str();
}

void ReportScoopxDiagnostics(const std::wstring& diagnostics) {
    if (diagnostics.empty()) {
        if (!g_state.reportedScoopxDiagnostics.empty()) {
            g_state.reportedScoopxDiagnostics.clear();
            g_state.pendingScoopxNotice = false;
            AppendUtf8TextFile(GetScoopxDiagnosticsLogPath(), FormatLocalTimestampPrefix() + L"[cleared]\n");
            AppendHotkeyDebugLog(L"scoopx diagnostics cleared.");
        }
        return;
    }
    if (diagnostics == g_state.reportedScoopxDiagnostics) {
        return;
    }
    g_state.reportedScoopxDiagnostics = diagnostics;

    std::wstring collapsed;
    for (const wchar_t ch : diagnostics) {
        if (ch == L'\r' || ch == L'\n') {
            if (collapsed.empty() || collapsed.back() != L' ') {
                collapsed.push_back(L' ');
            }
            continue;
        }
        collapsed.push_back(ch);
    }
    AppendUtf8TextFile(GetScoopxDiagnosticsLogPath(), FormatLocalTimestampPrefix() + Trim(collapsed) + L"\n");
    AppendHotkeyDebugLog(L"scoopx diagnostics: " + Trim(collapsed));

    // Reloads can run while the user is typing, so the box is deferred to the
    // next time the launcher is shown (same rule as the aliasc diagnostics).
    g_state.pendingScoopxNotice = true;
}

void ShowPendingScoopxNotice() {
    if (!g_state.pendingScoopxNotice || g_state.reportedScoopxDiagnostics.empty()) {
        return;
    }
    if (g_state.hostWindow == nullptr) {
        return;
    }

    g_state.pendingScoopxNotice = false;
    const std::wstring message =
        L"scoopx could not list its cached software, so those entries are missing from the launcher:\n\n" +
        g_state.reportedScoopxDiagnostics +
        L"\n\nCheck Scoopx.BIN in DoRun.yaml (it must be scoopx.bat) and that scoopx runs from a terminal.\n"
        L"Details: " + GetScoopxDiagnosticsLogPath();
    MessageBoxW(
        g_state.launcherWindow != nullptr ? g_state.launcherWindow : g_state.hostWindow,
        message.c_str(),
        L"DoRun Scoopx Import",
        MB_OK | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST);
}

std::wstring BuildScoopxCommandLine(std::wstring_view bin, std::wstring_view dataDirectory, std::wstring_view arguments) {
    std::wstring commandLine = QuoteCommandLineArgument(std::wstring(bin));
    if (!dataDirectory.empty()) {
        commandLine += L" --data-dir " + QuoteCommandLineArgument(std::wstring(dataDirectory));
    }
    commandLine += L" ";
    commandLine += arguments;
    return commandLine;
}

// Run `scoopx cache export --json` once and return the parsed document.
bool RunScoopxExport(std::wstring_view workingDirectory, JsonValue& out, std::wstring& diagnostics) {
    std::error_code error;
    const std::filesystem::path supportDirectory = GetScoopxSupportDirectory();
    std::filesystem::create_directories(supportDirectory, error);
    if (error) {
        diagnostics = L"Cannot create " + supportDirectory.wstring() + L" (error " +
            std::to_wstring(error.value()) + L")";
        return false;
    }

    const std::wstring exportPath = GetScoopxExportPath();
    const std::wstring stderrPath = GetScoopxStderrPath();
    std::filesystem::remove(exportPath, error);
    error.clear();
    std::filesystem::remove(stderrPath, error);

    // Never let a half-written document be read back as an empty cache: the
    // redirect target does not exist until the process writes it, so a failed
    // run leaves no file at all and the caller keeps its previous import.
    std::wstring inner = BuildScoopxCommandLine(
        g_state.scoopxConfig.bin,
        g_state.scoopxConfig.dataDirectory,
        L"cache export --json --compress") +
        L" > " + QuoteCommandLineArgument(exportPath) +
        L" 2> " + QuoteCommandLineArgument(stderrPath);
    const std::wstring commandLine = L"cmd.exe /d /c \"" + inner + L"\"";
    if (!RunProcessAndWaitHidden(commandLine, workingDirectory)) {
        const std::wstring stderrText = Trim(LoadOemTextFile(stderrPath));
        diagnostics = stderrText.empty()
            ? L"scoopx exited with an error (bin: " + g_state.scoopxConfig.bin + L")"
            : stderrText;
        return false;
    }

    const std::wstring document = LoadUtf8TextFile(exportPath);
    bool parsed = !document.empty() && ParseJson(document, out);
    if (!parsed) {
        // An older scoopx (or a redirected stdout it did not set to UTF-8)
        // writes the document in the console code page. The JSON structure
        // stays ASCII, so a second decode is enough to read non-ASCII strings.
        const std::wstring oemDocument = LoadOemTextFile(exportPath);
        if (!oemDocument.empty() && oemDocument != document) {
            parsed = ParseJson(oemDocument, out);
        }
    }
    if (!parsed) {
        const std::wstring stderrText = Trim(LoadOemTextFile(stderrPath));
        if (!stderrText.empty()) {
            diagnostics = stderrText;
        } else if (document.empty()) {
            diagnostics = L"scoopx printed nothing";
        } else {
            diagnostics = L"scoopx printed output DoRun cannot read (expected `cache export --json`); "
                L"update scoopx or point Scoopx.BIN at scoopx.bat. First bytes: " +
                document.substr(0, 120);
        }
        return false;
    }
    const std::wstring stderrText = Trim(LoadOemTextFile(stderrPath));
    if (!stderrText.empty()) {
        // Non-fatal: a warning (e.g. an unreadable index) still leaves a usable
        // document, but it is worth logging once.
        AppendHotkeyDebugLog(L"scoopx export stderr: " + stderrText);
    }
    return true;
}

// Turn one export entry point into a launcher item.
LaunchItem MakeScoopxItem(
    const JsonValue& entry,
    const JsonValue& point,
    std::wstring_view package,
    std::wstring_view version,
    std::wstring_view description,
    const std::vector<std::wstring>* envAddPath,
    const JsonValue* envSet) {
    LaunchItem item {};
    item.name = point.GetString(L"label");
    if (item.name.empty()) {
        return item;
    }
    // Shortcut labels can be nested ('7-Zip\7-Zip File Manager'); the launcher
    // shows one line per entry, so the path separator becomes a separator.
    for (wchar_t& ch : item.name) {
        if (ch == L'\\' || ch == L'/') {
            ch = L' ';
        }
    }
    item.name = Trim(item.name);
    if (item.name.empty()) {
        return item;
    }

    const std::wstring path = point.GetString(L"path");
    if (path.empty()) {
        return item;
    }

    // Direct mode runs the cached executable with the package's environment:
    // no scoopx process, no console window. Scoopx mode re-enters scoopx, which
    // also handles shims and shell scripts, at the cost of a process and a
    // flash of console.
    if (g_state.scoopxConfig.launchMode == L"scoopx") {
        const std::wstring label = point.GetString(L"label");
        item.commandLine = BuildScoopxCommandLine(
            g_state.scoopxConfig.bin,
            g_state.scoopxConfig.dataDirectory,
            L"--silent --cached-only --from " + QuoteCommandLineArgument(std::wstring(package)) + L" " +
                QuoteCommandLineArgument(label));
    } else {
        item.commandLine = QuoteCommandLineArgument(path);
        for (const std::wstring& argument : point.GetStringArray(L"args")) {
            item.commandLine += L" " + QuoteCommandLineArgument(argument);
        }
    }

    const std::wstring appDirectory = entry.GetString(L"app_dir");
    item.workingDirectory = appDirectory.empty() ? std::wstring() : appDirectory;
    const std::wstring kind = point.GetString(L"kind");

    if (g_state.scoopxConfig.showDescription) {
        std::wstring preview = L"scoopx ";
        preview += kind.empty() ? std::wstring_view(L"cached") : std::wstring_view(kind);
        preview += L": ";
        preview += package;
        if (!version.empty()) {
            preview += L" ";
            preview += version;
        }
        if (!description.empty()) {
            // \u00B7 is U+00B7 MIDDLE DOT, written as an escape so the literal
            // does not depend on the compiler's source charset.
            preview += L" \u00B7 ";
            for (const wchar_t ch : description) {
                preview.push_back(ch == L'\r' || ch == L'\n' || ch == L'\t' ? L' ' : ch);
            }
        }
        item.description = std::move(preview);
    } else {
        item.description = L"scoopx: " + std::wstring(package);
    }

    // The environment the package expects. Without it a cached GUI app can
    // start with an empty config directory or miss its own DLL directory.
    if (envAddPath != nullptr) {
        for (const std::wstring& directory : *envAddPath) {
            if (!directory.empty()) {
                item.environmentPathPrefixes.push_back(directory);
            }
        }
    }
    if (envSet != nullptr && envSet->kind == JsonValue::Kind::Object) {
        for (const auto& member : envSet->members) {
            if (member.first.empty() || member.second.kind != JsonValue::Kind::String) {
                continue;
            }
            item.environmentVariables.emplace_back(member.first, member.second.text);
        }
    }

    item.sourceKind = ItemSourceKind::Scoopx;
    item.showCommand = g_state.scoopxConfig.showCommand;
    return item;
}

// Map one export document to launcher items. Returns false when the document
// has no usable 'entries' array.
bool BuildScoopxItems(const JsonValue& document, std::vector<LaunchItem>& out) {
    const JsonValue* entries = document.Find(L"entries");
    if (entries == nullptr || entries->kind != JsonValue::Kind::Array) {
        return false;
    }

    for (const JsonValue& entry : entries->elements) {
        if (entry.kind != JsonValue::Kind::Object) {
            continue;
        }
        // 'incomplete' is failed-install residue and 'no-entry-point' is a
        // package with nothing to run; neither can be launched.
        const std::wstring status = entry.GetString(L"status");
        if (status != L"cached" && status != L"unindexed") {
            continue;
        }
        const std::wstring package = entry.GetString(L"package");
        if (package.empty()) {
            continue;
        }
        const std::wstring version = entry.GetString(L"version");
        const std::wstring description = entry.GetString(L"description");
        const std::vector<std::wstring> envAddPath = entry.GetStringArray(L"env_add_path");
        const JsonValue* envSet = entry.Find(L"env_set");

        const JsonValue* points = entry.Find(L"entry_points");
        if (points == nullptr || points->kind != JsonValue::Kind::Array) {
            continue;
        }
        // Two entry points of one package can share a label: a GUI shortcut and
        // a console bin both called 'fmedia'. The first keeps the label; the
        // next one is named after its own executable, which is exactly what
        // tells them apart (fmedia vs fmedia-gui).
        std::unordered_set<std::wstring> usedNames;
        for (const JsonValue& point : points->elements) {
            if (point.kind != JsonValue::Kind::Object) {
                continue;
            }
            LaunchItem item = MakeScoopxItem(entry, point, package, version, description, &envAddPath, envSet);
            if (item.name.empty() || item.commandLine.empty()) {
                continue;
            }
            std::wstring nameKey = NormalizeCommandNameKey(item.name);
            if (usedNames.contains(nameKey)) {
                const std::wstring stem =
                    std::filesystem::path(point.GetString(L"path")).stem().wstring();
                if (!stem.empty() && !usedNames.contains(NormalizeCommandNameKey(stem))) {
                    item.name = stem;
                    nameKey = NormalizeCommandNameKey(item.name);
                }
            }
            usedNames.insert(nameKey);
            PopulateSearchFields(item);
            item.itemKey = BuildItemKey(item.sourceKind, BuildCommandIdentity(item), item.workingDirectory);
            out.push_back(std::move(item));
        }
    }
    return true;
}

std::wstring GetScoopxSignaturePath() {
    return (std::filesystem::path(GetScoopxSupportDirectory()) / L"scoopx-export.signature").wstring();
}

// Compare signatures ignoring line-ending style: SaveUtf8TextFile writes CRLF,
// the in-memory signature uses LF.
std::wstring NormalizeSignatureText(std::wstring_view text) {
    std::wstring normalized(Trim(text));
    normalized.erase(std::remove(normalized.begin(), normalized.end(), L'\r'), normalized.end());
    return normalized;
}

// Reuse the export a previous DoRun left on disk when the cache has not changed
// since. Starting scoopx costs about two seconds (PowerShell startup), and that
// would otherwise be paid on every launch.
bool TryLoadScoopxItemsFromDisk(
    const std::wstring& dependencySignature,
    std::vector<LaunchItem>& out,
    std::wstring& resolvedDataRoot) {
    const std::wstring recordedSignature = LoadUtf8TextFile(GetScoopxSignaturePath());
    if (recordedSignature.empty() ||
        NormalizeSignatureText(recordedSignature) != NormalizeSignatureText(dependencySignature)) {
        return false;
    }
    const std::wstring document = LoadUtf8TextFile(GetScoopxExportPath());
    if (document.empty()) {
        return false;
    }
    JsonValue parsed;
    if (!ParseJson(document, parsed)) {
        return false;
    }
    out.clear();
    if (!BuildScoopxItems(parsed, out)) {
        out.clear();
        return false;
    }
    resolvedDataRoot = parsed.GetString(L"data_root");
    return true;
}

void SaveScoopxSignature(const std::wstring& dependencySignature) {
    std::error_code error;
    std::filesystem::create_directories(GetScoopxSupportDirectory(), error);
    SaveUtf8TextFile(GetScoopxSignaturePath(), dependencySignature);
}

void LoadScoopxCommandItems(bool appendToResultItems) {
    if (!g_state.scoopxConfig.enabled || g_state.scoopxConfig.bin.empty()) {
        return;
    }

    const std::wstring dependencySignature = BuildScoopxImportDependencySignature();
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG refreshIntervalMs =
        static_cast<ULONGLONG>(std::max(g_state.scoopxConfig.refreshMinutes, 0)) * 60ULL * 1000ULL;
    const ULONGLONG retryBackoffMs = refreshIntervalMs != 0 ? refreshIntervalMs : 60000ULL;

    const bool itemsCurrent = g_state.scoopxImportCache.valid &&
        g_state.scoopxImportCache.dependencySignature == dependencySignature;
    const bool refreshDue = itemsCurrent && refreshIntervalMs != 0 &&
        g_state.scoopxImportCache.lastRunTick != 0 &&
        (now - g_state.scoopxImportCache.lastRunTick) >= refreshIntervalMs;
    if (itemsCurrent && !refreshDue) {
        AppendAliasItemsToCollections(g_state.scoopxImportCache.items, appendToResultItems);
        return;
    }

    // The last export failed for this same cache state: keep whatever was
    // imported before and wait out the backoff instead of blocking the UI on
    // every launcher open.
    if (!itemsCurrent &&
        g_state.scoopxImportCache.lastAttemptSignature == dependencySignature &&
        g_state.scoopxImportCache.lastAttemptTick != 0 &&
        (now - g_state.scoopxImportCache.lastAttemptTick) < retryBackoffMs) {
        if (g_state.scoopxImportCache.valid) {
            AppendAliasItemsToCollections(g_state.scoopxImportCache.items, appendToResultItems);
        }
        return;
    }

    std::vector<LaunchItem> importedItems;
    std::wstring resolvedDataRoot;
    bool haveItems = false;

    // 1. The document a previous run left on disk, if the cache has not moved
    //    since: no subprocess at all. A due time-based refresh skips this on
    //    purpose, otherwise REFRESH_MINUTES would never actually re-run.
    if (!refreshDue && TryLoadScoopxItemsFromDisk(dependencySignature, importedItems, resolvedDataRoot)) {
        haveItems = true;
        ReportScoopxDiagnostics(L"");
        AppendHotkeyDebugLog(L"scoopx: reused the saved export (" +
            std::to_wstring(importedItems.size()) + L" items)");
    }

    // 2. Ask scoopx. scoopx.bat resolves its own directory, so the launcher's
    //    directory is as good a working directory as any.
    if (!haveItems) {
        JsonValue document;
        std::wstring diagnostics;
        g_state.scoopxImportCache.lastAttemptSignature = dependencySignature;
        g_state.scoopxImportCache.lastAttemptTick = now;
        if (!RunScoopxExport(GetModuleDirectory(), document, diagnostics)) {
            ReportScoopxDiagnostics(diagnostics);
            if (g_state.scoopxImportCache.valid) {
                // Keep showing what was imported last time instead of dropping
                // every scoopx entry because one run failed.
                AppendAliasItemsToCollections(g_state.scoopxImportCache.items, appendToResultItems);
            }
            return;
        }
        ReportScoopxDiagnostics(L"");
        resolvedDataRoot = document.GetString(L"data_root");
        if (!BuildScoopxItems(document, importedItems)) {
            ReportScoopxDiagnostics(L"scoopx returned a document without an 'entries' array");
            return;
        }
        // Only a document that mapped cleanly is worth reusing next time.
        SaveScoopxSignature(dependencySignature);
    }

    if (!resolvedDataRoot.empty()) {
        g_state.scoopxImportCache.resolvedDataRoot = resolvedDataRoot;
    }
    g_state.scoopxImportCache.dependencySignature = dependencySignature;
    g_state.scoopxImportCache.items = std::move(importedItems);
    g_state.scoopxImportCache.valid = true;
    g_state.scoopxImportCache.lastRunTick = now;
    AppendAliasItemsToCollections(g_state.scoopxImportCache.items, appendToResultItems);
}

void LoadCommandItems(bool appendToResultItems = true) {
    g_state.commandItemsByName.clear();
    g_state.reportedKeepAliveProblems.clear();
    LoadAliasCommandItems(appendToResultItems);
    LoadScoopxCommandItems(appendToResultItems);

    std::wifstream stream(FindConfigPath(kCommandFileName));
    if (!stream.is_open()) {
        return;
    }
    stream.imbue(std::locale(".UTF-8"));

    // The file is read as a line list so an item can consume the property block
    // that belongs to it (`name:command` followed by `{ ... }`) without taking
    // lines another item still needs.
    std::vector<std::wstring> lines;
    std::wstring line;
    while (std::getline(stream, line)) {
        lines.push_back(line);
    }

    for (size_t lineIndex = 0; lineIndex < lines.size(); ++lineIndex) {
        std::wstring trimmedLine = Trim(lines[lineIndex]);
        if (IsCommandCommentLine(trimmedLine)) {
            continue;
        }
        if (IsCommandBlockStart(trimmedLine, L"STARTUP")) {
            lineIndex = SkipCommandBlockAt(lines, lineIndex);
            continue;
        }
        if (IsCommandBlockStart(trimmedLine, L"CRON")) {
            lineIndex = SkipCommandBlockAt(lines, lineIndex);
            continue;
        }
        if (IsCommandBlockStart(trimmedLine, L"HOTKEY") || IsCommandBlockStart(trimmedLine, L"HOTKEYS")) {
            lineIndex = SkipCommandBlockAt(lines, lineIndex);
            continue;
        }

        // A block can be written on the item line (`name:command{` and the
        // properties on the following lines, or `name:command{ keep_alive:
        // crash_only }` all on one line) or opened on the line after the item.
        // All three forms belong to the item: a plain Command.conf line has no
        // other way to carry working_directory, host_filter or keep_alive, and
        // the old reader silently skipped the block and dropped the item.
        std::vector<std::wstring> inlineProperties;
        const bool hasInlinePropertyBlock = SplitTrailingInlinePropertyBlock(&trimmedLine, &inlineProperties);
        bool hasOpenPropertyBlock = false;
        if (!hasInlinePropertyBlock && trimmedLine.ends_with(L"{")) {
            trimmedLine.pop_back();
            trimmedLine = Trim(trimmedLine);
            hasOpenPropertyBlock = true;
        }

        std::vector<std::wstring> fields = SplitCommandFields(trimmedLine);
        const bool blockStartsOnNextLine = !hasOpenPropertyBlock && !hasInlinePropertyBlock &&
            lineIndex + 1 < lines.size() && Trim(lines[lineIndex + 1]) == L"{";
        // `name::{` keeps meaning "the block is the batch script": the command
        // field of that line stays empty. A block after a real command carries
        // properties instead, so the same `{` never means two things.
        const bool startsInlineBatch = (hasOpenPropertyBlock || blockStartsOnNextLine) &&
            fields.size() >= 2 && fields[1].empty();
        const bool startsPropertyBlock = !startsInlineBatch &&
            (hasOpenPropertyBlock || blockStartsOnNextLine || hasInlinePropertyBlock);

        std::vector<std::wstring> blockLines;
        bool blockClosed = true;
        if (startsInlineBatch || startsPropertyBlock) {
            blockClosed = !(hasOpenPropertyBlock || blockStartsOnNextLine);
        }
        if (!blockClosed) {
            size_t blockIndex = hasOpenPropertyBlock ? lineIndex + 1 : lineIndex + 2;
            while (blockIndex < lines.size()) {
                if (Trim(lines[blockIndex]) == L"}") {
                    blockClosed = true;
                    break;
                }
                blockLines.push_back(lines[blockIndex]);
                ++blockIndex;
            }
            lineIndex = blockIndex;
        }

        if (fields.size() < 2) {
            continue;
        }

        LaunchItem item {};
        item.name = ExpandCommandVariables(UnescapeCommandField(StripOuterQuotes(fields[0])));
        item.sourceKind = ItemSourceKind::CommandConf;

        if (!blockClosed) {
            // An unterminated property block is a typo; dropping the item is
            // better than applying half of it and letting its lines leak into
            // the item list.
            continue;
        }

        if (startsInlineBatch) {
            if (fields.size() > 2 && !fields[2].empty()) {
                item.workingDirectory = ExpandCommandVariables(UnescapeCommandField(StripOuterQuotes(fields[2])));
            }
            if (fields.size() > 3 && !fields[3].empty()) {
                item.showCommand = _wtoi(fields[3].c_str());
            }
            if (fields.size() > 4 && !fields[4].empty()) {
                item.priorityClass = static_cast<DWORD>(_wtoi(fields[4].c_str()));
            }

            std::wstring script;
            for (const std::wstring& blockLine : blockLines) {
                script += blockLine;
                script += L"\n";
            }
            item.inlineBatchScript = std::move(script);
            item.description = item.inlineBatchScript;
        } else {
            if (!ApplyCommandOptionsFromFields(item, fields, 1)) {
                continue;
            }
            // Command options first, then the block, so a block can override the
            // positional fields (`name:cmd:old-cwd{ working_directory: new }`).
            for (const std::wstring& propertyLine : blockLines) {
                const std::wstring trimmedPropertyLine = Trim(propertyLine);
                if (trimmedPropertyLine.empty() || IsCommandCommentLine(trimmedPropertyLine)) {
                    continue;
                }
                if (const std::optional<std::pair<std::wstring, std::wstring>> property =
                        ParseCommandPropertyLine(trimmedPropertyLine)) {
                    ApplyCommandProperty(item, property->first, property->second);
                }
            }
            for (const std::wstring& propertyLine : inlineProperties) {
                if (const std::optional<std::pair<std::wstring, std::wstring>> property =
                        ParseCommandPropertyLine(propertyLine)) {
                    ApplyCommandProperty(item, property->first, property->second);
                }
            }
        }

        PopulateSearchFields(item);
        item.itemKey = BuildItemKey(item.sourceKind, BuildCommandIdentity(item), item.workingDirectory);
        const std::wstring nameKey = NormalizeCommandNameKey(item.name);
        if (!nameKey.empty()) {
            g_state.commandItemsByName.insert_or_assign(nameKey, item);
        }
        if (appendToResultItems) {
            g_state.items.push_back(std::move(item));
        }
    }
}

void LoadCronTasks() {
    CloseCronTaskProcessHandles();
    g_state.cronTasks.clear();

    std::wifstream stream(FindConfigPath(kCommandFileName));
    if (!stream.is_open()) {
        return;
    }
    stream.imbue(std::locale(".UTF-8"));

    std::wstring line;
    while (std::getline(stream, line)) {
        const std::wstring trimmedLine = Trim(line);
        if (IsCommandCommentLine(trimmedLine) || !IsCommandBlockStart(trimmedLine, L"CRON")) {
            continue;
        }

        const std::vector<std::wstring> cronLines = ReadNestedCommandBlock(stream);
        for (size_t index = 0; index < cronLines.size(); ++index) {
            std::wstring cronLine = Trim(cronLines[index]);
            if (IsCommandCommentLine(cronLine)) {
                continue;
            }

            const bool hasPropertyBlock = StripTrailingCommandPropertyBlockStart(&cronLine);
            const std::optional<CronLineParts> parsedLine = ParseCronLineParts(cronLine);
            if (!parsedLine) {
                continue;
            }

            CronTask task {};
            if (!ParseCronFieldSpec(parsedLine->minute, 0, 59, false, &task.minute) ||
                !ParseCronFieldSpec(parsedLine->hour, 0, 23, false, &task.hour) ||
                !ParseCronFieldSpec(parsedLine->dayOfMonth, 1, 31, false, &task.dayOfMonth) ||
                !ParseCronFieldSpec(parsedLine->month, 1, 12, false, &task.month) ||
                !ParseCronFieldSpec(parsedLine->weekday, 0, 7, true, &task.weekday)) {
                continue;
            }

            const std::vector<std::wstring> commandFields = SplitStartupCommandFields(parsedLine->command);
            if (!ApplyCommandOptionsFromFields(task.item, commandFields, 0)) {
                continue;
            }
            if (hasPropertyBlock) {
                ++index;
                ApplyCommandPropertyBlock(task.item, cronLines, &index);
                if (index > 0) {
                    --index;
                }
            } else if (index + 1 < cronLines.size() && Trim(cronLines[index + 1]) == L"{") {
                index += 2;
                ApplyCommandPropertyBlock(task.item, cronLines, &index);
                if (index > 0) {
                    --index;
                }
            }

            // Normalize before storing: /kill matches watches by
            // normalizedCommandBaseName, and the keep-alive entry is keyed by
            // itemKey.
            PopulateSearchFields(task.item);
            task.item.itemKey = BuildItemKey(
                task.item.sourceKind,
                BuildCommandIdentity(task.item),
                task.item.workingDirectory);
            g_state.cronTasks.push_back(std::move(task));
        }
    }
}

void LoadManagedHotkeys() {
    UnregisterManagedHotkeys();
    g_state.managedHotkeys.clear();

    std::wifstream stream(FindConfigPath(kCommandFileName));
    if (!stream.is_open()) {
        return;
    }
    stream.imbue(std::locale(".UTF-8"));

    std::wstring line;
    while (std::getline(stream, line)) {
        const std::wstring trimmedLine = Trim(line);
        if (IsCommandCommentLine(trimmedLine) ||
            (!IsCommandBlockStart(trimmedLine, L"HOTKEY") && !IsCommandBlockStart(trimmedLine, L"HOTKEYS"))) {
            continue;
        }

        const std::vector<std::wstring> hotkeyLines = ReadNestedCommandBlock(stream);
        for (size_t index = 0; index < hotkeyLines.size(); ++index) {
            std::wstring hotkeyLine = Trim(hotkeyLines[index]);
            if (IsCommandCommentLine(hotkeyLine)) {
                continue;
            }

            const bool hasPropertyBlock = StripTrailingCommandPropertyBlockStart(&hotkeyLine);
            const std::vector<std::wstring> fields = SplitCommandFields(hotkeyLine);
            if (fields.size() < 2) {
                continue;
            }

            ManagedHotkey hotkeyEntry {};
            hotkeyEntry.spec = Trim(fields[0]);
            if (!ParseManagedHotkeySpec(fields[0], &hotkeyEntry.hotkey)) {
                continue;
            }

            hotkeyEntry.item.name = L"[Hotkey] " + Trim(fields[0]);
            hotkeyEntry.item.sourceKind = ItemSourceKind::CommandConf;
            const std::vector<std::wstring> commandFields(fields.begin() + 1, fields.end());
            if (!ApplyCommandOptionsFromFields(hotkeyEntry.item, commandFields, 0)) {
                continue;
            }
            if (hasPropertyBlock) {
                ++index;
                ApplyCommandPropertyBlock(hotkeyEntry.item, hotkeyLines, &index);
                if (index > 0) {
                    --index;
                }
            } else if (index + 1 < hotkeyLines.size() && Trim(hotkeyLines[index + 1]) == L"{") {
                index += 2;
                ApplyCommandPropertyBlock(hotkeyEntry.item, hotkeyLines, &index);
                if (index > 0) {
                    --index;
                }
            }

            PopulateSearchFields(hotkeyEntry.item);
            hotkeyEntry.item.itemKey = BuildItemKey(
                hotkeyEntry.item.sourceKind,
                BuildCommandIdentity(hotkeyEntry.item),
                hotkeyEntry.item.workingDirectory);
            AppendHotkeyDebugLog(L"Loaded managed hotkey: " + hotkeyEntry.spec + L" -> " + hotkeyEntry.item.commandLine);
            g_state.managedHotkeys.push_back(std::move(hotkeyEntry));
        }
    }
}

void RunNamedGroup(const std::wstring& groupName) {
    if (groupName.empty()) {
        return;
    }

    std::wifstream stream(FindConfigPath(kCommandFileName));
    if (!stream.is_open()) {
        return;
    }
    stream.imbue(std::locale(".UTF-8"));

    std::wstring line;
    while (std::getline(stream, line)) {
        const std::wstring trimmedLine = Trim(line);
        if (IsCommandCommentLine(trimmedLine) || !IsCommandBlockStart(trimmedLine, groupName)) {
            continue;
        }

        const std::vector<std::wstring> startupLines = ReadNestedCommandBlock(stream);
        for (size_t index = 0; index < startupLines.size(); ++index) {
            std::wstring startupLine = Trim(startupLines[index]);
            if (IsCommandCommentLine(startupLine)) {
                continue;
            }

            const bool hasPropertyBlock = StripTrailingCommandPropertyBlockStart(&startupLine);
            LaunchItem item {};
            const std::vector<std::wstring> fields = SplitStartupCommandFields(startupLine);
            if (!ApplyCommandOptionsFromFields(item, fields, 0)) {
                continue;
            }
            if (hasPropertyBlock) {
                ++index;
                ApplyCommandPropertyBlock(item, startupLines, &index);
                if (index > 0) {
                    --index;
                }
            } else if (index + 1 < startupLines.size() && Trim(startupLines[index + 1]) == L"{") {
                index += 2;
                ApplyCommandPropertyBlock(item, startupLines, &index);
                if (index > 0) {
                    --index;
                }
            }

            if (!DoesCurrentHostMatchFilter(item.hostFilter)) {
                continue;
            }

            // A group item can carry keep_alive too, and the watchdog keys
            // entries by itemKey: both fields are needed before the launch.
            PopulateSearchFields(item);
            item.itemKey = BuildItemKey(item.sourceKind, BuildCommandIdentity(item), item.workingDirectory);

            if (item.inlineBatchScript.empty()) {
                LaunchProcessCommand(item.commandLine, item.workingDirectory, item.showCommand, item.priorityClass, 0, nullptr, &item.environmentVariables, &item.environmentPathPrefixes, &item);
            } else {
                LaunchInlineBatchScript(item);
            }
        }
    }
}

void RunStartupCommands() {
    RunNamedGroup(L"STARTUP");
}

void RunCronTasks() {
    if (g_state.cronTasks.empty()) {
        return;
    }

    SYSTEMTIME localTime {};
    GetLocalTime(&localTime);
    const std::wstring minuteKey = NormalizeCronMinuteKey(localTime);

    for (CronTask& task : g_state.cronTasks) {
        RunQueuedCronLaunches(task);
        if (!CronTaskMatchesTime(task, localTime)) {
            continue;
        }
        if (task.lastRunMinuteKey == minuteKey) {
            continue;
        }

        RequestCronTaskLaunch(task);
        task.lastRunMinuteKey = minuteKey;
    }
}

void StartCronTimer() {
    if (g_state.hostWindow != nullptr) {
        SetTimer(g_state.hostWindow, kCronTimerId, kCronTimerIntervalMs, nullptr);
    }
}

// --- One-off /at tasks ----------------------------------------------------

constexpr wchar_t kAtQueueFileName[] = L"at-tasks.txt";
constexpr wchar_t kAtQueueMagic[] = L"DoRunAtQueueV1";
constexpr ULONGLONG kAtTicksPerSecond = 10000000ULL;
// Fields-as-UTC ticks of one whole calendar day. Every date arithmetic below
// works in this space, so "tomorrow" keeps the same clock time even across a
// daylight-saving change; only the relative "now + N" offsets care about
// elapsed seconds, and for them the difference is a rounding-level detail.
constexpr ULONGLONG kAtTicksPerDay = 86400ULL * kAtTicksPerSecond;
// A single task cannot exceed this; keeps a stray paste out of the queue file.
constexpr size_t kAtMaxCommandLength = 4096;
// Sanity cap on "now + N": about a century. It keeps an absurd amount from
// overflowing the tick arithmetic (amount * unit * 10,000,000).
constexpr ULONGLONG kAtMaxRelativeSeconds = 100ULL * 366ULL * 86400ULL;

struct AtTaskSpec {
    SYSTEMTIME dueTime {};
    std::wstring commandLine;
};

int AtDaysInMonth(int year, int month) {
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) {
        return 0;
    }
    if (month == 2) {
        const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
        return leap ? 29 : 28;
    }
    return kDays[month - 1];
}

// SYSTEMTIME -> FILETIME ticks with the local fields interpreted as if they
// were UTC. Both sides of every comparison below use the same convention, so
// ordering is preserved without needing a time-zone conversion.
ULONGLONG AtEncodedTicks(const SYSTEMTIME& time) {
    FILETIME fileTime {};
    if (SystemTimeToFileTime(&time, &fileTime) == FALSE) {
        return 0;
    }
    ULARGE_INTEGER value {};
    value.LowPart = fileTime.dwLowDateTime;
    value.HighPart = fileTime.dwHighDateTime;
    return value.QuadPart;
}

bool AtSystemTimeFromTicks(ULONGLONG ticks, SYSTEMTIME* time) {
    ULARGE_INTEGER value {};
    value.QuadPart = ticks;
    FILETIME fileTime {};
    fileTime.dwLowDateTime = value.LowPart;
    fileTime.dwHighDateTime = value.HighPart;
    return FileTimeToSystemTime(&fileTime, time) != FALSE;
}

SYSTEMTIME AtAddDays(const SYSTEMTIME& base, int days) {
    SYSTEMTIME result {};
    if (AtEncodedTicks(base) == 0 ||
        !AtSystemTimeFromTicks(AtEncodedTicks(base) + kAtTicksPerDay * static_cast<ULONGLONG>(days), &result)) {
        return base;
    }
    return result;
}

// HH:MM or H:MM, optionally with seconds (HH:MM:SS). Returns seconds since
// midnight so date arithmetic stays in one representation.
bool ParseAtClockTime(std::wstring_view token, int* secondsOfDay) {
    const std::wstring text = Trim(token);
    std::vector<std::wstring> parts;
    size_t start = 0;
    while (true) {
        const size_t separator = text.find(L':', start);
        parts.push_back(text.substr(start, separator == std::wstring::npos ? std::wstring::npos : separator - start));
        if (separator == std::wstring::npos) {
            break;
        }
        start = separator + 1;
    }
    if (parts.size() < 2 || parts.size() > 3) {
        return false;
    }

    int values[3] = {0, 0, 0};
    for (size_t index = 0; index < parts.size(); ++index) {
        const std::wstring& part = parts[index];
        if (part.empty() || part.size() > 2 ||
            !std::all_of(part.begin(), part.end(), [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; })) {
            return false;
        }
        const std::optional<int> value = ParseCronInteger(part);
        if (!value) {
            return false;
        }
        values[index] = *value;
    }

    const int hour = values[0];
    const int minute = values[1];
    const int second = values[2];
    if (hour > 23 || minute > 59 || second > 59) {
        return false;
    }
    *secondsOfDay = hour * 3600 + minute * 60 + second;
    return true;
}

// YYYY-MM-DD (one- or two-digit month and day tolerated).
bool ParseAtDate(std::wstring_view token, SYSTEMTIME* date) {
    const std::wstring text = Trim(token);
    const size_t firstDash = text.find(L'-');
    if (firstDash == std::wstring::npos) {
        return false;
    }
    const size_t secondDash = text.find(L'-', firstDash + 1);
    if (secondDash == std::wstring::npos || text.find(L'-', secondDash + 1) != std::wstring::npos) {
        return false;
    }
    const std::wstring yearText = text.substr(0, firstDash);
    const std::wstring monthText = text.substr(firstDash + 1, secondDash - firstDash - 1);
    const std::wstring dayText = text.substr(secondDash + 1);
    if (yearText.size() != 4 || monthText.empty() || monthText.size() > 2 ||
        dayText.empty() || dayText.size() > 2) {
        return false;
    }
    const auto digitsOnly = [](const std::wstring& value) {
        return !value.empty() &&
            std::all_of(value.begin(), value.end(), [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; });
    };
    if (!digitsOnly(yearText) || !digitsOnly(monthText) || !digitsOnly(dayText)) {
        return false;
    }

    const std::optional<int> year = ParseCronInteger(yearText);
    const std::optional<int> month = ParseCronInteger(monthText);
    const std::optional<int> day = ParseCronInteger(dayText);
    if (!year || !month || !day) {
        return false;
    }
    if (*year < 1601 || *month < 1 || *month > 12 || *day < 1 || *day > AtDaysInMonth(*year, *month)) {
        return false;
    }

    SYSTEMTIME parsed {};
    parsed.wYear = static_cast<WORD>(*year);
    parsed.wMonth = static_cast<WORD>(*month);
    parsed.wDay = static_cast<WORD>(*day);
    *date = parsed;
    return true;
}

bool ParseAtTimeWord(std::wstring_view lowerToken, int* secondsOfDay) {
    if (lowerToken == L"noon") {
        *secondsOfDay = 12 * 3600;
        return true;
    }
    if (lowerToken == L"midnight") {
        *secondsOfDay = 0;
        return true;
    }
    if (lowerToken == L"teatime") {
        *secondsOfDay = 16 * 3600;
        return true;
    }
    return false;
}

std::optional<ULONGLONG> AtUnitSeconds(std::wstring_view unit) {
    const std::wstring lower = Lowercase(Trim(unit));
    if (lower == L"second" || lower == L"seconds" || lower == L"sec" || lower == L"secs" || lower == L"s") {
        return 1ULL;
    }
    if (lower == L"minute" || lower == L"minutes" || lower == L"min" || lower == L"mins" || lower == L"m") {
        return 60ULL;
    }
    if (lower == L"hour" || lower == L"hours" || lower == L"h") {
        return 3600ULL;
    }
    if (lower == L"day" || lower == L"days" || lower == L"d") {
        return 86400ULL;
    }
    if (lower == L"week" || lower == L"weeks" || lower == L"w") {
        return 7ULL * 86400ULL;
    }
    return std::nullopt;
}

// Splits the argument text into whitespace-delimited tokens while keeping the
// rest untouched, so a quoted command survives verbatim.
struct AtTokenReader {
    std::wstring remaining;

    bool Take(std::wstring* token) {
        const std::wstring trimmed = Trim(remaining);
        if (trimmed.empty()) {
            remaining.clear();
            return false;
        }
        size_t end = 0;
        while (end < trimmed.size() && iswspace(trimmed[end]) == 0) {
            ++end;
        }
        *token = trimmed.substr(0, end);
        remaining = Trim(trimmed.substr(end));
        return true;
    }

    bool Peek(std::wstring* token) const {
        AtTokenReader copy = *this;
        return copy.Take(token);
    }
};

// A standalone "--" separates the time from the command, so a command that
// starts like a date cannot be read as one.
std::wstring StripAtCommandSeparator(const std::wstring& text) {
    if (!text.starts_with(L"--")) {
        return text;
    }
    if (text.size() == 2 || iswspace(text[2]) != 0) {
        return Trim(text.substr(2));
    }
    return text;
}

bool FinishAtSpecification(const SYSTEMTIME& dueTime, std::wstring command, AtTaskSpec* spec, std::wstring* message) {
    command = StripAtCommandSeparator(Trim(command));
    if (command.empty()) {
        *message = L"/at needs a command after the time, e.g. /at 14:30 notepad.exe.";
        return false;
    }
    if (command.size() > kAtMaxCommandLength) {
        *message = L"The /at command is limited to " + std::to_wstring(kAtMaxCommandLength) + L" characters.";
        return false;
    }
    spec->dueTime = dueTime;
    spec->commandLine = std::move(command);
    return true;
}

bool ParseAtSpecification(std::wstring_view arguments, AtTaskSpec* spec, std::wstring* message) {
    AtTokenReader reader { Trim(std::wstring(arguments)) };
    std::wstring firstToken;
    if (!reader.Peek(&firstToken)) {
        *message = L"Use /at <time> <command>, e.g. /at 14:30 notepad.exe.";
        return false;
    }

    SYSTEMTIME nowLocal {};
    GetLocalTime(&nowLocal);
    nowLocal.wMilliseconds = 0;
    const ULONGLONG nowTicks = AtEncodedTicks(nowLocal);
    if (nowTicks == 0) {
        *message = L"Could not read the current local time.";
        return false;
    }

    const std::wstring firstLower = Lowercase(firstToken);

    // now | now + N unit
    if (firstLower == L"now") {
        reader.Take(&firstToken);
        ULONGLONG deltaSeconds = 0;
        std::wstring token;
        if (reader.Peek(&token) && token == L"+") {
            reader.Take(&token);
            std::wstring amountText;
            if (!reader.Take(&amountText)) {
                *message = L"Use \"now + <number> <minutes|hours|days|weeks>\".";
                return false;
            }
            size_t digits = 0;
            while (digits < amountText.size() && amountText[digits] >= L'0' && amountText[digits] <= L'9') {
                ++digits;
            }
            const std::optional<int> amount = digits == 0
                ? std::nullopt
                : ParseCronInteger(std::wstring_view(amountText).substr(0, digits));
            if (!amount || *amount <= 0) {
                *message = L"Use \"now + <number> <minutes|hours|days|weeks>\".";
                return false;
            }

            std::optional<ULONGLONG> unit;
            if (digits < amountText.size()) {
                // "2h" / "30m": the unit is fused to the number.
                unit = AtUnitSeconds(std::wstring_view(amountText).substr(digits));
            } else {
                std::wstring unitText;
                if (!reader.Take(&unitText)) {
                    *message = L"Use \"now + <number> <minutes|hours|days|weeks>\".";
                    return false;
                }
                unit = AtUnitSeconds(unitText);
            }
            if (!unit) {
                *message = L"Unknown unit. Use minutes, hours, days or weeks (m/h/d/w).";
                return false;
            }
            deltaSeconds = static_cast<ULONGLONG>(*amount) * *unit;
            if (deltaSeconds > kAtMaxRelativeSeconds) {
                *message = L"That relative time is too far in the future.";
                return false;
            }
        }

        const ULONGLONG dueTicks = nowTicks + deltaSeconds * kAtTicksPerSecond;
        SYSTEMTIME dueTime {};
        if (!AtSystemTimeFromTicks(dueTicks, &dueTime)) {
            *message = L"That relative time is out of range.";
            return false;
        }
        return FinishAtSpecification(dueTime, reader.remaining, spec, message);
    }

    // A time and an optional date, in either order. The first token that is
    // neither is where the command starts, so it stays in reader.remaining.
    bool haveDate = false;
    bool haveTime = false;
    bool dateWord = false;
    SYSTEMTIME datePart {};
    int timeSeconds = 0;

    std::wstring token;
    while (reader.Peek(&token)) {
        if (token == L"--") {
            reader.Take(&token);
            break;
        }
        const std::wstring lower = Lowercase(token);
        bool handled = false;
        if (!haveDate) {
            if (ParseAtDate(token, &datePart)) {
                haveDate = true;
                handled = true;
            } else if (lower == L"today" || lower == L"tomorrow") {
                datePart = lower == L"tomorrow" ? AtAddDays(nowLocal, 1) : nowLocal;
                datePart.wMilliseconds = 0;
                haveDate = true;
                dateWord = true;
                handled = true;
            }
        }
        if (!handled && !haveTime) {
            if (ParseAtClockTime(token, &timeSeconds)) {
                haveTime = true;
                handled = true;
            } else if (ParseAtTimeWord(lower, &timeSeconds)) {
                haveTime = true;
                handled = true;
            }
        }
        if (!handled) {
            break;
        }
        reader.Take(&token);
    }

    if (!haveDate && !haveTime) {
        *message = L"Cannot read \"" + firstToken + L"\" as a time. Try 14:30, now + 2h, noon, midnight, teatime, tomorrow or YYYY-MM-DD.";
        return false;
    }

    if (!haveTime) {
        // A bare calendar date means midnight; a bare "today"/"tomorrow"
        // means the current clock time (at's own reading of "tomorrow").
        timeSeconds = dateWord ? (nowLocal.wHour * 3600 + nowLocal.wMinute * 60 + nowLocal.wSecond) : 0;
    }
    if (!haveDate) {
        datePart = nowLocal;
    }

    SYSTEMTIME dueTime = datePart;
    dueTime.wHour = static_cast<WORD>(timeSeconds / 3600);
    dueTime.wMinute = static_cast<WORD>((timeSeconds % 3600) / 60);
    dueTime.wSecond = static_cast<WORD>(timeSeconds % 60);
    dueTime.wMilliseconds = 0;
    ULONGLONG dueTicks = AtEncodedTicks(dueTime);
    if (dueTicks == 0) {
        *message = L"That date is not valid.";
        return false;
    }

    if (!haveDate && dueTicks < nowTicks) {
        // A clock time that already passed today is at's "same time tomorrow".
        dueTicks += kAtTicksPerDay;
        if (!AtSystemTimeFromTicks(dueTicks, &dueTime)) {
            *message = L"That time is out of range.";
            return false;
        }
    } else if (dueTicks < nowTicks) {
        // An explicit date is taken literally; "today 09:00" typed at 10:00 is
        // a mistake, and a bare past date has no sensible reading at all.
        *message = L"That time is already in the past.";
        return false;
    }

    return FinishAtSpecification(dueTime, reader.remaining, spec, message);
}

std::wstring FormatAtDueTime(const SYSTEMTIME& time, bool includeSeconds = false) {
    wchar_t buffer[32] {};
    if (includeSeconds) {
        swprintf_s(
            buffer,
            L"%04u-%02u-%02u %02u:%02u:%02u",
            time.wYear,
            time.wMonth,
            time.wDay,
            time.wHour,
            time.wMinute,
            time.wSecond);
    } else {
        swprintf_s(
            buffer,
            L"%04u-%02u-%02u %02u:%02u",
            time.wYear,
            time.wMonth,
            time.wDay,
            time.wHour,
            time.wMinute);
    }
    return buffer;
}

std::wstring FormatAtRelativeDelay(const SYSTEMTIME& due) {
    SYSTEMTIME nowLocal {};
    GetLocalTime(&nowLocal);
    nowLocal.wMilliseconds = 0;
    const ULONGLONG nowTicks = AtEncodedTicks(nowLocal);
    const ULONGLONG dueTicks = AtEncodedTicks(due);
    if (nowTicks == 0 || dueTicks == 0 || dueTicks <= nowTicks) {
        return L"now";
    }

    ULONGLONG seconds = (dueTicks - nowTicks) / kAtTicksPerSecond;
    const ULONGLONG days = seconds / 86400ULL;
    seconds %= 86400ULL;
    const ULONGLONG hours = seconds / 3600ULL;
    seconds %= 3600ULL;
    const ULONGLONG minutes = seconds / 60ULL;

    std::wstring text;
    const auto append = [&text](const std::wstring& part) {
        if (!text.empty()) {
            text += L' ';
        }
        text += part;
    };
    if (days > 0) {
        append(std::to_wstring(days) + L"d");
    }
    if (hours > 0) {
        append(std::to_wstring(hours) + L"h");
    }
    if (minutes > 0 && days == 0) {
        append(std::to_wstring(minutes) + L"m");
    }
    if (text.empty()) {
        text = L"under a minute";
    }
    return L"in " + text;
}

std::wstring GetAtQueuePath() {
    const std::wstring localAppDataDirectory = GetLocalAppDataDirectory();
    if (localAppDataDirectory.empty()) {
        return (std::filesystem::path(GetModuleDirectory()) / kAtQueueFileName).wstring();
    }
    return (std::filesystem::path(localAppDataDirectory) / kAtQueueFileName).wstring();
}

void SaveAtQueue() {
    std::wstring content = kAtQueueMagic;
    content += L"\n";
    for (const AtTask& task : g_state.atTasks) {
        content += std::to_wstring(task.id);
        content += L"\t";
        content += FormatAtDueTime(task.dueTime, true);
        content += L"\t";
        content += EscapeCacheField(task.workingDirectory);
        content += L"\t";
        content += EscapeCacheField(task.commandLine);
        content += L"\n";
    }

    const std::wstring path = GetAtQueuePath();
    std::error_code error;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), error);
    SaveUtf8TextFile(path, content);
}

void LoadAtQueue() {
    g_state.atTasks.clear();
    g_state.atNextTaskId = 1;

    const std::wstring content = LoadUtf8TextFile(GetAtQueuePath());
    if (content.empty()) {
        return;
    }

    std::vector<std::wstring> lines;
    for (size_t index = 0; index < content.size();) {
        size_t end = content.find(L'\n', index);
        if (end == std::wstring::npos) {
            end = content.size();
        }
        std::wstring line = content.substr(index, end - index);
        index = end + 1;
        if (!line.empty() && line.back() == L'\r') {
            line.pop_back();
        }
        lines.push_back(std::move(line));
    }

    const bool currentFormat = !lines.empty() && lines.front() == kAtQueueMagic;
    const size_t firstLine = currentFormat ? 1 : 0;

    for (size_t lineIndex = firstLine; lineIndex < lines.size(); ++lineIndex) {
        const std::wstring& line = lines[lineIndex];
        if (line.empty()) {
            continue;
        }

        std::vector<std::wstring> fields;
        std::wstring current;
        bool escaped = false;
        for (const wchar_t ch : line) {
            if (!escaped && ch == L'\t') {
                fields.push_back(std::move(current));
                current.clear();
                continue;
            }
            current.push_back(ch);
            if (escaped) {
                escaped = false;
            } else if (ch == L'\\') {
                escaped = true;
            }
        }
        fields.push_back(std::move(current));
        if (fields.size() < 4) {
            continue;
        }

        const std::optional<int> id = ParseCronInteger(fields[0]);
        if (!id || *id <= 0) {
            continue;
        }

        // "YYYY-MM-DD HH:MM:SS": the date and the clock are re-read with the
        // same parsers /at uses, so an edited file is validated the same way.
        const std::wstring dueText = Trim(fields[1]);
        const size_t space = dueText.find(L' ');
        if (space == std::wstring::npos) {
            continue;
        }
        SYSTEMTIME datePart {};
        int timeSeconds = 0;
        if (!ParseAtDate(dueText.substr(0, space), &datePart) ||
            !ParseAtClockTime(dueText.substr(space + 1), &timeSeconds)) {
            continue;
        }

        AtTask task {};
        task.id = *id;
        task.dueTime = datePart;
        task.dueTime.wHour = static_cast<WORD>(timeSeconds / 3600);
        task.dueTime.wMinute = static_cast<WORD>((timeSeconds % 3600) / 60);
        task.dueTime.wSecond = static_cast<WORD>(timeSeconds % 60);
        task.dueTime.wMilliseconds = 0;
        task.workingDirectory = UnescapeCacheField(fields[2]);
        task.commandLine = UnescapeCacheField(fields[3]);
        if (task.commandLine.empty() || task.commandLine.size() > kAtMaxCommandLength) {
            continue;
        }
        if (AtEncodedTicks(task.dueTime) == 0) {
            continue;
        }

        g_state.atNextTaskId = std::max(g_state.atNextTaskId, task.id + 1);
        g_state.atTasks.push_back(std::move(task));
    }
}

void StartAtTimer() {
    if (g_state.hostWindow == nullptr || g_state.atTasks.empty() || g_state.atTimerArmed) {
        return;
    }
    SetTimer(g_state.hostWindow, kAtTimerId, kAtTimerIntervalMs, nullptr);
    g_state.atTimerArmed = true;
}

void StopAtTimer() {
    if (g_state.hostWindow != nullptr) {
        KillTimer(g_state.hostWindow, kAtTimerId);
    }
    g_state.atTimerArmed = false;
}

// The one-off queue is the state; the timer only runs while something is due
// later. A queued task launches through the same command path as every other
// DoRun launch, so PATH lookup and the ShellExecute fallback behave alike.
void RunAtTasks() {
    if (g_state.atTasks.empty()) {
        StopAtTimer();
        return;
    }

    SYSTEMTIME nowLocal {};
    GetLocalTime(&nowLocal);
    nowLocal.wMilliseconds = 0;
    const ULONGLONG nowTicks = AtEncodedTicks(nowLocal);

    bool fired = false;
    for (size_t index = 0; index < g_state.atTasks.size();) {
        const AtTask& task = g_state.atTasks[index];
        if (AtEncodedTicks(task.dueTime) > nowTicks) {
            ++index;
            continue;
        }

        // Copy before erasing: the launch needs the data that is about to go.
        const AtTask dueTask = task;
        using TaskDifference = std::vector<AtTask>::difference_type;
        g_state.atTasks.erase(g_state.atTasks.begin() + static_cast<TaskDifference>(index));
        fired = true;
        LaunchProcessCommand(
            dueTask.commandLine,
            dueTask.workingDirectory,
            SW_SHOWNORMAL,
            NORMAL_PRIORITY_CLASS);
    }

    if (!fired) {
        return;
    }

    AppendHotkeyDebugLog(
        L"Ran one-off /at task(s); " + std::to_wstring(g_state.atTasks.size()) + L" left in the queue.");
    SaveAtQueue();
    if (g_state.atTasks.empty()) {
        StopAtTimer();
    }
    RequestLauncherDataRefresh(true, false);
}

std::wstring GetAtUsageText() {
    return L"Usage: /at <time> [--] <command>   "
           L"time: HH:MM | now + 2h | noon | midnight | teatime | tomorrow | YYYY-MM-DD [HH:MM].   "
           L"/atq lists the queue, /at -d <id> cancels a task.";
}

bool ShowAtQueue() {
    if (g_state.atTasks.empty()) {
        ShowCopyFeedback(L"No one-off tasks are scheduled.");
        return true;
    }
    // The rows are built by LoadAtQueueItems() on the next item refresh. Asking
    // for one now keeps a task added in this session from being missing.
    RequestLauncherDataRefresh(true, false);
    RequestResultListRebuild();
    ShowCopyFeedback(
        L"One-off tasks (" + std::to_wstring(g_state.atTasks.size()) + L"): /at -d <id> cancels one.");
    return true;
}

bool HandleAtCommand(std::wstring_view arguments) {
    const std::wstring trimmed = Trim(std::wstring(arguments));
    if (trimmed.empty()) {
        // Bare "/at": fall through to the builtin row, which puts "/at " into
        // the box so the next keystroke is the time. GetAtUsageText() is the
        // row's own description, so nothing has to be shown here.
        return false;
    }

    AtTokenReader reader { trimmed };
    std::wstring firstToken;
    reader.Take(&firstToken);
    const std::wstring firstLower = Lowercase(firstToken);

    if (firstLower == L"-l" || firstLower == L"-q" || firstLower == L"list" || firstLower == L"--list") {
        return ShowAtQueue();
    }

    if (firstLower == L"-d" || firstLower == L"-delete" || firstLower == L"-remove") {
        std::wstring idText;
        if (!reader.Take(&idText)) {
            ShowCopyFeedback(L"Use /at -d <id>. /atq lists the task ids.");
            return true;
        }
        const std::optional<int> id = ParseCronInteger(idText);
        if (!id) {
            ShowCopyFeedback(L"/at -d needs a task id, e.g. /at -d 3.");
            return true;
        }
        for (size_t index = 0; index < g_state.atTasks.size(); ++index) {
            if (g_state.atTasks[index].id != *id) {
                continue;
            }
            using TaskDifference = std::vector<AtTask>::difference_type;
            g_state.atTasks.erase(g_state.atTasks.begin() + static_cast<TaskDifference>(index));
            AppendHotkeyDebugLog(L"Cancelled one-off /at task #" + std::to_wstring(*id) + L".");
            SaveAtQueue();
            if (g_state.atTasks.empty()) {
                StopAtTimer();
            }
            RequestLauncherDataRefresh(true, false);
            ShowCopyFeedback(L"Cancelled one-off task #" + std::to_wstring(*id) + L".");
            return true;
        }
        ShowCopyFeedback(L"No one-off task #" + std::to_wstring(*id) + L". /atq lists the task ids.");
        return true;
    }

    AtTaskSpec spec;
    std::wstring message;
    if (!ParseAtSpecification(trimmed, &spec, &message)) {
        ShowCopyFeedback(std::move(message));
        return true;
    }

    AtTask task {};
    task.id = g_state.atNextTaskId++;
    task.dueTime = spec.dueTime;
    task.commandLine = std::move(spec.commandLine);
    std::error_code error;
    const std::filesystem::path workingDirectory = std::filesystem::current_path(error);
    task.workingDirectory = error ? std::wstring() : workingDirectory.wstring();

    g_state.atTasks.push_back(task);
    SaveAtQueue();
    StartAtTimer();
    RequestLauncherDataRefresh(true, false);
    AppendHotkeyDebugLog(
        L"Scheduled one-off /at task #" + std::to_wstring(task.id) + L" for " +
        FormatAtDueTime(task.dueTime, true) + L": " + task.commandLine);
    ShowCopyFeedback(
        L"Scheduled #" + std::to_wstring(task.id) + L" for " + FormatAtDueTime(task.dueTime) +
        L" (" + FormatAtRelativeDelay(task.dueTime) + L").");
    return true;
}

void StartConfigWatchTimer() {
    if (g_state.hostWindow != nullptr) {
        SetTimer(g_state.hostWindow, kConfigWatchTimerId, kConfigWatchTimerIntervalMs, nullptr);
    }
}

// (Re)arms the periodic forced reload timer from the current setting.
// An interval of 0 (the default) disables the timer.
void StartConfigAutoReloadTimer() {
    if (g_state.hostWindow == nullptr) {
        return;
    }

    KillTimer(g_state.hostWindow, kConfigAutoReloadTimerId);
    const int seconds = std::clamp(g_state.configAutoReloadSeconds, 0, kMaxConfigAutoReloadSeconds);
    if (seconds <= 0) {
        return;
    }

    // The cap keeps the millisecond value well inside UINT's range.
    const UINT intervalMs = static_cast<UINT>(seconds) * 1000U;
    SetTimer(g_state.hostWindow, kConfigAutoReloadTimerId, intervalMs, nullptr);
    AppendHotkeyDebugLog(L"Config auto reload enabled: " + std::to_wstring(seconds) + L"s");
}

bool IsReservedGroupName(std::wstring_view name) {
    const std::wstring lower = Lowercase(name);
    return lower == L"cron" || lower == L"hotkey" || lower == L"hotkeys";
}

bool ParseRunArgument() {
    int argumentCount = 0;
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
    if (arguments == nullptr) {
        return false;
    }

    for (int index = 1; index < argumentCount; ++index) {
        std::wstring_view argument(arguments[index]);
        if (argument == L"/reload" || argument == L"-reload" || argument == L"--reload") {
            g_state.reloadMode = true;
        }
    }

    bool shouldRun = false;
    if (!g_state.reloadMode) {
        for (int index = 1; index < argumentCount; ++index) {
            std::wstring_view argument(arguments[index]);
            if (argument == L"/startup" || argument == L"-startup" || argument == L"--startup") {
                shouldRun = true;
                g_state.groupRunName = L"STARTUP";
                break;
            }
            if (argument == L"-run" && index + 1 < argumentCount) {
                g_state.groupRunName = arguments[index + 1];
                shouldRun = !g_state.groupRunName.empty();
                break;
            }
        }
    }

    LocalFree(arguments);
    g_state.startupMode = shouldRun;
    return shouldRun;
}

bool NotifyExistingInstanceAndExit() {
    g_state.singletonMutex = CreateMutexW(nullptr, FALSE, kSingletonMutexName);
    if (g_state.singletonMutex == nullptr) {
        return false;
    }

    if (GetLastError() != ERROR_ALREADY_EXISTS) {
        return false;
    }

    const HWND existingHostWindow = FindWindowW(kHostClassName, kSingletonHostWindowTitle);
    if (existingHostWindow != nullptr) {
        if (g_state.reloadMode) {
            PostMessageW(existingHostWindow, kMessageSingletonReload, 0, 0);
        } else if (g_state.startupMode && !g_state.groupRunName.empty()) {
            const ATOM atom = GlobalAddAtomW(g_state.groupRunName.c_str());
            if (atom != 0) {
                PostMessageW(existingHostWindow, kMessageSingletonRunGroup, 0, static_cast<LPARAM>(atom));
            }
        } else {
            PostMessageW(existingHostWindow, kMessageSingletonShowLauncher, 0, 0);
        }
    }
    return true;
}

void LoadBuiltinCommandItems() {
    for (const BuiltinCommandDefinition& command : kBuiltinCommands) {
        // /find only exists when the feature is on: a disabled feature should be
        // invisible, not a dead entry in the list.
        if (std::wstring_view(command.token) == L"find" && !g_state.fileSearchConfig.enabled) {
            continue;
        }
        LaunchItem item {};
        item.name = std::wstring(command.name) + L" - " + command.description;
        item.commandLine = std::wstring(kBuiltinCommandPrefix) + command.token;
        item.description = command.description;
        // /at is the one builtin that takes free-form arguments, so its preview
        // line spells out every accepted time format instead of repeating the
        // one-liner in the row name.
        if (std::wstring_view(command.token) == L"at") {
            item.description = GetAtUsageText();
        }
        item.sourceKind = ItemSourceKind::Synthetic;
        PopulateSearchFields(item);
        item.itemKey = BuildItemKey(item.sourceKind, item.commandLine, item.workingDirectory);
        g_state.items.push_back(std::move(item));
    }
}

// /atq rows. They are synthetic like the slash commands themselves, so the
// normal launcher search stays free of them: only a query that starts with a
// slash (i.e. /atq) lists them. The row name starts with "/atq" so typing /atq
// matches every queued task, and its description says how to cancel it.
void LoadAtQueueItems() {
    for (const AtTask& task : g_state.atTasks) {
        LaunchItem item {};
        const std::wstring id = std::to_wstring(task.id);
        item.name = L"/atq #" + id + L"  " + FormatAtDueTime(task.dueTime) + L"  " + task.commandLine;
        item.description =
            L"One-off task #" + id + L", due " + FormatAtDueTime(task.dueTime) +
            L" (" + FormatAtRelativeDelay(task.dueTime) + L"). Delete it with /at -d " + id + L".";
        // Never launched as a command: Enter on /atq is handled by
        // HandleAtCommand before the selected row is ever used.
        item.commandLine = L"builtin:at-task:" + id;
        item.sourceKind = ItemSourceKind::Synthetic;
        PopulateSearchFields(item);
        item.itemKey = BuildItemKey(item.sourceKind, item.commandLine, item.workingDirectory);
        g_state.items.push_back(std::move(item));
    }
}

void AppendFilesystemItemWithDedup(
    std::vector<LaunchItem>& target,
    std::unordered_set<std::wstring>& seen,
    LaunchItem item) {
    const std::wstring key = Lowercase(item.name + L"|" + item.commandLine);
    if (!seen.insert(key).second) {
        return;
    }
    target.push_back(std::move(item));
}

bool SaveFilesystemCache(const std::vector<LaunchItem>& scannedItems) {
    std::wstring content = BuildScanDirectorySignature();
    content += L"\n";
    for (const LaunchItem& item : scannedItems) {
        content += EscapeCacheField(item.name);
        content += L"\t";
        content += EscapeCacheField(item.commandLine);
        content += L"\t";
        content += EscapeCacheField(item.description);
        content += L"\t";
        content += EscapeCacheField(item.workingDirectory);
        content += L"\n";
    }
    std::error_code error;
    const std::filesystem::path cachePath = GetFilesystemCachePath();
    const std::filesystem::path directory = cachePath.parent_path();
    if (!directory.empty()) {
        std::filesystem::create_directories(directory, error);
        if (error) {
            return false;
        }
    }
    return SaveUtf8TextFile(cachePath.wstring(), content);
}

bool LoadFilesystemItemsFromCache(std::vector<LaunchItem>& destination, std::unordered_set<std::wstring>& seen) {
    const std::wstring content = LoadUtf8TextFile(GetFilesystemCachePath());
    if (content.empty()) {
        return false;
    }

    std::wstringstream stream(content);
    std::wstring line;
    if (!std::getline(stream, line)) {
        return false;
    }
    if (!line.empty() && line.back() == L'\r') {
        line.pop_back();
    }
    if (line != kFilesystemCacheMagic) {
        return false;
    }

    std::wstring expectedSignature = BuildScanDirectorySignature();
    std::wstring actualSignature = line;
    const size_t expectedSignatureLineCount = static_cast<size_t>(1 + g_state.scanDirectories.size());
    for (size_t index = 1; index < expectedSignatureLineCount; ++index) {
        if (!std::getline(stream, line)) {
            return false;
        }
        if (!line.empty() && line.back() == L'\r') {
            line.pop_back();
        }
        actualSignature += L"\n";
        actualSignature += line;
    }
    if (actualSignature != expectedSignature) {
        return false;
    }

    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == L'\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }

        std::vector<std::wstring> fields;
        std::wstring current;
        bool escaped = false;
        for (const wchar_t ch : line) {
            if (!escaped && ch == L'\t') {
                fields.push_back(std::move(current));
                current.clear();
                continue;
            }
            if (ch == L'\\' && !escaped) {
                escaped = true;
                current.push_back(ch);
                continue;
            }
            escaped = false;
            current.push_back(ch);
        }
        fields.push_back(std::move(current));
        if (fields.size() != 4) {
            continue;
        }

        LaunchItem item {};
        item.name = UnescapeCacheField(fields[0]);
        item.commandLine = UnescapeCacheField(fields[1]);
        item.description = UnescapeCacheField(fields[2]);
        item.workingDirectory = UnescapeCacheField(fields[3]);
        item.sourceKind = ItemSourceKind::ScannedFile;
        PopulateSearchFields(item);
        item.itemKey = BuildItemKey(item.sourceKind, item.commandLine, item.workingDirectory);
        AppendFilesystemItemWithDedup(destination, seen, std::move(item));
    }

    return true;
}

void ScanFilesystemItems(std::vector<LaunchItem>& destination, std::unordered_set<std::wstring>& seen) {
    std::vector<LaunchItem> scannedItems;

    for (const ScanDirectoryConfig& directory : g_state.scanDirectories) {
        std::error_code error;
        // An empty extension set can match nothing; walking the tree would only
        // cost time. LoadScanDirectories already reported it once.
        if (directory.extensions.empty()) {
            continue;
        }
        if (!std::filesystem::exists(directory.path, error)) {
            continue;
        }

        auto appendItem = [&](const std::filesystem::path& path) {
            const std::wstring extension = Lowercase(path.extension().wstring());
            if (directory.extensions.find(extension) == directory.extensions.end()) {
                return;
            }

            LaunchItem item {};
            item.name = path.stem().wstring();
            item.commandLine = path.wstring();
            item.workingDirectory = path.parent_path().wstring();
            item.description = extension == L".lnk" ? ResolveShortcutCommandLine(item.commandLine) : item.commandLine;
            if (item.description.empty()) {
                item.description = item.commandLine;
            }
            item.sourceKind = ItemSourceKind::ScannedFile;
            PopulateSearchFields(item);
            item.itemKey = BuildItemKey(item.sourceKind, item.commandLine, item.workingDirectory);
            AppendFilesystemItemWithDedup(scannedItems, seen, std::move(item));
        };

        // A depth limit of 0 means "this directory only", which is exactly the
        // non-recursive walk; no need to build a recursive iterator for it.
        if (!directory.recursive || directory.maxDepth == 0) {
            for (std::filesystem::directory_iterator it(directory.path, std::filesystem::directory_options::skip_permission_denied, error), end; it != end; it.increment(error)) {
                if (error) {
                    error.clear();
                    continue;
                }
                if (!it->is_regular_file(error)) {
                    continue;
                }
                appendItem(it->path());
            }
            continue;
        }

        // A recursive iterator reports the depth of the entry it is sitting on:
        // 0 for a direct child of the root. Stopping at `maxDepth` therefore lets
        // the entries at that depth be read while refusing to descend further.
        const bool depthLimited = directory.maxDepth > 0;
        for (std::filesystem::recursive_directory_iterator it(directory.path, std::filesystem::directory_options::skip_permission_denied, error), end; it != end; it.increment(error)) {
            if (error) {
                error.clear();
                continue;
            }
            if (it->is_directory(error)) {
                if (IsExcludedScanPath(directory, it->path()) ||
                    (depthLimited && it.depth() >= directory.maxDepth)) {
                    it.disable_recursion_pending();
                }
                continue;
            }
            if (!it->is_regular_file(error)) {
                continue;
            }
            if (IsExcludedScanPath(directory, it->path())) {
                continue;
            }
            appendItem(it->path());
        }
    }

    SaveFilesystemCache(scannedItems);
    for (LaunchItem& item : scannedItems) {
        destination.push_back(std::move(item));
    }
}

bool LoadFilesystemItems(bool allowCache) {
    std::unordered_set<std::wstring> seen;
    for (const LaunchItem& item : g_state.items) {
        seen.insert(Lowercase(item.name + L"|" + item.commandLine));
    }

    if (allowCache && LoadFilesystemItemsFromCache(g_state.items, seen)) {
        std::sort(g_state.items.begin(), g_state.items.end(), [](const LaunchItem& lhs, const LaunchItem& rhs) {
            return _wcsicmp(lhs.name.c_str(), rhs.name.c_str()) < 0;
        });
        return true;
    }

    ScanFilesystemItems(g_state.items, seen);
    std::sort(g_state.items.begin(), g_state.items.end(), [](const LaunchItem& lhs, const LaunchItem& rhs) {
        return _wcsicmp(lhs.name.c_str(), rhs.name.c_str()) < 0;
    });
    return false;
}

bool ReloadItems(bool allowFilesystemCache) {
    const std::wstring content = LoadUtf8TextFile(FindConfigPath(kConfigFileName));
    g_state.items.clear();
    g_state.lastSearch = SearchQueryState {};
    LoadScanDirectories(content);
    LoadCommandItems();
    LoadCronTasks();
    const bool loadedFilesystemCache = LoadFilesystemItems(allowFilesystemCache);
    LoadBuiltinCommandItems();
    LoadAtQueueItems();
    return loadedFilesystemCache;
}

void RequestLauncherDataRefresh(bool refreshItems, bool refreshHistory) {
    g_state.pendingItemsRefresh = g_state.pendingItemsRefresh || refreshItems;
    g_state.pendingHistoryRefresh = g_state.pendingHistoryRefresh || refreshHistory;
    if (g_state.refreshScheduled || g_state.hostWindow == nullptr) {
        return;
    }
    g_state.refreshScheduled = true;
    PostMessageW(g_state.hostWindow, kMessageRefreshLauncherData, 0, 0);
}

void UpdateSelectedItemDescription() {
    if (g_state.descriptionText == nullptr || g_state.resultList == nullptr) {
        return;
    }

    if (!g_state.copyFeedbackText.empty()) {
        SetWindowTextW(g_state.descriptionText, g_state.copyFeedbackText.c_str());
        return;
    }

    // Everything unavailable (no DLL / not running / rejected query): the status
    // is the only useful thing to show, whatever row is selected.
    if (!g_state.fileSearchStatus.empty()) {
        SetWindowTextW(g_state.descriptionText, g_state.fileSearchStatus.c_str());
        return;
    }

    const LRESULT selected = SendMessageW(g_state.resultList, LB_GETCURSEL, 0, 0);
    if (selected == LB_ERR) {
        SetWindowTextW(g_state.descriptionText, L"");
        return;
    }

    const LRESULT itemData = SendMessageW(g_state.resultList, LB_GETITEMDATA, static_cast<WPARAM>(selected), 0);
    if (itemData == LB_ERR) {
        SetWindowTextW(g_state.descriptionText, L"");
        return;
    }

    // Everything rows are tagged (kFileResultItemDataBase) and get the full
    // path plus size/date, which is what the user needs before opening a hit.
    if (IsFileResultItemData(itemData)) {
        const size_t hitIndex = FileResultHitIndex(itemData);
        if (hitIndex < g_state.fileResults.size()) {
            const dorun::EverythingHit& hit = g_state.fileResults[hitIndex];
            const std::wstring fullPath = dorun::EverythingClient::JoinPath(hit);
            std::wstring preview = fullPath;
            if (!hit.isFolder) {
                preview += L"   ";
                preview += FormatFileSize(hit.size);
                const std::wstring modified = FormatFileModified(hit.modified);
                if (!modified.empty()) {
                    preview += L"   ";
                    preview += modified;
                }
            }
            SetWindowTextW(g_state.descriptionText, preview.c_str());
            return;
        }
        SetWindowTextW(g_state.descriptionText, L"");
        return;
    }

    if (static_cast<size_t>(itemData) >= g_state.items.size()) {
        SetWindowTextW(g_state.descriptionText, L"");
        return;
    }

    SetWindowTextW(g_state.descriptionText, g_state.items[static_cast<size_t>(itemData)].description.c_str());
}

void RequestResultListRebuild() {
    if (g_state.resultRebuildScheduled || g_state.launcherWindow == nullptr) {
        return;
    }
    g_state.resultRebuildScheduled = true;
    PostMessageW(g_state.launcherWindow, kMessageRebuildResults, 0, 0);
}

void ArmDeferredRefresh() {
    if (g_state.launcherWindow == nullptr) {
        return;
    }
    g_state.deferredRefreshArmed = true;
    SetTimer(g_state.launcherWindow, kDeferredRefreshTimerId, kDeferredRefreshCheckIntervalMs, nullptr);
}

void CancelDeferredRefresh() {
    if (g_state.launcherWindow != nullptr) {
        KillTimer(g_state.launcherWindow, kDeferredRefreshTimerId);
    }
    g_state.deferredRefreshArmed = false;
}

void RecordSearchInputActivity() {
    g_state.lastSearchInputTick = GetTickCount64();
}

bool ShouldDeferRefreshForActiveTyping() {
    if (g_state.launcherWindow == nullptr || IsWindowVisible(g_state.launcherWindow) == FALSE) {
        return false;
    }
    if (g_state.lastSearchInputTick == 0) {
        return false;
    }
    const ULONGLONG now = GetTickCount64();
    return (now - g_state.lastSearchInputTick) < kDeferredRefreshIdleDelayMs;
}

void RefreshLauncherDataIfNeeded(bool forceItems, bool forceHistory) {
    const ULONGLONG now = GetTickCount64();

    // Block heavy auto-refreshes while user is actively interacting with search
    if (!forceItems && !forceHistory &&
        g_state.lastSearchInputTick > 0 &&
        (now - g_state.lastSearchInputTick) < kRefreshBlockAfterInputMs) {
        return;
    }

    const bool shouldRefreshItems = forceItems ||
        !g_state.launcherDataLoaded ||
        (now - g_state.lastItemsRefreshTick) >= kItemsRefreshIntervalMs;
    const bool shouldRefreshHistory = forceHistory ||
        !g_state.launcherDataLoaded ||
        (now - g_state.lastHistoryRefreshTick) >= kHistoryRefreshIntervalMs;

    bool rebuiltItems = false;
    bool loadedFilesystemCache = false;
    if (shouldRefreshItems) {
        loadedFilesystemCache = ReloadItems(!g_state.filesystemCachePrimed);
        if (loadedFilesystemCache) {
            g_state.filesystemCachePrimed = true;
            g_state.filesystemCachePendingRescan = true;
            g_state.lastItemsRefreshTick = 0;
        } else {
            g_state.filesystemCachePrimed = true;
            g_state.filesystemCachePendingRescan = false;
            g_state.lastItemsRefreshTick = now;
        }
        rebuiltItems = true;
    }
    if (shouldRefreshHistory) {
        LoadHistoryCache();
        g_state.lastHistoryRefreshTick = now;
    }

    if (rebuiltItems || shouldRefreshHistory || !g_state.launcherDataLoaded) {
        RebuildResultList();
    }
    g_state.launcherDataLoaded = true;

    if (loadedFilesystemCache && g_state.filesystemCachePendingRescan) {
        RequestLauncherDataRefresh(true, false);
    }
}

std::wstring GetControlText(HWND window) {
    const int length = GetWindowTextLengthW(window);
    std::wstring text(static_cast<size_t>(length), L'\0');
    GetWindowTextW(window, text.data(), length + 1);
    return text;
}

struct ParsedLauncherQuery {
    std::wstring text;
    std::optional<int> showCommand;
};

// The explicit file-search mode entered by `/find`. While it is active the list
// only shows Everything hits: no command matches, no builtin rows, so `ext:`
// and `!` can be typed without the launcher's own index getting in the way.
// The mode is derived from the query text itself (a leading "/find"), so it
// survives every rebuild and needs no separate state to be kept in sync.
constexpr wchar_t kFindQueryPrefix[] = L"/find";

// Splits a launcher query into its find-mode flag and the text Everything gets.
// The mode needs the separator the builtin row appends ("Enter on /find" writes
// "/find "), so a bare "/find" stays a slash query and the builtin row remains
// reachable; "/finder" never matches. The text after the prefix is what
// Everything searches, untouched, so `ext:` and `!` arrive as typed.
struct FindModeQuery {
    bool active = false;
    std::wstring text;
};

FindModeQuery ParseFindModeQuery(std::wstring_view query) {
    FindModeQuery parsed;
    constexpr size_t kPrefixLength = std::size(kFindQueryPrefix) - 1;
    if (query.size() < kPrefixLength) {
        return parsed;
    }
    for (size_t index = 0; index < kPrefixLength; ++index) {
        if (towlower(query[index]) != towlower(kFindQueryPrefix[index])) {
            return parsed;
        }
    }
    if (query.size() <= kPrefixLength) {
        // A bare "/find" stays a slash command: the builtin row is what Enter uses
        // to put "/find " into the box, and that trailing separator is what starts
        // the mode. Deleting it again leaves the mode.
        return parsed;
    }
    const wchar_t separator = query[kPrefixLength];
    if (separator != L' ' && separator != L'\t') {
        return parsed;
    }
    parsed.text = Trim(query.substr(kPrefixLength));
    parsed.active = true;
    return parsed;
}

// Used by the launcher to leave the mode when it closes: the prefix lives in the
// search box, so without this the next session would still be in file-only mode.
bool IsLauncherQueryInFindMode(std::wstring_view query) {
    return ParseFindModeQuery(query).active;
}

// A leading '!' forces the launched item to show its console window for this
// launch only. The marker is stripped before matching so it does not change the
// effective query used for search, ranking, history, or trailing arguments.
ParsedLauncherQuery ParseLauncherQuery(std::wstring_view rawText) {
    ParsedLauncherQuery parsed;
    parsed.text = Trim(std::wstring(rawText));
    if (!parsed.text.empty() && parsed.text.front() == L'!') {
        parsed.showCommand = SW_SHOWNORMAL;
        parsed.text = Trim(parsed.text.substr(1));
    }
    return parsed;
}

struct RankedResult {
    size_t itemIndex = 0;
    int matchScore = 0;
    double rank = 0.0;
    int recencyBonus = 0;
    double finalScore = 0.0;
    std::wstring lastRunUtc;
};

// ---------------------------------------------------------------------------
// File search through Everything (the SDK lives in everything_search.*).
//
// The results are *not* merged into launch_history: they are shown in the same
// list but carry no rank/recency, so a file that was opened many times does not
// climb above a command match. Keeping the two apart also means the history
// database never learns about paths that only Everything knows.
// ---------------------------------------------------------------------------

// Replaces every occurrence of `needle` with `value`, left to right, without
// rescanning the inserted text (so ${PATH} may contain ${CWD} literally).
void ReplaceAllOccurrences(std::wstring& text, std::wstring_view needle, const std::wstring& value) {
    size_t position = 0;
    while ((position = text.find(needle, position)) != std::wstring::npos) {
        text.replace(position, needle.size(), value);
        position += value.size();
    }
}

std::wstring FormatFileSize(unsigned long long bytes) {
    // One decimal is enough for a 1-line preview; the exact byte count is not
    // what the user is deciding on.
    static constexpr unsigned long long kKB = 1024ULL;
    static constexpr unsigned long long kMB = kKB * 1024ULL;
    static constexpr unsigned long long kGB = kMB * 1024ULL;

    wchar_t buffer[64] {};
    if (bytes >= kGB) {
        swprintf_s(buffer, L"%.1f GB", static_cast<double>(bytes) / static_cast<double>(kGB));
    } else if (bytes >= kMB) {
        swprintf_s(buffer, L"%.1f MB", static_cast<double>(bytes) / static_cast<double>(kMB));
    } else if (bytes >= kKB) {
        swprintf_s(buffer, L"%.1f KB", static_cast<double>(bytes) / static_cast<double>(kKB));
    } else {
        swprintf_s(buffer, L"%llu B", bytes);
    }
    return buffer;
}

std::wstring FormatFileModified(const FILETIME& utc) {
    if (utc.dwHighDateTime == 0 && utc.dwLowDateTime == 0) {
        return std::wstring();
    }
    FILETIME local {};
    if (FileTimeToLocalFileTime(&utc, &local) == FALSE) {
        return std::wstring();
    }
    SYSTEMTIME systemTime {};
    if (FileTimeToSystemTime(&local, &systemTime) == FALSE) {
        return std::wstring();
    }
    wchar_t buffer[64] {};
    swprintf_s(buffer, L"%04u-%02u-%02u %02u:%02u",
        systemTime.wYear, systemTime.wMonth, systemTime.wDay, systemTime.wHour, systemTime.wMinute);
    return buffer;
}

void ResetFileSearchResults() {
    g_state.fileResults.clear();
    g_state.fileResultsQuery.clear();
    g_state.fileResultsValid = false;
    g_state.fileSearchStatus.clear();
}

// Asks Everything for the current query and fills g_state.fileResults. The
// status line is set here so the rebuild only has to render it.
void RefreshFileSearchResults(const std::wstring& query) {
    if (!g_state.fileSearchConfig.enabled) {
        ResetFileSearchResults();
        return;
    }

    if (query.size() < kMinFileQueryLength) {
        ResetFileSearchResults();
        return;
    }

    // Reuse the last reply only for the exact same query text. The caller also
    // clears fileResultsValid when the launcher is reopened, so a closed window
    // never serves a stale index.
    if (g_state.fileResultsValid && g_state.fileResultsQuery == query) {
        return;
    }

    std::wstring effectiveQuery = query;
    if (!g_state.fileSearchConfig.querySuffix.empty()) {
        effectiveQuery.push_back(L' ');
        effectiveQuery += g_state.fileSearchConfig.querySuffix;
    }

    std::vector<dorun::EverythingHit> hits;
    dorun::EverythingSearchStatus status = dorun::EverythingSearchStatus::Ok;
    DWORD sdkError = 0;
    const ULONGLONG startTick = GetTickCount64();
    const bool ok = g_state.everythingClient.Query(
        effectiveQuery,
        g_state.fileSearchConfig.matchPath,
        g_state.fileSearchConfig.matchCase,
        false,
        g_state.fileSearchConfig.useRegex,
        static_cast<unsigned int>(g_state.fileSearchConfig.maxResults),
        &hits,
        &status,
        &sdkError);
    const ULONGLONG elapsedMs = GetTickCount64() - startTick;

    if (ok) {
        g_state.fileResults = std::move(hits);
        g_state.fileResultsQuery = query;
        g_state.fileResultsValid = true;
        g_state.fileSearchStatus.clear();
        g_state.fileSearchAutoStarted = false;
        g_state.fileSearchRetryCount = 0;
        g_state.fileSearchRetryAfterAutoStart = false;
        if (g_state.launcherWindow != nullptr) {
            // A successful query ends the post-autostart polling (if any).
            KillTimer(g_state.launcherWindow, kFileSearchRetryTimerId);
        }
        if (g_state.hotkey.debugLoggingEnabled) {
            std::wstring line = L"File search: ";
            line += std::to_wstring(g_state.fileResults.size());
            line += L" hits in ";
            line += std::to_wstring(elapsedMs);
            line += L" ms for ";
            line += effectiveQuery;
            AppendHotkeyDebugLog(line);
        }
    } else {
        // Failures are not cached: the SDK adapter remembers the IPC failure
        // itself, so a retry is cheap, and starting Everything later heals by
        // itself (ShowLauncher forgets the remembered failure).
        g_state.fileResults.clear();
        g_state.fileResultsQuery = query;
        g_state.fileResultsValid = false;
        switch (status) {
        case dorun::EverythingSearchStatus::DllNotFound:
#ifdef DORUN_STATIC_BUILD
            // The static package is standalone: nothing else was installed for it,
            // so say where the DLL comes from.
            g_state.fileSearchStatus =
                L"File search: Everything64.dll not found. Install the everything-sdk package "
                L"(or Everything-SDK.zip from voidtools.com), then restart DoRun.";
#else
            // The dynamic-CRT package is distributed through Scoop, whose manifest
            // depends on everything-sdk, so a missing DLL is not something the
            // launcher should nag about: stay silent and only log it.
            g_state.fileSearchStatus.clear();
#endif
            if (!g_state.fileSearchDllFailureLogged) {
                g_state.fileSearchDllFailureLogged = true;
                AppendHotkeyDebugLog(L"File search: DLL not found; file search stays inactive.");
            }
            break;
        case dorun::EverythingSearchStatus::IpcUnavailable:
            g_state.fileSearchStatus = L"File search: Everything is not running (or runs elevated while DoRun does not).";
            if (g_state.fileSearchConfig.autoStartEverything && !g_state.fileSearchAutoStarted &&
                g_state.launcherWindow != nullptr) {
                // Bring the indexer up once, then poll: it has to read its
                // database and catch up on the USN journal before it answers.
                g_state.fileSearchAutoStarted = true;
                g_state.fileSearchRetryCount = 0;
                g_state.fileSearchRetryAfterAutoStart = true;
                HANDLE started = g_state.everythingClient.StartEverythingBackground();
                if (started != nullptr) {
                    // Only the fact that it started matters; the process runs on
                    // its own tray icon.
                    CloseHandle(started);
                    AppendHotkeyDebugLog(L"File search: started Everything.exe -startup; waiting for the index.");
                    g_state.fileSearchStatus = L"Starting Everything\u2026";
                    SetTimer(g_state.launcherWindow, kFileSearchRetryTimerId, kFileSearchRetryIntervalMs, nullptr);
                } else {
                    g_state.fileSearchStatus += L" Start it once, or enable 'Start Everything on system startup'.";
                }
            }
            break;
        case dorun::EverythingSearchStatus::QueryFailed:
            g_state.fileSearchStatus = L"File search: Everything rejected the query.";
            if (g_state.hotkey.debugLoggingEnabled) {
                std::wstring line = L"File search: query failed, SDK error ";
                line += std::to_wstring(sdkError);
                AppendHotkeyDebugLog(line);
            }
            break;
        case dorun::EverythingSearchStatus::IndexLoading:
            // Transient: Everything is up but still loading its index. Poll with
            // the same timer the autostart path uses so the list fills in by
            // itself once the index is ready. The retry budget is counted by the
            // timer only (one tick = one retry).
            g_state.fileSearchStatus = L"File search: Everything is still loading its index\u2026";
            if (g_state.launcherWindow != nullptr &&
                g_state.fileSearchRetryCount <= kFileSearchAutoStartRetryLimit) {
                SetTimer(g_state.launcherWindow, kFileSearchRetryTimerId, kFileSearchRetryIntervalMs, nullptr);
            }
            break;
        default:
            g_state.fileSearchStatus.clear();
            break;
        }
    }
}

bool LaunchFileSearchHit(size_t hitIndex) {
    if (hitIndex >= g_state.fileResults.size()) {
        return false;
    }
    const std::wstring path = dorun::EverythingClient::JoinPath(g_state.fileResults[hitIndex]);
    if (path.empty()) {
        return false;
    }
    const bool launched = g_state.viewerConfig.commandLine.empty()
        ? OpenPathInShell(path)
        : OpenPathWithConfiguredViewer(path);
    if (launched) {
        AppendHotkeyDebugLog(L"File search: opened " + path);
        HideLauncher();
    }
    return launched;
}

void RevealFileSearchHit(size_t hitIndex) {
    if (hitIndex >= g_state.fileResults.size()) {
        return;
    }
    const std::wstring path = dorun::EverythingClient::JoinPath(g_state.fileResults[hitIndex]);
    if (path.empty()) {
        return;
    }

    std::filesystem::path asPath(path);
    const std::wstring directory = asPath.parent_path().wstring();

    // ${PATH} and ${FILE_DIR} are substituted first (they are file-search
    // specific), then the shared ${CMD}/${CWD} expansion of Command.conf runs
    // on what is left.
    std::wstring command = g_state.fileSearchConfig.revealCommand;
    ReplaceAllOccurrences(command, L"${PATH}", path);
    ReplaceAllOccurrences(command, L"${FILE_DIR}", directory);
    command = ExpandRuntimeVariables(command, path, directory);
    if (command.empty()) {
        return;
    }

    if (LaunchProcessCommand(command, directory, SW_SHOWNORMAL, NORMAL_PRIORITY_CLASS)) {
        AppendHotkeyDebugLog(L"File search: revealed " + path);
        HideLauncher();
    }
}

// Escapes one argument for a Windows command line (the CommandLineToArgvW rules
// Every Windows program, including Everything, uses).
std::wstring QuoteWindowsArgument(std::wstring_view argument) {
    std::wstring quoted;
    quoted.reserve(argument.size() + 2);
    quoted.push_back(L'"');
    size_t backslashes = 0;
    for (const wchar_t ch : argument) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
            backslashes = 0;
            continue;
        }
        quoted.append(backslashes, L'\\');
        backslashes = 0;
        quoted.push_back(ch);
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

// Opens Everything's own window with the query. Used by Ctrl+F: it is the
// "I want Everything's full UI for this search" escape hatch.
void OpenQueryInEverything(std::wstring_view query) {
    const std::wstring trimmed = Trim(std::wstring(query));
    if (trimmed.empty()) {
        return;
    }
    const std::wstring arguments = L"-search " + QuoteWindowsArgument(trimmed);
    if (g_state.everythingClient.RunEverythingExe(arguments)) {
        AppendHotkeyDebugLog(L"File search: opened Everything with \"" + trimmed + L"\"");
        HideLauncher();
    }
}

// Launcher-scoped Ctrl+F. Handled from the message loop so it also works while
// a child control has focus, like the copy-command hotkey.
bool HandleOpenInEverythingHotkeyKeyDown(WPARAM vkCode, LPARAM keyData) {
    const FileSearchConfig& config = g_state.fileSearchConfig;
    if (!config.enabled || !config.openInEverythingHotkeyEnabled) {
        return false;
    }
    if (vkCode != config.openInEverythingHotkey.vk) {
        return false;
    }
    if (IsWindowVisible(g_state.launcherWindow) == FALSE) {
        return false;
    }
    if (!AreHotkeyModifiersPressed(config.openInEverythingHotkey.modifiers)) {
        return false;
    }

    constexpr LPARAM kPreviousKeyStateBit = 1LL << 30;
    if ((keyData & kPreviousKeyStateBit) != 0) {
        return true;
    }

    const std::wstring query = ParseLauncherQuery(GetControlText(g_state.searchEdit)).text;
    if (query.empty()) {
        return true;
    }
    // In find mode the box reads "/find <text>"; Everything must get just <text>,
    // otherwise the prefix becomes part of its search and nothing matches. The
    // raw text is used so a trailing separator still counts as find mode.
    const FindModeQuery findQuery = ParseFindModeQuery(GetControlText(g_state.searchEdit));
    const std::wstring everythingQuery = findQuery.active ? findQuery.text : query;
    if (everythingQuery.empty()) {
        return true;
    }
    OpenQueryInEverything(everythingQuery);
    return true;
}

// Returns the file hit index when the selected row is a file result.
std::optional<size_t> GetSelectedFileResultIndex() {
    if (g_state.resultList == nullptr) {
        return std::nullopt;
    }
    const LRESULT selected = SendMessageW(g_state.resultList, LB_GETCURSEL, 0, 0);
    if (selected == LB_ERR) {
        return std::nullopt;
    }
    const LRESULT itemData = SendMessageW(g_state.resultList, LB_GETITEMDATA, static_cast<WPARAM>(selected), 0);
    if (!IsFileResultItemData(itemData)) {
        return std::nullopt;
    }
    const size_t hitIndex = FileResultHitIndex(itemData);
    if (hitIndex >= g_state.fileResults.size()) {
        return std::nullopt;
    }
    return hitIndex;
}

void AppendFileSearchRows(size_t availableSlots) {
    if (availableSlots == 0 || g_state.fileResults.empty()) {
        return;
    }
    size_t added = 0;
    for (size_t index = 0; index < g_state.fileResults.size() && added < availableSlots; ++index) {
        const dorun::EverythingHit& hit = g_state.fileResults[index];
        const std::wstring fullPath = dorun::EverythingClient::JoinPath(hit);
        const std::wstring& rowName = hit.fileName.empty() ? fullPath : hit.fileName;
        const LRESULT inserted = SendMessageW(
            g_state.resultList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(rowName.c_str()));
        if (inserted >= 0) {
            SendMessageW(
                g_state.resultList,
                LB_SETITEMDATA,
                static_cast<WPARAM>(inserted),
                static_cast<LPARAM>(kFileResultItemDataBase + static_cast<LRESULT>(index)));
            ++added;
        }
    }
}

void RebuildResultList() {
    // The find prefix is read from the untrimmed box text: "/find" plus the
    // trailing separator the builtin row writes must still count as find mode,
    // and ParseLauncherQuery() would trim that separator away.
    const std::wstring rawQuery = GetControlText(g_state.searchEdit);
    const ParsedLauncherQuery parsedQuery = ParseLauncherQuery(rawQuery);
    const std::wstring query = parsedQuery.text;
    const FindModeQuery findQuery = ParseFindModeQuery(rawQuery);
    const bool findMode = findQuery.active;
    // A slash query is a builtin lookup, but "/find ..." is a query for something
    // else: the file-search mode owns the whole list while it is active.
    const bool builtinQuery = !findMode && !query.empty() && query.front() == L'/';
    const std::wstring normalizedQuery = Lowercase(query);
    std::vector<std::wstring> normalizedTokens = SplitQueryTokens(normalizedQuery);

    // File search: fill g_state.fileResults for the current query before the
    // list is rebuilt. Only find mode queries Everything - normal typing stays
    // a pure launcher search, so the result list is never mixed from two
    // sources and a file query can never slow down command matching. Everything
    // receives the text after the prefix, untouched, so `ext:` and `!` arrive as
    // typed. The cached reply is reused while the query is unchanged (arrow keys
    // and re-renders must not re-run the IPC round trip).
    const bool wantsFileSearch = g_state.fileSearchConfig.enabled && findMode;
    if (!g_state.fileSearchConfig.enabled) {
        // Nothing was queried, so the list must not explain a status from an
        // earlier query either: ResetFileSearchResults clears both.
        ResetFileSearchResults();
        if (findMode) {
            g_state.fileSearchStatus = L"/find needs FILE_SEARCH_ENABLED: true in DoRun.yaml.";
        }
    } else if (wantsFileSearch) {
        RefreshFileSearchResults(findQuery.text);
        if (g_state.fileSearchStatus.empty() && findQuery.text.size() < kMinFileQueryLength) {
            // An empty list otherwise reads as "nothing found" instead of "type more".
            g_state.fileSearchStatus = findQuery.text.empty()
                ? L"Type to search files with Everything."
                : L"File search: type at least two characters.";
        }
    } else {
        // Normal typing and other slash commands are launcher-only: drop the
        // previous find-mode reply (and its status) so no file row and no stale
        // "Everything is not running" line leaks into their list.
        ResetFileSearchResults();
    }

    ULONGLONG nowTicks = 0;
    if (g_state.historyConfig.recencyEnabled) {
        SYSTEMTIME nowUtc {};
        GetSystemTime(&nowUtc);
        nowTicks = SystemTimeToUnixLikeTicks(nowUtc);
    }

    SendMessageW(g_state.resultList, WM_SETREDRAW, FALSE, 0);
    SendMessageW(g_state.resultList, LB_RESETCONTENT, 0, 0);

    std::vector<RankedResult> rankedResults;
    rankedResults.reserve(g_state.items.size());
    std::vector<size_t> candidateIndices;
    // Find mode has no command candidates at all: the loop below then keeps its
    // early exit and the entire launcher index stays out of the list.
    const bool canReuseLastMatches =
        !findMode &&
        g_state.lastSearch.valid &&
        !g_state.lastSearch.findMode &&
        g_state.lastSearch.builtinQuery == builtinQuery &&
        !g_state.lastSearch.normalizedQuery.empty() &&
        normalizedQuery.starts_with(g_state.lastSearch.normalizedQuery);

    if (findMode) {
        candidateIndices.clear();
    } else if (canReuseLastMatches) {
        candidateIndices = g_state.lastSearch.matchedItemIndices;
    } else {
        candidateIndices.reserve(g_state.items.size());
        for (size_t index = 0; index < g_state.items.size(); ++index) {
            candidateIndices.push_back(index);
        }
    }

    std::vector<size_t> matchedItemIndices;
    matchedItemIndices.reserve(candidateIndices.size());

    for (const size_t index : candidateIndices) {
        const LaunchItem& item = g_state.items[index];
        if (builtinQuery && item.sourceKind != ItemSourceKind::Synthetic) {
            continue;
        }
        if (!builtinQuery && item.sourceKind == ItemSourceKind::Synthetic) {
            continue;
        }
        int matchScore = ComputeMatchScore(item, normalizedTokens);
        if (matchScore < 0) {
            // An exact name followed by arguments ('aria2c --version', 'gh pr
            // list') is how these sources are meant to be used: the trailing
            // text is appended to the command line at launch time, so it must
            // not make the item drop out of the results.
            const bool acceptsTrailingArguments =
                item.sourceKind == ItemSourceKind::AliasDsl || item.sourceKind == ItemSourceKind::Scoopx;
            if (acceptsTrailingArguments && !normalizedTokens.empty() &&
                Lowercase(item.name) == normalizedTokens.front()) {
                matchScore = 100;
            } else if (builtinQuery && item.sourceKind == ItemSourceKind::Synthetic &&
                       std::wstring_view(item.commandLine).starts_with(kBuiltinCommandPrefix)) {
                // A slash command keeps its row while its arguments are typed:
                // the enter handler reads them from the box, so "/at 14:30
                // notepad" must still show (and rank) the /at row. The token is
                // compared with a space so /atq does not keep /at visible.
                const size_t prefixLength = std::wstring_view(kBuiltinCommandPrefix).size();
                const std::wstring token = L"/" + Lowercase(std::wstring_view(item.commandLine).substr(prefixLength));
                if (normalizedQuery == token || normalizedQuery.starts_with(token + L" ")) {
                    matchScore = 100;
                } else {
                    continue;
                }
            } else {
                continue;
            }
        }

        RankedResult result {};
        result.itemIndex = index;
        result.matchScore = matchScore;
        if (item.sourceKind != ItemSourceKind::Synthetic) {
            if (const auto it = g_state.historyByKey.find(item.itemKey); it != g_state.historyByKey.end()) {
                result.rank = it->second.rank;
                result.lastRunUtc = it->second.lastRunUtc;
                result.recencyBonus = ComputeRecencyBonus(it->second.lastRunUtc, nowTicks);
            }
        }
        result.finalScore = static_cast<double>(matchScore) * 1000.0 + result.rank * 20.0 + static_cast<double>(result.recencyBonus);
        rankedResults.push_back(std::move(result));
        matchedItemIndices.push_back(index);
    }

    std::sort(rankedResults.begin(), rankedResults.end(), [](const RankedResult& lhs, const RankedResult& rhs) {
        if (lhs.finalScore != rhs.finalScore) {
            return lhs.finalScore > rhs.finalScore;
        }
        if (lhs.matchScore != rhs.matchScore) {
            return lhs.matchScore > rhs.matchScore;
        }
        if (lhs.rank != rhs.rank) {
            return lhs.rank > rhs.rank;
        }
        if (lhs.lastRunUtc != rhs.lastRunUtc) {
            return lhs.lastRunUtc > rhs.lastRunUtc;
        }
        const LaunchItem& lhsItem = g_state.items[lhs.itemIndex];
        const LaunchItem& rhsItem = g_state.items[rhs.itemIndex];
        return _wcsicmp(lhsItem.name.c_str(), rhsItem.name.c_str()) < 0;
    });

    const size_t displayLimit = (std::min)(rankedResults.size(), kMaxDisplayedResults);
    for (size_t di = 0; di < displayLimit; ++di) {
        const RankedResult& result = rankedResults[di];
        const LaunchItem& item = g_state.items[result.itemIndex];
        const LRESULT inserted = SendMessageW(g_state.resultList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.name.c_str()));
        if (inserted >= 0) {
            SendMessageW(g_state.resultList, LB_SETITEMDATA, static_cast<WPARAM>(inserted), static_cast<LPARAM>(result.itemIndex));
        }
    }

    // Everything hits are the whole list in find mode, so nothing caps them at
    // the merged list's size.
    if (wantsFileSearch) {
        AppendFileSearchRows(g_state.fileResults.size());
    }

    if (SendMessageW(g_state.resultList, LB_GETCOUNT, 0, 0) > 0) {
        SendMessageW(g_state.resultList, LB_SETCURSEL, 0, 0);
    }
    SendMessageW(g_state.resultList, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_state.resultList, nullptr, TRUE);

    g_state.lastSearch.rawQuery = query;
    g_state.lastSearch.normalizedQuery = std::move(normalizedQuery);
    g_state.lastSearch.normalizedTokens = std::move(normalizedTokens);
    g_state.lastSearch.matchedItemIndices = std::move(matchedItemIndices);
    g_state.lastSearch.builtinQuery = builtinQuery;
    g_state.lastSearch.findMode = findMode;
    g_state.lastSearch.valid = true;
    UpdateSelectedItemDescription();
}

void RecordSuccessfulLaunch(const LaunchItem& item) {
    if (item.sourceKind == ItemSourceKind::Synthetic || !g_state.historyConfig.enabled) {
        return;
    }

    sqlite3* database = nullptr;
    if (!OpenHistoryDatabase(&database)) {
        return;
    }

    const std::wstring nowUtc = GetCurrentUtcTimestamp();
    bool success = ExecuteSql(database, "BEGIN IMMEDIATE TRANSACTION;");

    sqlite3_stmt* upsertStatement = nullptr;
    const wchar_t* upsertSql =
        L"INSERT INTO launch_history ("
        L"    item_key, display_name, command_line, working_directory, source_kind,"
        L"    run_count, rank, last_run_utc, created_utc, updated_utc"
        L") VALUES ("
        L"    ?, ?, ?, ?, ?,"
        L"    1, 1.0, ?, ?, ?"
        L") ON CONFLICT(item_key) DO UPDATE SET "
        L"    display_name = excluded.display_name,"
        L"    command_line = excluded.command_line,"
        L"    working_directory = excluded.working_directory,"
        L"    source_kind = excluded.source_kind,"
        L"    run_count = launch_history.run_count + 1,"
        L"    rank = launch_history.rank + 1.0,"
        L"    last_run_utc = excluded.last_run_utc,"
        L"    updated_utc = excluded.updated_utc;";

    if (success && PrepareStatement(database, upsertSql, &upsertStatement)) {
        success = BindText(upsertStatement, 1, item.itemKey) &&
            BindText(upsertStatement, 2, item.name) &&
            BindText(upsertStatement, 3, item.commandLine) &&
            BindText(upsertStatement, 4, item.workingDirectory) &&
            sqlite3_bind_int(upsertStatement, 5, static_cast<int>(item.sourceKind)) == SQLITE_OK &&
            BindText(upsertStatement, 6, nowUtc) &&
            BindText(upsertStatement, 7, nowUtc) &&
            BindText(upsertStatement, 8, nowUtc) &&
            sqlite3_step(upsertStatement) == SQLITE_DONE;
    } else {
        success = false;
    }
    FinalizeStatement(upsertStatement);

    double totalRank = 0.0;
    sqlite3_stmt* sumStatement = nullptr;
    if (success && PrepareStatement(database, L"SELECT COALESCE(SUM(rank), 0) FROM launch_history;", &sumStatement)) {
        if (sqlite3_step(sumStatement) == SQLITE_ROW) {
            totalRank = sqlite3_column_double(sumStatement, 0);
        } else {
            success = false;
        }
    } else if (success) {
        success = false;
    }
    FinalizeStatement(sumStatement);

    if (success && totalRank > g_state.historyConfig.rankSumLimit) {
        sqlite3_stmt* decayStatement = nullptr;
        if (PrepareStatement(database, L"UPDATE launch_history SET rank = rank * ?, updated_utc = ?;", &decayStatement)) {
            success = sqlite3_bind_double(decayStatement, 1, g_state.historyConfig.decayFactor) == SQLITE_OK &&
                BindText(decayStatement, 2, nowUtc) &&
                sqlite3_step(decayStatement) == SQLITE_DONE;
        } else {
            success = false;
        }
        FinalizeStatement(decayStatement);
    }

    sqlite3_stmt* pruneStatement = nullptr;
    if (success && PrepareStatement(database, L"DELETE FROM launch_history WHERE rank < ?;", &pruneStatement)) {
        success = sqlite3_bind_double(pruneStatement, 1, g_state.historyConfig.pruneBelow) == SQLITE_OK &&
            sqlite3_step(pruneStatement) == SQLITE_DONE;
    } else if (success) {
        success = false;
    }
    FinalizeStatement(pruneStatement);

    sqlite3_stmt* trimStatement = nullptr;
    if (success && PrepareStatement(database,
            L"DELETE FROM launch_history WHERE id IN ("
            L"    SELECT id FROM launch_history "
            L"    ORDER BY rank DESC, last_run_utc DESC "
            L"    LIMIT -1 OFFSET ?"
            L");",
            &trimStatement)) {
        success = sqlite3_bind_int(trimStatement, 1, g_state.historyConfig.maxRows) == SQLITE_OK &&
            sqlite3_step(trimStatement) == SQLITE_DONE;
    } else if (success) {
        success = false;
    }
    FinalizeStatement(trimStatement);

    ExecuteSql(database, success ? "COMMIT;" : "ROLLBACK;");
    sqlite3_close(database);

    if (success) {
        HistoryInfo& info = g_state.historyByKey[item.itemKey];
        info.rank += 1.0;
        info.runCount += 1;
        info.lastRunUtc = nowUtc;
    }
}

void ReloadAllConfiguration(bool hideLauncherOnSuccess) {
    // A reload throws away the items the watchdogs were built from, so they stop
    // here and only come back for entries that still ask for keep_alive. The
    // children themselves keep running: DoRun never takes them down with it.
    ClearKeepAliveEntries();
    LoadHotkeyConfig();
    AppendHotkeyDebugLog(L"Reloading configuration.");
    LoadHistoryConfig();
    LoadLauncherAppearanceConfig();
    LoadCommandVariables();
    LoadCommandItems(false);
    LoadCronTasks();
    LoadManagedHotkeys();
    LoadCopyCommandHotkeyConfig();
    LoadClipboardConfig();
    LoadFileSearchConfig();
    LoadConfigReloadConfig();
    LoadDialogFollowConfig();
    RefreshMonitoredConfigFiles();
    UpdateUiFont(g_state.dpi);
    g_state.hotkeyRegistrationFailures.clear();
    RegisterLauncherHotkey();
    RegisterClipboardHotkey();
    RegisterManagedHotkeys();
    ConfigureKeyboardHook();
    ConfigureDialogFollowHook();
    ApplyFileSearchConfig();
    ShowHotkeyRegistrationFailures();
    if (g_state.clipboardConfig.enabled) {
        LoadClipboardEntriesFromFile();
        StartClipboardPolling();
    } else {
        StopClipboardPolling();
        g_state.clipboardEntries.clear();
        // The disabled feature drops its blobs as well, so the store does not
        // keep megabytes of images nobody can reach.
        SaveClipboardEntriesToFile(true);
        ResetClipboardThumbnailCache();
        HideClipboardHistory();
    }
    if (g_state.clipboardWindow != nullptr) {
        ApplyClipboardFonts();
        LayoutClipboardWindow();
    }
    ApplyLauncherAppearance();
    ApplyFont(g_state.searchEdit, g_state.searchFont);
    ApplyFont(g_state.resultList, g_state.resultFont);
    ApplyFont(g_state.descriptionText, g_state.descriptionFont);
    LayoutLauncher();
    ReportKeepAliveProblems(g_state.reportedKeepAliveProblems);
    // The reload may have changed CONFIG_AUTO_RELOAD_SECONDS.
    StartConfigAutoReloadTimer();
    RequestLauncherDataRefresh(true, true);
    if (hideLauncherOnSuccess) {
        HideLauncher();
    }
}

bool LaunchConfiguredItem(const LaunchItem& item, bool hideLauncherOnSuccess, std::optional<int> showCommandOverride = std::nullopt) {
    if (!DoesCurrentHostMatchFilter(item.hostFilter)) {
        return true;
    }

    AppendHotkeyDebugLog(L"Launching item: " + item.name + L" | command=" + item.commandLine);
    if (item.sourceKind == ItemSourceKind::Synthetic) {
        const std::wstring command = Lowercase(item.commandLine);
        bool success = false;
        if (command == L"builtin:quit") {
            PostMessageW(g_state.hostWindow, WM_CLOSE, 0, 0);
            success = true;
        } else if (command == L"builtin:reload") {
            ReloadAllConfiguration(hideLauncherOnSuccess);
            success = true;
        } else if (command == L"builtin:reboot") {
            const int response = MessageBoxW(
                g_state.launcherWindow,
                L"Restart the computer now?",
                L"Confirm Reboot",
                MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2);
            if (response == IDYES) {
                success = RunShellCommand(L"shutdown.exe", L"/r /t 0");
            }
        } else if (command == L"builtin:poweroff") {
            const int response = MessageBoxW(
                g_state.launcherWindow,
                L"Shut down the computer now?",
                L"Confirm Shutdown",
                MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2);
            if (response == IDYES) {
                success = RunShellCommand(L"shutdown.exe", L"/s /t 0");
            }
        } else if (command == L"builtin:hibernate") {
            success = SuspendSystem(true);
        } else if (command == L"builtin:standby") {
            success = SuspendSystem(false);
        } else if (command == L"builtin:config") {
            const std::wstring path = GetWritableConfigPath(kConfigFileName);
            success = EnsureFileExists(path) && OpenPathWithConfiguredEditor(path);
        } else if (command == L"builtin:cmdconfig") {
            const std::wstring path = GetWritableConfigPath(kCommandFileName);
            success = EnsureFileExists(path) && OpenPathWithConfiguredEditor(path);
        } else if (command == L"builtin:clipboard") {
            ShowClipboardHistory();
            return true;
        } else if (command == L"builtin:find") {
            // Enter on the /find row starts the file-search mode: the prefix stays
            // in the box (that is what keeps command matches out of the list) and
            // the caret is left behind it so the next keystroke is the query.
            const std::wstring findPrefix = std::wstring(kFindQueryPrefix) + L" ";
            SetWindowTextW(g_state.searchEdit, findPrefix.c_str());
            SendMessageW(
                g_state.searchEdit,
                EM_SETSEL,
                static_cast<WPARAM>(findPrefix.size()),
                static_cast<LPARAM>(findPrefix.size()));
            KillTimer(g_state.launcherWindow, kSearchDebounceTimerId);
            RequestResultListRebuild();
            return true;
        } else if (command == L"builtin:at") {
            // Enter on the bare /at row leaves "/at " in the box with the caret
            // behind it, so the next keystroke is the time (same idea as /find).
            const std::wstring atPrefix = L"/at ";
            SetWindowTextW(g_state.searchEdit, atPrefix.c_str());
            SendMessageW(
                g_state.searchEdit,
                EM_SETSEL,
                static_cast<WPARAM>(atPrefix.size()),
                static_cast<LPARAM>(atPrefix.size()));
            KillTimer(g_state.launcherWindow, kSearchDebounceTimerId);
            RequestResultListRebuild();
            return true;
        } else if (command == L"builtin:atq") {
            ShowAtQueue();
            return true;
        }

        if (success && hideLauncherOnSuccess) {
            HideLauncher();
        }
        return success;
    }

    SetEnglishImeForWindow(g_state.searchEdit);
    // Capture the pre-expansion command and working directory so that
    // runtime variables ${CMD} and ${CWD} expand to the concrete values
    // rather than recursing into themselves.
    std::wstring rawCommand = item.commandLine;
    if (item.sourceKind == ItemSourceKind::AliasDsl || item.sourceKind == ItemSourceKind::Scoopx) {
        const std::wstring searchQuery = ParseLauncherQuery(GetControlText(g_state.searchEdit)).text;
        const std::wstring lowerQuery = Lowercase(searchQuery);
        const std::wstring lowerName = Lowercase(item.name);
        if (lowerQuery.starts_with(lowerName)) {
            std::wstring_view trailing(searchQuery);
            trailing.remove_prefix(lowerName.size());
            const std::wstring trailingArgs = Trim(trailing);
            if (!trailingArgs.empty()) {
                rawCommand += L" " + trailingArgs;
            }
        }
    }
    const std::wstring rawWorkingDir = item.workingDirectory;
    const std::wstring cmdText = ExpandRuntimeVariables(rawCommand, rawCommand, rawWorkingDir);
    const std::wstring cwdText = ExpandRuntimeVariables(rawWorkingDir, rawCommand, rawWorkingDir);
    const int effectiveShowCommand = showCommandOverride.value_or(item.showCommand);
    const bool launched = item.inlineBatchScript.empty()
        ? LaunchProcessCommand(
              cmdText,
              cwdText,
              effectiveShowCommand,
              item.priorityClass,
              0,
              nullptr,
              &item.environmentVariables,
              &item.environmentPathPrefixes,
              // LaunchConfiguredItem: a searched item can carry keep_alive too.
              &item)
        : LaunchInlineBatchScript(item, nullptr, effectiveShowCommand);
    if (!launched) {
        return false;
    }

    RecordSuccessfulLaunch(item);
    if (hideLauncherOnSuccess) {
        HideLauncher();
    }
    return true;
}

bool LaunchBuiltinQueryCommand(std::wstring_view query) {
    const std::wstring trimmedQuery = Trim(query);
    if (trimmedQuery.empty() || trimmedQuery.front() != L'/') {
        return false;
    }

    std::wstring commandText = Trim(std::wstring_view(trimmedQuery).substr(1));
    if (commandText.empty()) {
        return false;
    }

    const size_t commandEnd = commandText.find_first_of(L" \t");
    const std::wstring commandName = Lowercase(commandText.substr(0, commandEnd));
    const std::wstring arguments = commandEnd == std::wstring::npos ? L"" : Trim(commandText.substr(commandEnd + 1));

    if (commandName == L"at") {
        return HandleAtCommand(arguments);
    }

    if (commandName == L"atq") {
        return ShowAtQueue();
    }

    if (commandName == L"find") {
        if (!g_state.fileSearchConfig.enabled) {
            ShowCopyFeedback(L"/find needs FILE_SEARCH_ENABLED: true in DoRun.yaml.");
            return true;
        }
        // "/find" and "/find <text>" are both queries, not commands: fall through
        // to the normal launch path so the builtin "/find" row starts the mode and
        // "/find <text>" opens the selected file hit. The prefix only stays in the
        // box when it is already being used as a mode, which is exactly what keeps
        // command matches out of the list.
        return false;
    }

    if (commandName == L"view") {
        if (arguments.empty()) {
            return false;
        }
        const bool success = OpenPathWithConfiguredViewer(arguments);
        if (success) {
            HideLauncher();
        }
        return success;
    }

    if (commandName != L"kill") {
        return false;
    }

    if (arguments.empty()) {
        return false;
    }

    std::wstring imageName(arguments);
    if (!imageName.ends_with(L".exe")) {
        imageName += L".exe";
    }

    // A keep_alive watchdog would otherwise resurrect exactly the process the
    // user just asked to be rid of, so it stops before taskkill runs.
    StopKeepAliveForImageName(imageName);

    std::wstring commandLine = L"%SystemRoot%\\System32\\taskkill.exe /im ";
    commandLine += QuoteCommandLineArgument(imageName);
    commandLine += L" /f";
    if (LaunchProcessCommand(commandLine, L"", SW_HIDE, NORMAL_PRIORITY_CLASS)) {
        HideLauncher();
        return true;
    }
    return false;
}

bool LaunchItemByIndex(size_t index, std::optional<int> showCommandOverride = std::nullopt) {
    if (index >= g_state.items.size()) {
        return false;
    }

    const LaunchItem& item = g_state.items[index];
    return LaunchConfiguredItem(item, true, showCommandOverride);
}

void LaunchSelectedItem() {
    const LRESULT selected = SendMessageW(g_state.resultList, LB_GETCURSEL, 0, 0);
    if (selected == LB_ERR) {
        return;
    }

    if (const std::optional<size_t> hitIndex = GetSelectedFileResultIndex()) {
        LaunchFileSearchHit(*hitIndex);
        return;
    }

    const LRESULT itemData = SendMessageW(g_state.resultList, LB_GETITEMDATA, static_cast<WPARAM>(selected), 0);
    if (itemData == LB_ERR) {
        return;
    }
    // Read the prefix from the live search box so a forced-visible console is
    // honored even when the debounced result rebuild has not run yet.
    LaunchItemByIndex(
        static_cast<size_t>(itemData),
        ParseLauncherQuery(GetControlText(g_state.searchEdit)).showCommand);
}

std::optional<size_t> GetSelectedItemIndex() {
    if (g_state.resultList == nullptr) {
        return std::nullopt;
    }
    const LRESULT selected = SendMessageW(g_state.resultList, LB_GETCURSEL, 0, 0);
    if (selected == LB_ERR) {
        return std::nullopt;
    }
    const LRESULT itemData = SendMessageW(g_state.resultList, LB_GETITEMDATA, static_cast<WPARAM>(selected), 0);
    if (itemData == LB_ERR || IsFileResultItemData(itemData) ||
        static_cast<size_t>(itemData) >= g_state.items.size()) {
        return std::nullopt;
    }
    return static_cast<size_t>(itemData);
}

// Builds the command line that would be executed for the given item, with alias
// arguments from the search box and runtime variables resolved, so it can be
// pasted into a shell.
std::optional<std::wstring> BuildCopyableCommandText(size_t index) {
    if (index >= g_state.items.size()) {
        return std::nullopt;
    }

    const LaunchItem& item = g_state.items[index];
    const std::wstring searchQuery = ParseLauncherQuery(GetControlText(g_state.searchEdit)).text;

    if (item.sourceKind == ItemSourceKind::Synthetic) {
        // Built-in slash commands only exist as typed query text.
        if (searchQuery.empty()) {
            return std::nullopt;
        }
        return searchQuery;
    }

    std::wstring rawCommand = item.inlineBatchScript.empty() ? item.commandLine : item.inlineBatchScript;
    if (item.sourceKind == ItemSourceKind::AliasDsl || item.sourceKind == ItemSourceKind::Scoopx) {
        const std::wstring lowerQuery = Lowercase(searchQuery);
        const std::wstring lowerName = Lowercase(item.name);
        if (lowerQuery.starts_with(lowerName)) {
            std::wstring_view trailing(searchQuery);
            trailing.remove_prefix(lowerName.size());
            const std::wstring trailingArgs = Trim(trailing);
            if (!trailingArgs.empty()) {
                rawCommand += L" " + trailingArgs;
            }
        }
    }

    std::wstring commandText = Trim(ExpandRuntimeVariables(rawCommand, rawCommand, item.workingDirectory));
    if (commandText.empty()) {
        return std::nullopt;
    }
    return commandText;
}

// Writes CF_UNICODETEXT for a view without assuming the view's backing buffer
// has a terminator right after it (substring views do not).

// Copies a global memory block into the clipboard under the given format. The
// caller keeps ownership of nothing: on success the clipboard owns the handle.
bool SetClipboardFormatData(UINT format, const void* data, size_t size) {
    if (data == nullptr || size == 0) {
        return false;
    }
    HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE, size);
    if (handle == nullptr) {
        return false;
    }
    void* buffer = GlobalLock(handle);
    if (buffer == nullptr) {
        GlobalFree(handle);
        return false;
    }
    std::memcpy(buffer, data, size);
    GlobalUnlock(handle);
    if (SetClipboardData(format, handle) == nullptr) {
        GlobalFree(handle);
        return false;
    }
    return true;
}

bool SetClipboardUnicodeText(std::wstring_view text) {
    const std::wstring owned(text);
    return SetClipboardFormatData(CF_UNICODETEXT, owned.c_str(), (owned.size() + 1) * sizeof(wchar_t));
}

bool CopyTextToClipboard(std::wstring_view text) {
    HWND owner = g_state.launcherWindow;
    if (IsWindowVisible(g_state.clipboardWindow) != FALSE) {
        owner = g_state.clipboardWindow;
    }
    if (OpenClipboard(owner) == FALSE) {
        return false;
    }

    bool copied = false;
    if (EmptyClipboard() != FALSE) {
        copied = SetClipboardUnicodeText(text);
    }
    CloseClipboard();

    if (copied && g_state.clipboardConfig.enabled) {
        // Record our own copies immediately instead of waiting for the poll,
        // and mark the sequence number as consumed so it is not read twice.
        g_state.lastClipboardSequenceNumber = GetClipboardSequenceNumber();
        g_state.clipboardSourceProcess.clear();
        g_state.clipboardSourceExcluded = false;
        ClipboardEntry entry {};
        entry.kind = ClipboardEntryKind::Text;
        entry.text = std::wstring(text);
        AddClipboardEntry(std::move(entry));
        if (IsWindowVisible(g_state.clipboardWindow) != FALSE) {
            ReloadClipboardHistory();
        }
    }
    return copied;
}

// Writes CF_HDROP (a DROPFILES header followed by NUL-terminated full paths)
// so pasting into Explorer moves/copies the real files back.
bool SetClipboardDropFiles(const std::vector<std::wstring>& files) {
    if (files.empty()) {
        return false;
    }

    // Unicode DROPFILES: fWide = TRUE, then the paths each NUL terminated with
    // one extra NUL closing the list.
    size_t characterCount = 0;
    for (const std::wstring& path : files) {
        characterCount += path.size() + 1;
    }
    characterCount += 1;

    const size_t headerSize = sizeof(DROPFILES);
    const size_t size = headerSize + characterCount * sizeof(wchar_t);
    HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size);
    if (handle == nullptr) {
        return false;
    }
    DROPFILES* dropFiles = static_cast<DROPFILES*>(GlobalLock(handle));
    if (dropFiles == nullptr) {
        GlobalFree(handle);
        return false;
    }
    dropFiles->pFiles = static_cast<DWORD>(headerSize);
    dropFiles->fWide = TRUE;

    wchar_t* cursor = reinterpret_cast<wchar_t*>(reinterpret_cast<char*>(dropFiles) + headerSize);
    for (const std::wstring& path : files) {
        std::memcpy(cursor, path.c_str(), path.size() * sizeof(wchar_t));
        cursor += path.size();
        *cursor = L'\0';
        ++cursor;
    }
    *cursor = L'\0';
    GlobalUnlock(handle);

    if (SetClipboardData(CF_HDROP, handle) == nullptr) {
        GlobalFree(handle);
        return false;
    }

    // Best effort, mirrors what Explorer does: the default drop effect is copy
    // so a paste into an Explorer folder does not look like a move request.
    const UINT dropEffectFormat = RegisterClipboardFormatW(kClipboardDropEffectFormatName);
    if (dropEffectFormat != 0) {
        const DWORD dropEffect = DROPEFFECT_COPY;
        SetClipboardFormatData(dropEffectFormat, &dropEffect, sizeof(dropEffect));
    }
    return true;
}

// Puts a whole history entry back on the clipboard, including its rich text,
// image, and file representations, and re-records it as the newest entry.
bool CopyClipboardEntryToClipboard(const ClipboardEntry& entry) {
    HWND owner = g_state.launcherWindow;
    if (IsWindowVisible(g_state.clipboardWindow) != FALSE) {
        owner = g_state.clipboardWindow;
    }

    if (OpenClipboard(owner) == FALSE) {
        return false;
    }

    bool copied = false;
    if (EmptyClipboard() != FALSE) {
        bool wroteAnything = false;
        std::wstring text = entry.text;

        if (entry.kind == ClipboardEntryKind::Files) {
            wroteAnything = SetClipboardDropFiles(entry.files) || wroteAnything;
            if (!entry.files.empty()) {
                // Explorer pastes fine with CF_HDROP alone, but Notepad and
                // consoles fall back to text, so add the path list as text.
                std::wstring joined;
                for (const std::wstring& path : entry.files) {
                    if (!joined.empty()) {
                        joined += L"\r\n";
                    }
                    joined += path;
                }
                SetClipboardUnicodeText(joined);
            }
        } else if (entry.kind == ClipboardEntryKind::Image) {
            const std::vector<char> dib = ReadClipboardBlob(entry.imageHash, false);
            if (!dib.empty()) {
                // Publish the format the payload was captured as. Older apps
                // only look at CF_DIB, so a DIBV5 payload is also offered as
                // CF_DIB; it keeps the smaller header subset they can read.
                const UINT format = entry.imageFormat == CF_DIBV5 ? CF_DIBV5 : CF_DIB;
                wroteAnything = SetClipboardFormatData(format, dib.data(), dib.size()) || wroteAnything;
                if (format == CF_DIBV5) {
                    // Older readers only look at CF_DIB, so repack the V5
                    // header as the 40-byte variant as well.
                    const std::vector<char> plainDib = ConvertClipboardDibToBitmapInfoHeader(dib);
                    if (!plainDib.empty()) {
                        SetClipboardFormatData(CF_DIB, plainDib.data(), plainDib.size());
                    }
                }
            }
        } else {
            // Plain text first: every target understands it, and the RTF
            // format on top lets Word/WordPad restore the formatting. With
            // CLIPBOARD_RICH_TEXT_AS_PLAIN the RTF format is simply not
            // published, which turns every rich text copy into plain text.
            if (!text.empty()) {
                wroteAnything = SetClipboardUnicodeText(text) || wroteAnything;
            }
            const bool publishRichText = entry.rtfHash != 0 && !g_state.clipboardConfig.richTextAsPlain;
            if (publishRichText) {
                const std::vector<char> rtf = ReadClipboardBlob(entry.rtfHash, true);
                if (!rtf.empty()) {
                    const UINT rtfFormat = RegisterClipboardFormatW(kClipboardRtfFormatName);
                    if (rtfFormat != 0) {
                        // The registered RTF format is a byte stream, not a
                        // NUL terminated string: copy it verbatim.
                        wroteAnything = SetClipboardFormatData(rtfFormat, rtf.data(), rtf.size()) || wroteAnything;
                    }
                }
            }
        }

        copied = wroteAnything;
    }
    CloseClipboard();

    if (copied && g_state.clipboardConfig.enabled) {
        // Record the copy at the top, as CopyTextToClipboard does for text.
        g_state.lastClipboardSequenceNumber = GetClipboardSequenceNumber();
        g_state.clipboardSourceProcess.clear();
        g_state.clipboardSourceExcluded = false;
        ClipboardEntry recorded = entry;
        if (recorded.kind == ClipboardEntryKind::Image && recorded.text.empty()) {
            recorded.text = BuildClipboardImageSummary(recorded.imageWidth, recorded.imageHeight, recorded.imageFormat);
        }
        AddClipboardEntry(std::move(recorded));
        if (IsWindowVisible(g_state.clipboardWindow) != FALSE) {
            ReloadClipboardHistory();
        }
    }
    return copied;
}

// Copies an entry as plain text only, dropping its RTF/image/file formats.
// Used by the popup keys that intentionally flatten a rich copy.
// Reads a file as UTF-8 and returns it as wide text. Binary content is rejected
// instead of pasted: the clipboard entry is meant for text, and pasting a PNG as
// mojibake helps nobody. The check is a BOM/heuristic sniff rather than a full
// parser, which is enough to tell text from the binary files users copy.
bool ReadFileAsTextForPaste(const std::wstring& path, size_t byteBudget, std::wstring* text, std::wstring* reason) {
    if (text == nullptr || reason == nullptr) {
        return false;
    }
    text->clear();
    reason->clear();

    std::error_code error;
    const auto fileSize = std::filesystem::file_size(path, error);
    if (error) {
        *reason = L"cannot read";
        return false;
    }
    if (fileSize > byteBudget) {
        *reason = L"too large";
        return false;
    }

    std::ifstream stream(path, std::ios::binary);
    if (!stream.is_open()) {
        *reason = L"cannot open";
        return false;
    }
    std::string bytes;
    bytes.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());

    // A NUL byte in the first few KB is the usual "this is binary" signal; real
    // text files (including UTF-16, which also contains NULs) are handled below.
    const size_t probeLength = std::min<size_t>(bytes.size(), 4096);
    bool looksBinary = false;
    for (size_t index = 0; index < probeLength; ++index) {
        const unsigned char value = static_cast<unsigned char>(bytes[index]);
        if (value == 0x00 && index > 1) {
            // UTF-16LE has a NUL at odd offsets and starts with a BOM, so only
            // treat this as binary when there is no UTF-16 BOM.
            looksBinary = true;
            break;
        }
        if (value < 0x09 || (value > 0x0D && value < 0x20)) {
            looksBinary = true;
            break;
        }
    }

    const bool utf16Le = bytes.size() >= 2 && bytes[0] == '\xFF' && bytes[1] == '\xFE';
    const bool utf16Be = bytes.size() >= 2 && bytes[0] == '\xFE' && bytes[1] == '\xFF';
    if (utf16Le || utf16Be) {
        // Decode UTF-16 directly; the NUL test above would have flagged it.
        const size_t codeUnits = (bytes.size() - 2) / 2;
        text->reserve(codeUnits);
        for (size_t index = 0; index < codeUnits; ++index) {
            const size_t offset = 2 + index * 2;
            // UTF-16LE stores the low byte first; UTF-16BE stores the high byte
            // first. wchar_t is 16 bits on Windows, so the unit maps directly.
            const unsigned char lowByte = static_cast<unsigned char>(bytes[utf16Le ? offset : offset + 1]);
            const unsigned char highByte = static_cast<unsigned char>(bytes[utf16Le ? offset + 1 : offset]);
            text->push_back(static_cast<wchar_t>((highByte << 8) | lowByte));
        }
        return !text->empty();
    }
    if (looksBinary) {
        *reason = L"looks binary";
        return false;
    }

    // Plain UTF-8. Converting through MultiByteToWideChar keeps the code page
    // handling in one place and copes with a BOM by skipping it.
    const size_t bomBytes = bytes.size() >= 3 && bytes[0] == '\xEF' && bytes[1] == '\xBB' && bytes[2] == '\xBF' ? 3 : 0;
    const int byteCount = static_cast<int>(bytes.size() - bomBytes);
    if (byteCount == 0) {
        return false;
    }
    int wideLength = MultiByteToWideChar(CP_UTF8, 0, bytes.data() + bomBytes, byteCount, nullptr, 0);
    if (wideLength <= 0) {
        // Not valid UTF-8; fall back to the system ANSI code page so legacy
        // text files still paste readably.
        wideLength = MultiByteToWideChar(CP_ACP, 0, bytes.data() + bomBytes, byteCount, nullptr, 0);
        if (wideLength <= 0) {
            *reason = L"cannot decode";
            return false;
        }
        text->resize(static_cast<size_t>(wideLength));
        MultiByteToWideChar(CP_ACP, 0, bytes.data() + bomBytes, byteCount, text->data(), wideLength);
        return true;
    }
    text->resize(static_cast<size_t>(wideLength));
    MultiByteToWideChar(CP_UTF8, 0, bytes.data() + bomBytes, byteCount, text->data(), wideLength);
    return true;
}

// Directory used for the scratch file handed to the editor. Reuses the existing
// temp directory so nothing new has to be created on disk.
std::wstring MakeClipboardEditFilePath() {
    std::error_code error;
    const std::filesystem::path directory = GetTempBatchDirectory();
    std::filesystem::create_directories(directory, error);

    const DWORD processId = GetCurrentProcessId();
    const ULONGLONG tickCount = GetTickCount64();
    const std::wstring fileName =
        L"DoRun-clip-edit-" + std::to_wstring(processId) + L"-" + std::to_wstring(tickCount) + L".txt";
    return (directory / fileName).wstring();
}

// Starts the configured EDITOR on path and hands back the process handle. The
// caller waits for it, so a GUI editor that returns immediately after spawning
// its own window is the caller's problem, not this helper's.
bool LaunchEditorAndWaitForExit(const std::wstring& path, HANDLE* process) {
    if (process != nullptr) {
        *process = nullptr;
    }

    const std::wstring editorCommand = Trim(ExpandEnvironmentVariables(g_state.editorConfig.commandLine));
    std::wstring commandLine;
    if (editorCommand.empty()) {
        // No EDITOR configured: fall back to the shell's default handler so the
        // hotkey still does something useful.
        commandLine = L"notepad.exe " + QuoteCommandLineArgument(path);
    } else {
        commandLine = editorCommand + L" " + QuoteCommandLineArgument(path);
    }

    HANDLE launched = nullptr;
    if (!LaunchProcessCommand(commandLine, L"", SW_SHOWNORMAL, NORMAL_PRIORITY_CLASS, 0, &launched)) {
        return false;
    }
    if (process != nullptr) {
        *process = launched;
    } else if (launched != nullptr) {
        CloseHandle(launched);
    }
    return true;
}

// Puts a ready-made plain text payload on the clipboard and records it as a new
// text entry. Shared by the plain-text variants so they agree on history
// bookkeeping.
bool PutPlainTextOnClipboard(const std::wstring& text) {
    HWND owner = g_state.launcherWindow;
    if (IsWindowVisible(g_state.clipboardWindow) != FALSE) {
        owner = g_state.clipboardWindow;
    }
    if (OpenClipboard(owner) == FALSE) {
        return false;
    }

    bool copied = false;
    if (EmptyClipboard() != FALSE) {
        copied = SetClipboardUnicodeText(text);
    }
    CloseClipboard();

    if (copied && g_state.clipboardConfig.enabled) {
        g_state.lastClipboardSequenceNumber = GetClipboardSequenceNumber();
        g_state.clipboardSourceProcess.clear();
        g_state.clipboardSourceExcluded = false;
        ClipboardEntry recorded {};
        recorded.kind = ClipboardEntryKind::Text;
        recorded.text = text.size() > kClipboardMaxEntryLength ? text.substr(0, kClipboardMaxEntryLength) : text;
        AddClipboardEntry(std::move(recorded));
        if (IsWindowVisible(g_state.clipboardWindow) != FALSE) {
            ReloadClipboardHistory();
        }
    }
    return copied;
}

bool CopyClipboardEntryAsPlainText(const ClipboardEntry& entry) {
    std::wstring text = entry.text;
    if (text.empty()) {
        // Image entries have no text payload of their own; use their human
        // readable description instead of copying nothing. File entries fall
        // back to the path list, which is what a plain-text consumer can use.
        text = BuildClipboardEntryDescription(entry);
    }
    return PutPlainTextOnClipboard(text);
}

// Shift+Enter on a file entry: paste the file's contents, not the file. Files
// that are unreadable, binary, or over the size budget are reported through
// statusMessage so the caller can explain why nothing was pasted.
bool CopyClipboardFileContents(const ClipboardEntry& entry, std::wstring* statusMessage) {
    if (statusMessage != nullptr) {
        statusMessage->clear();
    }
    if (entry.kind != ClipboardEntryKind::Files || entry.files.empty()) {
        return false;
    }

    std::wstring combined;
    std::vector<std::wstring> skipped;
    size_t budget = kClipboardMaxFilePasteTotalBytes;
    for (const std::wstring& path : entry.files) {
        if (budget == 0) {
            skipped.push_back(path);
            continue;
        }
        std::wstring text;
        std::wstring reason;
        const size_t perFileBudget = std::min(budget, kClipboardMaxFilePasteBytes);
        if (!ReadFileAsTextForPaste(path, perFileBudget, &text, &reason)) {
            AppendHotkeyDebugLog(L"Shift+Enter skipped " + path + L": " + reason);
            skipped.push_back(path);
            continue;
        }
        if (!combined.empty()) {
            // Separate files so the join stays readable in the paste target.
            combined += L"\r\n";
        }
        combined += text;
        budget = (text.size() >= budget) ? 0 : (budget - text.size());
    }

    if (combined.empty()) {
        if (statusMessage != nullptr) {
            *statusMessage = skipped.empty()
                ? L"No readable text in that file entry."
                : L"File content not pasted: unreadable or binary (" + std::to_wstring(skipped.size()) + L" file(s) skipped).";
        }
        return false;
    }

    if (!PutPlainTextOnClipboard(combined)) {
        if (statusMessage != nullptr) {
            *statusMessage = L"Could not put the file content on the clipboard.";
        }
        return false;
    }

    if (statusMessage != nullptr && !skipped.empty()) {
        *statusMessage = L"Pasted text of " + std::to_wstring(entry.files.size() - skipped.size()) +
            L" file(s); " + std::to_wstring(skipped.size()) + L" skipped (binary, unreadable, or too large).";
    } else if (statusMessage != nullptr) {
        *statusMessage = L"Pasted text content of " + std::to_wstring(entry.files.size()) + L" file(s).";
    }
    return true;
}

// Shift+Enter on a rich text entry: paste its plain text only, so the target
// receives no formatting. Falls back to the stored text when the RTF blob is
// gone (the entry keeps its plain-text copy precisely for this case).
bool CopyClipboardRichTextAsPlain(const ClipboardEntry& entry, std::wstring* statusMessage) {
    if (statusMessage != nullptr) {
        statusMessage->clear();
    }
    if (entry.kind != ClipboardEntryKind::RichText) {
        return false;
    }

    std::wstring text = entry.text;
    if (text.empty()) {
        if (statusMessage != nullptr) {
            *statusMessage = L"That rich text entry has no plain-text form.";
        }
        return false;
    }
    if (!PutPlainTextOnClipboard(text)) {
        if (statusMessage != nullptr) {
            *statusMessage = L"Could not put the plain text on the clipboard.";
        }
        return false;
    }
    if (statusMessage != nullptr) {
        *statusMessage = L"Pasted as plain text (RTF formatting dropped).";
    }
    return true;
}

// Clears the transient copy status line. Callers that are about to refresh the
// description themselves can pass refreshDescription = false.
void ClearCopyFeedback(bool refreshDescription) {
    if (g_state.launcherWindow != nullptr) {
        KillTimer(g_state.launcherWindow, kCopyFeedbackTimerId);
    }
    if (g_state.copyFeedbackText.empty()) {
        return;
    }
    g_state.copyFeedbackText.clear();
    if (refreshDescription) {
        UpdateSelectedItemDescription();
    }
}

void ShowCopyFeedback(std::wstring text) {
    g_state.copyFeedbackText = std::move(text);
    UpdateSelectedItemDescription();
    if (g_state.launcherWindow != nullptr) {
        KillTimer(g_state.launcherWindow, kCopyFeedbackTimerId);
        SetTimer(g_state.launcherWindow, kCopyFeedbackTimerId, kCopyFeedbackDurationMs, nullptr);
    }
}

void CopySelectedCommandLine() {
    if (!IsWindowVisible(g_state.launcherWindow)) {
        return;
    }

    // A file row has no command line, but its full path is exactly what a copy
    // from the launcher should put on the clipboard.
    if (const std::optional<size_t> hitIndex = GetSelectedFileResultIndex()) {
        const std::wstring path = dorun::EverythingClient::JoinPath(g_state.fileResults[*hitIndex]);
        if (path.empty()) {
            return;
        }
        if (CopyTextToClipboard(path)) {
            AppendHotkeyDebugLog(L"Copied file path: " + path);
            ShowCopyFeedback(L"Copied: " + path);
        } else {
            ShowCopyFeedback(L"Failed to copy the file path to the clipboard.");
        }
        return;
    }

    const std::optional<size_t> index = GetSelectedItemIndex();
    if (!index) {
        return;
    }
    const std::optional<std::wstring> commandText = BuildCopyableCommandText(*index);
    if (!commandText) {
        return;
    }

    if (CopyTextToClipboard(*commandText)) {
        AppendHotkeyDebugLog(L"Copied command line: " + *commandText);
        ShowCopyFeedback(L"Copied: " + *commandText);
    } else {
        AppendHotkeyDebugLog(L"Failed to copy command line: " + *commandText);
        ShowCopyFeedback(L"Failed to copy command line to clipboard.");
    }
}

// The copy hotkey is scoped to the launcher window, so it does not steal a
// global hotkey from other applications. It is handled centrally from the
// message loop so it also works while a launcher child control has focus.
bool HandleCopyCommandHotkeyKeyDown(WPARAM vkCode, LPARAM keyData) {
    if (!g_state.copyCommandHotkeyEnabled || vkCode != g_state.copyCommandHotkey.vk) {
        return false;
    }
    if (IsWindowVisible(g_state.launcherWindow) == FALSE) {
        return false;
    }
    if (!AreHotkeyModifiersPressed(g_state.copyCommandHotkey.modifiers)) {
        return false;
    }

    // Bit 30 of lParam is set for auto-repeat, so holding the chord down only
    // copies once.
    constexpr LPARAM kPreviousKeyStateBit = 1LL << 30;
    if ((keyData & kPreviousKeyStateBit) != 0) {
        return true;
    }

    if (g_state.hotkey.debugLoggingEnabled) {
        AppendHotkeyDebugLog(L"Copy command hotkey pressed: " + FormatHotkeyConfig(g_state.copyCommandHotkey));
    }
    CopySelectedCommandLine();
    return true;
}

void MoveSelection(int delta) {
    const LRESULT count = SendMessageW(g_state.resultList, LB_GETCOUNT, 0, 0);
    if (count <= 0) {
        return;
    }

    ClearCopyFeedback(false);
    LRESULT selected = SendMessageW(g_state.resultList, LB_GETCURSEL, 0, 0);
    if (selected == LB_ERR) {
        selected = 0;
    }
    selected += delta;
    if (selected < 0) {
        selected = 0;
    }
    if (selected >= count) {
        selected = count - 1;
    }
    SendMessageW(g_state.resultList, LB_SETCURSEL, static_cast<WPARAM>(selected), 0);
    UpdateSelectedItemDescription();
}

LRESULT CALLBACK SearchEditProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_SETFOCUS) {
        SetEnglishImeForWindow(window);
    }
    if (message == WM_KEYDOWN) {
        RecordSearchInputActivity();
        const bool controlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (controlDown && wParam == 'Q') {
            PostQuitMessage(0);
            return 0;
        }
        if (wParam == VK_UP) {
            MoveSelection(-1);
            return 0;
        }
        if (wParam == VK_DOWN) {
            MoveSelection(1);
            return 0;
        }
        // Ctrl+Enter reveals the selected Everything hit instead of opening it.
        // For a launcher item it keeps its old meaning (the item's own launch).
        if (wParam == VK_RETURN && controlDown && g_state.fileSearchConfig.enabled) {
            if (const std::optional<size_t> hitIndex = GetSelectedFileResultIndex()) {
                RevealFileSearchHit(*hitIndex);
                return 0;
            }
        }
        if (wParam == VK_RETURN) {
            if (!LaunchBuiltinQueryCommand(ParseLauncherQuery(GetControlText(g_state.searchEdit)).text)) {
                LaunchSelectedItem();
            }
            return 0;
        }
        if (wParam == VK_ESCAPE) {
            // In find mode Esc first leaves the mode and keeps what was typed after
            // the prefix as a normal query, so a user who meant to search a command
            // is back in the merged list with one keystroke. A second Esc closes.
            const std::wstring boxText = GetControlText(g_state.searchEdit);
            const FindModeQuery findQuery = ParseFindModeQuery(boxText);
            if (findQuery.active) {
                SetWindowTextW(g_state.searchEdit, findQuery.text.c_str());
                SendMessageW(
                    g_state.searchEdit,
                    EM_SETSEL,
                    static_cast<WPARAM>(findQuery.text.size()),
                    static_cast<LPARAM>(findQuery.text.size()));
                KillTimer(g_state.launcherWindow, kSearchDebounceTimerId);
                RequestResultListRebuild();
                return 0;
            }
            HideLauncher();
            return 0;
        }
    }
    return CallWindowProcW(g_state.editProc, window, message, wParam, lParam);
}

void ShowLauncher() {
    HideClipboardHistory();
    LayoutLauncher();
    ClearCopyFeedback(false);
    UpdateSelectedItemDescription();
    // Report a failed alias import before the launcher becomes visible: the
    // notice is modal, and showing it afterwards would leave the launcher
    // hidden by the visibility timer when the box takes the foreground.
    ShowPendingAliasDiagnosticsNotice();
    ShowPendingScoopxNotice();
    ShowWindow(g_state.launcherWindow, SW_SHOW);
    SetForegroundWindow(g_state.launcherWindow);
    SetFocus(g_state.searchEdit);
    SetEnglishImeForWindow(g_state.searchEdit);
    SendMessageW(g_state.searchEdit, EM_SETSEL, 0, -1);
    RecordSearchInputActivity();
    StartVisibilityTimer();
    ArmDeferredRefresh();
    // Everything's index keeps changing while the launcher is closed, so the
    // cached hits from the previous session are not reused: the next rebuild
    // asks again. A previous "not running" failure is also forgotten, so a
    // user who starts Everything in the meantime gets results right away.
    if (g_state.fileSearchConfig.enabled) {
        g_state.fileResultsValid = false;
        g_state.everythingClient.ForgetIpcFailure();
        g_state.fileSearchAutoStarted = false;
        // A new launcher session gets a fresh retry budget for "index loading".
        g_state.fileSearchRetryCount = 0;
    }
}

void PaintLauncherSurface(HDC dc, const RECT& bounds) {
    if (g_state.launcherBackgroundBrush != nullptr) {
        FillRect(dc, &bounds, g_state.launcherBackgroundBrush);
    }

    HPEN borderPen = CreatePen(PS_SOLID, 1, g_state.launcherAppearance.borderColor);
    if (borderPen == nullptr) {
        return;
    }

    const HGDIOBJ oldPen = SelectObject(dc, borderPen);
    const HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
    Rectangle(dc, bounds.left, bounds.top, bounds.right, bounds.bottom);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(borderPen);
}

void UpdateSearchEditMargins() {
    if (g_state.searchEdit == nullptr) {
        return;
    }
    const int horizontalPadding = Scale(12);
    SendMessageW(
        g_state.searchEdit,
        EM_SETMARGINS,
        EC_LEFTMARGIN | EC_RIGHTMARGIN,
        MAKELPARAM(horizontalPadding, horizontalPadding));
}

LRESULT CALLBACK LauncherWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE:
        g_state.searchEdit = CreateWindowExW(0, L"EDIT", nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 0, 0, 0, 0, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_SEARCH)), g_state.instance, nullptr);
        g_state.resultList = CreateWindowExW(0, L"LISTBOX", nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | WS_VSCROLL, 0, 0, 0, 0, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_RESULTS)), g_state.instance, nullptr);
        g_state.descriptionText = CreateWindowExW(0, L"STATIC", nullptr, WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, 0, 0, 0, 0, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_DESCRIPTION)), g_state.instance, nullptr);
        ApplyFont(g_state.searchEdit, g_state.searchFont);
        ApplyFont(g_state.resultList, g_state.resultFont);
        ApplyFont(g_state.descriptionText, g_state.descriptionFont);
        UpdateSearchEditMargins();
        g_state.editProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_state.searchEdit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(SearchEditProc)));
        LayoutLauncher();
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps {};
        HDC dc = BeginPaint(window, &ps);
        RECT clientRect {};
        GetClientRect(window, &clientRect);
        PaintLauncherSurface(dc, clientRect);
        EndPaint(window, &ps);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == IDC_SEARCH && HIWORD(wParam) == EN_CHANGE) {
            RecordSearchInputActivity();
            // The pending rebuild repaints the description; skip an intermediate
            // repaint that would briefly show the previous result's text.
            ClearCopyFeedback(false);
            KillTimer(g_state.launcherWindow, kSearchDebounceTimerId);
            SetTimer(g_state.launcherWindow, kSearchDebounceTimerId, kSearchDebounceDelayMs, nullptr);
            return 0;
        }
        if (LOWORD(wParam) == IDC_RESULTS && HIWORD(wParam) == LBN_DBLCLK) {
            LaunchSelectedItem();
            return 0;
        }
        if (LOWORD(wParam) == IDC_RESULTS && HIWORD(wParam) == LBN_SELCHANGE) {
            ClearCopyFeedback(false);
            UpdateSelectedItemDescription();
            return 0;
        }
        break;
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkMode(dc, TRANSPARENT);
        SetBkColor(dc, g_state.launcherAppearance.searchBackgroundColor);
        SetTextColor(dc, g_state.launcherAppearance.textColor);
        return reinterpret_cast<LRESULT>(g_state.searchBackgroundBrush != nullptr ? g_state.searchBackgroundBrush : static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        HWND control = reinterpret_cast<HWND>(lParam);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, control == g_state.descriptionText ? g_state.launcherAppearance.subtleTextColor : g_state.launcherAppearance.textColor);
        return reinterpret_cast<LRESULT>(g_state.launcherBackgroundBrush != nullptr ? g_state.launcherBackgroundBrush : static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
    }
    case WM_CTLCOLORLISTBOX: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkMode(dc, TRANSPARENT);
        SetBkColor(dc, g_state.launcherAppearance.backgroundColor);
        SetTextColor(dc, g_state.launcherAppearance.textColor);
        return reinterpret_cast<LRESULT>(g_state.launcherBackgroundBrush != nullptr ? g_state.launcherBackgroundBrush : static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
    }

    case WM_TIMER:
        if (wParam == kVisibilityTimerId) {
            const HWND foregroundWindow = GetForegroundWindow();
            if (foregroundWindow != nullptr && !IsLauncherRelatedWindow(foregroundWindow)) {
                HideLauncher();
            }
            return 0;
        }
        if (wParam == kDeferredRefreshTimerId) {
            if (!g_state.deferredRefreshArmed || !IsWindowVisible(g_state.launcherWindow)) {
                CancelDeferredRefresh();
                return 0;
            }
            const ULONGLONG now = GetTickCount64();
            if ((now - g_state.lastSearchInputTick) < kDeferredRefreshIdleDelayMs) {
                return 0;
            }
            CancelDeferredRefresh();
            RequestLauncherDataRefresh(false, false);
            return 0;
        }
        if (wParam == kSearchDebounceTimerId) {
            KillTimer(g_state.launcherWindow, kSearchDebounceTimerId);
            RequestResultListRebuild();
            return 0;
        }
        if (wParam == kCopyFeedbackTimerId) {
            ClearCopyFeedback();
            return 0;
        }
        if (wParam == kFileSearchRetryTimerId) {
            // Polling after FILE_AUTOSTART_EVERYTHING started Everything. The
            // first tries can still answer with IpcUnavailable while the index
            // is loading, so the retry ends when a query actually succeeds.
            if (!IsWindowVisible(g_state.launcherWindow)) {
                KillTimer(g_state.launcherWindow, kFileSearchRetryTimerId);
                return 0;
            }
            if (++g_state.fileSearchRetryCount > kFileSearchAutoStartRetryLimit) {
                KillTimer(g_state.launcherWindow, kFileSearchRetryTimerId);
                if (g_state.fileSearchRetryAfterAutoStart) {
                    g_state.fileSearchStatus = L"File search: Everything did not come up. Start it manually.";
                } else {
                    g_state.fileSearchStatus = L"File search: Everything is still loading its index. Type to retry.";
                }
                g_state.fileSearchRetryAfterAutoStart = false;
                UpdateSelectedItemDescription();
                return 0;
            }
            // Everything may have finished loading: forget the remembered IPC
            // failure and let the normal rebuild retry.
            g_state.everythingClient.ForgetIpcFailure();
            g_state.fileResultsValid = false;
            RequestResultListRebuild();
            return 0;
        }
        break;
    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) {
            HideLauncher();
        }
        break;
    case WM_DPICHANGED:
        UpdateUiFont(HIWORD(wParam));
        ApplyFont(g_state.searchEdit, g_state.searchFont);
        ApplyFont(g_state.resultList, g_state.resultFont);
        ApplyFont(g_state.descriptionText, g_state.descriptionFont);
        UpdateSearchEditMargins();
        LayoutLauncher();
        return 0;
    case WM_CLOSE:
        HideLauncher();
        return 0;
    case kMessageRebuildResults:
        g_state.resultRebuildScheduled = false;
        RebuildResultList();
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

// ---------------------------------------------------------------------------
// Dialog follows the file manager (the old Listary feature).
//
// While a file open / save / folder dialog is in front, switching to an Explorer
// or Total Commander window and back moves the dialog to the folder that file
// manager shows. A foreground WinEvent hook watches the switches; the hook
// callback only posts a message, so the COM calls into Explorer run from the
// host window procedure and never inside the hook.
// ---------------------------------------------------------------------------

// Minimal owning COM pointer for the Explorer queries below.
template <typename T>
class ComRef {
public:
    ComRef() = default;
    ComRef(const ComRef&) = delete;
    ComRef& operator=(const ComRef&) = delete;
    ~ComRef() {
        if (pointer_ != nullptr) {
            pointer_->Release();
        }
    }
    T** put() {
        return &pointer_;
    }
    T* get() const {
        return pointer_;
    }
    T* operator->() const {
        return pointer_;
    }
    explicit operator bool() const {
        return pointer_ != nullptr;
    }

private:
    T* pointer_ = nullptr;
};

std::wstring GetWindowClassNameString(HWND window) {
    if (window == nullptr) {
        return L"";
    }
    wchar_t buffer[256] {};
    const int length = GetClassNameW(window, buffer, static_cast<int>(std::size(buffer)));
    return length > 0 ? std::wstring(buffer, static_cast<size_t>(length)) : std::wstring();
}

// Reads a window's text through a timed send; WM_GETTEXT is marshalled across
// processes by the system.
std::wstring GetRemoteWindowText(HWND window) {
    DWORD_PTR length = 0;
    if (SendMessageTimeoutW(window, WM_GETTEXTLENGTH, 0, 0, SMTO_ABORTIFHUNG, kDialogFollowSendTimeoutMs, &length) == 0 ||
        length == 0 || length > 32767) {
        return L"";
    }
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    DWORD_PTR copied = 0;
    if (SendMessageTimeoutW(
            window,
            WM_GETTEXT,
            static_cast<WPARAM>(text.size()),
            reinterpret_cast<LPARAM>(text.data()),
            SMTO_ABORTIFHUNG,
            kDialogFollowSendTimeoutMs,
            &copied) == 0) {
        return L"";
    }
    text.resize(std::min<size_t>(static_cast<size_t>(copied), static_cast<size_t>(length)));
    return text;
}

bool SetRemoteWindowText(HWND window, const std::wstring& text) {
    DWORD_PTR result = 0;
    return SendMessageTimeoutW(
               window,
               WM_SETTEXT,
               0,
               reinterpret_cast<LPARAM>(text.c_str()),
               SMTO_ABORTIFHUNG,
               kDialogFollowSendTimeoutMs,
               &result) != 0 &&
        result != 0;
}

bool IsFileManagerWindowClass(const std::wstring& className) {
    return className == L"CabinetWClass" || className == L"ExploreWClass" || className == L"TTOTAL_CMD";
}

// Shell surfaces that briefly take the foreground while the user switches
// windows (taskbar, Alt+Tab, Start, desktop). They must not break the
// "dialog -> file manager -> dialog" sequence.
bool IsTransientShellWindowClass(const std::wstring& className) {
    static const wchar_t* const kClasses[] = {
        L"Shell_TrayWnd",
        L"Shell_SecondaryTrayWnd",
        L"MultitaskingViewFrame",
        L"XamlExplorerHostIslandWindow",
        L"TaskSwitcherWnd",
        L"TaskSwitcherOverlayWnd",
        L"ForegroundStaging",
        L"Windows.UI.Core.CoreWindow",
        L"NotifyIconOverflowWindow",
        L"TopLevelWindowForOverflowXamlIsland",
        L"Progman",
        L"WorkerW",
    };
    for (const wchar_t* candidate : kClasses) {
        if (className == candidate) {
            return true;
        }
    }
    return false;
}

// Folder shown by an Explorer window. Windows 11 Explorer keeps several tabs
// under one top-level window; the active tab is the first ShellTabWindowClass
// child, and IShellBrowser::GetWindow() returns that tab window.
std::wstring GetExplorerWindowFolder(HWND explorer) {
    // CLSID_ShellWindows, spelled out so uuid.lib is not required.
    static constexpr CLSID kShellWindowsClass =
        {0x9ba05972, 0xf6a8, 0x11cf, {0xa4, 0x42, 0x00, 0xa0, 0xc9, 0x0a, 0x8f, 0x39}};
    ComRef<IShellWindows> shellWindows;
    if (FAILED(CoCreateInstance(kShellWindowsClass, nullptr, CLSCTX_ALL, IID_PPV_ARGS(shellWindows.put()))) ||
        !shellWindows) {
        return L"";
    }

    // SID_STopLevelBrowser, spelled out so no extra GUID library is needed.
    static constexpr GUID kTopLevelBrowserService =
        {0x4c96be40, 0x915c, 0x11cf, {0x99, 0xd3, 0x00, 0xaa, 0x00, 0x4a, 0xe8, 0x37}};

    const HWND activeTab = FindWindowExW(explorer, nullptr, L"ShellTabWindowClass", nullptr);
    long count = 0;
    if (FAILED(shellWindows->get_Count(&count))) {
        return L"";
    }

    std::wstring fallback;
    for (long i = 0; i < count; ++i) {
        VARIANT index {};
        index.vt = VT_I4;
        index.lVal = i;
        ComRef<IDispatch> dispatch;
        if (shellWindows->Item(index, dispatch.put()) != S_OK || !dispatch) {
            continue;
        }
        ComRef<IWebBrowserApp> browserApp;
        if (FAILED(dispatch->QueryInterface(IID_PPV_ARGS(browserApp.put())))) {
            continue;
        }
        SHANDLE_PTR handle = 0;
        if (FAILED(browserApp->get_HWND(&handle)) || reinterpret_cast<HWND>(handle) != explorer) {
            continue;
        }
        ComRef<IServiceProvider> serviceProvider;
        ComRef<IShellBrowser> shellBrowser;
        if (FAILED(browserApp->QueryInterface(IID_PPV_ARGS(serviceProvider.put()))) ||
            FAILED(serviceProvider->QueryService(kTopLevelBrowserService, IID_PPV_ARGS(shellBrowser.put())))) {
            continue;
        }
        HWND tab = nullptr;
        shellBrowser->GetWindow(&tab);
        ComRef<IShellView> shellView;
        ComRef<IFolderView> folderView;
        ComRef<IPersistFolder2> persistFolder;
        if (FAILED(shellBrowser->QueryActiveShellView(shellView.put())) || !shellView ||
            FAILED(shellView->QueryInterface(IID_PPV_ARGS(folderView.put()))) ||
            FAILED(folderView->GetFolder(IID_PPV_ARGS(persistFolder.put())))) {
            continue;
        }
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (FAILED(persistFolder->GetCurFolder(&pidl)) || pidl == nullptr) {
            continue;
        }
        // Virtual folders (This PC, Home, Control Panel) have no file system
        // path and fail here, which leaves the dialog alone.
        std::wstring path(32768, L'\0');
        const bool resolved =
            SHGetPathFromIDListEx(pidl, path.data(), static_cast<DWORD>(path.size()), GPFIDL_DEFAULT) != FALSE;
        CoTaskMemFree(pidl);
        if (!resolved) {
            continue;
        }
        path.resize(wcslen(path.c_str()));
        if (activeTab == nullptr || tab == activeTab) {
            return path;
        }
        if (fallback.empty()) {
            fallback = path;
        }
    }
    return fallback;
}

// Folder of Total Commander's active panel, read through its documented
// WM_USER+50 "get window handle" message: 1000 returns the active side
// (1 = left, 2 = right), 9 / 10 return the left / right path label, whose text
// looks like "c:\Windows\*.*".
std::wstring GetTotalCommanderFolder(HWND commander) {
    constexpr UINT kGetHandleMessage = WM_USER + 50;
    const auto query = [commander](WPARAM what) -> DWORD_PTR {
        DWORD_PTR result = 0;
        if (SendMessageTimeoutW(
                commander, kGetHandleMessage, what, 0, SMTO_ABORTIFHUNG, kDialogFollowSendTimeoutMs, &result) == 0) {
            return 0;
        }
        return result;
    };

    DWORD_PTR activeSide = query(1000);
    if (activeSide != 1 && activeSide != 2) {
        // Older builds: compare the active list (3) with the left list (1).
        const DWORD_PTR activeList = query(3);
        if (activeList == 0) {
            return L"";
        }
        activeSide = activeList == query(1) ? 1 : 2;
    }
    const HWND pathLabel = reinterpret_cast<HWND>(query(activeSide == 1 ? 9 : 10));
    if (pathLabel == nullptr) {
        return L"";
    }
    std::wstring text = Trim(GetRemoteWindowText(pathLabel));
    const size_t slash = text.find_last_of(L"\\/");
    if (slash != std::wstring::npos && text.find_first_of(L"*?", slash) != std::wstring::npos) {
        text.erase(slash + 1);
    }
    return text;
}

// Folder the file manager shows, or empty when it is not a real directory
// (archives, FTP, virtual folders).
std::wstring GetFileManagerFolder(HWND fileManager) {
    const std::wstring className = GetWindowClassNameString(fileManager);
    std::wstring folder;
    if (className == L"TTOTAL_CMD") {
        folder = GetTotalCommanderFolder(fileManager);
    } else {
        folder = GetExplorerWindowFolder(fileManager);
    }
    if (folder.empty()) {
        return L"";
    }
    const DWORD attributes = GetFileAttributesW(folder.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        AppendHotkeyDebugLog(L"Dialog follow: not a directory, ignored: " + folder);
        return L"";
    }
    return folder;
}

// Standard common-dialog control IDs (dlgs.h): cmb13 is the file name combo
// box, and edt1 is the plain file name edit some dialogs use instead.
constexpr int kFileDialogFileNameComboId = 0x047c;
constexpr int kFileDialogFileNameEditId = 0x0480;

struct FileDialogControls {
    HWND dialog = nullptr;
    HWND fileNameCombo = nullptr;
    HWND fileNameEdit = nullptr;
    // Fallbacks when the standard IDs are missing: an Edit inside a ComboBox,
    // then any other visible Edit outside the address/search area.
    HWND comboEdit = nullptr;
    HWND otherEdit = nullptr;
    bool hasShellView = false;
};

// True for controls in the address bar or search box, which also contain Edit
// and ComboBox windows but are not the file name box.
bool IsInFileDialogAddressArea(HWND control, HWND dialog) {
    for (HWND current = GetParent(control); current != nullptr && current != dialog; current = GetParent(current)) {
        const std::wstring className = GetWindowClassNameString(current);
        if (className == L"ReBarWindow32" || className == L"Address Band Root" ||
            className == L"Breadcrumb Parent" || className == L"UniversalSearchBand" ||
            className == L"SearchEditBoxWrapperClass") {
            return true;
        }
    }
    return false;
}

BOOL CALLBACK CollectFileDialogControl(HWND control, LPARAM lParam) {
    auto* controls = reinterpret_cast<FileDialogControls*>(lParam);
    const std::wstring className = GetWindowClassNameString(control);
    if (className == L"SHELLDLL_DefView") {
        controls->hasShellView = true;
        return TRUE;
    }
    if (IsWindowVisible(control) == FALSE || IsInFileDialogAddressArea(control, controls->dialog)) {
        return TRUE;
    }
    const int id = GetDlgCtrlID(control);
    if (className == L"ComboBox" || className == L"ComboBoxEx32") {
        if (id == kFileDialogFileNameComboId && controls->fileNameCombo == nullptr) {
            controls->fileNameCombo = control;
        }
    } else if (className == L"Edit") {
        if (id == kFileDialogFileNameEditId && controls->fileNameEdit == nullptr) {
            controls->fileNameEdit = control;
            return TRUE;
        }
        const std::wstring parentClass = GetWindowClassNameString(GetParent(control));
        if (controls->comboEdit == nullptr && (parentClass == L"ComboBox" || parentClass == L"ComboBoxEx32")) {
            controls->comboEdit = control;
        } else if (controls->otherEdit == nullptr) {
            controls->otherEdit = control;
        }
    }
    return TRUE;
}

FileDialogControls CollectFileDialogControls(HWND dialog) {
    FileDialogControls controls {};
    controls.dialog = dialog;
    EnumChildWindows(dialog, CollectFileDialogControl, reinterpret_cast<LPARAM>(&controls));
    return controls;
}

// The edit control that holds the file (or folder) name.
HWND GetFileDialogNameEdit(const FileDialogControls& controls) {
    if (controls.fileNameCombo != nullptr) {
        if (const HWND inner = FindWindowExW(controls.fileNameCombo, nullptr, L"Edit", nullptr)) {
            return inner;
        }
    }
    if (controls.fileNameEdit != nullptr) {
        return controls.fileNameEdit;
    }
    return controls.comboEdit != nullptr ? controls.comboEdit : controls.otherEdit;
}

bool IsFileDialog(const FileDialogControls& controls) {
    return controls.hasShellView && GetFileDialogNameEdit(controls) != nullptr;
}

// Moves an open/save/folder dialog to `folder`.
//
// In modern IFileDialog (Vista+), the file-type filter is a DirectUI control
// rather than a Win32 ComboBox with id cmb1, so there is no reliable Win32
// distinction between open/save dialogs and folder pickers — and for both,
// modern dialogs expose a breadcrumb address bar whose hidden Edit navigates
// the shell view directly without touching the file name box or pressing OK.
//
// Strategy:
//  1. Prefer the dialog's own address bar (inside "Breadcrumb Parent" /
//     "Address Band Root"): click/activate its toolbar (or send Alt+D) so its
//     Edit becomes available, write `folder`, and send Return to that Edit.
//     This navigates open, save, AND folder-picker dialogs without losing the
//     typed file name and without accidentally closing a folder picker.
//  2. Fall back to the classic common-dialog method (file name box + OK button)
//     for legacy GetOpenFileName/GetSaveFileName dialogs that have no address
//     bar. For those, Notify the parent with EN_CHANGE / CBN_EDITCHANGE and
//     press the OK button (WM_COMMAND + BM_CLICK / Return) so the dialog commits
//     the navigation instead of leaving the path sitting in the edit box.
struct AddressBarControls {
    HWND breadcrumbParent = nullptr;
    HWND addressToolbar = nullptr;
    HWND addressEdit = nullptr;
    HWND addressCombo = nullptr;
};

BOOL CALLBACK CollectAddressBarControl(HWND control, LPARAM lParam) {
    auto* bar = reinterpret_cast<AddressBarControls*>(lParam);
    const std::wstring className = GetWindowClassNameString(control);
    if (className == L"Breadcrumb Parent" && bar->breadcrumbParent == nullptr) {
        bar->breadcrumbParent = control;
    } else if (className == L"ToolbarWindow32" && bar->addressToolbar == nullptr) {
        if (GetWindowClassNameString(GetParent(control)) == L"Breadcrumb Parent") {
            bar->addressToolbar = control;
        }
    } else if (className == L"ComboBox" && bar->addressCombo == nullptr) {
        for (HWND p = GetParent(control); p != nullptr; p = GetParent(p)) {
            const std::wstring parentClass = GetWindowClassNameString(p);
            if (parentClass == L"Address Band Root") {
                bar->addressCombo = control;
                break;
            }
            if (parentClass == L"#32770") {
                break;
            }
        }
    } else if (className == L"Edit" && bar->addressEdit == nullptr) {
        for (HWND p = GetParent(control); p != nullptr; p = GetParent(p)) {
            const std::wstring parentClass = GetWindowClassNameString(p);
            if (parentClass == L"Address Band Root") {
                bar->addressEdit = control;
                break;
            }
            if (parentClass == L"#32770") {
                break;
            }
        }
    }
    return TRUE;
}

AddressBarControls FindFileDialogAddressBar(HWND dialog) {
    AddressBarControls bar {};
    EnumChildWindows(dialog, CollectAddressBarControl, reinterpret_cast<LPARAM>(&bar));
    return bar;
}

void SendReturnKeyToWindow(HWND target) {
    DWORD_PTR ignored = 0;
    const LPARAM downLParam = 1 | (MapVirtualKeyW(VK_RETURN, MAPVK_VK_TO_VSC) << 16);
    const LPARAM upLParam = downLParam | (1 << 30) | (1 << 31);
    SendMessageTimeoutW(target, WM_KEYDOWN, VK_RETURN, downLParam, SMTO_ABORTIFHUNG, kDialogFollowSendTimeoutMs, &ignored);
    SendMessageTimeoutW(target, WM_CHAR, VK_RETURN, downLParam, SMTO_ABORTIFHUNG, kDialogFollowSendTimeoutMs, &ignored);
    SendMessageTimeoutW(target, WM_KEYUP, VK_RETURN, upLParam, SMTO_ABORTIFHUNG, kDialogFollowSendTimeoutMs, &ignored);
}

void SendAltDToForegroundDialog() {
    INPUT inputs[4] {};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_MENU;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = 'D';
    inputs[2].type = INPUT_KEYBOARD;
    inputs[2].ki.wVk = 'D';
    inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
    inputs[3].type = INPUT_KEYBOARD;
    inputs[3].ki.wVk = VK_MENU;
    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
    for (INPUT& input : inputs) {
        input.ki.dwExtraInfo = kInjectedHotkeyExtraInfo;
    }
    SendInput(static_cast<UINT>(std::size(inputs)), inputs, sizeof(INPUT));
}

void SendReturnToForegroundWindow() {
    INPUT inputs[2] {};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_RETURN;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = VK_RETURN;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    for (INPUT& input : inputs) {
        input.ki.dwExtraInfo = kInjectedHotkeyExtraInfo;
    }
    SendInput(static_cast<UINT>(std::size(inputs)), inputs, sizeof(INPUT));
}

bool TryNavigateViaAddressBar(HWND dialog, const std::wstring& folder) {
    AddressBarControls bar = FindFileDialogAddressBar(dialog);
    if (bar.breadcrumbParent == nullptr && bar.addressEdit == nullptr) {
        return false;
    }

    // Activate the address bar edit mode by clicking the empty right side of
    // the breadcrumb toolbar (the same gesture a user does to type a path).
    // That puts the address bar into edit mode synchronously inside the dialog
    // without synthesizing global hotkeys.
    if (bar.addressToolbar != nullptr) {
        RECT rect {};
        if (GetClientRect(bar.addressToolbar, &rect) != FALSE && rect.right > 4 && rect.bottom > 2) {
            const LPARAM point = MAKELPARAM(rect.right - 2, rect.bottom / 2);
            DWORD_PTR ignored = 0;
            SendMessageTimeoutW(
                bar.addressToolbar, WM_LBUTTONDOWN, MK_LBUTTON, point, SMTO_ABORTIFHUNG, kDialogFollowSendTimeoutMs, &ignored);
            SendMessageTimeoutW(
                bar.addressToolbar, WM_LBUTTONUP, 0, point, SMTO_ABORTIFHUNG, kDialogFollowSendTimeoutMs, &ignored);
        }
    }

    // Re-scan in case the Edit was created lazily when edit mode opened.
    bar = FindFileDialogAddressBar(dialog);
    if (bar.addressEdit == nullptr || IsWindowVisible(bar.addressEdit) == FALSE) {
        // Fallback: Alt+D focuses and reveals the address bar edit in all
        // Vista+ IFileDialog builds, even when the toolbar click did not hit
        // empty space (e.g. a very long breadcrumb path).
        if (GetForegroundWindow() == dialog) {
            SendAltDToForegroundDialog();
            for (int attempt = 0; attempt < 10; ++attempt) {
                Sleep(20);
                bar = FindFileDialogAddressBar(dialog);
                if (bar.addressEdit != nullptr && IsWindowVisible(bar.addressEdit) != FALSE) {
                    break;
                }
            }
        }
    }
    if (bar.addressEdit == nullptr || IsWindowVisible(bar.addressEdit) == FALSE) {
        return false;
    }

    if (!SetRemoteWindowText(bar.addressEdit, folder)) {
        AppendHotkeyDebugLog(
            L"Dialog follow: cannot write to address bar edit, error " + std::to_wstring(GetLastError()) + L".");
        return false;
    }
    if (GetRemoteWindowText(bar.addressEdit) != folder) {
        AppendHotkeyDebugLog(L"Dialog follow: address bar edit did not take the path.");
        return false;
    }

    // Notify parent ComboBox/toolbar that the edit text changed, then press
    // Enter on the address bar edit to trigger navigation.
    if (const HWND editParent = GetParent(bar.addressEdit)) {
        DWORD_PTR ignored = 0;
        SendMessageTimeoutW(
            editParent,
            WM_COMMAND,
            MAKEWPARAM(GetDlgCtrlID(bar.addressEdit), EN_CHANGE),
            reinterpret_cast<LPARAM>(bar.addressEdit),
            SMTO_ABORTIFHUNG,
            kDialogFollowSendTimeoutMs,
            &ignored);
    }
    SendReturnKeyToWindow(bar.addressEdit);
    // If the address bar edit is still visible (meaning the synthetic WM_KEYDOWN
    // did not satisfy a translator/dialog loop that expects real input), send a
    // real Return keystroke while the address edit holds focus.
    Sleep(20);
    if (IsWindow(bar.addressEdit) != FALSE && IsWindowVisible(bar.addressEdit) != FALSE &&
        GetForegroundWindow() == dialog) {
        SendReturnToForegroundWindow();
    }
    AppendHotkeyDebugLog(L"Dialog follow: navigated via address bar to " + folder);
    return true;
}

bool NavigateFileDialogToFolder(HWND dialog, const FileDialogControls& controls, const std::wstring& folder) {
    // 1. Modern IFileDialog (open, save, and folder picker): navigate via the
    //    breadcrumb address bar so the view jumps immediately, the typed file
    //    name is untouched, and folder pickers do not auto-close.
    if (TryNavigateViaAddressBar(dialog, folder)) {
        return true;
    }

    // 2. Fallback for legacy GetOpenFileName / GetSaveFileName dialogs that
    //    have no breadcrumb address bar: write the path into the file name
    //    edit box and trigger navigation via the OK button.
    const HWND edit = GetFileDialogNameEdit(controls);
    const HWND okButton = GetDlgItem(dialog, IDOK);
    if (edit == nullptr) {
        AppendHotkeyDebugLog(L"Dialog follow: no file name box found.");
        return false;
    }

    const std::wstring original = GetRemoteWindowText(edit);
    if (!SetRemoteWindowText(edit, folder)) {
        // Typically an elevated dialog while DoRun runs unelevated (UIPI).
        AppendHotkeyDebugLog(
            L"Dialog follow: cannot write to the dialog, error " + std::to_wstring(GetLastError()) + L".");
        return false;
    }
    if (GetRemoteWindowText(edit) != folder) {
        AppendHotkeyDebugLog(L"Dialog follow: the file name box did not take the path; not navigating.");
        SetRemoteWindowText(edit, original);
        return false;
    }

    // Notify the edit's parent (ComboBox / dialog) that the text changed, then
    // click OK so the dialog commits the directory change.
    const HWND editParent = GetParent(edit);
    DWORD_PTR ignored = 0;
    if (editParent != nullptr) {
        const int editId = GetDlgCtrlID(edit);
        SendMessageTimeoutW(
            editParent,
            WM_COMMAND,
            MAKEWPARAM(editId, EN_CHANGE),
            reinterpret_cast<LPARAM>(edit),
            SMTO_ABORTIFHUNG,
            kDialogFollowSendTimeoutMs,
            &ignored);
    }
    if (okButton != nullptr) {
        SendMessageTimeoutW(
            dialog,
            WM_COMMAND,
            MAKEWPARAM(IDOK, BN_CLICKED),
            reinterpret_cast<LPARAM>(okButton),
            SMTO_ABORTIFHUNG,
            kDialogFollowSendTimeoutMs,
            &ignored);
    } else {
        SendReturnKeyToWindow(edit);
    }
    AppendHotkeyDebugLog(L"Dialog follow: navigated via file name box to " + folder);

    // Put the user's file name back (a Save dialog would otherwise lose it).
    if (!original.empty() && original != folder) {
        g_state.dialogFollowRestoreEdit = edit;
        g_state.dialogFollowRestoreText = original;
        SetTimer(g_state.hostWindow, kDialogFollowRestoreTimerId, kDialogFollowRestoreDelayMs, nullptr);
    }
    return true;
}

void RestoreFileDialogText() {
    const HWND edit = g_state.dialogFollowRestoreEdit;
    const std::wstring text = std::move(g_state.dialogFollowRestoreText);
    g_state.dialogFollowRestoreEdit = nullptr;
    g_state.dialogFollowRestoreText.clear();
    if (edit != nullptr && IsWindow(edit) != FALSE) {
        SetRemoteWindowText(edit, text);
    }
}

void HandleForegroundChangeForDialogFollow(HWND window) {
    if (!g_state.dialogFollowEnabled || window == nullptr || IsWindow(window) == FALSE) {
        return;
    }
    HWND root = GetAncestor(window, GA_ROOT);
    if (root == nullptr) {
        root = window;
    }
    const std::wstring className = GetWindowClassNameString(root);
    if (IsFileManagerWindowClass(className)) {
        // Only a switch that starts from a file dialog counts.
        if (g_state.dialogFollowSourceDialog != nullptr) {
            g_state.dialogFollowFileManager = root;
        }
        return;
    }
    if (IsTransientShellWindowClass(className)) {
        return;
    }

    // Any other window ends the sequence. A file dialog also starts a new one.
    const HWND fileManager = g_state.dialogFollowFileManager;
    const HWND sourceDialog = g_state.dialogFollowSourceDialog;
    g_state.dialogFollowFileManager = nullptr;
    g_state.dialogFollowSourceDialog = nullptr;
    if (className != L"#32770") {
        return;
    }
    const FileDialogControls controls = CollectFileDialogControls(root);
    if (!IsFileDialog(controls)) {
        return;
    }
    g_state.dialogFollowSourceDialog = root;
    if (fileManager == nullptr || sourceDialog != root || IsWindow(fileManager) == FALSE) {
        return;
    }
    const std::wstring folder = GetFileManagerFolder(fileManager);
    if (folder.empty()) {
        AppendHotkeyDebugLog(L"Dialog follow: no file system folder in the file manager.");
        return;
    }
    NavigateFileDialogToFolder(root, controls, folder);
}

void CALLBACK DialogFollowWinEventProc(
    HWINEVENTHOOK,
    DWORD event,
    HWND window,
    LONG objectId,
    LONG childId,
    DWORD,
    DWORD) {
    if (event != EVENT_SYSTEM_FOREGROUND || window == nullptr || objectId != OBJID_WINDOW ||
        childId != CHILDID_SELF || g_state.hostWindow == nullptr) {
        return;
    }
    PostMessageW(g_state.hostWindow, kMessageForegroundChanged, reinterpret_cast<WPARAM>(window), 0);
}

void UninstallDialogFollowHook() {
    if (g_state.dialogFollowHook != nullptr) {
        UnhookWinEvent(g_state.dialogFollowHook);
        g_state.dialogFollowHook = nullptr;
    }
    g_state.dialogFollowFileManager = nullptr;
    g_state.dialogFollowSourceDialog = nullptr;
}

void ConfigureDialogFollowHook() {
    UninstallDialogFollowHook();
    if (!g_state.dialogFollowEnabled) {
        return;
    }
    // Out-of-context: the callback runs on this thread's message loop, nothing
    // is injected into other processes.
    g_state.dialogFollowHook = SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND,
        EVENT_SYSTEM_FOREGROUND,
        nullptr,
        DialogFollowWinEventProc,
        0,
        0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (g_state.dialogFollowHook == nullptr) {
        AppendHotkeyDebugLog(
            L"Dialog follow: SetWinEventHook failed, error " + std::to_wstring(GetLastError()) + L".");
    }
}

LRESULT CALLBACK HostWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_HOTKEY) {
        if (wParam == ID_HOTKEY_LAUNCH) {
            AppendHotkeyDebugLog(L"Received WM_HOTKEY for launcher.");
            ShowLauncher();
            return 0;
        }
        if (wParam == ID_HOTKEY_CLIPBOARD) {
            AppendHotkeyDebugLog(L"Received WM_HOTKEY for clipboard history.");
            HandleClipboardHotkeyPress(false);
            return 0;
        }
        if (wParam == ID_HOTKEY_CLIPBOARD_UP) {
            AppendHotkeyDebugLog(L"Received WM_HOTKEY for clipboard history (Shift).");
            HandleClipboardHotkeyPress(true);
            return 0;
        }
        for (const ManagedHotkey& hotkey : g_state.managedHotkeys) {
            if (wParam == hotkey.id) {
                AppendHotkeyDebugLog(L"Received WM_HOTKEY for managed hotkey: " + hotkey.spec);
                LaunchConfiguredItem(hotkey.item, true);
                return 0;
            }
        }
    }
    if (message == WM_TIMER && wParam == kKeepAliveTimerId) {
        RunKeepAliveRelaunch();
        // The sweep timer only runs while a relaunch is pending; disarming it
        // while idle keeps DoRun from waking up twice a second for nothing.
        bool anyPending = false;
        for (const KeepAliveEntry& entry : g_state.keepAliveEntries) {
            if (entry.relaunchDueTick != 0) {
                anyPending = true;
                break;
            }
        }
        if (!anyPending) {
            KillTimer(g_state.hostWindow, kKeepAliveTimerId);
            g_state.keepAliveTimerArmed = false;
        }
        return 0;
    }
    if (message == WM_TIMER && wParam == kCronTimerId) {
        RunCronTasks();
        return 0;
    }
    if (message == WM_TIMER && wParam == kAtTimerId) {
        RunAtTasks();
        return 0;
    }
    if (message == WM_TIMER && wParam == kClipboardPollTimerId) {
        PollClipboardForChanges();
        return 0;
    }
    if (message == WM_TIMER && wParam == kConfigWatchTimerId) {
        if (ShouldDeferRefreshForActiveTyping()) {
            return 0;
        }
        if (DidMonitoredConfigFilesChange()) {
            ReloadAllConfiguration(false);
        }
        return 0;
    }
    if (message == WM_TIMER && wParam == kConfigAutoReloadTimerId) {
        if (ShouldDeferRefreshForActiveTyping()) {
            // Retry shortly so a long interval cannot postpone the reload for
            // a whole period just because the user was typing.
            SetTimer(
                g_state.hostWindow,
                kConfigAutoReloadTimerId,
                kConfigAutoReloadRetryIntervalMs,
                nullptr);
            return 0;
        }
        // ReloadAllConfiguration reloads CONFIG_AUTO_RELOAD_SECONDS and re-arms
        // this timer with the (possibly changed) interval.
        ReloadAllConfiguration(false);
        return 0;
    }
    if (message == kMessageSingletonShowLauncher) {
        ShowLauncher();
        return 0;
    }
    if (message == kMessageSingletonReload) {
        ReloadAllConfiguration(false);
        return 0;
    }
    if (message == kMessageSingletonRunGroup) {
        wchar_t groupName[256] {};
        if (lParam != 0 && GlobalGetAtomNameW(static_cast<ATOM>(lParam), groupName, static_cast<UINT>(std::size(groupName))) > 0) {
            RunNamedGroup(groupName);
        }
        if (lParam != 0) {
            GlobalDeleteAtom(static_cast<ATOM>(lParam));
        }
        return 0;
    }
    if (message == kMessageKeepAliveExit) {
        HandleKeepAliveExit(reinterpret_cast<KeepAliveExitReport*>(lParam));
        return 0;
    }
    if (message == kMessageForegroundChanged) {
        HandleForegroundChangeForDialogFollow(reinterpret_cast<HWND>(wParam));
        return 0;
    }
    if (message == WM_TIMER && wParam == kDialogFollowRestoreTimerId) {
        KillTimer(window, kDialogFollowRestoreTimerId);
        RestoreFileDialogText();
        return 0;
    }
    if (message == kMessageClipboardEditDone) {
        // Restore the paste target recorded when the edit started, so a later
        // Enter still pastes into the window the popup was opened from.
        if (g_state.clipboardEditorWasOpen) {
            g_state.clipboardEditorWasOpen = false;
            // The editor window was foreground while it ran, so the paste target
            // has to be restored from before the edit.
            g_state.clipboardReturnWindow = g_state.clipboardEditReturnWindow;
            g_state.clipboardEditReturnWindow = nullptr;
            // Reopen the popup on the edited entry so it can still be pasted.
            g_state.clipboardCycleActive = false;
            g_state.clipboardCycleKeyHeld = false;
            g_state.clipboardCycleStartTick = 0;
            g_state.clipboardCycleMovedSelection = false;
            g_state.clipboardCyclePasteRequest = 0;
            ShowWindow(g_state.clipboardWindow, SW_SHOW);
            ForceForegroundWindow(g_state.clipboardWindow);
            SetFocus(g_state.clipboardList);
            LayoutClipboardWindow();
        }
        // The editor closed. Replace the entry's content with what was saved.
        std::unique_ptr<ClipboardEditJob> job(reinterpret_cast<ClipboardEditJob*>(lParam));
        if (!job) {
            return 0;
        }

        const std::wstring saved = LoadUtf8TextFile(job->path);
        std::error_code removeError;
        std::filesystem::remove(job->path, removeError);

        // Locate the entry by content: new clipboard entries may have been
        // inserted while the editor was open, so the old index is unreliable.
        const auto found = std::find_if(
            g_state.clipboardEntries.begin(),
            g_state.clipboardEntries.end(),
            [&job](const ClipboardEntry& candidate) { return ClipboardEntriesMatch(candidate, job->snapshot); });
        if (found == g_state.clipboardEntries.end()) {
            AppendHotkeyDebugLog(L"Ctrl+E result dropped: the entry was removed while editing.");
            return 0;
        }
        const size_t targetIndex = static_cast<size_t>(std::distance(g_state.clipboardEntries.begin(), found));

        ClipboardEntry& target = g_state.clipboardEntries[targetIndex];
        if (saved == BuildClipboardEditableText(target)) {
            AppendHotkeyDebugLog(L"Ctrl+E: editor closed without changes.");
            return 0;
        }

        if (saved.empty()) {
            AppendHotkeyDebugLog(L"Ctrl+E: saved file is empty; keeping the entry unchanged.");
            ShowCopyFeedback(L"Empty file after editing; entry left unchanged.");
            return 0;
        }

        if (target.kind == ClipboardEntryKind::Files) {
            // One path per line.
            std::vector<std::wstring> paths;
            size_t start = 0;
            while (start <= saved.size()) {
                size_t end = saved.find(L'\n', start);
                if (end == std::wstring::npos) {
                    end = saved.size();
                }
                std::wstring line = Trim(saved.substr(start, end - start));
                if (!line.empty()) {
                    paths.push_back(std::move(line));
                }
                start = end + 1;
            }
            if (paths.empty()) {
                ShowCopyFeedback(L"No paths left after editing; entry left unchanged.");
                return 0;
            }
            target.files = std::move(paths);
            target.text.clear();
            AppendHotkeyDebugLog(L"Ctrl+E: file entry now holds " + std::to_wstring(target.files.size()) + L" path(s).");
        } else {
            target.text = saved;
            if (target.text.size() > kClipboardMaxEntryLength) {
                target.text.resize(kClipboardMaxEntryLength);
            }
            AppendHotkeyDebugLog(L"Ctrl+E: entry text replaced by the edited file.");
        }

        SaveClipboardEntriesToFile(false);
        ReloadClipboardHistory();
        // Keep the selection on the entry that was just edited.
        const std::optional<size_t> row = ClipboardEntryIndexToRow(targetIndex);
        if (row && g_state.clipboardList != nullptr && IsWindowVisible(g_state.clipboardWindow) != FALSE) {
            SendMessageW(g_state.clipboardList, LB_SETCURSEL, static_cast<WPARAM>(*row), 0);
            SendMessageW(g_state.clipboardList, LB_SETTOPINDEX, static_cast<WPARAM>(*row), 0);
            UpdateClipboardPreview();
        }
        ShowCopyFeedback(L"Entry updated from the editor.");
        return 0;
    }
    if (message == kMessageRefreshLauncherData) {
        if (ShouldDeferRefreshForActiveTyping()) {
            g_state.refreshScheduled = false;
            ArmDeferredRefresh();
            return 0;
        }
        const bool refreshItems = g_state.pendingItemsRefresh;
        const bool refreshHistory = g_state.pendingHistoryRefresh;
        g_state.pendingItemsRefresh = false;
        g_state.pendingHistoryRefresh = false;
        g_state.refreshScheduled = false;
        RefreshLauncherDataIfNeeded(refreshItems, refreshHistory);
        return 0;
    }
    if (message == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

ATOM RegisterWindowClass(const wchar_t* name, WNDPROC proc, HBRUSH brush) {
    WNDCLASSEXW wc {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = g_state.instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hbrBackground = brush;
    wc.lpszClassName = name;
    wc.hIconSm = wc.hIcon;
    return RegisterClassExW(&wc);
}

bool InitializeWindows() {
    if (RegisterWindowClass(kHostClassName, HostWindowProc, reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1)) == 0) {
        return false;
    }
    if (RegisterWindowClass(kLauncherClassName, LauncherWindowProc, reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1)) == 0) {
        return false;
    }
    if (RegisterWindowClass(kClipboardClassName, ClipboardWindowProc, reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1)) == 0) {
        return false;
    }

    g_state.hostWindow = CreateWindowExW(
        WS_EX_TOOLWINDOW,
        kHostClassName,
        kSingletonHostWindowTitle,
        WS_POPUP,
        0,
        0,
        0,
        0,
        nullptr,
        nullptr,
        g_state.instance,
        nullptr);
    if (g_state.hostWindow == nullptr) {
        return false;
    }

    g_state.launcherWindow = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kLauncherClassName,
        L"DoRun",
        WS_POPUP,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        nullptr,
        nullptr,
        g_state.instance,
        nullptr);

    g_state.clipboardWindow = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kClipboardClassName,
        L"DoRun Clipboard",
        WS_POPUP,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        nullptr,
        nullptr,
        g_state.instance,
        nullptr);

    ApplyLauncherAppearance();
    // The launcher is the primary UI; a missing clipboard window only disables
    // the clipboard history feature.
    return g_state.launcherWindow != nullptr;
}

void InitializeDpi() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    UpdateUiFont(static_cast<int>(GetDpiForSystem()));
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    g_state.instance = instance;
    g_state.startupMode = false;
    const bool runMode = ParseRunArgument();
    g_state.startupMode = runMode;
    if (runMode && IsReservedGroupName(g_state.groupRunName)) {
        MessageBoxW(nullptr, (L"Reserved group name: " + g_state.groupRunName).c_str(), L"DoRun", MB_OK | MB_ICONERROR);
        return 1;
    }
    if (NotifyExistingInstanceAndExit()) {
        return 0;
    }

    const HRESULT comInitResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool comInitialized = SUCCEEDED(comInitResult);

    INITCOMMONCONTROLSEX commonControls {};
    commonControls.dwSize = sizeof(commonControls);
    commonControls.dwICC = ICC_WIN95_CLASSES;
    InitCommonControlsEx(&commonControls);

    LoadHotkeyConfig();
    LoadHistoryConfig();
    LoadLauncherAppearanceConfig();
    InitializeDpi();
    LoadCommandVariables();
    LoadCommandItems(false);
    LoadCronTasks();
    // One-off /at tasks are not config: they persist in their own queue file and
    // are loaded once, not on every config reload.
    LoadAtQueue();
    LoadManagedHotkeys();
    LoadCopyCommandHotkeyConfig();
    LoadClipboardConfig();
    // ReloadAllConfiguration parses this, but the cold-start path did not, so
    // FILE_SEARCH_ENABLED stayed false until the first reload: /find was missing
    // from the builtin list (LoadBuiltinCommandItems skips it while disabled) and
    // "/find <text>" became a plain slash query, which skips file search
    // entirely - the launcher matched nothing and Enter did nothing. Parse it
    // here, before the first RequestLauncherDataRefresh builds the item list.
    LoadFileSearchConfig();
    LoadConfigReloadConfig();
    LoadDialogFollowConfig();
    RefreshMonitoredConfigFiles();

    if (!InitializeWindows()) {
        if (comInitialized) {
            CoUninitialize();
        }
        return 1;
    }

    if (g_state.reloadMode) {
        ReloadAllConfiguration(false);
        PostMessageW(g_state.hostWindow, WM_CLOSE, 0, 0);
    } else {
        g_state.hotkeyRegistrationFailures.clear();
        RegisterLauncherHotkey();
        RegisterClipboardHotkey();
        RegisterManagedHotkeys();
        ConfigureKeyboardHook();
        ConfigureDialogFollowHook();
        ApplyFileSearchConfig();
        ShowHotkeyRegistrationFailures();
        // Cold start parses Command.conf directly instead of going through
        // ReloadAllConfiguration, so the keep_alive problems need reporting here.
        ReportKeepAliveProblems(g_state.reportedKeepAliveProblems);
        if (g_state.clipboardConfig.enabled) {
            LoadClipboardEntriesFromFile();
            StartClipboardPolling();
        }
        if (g_state.startupMode) {
            RunNamedGroup(g_state.groupRunName);
        }
        RunCronTasks();
        StartCronTimer();
        // A queue loaded from at-tasks.txt may already hold a due task; the first
        // tick one second from now runs it (the entry is simply overdue).
        StartAtTimer();
        StartConfigWatchTimer();
        StartConfigAutoReloadTimer();
        RequestLauncherDataRefresh(true, true);
    }

    MSG message {};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if ((message.message == WM_KEYDOWN || message.message == WM_SYSKEYDOWN) &&
            IsChildOrSameWindow(g_state.launcherWindow, message.hwnd) &&
            (HandleCopyCommandHotkeyKeyDown(message.wParam, message.lParam) ||
             HandleOpenInEverythingHotkeyKeyDown(message.wParam, message.lParam))) {
            continue;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    UnregisterHotKey(g_state.hostWindow, ID_HOTKEY_LAUNCH);
    UninstallClipboardHotkey();
    StopClipboardPolling();
    UnregisterManagedHotkeys();
    UninstallKeyboardHook();
    UninstallDialogFollowHook();
    CloseCronTaskProcessHandles();
    // DoRun is going away, but the processes it launched are not: the workers
    // finish their waits and their reports are dropped with the process. That
    // is deliberate - a launcher must not kill what it started.
    ClearKeepAliveEntries();
    // Release the Everything SDK DLL (and its hidden reply window) before the
    // remaining UI objects are destroyed.
    ShutdownFileSearch();
    if (g_state.searchFont != nullptr) {
        DeleteObject(g_state.searchFont);
        g_state.searchFont = nullptr;
    }
    if (g_state.resultFont != nullptr) {
        DeleteObject(g_state.resultFont);
        g_state.resultFont = nullptr;
    }
    if (g_state.descriptionFont != nullptr) {
        DeleteObject(g_state.descriptionFont);
        g_state.descriptionFont = nullptr;
    }
    if (g_state.launcherBackgroundBrush != nullptr) {
        DeleteObject(g_state.launcherBackgroundBrush);
        g_state.launcherBackgroundBrush = nullptr;
    }
    if (g_state.searchBackgroundBrush != nullptr) {
        DeleteObject(g_state.searchBackgroundBrush);
        g_state.searchBackgroundBrush = nullptr;
    }
    if (g_state.clipboardFont != nullptr) {
        DeleteObject(g_state.clipboardFont);
        g_state.clipboardFont = nullptr;
    }
    if (g_state.clipboardSelectedFont != nullptr) {
        DeleteObject(g_state.clipboardSelectedFont);
        g_state.clipboardSelectedFont = nullptr;
    }
    if (g_state.clipboardPreviewFont != nullptr) {
        DeleteObject(g_state.clipboardPreviewFont);
        g_state.clipboardPreviewFont = nullptr;
    }
    if (g_state.clipboardBackgroundBrush != nullptr) {
        DeleteObject(g_state.clipboardBackgroundBrush);
        g_state.clipboardBackgroundBrush = nullptr;
    }
    if (comInitialized) {
        CoUninitialize();
    }
    if (g_state.singletonMutex != nullptr) {
        CloseHandle(g_state.singletonMutex);
        g_state.singletonMutex = nullptr;
    }
    return static_cast<int>(message.wParam);
}
