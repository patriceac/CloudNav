#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <knownfolders.h>
#include <objidl.h>
#include <propidl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <sddl.h>
#include <filesystem>
#include <future>
#include <mutex>
#include "../third_party/nlohmann/json.hpp"

#include <algorithm>
#include <array>
#include <cwctype>
#include <string>
#include <utility>
#include <vector>

#include "folder_manager.h"
#include "folder_recovery.h"
#include "onedrive_backup.h"
#include "migration.h"
#include "logic.h"
#include "resource.h"
#include "ui.h"
#include "surface.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")

namespace cloudnav {
namespace {

constexpr wchar_t kOneDriveAccountsKey[] = L"Software\\Microsoft\\OneDrive\\Accounts";
constexpr wchar_t kOneDrivePolicyKey[] = L"Software\\Policies\\Microsoft\\OneDrive";

enum class TargetChoice : int {
    Keep = 0,
    Local = 1,
    OneDrive = 2,
    GoogleDrive = 3,
    Custom = 4
};

enum class TransferChoice : int {
    Copy = 0,
    Move = 1,
    Repoint = 2
};

enum class FolderIcon { Desktop, Documents, Pictures, Downloads, Music, Videos };

struct FolderSpec {
    const KNOWNFOLDERID* id;
    const wchar_t* label;
    FolderIcon icon;
};

const std::array<FolderSpec, 6> kFolderSpecs = {{
    {&FOLDERID_Desktop, L"Desktop", FolderIcon::Desktop},
    {&FOLDERID_Documents, L"Documents", FolderIcon::Documents},
    {&FOLDERID_Pictures, L"Pictures", FolderIcon::Pictures},
    {&FOLDERID_Downloads, L"Downloads", FolderIcon::Downloads},
    {&FOLDERID_Music, L"Music", FolderIcon::Music},
    {&FOLDERID_Videos, L"Videos", FolderIcon::Videos}
}};

struct FolderRow {
    const FolderSpec* spec = nullptr;
    std::wstring currentPath;
    std::wstring defaultPath;
    std::wstring customPath;
    TargetChoice choice = TargetChoice::Keep;
    bool redirectable = false;
};

struct PlanProfile {
    bool hasChanges = false;
    bool hasMirroredCloudChanges = false;
    bool hasOtherChanges = false;
};

struct FolderContext {
    FolderProviders providers;
    std::vector<FolderRow> rows;
    bool demoMode = false;
    bool changed = false;
    bool statusIsError = false;
    bool guidanceIsWarning = false;
    bool backupReleaseRequired = false;
    size_t selectedChanges = 0;
    std::vector<FolderOperation> pendingPlan;
    std::string pendingIdentity;
    bool savedPlanInvalid = false;
    bool pendingNeedsRelease = false;
    bool busy = false;
    std::atomic<bool> cancelled = false;
    bool preview = false;
    bool canReview = false;
    TransferChoice transfer = TransferChoice::Copy;
    std::wstring status;
    std::wstring guidance;
};

std::wstring FormatWindowsError(DWORD code) {
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::wstring message = length && buffer
        ? std::wstring(buffer, length)
        : L"Windows error " + std::to_wstring(code);
    if (buffer) {
        LocalFree(buffer);
    }
    while (!message.empty() &&
           (message.back() == L'\r' || message.back() == L'\n' || message.back() == L' ')) {
        message.pop_back();
    }
    return message;
}

std::wstring FormatHresult(HRESULT result) {
    std::wstring message = FormatWindowsError(static_cast<DWORD>(result));
    if (message.rfind(L"Windows error ", 0) != 0) {
        return message;
    }
    wchar_t code[24] = {};
    swprintf_s(code, L"0x%08lX", static_cast<unsigned long>(result));
    return L"Windows error " + std::wstring(code);
}

bool ReadRegistryDword(HKEY root, const std::wstring& subkey,
                       const wchar_t* valueName, DWORD& value) {
    DWORD type = 0;
    DWORD size = sizeof(value);
    return RegGetValueW(root, subkey.c_str(), valueName, RRF_RT_REG_DWORD,
                        &type, &value, &size) == ERROR_SUCCESS;
}

bool ReadRegistryString(HKEY root, const std::wstring& subkey,
                        const wchar_t* valueName, std::wstring& value) {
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
        const DWORD needed = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
        if (needed > 0) {
            std::vector<wchar_t> expanded(needed);
            if (ExpandEnvironmentStringsW(value.c_str(), expanded.data(), needed) > 0) {
                value.assign(expanded.data());
            }
        }
    }
    return true;
}

bool RegistryPolicyValueEnabled(HKEY root, const wchar_t* valueName) {
    DWORD type = 0;
    DWORD size = 0;
    if (RegGetValueW(root, kOneDrivePolicyKey, valueName, RRF_RT_ANY,
                     &type, nullptr, &size) != ERROR_SUCCESS) {
        return false;
    }
    if (type == REG_DWORD) {
        DWORD value = 0;
        return ReadRegistryDword(root, kOneDrivePolicyKey, valueName, value) && value != 0;
    }
    if (type == REG_SZ || type == REG_EXPAND_SZ) {
        std::wstring value;
        return ReadRegistryString(root, kOneDrivePolicyKey, valueName, value) &&
               !value.empty() && value != L"0";
    }
    return true;
}

bool OneDriveFolderBackupActive() {
    HKEY accounts = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kOneDriveAccountsKey, 0,
                      KEY_ENUMERATE_SUB_KEYS, &accounts) != ERROR_SUCCESS) {
        return false;
    }
    bool active = false;
    DWORD index = 0;
    wchar_t name[256] = {};
    DWORD nameLength = ARRAYSIZE(name);
    while (RegEnumKeyExW(accounts, index++, name, &nameLength, nullptr,
                         nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
        DWORD protectedFolders = 0;
        const std::wstring accountKey = std::wstring(kOneDriveAccountsKey) + L"\\" +
                                        std::wstring(name, nameLength);
        if (ReadRegistryDword(HKEY_CURRENT_USER, accountKey,
                              L"KfmFoldersProtectedNow", protectedFolders) &&
            protectedFolders != 0) {
            active = true;
            break;
        }
        nameLength = ARRAYSIZE(name);
    }
    RegCloseKey(accounts);
    return active;
}

bool ContainsInsensitive(const std::wstring& text, const std::wstring& fragment) {
    if (fragment.empty() || fragment.size() > text.size()) {
        return false;
    }
    return std::search(text.begin(), text.end(), fragment.begin(), fragment.end(),
        [](wchar_t left, wchar_t right) {
            return towlower(left) == towlower(right);
        }) != text.end();
}

std::wstring FriendlyRedirectError(const std::wstring& error) {
    if (ContainsInsensitive(error, L"folder in the same location") &&
        ContainsInsensitive(error, L"can't be redirected")) {
        return L"Another Windows special folder still uses the same location. "
               L"This can happen when OneDrive backup still protects this folder.";
    }
    return error;
}

void SetStatus(FolderContext& context, const std::wstring& message, bool error = false) {
    context.statusIsError = error;
    context.status = message;
}

