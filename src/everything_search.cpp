// ---------------------------------------------------------------------------
// Everything SDK adapter: dynamic loading only.
//
// The SDK header (Everything.h) is MIT and could be vendored, but the exported
// entry points are few and their signatures are stable, so this file declares
// the prototypes itself. That keeps DoRun's build free of the SDK zip while
// still running the exact same call sequence described in the SDK docs.
// ---------------------------------------------------------------------------

#include "everything_search.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <iterator>

namespace dorun {

namespace {

// The SDK uses the default __stdcall convention for all exports.
#define DORUN_EVERYTHING_CALL __stdcall

using Everything_SetSearchW_t = void (DORUN_EVERYTHING_CALL*)(LPCWSTR);
using Everything_SetMatchPath_t = void (DORUN_EVERYTHING_CALL*)(BOOL);
using Everything_SetMatchCase_t = void (DORUN_EVERYTHING_CALL*)(BOOL);
using Everything_SetMatchWholeWord_t = void (DORUN_EVERYTHING_CALL*)(BOOL);
using Everything_SetRegex_t = void (DORUN_EVERYTHING_CALL*)(BOOL);
using Everything_SetMax_t = void (DORUN_EVERYTHING_CALL*)(DWORD);
using Everything_SetOffset_t = void (DORUN_EVERYTHING_CALL*)(DWORD);
using Everything_SetRequestFlags_t = void (DORUN_EVERYTHING_CALL*)(DWORD);
using Everything_QueryW_t = BOOL (DORUN_EVERYTHING_CALL*)(BOOL);
using Everything_Reset_t = void (DORUN_EVERYTHING_CALL*)(void);
using Everything_CleanUp_t = void (DORUN_EVERYTHING_CALL*)(void);
using Everything_GetLastError_t = DWORD (DORUN_EVERYTHING_CALL*)(void);
using Everything_GetNumResults_t = DWORD (DORUN_EVERYTHING_CALL*)(void);
using Everything_GetResultFileNameW_t = LPCWSTR (DORUN_EVERYTHING_CALL*)(DWORD);
using Everything_GetResultPathW_t = LPCWSTR (DORUN_EVERYTHING_CALL*)(DWORD);
using Everything_GetResultSize_t = BOOL (DORUN_EVERYTHING_CALL*)(DWORD, LARGE_INTEGER*);
using Everything_GetResultDateModified_t = BOOL (DORUN_EVERYTHING_CALL*)(DWORD, FILETIME*);
using Everything_IsFolderResult_t = BOOL (DORUN_EVERYTHING_CALL*)(DWORD);
using Everything_IsDBLoaded_t = BOOL (DORUN_EVERYTHING_CALL*)(void);

// Everything.h values (EVERYTHING_ERROR_IPC / EVERYTHING_REQUEST_*).
constexpr DWORD kEverythingErrorIpc = 2;
constexpr DWORD kRequestFileName = 0x00000001;
constexpr DWORD kRequestPath = 0x00000002;
constexpr DWORD kRequestSize = 0x00000010;
constexpr DWORD kRequestDateModified = 0x00000040;

// Only these are required; Everything_IsDBLoaded / Everything_CleanUp / the
// size+date getters are optional so an older or stripped DLL still works.
struct Exports {
    Everything_SetSearchW_t setSearchW = nullptr;
    Everything_SetMatchPath_t setMatchPath = nullptr;
    Everything_SetMatchCase_t setMatchCase = nullptr;
    Everything_SetMatchWholeWord_t setMatchWholeWord = nullptr;
    Everything_SetRegex_t setRegex = nullptr;
    Everything_SetMax_t setMax = nullptr;
    Everything_SetOffset_t setOffset = nullptr;
    Everything_SetRequestFlags_t setRequestFlags = nullptr;
    Everything_QueryW_t queryW = nullptr;
    Everything_Reset_t reset = nullptr;
    Everything_CleanUp_t cleanUp = nullptr;
    Everything_GetLastError_t getLastError = nullptr;
    Everything_GetNumResults_t getNumResults = nullptr;
    Everything_GetResultFileNameW_t getResultFileNameW = nullptr;
    Everything_GetResultPathW_t getResultPathW = nullptr;
    Everything_GetResultSize_t getResultSize = nullptr;
    Everything_GetResultDateModified_t getResultDateModified = nullptr;
    Everything_IsFolderResult_t isFolderResult = nullptr;
    Everything_IsDBLoaded_t isDBLoaded = nullptr;
};

Exports g_exports;

template <typename T>
bool Bind(HMODULE module, const char* name, T* target) {
    FARPROC address = GetProcAddress(module, name);
    if (address == nullptr) {
        return false;
    }
    *target = reinterpret_cast<T>(address);
    return true;
}

std::wstring ModuleDirectory() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0) {
            return std::wstring();
        }
        if (length < path.size()) {
            path.resize(length);
            break;
        }
        // Buffer was too small: double it and retry.
        if (path.size() >= 32768) {
            return std::wstring();
        }
        path.resize(path.size() * 2);
    }
    return std::filesystem::path(path).parent_path().wstring();
}

