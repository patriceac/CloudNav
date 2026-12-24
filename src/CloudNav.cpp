#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <future>
#include <chrono>
#pragma comment(lib, "comdlg32.lib")
#include <shellapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <windowsx.h>
#include <dwmapi.h>

#include <algorithm>
#include <array>
#include <cwchar>
#include <cwctype>
#include <string>
#include <vector>
#include <thread>
#include <memory>
#include <optional>
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>

#include "logic.h"
#include "folder_manager.h"
#include "migration.h"
#include "resource.h"
#include "version.h"
#include "ui.h"
#include "activity.h"
#include "sync_view.h"
#include "surface.h"
#include "client_management.h"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")

namespace {

constexpr wchar_t kAppName[] = L"CloudNav";
constexpr wchar_t kSettingsKey[] = L"Software\\CloudNav";
constexpr wchar_t kWindowLeftValue[] = L"WindowLeft";
constexpr wchar_t kWindowTopValue[] = L"WindowTop";
constexpr wchar_t kMyDriveClsid[] = L"{D9816E5C-C103-4592-8D91-34B7E2429602}";
constexpr wchar_t kOneDrivePersonalClsid[] = L"{018D5C66-4533-4307-9B53-224DE2ED1FE6}";
constexpr wchar_t kFolderInstanceClsid[] = L"{0E5AAE11-A475-4c5b-AB00-C66DE400274E}";
constexpr DWORD kCloudSortOrder = 0x42;  // Documented cloud-provider order; Windows 11 still groups third parties below Favorites.

constexpr UINT WM_CLIENT_DOWNLOAD = WM_APP + 40;
constexpr UINT WM_STATE_COMPLETE = WM_APP + 41;
constexpr UINT_PTR kClientProcessTimer = 40;
constexpr UINT WM_OPEN_FOLDERS = WM_APP + 42, WM_REFRESH_STATE = WM_APP + 43, WM_ACTIVITY = WM_APP + 44;
constexpr UINT_PTR kActivityTimer = 41;
constexpr int kDesignWidth = 1536, kDesignHeight = 1024;

struct OneDriveInfo {
    std::wstring clsid;
    std::wstring label;
    std::wstring path;
    bool detected = false;
    bool visible = false;
};

struct PersonalFolderUsage {
    std::vector<std::wstring> names;
    bool complete = true;
};

struct AppState {
    std::wstring myDrivePath;
    bool myDriveVisible = false;
    DWORD myDriveSort = 0;
    OneDriveInfo oneDrive;
    bool oneDriveFolderAvailable = false;
    wchar_t googleDriveLetter = 0;
    bool googleDriveVisible = false;
    bool oneDriveAutoStart = false;
    std::wstring oneDriveUninstaller;
    std::vector<std::wstring> oneDrivePersonalFolders;
    bool personalFolderScanComplete = true;
    cloudnav::ClientInstallation oneDriveClient;
    cloudnav::ClientInstallation googleClient;
    PersonalFolderUsage googlePersonalFolders;
    bool googleRootsKnown = false;
};

HINSTANCE g_instance = nullptr;
HWND g_window = nullptr;
using cloudnav::view::Tab;
Tab g_tab = Tab::Dashboard, g_firstTab = Tab::Dashboard;
std::unique_ptr<cloudnav::view::Page> g_page;
cloudnav::DashboardActivity g_activity;
std::thread g_activityThread;
std::array<bool,3> g_visibility{};
std::wstring g_status;
bool g_history = false, g_folderPreview = false, g_fixture = false;
int g_syncPreview = 0, g_historyOffset = 0;
int g_expanded = -2; // -2 opens the most recent failure by default, -1 collapses all.
bool g_technical = false;
std::optional<CloudFolderHandoff> g_handoff;
std::optional<Tab> g_pendingTab;
AppState g_state;
bool g_demoMode = false;
bool g_demoTray = false, g_quitting = false;
NOTIFYICONDATAW g_tray{sizeof(NOTIFYICONDATAW)};
bool g_demoPlan = false;
bool g_demoFailure = false;
bool g_demoSafeOneDriveActions = false;
bool g_demoMigration = false;
std::wstring g_demoMigrationResult;
bool g_statusIsError = false;
bool g_demoClientsMissing = false;
bool g_demoClientFailure = false;
bool g_demoClientUnknownRoots = false;
bool g_demoSlowDetection = false;
bool g_stateBusy = false;
bool g_stateReady = false;
bool g_closeAfterState = false;
std::thread g_stateThread;
struct StateResult { AppState state; cloudnav::DashboardActivity activity; bool available = false; bool error = false; std::wstring message; };
bool g_clientDownloading = false;
bool g_closeAfterDownload = false;
std::atomic_bool g_cancelClientDownload{false};
std::thread g_clientDownloadThread;
HANDLE g_clientProcess = nullptr;
cloudnav::CloudClient g_activeClient = cloudnav::CloudClient::OneDrive;
std::wstring g_downloadedInstaller;
struct ClientDownloadResult { std::wstring path; std::wstring error; };
bool ClientBusy() { return g_stateBusy || g_clientDownloading || g_clientProcess != nullptr; }

std::wstring FormatWindowsError(DWORD code) {
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::wstring message = length && buffer ? std::wstring(buffer, length) : L"Windows error " + std::to_wstring(code);
    if (buffer) {
        LocalFree(buffer);
    }
    while (!message.empty() && (message.back() == L'\r' || message.back() == L'\n' || message.back() == L' ')) {
        message.pop_back();
    }
    return message;
}

bool EqualsInsensitive(const std::wstring& left, const std::wstring& right) {
    return _wcsicmp(left.c_str(), right.c_str()) == 0;
}

bool ContainsInsensitive(std::wstring value, std::wstring needle) {
    std::transform(value.begin(), value.end(), value.begin(), std::towlower);
    std::transform(needle.begin(), needle.end(), needle.begin(), std::towlower);
    return value.find(needle) != std::wstring::npos;
}

bool PathIsDirectory(const std::wstring& path) {
    if (path.empty()) {
        return false;
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::wstring ExpandEnvironment(const std::wstring& value) {
    const DWORD needed = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
    if (needed == 0) {
        return value;
    }
    std::vector<wchar_t> buffer(needed);
    if (ExpandEnvironmentStringsW(value.c_str(), buffer.data(), needed) == 0) {
        return value;
    }
    return buffer.data();
}

bool RegistryKeyExists(HKEY root, const std::wstring& subkey) {
    HKEY key = nullptr;
    const LSTATUS status = RegOpenKeyExW(root, subkey.c_str(), 0, KEY_READ, &key);
    if (status == ERROR_SUCCESS) {
        RegCloseKey(key);
        return true;
    }
    return false;
}

bool ReadRegistryDword(HKEY root, const std::wstring& subkey, const wchar_t* valueName, DWORD& value) {
    DWORD type = 0;
    DWORD size = sizeof(value);
    return RegGetValueW(root, subkey.c_str(), valueName, RRF_RT_REG_DWORD, &type, &value, &size) == ERROR_SUCCESS;
}

bool ReadRegistryString(HKEY root, const std::wstring& subkey, const wchar_t* valueName, std::wstring& value) {
    DWORD type = 0;
    DWORD size = 0;
    LSTATUS status = RegGetValueW(root, subkey.c_str(), valueName,
                                 RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND,
                                 &type, nullptr, &size);
    if (status != ERROR_SUCCESS || size < sizeof(wchar_t)) {
        return false;
    }
    std::vector<wchar_t> buffer(size / sizeof(wchar_t) + 1, L'\0');
    status = RegGetValueW(root, subkey.c_str(), valueName,
                          RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND,
                          &type, buffer.data(), &size);
    if (status != ERROR_SUCCESS) {
        return false;
    }
    value.assign(buffer.data());
    if (type == REG_EXPAND_SZ) {
        value = ExpandEnvironment(value);
    }
    return true;
}

LSTATUS WriteRegistryString(HKEY root, const std::wstring& subkey, const wchar_t* valueName,
                            const std::wstring& value, DWORD type = REG_SZ) {
    HKEY key = nullptr;
    DWORD disposition = 0;
    LSTATUS status = RegCreateKeyExW(root, subkey.c_str(), 0, nullptr, 0, KEY_SET_VALUE,
                                    nullptr, &key, &disposition);
    if (status == ERROR_SUCCESS) {
        status = RegSetValueExW(key, valueName, 0, type,
                               reinterpret_cast<const BYTE*>(value.c_str()),
                               static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(key);
    }
    return status;
}

LSTATUS WriteRegistryDword(HKEY root, const std::wstring& subkey, const wchar_t* valueName, DWORD value) {
    HKEY key = nullptr;
    DWORD disposition = 0;
    LSTATUS status = RegCreateKeyExW(root, subkey.c_str(), 0, nullptr, 0, KEY_SET_VALUE,
                                    nullptr, &key, &disposition);
    if (status == ERROR_SUCCESS) {
        status = RegSetValueExW(key, valueName, 0, REG_DWORD,
                               reinterpret_cast<const BYTE*>(&value), sizeof(value));
        RegCloseKey(key);
    }
    return status;
}

LSTATUS DeleteRegistryValue(HKEY root, const std::wstring& subkey, const wchar_t* valueName) {
    HKEY key = nullptr;
    LSTATUS status = RegOpenKeyExW(root, subkey.c_str(), 0, KEY_SET_VALUE, &key);
    if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) {
        return ERROR_SUCCESS;
    }
    if (status == ERROR_SUCCESS) {
        status = RegDeleteValueW(key, valueName);
        RegCloseKey(key);
        if (status == ERROR_FILE_NOT_FOUND) {
            status = ERROR_SUCCESS;
        }
    }
    return status;
}

bool ReadSavedWindowPosition(POINT& position) {
    DWORD left = 0;
    DWORD top = 0;
    if (!ReadRegistryDword(HKEY_CURRENT_USER, kSettingsKey, kWindowLeftValue, left) ||
        !ReadRegistryDword(HKEY_CURRENT_USER, kSettingsKey, kWindowTopValue, top)) {
        return false;
    }
    position.x = static_cast<LONG>(left);
    position.y = static_cast<LONG>(top);
    return true;
}

POINT ClampWindowPositionToWorkArea(POINT position, int width, int height) {
    const HMONITOR monitor = MonitorFromPoint(position, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info = {sizeof(info)};
    if (!monitor || !GetMonitorInfoW(monitor, &info)) {
        return position;
    }

    const int workWidth = info.rcWork.right - info.rcWork.left;
    const int workHeight = info.rcWork.bottom - info.rcWork.top;
    position.x = width >= workWidth
        ? info.rcWork.left
        : std::clamp(position.x, info.rcWork.left, info.rcWork.right - width);
    position.y = height >= workHeight
        ? info.rcWork.top
        : std::clamp(position.y, info.rcWork.top, info.rcWork.bottom - height);
    return position;
}

void RestoreWindowPosition(HWND window) {
    POINT position = {};
    RECT windowRect = {};
    if (!ReadSavedWindowPosition(position) || !GetWindowRect(window, &windowRect)) {
        return;
    }

    position = ClampWindowPositionToWorkArea(
        position, windowRect.right - windowRect.left, windowRect.bottom - windowRect.top);
    SetWindowPos(window, nullptr, position.x, position.y, 0, 0,
                 SWP_NOZORDER | SWP_NOSIZE | SWP_NOACTIVATE);
}

void SaveWindowPosition(HWND window) {
    if (!window || g_fixture || IsIconic(window) || IsZoomed(window)) {
        return;
    }
    RECT windowRect = {};
    if (!GetWindowRect(window, &windowRect)) {
        return;
    }
    WriteRegistryDword(HKEY_CURRENT_USER, kSettingsKey, kWindowLeftValue,
                       static_cast<DWORD>(windowRect.left));
    WriteRegistryDword(HKEY_CURRENT_USER, kSettingsKey, kWindowTopValue,
                       static_cast<DWORD>(windowRect.top));
}

std::wstring GetModulePath() {
    std::vector<wchar_t> buffer(512);
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (length == 0) {
            return {};
        }
        if (length < buffer.size() - 1) {
            return std::wstring(buffer.data(), length);
        }
        buffer.resize(buffer.size() * 2);
    }
}

std::wstring GetUserProfilePath() {
    wchar_t buffer[MAX_PATH] = {};
    DWORD size = ARRAYSIZE(buffer);
    if (GetEnvironmentVariableW(L"USERPROFILE", buffer, size) > 0) {
        return buffer;
    }
    return {};
}

bool DetectRootMirrorTask() {
    std::vector<wchar_t> windowsDirectory(MAX_PATH);
    const UINT length = GetWindowsDirectoryW(windowsDirectory.data(),
                                              static_cast<UINT>(windowsDirectory.size()));
    if (length == 0 || length >= windowsDirectory.size()) {
        return false;
    }
    const std::wstring taskPath = std::wstring(windowsDirectory.data(), length) +
        L"\\System32\\Tasks\\OneDrive-GDrive-Bidirectional-Sync";
    const DWORD attributes = GetFileAttributesW(taskPath.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring ResolveShortcut(const std::wstring& shortcutPath) {
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&link)))) {
        return {};
    }
    IPersistFile* persist = nullptr;
    std::wstring result;
    if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&persist)))) {
        if (SUCCEEDED(persist->Load(shortcutPath.c_str(), STGM_READ))) {
            wchar_t target[32768] = {};
            WIN32_FIND_DATAW data = {};
            if (SUCCEEDED(link->GetPath(target, ARRAYSIZE(target), &data, SLGP_RAWPATH))) {
                result = ExpandEnvironment(target);
            }
        }
        persist->Release();
    }
    link->Release();
    return result;
}