bool PathIsDirectory(const std::wstring& path) {
    if (path.empty()) {
        return false;
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool ReadKnownFolderPath(REFKNOWNFOLDERID id, DWORD flags, std::wstring& result) {
    PWSTR path = nullptr;
    const HRESULT status = SHGetKnownFolderPath(id, flags, nullptr, &path);
    if (FAILED(status) || !path) {
        if (path) {
            CoTaskMemFree(path);
        }
        return false;
    }
    result = path;
    CoTaskMemFree(path);
    return true;
}

bool IsRedirectable(REFKNOWNFOLDERID id) {
    IKnownFolderManager* manager = nullptr;
    if (FAILED(CoCreateInstance(CLSID_KnownFolderManager, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&manager)))) {
        return false;
    }
    IKnownFolder* folder = nullptr;
    bool redirectable = false;
    if (SUCCEEDED(manager->GetFolder(id, &folder)) && folder) {
        KF_REDIRECTION_CAPABILITIES capabilities = KF_REDIRECTION_CAPABILITIES_ALLOW_ALL;
        if (SUCCEEDED(folder->GetRedirectionCapabilities(&capabilities))) {
            const int value = static_cast<int>(capabilities);
            redirectable = (value & 0xFF) != 0 && (value & 0xFFF00) == 0;
        }
        folder->Release();
    }
    manager->Release();
    return redirectable;
}

std::wstring PickFolder(HWND owner, const std::wstring& title) {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dialog)))) {
        return {};
    }
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dialog->SetTitle(title.c_str());
    dialog->SetOkButtonLabel(L"Use this folder");
    std::wstring path;
    if (SUCCEEDED(dialog->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item)) && item) {
            PWSTR selected = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &selected)) && selected) {
                path = selected;
                CoTaskMemFree(selected);
            }
            item->Release();
        }
    }
    dialog->Release();
    return path;
}

std::wstring ResolveTarget(const FolderContext& context, const FolderRow& row) {
    switch (row.choice) {
    case TargetChoice::Keep:
        return row.currentPath;
    case TargetChoice::Local:
        return row.defaultPath;
    case TargetChoice::OneDrive:
        if (context.providers.oneDriveRoot.empty()) {
            return {};
        }
        return JoinPath(context.providers.oneDriveRoot,
                        CloudRelativePath(row.currentPath,
                                          context.providers.oneDriveRoot,
                                          context.providers.googleDriveRoot,
                                          row.defaultPath));
    case TargetChoice::GoogleDrive:
        if (context.providers.googleDriveRoot.empty()) {
            return {};
        }
        return JoinPath(context.providers.googleDriveRoot,
                        CloudRelativePath(row.currentPath,
                                          context.providers.oneDriveRoot,
                                          context.providers.googleDriveRoot,
                                          row.defaultPath));
    case TargetChoice::Custom:
        return row.customPath;
    }
    return {};
}

void LoadRows(FolderContext& context) {
    context.rows.clear();
    context.rows.reserve(kFolderSpecs.size());
    const std::array<std::wstring, 6> demoCurrent = {{
        L"C:\\Users\\Example\\Desktop",
        L"C:\\Users\\Example\\OneDrive\\Documents",
        L"C:\\Users\\Example\\OneDrive\\Images",
        L"D:\\Téléchargements",
        L"C:\\Users\\Example\\My Drive\\Music",
        L"C:\\Users\\Example\\Videos"
    }};
    const std::array<std::wstring, 6> demoDefault = {{
        L"C:\\Users\\Example\\Desktop",
        L"C:\\Users\\Example\\Documents",
        L"C:\\Users\\Example\\Pictures",
        L"C:\\Users\\Example\\Downloads",
        L"C:\\Users\\Example\\Music",
        L"C:\\Users\\Example\\Videos"
    }};

    for (size_t index = 0; index < kFolderSpecs.size(); ++index) {
        FolderRow row;
        row.spec = &kFolderSpecs[index];
        if (context.preview) {
            row.defaultPath = JoinPath(L"C:\\Users\\Patrice", row.spec->label);
            row.currentPath = index == 1 || index == 2
                ? JoinPath(context.providers.googleDriveRoot, row.spec->label) : row.defaultPath;
            row.redirectable = true;
        } else if (context.demoMode) {
            row.currentPath = demoCurrent[index];
            row.defaultPath = demoDefault[index];
            row.redirectable = true;
        } else {
            ReadKnownFolderPath(*row.spec->id, KF_FLAG_DONT_VERIFY, row.currentPath);
            ReadKnownFolderPath(*row.spec->id,
                                KF_FLAG_DEFAULT_PATH | KF_FLAG_DONT_VERIFY,
                                row.defaultPath);
            row.redirectable = IsRedirectable(*row.spec->id);
        }
        if ((context.demoMode && context.providers.preloadDemoPlan && index == 1) ||
            (context.providers.copyCompleted &&
             PathIsWithin(row.currentPath, context.providers.oneDriveRoot))) {
            row.choice = TargetChoice::GoogleDrive;
        }
        context.rows.push_back(row);
    }

}

PlanProfile AnalyzePlan(const FolderContext& context) {
    PlanProfile profile;
    for (const FolderRow& row : context.rows) {
        if (row.choice == TargetChoice::Keep) {
            continue;
        }
        const std::wstring target = ResolveTarget(context, row);
        if (target.empty() || PathEquals(row.currentPath, target)) {
            continue;
        }
        profile.hasChanges = true;
        const bool mirroredCloudChange = IsVerifiedCloudTransition(context.providers.copyCompleted,
            row.currentPath, target,
                                      context.providers.oneDriveRoot,
                                      context.providers.googleDriveRoot);
        profile.hasMirroredCloudChanges |= mirroredCloudChange;
        profile.hasOtherChanges |= !mirroredCloudChange;
    }
    return profile;
}

void UpdateTransferGuidance(FolderContext& context, bool selectRecommendation) {
    const PlanProfile profile = AnalyzePlan(context);
    const bool saved = !context.pendingPlan.empty();
    const bool mixed = profile.hasMirroredCloudChanges && profile.hasOtherChanges;
    const auto recommended = profile.hasMirroredCloudChanges ? TransferChoice::Repoint : TransferChoice::Copy;
    if (saved) context.transfer = TransferChoice::Repoint;
    else if (selectRecommendation || !profile.hasChanges) context.transfer = recommended;
    context.canReview = (saved || profile.hasChanges) && !context.savedPlanInvalid && !mixed;
    context.selectedChanges = 0;
    context.backupReleaseRequired = false;
    const bool backupActive = context.demoMode ? context.providers.simulateOneDriveBackupActive : OneDriveFolderBackupActive();
    for (size_t index = 0; index < context.rows.size(); ++index) {
        const FolderRow& row = context.rows[index];
        const std::wstring target = ResolveTarget(context, row);
        if (row.choice == TargetChoice::Keep || PathEquals(row.currentPath, target)) continue;
        ++context.selectedChanges;
        context.backupReleaseRequired |= backupActive && NeedsOneDriveBackupDisable(index <= 2,
            row.currentPath, target, context.providers.oneDriveRoot, context.providers.googleDriveRoot);
    }
    context.guidanceIsWarning = false;
    if (saved) {
        context.guidance = L"Continue setup resumes only the approved folders. Reset lets you discard the saved plan.";
    } else if (!profile.hasChanges) {
        context.guidance = context.providers.copyCompleted ? L"Copy finished. Choose folders to set up."
            : context.providers.rootMirrorTaskDetected ? L"External synchronization detected. Its status and files have not been checked."
            : L"Choose a new location to preview the change.";
    } else if (mixed) {
        context.guidanceIsWarning = true;
        context.guidance = L"Redirect the copied cloud folders first, then copy the other folders in a separate step.";
    } else if (context.backupReleaseRequired && context.transfer != TransferChoice::Repoint) {
        context.guidanceIsWarning = true;
        context.guidance = L"OneDrive backup is active. If you already copied the files, choose Redirect only.";
    } else if (context.transfer == TransferChoice::Repoint) {
        context.guidance = L"Only Windows folder locations will change. Files will not be copied, downloaded or checked.";
    } else if (profile.hasMirroredCloudChanges) {
        context.guidanceIsWarning = true;
        context.guidance = L"Copy finished. Choose Redirect only to use the existing Google Drive copy.";
    } else {
        context.guidanceIsWarning = context.providers.rootMirrorTaskDetected || context.transfer != recommended;
        context.guidance = context.providers.rootMirrorTaskDetected
            ? L"Pause external synchronization first. Copy is recommended until you verify the files."
            : context.transfer != recommended ? L"Move removes the originals. Copy is recommended until you verify the files." : L"";
    }
}