std::wstring EnvironmentPath(const wchar_t* variableName) {
    wchar_t buffer[MAX_PATH * 2] {};
    const DWORD length = GetEnvironmentVariableW(variableName, buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0 || length >= std::size(buffer)) {
        return std::wstring();
    }
    return std::wstring(buffer, length);
}

std::wstring LocalAppDataSubdirectory(const wchar_t* subdirectory) {
    const std::wstring localAppData = EnvironmentPath(L"LOCALAPPDATA");
    if (localAppData.empty()) {
        return std::wstring();
    }
    return (std::filesystem::path(localAppData) / L"DoRun" / subdirectory).wstring();
}

// Reads the Everything install directory from the voidtools registry key. The
// value names are not part of any public documentation that could be relied
// upon, so several plausible names are tried and the first non-empty hit wins.
std::wstring EverythingInstallPathFromRegistry() {
    static constexpr const wchar_t* kValueNames[] = {
        L"install_path",
        L"installpath",
        L"InstallDir",
        L"InstallPath",
        L"Path",
    };
    // HKEY_CURRENT_USER / HKEY_LOCAL_MACHINE expand to integer-to-pointer
    // casts, which are not constant expressions: a constexpr array here fails
    // with C2131 on MSVC. static const keeps the same lifetime without the
    // constant-evaluation requirement.
    static const HKEY kRoots[] = { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE };
    static constexpr const wchar_t* kKeyPath = L"Software\\voidtools\\Everything";

    for (const HKEY root : kRoots) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(root, kKeyPath, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
            continue;
        }
        std::wstring found;
        for (const wchar_t* valueName : kValueNames) {
            wchar_t buffer[1024] {};
            DWORD type = 0;
            DWORD size = static_cast<DWORD>(sizeof(buffer));
            if (RegGetValueW(key, nullptr, valueName, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, &type, buffer, &size) == ERROR_SUCCESS) {
                std::wstring value(buffer);
                if (!value.empty()) {
                    found = value;
                    break;
                }
            }
        }
        RegCloseKey(key);
        if (!found.empty()) {
            return found;
        }
    }
    return std::wstring();
}

std::wstring ProgramFilesCandidate(const wchar_t* subdirectory, const wchar_t* fileName) {
    // PROGRAMFILES is set for a native 64-bit process; CSPROGRAMFILES is only
    // needed when the host runs as WOW64, which DoRun never does.
    const std::wstring programFiles = EnvironmentPath(L"ProgramFiles");
    if (programFiles.empty()) {
        return std::wstring();
    }
    return (std::filesystem::path(programFiles) / subdirectory / fileName).wstring();
}