std::wstring ShellDisplayName(const std::wstring& clsid, std::wstring* fileSystemPath = nullptr) {
    PIDLIST_ABSOLUTE pidl = nullptr;
    const std::wstring parsingName = L"shell:::" + clsid;
    if (FAILED(SHParseDisplayName(parsingName.c_str(), nullptr, &pidl, 0, nullptr))) {
        return {};
    }
    std::wstring label;
    PWSTR displayName = nullptr;
    if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_NORMALDISPLAY, &displayName)) && displayName) {
        label = displayName;
        CoTaskMemFree(displayName);
    }
    if (fileSystemPath) {
        wchar_t path[32768] = {};
        if (SHGetPathFromIDListW(pidl, path)) {
            *fileSystemPath = path;
        }
    }
    CoTaskMemFree(pidl);
    return label;
}

std::wstring DetectGoogleDriveRoot(wchar_t& letter, std::vector<std::wstring>& googleRoots) {
    letter = 0;
    const DWORD needed = GetLogicalDriveStringsW(0, nullptr);
    if (!needed) {
        return {};
    }
    std::vector<wchar_t> drives(needed + 2, L'\0');
    if (!GetLogicalDriveStringsW(needed + 1, drives.data())) {
        return {};
    }
    std::wstring fallback;
    for (const wchar_t* root = drives.data(); *root; root += std::wcslen(root) + 1) {
        wchar_t volumeName[MAX_PATH] = {};
        if (GetVolumeInformationW(root, volumeName, ARRAYSIZE(volumeName), nullptr, nullptr, nullptr, nullptr, 0) &&
            ContainsInsensitive(volumeName, L"Google Drive")) {
            googleRoots.emplace_back(root);
        }
        const std::wstring shortcut = std::wstring(root) + L"My Drive.lnk";
        if (GetFileAttributesW(shortcut.c_str()) != INVALID_FILE_ATTRIBUTES) {
            fallback = root;
        }
    }
    if (!googleRoots.empty()) fallback = googleRoots.front();
    if (!fallback.empty()) {
        letter = static_cast<wchar_t>(std::towupper(fallback[0]));
    }
    return fallback;
}

std::wstring DetectMyDrivePath() {
    std::wstring registered, saved;
    ReadRegistryString(HKEY_CURRENT_USER, L"Software\\Classes\\CLSID\\" + std::wstring(kMyDriveClsid) +
        L"\\Instance\\InitPropertyBag", L"TargetFolderPath", registered);
    ReadRegistryString(HKEY_CURRENT_USER, kSettingsKey, L"MyDrivePath", saved);
    if (!registered.empty() || !saved.empty()) return cloudnav::SelectMyDriveTarget(registered, saved, {});
    std::vector<std::wstring> candidates;
    const auto add = [&](const std::wstring& path) {
        if (PathIsDirectory(path) && std::none_of(candidates.begin(), candidates.end(),
            [&](const auto& existing) { return cloudnav::PathEquals(existing, path); })) candidates.push_back(path);
    };
    const DWORD needed = GetLogicalDriveStringsW(0, nullptr);
    std::vector<wchar_t> drives(needed + 2, L'\0');
    if (needed && GetLogicalDriveStringsW(needed + 1, drives.data()))
        for (const wchar_t* root = drives.data(); *root; root += std::wcslen(root) + 1) {
            add(std::wstring(root) + L"My Drive");
            add(ResolveShortcut(std::wstring(root) + L"My Drive.lnk"));
        }
    const auto profile = GetUserProfilePath();
    add(profile + L"\\My Drive");
    add(profile + L"\\Google Drive\\My Drive");
    if (!PathIsDirectory(profile + L"\\Google Drive\\My Drive")) add(profile + L"\\Google Drive");
    return cloudnav::SelectMyDriveTarget({}, {}, candidates);
}

bool ReadPinned(const std::wstring& clsid, bool defaultValue = true) {
    DWORD value = defaultValue ? 1 : 0;
    const std::wstring relative = L"Software\\Classes\\CLSID\\" + clsid;
    if (ReadRegistryDword(HKEY_CURRENT_USER, relative, L"System.IsPinnedToNameSpaceTree", value)) {
        return value != 0;
    }
    if (ReadRegistryDword(HKEY_LOCAL_MACHINE, relative, L"System.IsPinnedToNameSpaceTree", value)) {
        return value != 0;
    }
    return defaultValue;
}

std::wstring OneDriveNamespaceKey(const std::wstring& clsid) {
    return L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Desktop\\NameSpace\\" + clsid;
}

bool IsOneDriveNamespaceVisible(const std::wstring& clsid) {
    return ReadPinned(clsid) ||
           RegistryKeyExists(HKEY_CURRENT_USER, OneDriveNamespaceKey(clsid)) ||
           RegistryKeyExists(HKEY_LOCAL_MACHINE, OneDriveNamespaceKey(clsid));
}