bool BuildOperations(const FolderContext& context, std::vector<FolderOperation>& operations,
                     std::wstring& error, const std::vector<FolderOperation>* approvedPlan = nullptr) {
    operations.clear();
    for (size_t index = 0; index < context.rows.size(); ++index) {
        const FolderRow& row = context.rows[index];
        const FolderOperation* approved = nullptr;
        if (approvedPlan) {
            const auto found = std::find_if(approvedPlan->begin(), approvedPlan->end(),
                [index](const FolderOperation& operation) { return operation.rowIndex == index; });
            if (found == approvedPlan->end()) continue;
            approved = &*found;
        }
        if (row.choice == TargetChoice::Keep) {
            continue;
        }
        if (!row.redirectable) {
            error = std::wstring(row.spec->label) + L" cannot be redirected on this PC.";
            return false;
        }
        const std::wstring target = approved ? approved->target : ResolveTarget(context, row);
        if (target.empty()) {
            error = L"The destination for " + std::wstring(row.spec->label) + L" is unavailable.";
            return false;
        }
        if (target.size() >= MAX_PATH) {
            error = L"The destination for " + std::wstring(row.spec->label) + L" is too long for Windows.";
            return false;
        }
        if (PathEquals(row.currentPath, target)) {
            continue;
        }
        if (PathsOverlap(row.currentPath, target)) {
            error = L"The destination for " + std::wstring(row.spec->label) +
                    L" cannot be inside its current location, or vice versa.";
            return false;
        }
        operations.push_back({index, row.currentPath, target});
    }

    for (size_t first = 0; first < operations.size(); ++first) {
        for (size_t second = first + 1; second < operations.size(); ++second) {
            if (PathsOverlap(operations[first].target, operations[second].target)) {
                error = L"Two folders cannot share the same destination or be nested inside each other.";
                return false;
            }
            if (PathsOverlap(operations[first].target, operations[second].source) ||
                PathsOverlap(operations[second].target, operations[first].source)) {
                error = L"The selected locations would create a circular redirection or nested folder.";
                return false;
            }
        }
    }
    return true;
}

bool PathTouchesCloud(const FolderContext& context, const std::wstring& path) {
    return (!context.providers.oneDriveRoot.empty() &&
            PathIsWithin(path, context.providers.oneDriveRoot)) ||
           (!context.providers.googleDriveRoot.empty() &&
            PathIsWithin(path, context.providers.googleDriveRoot));
}

bool PlanNeedsOneDriveBackupDisable(const FolderContext& context,
                                    const std::vector<FolderOperation>& operations) {
    return std::any_of(operations.begin(), operations.end(),
        [&context](const FolderOperation& operation) {
            return NeedsOneDriveBackupDisable(
                operation.rowIndex <= 2,
                operation.source,
                operation.target,
                context.providers.oneDriveRoot,
                context.providers.googleDriveRoot);
        });
}

bool IsOneDriveBackupActive(const FolderContext& context) {
    return context.demoMode
        ? context.providers.simulateOneDriveBackupActive
        : OneDriveFolderBackupActive();
}

bool RefreshCurrentPaths(FolderContext& context, std::wstring& error) {
    for (FolderRow& row : context.rows) {
        std::wstring current;
        if (!ReadKnownFolderPath(*row.spec->id, KF_FLAG_DONT_VERIFY, current)) {
            error = L"Windows could not read " +
                    std::wstring(row.spec->label) + L" after OneDrive backup stopped.";
            return false;
        }
        row.currentPath = current;
    }
    return true;
}

std::string FolderUtf8(const std::wstring& value) {
    const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) return {};
    std::string text(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
        text.data(), length, nullptr, nullptr);
    return text;
}

std::wstring FolderWide(const std::string& value) {
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) return {};
    std::wstring text(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), text.data(), length);
    return text;
}

std::string FolderSetupIdentity(const FolderContext& context) {
    if (context.demoMode) return "demo-profile-and-accounts";
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    std::vector<BYTE> buffer(needed);
    const bool read = GetTokenInformation(token, TokenUser, buffer.data(), needed, &needed) != FALSE;
    CloseHandle(token);
    LPWSTR sid = nullptr;
    if (!read || !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &sid)) return {};
    std::string identity = FolderUtf8(sid) + ":" + CurrentCloudAccountBinding();
    LocalFree(sid);
    for (const auto& path : {context.providers.oneDriveRoot, context.providers.googleDriveRoot}) {
        HANDLE directory = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (directory == INVALID_HANDLE_VALUE) return {};
        BY_HANDLE_FILE_INFORMATION info{};
        const bool found = GetFileInformationByHandle(directory, &info) != FALSE;
        CloseHandle(directory);
        if (!found) return {};
        identity += ":" + FolderUtf8(path) + ":" + std::to_string(info.dwVolumeSerialNumber) + ":" +
            std::to_string(info.nFileIndexHigh) + ":" + std::to_string(info.nFileIndexLow);
    }
    return identity;
}

constexpr wchar_t kFolderRecoveryKey[] = L"Software\\CloudNav\\FolderSetup";