// Scoop installs each package under its own directory, so "next to DoRun.exe"
// never matches there. The bucket's everything-sdk manifest keeps the SDK zip's
// own layout (dll\Everything64.dll) and adds dll\ to PATH; probing the app
// directory directly is more deterministic than relying on the loader's PATH
// search, which SafeDllSearchMode and NoDefaultCurrentDirectory can influence.
std::wstring ScoopAppCandidate(const wchar_t* packageName, const wchar_t* relativePath, const wchar_t* fileName) {
    std::wstring scoopRoot = EnvironmentPath(L"SCOOP");
    if (scoopRoot.empty()) {
        const std::wstring userProfile = EnvironmentPath(L"USERPROFILE");
        if (userProfile.empty()) {
            return std::wstring();
        }
        scoopRoot = (std::filesystem::path(userProfile) / L"scoop").wstring();
    }

    std::filesystem::path candidate = std::filesystem::path(scoopRoot) / L"apps" / packageName / L"current";
    if (relativePath != nullptr && relativePath[0] != L'\0') {
        candidate /= relativePath;
    }
    candidate /= fileName;
    return candidate.wstring();
}

// Searches for a file the way the SDK would be found: next to DoRun.exe, in
// DoRun's own everything\ directory, in the Scoop everything-sdk package, in
// Everything's install directory, in Program Files, and finally wherever the
// loader would find it (PATH).
std::wstring FindNextToUsOrInstalled(const wchar_t* fileName, bool* foundInOwnDirectory) {
    if (foundInOwnDirectory != nullptr) {
        *foundInOwnDirectory = false;
    }

    std::error_code error;
    const std::wstring exeDirectory = ModuleDirectory();
    if (!exeDirectory.empty()) {
        const std::filesystem::path beside = std::filesystem::path(exeDirectory) / fileName;
        if (std::filesystem::is_regular_file(beside, error) && !error) {
            return beside.wstring();
        }
        const std::filesystem::path bundled = std::filesystem::path(exeDirectory) / L"everything" / fileName;
        error.clear();
        if (std::filesystem::is_regular_file(bundled, error) && !error) {
            if (foundInOwnDirectory != nullptr) {
                *foundInOwnDirectory = true;
            }
            return bundled.wstring();
        }
    }

    const std::wstring localDirectory = LocalAppDataSubdirectory(L"everything");
    if (!localDirectory.empty()) {
        error.clear();
        const std::filesystem::path bundled = std::filesystem::path(localDirectory) / fileName;
        if (std::filesystem::is_regular_file(bundled, error) && !error) {
            if (foundInOwnDirectory != nullptr) {
                *foundInOwnDirectory = true;
            }
            return bundled.wstring();
        }
    }

    // Scoop: everything-sdk keeps the DLL in dll\ (this bucket's manifest adds
    // that directory to PATH), older layouts used bin\; the Everything package
    // itself keeps Everything.exe at the app root.
    for (const wchar_t* subdirectory : { L"dll", L"bin", L"" }) {
        const std::wstring scoopSdk = ScoopAppCandidate(L"everything-sdk", subdirectory, fileName);
        error.clear();
        if (!scoopSdk.empty() && std::filesystem::is_regular_file(scoopSdk, error) && !error) {
            return scoopSdk;
        }
    }
    const std::wstring scoopEverything = ScoopAppCandidate(L"everything", nullptr, fileName);
    error.clear();
    if (!scoopEverything.empty() && std::filesystem::is_regular_file(scoopEverything, error) && !error) {
        return scoopEverything;
    }

    const std::wstring installPath = EverythingInstallPathFromRegistry();
    if (!installPath.empty()) {
        error.clear();
        const std::filesystem::path candidate = std::filesystem::path(installPath) / fileName;
        if (std::filesystem::is_regular_file(candidate, error) && !error) {
            return candidate.wstring();
        }
    }

    const std::wstring programFiles = ProgramFilesCandidate(L"Everything", fileName);
    if (!programFiles.empty()) {
        error.clear();
        if (std::filesystem::is_regular_file(programFiles, error) && !error) {
            return programFiles;
        }
    }

    return std::wstring();
}

}  // namespace

EverythingClient::~EverythingClient() {
    Unload();
}

void EverythingClient::SetDllPath(std::wstring path) {
    explicitDllPath_ = std::move(path);
}