OneDriveInfo DetectOneDrive() {
    OneDriveInfo result;
    std::vector<std::wstring> accountNames;
    HKEY accounts = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\OneDrive\\Accounts", 0,
                      KEY_ENUMERATE_SUB_KEYS, &accounts) == ERROR_SUCCESS) {
        DWORD index = 0;
        wchar_t name[256] = {};
        DWORD nameLength = ARRAYSIZE(name);
        while (RegEnumKeyExW(accounts, index++, name, &nameLength, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
            accountNames.emplace_back(name, nameLength);
            nameLength = ARRAYSIZE(name);
        }
        RegCloseKey(accounts);
    }
    std::stable_sort(accountNames.begin(), accountNames.end(), [](const std::wstring& left, const std::wstring& right) {
        if (EqualsInsensitive(left, L"Personal")) return true;
        if (EqualsInsensitive(right, L"Personal")) return false;
        return left < right;
    });

    for (const auto& account : accountNames) {
        const std::wstring key = L"Software\\Microsoft\\OneDrive\\Accounts\\" + account;
        std::wstring clsid;
        std::wstring path;
        if (!ReadRegistryString(HKEY_CURRENT_USER, key, L"NamespaceRootId", clsid) || clsid.empty()) {
            continue;
        }
        ReadRegistryString(HKEY_CURRENT_USER, key, L"UserFolder", path);
        const std::wstring classKey = L"Software\\Classes\\CLSID\\" + clsid;
        if (!RegistryKeyExists(HKEY_CURRENT_USER, classKey) && !RegistryKeyExists(HKEY_LOCAL_MACHINE, classKey)) {
            continue;
        }
        std::wstring shellPath;
        std::wstring label = ShellDisplayName(clsid, &shellPath);
        if (label.empty()) {
            ReadRegistryString(HKEY_CURRENT_USER, classKey, nullptr, label);
        }
        result.clsid = clsid;
        result.label = label.empty() ? L"OneDrive" : label;
        result.path = !path.empty() ? path : shellPath;
        result.detected = true;
        result.visible = IsOneDriveNamespaceVisible(clsid);
        return result;
    }

    const std::wstring fallbackKey = L"Software\\Classes\\CLSID\\" + std::wstring(kOneDrivePersonalClsid);
    if (RegistryKeyExists(HKEY_CURRENT_USER, fallbackKey) || RegistryKeyExists(HKEY_LOCAL_MACHINE, fallbackKey)) {
        std::wstring shellPath;
        result.clsid = kOneDrivePersonalClsid;
        result.label = ShellDisplayName(result.clsid, &shellPath);
        result.path = shellPath;
        result.detected = true;
        result.visible = IsOneDriveNamespaceVisible(result.clsid);
    }
    return result;
}

PersonalFolderUsage DetectPersonalFoldersInRoots(const std::vector<std::wstring>& roots) {
    struct PersonalFolderSpec {
        const KNOWNFOLDERID* id;
        const wchar_t* label;
    };
    const std::array<PersonalFolderSpec, 6> folders = {{
        {&FOLDERID_Desktop, L"Desktop"},
        {&FOLDERID_Documents, L"Documents"},
        {&FOLDERID_Pictures, L"Pictures"},
        {&FOLDERID_Downloads, L"Downloads"},
        {&FOLDERID_Music, L"Music"},
        {&FOLDERID_Videos, L"Videos"}
    }};
    PersonalFolderUsage result;
    if (roots.empty()) {
        result.complete = false;
        return result;
    }
    for (const PersonalFolderSpec& folder : folders) {
        PWSTR path = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(*folder.id, KF_FLAG_DONT_VERIFY, nullptr, &path)) && path) {
            if (std::any_of(roots.begin(), roots.end(), [&](const auto& root) { return cloudnav::PathIsWithin(path, root); })) {
                result.names.emplace_back(folder.label);
            }
            CoTaskMemFree(path);
        } else {
            result.complete = false;
        }
    }
    return result;
}

bool DetectOneDriveAutoStart() {
    std::wstring command;
    return ReadRegistryString(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
        L"OneDrive", command) && !command.empty();
}

std::wstring DetectOneDriveUninstaller() {
    const std::wstring localAppData = ExpandEnvironment(L"%LOCALAPPDATA%");
    const std::wstring windows = ExpandEnvironment(L"%SystemRoot%");
    const std::array<std::wstring, 3> candidates = {{
        localAppData + L"\\Microsoft\\OneDrive\\OneDriveSetup.exe",
        windows + L"\\SysWOW64\\OneDriveSetup.exe",
        windows + L"\\System32\\OneDriveSetup.exe"
    }};
    for (const std::wstring& candidate : candidates) {
        const DWORD attributes = GetFileAttributesW(candidate.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            return candidate;
        }
    }
    return {};
}