bool SaveFolderRecovery(const FolderContext& context) {
    if (context.demoMode) return true;
    nlohmann::json plan = nlohmann::json::array();
    for (const auto& item : context.pendingPlan) plan.push_back({{"row", item.rowIndex},
        {"source", FolderUtf8(item.source)}, {"target", FolderUtf8(item.target)}});
    const auto text = FolderWide(nlohmann::json({{"version", 1}, {"identity", context.pendingIdentity},
        {"release", context.pendingNeedsRelease}, {"plan", plan}}).dump());
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kFolderRecoveryKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    const auto status = RegSetValueExW(key, L"Pending", 0, REG_SZ, reinterpret_cast<const BYTE*>(text.c_str()),
        static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

void ClearFolderRecovery(FolderContext& context) {
    if (!context.demoMode) RegDeleteKeyValueW(HKEY_CURRENT_USER, kFolderRecoveryKey, L"Pending");
    context.pendingPlan.clear();
    context.pendingIdentity.clear();
    context.savedPlanInvalid = false;
    context.pendingNeedsRelease = false;
}

void LoadFolderRecovery(FolderContext& context) {
    if (context.demoMode) return;
    std::wstring text;
    if (!ReadRegistryString(HKEY_CURRENT_USER, kFolderRecoveryKey, L"Pending", text)) return;
    try {
        const auto document = nlohmann::json::parse(FolderUtf8(text));
        std::vector<FolderOperation> plan;
        if (document.at("version") != 1 || document.at("plan").size() > 6) throw std::runtime_error("Invalid plan");
        for (const auto& item : document.at("plan")) plan.push_back({item.at("row").get<size_t>(),
            FolderWide(item.at("source")), FolderWide(item.at("target"))});
        const auto identity = document.at("identity").get<std::string>();
        if (!FolderRecoveryMatches(identity, FolderSetupIdentity(context), plan,
            context.providers.oneDriveRoot, context.providers.googleDriveRoot)) throw std::runtime_error("Changed identity");
        context.pendingPlan = plan;
        context.pendingIdentity = identity;
        context.pendingNeedsRelease = document.at("release").get<bool>();
        for (auto& row : context.rows) row.choice = TargetChoice::Keep;
        for (const auto& item : plan) {
            auto& row = context.rows[item.rowIndex];
            if (!PathEquals(row.currentPath, item.target)) { row.choice = TargetChoice::Custom; row.customPath = item.target; }
        }
        context.transfer = TransferChoice::Repoint;
        SetStatus(context, L"Saved setup restored. Review the current locations, then Continue setup.");
    } catch (...) {
        context.savedPlanInvalid = true;
        SetStatus(context, L"Saved setup cannot be used: accounts, mounted roots, or plan changed. Reconnect the original accounts, or Reset to discard it.", true);
    }
}

bool ShowOneDriveBackup(HWND dialog, FolderContext& context, bool& ready, std::wstring& error) {
    ready = true;
    unsigned selected = 0;
    for (const auto& item : context.pendingPlan) if (item.rowIndex <= 2) selected |= 1u << item.rowIndex;
    if (!selected || !context.pendingNeedsRelease) return true;
    if (RegistryPolicyValueEnabled(HKEY_LOCAL_MACHINE, L"KFMBlockOptOut") ||
        RegistryPolicyValueEnabled(HKEY_CURRENT_USER, L"KFMBlockOptOut")) {
        error = L"A OneDrive administrator policy prevents stopping folder backup. The saved setup is kept.";
        return false;
    }
    context.busy = true;
    context.cancelled = false;
    // The worker never touches the main window or UI state directly.
    std::mutex progressLock;
    std::wstring progress;
    if (dialog) view::redraw(dialog);
    const auto valid = [&] {
        if (context.cancelled || FolderSetupIdentity(context) != context.pendingIdentity) return false;
        for (const auto& item : context.pendingPlan) {
            std::wstring current;
            if (!ReadKnownFolderPath(*context.rows[item.rowIndex].spec->id, KF_FLAG_DONT_VERIFY, current) ||
                FolderRecoveryPosition(item, current, context.rows[item.rowIndex].defaultPath) == FolderRecoveryState::ChangedElsewhere) return false;
        }
        return true;
    };
    BackupReadiness readiness = BackupReadiness::Unknown;
    auto task = std::async(std::launch::async, [&] {
        return OpenOneDriveBackupDialog(context.providers.oneDriveRoot, context.providers.oneDriveLabel,
            selected, context.cancelled, valid, [&](const std::wstring& text) {
                std::lock_guard<std::mutex> lock(progressLock);
                progress = text;
            }, readiness, error);
    });
    while (task.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
        {
            std::lock_guard<std::mutex> lock(progressLock);
            if (!progress.empty()) {
                SetStatus(context, progress);
                progress.clear();
                if (dialog) view::redraw(dialog);
            }
        }
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    const bool passed = task.get();
    context.busy = false;
    if (dialog) view::redraw(dialog);
    if (context.cancelled) {
        error = L"Setup cancelled. The saved plan can be resumed.";
        return false;
    }
    ready = passed && readiness == BackupReadiness::Released;
    if (!passed || ready) SetForegroundWindow(dialog);
    if (!passed) return false;
    if (!ready) return true;
    context.pendingNeedsRelease = false;
    if (!SaveFolderRecovery(context)) { error = L"Could not save backup-release progress. The previous setup plan is kept."; return false; }
    return true;
}

bool PrepareOneDriveBackupForGoogle(HWND dialog, FolderContext& context,
                                    std::vector<FolderOperation>& operations) {
    std::wstring error;
    if (context.savedPlanInvalid) {
        SetStatus(context, L"Resolve or discard the saved setup before applying another plan.", true);
        return false;
    }
    const auto identity = FolderSetupIdentity(context);
    const bool starting = context.pendingPlan.empty();
    auto plan = starting ? operations : context.pendingPlan;
    if (starting) {
        const bool cloudPlan = std::any_of(plan.begin(), plan.end(), [&](const FolderOperation& item) {
            return PathIsWithin(item.source, context.providers.oneDriveRoot) && PathIsWithin(item.target, context.providers.googleDriveRoot);
        });
        if (!cloudPlan) return true;
        if (!FolderRecoveryMatches(identity, identity, plan, context.providers.oneDriveRoot, context.providers.googleDriveRoot)) {
            SetStatus(context, L"Select only matching OneDrive to Google Drive folders for this step. Check that both drives are available.", true);
            return false;
        }
    } else if (!FolderRecoveryMatches(context.pendingIdentity, identity, plan,
        context.providers.oneDriveRoot, context.providers.googleDriveRoot)) {
        SetStatus(context, L"Accounts or mounted folders changed. No redirection performed. Reopen this window after reconnecting.", true);
        return false;
    }
    // Redirect only changes Windows locations. Never enumerate or read folder
    // contents here: opening online-only files would download them.
    if (starting) {
        context.pendingPlan = plan;
        context.pendingIdentity = identity;
        context.pendingNeedsRelease = PlanNeedsOneDriveBackupDisable(context, operations) && IsOneDriveBackupActive(context);
        if (!SaveFolderRecovery(context)) {
            context.pendingPlan.clear();
            SetStatus(context, L"Unable to save the recovery plan. No redirection performed.", true);
            return false;
        }
    }
    for (const auto& item : context.pendingPlan) {
        auto& row = context.rows[item.rowIndex];
        row.choice = TargetChoice::Custom;
        row.customPath = item.target;
    }
    // Show OneDrive's backup dialog; the user makes all backup/retention choices.
    if (context.demoMode && context.pendingNeedsRelease) {
        for (const auto& item : plan) if (item.rowIndex <= 2)
            context.rows[item.rowIndex].currentPath = context.rows[item.rowIndex].defaultPath;
    } else if (!context.demoMode) {
        bool ready = false;
        if (!ShowOneDriveBackup(dialog, context, ready, error) || !RefreshCurrentPaths(context, error)) {
            SetStatus(context, error, true);
            if (!context.cancelled)
                MessageBoxW(dialog, error.c_str(), L"CloudNav — folder setup paused", MB_OK | MB_ICONINFORMATION);
            return false;
        }
        if (!ready) {
            SetStatus(context, L"In OneDrive, stop backup for the selected folders and choose Only in OneDrive. Then click Continue setup.", false);
            return false;
        }
    }
    operations.clear();
    for (const auto& item : plan) {
        const auto& row = context.rows[item.rowIndex];
        const auto state = FolderRecoveryPosition(item, row.currentPath, row.defaultPath);
        if (state == FolderRecoveryState::Complete) continue;
        if (state == FolderRecoveryState::ChangedElsewhere) {
            SetStatus(context, std::wstring(row.spec->label) + L" changed to an unexpected location. Saved plan kept; Reset to review or discard it.", true);
            return false;
        }
        operations.push_back({item.rowIndex, row.currentPath, item.target});
    }
    if (FolderSetupIdentity(context) != identity) {
        SetStatus(context, L"Accounts or mounted folders changed. Saved plan kept; no redirection performed.", true);
        return false;
    }
    return true;
}

struct ReviewContext {
    std::wstring plan;
    std::wstring effects;
    std::wstring notes;
    std::wstring action;
    ui::DialogTheme theme;
};

INT_PTR CALLBACK ReviewDialogProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* context = reinterpret_cast<ReviewContext*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message == WM_INITDIALOG) {
        context = reinterpret_cast<ReviewContext*>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        context->theme.Initialize(dialog, IDC_DIALOG_HEADING);
        SetDlgItemTextW(dialog, IDC_REVIEW_PLAN, context->plan.c_str());
        SetDlgItemTextW(dialog, IDC_REVIEW_EFFECTS, context->effects.c_str());
        SetDlgItemTextW(dialog, IDC_REVIEW_NOTES, context->notes.c_str());
        SetDlgItemTextW(dialog, IDOK, context->action.c_str());
        SetFocus(GetDlgItem(dialog, IDCANCEL));
        return FALSE;
    }
    if (message == WM_COMMAND && (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL)) {
        EndDialog(dialog, LOWORD(wParam)); return TRUE;
    }
    if (message == WM_CLOSE) { EndDialog(dialog, IDCANCEL); return TRUE; }
    if (context && (message == WM_CTLCOLORSTATIC || message == WM_CTLCOLOREDIT || message == WM_CTLCOLORDLG))
        return context->theme.Color(reinterpret_cast<HDC>(wParam));
    return FALSE;
}

bool ConfirmOperations(HWND dialog, const FolderContext& context,
                       const std::vector<FolderOperation>& operations,
                       TransferChoice transfer) {
    ReviewContext review;
    std::wstring& message = review.notes;
    for (const FolderOperation& operation : operations) {
        const FolderRow& row = context.rows[operation.rowIndex];
        review.plan += std::wstring(row.spec->label) + L"\r\n    Current: " + operation.source +
                       L"\r\n    Planned: " + operation.target + L"\r\n\r\n";
    }

    switch (transfer) {
    case TransferChoice::Copy:
        message = L"Files will be copied. The original content will be kept.";
        review.action = L"Copy and apply";
        break;
    case TransferChoice::Move:
        message = L"Files will be moved and removed from their original locations.";
        review.action = L"Move and apply";
        break;
    case TransferChoice::Repoint:
        message = L"Only Windows folder locations will change. Files will not be copied, downloaded, or checked. Original files are kept.";
        review.action = L"Confirm redirection";
        break;
    }

    if (PlanNeedsOneDriveBackupDisable(context, operations) &&
        IsOneDriveBackupActive(context)) {
        review.effects = L"CloudNav opens OneDrive backup settings. Stop backup for only the selected folders and choose Only in OneDrive. "
            L"Then click Continue setup in CloudNav to apply the saved locations. You make the backup choices yourself.";
    } else {
        review.effects = L"No other folders will change. OneDrive backup will remain unchanged.";
    }
    const bool crossesMirroredClouds = context.providers.rootMirrorTaskDetected &&
        std::any_of(operations.begin(), operations.end(),
            [&context](const FolderOperation& operation) {
                return IsMirroredCloudTransition(operation.source, operation.target,
                    context.providers.oneDriveRoot, context.providers.googleDriveRoot);
            });
    if (crossesMirroredClouds && transfer != TransferChoice::Repoint) {
        message += L"\r\nPause the detected external synchronization; its files have not been checked.";
    }
    if (transfer == TransferChoice::Move && context.providers.rootMirrorTaskDetected) {
        const bool touchesCloud = std::any_of(operations.begin(), operations.end(),
            [&context](const FolderOperation& operation) {
                return PathTouchesCloud(context, operation.source) ||
                       PathTouchesCloud(context, operation.target);
            });
        if (touchesCloud) {
            message += L"\r\nWARNING: the detected OneDrive ↔ Google Drive synchronization may "
                       L"propagate deletions. Stop it before moving files out of a cloud.";
        }
    }

    return DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_FOLDER_REVIEW), dialog,
        ReviewDialogProc, reinterpret_cast<LPARAM>(&review)) == IDOK;
}