bool EverythingClient::ProbeAndLoad(std::wstring_view explicitPath, std::wstring* loadedFrom, DWORD* win32Error) {
    if (win32Error != nullptr) {
        *win32Error = 0;
    }
    if (dll_ != nullptr) {
        if (loadedFrom != nullptr) {
            *loadedFrom = dllPath_;
        }
        return true;
    }

    std::wstring candidate;
    if (!explicitPath.empty()) {
        candidate = std::wstring(explicitPath);
    } else {
        candidate = FindNextToUsOrInstalled(L"Everything64.dll", nullptr);
    }

    if (candidate.empty()) {
        // Last resort: let the loader search PATH, exactly like a static import
        // would. This covers Everything installs the probe paths missed.
        HMODULE module = LoadLibraryW(L"Everything64.dll");
        if (module == nullptr) {
            if (win32Error != nullptr) {
                *win32Error = GetLastError();
            }
            return false;
        }
        dll_ = module;
        dllPath_ = L"Everything64.dll (resolved by the loader)";
    } else {
        // LOAD_WITH_ALTERED_SEARCH_PATH is wrong for an absolute path candidate;
        // the plain call with the full path is enough and keeps DLL search
        // behaviour predictable (no sibling-DLL hijacking from the same folder).
        HMODULE module = LoadLibraryExW(candidate.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (module == nullptr) {
            const DWORD firstError = GetLastError();
            module = LoadLibraryW(candidate.c_str());
            if (module == nullptr) {
                if (win32Error != nullptr) {
                    *win32Error = firstError != 0 ? firstError : GetLastError();
                }
                return false;
            }
        }
        dll_ = module;
        dllPath_ = candidate;
    }

    if (loadedFrom != nullptr) {
        *loadedFrom = dllPath_;
    }
    return true;
}

bool EverythingClient::ResolveExports() {
    if (dll_ == nullptr) {
        return false;
    }
    if (exportsResolved_) {
        return true;
    }

    g_exports = Exports {};

    // Everything 1.4.1 / 1.5 both export these; a failure here means the DLL is
    // not the Everything SDK (or is a build from a fork), so the feature stays
    // invisible instead of failing at query time.
    const bool required =
        Bind(dll_, "Everything_SetSearchW", &g_exports.setSearchW) &&
        Bind(dll_, "Everything_SetMatchPath", &g_exports.setMatchPath) &&
        Bind(dll_, "Everything_SetMatchCase", &g_exports.setMatchCase) &&
        Bind(dll_, "Everything_SetMatchWholeWord", &g_exports.setMatchWholeWord) &&
        Bind(dll_, "Everything_SetRegex", &g_exports.setRegex) &&
        Bind(dll_, "Everything_SetMax", &g_exports.setMax) &&
        Bind(dll_, "Everything_SetOffset", &g_exports.setOffset) &&
        Bind(dll_, "Everything_SetRequestFlags", &g_exports.setRequestFlags) &&
        Bind(dll_, "Everything_QueryW", &g_exports.queryW) &&
        Bind(dll_, "Everything_Reset", &g_exports.reset) &&
        Bind(dll_, "Everything_GetLastError", &g_exports.getLastError) &&
        Bind(dll_, "Everything_GetNumResults", &g_exports.getNumResults) &&
        Bind(dll_, "Everything_GetResultFileNameW", &g_exports.getResultFileNameW) &&
        Bind(dll_, "Everything_GetResultPathW", &g_exports.getResultPathW) &&
        Bind(dll_, "Everything_IsFolderResult", &g_exports.isFolderResult);
    if (!required) {
        Unload();
        return false;
    }

    Bind(dll_, "Everything_CleanUp", &g_exports.cleanUp);
    Bind(dll_, "Everything_GetResultSize", &g_exports.getResultSize);
    Bind(dll_, "Everything_GetResultDateModified", &g_exports.getResultDateModified);
    Bind(dll_, "Everything_IsDBLoaded", &g_exports.isDBLoaded);
    exportsResolved_ = true;
    return true;
}

bool EverythingClient::Initialize(EverythingSearchStatus* status) {
    EverythingSearchStatus sink = EverythingSearchStatus::Ok;
    if (status == nullptr) {
        status = &sink;
    }

    if (dll_ != nullptr && exportsResolved_) {
        *status = EverythingSearchStatus::Ok;
        return true;
    }
    if (dllProbeFailed_) {
        // Already looked and found nothing; do not repeat the file-system
        // probes on every query.
        *status = EverythingSearchStatus::DllNotFound;
        return false;
    }

    DWORD win32Error = 0;
    if (!ProbeAndLoad(explicitDllPath_, nullptr, &win32Error) || !ResolveExports()) {
        dllProbeFailed_ = true;
        *status = EverythingSearchStatus::DllNotFound;
        return false;
    }

    *status = EverythingSearchStatus::Ok;
    return true;
}

void EverythingClient::Reload() {
    Unload();
    ipcFailure_ = false;
    dllProbeFailed_ = false;
}

void EverythingClient::ForgetIpcFailure() {
    ipcFailure_ = false;
}

void EverythingClient::Unload() {
    if (dll_ != nullptr && exportsResolved_ && g_exports.cleanUp != nullptr) {
        g_exports.cleanUp();
    }
    g_exports = Exports {};
    exportsResolved_ = false;
    if (dll_ != nullptr) {
        // Nothing else may hold the module: queries are synchronous and only run
        // on the UI thread, so the load count is exactly one here.
        FreeLibrary(dll_);
        dll_ = nullptr;
    }
    dllPath_.clear();
}

std::wstring EverythingClient::JoinPath(const EverythingHit& hit) {
    if (hit.parentPath.empty()) {
        return hit.fileName;
    }
    const std::wstring& parent = hit.parentPath;
    if (parent.back() == L'\\' || parent.back() == L'/') {
        return parent + hit.fileName;
    }
    return parent + L"\\" + hit.fileName;
}

bool EverythingClient::Query(std::wstring_view query,
                             bool matchPath,
                             bool matchCase,
                             bool wholeWord,
                             bool useRegex,
                             unsigned int maxResults,
                             std::vector<EverythingHit>* hits,
                             EverythingSearchStatus* status,
                             DWORD* sdkError) {
    EverythingSearchStatus sink = EverythingSearchStatus::Ok;
    if (status == nullptr) {
        status = &sink;
    }
    if (sdkError != nullptr) {
        *sdkError = 0;
    }
    if (hits == nullptr) {
        return false;
    }
    hits->clear();

    if (ipcFailure_) {
        // A previous query already proved Everything.exe is unreachable and
        // nothing restarted it, so skip the IPC round trip.
        *status = EverythingSearchStatus::IpcUnavailable;
        return false;
    }

    if (!Initialize(status)) {
        return false;
    }

    if (g_exports.isDBLoaded != nullptr && g_exports.isDBLoaded() == FALSE) {
        // Everything is running but still loading its database / catching up on
        // the USN journal. An empty result here would read as "file not found".
        // This is not the persistent IPC failure: the next query may succeed.
        *status = EverythingSearchStatus::IndexLoading;
        return false;
    }

    g_exports.reset();
    // The SDK copies the search string into its own buffer, but keeping a local
    // alive for the whole call is the safer reading of its contract.
    const std::wstring searchText(query);
    g_exports.setSearchW(searchText.c_str());
    g_exports.setMatchPath(matchPath ? TRUE : FALSE);
    g_exports.setMatchCase(matchCase ? TRUE : FALSE);
    g_exports.setMatchWholeWord(wholeWord ? TRUE : FALSE);
    g_exports.setRegex(useRegex ? TRUE : FALSE);
    g_exports.setMax(maxResults > 0 ? static_cast<DWORD>(maxResults) : 100);
    g_exports.setOffset(0);
    // Only ask for what the launcher actually renders; every extra flag makes
    // the reply bigger and the Everything side slower.
    g_exports.setRequestFlags(kRequestFileName | kRequestPath | kRequestSize | kRequestDateModified);

    const BOOL ok = g_exports.queryW(TRUE);
    const DWORD lastError = g_exports.getLastError();
    if (sdkError != nullptr) {
        *sdkError = lastError;
    }
    if (ok == FALSE || lastError != 0) {
        if (lastError == kEverythingErrorIpc) {
            ipcFailure_ = true;
            *status = EverythingSearchStatus::IpcUnavailable;
        } else {
            *status = EverythingSearchStatus::QueryFailed;
        }
        return false;
    }

    const DWORD count = g_exports.getNumResults();
    hits->reserve(static_cast<size_t>(count));
    for (DWORD index = 0; index < count; ++index) {
        EverythingHit hit {};
        const LPWSTR fileName = const_cast<LPWSTR>(g_exports.getResultFileNameW(index));
        const LPWSTR parentPath = const_cast<LPWSTR>(g_exports.getResultPathW(index));
        if (fileName != nullptr) {
            hit.fileName = fileName;
        }
        if (parentPath != nullptr) {
            hit.parentPath = parentPath;
        }
        if (hit.fileName.empty() && hit.parentPath.empty()) {
            continue;
        }
        if (g_exports.isFolderResult != nullptr && g_exports.isFolderResult(index) != FALSE) {
            hit.isFolder = true;
        }
        if (g_exports.getResultSize != nullptr) {
            LARGE_INTEGER size {};
            if (g_exports.getResultSize(index, &size) != FALSE) {
                hit.size = static_cast<unsigned long long>(size.QuadPart);
            }
        }
        if (g_exports.getResultDateModified != nullptr) {
            FILETIME modified {};
            if (g_exports.getResultDateModified(index, &modified) != FALSE) {
                hit.modified = modified;
            }
        }
        hits->push_back(std::move(hit));
    }

    *status = EverythingSearchStatus::Ok;
    return true;
}

namespace {

// Launches Everything.exe with `arguments` (empty for none). `closeHandle`
// decides whether the caller gets the process handle back (autostart only needs
// a yes/no) or it is closed immediately (the fire-and-forget "open Everything"
// case). `*started` reports whether a process was created at all.
HANDLE LaunchEverythingExe(std::wstring_view arguments, bool closeHandle, bool* started) {
    if (started != nullptr) {
        *started = false;
    }
    std::wstring exePath = FindNextToUsOrInstalled(L"Everything.exe", nullptr);
    if (exePath.empty()) {
        return nullptr;
    }

    std::wstring commandLine = L"\"" + exePath + L"\"";
    if (!arguments.empty()) {
        commandLine += L" ";
        commandLine += arguments;
    }
    std::vector<wchar_t> mutableCommand(commandLine.begin(), commandLine.end());
    mutableCommand.push_back(L'\0');

    // A local, not a temporary inside the call: the working directory string has
    // to outlive CreateProcessW.
    const std::wstring workingDirectory = std::filesystem::path(exePath).parent_path().wstring();

    STARTUPINFOW startupInfo {};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION processInfo {};
    const BOOL ok = CreateProcessW(
        exePath.c_str(),
        mutableCommand.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_UNICODE_ENVIRONMENT,
        nullptr,
        workingDirectory.empty() ? nullptr : workingDirectory.c_str(),
        &startupInfo,
        &processInfo);
    if (ok == FALSE) {
        return nullptr;
    }

    if (started != nullptr) {
        *started = true;
    }
    CloseHandle(processInfo.hThread);
    if (closeHandle || processInfo.hProcess == nullptr) {
        if (processInfo.hProcess != nullptr) {
            CloseHandle(processInfo.hProcess);
        }
        return nullptr;
    }
    return processInfo.hProcess;
}

}  // namespace

HANDLE EverythingClient::StartEverythingBackground() {
    // -startup runs the indexer without opening a search window; the process lives
    // on as the tray icon, so the returned handle is only "it started".
    HANDLE process = LaunchEverythingExe(L"-startup", false, nullptr);
    if (process == nullptr) {
        return nullptr;
    }
    return process;
}

bool EverythingClient::RunEverythingExe(std::wstring_view arguments) {
    bool started = false;
    LaunchEverythingExe(arguments, true, &started);
    return started;
}

}  // namespace dorun