void DetectOneDriveClientState(AppState& state) {
    state.oneDriveAutoStart = DetectOneDriveAutoStart();
    state.oneDriveUninstaller = state.oneDriveClient.uninstallExecutable;
    if (state.oneDriveUninstaller.empty() && state.oneDriveClient.installed) {
        state.oneDriveUninstaller = DetectOneDriveUninstaller();
        state.oneDriveClient.uninstallExecutable = state.oneDriveUninstaller;
        state.oneDriveClient.uninstallArguments = L"/uninstall";
    }
    std::vector<std::wstring> roots;
    if (!state.oneDrive.path.empty()) roots.push_back(state.oneDrive.path);
    HKEY accounts = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\OneDrive\\Accounts", 0, KEY_READ, &accounts) == ERROR_SUCCESS) {
        for (DWORD index = 0;; ++index) {
            wchar_t name[256]; DWORD length = ARRAYSIZE(name);
            if (RegEnumKeyExW(accounts, index, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
            std::wstring path;
            if (ReadRegistryString(accounts, name, L"UserFolder", path) && !path.empty()) roots.push_back(path);
        }
        RegCloseKey(accounts);
    }
    const PersonalFolderUsage usage = DetectPersonalFoldersInRoots(roots);
    state.oneDrivePersonalFolders = usage.names;
    state.personalFolderScanComplete = usage.complete;
}

void DetectGoogleClientState(AppState& state, std::vector<std::wstring> roots) {
    if (!state.myDrivePath.empty()) roots.push_back(state.myDrivePath);
    state.googleRootsKnown = !roots.empty();
    state.googlePersonalFolders = DetectPersonalFoldersInRoots(roots);
}

AppState DetectState() {
    if (g_demoMode) {
        AppState demo;
        demo.myDrivePath = L"C:\\Users\\Example\\My Drive";
        demo.myDriveVisible = true;
        demo.myDriveSort = kCloudSortOrder;
        demo.oneDrive = {kOneDrivePersonalClsid, L"Personal account", L"C:\\Users\\Example\\OneDrive", true, true};
        demo.oneDriveFolderAvailable = true;
        demo.googleDriveLetter = L'G';
        demo.googleDriveVisible = false;
        demo.oneDriveAutoStart = true;
        demo.oneDriveUninstaller = L"C:\\Windows\\System32\\OneDriveSetup.exe";
        demo.personalFolderScanComplete = true;
        demo.oneDriveClient = {true, true, demo.oneDriveUninstaller, L"/uninstall"};
        demo.googleClient = {true, true, L"C:\\Program Files\\Google\\Drive File Stream\\130.0.2.0\\uninstall.exe", L""};
        demo.googleRootsKnown = true;
        if (g_fixture) {
            demo.oneDrive.label = L"Personal";
            demo.googlePersonalFolders.names = {L"Documents", L"Pictures"};
        } else if (!g_demoSafeOneDriveActions) {
            demo.oneDrivePersonalFolders = {L"Documents", L"Pictures"};
            demo.googlePersonalFolders.names = {L"Music"};
        }
        if (g_demoClientsMissing) {
            demo.oneDriveClient = {}; demo.googleClient = {};
            // Uninstall can leave both the account registration and local folder.
            demo.oneDrive.visible = false;
            demo.googleDriveLetter = 0;
            demo.oneDriveAutoStart = false;
            demo.oneDrivePersonalFolders.clear(); demo.googlePersonalFolders.names.clear();
        }
        if (g_demoClientUnknownRoots) {
            demo.oneDrive.path.clear();
            demo.oneDriveFolderAvailable = false;
            demo.personalFolderScanComplete = false;
            demo.googleRootsKnown = false;
            demo.googlePersonalFolders.complete = false;
        }
        return demo;
    }

    AppState state;
    state.myDrivePath = DetectMyDrivePath();
    const std::wstring classKey = L"Software\\Classes\\CLSID\\" + std::wstring(kMyDriveClsid);
    DWORD pinned = 0;
    ReadRegistryDword(HKEY_CURRENT_USER, classKey, L"System.IsPinnedToNameSpaceTree", pinned);
    ReadRegistryDword(HKEY_CURRENT_USER, classKey, L"SortOrderIndex", state.myDriveSort);
    const std::wstring namespaceKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Desktop\\NameSpace\\" +
                                      std::wstring(kMyDriveClsid);
    state.myDriveVisible = pinned != 0 && RegistryKeyExists(HKEY_CURRENT_USER, namespaceKey);
    state.oneDrive = DetectOneDrive();
    state.oneDriveFolderAvailable = PathIsDirectory(state.oneDrive.path);
    auto clients = cloudnav::DetectClientInstallations();
    state.oneDriveClient = std::move(clients[0]);
    state.googleClient = std::move(clients[1]);
    DetectOneDriveClientState(state);
    std::vector<std::wstring> googleRoots;
    DetectGoogleDriveRoot(state.googleDriveLetter, googleRoots);
    DetectGoogleClientState(state, std::move(googleRoots));
    if (state.googleDriveLetter) {
        DWORD noDrives = 0;
        ReadRegistryDword(HKEY_CURRENT_USER,
                          L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer",
                          L"NoDrives", noDrives);
        DWORD machineNoDrives = 0;
        ReadRegistryDword(HKEY_LOCAL_MACHINE,
                          L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer",
                          L"NoDrives", machineNoDrives);
        noDrives |= machineNoDrives;
        state.googleDriveVisible = cloudnav::IsDriveVisible(noDrives, state.googleDriveLetter);
    }
    return state;
}

std::wstring GoogleDriveLabel(const AppState& state) {
    if (!state.googleDriveLetter) {
        return L"Google Drive (not detected)";
    }
    std::wstring label = L"Google Drive — Drive ";
    label.push_back(state.googleDriveLetter);
    label += L":";
    return label;
}

std::wstring GoogleDriveDetail(const AppState& state) {
    if (!state.googleDriveLetter) {
        return state.googleClient.installed ? L"No mounted Google Drive volume. Start Google Drive or check its settings."
            : L"Google Drive is not installed; no virtual drive is available.";
    }
    return L"Show the virtual drive in File Explorer; files remain accessible when hidden.";
}

void ShowStatus(const std::wstring& message, bool error = false) {
    g_statusIsError = error;
    g_status = message;
    cloudnav::view::redraw(g_window);
}

std::wstring JoinFolderNames(const std::vector<std::wstring>& names) {
    std::wstring result;
    for (size_t index = 0; index < names.size(); ++index) {
        if (index > 0) {
            result += index + 1 == names.size() ? L" and " : L", ";
        }
        result += names[index];
    }
    return result;
}

void UpdateControlsFromState() {
    g_visibility = {g_state.myDriveVisible, g_state.googleDriveVisible, g_state.oneDrive.visible};
    cloudnav::view::redraw(g_window);
}

bool VisibilityPending() {
    return g_stateReady && (g_visibility[0] != g_state.myDriveVisible ||
        g_visibility[1] != g_state.googleDriveVisible || g_visibility[2] != g_state.oneDrive.visible);
}

bool VerifyOneDriveActionGuard() {
    if (!g_demoMode) {
        g_state = DetectState();
    }
    UpdateControlsFromState();
    if (!g_state.oneDriveClient.detectionComplete || !cloudnav::CanDetachOneDrive(
            g_state.oneDriveClient.installed, !g_state.oneDrive.path.empty(),
            g_state.personalFolderScanComplete,
            !g_state.oneDrivePersonalFolders.empty())) {
        const std::wstring message = !g_state.oneDrivePersonalFolders.empty()
            ? L"Action blocked: " + JoinFolderNames(g_state.oneDrivePersonalFolders) +
              L" still points to OneDrive. Move it first using Personal folders."
            : (g_state.oneDrive.detected
                ? L"CloudNav cannot reliably check all personal folders. Action blocked."
                : L"OneDrive is not detected on this PC.");
        MessageBoxW(g_window, message.c_str(), L"CloudNav — OneDrive",
                    MB_OK | MB_ICONWARNING);
        ShowStatus(L"OneDrive action blocked to protect personal folders.", true);
        return false;
    }
    return true;
}

void ToggleOneDriveStartup() {
    if (ClientBusy()) return;
    const bool enable = !g_state.oneDriveAutoStart;
    if (!enable && !VerifyOneDriveActionGuard()) return;
    if (g_demoMode) {
        g_state.oneDriveAutoStart = enable;
        ShowStatus(enable ? L"Test mode: startup enabled." : L"Test mode: startup disabled.");
        return;
    }
    const auto command = enable ? cloudnav::OneDriveStartupCommand() : L"";
    if (enable && command.empty()) {
        ShowStatus(L"Could not verify the installed OneDrive app.", true);
        return;
    }
    const wchar_t* key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    const auto result = enable ? WriteRegistryString(HKEY_CURRENT_USER,key,L"OneDrive",command)
        : DeleteRegistryValue(HKEY_CURRENT_USER,key,L"OneDrive");
    g_state.oneDriveAutoStart = DetectOneDriveAutoStart();
    const bool ok = result == ERROR_SUCCESS && g_state.oneDriveAutoStart == enable;
    ShowStatus(!ok ? L"Could not update OneDrive startup." : enable ?
        L"OneDrive will start at sign-in." : L"Startup disabled. OneDrive remains active for this session.", !ok);
}

bool LaunchClientProgram(cloudnav::CloudClient client, const std::wstring& executable,
                         const std::wstring& arguments, bool uninstall) {
    std::wstring error;
    // Hold the file against replacement between verification and process launch.
    HANDLE locked = CreateFileW(executable.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (locked == INVALID_HANDLE_VALUE) { ShowStatus(L"Unable to open the client setup program.", true); return false; }
    const bool trusted = cloudnav::VerifyClientPublisher(executable, client, error);
    SHELLEXECUTEINFOW execute = {sizeof(execute)};
    execute.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    execute.hwnd = g_window;
    execute.lpVerb = uninstall ? L"runas" : L"open";
    execute.lpFile = executable.c_str();
    execute.lpParameters = arguments.empty() ? nullptr : arguments.c_str();
    execute.nShow = SW_SHOWNORMAL;
    const bool launched = trusted && ShellExecuteExW(&execute);
    const DWORD launchError = GetLastError();
    CloseHandle(locked);
    if (!launched) {
        ShowStatus(trusted ? (launchError == ERROR_CANCELLED ? L"Setup cancelled. No installation change confirmed." :
            L"Unable to start setup: " + FormatWindowsError(launchError)) : error, true);
        return false;
    }
    g_activeClient = client;
    g_clientProcess = execute.hProcess;
    if (g_clientProcess) SetTimer(g_window, kClientProcessTimer, 1000, nullptr);
    ShowStatus(std::wstring(cloudnav::ClientName(client)) + (uninstall ? L" uninstaller opened. Follow its instructions." : L" installer opened. Follow its instructions, then sign in."));
    UpdateControlsFromState();
    return true;
}

void InstallClient(cloudnav::CloudClient client) {
    if (g_clientDownloading && client == g_activeClient) {
        g_cancelClientDownload = true;
        ShowStatus(L"Cancelling download…");
        return;
    }
    if (ClientBusy()) return;
    if (!g_demoMode) g_state = DetectState();
    const auto& info = client == cloudnav::CloudClient::OneDrive ? g_state.oneDriveClient : g_state.googleClient;
    UpdateControlsFromState();
    if (!cloudnav::AvailableClientActions(info, false, false, false, false).install) {
        ShowStatus(info.installed ? L"This client is already installed." : L"Unable to determine whether the client is installed.", true);
        return;
    }
    const std::wstring name = cloudnav::ClientName(client);
    if (!cloudnav::ui::Confirm(g_window, (L"CloudNav — install " + name).c_str(), (L"Install " + name + L" on this PC?").c_str(),
        L"CloudNav will download the official installer and verify its publisher signature. Follow the setup instructions; Windows may request administrator approval. Sign in to your account after installation.",
        (L"Install " + name).c_str())) { ShowStatus(name + L" installation cancelled."); return; }
    if (!g_demoMode) {
        const auto current = cloudnav::DetectClientInstallation(client);
        if (current.installed || !current.detectionComplete) { g_state = DetectState(); UpdateControlsFromState(); ShowStatus(L"Client status changed. Review it before installing.", true); return; }
    }
    if (g_demoMode) {
        if (g_demoClientFailure) { ShowStatus(L"Test mode: installer download failed. Nothing was launched.", true); return; }
        auto& simulated = client == cloudnav::CloudClient::OneDrive ? g_state.oneDriveClient : g_state.googleClient;
        simulated = {true, true, L"C:\\Example\\setup.exe", L"/uninstall"};
        UpdateControlsFromState();
        ShowStatus(L"Test mode: " + name + L" installation simulated.");
        return;
    }
    g_activeClient = client;
    g_clientDownloading = true;
    g_cancelClientDownload = false;
    UpdateControlsFromState();
    ShowStatus(L"Downloading the official " + name + L" installer…");
    try {
        g_clientDownloadThread = std::thread([client, owner = g_window] {
            auto result = std::make_unique<ClientDownloadResult>();
            try { cloudnav::DownloadClientInstaller(client, g_cancelClientDownload, result->path, result->error); }
            catch (...) { result->error = L"Unable to prepare the installer."; cloudnav::RemoveClientDownload(result->path); result->path.clear(); }
            if (PostMessageW(owner, WM_CLIENT_DOWNLOAD, 0, reinterpret_cast<LPARAM>(result.get()))) result.release();
            else cloudnav::RemoveClientDownload(result->path);
        });
    } catch (...) {
        g_clientDownloading = false;
        UpdateControlsFromState();
        ShowStatus(L"Unable to start the installer download.", true);
    }
}

bool VerifyGoogleActionGuard() {
    if (!g_demoMode) g_state = DetectState();
    UpdateControlsFromState();
    const auto actions = cloudnav::AvailableClientActions(g_state.googleClient, g_state.googleRootsKnown,
        g_state.googlePersonalFolders.complete, !g_state.googlePersonalFolders.names.empty(), ClientBusy());
    if (actions.uninstall) return true;
    MessageBoxW(g_window, L"Google Drive removal is blocked. Review the client status and move any personal folders that still use Google Drive before trying again.",
        L"CloudNav — Google Drive", MB_OK | MB_ICONWARNING);
    ShowStatus(L"Google Drive uninstall blocked to protect personal folders.", true);
    return false;
}

void UninstallGoogleDrive() {
    if (ClientBusy() || !VerifyGoogleActionGuard()) return;
    if (!cloudnav::ui::Confirm(g_window, L"CloudNav — uninstall Google Drive", L"Uninstall Google Drive from this PC?",
        L"The six managed personal folders do not use the detected Google Drive locations. Other synced or backed-up folders have not been checked.\n\n"
        L"Make sure Google Drive has finished syncing. Streamed files will no longer be available through its virtual drive. Cloud files remain accessible at drive.google.com.",
        L"Uninstall Google Drive", true)) { ShowStatus(L"Google Drive uninstall cancelled."); return; }
    if (!VerifyGoogleActionGuard()) return;
    if (g_demoMode) {
        g_state.googleClient = {};
        UpdateControlsFromState();
        ShowStatus(L"Test mode: Google Drive uninstall simulated.");
        return;
    }
    LaunchClientProgram(cloudnav::CloudClient::GoogleDrive, g_state.googleClient.uninstallExecutable,
                        g_state.googleClient.uninstallArguments, true);
}

void UninstallOneDrive() {
    if (ClientBusy()) return;
    if (!VerifyOneDriveActionGuard()) {
        return;
    }
    if (g_state.oneDriveUninstaller.empty()) {
        ShowStatus(L"OneDrive uninstaller not found.", true);
        return;
    }
    const bool confirmation = cloudnav::ui::Confirm(
        g_window, L"CloudNav — uninstall OneDrive", L"Uninstall the OneDrive client from this PC?",
        L""
        L"CloudNav has checked that Desktop, Documents, Pictures, Downloads, Music, and Videos "
        L"do not point to OneDrive. Other synchronized folders have not been checked.\n\n"
        L"Before continuing, make sure OneDrive says Up to date. Files stored "
        L"in the cloud will not be deleted; online-only files will remain "
        L"accessible on OneDrive.com.",
        L"Uninstall OneDrive", true);
    if (!confirmation) {
        ShowStatus(L"OneDrive uninstall cancelled.");
        return;
    }
    if (g_demoMode) {
        g_state.oneDriveClient = {};
        g_state.oneDriveAutoStart = false;
        UpdateControlsFromState();
        ShowStatus(L"Test mode: OneDrive uninstall simulated.");
        return;
    }
    if (!VerifyOneDriveActionGuard()) return;
    LaunchClientProgram(cloudnav::CloudClient::OneDrive, g_state.oneDriveClient.uninstallExecutable,
                        g_state.oneDriveClient.uninstallArguments, true);
}

bool WriteMyDriveClass(const std::wstring& classRoot, bool show, const std::wstring& path,
                       std::wstring& error) {
    const std::wstring classKey = classRoot + L"\\" + kMyDriveClsid;

    std::wstring icon = L"C:\\Program Files\\Google\\Drive File Stream\\drive_fs.ico";
    if (GetFileAttributesW(icon.c_str()) == INVALID_FILE_ATTRIBUTES) {
        icon = L"%SystemRoot%\\System32\\imageres.dll,-1043";
    }

    struct StringValue { std::wstring key; const wchar_t* name; std::wstring value; DWORD type; };
    const std::vector<StringValue> strings = {
        {classKey, nullptr, L"My Drive", REG_SZ},
        {classKey + L"\\DefaultIcon", nullptr, icon, REG_EXPAND_SZ},
        {classKey + L"\\InProcServer32", nullptr, L"%SystemRoot%\\System32\\shell32.dll", REG_EXPAND_SZ},
        {classKey + L"\\Instance", L"CLSID", kFolderInstanceClsid, REG_SZ},
        {classKey + L"\\Instance\\InitPropertyBag", L"TargetFolderPath", path, REG_EXPAND_SZ}
    };
    for (const auto& item : strings) {
        const LSTATUS status = WriteRegistryString(HKEY_USERS, item.key, item.name, item.value, item.type);
        if (status != ERROR_SUCCESS) {
            error = FormatWindowsError(status);
            return false;
        }
    }
    struct DwordValue { std::wstring key; const wchar_t* name; DWORD value; };
    const std::vector<DwordValue> dwords = {
        {classKey, L"System.IsPinnedToNameSpaceTree", show ? 1UL : 0UL},
        {classKey, L"SortOrderIndex", kCloudSortOrder},
        {classKey, L"CloudNav.UserRegistrationVersion", 1},
        {classKey + L"\\Instance\\InitPropertyBag", L"Attributes", 0x11},
        {classKey + L"\\ShellFolder", L"FolderValueFlags", 0x28},
        {classKey + L"\\ShellFolder", L"Attributes", show ? 0xF080004DUL : 0xF090004DUL}
    };
    for (const auto& item : dwords) {
        const LSTATUS status = WriteRegistryDword(HKEY_USERS, item.key, item.name, item.value);
        if (status != ERROR_SUCCESS) {
            error = FormatWindowsError(status);
            return false;
        }
    }
    return true;
}

bool ConfigureMyDriveForUser(const std::wstring& userSid, bool show, const std::wstring& requestedPath, std::wstring& error) {
    if (userSid.empty()) { error = L"Unable to identify the Windows user."; return false; }
    std::wstring registered, saved;
    ReadRegistryString(HKEY_USERS, userSid + L"\\Software\\Classes\\CLSID\\" + kMyDriveClsid +
        L"\\Instance\\InitPropertyBag", L"TargetFolderPath", registered);
    ReadRegistryString(HKEY_USERS, userSid + L"\\Software\\CloudNav", L"MyDrivePath", saved);
    const auto path = cloudnav::SelectMyDriveTarget(registered, saved,
        requestedPath.empty() ? std::vector<std::wstring>{} : std::vector<std::wstring>{requestedPath});
    if (show && !PathIsDirectory(path)) {
        error = L"The selected My Drive folder does not exist.";
        return false;
    }
    if (!WriteMyDriveClass(userSid + L"\\Software\\Classes\\CLSID", show, path, error) ||
        !WriteMyDriveClass(userSid + L"\\Software\\Classes\\Wow6432Node\\CLSID", show, path, error)) {
        return false;
    }

    const std::wstring namespaceKey =
        userSid + L"\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Desktop\\NameSpace\\" +
        std::wstring(kMyDriveClsid);
    if (show) {
        const LSTATUS status = WriteRegistryString(HKEY_USERS, namespaceKey, nullptr, L"My Drive");
        if (status != ERROR_SUCCESS) {
            error = FormatWindowsError(status);
            return false;
        }
    } else {
        const LSTATUS status = RegDeleteTreeW(HKEY_USERS, namespaceKey.c_str());
        if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND) {
            error = FormatWindowsError(status);
            return false;
        }
    }
    if (!path.empty()) {
        const auto status = WriteRegistryString(HKEY_USERS, userSid + L"\\Software\\CloudNav", L"MyDrivePath", path);
        if (status != ERROR_SUCCESS) { error = FormatWindowsError(status); return false; }
    }
    return true;
}

bool MigrateMyDriveForUser(const std::wstring& userSid, std::wstring& error) {
    const auto relative = L"Software\\Classes\\CLSID\\" + std::wstring(kMyDriveClsid);
    if (!RegistryKeyExists(HKEY_LOCAL_MACHINE, relative) &&
        !RegistryKeyExists(HKEY_LOCAL_MACHINE, L"Software\\Classes\\Wow6432Node\\CLSID\\" + std::wstring(kMyDriveClsid))) return true;
    DWORD version = 0;
    if (ReadRegistryDword(HKEY_USERS, userSid + L"\\" + relative, L"CloudNav.UserRegistrationVersion", version) && version == 1) return true;
    std::wstring ownedPath;
    ReadRegistryString(HKEY_USERS, userSid + L"\\" + relative + L"\\Instance\\InitPropertyBag", L"TargetFolderPath", ownedPath);
    if (ownedPath.empty()) ReadRegistryString(HKEY_USERS, userSid + L"\\Software\\CloudNav", L"MyDrivePath", ownedPath);
    // Mask the inherited machine registration in THIS user's merged classes.
    // Never import its target: it may point into a different Windows profile.
    // Other users keep their own registrations and migrate at their next launch.
    return ConfigureMyDriveForUser(userSid, false, ownedPath, error);
}

bool IsAdministrator() {
    BOOL isAdmin = FALSE;
    PSID administrators = nullptr;
    SID_IDENTIFIER_AUTHORITY ntAuthority = SECURITY_NT_AUTHORITY;
    if (AllocateAndInitializeSid(&ntAuthority, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                 DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0,
                                 &administrators)) {
        CheckTokenMembership(nullptr, administrators, &isAdmin);
        FreeSid(administrators);
    }
    return isAdmin == TRUE;
}

std::wstring GetCurrentUserSid() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return {};
    }
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<BYTE> buffer(size);
    if (!size || !GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
        CloseHandle(token);
        return {};
    }
    CloseHandle(token);
    const auto* tokenUser = reinterpret_cast<const TOKEN_USER*>(buffer.data());
    wchar_t* sidText = nullptr;
    if (!ConvertSidToStringSidW(tokenUser->User.Sid, &sidText) || !sidText) {
        return {};
    }
    const std::wstring result = sidText;
    LocalFree(sidText);
    return result;
}