bool EnsureTargetDirectory(HWND dialog, const std::wstring& path, std::wstring& error) {
    if (PathIsDirectory(path)) {
        return true;
    }
    const int result = SHCreateDirectoryExW(dialog, path.c_str(), nullptr);
    if (result == ERROR_SUCCESS || result == ERROR_ALREADY_EXISTS || result == ERROR_FILE_EXISTS) {
        return PathIsDirectory(path);
    }
    error = FormatWindowsError(static_cast<DWORD>(result));
    return false;
}

bool RedirectFolder(IKnownFolderManager* manager, HWND dialog,
                    const FolderRow& row, const std::wstring& target,
                    TransferChoice transfer, bool checkOnly,
                    std::wstring& error) {
    int flagValue = checkOnly ? static_cast<int>(KF_REDIRECT_CHECK_ONLY)
                              : static_cast<int>(KF_REDIRECT_WITH_UI);
    if (!checkOnly && transfer != TransferChoice::Repoint) {
        flagValue |= static_cast<int>(KF_REDIRECT_COPY_CONTENTS);
        if (transfer == TransferChoice::Move) {
            flagValue |= static_cast<int>(KF_REDIRECT_DEL_SOURCE_CONTENTS);
        }
    }
    PWSTR shellError = nullptr;
    const HRESULT result = manager->Redirect(*row.spec->id, dialog,
        static_cast<KF_REDIRECT_FLAGS>(flagValue), target.c_str(), 0, nullptr, &shellError);
    if (FAILED(result)) {
        error = shellError && *shellError ? shellError : FormatHresult(result);
        if (shellError) {
            CoTaskMemFree(shellError);
        }
        return false;
    }
    if (shellError) {
        CoTaskMemFree(shellError);
    }
    return true;
}

bool SetKnownFolderPathAndVerify(REFKNOWNFOLDERID id, const std::wstring& target,
                                 std::wstring& error) {
    const HRESULT result = SHSetKnownFolderPath(id, 0, nullptr, target.c_str());
    if (FAILED(result)) {
        error = FriendlyRedirectError(FormatHresult(result));
        return false;
    }

    std::wstring observed;
    if (!ReadKnownFolderPath(id, KF_FLAG_DONT_VERIFY, observed)) {
        error = L"Windows could not read the new location.";
        return false;
    }
    if (!PathEquals(observed, target)) {
        error = L"Windows kept a different location: " + observed;
        return false;
    }
    return true;
}

bool RestoreRepointedFolders(const FolderContext& context,
                             const std::vector<FolderOperation>& operations,
                             size_t attemptedCount) {
    bool restored = true;
    const size_t boundedCount = (std::min)(attemptedCount, operations.size());
    for (size_t position = boundedCount; position > 0; --position) {
        const FolderOperation& operation = operations[position - 1];
        const FolderRow& row = context.rows[operation.rowIndex];
        std::wstring observed;
        if (ReadKnownFolderPath(*row.spec->id, KF_FLAG_DONT_VERIFY, observed) &&
            PathEquals(observed, operation.source)) {
            continue;
        }
        std::wstring restoreError;
        if (!SetKnownFolderPathAndVerify(*row.spec->id, operation.source, restoreError)) {
            restored = false;
        }
    }
    return restored;
}

void NotifyKnownFolderChange() {
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                        reinterpret_cast<LPARAM>(L"User Shell Folders"),
                        SMTO_ABORTIFHUNG, 3000, nullptr);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSH, nullptr, nullptr);
}

void CommitRows(FolderContext& context,
                const std::vector<FolderOperation>& operations) {
    for (const FolderOperation& operation : operations) {
        FolderRow& row = context.rows[operation.rowIndex];
        row.currentPath = operation.target;
        row.choice = TargetChoice::Keep;
        row.customPath.clear();
    }
}

bool ApplyRepointOperations(HWND dialog, FolderContext& context,
                            const std::vector<FolderOperation>& operations) {
    for (const FolderOperation& operation : operations) {
        const FolderRow& row = context.rows[operation.rowIndex];
        std::wstring current;
        if (!ReadKnownFolderPath(*row.spec->id, KF_FLAG_DONT_VERIFY, current) ||
            !PathEquals(current, operation.source)) {
            const std::wstring message = L"The location of " + std::wstring(row.spec->label) +
                L" has changed since this window opened. Click Reset before trying again.";
            SetStatus(context, L"Check failed: refresh the locations.", true);
            MessageBoxW(dialog, message.c_str(), L"CloudNav", MB_OK | MB_ICONERROR);
            return false;
        }
    }

    size_t completed = 0;
    for (const FolderOperation& operation : operations) {
        const FolderRow& row = context.rows[operation.rowIndex];
        std::wstring error;
        if (!SetKnownFolderPathAndVerify(*row.spec->id, operation.target, error)) {
            const bool restored = RestoreRepointedFolders(context, operations, completed + 1);
            NotifyKnownFolderChange();
            std::wstring message = L"Windows refused to redirect " +
                std::wstring(row.spec->label) + L".\n\n" + FriendlyRedirectError(error);
            if (restored) {
                message += L"\n\nCloudNav restored the locations used at the start of this redirection. Any OneDrive backup changes you made remain in effect. The saved setup can be resumed.";
                SetStatus(context, L"Failed: no locations were changed.", true);
            } else {
                message += L"\n\nRollback is incomplete. Click Reset before taking any further action.";
                SetStatus(context, L"Failed: refresh to check the locations.", true);
                context.changed = true;
            }
            MessageBoxW(dialog, message.c_str(), L"CloudNav", MB_OK | MB_ICONERROR);
            return false;
        }
        ++completed;
    }

    NotifyKnownFolderChange();
    CommitRows(context, operations);
    context.changed = true;
    SetStatus(context, std::to_wstring(completed) + L" location(s) redirected without file transfers.");
    return true;
}

bool ApplyOperations(HWND dialog, FolderContext& context,
                     const std::vector<FolderOperation>& operations,
                     TransferChoice transfer) {
    if (context.demoMode) {
        if (context.providers.simulateRepointFailure) {
            const std::wstring message =
                L"Windows refused to redirect Documents.\n\n"
                L"Another Windows special folder still uses the same location. "
                L"This can happen when OneDrive backup still protects this folder.\n\n"
                L"CloudNav restored the previous locations: nothing changed.";
            SetStatus(context, L"Failed: no locations were changed.", true);
            MessageBoxW(dialog, message.c_str(), L"CloudNav", MB_OK | MB_ICONERROR);
            return false;
        }
        CommitRows(context, operations);
        context.changed = true;
        SetStatus(context, L"Test mode: redirections simulated successfully.");
        return true;
    }

    std::wstring error;
    for (const FolderOperation& operation : operations) {
        if (transfer == TransferChoice::Repoint && !PathIsDirectory(operation.target)) {
            error = L"The destination does not exist: " + operation.target;
            SetStatus(context, L"Failed: a destination does not exist.", true);
            MessageBoxW(dialog, error.c_str(), L"CloudNav", MB_OK | MB_ICONERROR);
            return false;
        }
        if (!EnsureTargetDirectory(dialog, operation.target, error)) {
            SetStatus(context, L"Failed: unable to prepare a destination.", true);
            const std::wstring message = L"Unable to create the destination:\n" +
                operation.target + L"\n\n" + error;
            MessageBoxW(dialog, message.c_str(), L"CloudNav", MB_OK | MB_ICONERROR);
            return false;
        }
    }

    if (transfer == TransferChoice::Repoint) {
        return ApplyRepointOperations(dialog, context, operations);
    }

    IKnownFolderManager* manager = nullptr;
    const HRESULT createResult = CoCreateInstance(CLSID_KnownFolderManager, nullptr,
        CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&manager));
    if (FAILED(createResult) || !manager) {
        SetStatus(context, L"The Windows folder manager is unavailable.", true);
        return false;
    }

    for (const FolderOperation& operation : operations) {
        const FolderRow& row = context.rows[operation.rowIndex];
        if (!RedirectFolder(manager, dialog, row, operation.target,
                            transfer, true, error)) {
            manager->Release();
            const std::wstring message = L"Windows cannot prepare " +
                std::wstring(row.spec->label) + L".\n\n" + FriendlyRedirectError(error) +
                L"\n\nNo locations were changed.";
            SetStatus(context, L"Check failed: no locations changed.", true);
            MessageBoxW(dialog, message.c_str(), L"CloudNav", MB_OK | MB_ICONERROR);
            return false;
        }
    }

    size_t completed = 0;
    for (const FolderOperation& operation : operations) {
        FolderRow& row = context.rows[operation.rowIndex];
        if (!RedirectFolder(manager, dialog, row, operation.target,
                            transfer, false, error)) {
            manager->Release();
            const std::wstring message = L"Windows refused to change " +
                std::wstring(row.spec->label) + L".\n\n" + FriendlyRedirectError(error) +
                L"\n\n" + std::to_wstring(completed) + L" change(s) had already been completed.";
            SetStatus(context, L"Transfer failed: see the displayed details.", true);
            MessageBoxW(dialog, message.c_str(), L"CloudNav", MB_OK | MB_ICONERROR);
            return false;
        }
        ++completed;
        row.currentPath = operation.target;
        row.choice = TargetChoice::Keep;
        row.customPath.clear();
    }
    manager->Release();

    NotifyKnownFolderChange();
    context.changed = true;
    SetStatus(context, std::to_wstring(completed) + L" location(s) updated.");
    return true;
}