bool SetOneDriveVisibleForUser(const std::wstring& userSid, const std::wstring& clsid,
                               bool visible, std::wstring& error) {
    if (clsid.empty()) {
        return true;
    }
    const std::wstring userSoftwareRoot = userSid + L"\\Software\\";
    const std::wstring classKey = userSoftwareRoot + L"Classes\\CLSID\\" + clsid;
    if (!RegistryKeyExists(HKEY_USERS, classKey)) {
        error = L"The current user cannot change this PC's OneDrive entry.";
        return false;
    }
    const LSTATUS status = WriteRegistryDword(HKEY_USERS, classKey,
                                              L"System.IsPinnedToNameSpaceTree", visible ? 1 : 0);
    if (status != ERROR_SUCCESS) {
        error = FormatWindowsError(status);
        return false;
    }
    const std::wstring wowKey = userSoftwareRoot + L"Classes\\Wow6432Node\\CLSID\\" + clsid;
    if (RegistryKeyExists(HKEY_USERS, wowKey)) {
        const LSTATUS wowStatus = WriteRegistryDword(
            HKEY_USERS, wowKey, L"System.IsPinnedToNameSpaceTree", visible ? 1 : 0);
        if (wowStatus != ERROR_SUCCESS) {
            error = FormatWindowsError(wowStatus);
            return false;
        }
    }

    const std::wstring namespaceKey = userSid + L"\\" + OneDriveNamespaceKey(clsid);
    if (visible) {
        std::wstring label;
        ReadRegistryString(HKEY_USERS, classKey, nullptr, label);
        if (label.empty()) {
            label = L"OneDrive";
        }
        const LSTATUS namespaceStatus = WriteRegistryString(
            HKEY_USERS, namespaceKey, nullptr, label);
        if (namespaceStatus != ERROR_SUCCESS) {
            error = FormatWindowsError(namespaceStatus);
            return false;
        }
    } else {
        const LSTATUS namespaceStatus = RegDeleteTreeW(HKEY_USERS, namespaceKey.c_str());
        if (namespaceStatus != ERROR_SUCCESS &&
            namespaceStatus != ERROR_FILE_NOT_FOUND &&
            namespaceStatus != ERROR_PATH_NOT_FOUND) {
            error = FormatWindowsError(namespaceStatus);
            return false;
        }
    }
    return true;
}