void ApplyPlan(HWND dialog, FolderContext& context) {
    const PlanProfile profile = AnalyzePlan(context);
    if (profile.hasMirroredCloudChanges && profile.hasOtherChanges) {
        const std::wstring mixedPlanMessage =
            L"This plan needs two separate operations. First apply folders "
            L"between OneDrive and Google Drive using Redirect only, then the other "
            L"folders using Copy.";
        SetStatus(context, L"Apply this plan in two separate steps.", true);
        MessageBoxW(dialog, mixedPlanMessage.c_str(), L"CloudNav",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }
    std::vector<FolderOperation> operations;
    std::wstring error;
    if (!BuildOperations(context, operations, error)) {
        SetStatus(context, error, true);
        MessageBoxW(dialog, error.c_str(), L"CloudNav", MB_OK | MB_ICONERROR);
        return;
    }
    if (operations.empty() && context.pendingPlan.empty()) {
        SetStatus(context, L"No locations changed.");
        return;
    }
    const TransferChoice transfer = context.transfer;
    if (PlanNeedsOneDriveBackupDisable(context, operations) && IsOneDriveBackupActive(context) &&
        transfer != TransferChoice::Repoint) {
        SetStatus(context, L"Already copied? Choose Redirect only to use the existing copy.", true);
        MessageBoxW(dialog,
            L"OneDrive backup protects these folders. If you already copied them, choose Redirect only: "
            L"CloudNav will use the existing destination without reading file contents. Otherwise use Synchronization first. No locations were changed.",
            L"CloudNav — copy before redirecting", MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (context.pendingPlan.empty() && !ConfirmOperations(dialog, context, operations, transfer)) {
        SetStatus(context, L"Cancelled. Nothing was changed.");
        return;
    }
    SetStatus(context, L"Applying folder changes…");
    view::redraw(dialog);
    if (transfer != TransferChoice::Repoint || PrepareOneDriveBackupForGoogle(dialog, context, operations)) {
        if (operations.empty()) {
            ClearFolderRecovery(context);
            SetStatus(context, L"Windows locations checked: setup already complete.");
        } else {
            if (ApplyOperations(dialog, context, operations, transfer)) ClearFolderRecovery(context);
        }
    }
}

#include "folder_view.h"

}  // namespace

int RunFolderRedirectionSelfTest(const std::wstring& resultPath) {
    bool managerRedirected = false;
    bool managerRestored = false;
    bool directRedirected = false;
    bool directRestored = false;
    bool localAliasUnchangedDuringRedirect = false;
    bool localAliasRestored = false;
    std::wstring originalDownloads;
    std::wstring originalDocuments;
    std::wstring originalLocalDocuments;
    const bool readDownloads = ReadKnownFolderPath(FOLDERID_Downloads,
        KF_FLAG_DONT_VERIFY, originalDownloads);
    const bool readDocuments = ReadKnownFolderPath(FOLDERID_Documents,
        KF_FLAG_DONT_VERIFY, originalDocuments);
    const bool readLocalDocuments = ReadKnownFolderPath(FOLDERID_LocalDocuments,
        KF_FLAG_DONT_VERIFY, originalLocalDocuments);

    const std::wstring::size_type separator = resultPath.find_last_of(L"\\/");
    const std::wstring outputDirectory = separator == std::wstring::npos
        ? L"." : resultPath.substr(0, separator);
    const std::wstring downloadsTarget = JoinPath(outputDirectory,
        L"CloudNav-KnownFolder-Test-Downloads");
    const std::wstring documentsTarget = JoinPath(outputDirectory,
        L"CloudNav-KnownFolder-Test-Documents");
    std::wstring error;
    const bool downloadsTargetReady = readDownloads &&
        EnsureTargetDirectory(nullptr, downloadsTarget, error);
    const bool documentsTargetReady = readDocuments && readLocalDocuments &&
        EnsureTargetDirectory(nullptr, documentsTarget, error);

    IKnownFolderManager* manager = nullptr;
    if (downloadsTargetReady && SUCCEEDED(CoCreateInstance(CLSID_KnownFolderManager, nullptr,
        CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&manager))) && manager) {
        PWSTR shellError = nullptr;
        HRESULT result = manager->Redirect(FOLDERID_Downloads, nullptr,
            KF_REDIRECT_CHECK_ONLY, downloadsTarget.c_str(), 0, nullptr, &shellError);
        if (shellError) {
            CoTaskMemFree(shellError);
            shellError = nullptr;
        }
        if (SUCCEEDED(result)) {
            result = manager->Redirect(FOLDERID_Downloads, nullptr,
                static_cast<KF_REDIRECT_FLAGS>(0), downloadsTarget.c_str(), 0, nullptr,
                &shellError);
            if (shellError) {
                CoTaskMemFree(shellError);
                shellError = nullptr;
            }
            std::wstring observed;
            managerRedirected = SUCCEEDED(result) &&
                ReadKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DONT_VERIFY, observed) &&
                PathEquals(observed, downloadsTarget);
        }

        result = manager->Redirect(FOLDERID_Downloads, nullptr,
            static_cast<KF_REDIRECT_FLAGS>(0), originalDownloads.c_str(), 0, nullptr,
            &shellError);
        if (shellError) {
            CoTaskMemFree(shellError);
        }
        std::wstring restoredPath;
        managerRestored = SUCCEEDED(result) &&
            ReadKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DONT_VERIFY, restoredPath) &&
            PathEquals(restoredPath, originalDownloads);
        manager->Release();
    }

    if (documentsTargetReady) {
        directRedirected = SetKnownFolderPathAndVerify(
            FOLDERID_Documents, documentsTarget, error);

        std::wstring observedLocalDocuments;
        localAliasUnchangedDuringRedirect = directRedirected &&
            ReadKnownFolderPath(FOLDERID_LocalDocuments, KF_FLAG_DONT_VERIFY,
                                observedLocalDocuments) &&
            PathEquals(observedLocalDocuments, originalLocalDocuments);

        std::wstring restoreError;
        directRestored = SetKnownFolderPathAndVerify(
            FOLDERID_Documents, originalDocuments, restoreError);

        if (ReadKnownFolderPath(FOLDERID_LocalDocuments, KF_FLAG_DONT_VERIFY,
                                observedLocalDocuments) &&
            !PathEquals(observedLocalDocuments, originalLocalDocuments)) {
            std::wstring aliasRestoreError;
            SetKnownFolderPathAndVerify(FOLDERID_LocalDocuments,
                                        originalLocalDocuments, aliasRestoreError);
        }
        localAliasRestored = ReadKnownFolderPath(FOLDERID_LocalDocuments,
                                                  KF_FLAG_DONT_VERIFY,
                                                  observedLocalDocuments) &&
            PathEquals(observedLocalDocuments, originalLocalDocuments);
    }

    FolderContext wrongDestination;
    wrongDestination.demoMode = true;
    wrongDestination.providers.oneDriveRoot = downloadsTarget;
    wrongDestination.providers.googleDriveRoot = documentsTarget;
    std::vector<FolderOperation> mismatchedPlan{{1, downloadsTarget + L"\\Documents", documentsTarget + L"\\Other"}};
    const bool wrongDestinationRejected = !PrepareOneDriveBackupForGoogle(nullptr, wrongDestination, mismatchedPlan);
    bool recoveryPassed = false;
    bool redirectWithoutContentAccess = false;
    const auto recoveryKey = L"Software\\CloudNav-Recovery-Test-" + std::to_wstring(GetCurrentProcessId());
    HKEY firstUser = nullptr, secondUser = nullptr;
    const bool fixtures = RegCreateKeyExW(HKEY_CURRENT_USER, (recoveryKey + L"\\Alice").c_str(), 0, nullptr, 0,
        KEY_ALL_ACCESS, nullptr, &firstUser, nullptr) == ERROR_SUCCESS &&
        RegCreateKeyExW(HKEY_CURRENT_USER, (recoveryKey + L"\\Bob").c_str(), 0, nullptr, 0,
        KEY_ALL_ACCESS, nullptr, &secondUser, nullptr) == ERROR_SUCCESS;
    if (fixtures) {
        try {
            FolderContext saved;
            saved.providers.oneDriveRoot = downloadsTarget;
            saved.providers.googleDriveRoot = documentsTarget;
            saved.pendingPlan = {{1, downloadsTarget + L"\\Documents", documentsTarget + L"\\Documents"}};
            saved.pendingNeedsRelease = true;
            saved.pendingIdentity = FolderSetupIdentity(saved);
            const auto load = [&] {
                auto restored = std::make_unique<FolderContext>();
                restored->providers = saved.providers;
                for (const auto& spec : kFolderSpecs) { FolderRow row; row.spec = &spec; restored->rows.push_back(row); }
                LoadFolderRecovery(*restored);
                return restored;
            };
            recoveryPassed = RegOverridePredefKey(HKEY_CURRENT_USER, firstUser) == ERROR_SUCCESS && SaveFolderRecovery(saved);
            auto restored = load();
            recoveryPassed = recoveryPassed && !restored->savedPlanInvalid && restored->pendingNeedsRelease &&
                restored->pendingPlan.size() == 1 && restored->pendingPlan.front().target == saved.pendingPlan.front().target;
            recoveryPassed = RegOverridePredefKey(HKEY_CURRENT_USER, secondUser) == ERROR_SUCCESS && recoveryPassed;
            restored = load();
            recoveryPassed = recoveryPassed && restored->pendingPlan.empty() && !restored->savedPlanInvalid;
            recoveryPassed = RegOverridePredefKey(HKEY_CURRENT_USER, firstUser) == ERROR_SUCCESS && recoveryPassed;
            saved.pendingIdentity += ":different-account-or-user";
            recoveryPassed = SaveFolderRecovery(saved) && recoveryPassed;
            restored = load();
            recoveryPassed = recoveryPassed && restored->savedPlanInvalid && restored->pendingPlan.empty();

            // Exercise the production setup and resume paths with files that
            // cannot be opened by a checker, and are absent from the destination.
            const auto source = JoinPath(downloadsTarget, L"Downloads");
            const auto target = JoinPath(documentsTarget, L"Downloads");
            const auto released = JoinPath(outputDirectory, L"CloudNav-KnownFolder-Test-Local");
            const auto sourceFile = JoinPath(source, L"unreadable.txt");
            const auto releasedFile = JoinPath(released, L"unreadable.txt");
            bool ready = EnsureTargetDirectory(nullptr, source, error) &&
                EnsureTargetDirectory(nullptr, target, error) &&
                EnsureTargetDirectory(nullptr, released, error);
            HANDLE sourceHandle = CreateFileW(sourceFile.c_str(), GENERIC_READ | GENERIC_WRITE,
                0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            HANDLE releasedHandle = CreateFileW(releasedFile.c_str(), GENERIC_READ | GENERIC_WRITE,
                0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            const std::string contents = "Keep original fixture content";
            for (HANDLE handle : {sourceHandle, releasedHandle}) {
                DWORD written = 0;
                ready = handle != INVALID_HANDLE_VALUE && WriteFile(handle, contents.data(),
                    static_cast<DWORD>(contents.size()), &written, nullptr) && written == contents.size() && ready;
            }
            FolderContext redirect;
            redirect.providers = saved.providers;
            for (const auto& spec : kFolderSpecs) {
                FolderRow row;
                row.spec = &spec;
                row.redirectable = true;
                redirect.rows.push_back(row);
            }
            redirect.rows[3].defaultPath = released;
            std::vector<FolderOperation> operations{{3, source, target}};
            redirectWithoutContentAccess = ready && SetKnownFolderPathAndVerify(FOLDERID_Downloads, source, error) &&
                PrepareOneDriveBackupForGoogle(nullptr, redirect, operations) && operations.size() == 1 &&
                !redirect.pendingPlan.empty() &&
                PrepareOneDriveBackupForGoogle(nullptr, redirect, operations) && operations.size() == 1;
            // Resume after release must also leave newly created local files alone.
            redirect.pendingNeedsRelease = true;
            redirectWithoutContentAccess = redirectWithoutContentAccess &&
                SetKnownFolderPathAndVerify(FOLDERID_Downloads, released, error) &&
                PrepareOneDriveBackupForGoogle(nullptr, redirect, operations) && operations.size() == 1 &&
                PathEquals(operations.front().source, released) &&
                ApplyRepointOperations(nullptr, redirect, operations);
            for (HANDLE handle : {sourceHandle, releasedHandle}) {
                std::string observed(contents.size(), '\0');
                DWORD read = 0;
                const bool unchanged = handle != INVALID_HANDLE_VALUE &&
                    SetFilePointer(handle, 0, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
                    ReadFile(handle, observed.data(), static_cast<DWORD>(observed.size()), &read, nullptr) &&
                    read == contents.size() && observed == contents;
                redirectWithoutContentAccess = unchanged && redirectWithoutContentAccess;
                if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
            }
            redirectWithoutContentAccess =
                GetFileAttributesW(JoinPath(target, L"unreadable.txt").c_str()) == INVALID_FILE_ATTRIBUTES &&
                SetKnownFolderPathAndVerify(FOLDERID_Downloads, originalDownloads, error) && redirectWithoutContentAccess;
            ClearFolderRecovery(redirect);
            DeleteFileW(sourceFile.c_str());
            DeleteFileW(releasedFile.c_str());
            RemoveDirectoryW(source.c_str());
            RemoveDirectoryW(target.c_str());
            RemoveDirectoryW(released.c_str());
        } catch (...) { recoveryPassed = false; }
    }
    RegOverridePredefKey(HKEY_CURRENT_USER, nullptr);
    if (firstUser) RegCloseKey(firstUser);
    if (secondUser) RegCloseKey(secondUser);
    RegDeleteTreeW(HKEY_CURRENT_USER, recoveryKey.c_str());

    RemoveDirectoryW(downloadsTarget.c_str());
    RemoveDirectoryW(documentsTarget.c_str());
    const bool passed = readDownloads && readDocuments && readLocalDocuments &&
        downloadsTargetReady && documentsTargetReady && managerRedirected &&
        managerRestored && directRedirected && directRestored && localAliasRestored && recoveryPassed &&
        wrongDestinationRejected && redirectWithoutContentAccess;
    const auto jsonBool = [](bool value) { return value ? "true" : "false"; };
    const std::string json = std::string("{\"passed\":") + jsonBool(passed) +
        ",\"recoveryAndUserIsolation\":" + jsonBool(recoveryPassed) +
        ",\"wrongDestinationRejected\":" + jsonBool(wrongDestinationRejected) +
        ",\"redirectWithoutContentAccess\":" + jsonBool(redirectWithoutContentAccess) +
        ",\"managerRedirected\":" + jsonBool(managerRedirected) +
        ",\"managerRestored\":" + jsonBool(managerRestored) +
        ",\"directRedirected\":" + jsonBool(directRedirected) +
        ",\"directRestored\":" + jsonBool(directRestored) +
        ",\"localAliasUnchangedDuringRedirect\":" +
            jsonBool(localAliasUnchangedDuringRedirect) +
        ",\"localAliasRestored\":" + jsonBool(localAliasRestored) + "}\n";
    const std::wstring temporaryResultPath = resultPath + L".tmp";
    HANDLE file = CreateFileW(temporaryResultPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return 2;
    }
    DWORD written = 0;
    const BOOL writeSucceeded = WriteFile(file, json.data(), static_cast<DWORD>(json.size()),
                                          &written, nullptr);
    FlushFileBuffers(file);
    CloseHandle(file);
    if (!writeSucceeded || written != json.size()) {
        DeleteFileW(temporaryResultPath.c_str());
        return 3;
    }
    if (!MoveFileExW(temporaryResultPath.c_str(), resultPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporaryResultPath.c_str());
        return 4;
    }
    return passed ? 0 : 1;
}

std::unique_ptr<view::Page> CreateFolderPage(HWND owner, HINSTANCE,
    const FolderProviders& providers, bool demo, bool preview) {
    return std::make_unique<FolderPage>(owner, providers, demo, preview);
}

}  // namespace cloudnav