bool SetGoogleDriveVisibleForUser(const std::wstring& userSid, wchar_t letter, bool visible,
                                  std::wstring& error) {
    if (!letter) {
        return true;
    }
    const std::wstring policyKey = userSid +
        L"\\Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer";
    DWORD current = 0;
    ReadRegistryDword(HKEY_USERS, policyKey, L"NoDrives", current);
    const DWORD updated = cloudnav::SetDriveVisible(current, letter, visible);
    LSTATUS status = updated == 0
        ? DeleteRegistryValue(HKEY_USERS, policyKey, L"NoDrives")
        : WriteRegistryDword(HKEY_USERS, policyKey, L"NoDrives", updated);
    if (status != ERROR_SUCCESS) {
        error = FormatWindowsError(status);
        return false;
    }

    return true;
}

bool ConfigureAllElevated(bool showMyDrive, const std::wstring& myDrivePath,
                          bool showOneDrive, const std::wstring& oneDriveClsid,
                          bool showGoogleDrive, wchar_t googleDriveLetter,
                          const std::wstring& userSid, std::wstring& error) {
    if (!ConfigureMyDriveForUser(userSid, showMyDrive, myDrivePath, error)) {
        return false;
    }
    const std::wstring hideDesktopKey = userSid +
        L"\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\NewStartPanel";
    WriteRegistryDword(HKEY_USERS, hideDesktopKey, kMyDriveClsid, 1);
    return SetOneDriveVisibleForUser(userSid, oneDriveClsid, showOneDrive, error) &&
           SetGoogleDriveVisibleForUser(userSid, googleDriveLetter, showGoogleDrive, error);
}

bool RunElevatedApply(bool showMyDrive, const std::wstring& myDrivePath,
                      bool showOneDrive, const std::wstring& oneDriveClsid,
                      bool showGoogleDrive, wchar_t googleDriveLetter,
                      std::wstring& error) {
    const std::wstring userSid = GetCurrentUserSid();
    if (userSid.empty()) {
        error = L"Unable to identify the current Windows user.";
        return false;
    }
    if (IsAdministrator()) {
        return ConfigureAllElevated(showMyDrive, myDrivePath, showOneDrive, oneDriveClsid,
                                    showGoogleDrive, googleDriveLetter, userSid, error);
    }

    const std::wstring executable = GetModulePath();
    std::wstring parameters = L"--elevated-apply ";
    parameters += showMyDrive ? L"1 " : L"0 ";
    parameters += cloudnav::QuoteArgument(myDrivePath) + L" ";
    parameters += showOneDrive ? L"1 " : L"0 ";
    parameters += cloudnav::QuoteArgument(oneDriveClsid) + L" ";
    parameters += showGoogleDrive ? L"1 " : L"0 ";
    parameters += std::to_wstring(static_cast<unsigned int>(googleDriveLetter)) + L" ";
    parameters += cloudnav::QuoteArgument(userSid);

    SHELLEXECUTEINFOW execute = {sizeof(execute)};
    execute.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    execute.hwnd = g_window;
    execute.lpVerb = L"runas";
    execute.lpFile = executable.c_str();
    execute.lpParameters = parameters.c_str();
    execute.nShow = SW_HIDE;
    if (!ShellExecuteExW(&execute)) {
        const DWORD code = GetLastError();
        error = code == ERROR_CANCELLED
            ? L"Administrator approval cancelled. Nothing was changed."
            : FormatWindowsError(code);
        return false;
    }
    WaitForSingleObject(execute.hProcess, INFINITE);
    DWORD exitCode = ERROR_GEN_FAILURE;
    GetExitCodeProcess(execute.hProcess, &exitCode);
    CloseHandle(execute.hProcess);
    if (exitCode != ERROR_SUCCESS) {
        error = L"Configuration failed (code " + std::to_wstring(exitCode) + L").";
        return false;
    }
    return true;
}

void NotifyShell() {
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSH, nullptr, nullptr);
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                        reinterpret_cast<LPARAM>(L"Policy"), SMTO_ABORTIFHUNG, 2000, nullptr);
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                        reinterpret_cast<LPARAM>(L"ShellState"), SMTO_ABORTIFHUNG, 2000, nullptr);
}

bool RestartExplorer() {
    DWORD currentSession = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &currentSession);
    std::vector<HANDLE> processes;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W entry = {sizeof(entry)};
        if (Process32FirstW(snapshot, &entry)) {
            do {
                if (_wcsicmp(entry.szExeFile, L"explorer.exe") != 0) {
                    continue;
                }
                DWORD session = 0;
                if (!ProcessIdToSessionId(entry.th32ProcessID, &session) || session != currentSession) {
                    continue;
                }
                HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, entry.th32ProcessID);
                if (process && TerminateProcess(process, 0)) {
                    processes.push_back(process);
                } else if (process) {
                    CloseHandle(process);
                }
            } while (Process32NextW(snapshot, &entry));
        }
        CloseHandle(snapshot);
    }
    for (HANDLE process : processes) {
        WaitForSingleObject(process, 2500);
        CloseHandle(process);
    }
    for (int attempt = 0; attempt < 40; ++attempt) {
        if (FindWindowW(L"Shell_TrayWnd", nullptr)) {
            return true;
        }
        Sleep(100);
    }
    return reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", L"explorer.exe", nullptr, nullptr,
                                                   SW_SHOWNORMAL)) > 32;
}

void StartStateWork(std::function<void(StateResult&)> operation = {}, const wchar_t* status = L"Checking this PC…") {
    if (ClientBusy()) return;
    if (g_stateThread.joinable()) g_stateThread.join();
    g_stateBusy = true;
    UpdateControlsFromState();
    ShowStatus(status);
    const HWND window = g_window;
    g_stateThread = std::thread([window, operation = std::move(operation)] {
        auto result = std::make_unique<StateResult>();
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        try {
            if (FAILED(com)) throw std::runtime_error("COM initialization failed");
            if (g_demoSlowDetection) Sleep(2000);
            if (operation) operation(*result);
            result->state = DetectState();
            result->activity = cloudnav::ReadActivity(g_demoMode);
            result->available = true;
            if (result->message.empty()) result->message = L"Status refreshed from this PC.";
        } catch (...) { result->error = true; result->message = L"Unable to check this PC. Try Refresh again."; }
        if (SUCCEEDED(com)) CoUninitialize();
        if (PostMessageW(window, WM_STATE_COMPLETE, 0, reinterpret_cast<LPARAM>(result.get()))) result.release();
    });
}

void ApplySelections() {
    if (!VisibilityPending() || ClientBusy()) return;
    const auto [showMyDrive,showGoogleDrive,showOneDrive] = g_visibility;
    if (showMyDrive && !g_state.myDriveVisible && g_state.myDrivePath.empty()) {
        ShowStatus(L"My Drive folder is unavailable. Start Google Drive, then Refresh.", true);
        return;
    }
    if (showOneDrive && !g_state.oneDrive.visible && !cloudnav::IsCloudNavigationAvailable(
        g_state.oneDriveClient.installed, g_state.oneDriveClient.detectionComplete,
        g_state.oneDrive.detected, g_state.oneDriveFolderAvailable)) {
        ShowStatus(L"OneDrive is unavailable. Refresh after installing the client and connecting an account.", true);
        return;
    }
    if (g_demoMode) {
        g_state.myDriveVisible = showMyDrive;
        g_state.oneDrive.visible = showOneDrive;
        g_state.googleDriveVisible = showGoogleDrive;
        UpdateControlsFromState();
        ShowStatus(L"Test mode: visibility changes simulated successfully.");
        return;
    }

    const auto myDrivePath = g_state.myDrivePath;
    const auto oneDriveClsid = g_state.oneDrive.detected && showOneDrive != g_state.oneDrive.visible ? g_state.oneDrive.clsid : L"";
    const auto letter = g_state.googleDriveLetter;
    StartStateWork([=](StateResult& result) {
        if (!RunElevatedApply(showMyDrive, myDrivePath, showOneDrive, oneDriveClsid, showGoogleDrive, letter, result.message)) {
            result.error = true;
            return;
        }
        NotifyShell();
        const bool restarted = RestartExplorer();
        result.message = restarted ? L"Applied. File Explorer was restarted." : L"Applied. Reopen File Explorer to see the result.";
        result.error = !restarted;
    }, L"Applying changes…");
}

void RefreshState() {
    if (!g_demoMode || g_demoSlowDetection) { StartStateWork(); return; }
    UpdateControlsFromState();
    ShowStatus(L"Status refreshed from this PC.");
}

#include "home_view.h"

void DrawWindow(HWND window,HDC dc) {
    paintWindow(window, dc, g_tab, [](Tab tab){ Navigate(tab); }, [](Canvas& c) {
        if (g_history) History(c);
        else if (g_page) g_page->paint(c);
        else if (g_tab == Tab::Sync) LiveSync(c);
        else if (g_tab == Tab::Settings) Settings(c);
        else Dashboard(c);
    });
}

void CheckActivity() {
    if (g_demoMode || !g_stateReady || ClientBusy() || g_activityThread.joinable()) return;
    g_activityThread=std::thread([window=g_window] {
        auto updated=std::make_unique<cloudnav::DashboardActivity>(cloudnav::ReadActivity(false));
        if (PostMessageW(window,WM_ACTIVITY,0,reinterpret_cast<LPARAM>(updated.get()))) updated.release();
    });
}

void ShowCloudNav(HWND window) {
    ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(GetLastActivePopup(window));
    CheckActivity();
}

void AddTrayIcon(HWND window) {
    if ((g_demoMode && !g_demoTray) || g_quitting) return;
    g_tray.hWnd = window;
    g_tray.uID = 1;
    g_tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    g_tray.uCallbackMessage = WM_CLOUDNAV_TRAY;
    g_tray.hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(window, GCLP_HICONSM));
    wcscpy_s(g_tray.szTip, kAppName);
    if (Shell_NotifyIconW(NIM_ADD, &g_tray)) {
        g_tray.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &g_tray);
    } else if (!Shell_NotifyIconW(NIM_MODIFY, &g_tray)) {
        g_tray.hWnd = nullptr;
    }
}

void TrayMenu(HWND window, POINT point) {
    const HMENU menu = CreatePopupMenu();
    if (!menu) return;
    MENUINFO style{sizeof(style)};
    style.fMask = MIM_STYLE;
    style.dwStyle = MNS_NOCHECK;
    SetMenuInfo(menu, &style);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_OPEN, L"Open CloudNav");
    SetMenuDefaultItem(menu, IDM_TRAY_OPEN, FALSE);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_QUIT, L"Quit");
    MONITORINFO monitor{sizeof(monitor)};
    if (GetMonitorInfoW(MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST), &monitor) && point.y >= monitor.rcWork.bottom)
        point.y = monitor.rcWork.bottom - 4;
    SetForegroundWindow(window);
    TrackPopupMenu(menu, TPM_RIGHTALIGN | TPM_BOTTOMALIGN | TPM_RIGHTBUTTON, point.x, point.y, 0, window, nullptr);
    PostMessageW(window, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    LRESULT resultCode=0;
    if (surfaceMessage(window,message,wParam,lParam,resultCode)) return resultCode;
    static const UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (taskbarCreated && message == taskbarCreated) {
        AddTrayIcon(window);
        if (!g_tray.hWnd && !g_quitting && !IsWindowVisible(window)) ShowCloudNav(window);
        return 0;
    }
    switch (message) {
    case WM_CLOUDNAV_TRAY:
        if (LOWORD(lParam) == NIN_SELECT || LOWORD(lParam) == NIN_KEYSELECT || lParam == WM_LBUTTONUP)
            ShowCloudNav(window);
        else if (LOWORD(lParam) == WM_CONTEXTMENU || lParam == WM_RBUTTONUP) {
            POINT point{GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)};
            if (lParam == WM_RBUTTONUP || (point.x == -1 && point.y == -1)) GetCursorPos(&point);
            TrayMenu(window, point);
        }
        return 0;
    case WM_COMMAND:
        if (LOWORD(wParam) == IDM_TRAY_OPEN) {
            ShowCloudNav(window);
            return 0;
        }
        if (LOWORD(wParam) == IDM_TRAY_QUIT && !g_quitting) {
            if (!IsWindowEnabled(window)) { ShowCloudNav(window); return 0; }
            if (g_page && g_page->syncing()) {
                const bool hidden = !IsWindowVisible(window);
                ShowCloudNav(window);
                if (!cloudnav::ui::Confirm(window, L"CloudNav — quit", L"Stop the current sync and quit?",
                    L"Files already copied will be kept. Choose Cancel to keep syncing.", L"Stop sync and quit", true)) {
                    if (hidden && g_tray.hWnd) ShowWindow(window, SW_HIDE);
                    return 0;
                }
            }
            // Worker completion posts WM_CLOSE again after a graceful cancellation.
            g_quitting = true;
            PostMessageW(window, WM_CLOSE, 0, 0);
            return 0;
        }
        break;
    case WM_OPEN_FOLDERS:
        if (g_handoff) Navigate(Tab::Folders,Remedy::None,&*g_handoff);
        return 0;
    case WM_REFRESH_STATE:
        RefreshState();
        return 0;
    case WM_ACTIVITY: {
        std::unique_ptr<cloudnav::DashboardActivity> result(reinterpret_cast<cloudnav::DashboardActivity*>(lParam));
        if (g_activityThread.joinable()) g_activityThread.join();
        if (!g_stateBusy) ShowActivity(std::move(*result),false);
        redraw(window);
        if (g_closeAfterState) PostMessageW(window,WM_CLOSE,0,0);
        return 0;
    }
    case WM_STATE_COMPLETE: {
        std::unique_ptr<StateResult> result(reinterpret_cast<StateResult*>(lParam));
        if (g_stateThread.joinable()) g_stateThread.join();
        g_stateBusy = false;
        if (result->available) {
            const bool first = !g_stateReady;
            g_state = std::move(result->state);
            g_stateReady = true;
            ShowActivity(std::move(result->activity),first);
        }
        UpdateControlsFromState();
        ShowStatus(result->message, result->error);
        if (g_closeAfterState) PostMessageW(window, WM_CLOSE, 0, 0);
        else if (g_pendingTab && g_stateReady) {
            const auto target=*g_pendingTab;
            Navigate(target,Remedy::None,g_handoff ? &*g_handoff : nullptr);
        }
        return 0;
    }
    case WM_CLIENT_DOWNLOAD: {
        std::unique_ptr<ClientDownloadResult> result(reinterpret_cast<ClientDownloadResult*>(lParam));
        if (g_clientDownloadThread.joinable()) g_clientDownloadThread.join();
        g_clientDownloading = false;
        if (g_closeAfterDownload || g_cancelClientDownload) {
            cloudnav::RemoveClientDownload(result->path);
            UpdateControlsFromState();
            ShowStatus(L"Download cancelled. Nothing was launched.");
            if (g_closeAfterDownload) PostMessageW(window, WM_CLOSE, 0, 0);
            return 0;
        }
        UpdateControlsFromState();
        if (!result->error.empty() || result->path.empty()) { ShowStatus(result->error.empty() ? L"Installer download failed." : result->error, true); return 0; }
        if (LaunchClientProgram(g_activeClient, result->path, L"", false)) g_downloadedInstaller = result->path;
        else cloudnav::RemoveClientDownload(result->path);
        return 0;
    }
    case WM_TIMER:
        if (wParam==kActivityTimer) {
            if (IsWindowVisible(window) && (g_tab==Tab::Dashboard || g_tab==Tab::Sync || g_history)) CheckActivity();
            return 0;
        }
        if (wParam == kClientProcessTimer && g_clientProcess && WaitForSingleObject(g_clientProcess, 0) == WAIT_OBJECT_0) {
            DWORD exitCode = 0; GetExitCodeProcess(g_clientProcess, &exitCode);
            CloseHandle(g_clientProcess); g_clientProcess = nullptr;
            KillTimer(window, kClientProcessTimer);
            cloudnav::RemoveClientDownload(g_downloadedInstaller); g_downloadedInstaller.clear();
            StartStateWork([exitCode](StateResult& result) {
                result.message = L"Setup exited (code " + std::to_wstring(exitCode) + L"). Status refreshed; refresh again if setup is still open.";
                result.error = exitCode != 0;
            });
            return 0;
        }
        break;
    case WM_CREATE:
        g_window=window;
        AddTrayIcon(window);
        UpdateControlsFromState();
        if (!g_demoMode) SetTimer(window,kActivityTimer,5000,nullptr);
        return 0;
    case WM_GETMINMAXINFO: {
        auto* mmi=reinterpret_cast<MINMAXINFO*>(lParam);
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST),&mi)) {
            mmi->ptMaxPosition={mi.rcWork.left-mi.rcMonitor.left,mi.rcWork.top-mi.rcMonitor.top};
            mmi->ptMaxSize={mi.rcWork.right-mi.rcWork.left,mi.rcWork.bottom-mi.rcWork.top};
            mmi->ptMinTrackSize={(std::min)(850L,mmi->ptMaxSize.x),(std::min)(567L,mmi->ptMaxSize.y)};
        }
        return 0;
    }
    case WM_DPICHANGED: {
        const RECT& r=*reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(window,nullptr,r.left,r.top,r.right-r.left,r.bottom-r.top,SWP_NOZORDER|SWP_NOACTIVATE);
        return 0;
    }
    case WM_EXITSIZEMOVE:
        SaveWindowPosition(window);
        return 0;
    case WM_MOUSEWHEEL: {
        static int accumulated=0;
        accumulated-=GET_WHEEL_DELTA_WPARAM(wParam)*3;
        const int rows=accumulated/WHEEL_DELTA;
        accumulated%=WHEEL_DELTA;
        if (!rows) return 0;
        if (ScrollActivityFiles(rows)) return 0;
        if (g_history) ScrollHistory(rows);
        else if (g_page) g_page->scroll(rows);
        redraw(window);
        return 0;
    }
    case WM_KEYDOWN:
        if (KeyActivityFiles(static_cast<UINT>(wParam))) return 0;
        if (g_history) {
            if (wParam==VK_ESCAPE) { g_history=false; g_expanded=-2; g_technical=false; }
            else if (wParam==VK_NEXT || wParam==VK_DOWN) ScrollHistory(1);
            else if (wParam==VK_PRIOR || wParam==VK_UP) ScrollHistory(-1);
        } else if (wParam==VK_F5 && !g_page) RefreshState();
        else if (g_page) g_page->key(static_cast<UINT>(wParam));
        redraw(window);
        return 0;
    case WM_CLOSE:
        if (!g_quitting && (!g_demoMode || g_demoTray)) {
            if (!g_tray.hWnd) AddTrayIcon(window);
            if (g_tray.hWnd) {
                ShowWindow(window, SW_HIDE);
                return 0;
            }
            if (g_page && g_page->syncing()) {
                ShowWindow(window, SW_MINIMIZE);
                return 0;
            }
        }
        if (g_page && !g_page->close()) return 0;
        if (g_stateBusy || g_activityThread.joinable()) {
            g_closeAfterState = true;
            ShowStatus(L"Finishing the current system check before closing…");
            return 0;
        }
        if (g_clientDownloading) {
            g_closeAfterDownload = true;
            g_cancelClientDownload = true;
            ShowStatus(L"Cancelling download before closing…");
            return 0;
        }
        SaveWindowPosition(window);
        clearActions();
        g_page.reset();
        DestroyWindow(window);
        return 0;
    case WM_PRINTCLIENT:
        DrawWindow(window,reinterpret_cast<HDC>(wParam));
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint = {};
        const HDC dc=BeginPaint(window,&paint);
        DrawWindow(window,dc);
        EndPaint(window,&paint);
        return 0;
    }
    case WM_DESTROY:
        if (g_tray.hWnd) Shell_NotifyIconW(NIM_DELETE, &g_tray);
        if (g_clientProcess) { CloseHandle(g_clientProcess); g_clientProcess = nullptr; }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window,message,wParam,lParam);
}

int RunElevatedHelper(int argumentCount, wchar_t** arguments) {
    if (argumentCount < 9 || !EqualsInsensitive(arguments[1], L"--elevated-apply")) {
        return ERROR_INVALID_PARAMETER;
    }
    if (!IsAdministrator()) {
        return ERROR_ACCESS_DENIED;
    }
    const bool showMyDrive = wcstol(arguments[2], nullptr, 10) != 0;
    const std::wstring myDrivePath = arguments[3];
    const bool showOneDrive = wcstol(arguments[4], nullptr, 10) != 0;
    const std::wstring oneDriveClsid = arguments[5];
    const bool showGoogleDrive = wcstol(arguments[6], nullptr, 10) != 0;
    const wchar_t googleDriveLetter = static_cast<wchar_t>(wcstoul(arguments[7], nullptr, 10));
    const std::wstring userSid = arguments[8];
    std::wstring error;
    return ConfigureAllElevated(showMyDrive, myDrivePath, showOneDrive, oneDriveClsid,
                                showGoogleDrive, googleDriveLetter, userSid, error)
        ? ERROR_SUCCESS
        : ERROR_WRITE_FAULT;
}

#include "../tests/UserNavigationScenario.h"

}  // namespace

namespace cloudnav::view {
void openHistory(HWND owner) {
    g_history=true;
    g_historyOffset=0;
    g_expanded=-1;
    g_technical=false;
    CheckActivity();
    redraw(owner);
}
void openFolders(HWND owner,const CloudFolderHandoff& handoff) {
    g_handoff=handoff;
    PostMessageW(owner,WM_OPEN_FOLDERS,0,0);
}
void refreshState(HWND owner) { PostMessageW(owner,WM_REFRESH_STATE,0,0); }
}

int APIENTRY wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR, int showCommand) {
    SetThreadUILanguage(MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US));
    g_instance = instance;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    int argumentCount = 0;
    int activityFixture = 0;
    wchar_t** arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
    if (arguments && argumentCount > 1 && EqualsInsensitive(arguments[1], L"--sync")) {
        const int result = cloudnav::RunScheduledCloudSync(instance, argumentCount, arguments);
        LocalFree(arguments);
        CoUninitialize();
        return result;
    }
    if (arguments && argumentCount == 3 && EqualsInsensitive(arguments[1], L"--self-test-user-navigation")) {
        const int result = RunUserNavigationScenario(arguments[2]);
        LocalFree(arguments);
        CoUninitialize();
        return result;
    }
    if (arguments && argumentCount == 3 &&
        EqualsInsensitive(arguments[1], L"--self-test-known-folders")) {
        const int result = cloudnav::RunFolderRedirectionSelfTest(arguments[2]);
        LocalFree(arguments);
        CoUninitialize();
        return result;
    }
    if (arguments && argumentCount == 3 &&
        EqualsInsensitive(arguments[1], L"--self-test-embedded-rclone")) {
        const int result = cloudnav::RunEmbeddedRcloneSelfTest(instance, arguments[2]);
        LocalFree(arguments);
        CoUninitialize();
        return result;
    }
    if (arguments && argumentCount > 1 && EqualsInsensitive(arguments[1], L"--elevated-apply")) {
        const int result = RunElevatedHelper(argumentCount, arguments);
        LocalFree(arguments);
        CoUninitialize();
        return result;
    }
    for (int index = 1; arguments && index < argumentCount; ++index) {
        if (EqualsInsensitive(arguments[index], L"--demo-screen") && index+1<argumentCount) {
            g_demoMode=g_fixture=true;
            const std::wstring screen=arguments[++index];
            if (screen==L"live" || screen==L"error") activityFixture=screen==L"live"?1:2;
            if (screen==L"review") activityFixture=4;
            if (screen==L"settings") g_firstTab=Tab::Settings;
            if (screen==L"folders") { g_firstTab=Tab::Folders; g_folderPreview=true; }
            if (screen==L"sync" || screen==L"summary" || screen==L"files") {
                g_firstTab=Tab::Sync;
                g_syncPreview=screen==L"sync"?1:screen==L"summary"?2:3;
            }
        } else if (EqualsInsensitive(arguments[index], L"--demo-slow-detection")) {
            g_demoMode = true;
            g_demoSlowDetection = true;
        } else if (EqualsInsensitive(arguments[index], L"--demo")) {
            g_demoMode = true;
        } else if (EqualsInsensitive(arguments[index], L"--demo-tray")) {
            g_demoMode = g_demoTray = true;
        } else if (EqualsInsensitive(arguments[index], L"--demo-plan")) {
            g_demoMode = true;
            g_demoPlan = true;
        } else if (EqualsInsensitive(arguments[index], L"--demo-repoint-failure")) {
            g_demoMode = true;
            g_demoPlan = true;
            g_demoFailure = true;
        } else if (EqualsInsensitive(arguments[index], L"--demo-safe-onedrive")) {
            g_demoMode = true;
            g_demoSafeOneDriveActions = true;
        } else if (EqualsInsensitive(arguments[index], L"--demo-clients-missing") || EqualsInsensitive(arguments[index], L"--demo-client-failure")) {
            g_demoMode = true; g_demoClientsMissing = true; g_demoSafeOneDriveActions = true;
            g_demoClientFailure = EqualsInsensitive(arguments[index], L"--demo-client-failure");
        } else if (EqualsInsensitive(arguments[index], L"--demo-clients-unknown-roots")) {
            g_demoMode = true; g_demoSafeOneDriveActions = true; g_demoClientUnknownRoots = true;
        } else if (EqualsInsensitive(arguments[index], L"--demo-migration")) {
            g_demoMode = true;
            g_demoMigration = true;
            if (index + 1 < argumentCount) g_demoMigrationResult = arguments[++index];
        }
    }
    if (arguments) {
        LocalFree(arguments);
    }

    if (!g_demoMode) {
        if (HWND existing = FindWindowW(L"CloudNavWindow", CLOUDNAV_TITLE)) {
            DWORD process = 0;
            GetWindowThreadProcessId(existing, &process);
            AllowSetForegroundWindow(process);
            if (PostMessageW(existing, WM_COMMAND, IDM_TRAY_OPEN, 0)) {
                CoUninitialize();
                return 0;
            }
        }
    }

    INITCOMMONCONTROLSEX controls = {sizeof(controls), ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&controls);
    if (g_demoMode && !g_demoSlowDetection) {
        g_state = DetectState();
        g_activity = cloudnav::ReadActivity(true,activityFixture);
        g_stateReady = true;
    }

    WNDCLASSEXW windowClass = {sizeof(windowClass)};
    windowClass.style = CS_HREDRAW | CS_VREDRAW;
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.hIcon = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(IDI_CLOUDNAV), IMAGE_ICON, 32, 32, LR_SHARED));
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = L"CloudNavWindow";
    windowClass.hIconSm = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(IDI_CLOUDNAV), IMAGE_ICON, 16, 16, LR_SHARED));
    if (!RegisterClassExW(&windowClass)) {
        CoUninitialize();
        return 1;
    }

    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0);
    const double scale = g_fixture ? 1.0 : (std::min)({(work.right-work.left-20)/double(kDesignWidth),
        (work.bottom-work.top-20)/double(kDesignHeight), (std::max)(1.0, GetDpiForSystem()/144.0)});
    const int width = static_cast<int>(kDesignWidth*scale), height = static_cast<int>(kDesignHeight*scale);
    g_window = CreateWindowExW(0, windowClass.lpszClassName,
        g_demoMode ? CLOUDNAV_TITLE L" — visual test" : CLOUDNAV_TITLE, WS_OVERLAPPEDWINDOW,
        work.left+(work.right-work.left-width)/2, work.top+(work.bottom-work.top-height)/2,
        width, height, nullptr, nullptr, instance, nullptr);
    if (!g_window) {
        CoUninitialize();
        return 1;
    }
    const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
    DwmSetWindowAttribute(g_window,DWMWA_WINDOW_CORNER_PREFERENCE,&corners,sizeof(corners));
    if (!g_fixture) RestoreWindowPosition(g_window);
    if (activityFixture) ShowActivity(std::move(g_activity),true);
    if (g_demoMigration) g_firstTab=Tab::Sync;
    if (g_firstTab!=Tab::Dashboard) Navigate(g_firstTab);
    ShowWindow(g_window, showCommand);
    UpdateWindow(g_window);
    if (!g_stateReady) StartStateWork([](StateResult& result) {
        std::wstring migrationError;
        if (!g_demoMode && !MigrateMyDriveForUser(GetCurrentUserSid(), migrationError)) {
            result.error = true;
            result.message = L"My Drive upgrade failed: " + migrationError;
        }
    });

    MSG message = {};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (!cloudnav::view::surfaceKey(g_window, message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }

    g_cancelClientDownload = true;
    if (g_clientDownloadThread.joinable()) g_clientDownloadThread.join();

    if (g_stateThread.joinable()) g_stateThread.join();
    if (g_activityThread.joinable()) g_activityThread.join();
    CoUninitialize();
    return static_cast<int>(message.wParam);
}
