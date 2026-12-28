#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <windowsx.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <iterator>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "logic.h"
#include "migration.h"
#include "migration_logic.h"
#include "migration_report.h"
#include "sync_logic.h"
#include "sync_state.h"
#include "sync_progress.h"
#include "transfer_progress.h"
#include "transfer_tuning.h"
#include "archive_folders.h"
#include "auth_logic.h"
#include "google_oauth_config.h"
#include "resource.h"
#include "version.h"
#include "ui.h"
#include "activity.h"
#include "surface.h"
#include "sync_view_ui.h"

#pragma comment(lib, "bcrypt.lib")

namespace cloudnav {
namespace {

constexpr wchar_t kOneDriveRemote[] = L"cloudnav-onedrive";
constexpr wchar_t kGoogleRemote[] = L"cloudnav-gdrive";
constexpr wchar_t kQuickSyncAccessMarker[] = L".onedrive-gdrive-sync-access";
constexpr unsigned kQuickSyncMaxDeletePercent = 10;
constexpr unsigned kOneDriveInventoryDone = 1u << 0;
constexpr unsigned kGoogleInventoryDone = 1u << 1;
constexpr unsigned kOneDriveHistoryDone = 1u << 2;
constexpr unsigned kGoogleHistoryDone = 1u << 3;
constexpr unsigned kComparisonDone = 1u << 4;
constexpr UINT WM_MIGRATION_PROGRESS = WM_APP + 141;
constexpr UINT WM_MIGRATION_COMPLETE = WM_APP + 142;

using Task = MigrationTask;

const wchar_t* SyncSettingsKey(bool demoMode) {
    return demoMode ? L"Software\\CloudNav\\Demo" : L"Software\\CloudNav";
}

SyncMode LoadSyncMode(bool demoMode) {
    DWORD value = 0, size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, SyncSettingsKey(demoMode), L"SyncDirection", RRF_RT_REG_DWORD,
        nullptr, &value, &size) != ERROR_SUCCESS) return SyncMode::ToGoogle;
    return SyncModeFromSetting(value);
}

bool SaveSyncMode(bool demoMode, SyncMode mode) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, SyncSettingsKey(demoMode), 0, nullptr, 0, KEY_SET_VALUE,
        nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    const DWORD value = static_cast<DWORD>(mode);
    const auto status = RegSetValueExW(key, L"SyncDirection", 0, REG_DWORD,
        reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

struct ProgressUpdate {
    int percent = 0;
    MigrationStage stage = MigrationStage::Preparing;
    std::wstring statistics;
    std::wstring details;
    std::wstring title;
    bool syncMilestone = false;
};

struct CompletionUpdate {
    Task task = Task::None;
    bool success = false;
    bool cancelled = false;
    std::wstring message;
    SyncAnalysis sync;
    std::vector<SyncRow> plan;
    int unattendedCode = -1;
};

struct LiveSync {
    std::wstring path;
    FILETIME started{}, began{};
    std::mutex guard;
    ULONGLONG next = 0, verifying = 0;
    unsigned VerifySeconds() const {
        return verifying ? static_cast<unsigned>((GetTickCount64()-verifying)/1000) : 0;
    }
    enum Stage { Compare, Archives, Transfer, Verify } stage = Compare;
    ItemProgress archives, moves;
    std::string step;
    std::uint64_t read[2]{}, reused = 0, pending = 0;
    ~LiveSync() { if (!path.empty()) DeleteFileW(path.c_str()); }
};

struct DialogContext {
    HWND dialog = nullptr;
    HINSTANCE instance = nullptr;
    bool demoMode = false;
    bool quickSync = false;
    bool running = false;
    bool closeRequested = false;
    bool analyzed = false;
    bool copied = false;
    bool oneDriveReady = false;
    bool googleReady = false;
    bool sawAnalyzeProgress = false;
    bool sawHistoryProgress = false;
    bool sawCopyProgress = false;
    bool sawVerifyProgress = false;
    bool indeterminate = false;
    bool progressConsistent = true;
    int operationPercent = 0;
    bool cancellationConsistent = true;
    SyncAnalysis sync;
    std::vector<SyncRow> plan;
    std::vector<unsigned char> deletionSelection;
    SyncMode mode = SyncMode::ToGoogle;
    TransferProgress transferProgress;
    TransferBatches transferBatches;
    TransferTuning tuning;
    size_t archivedFolders = 0;
    std::unique_ptr<LiveSync> live;
    std::atomic<unsigned> statisticsUpdates = 0;
    std::atomic<unsigned> inventoryReads = 0;
    bool fullInventory = false;
    size_t archiveCandidates = 0, archiveListings = 0;
    ULONGLONG archiveMs = 0;
    std::atomic<unsigned> processStarts = 0;
    std::atomic<unsigned> listingProgressUpdates = 0;
    std::atomic<unsigned> inventoryProgressUpdates = 0;
    std::atomic<unsigned> analysisMilestones = 0;
    std::atomic<unsigned> verificationMilestones = 0;
    std::atomic<bool> analysisActive = false;
    std::atomic<bool> listingFailed = false;
    bool parallelListing = false;
    std::wstring listingStatus[2];
    unsigned peakChildProcesses = 0;
    Task task = Task::None;
    std::wstring demoResultPath;
    std::wstring runtimePath;
    std::wstring configPath;
    std::wstring logPath;
    std::wstring oneDrivePath = L"cloudnav-onedrive:";
    std::wstring googlePath = L"cloudnav-gdrive:";
    HANDLE worker = nullptr;
    std::vector<HANDLE> childProcesses;
    CRITICAL_SECTION processLock = {};
    std::atomic<bool> cancelRequested = false;
    std::string historyBinding;
    std::string accessMarker;
    std::wstring cloudRootIds[2];
    std::wstring cloudLockId;
    std::wstring cloudLockParentId;
    std::wstring fixtureRoot;
    std::string syncTestStopAfter; // Set only by isolated synthetic self-tests.
    HANDLE job = nullptr;
    DialogContext() {
        job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (job && !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
            CloseHandle(job); job = nullptr;
        }
    }
    ~DialogContext() { if (job) CloseHandle(job); }
};

std::wstring Utf8ToWide(const std::string& value) {
    if (value.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring result(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), needed);
    return result;
}

std::wstring LocalAppDataPath() {
    PWSTR path = nullptr;
    std::wstring result;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &path)) && path) {
        result = path;
        CoTaskMemFree(path);
    }
    return result;
}

bool EnsureParentDirectory(const std::wstring& filePath) {
    const size_t slash = filePath.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return true;
    const std::wstring directory = filePath.substr(0, slash);
    return SHCreateDirectoryExW(nullptr, directory.c_str(), nullptr) == ERROR_SUCCESS ||
           GetLastError() == ERROR_ALREADY_EXISTS || GetFileAttributesW(directory.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool ResourceMatchesFile(HINSTANCE instance, const std::wstring& path) {
    HRSRC resource = FindResourceW(instance, MAKEINTRESOURCEW(IDR_RCLONE_EXE), RT_RCDATA);
    if (!resource) return false;
    const DWORD size = SizeofResource(instance, resource);
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fileSize = {};
    bool matches = GetFileSizeEx(file, &fileSize) && fileSize.QuadPart == size;
    HGLOBAL loaded = LoadResource(instance, resource);
    const BYTE* expected = loaded ? static_cast<const BYTE*>(LockResource(loaded)) : nullptr;
    std::vector<BYTE> buffer(64 * 1024);
    DWORD offset = 0;
    while (matches && offset < size) {
        DWORD read = 0;
        const DWORD wanted = std::min<DWORD>(static_cast<DWORD>(buffer.size()), size - offset);
        if (!ReadFile(file, buffer.data(), wanted, &read, nullptr) || read != wanted ||
            !expected || memcmp(buffer.data(), expected + offset, wanted) != 0) matches = false;
        offset += read;
    }
    CloseHandle(file);
    return matches;
}

bool ExtractRclone(HINSTANCE instance, std::wstring& path, std::wstring& error, const std::wstring& fixtureRoot = {}) {
    const std::wstring root = fixtureRoot.empty() ? LocalAppDataPath() + L"\\CloudNav\\Runtime" : fixtureRoot;
    path = root + L"\\rclone-v1.75.0-cloudnav.11.exe";
    if (ResourceMatchesFile(instance, path)) return true;
    HRSRC resource = FindResourceW(instance, MAKEINTRESOURCEW(IDR_RCLONE_EXE), RT_RCDATA);
    if (!resource) { error = L"The embedded rclone resource was not found."; return false; }
    HGLOBAL loaded = LoadResource(instance, resource);
    const void* bytes = loaded ? LockResource(loaded) : nullptr;
    const DWORD size = SizeofResource(instance, resource);
    if (!bytes || !size || !EnsureParentDirectory(path)) { error = L"Unable to prepare the transfer engine."; return false; }
    const std::wstring temporary = path + L".tmp";
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) { error = L"Unable to extract the transfer engine."; return false; }
    DWORD written = 0;
    const bool writtenOk = WriteFile(file, bytes, size, &written, nullptr) && written == size;
    CloseHandle(file);
    if (!writtenOk || !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary.c_str());
        error = L"Unable to update the transfer engine.";
        return false;
    }
    if (!ResourceMatchesFile(instance, path)) { error = L"Transfer engine verification failed."; return false; }
    return true;
}

std::wstring AnalysisProgressTitle(unsigned milestones, Task task) {
    const auto steps = AnalysisStepsCompleted(milestones);
    if (task == Task::QuickSync)
        return L"Analyzing differences (" + std::to_wstring(steps) + L" of 5 analysis steps)";
    return std::wstring(MigrationStageTitle(MigrationStage::Analyzing)) + L" — " +
        std::to_wstring(steps * 20) + L"% (" + std::to_wstring(steps) + L" of 5 steps)";
}

void PostProgress(DialogContext& context, int percent, MigrationStage stage,
                  const std::wstring& statistics) {
    if (!context.dialog) return;
    auto* update = new ProgressUpdate{percent, stage, statistics, MigrationStageDetails(stage)};
    if (stage == MigrationStage::Analyzing && context.analysisActive) {
        const auto milestones = context.analysisMilestones.load();
        update->percent = AnalysisProgressPercent(milestones);
        update->title = AnalysisProgressTitle(milestones, context.task);
    }
    if (!PostMessageW(context.dialog, WM_MIGRATION_PROGRESS, 0, reinterpret_cast<LPARAM>(update))) delete update;
}

double ProgressTime() { return static_cast<double>(GetTickCount64()) / 1000.0; }

bool WriteEvidence(const std::wstring& path, const std::string& json);

// Only the local sync mutex owner publishes. Parallel readers may heartbeat
// concurrently. Stage changes and archive completions occur on the worker.
void PublishProgress(DialogContext& context, const TransferProgress::Display* transfer = nullptr) noexcept {
    if (!context.live) return;
    try {
        auto& live = *context.live;
        std::lock_guard<std::mutex> lock(live.guard);
        const auto now = GetTickCount64();
        if (now < live.next) return;
        live.next = now + 1000;
        std::uint64_t done = 0, total = 0, bytes = 0, totalBytes = 0;
        double eta = -1;
        const auto seconds = static_cast<double>(now) / 1000.0;
        int percent = -1;
        if (live.stage == LiveSync::Verify && live.moves.total) {
            done = live.moves.done;
            total = live.moves.total;
            percent = static_cast<int>(100 * done / total);
            eta = live.moves.Eta(seconds);
            if (context.dialog && !context.cancelRequested) {
                const bool remove = live.step == "remove";
                const auto idle = static_cast<unsigned>(seconds - live.moves.last);
                const auto stats = std::to_wstring(done) + L" of " + std::to_wstring(total) +
                    (remove ? L" old copies processed" : L" file pairs checked") +
                    L" · " + std::to_wstring(percent) + L"% · " + std::to_wstring(live.pending) + L" pending";
                auto* update = new ProgressUpdate{(remove ? 82 : 80) + 2 * percent / 100, MigrationStage::Verifying, stats,
                    !live.moves.retryReason.empty() ? Utf8ToWide(live.moves.retryReason) + L" · " + RetryCountdown(live.moves.RetrySeconds(seconds)) :
                    idle >= 15 ? L"No file completed for " + std::to_wstring(idle) + L" s · ETA unavailable" :
                        eta >= 0 ? FormatEta(eta) + L" for this step" : L"Measuring this step’s speed…",
                    remove ? L"Rechecking and retiring old copies" : L"Verifying moved files", true};
                if (!PostMessageW(context.dialog, WM_MIGRATION_PROGRESS, 0, reinterpret_cast<LPARAM>(update))) delete update;
            }
        } else if (live.stage == LiveSync::Archives) {
            done = live.archives.done;
            total = live.archives.total;
            percent = static_cast<int>(100 * done / total);
            eta = live.archives.Eta(ProgressTime());
            if (context.dialog && !context.cancelRequested) {
                auto* update = new ProgressUpdate{AnalysisProgressPercent(context.analysisMilestones), MigrationStage::History,
                    std::to_wstring(done) + L" of " + std::to_wstring(total) + L" archive entries checked",
                    eta >= 0 ? FormatEta(eta) + L" for this step" : L"Estimating time remaining…", L"Checking recovery archives"};
                if (!PostMessageW(context.dialog, WM_MIGRATION_PROGRESS, 0, reinterpret_cast<LPARAM>(update))) delete update;
            }
        } else if (live.stage == LiveSync::Transfer && transfer) {
            const auto& p = context.transferProgress;
            done = p.CompletedFiles(); total = p.TotalFiles();
            bytes = p.CompletedBytes(); totalBytes = p.TotalBytes();
            percent = transfer->percent; eta = transfer->eta;
        }
        if (live.path.empty()) return;
        FILETIME current{};
        GetSystemTimeAsFileTime(&current);
        const auto ticks = [](FILETIME t) { return (static_cast<std::uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
        WriteEvidence(live.path, SyncJson{{"pid", GetCurrentProcessId()}, {"started", ticks(live.started)},
            {"began", ticks(live.began)}, {"updated", ticks(current)}, {"manual", context.dialog != nullptr},
            {"mode", context.dialog ? context.mode : SyncMode::Bidirectional}, {"stage", live.stage},
            {"done", done}, {"total", total}, {"percent", percent}, {"step", live.step},
            {"pending", live.pending}, {"reused", live.reused}, {"oneDriveRead", live.read[0]}, {"googleRead", live.read[1]},
            {"idleSeconds", live.moves.total ? static_cast<unsigned>(seconds - live.moves.last) : 0},
            {"retryReason", live.moves.retryReason}, {"retrySeconds", live.moves.RetrySeconds(seconds)},
            {"eta", eta}, {"batchEta", transfer && transfer->batchEta},
            {"verifyingSeconds",live.VerifySeconds()}, {"bytes", bytes}, {"totalBytes", totalBytes}}.dump());
    } catch (...) {} // Progress reporting cannot abort the sync.
}

void StartProgress(DialogContext& context) noexcept {
    try {
        auto live = std::make_unique<LiveSync>();
        FILETIME exit{}, kernel{}, user{};
        if (!GetProcessTimes(GetCurrentProcess(), &live->started, &exit, &kernel, &user)) return;
        GetSystemTimeAsFileTime(&live->began);
        if (context.task == Task::Copy) live->stage = LiveSync::Transfer;
        if (context.task != Task::Analyze)
            live->path = LocalAppDataPath() + L"\\CloudNav\\Migration\\scheduled-sync-progress.json";
        context.live = std::move(live);
        PublishProgress(context);
    } catch (...) {}
}

void ChangeStage(DialogContext& context, LiveSync::Stage stage) {
    if (!context.live || context.live->stage == stage) return;
    context.live->stage = stage;
    if (stage==LiveSync::Verify) context.live->verifying=GetTickCount64();
    context.live->next = 0;
    PublishProgress(context);
}

// Called between phases, when no parallel inventory workers are running.
void VerificationStep(DialogContext& context, const char* step, size_t total = 0) {
    if (!context.live) return;
    auto& live = *context.live;
    live.step = step;
    live.moves = {};
    live.moves.total = total;
    live.moves.last = ProgressTime();
    live.pending = context.transferBatches.pendingMoves.size();
    live.read[0] = live.read[1] = live.next = 0;
    PublishProgress(context);
}

void PostTransferProgress(DialogContext& context, TransferProgress& progress, double now, bool folder = false) {
    auto display = progress.Format(now);
    if (folder) {
        display.details = L"Checking folder contents and moving approved files to the archive…";
        display.eta = -1;
    }
    PublishProgress(context, &display);
    if (!context.dialog) return;
    auto* update = new ProgressUpdate{display.percent, MigrationStage::Copying, display.text, display.details};
    if (!PostMessageW(context.dialog, WM_MIGRATION_PROGRESS, 0, reinterpret_cast<LPARAM>(update))) delete update;
}

void PostListingProgress(DialogContext& context, bool oneDrive, MigrationStage stage, const std::wstring& text) {
    if (!context.parallelListing) { PostProgress(context, -1, stage, text); return; }
    EnterCriticalSection(&context.processLock);
    context.listingStatus[oneDrive ? 0 : 1] = text;
    if (context.dialog) {
        const bool analysis = stage == MigrationStage::Analyzing && context.analysisActive;
        const auto milestones = context.analysisMilestones.load();
        auto* update = new ProgressUpdate{analysis ? AnalysisProgressPercent(milestones) : -1,
            stage, context.listingStatus[0], context.listingStatus[1],
            analysis ? AnalysisProgressTitle(milestones, context.task) : L""};
        if (!PostMessageW(context.dialog, WM_MIGRATION_PROGRESS, 0, reinterpret_cast<LPARAM>(update))) delete update;
    }
    LeaveCriticalSection(&context.processLock);
}

std::string ReadSyncFile(const std::wstring& path);

void PostHistoryProgress(DialogContext& context, const wchar_t* title) {
    if (!context.dialog) return;
    EnterCriticalSection(&context.processLock);
    const bool analysis = context.analysisActive;
    const auto milestones = context.analysisMilestones.load();
    auto* update = new ProgressUpdate{analysis ? AnalysisProgressPercent(milestones) : -1, MigrationStage::History,
        context.listingStatus[0].empty() ? L"OneDrive — waiting for inventory" : context.listingStatus[0],
        context.listingStatus[1].empty() ? L"Google Drive — waiting for inventory" : context.listingStatus[1],
        analysis && context.parallelListing ? AnalysisProgressTitle(milestones, context.task) : title};
    if (!PostMessageW(context.dialog, WM_MIGRATION_PROGRESS, 0, reinterpret_cast<LPARAM>(update))) delete update;
    LeaveCriticalSection(&context.processLock);
}

void PostAnalysisMilestone(DialogContext& context, unsigned milestone) {
    if (!context.analysisActive || context.cancelRequested) return;
    EnterCriticalSection(&context.processLock);
    const auto previous = context.analysisMilestones.fetch_or(milestone);
    const auto current = previous | milestone;
    if (current != previous && context.dialog) {
        auto* update = new ProgressUpdate{AnalysisProgressPercent(current), MigrationStage::Analyzing,
            context.listingStatus[0], context.listingStatus[1], AnalysisProgressTitle(current, context.task)};
        if (!PostMessageW(context.dialog, WM_MIGRATION_PROGRESS, 0, reinterpret_cast<LPARAM>(update))) delete update;
    }
    LeaveCriticalSection(&context.processLock);
}

void PostSyncMilestone(DialogContext& context, int percent, MigrationStage stage, const wchar_t* title) {
    if (!context.dialog || !IsSyncTask(context.task) || context.cancelRequested) return;
    EnterCriticalSection(&context.processLock);
    auto* update = new ProgressUpdate{percent, stage, context.listingStatus[0], context.listingStatus[1], title, true};
    if (!PostMessageW(context.dialog, WM_MIGRATION_PROGRESS, 0, reinterpret_cast<LPARAM>(update))) delete update;
    LeaveCriticalSection(&context.processLock);
}

struct MoveBatch {
    bool remove = false, invalid = false;
    std::map<std::string, const SyncMove*> expected;
    std::string failed;

    void Receipt(DialogContext& context, const std::string& line) {
        const auto row = SyncJson::parse(line, nullptr, false);
        if (!row.is_object()) return;
        if (!row.contains("to") || !row.contains("object")) {
            if (context.live) context.live->moves.Retry(row, ProgressTime());
            return;
        }
        try {
            const auto path = row.at("object").get<std::string>();
            const auto it = expected.find(path);
            const auto status = row.at("msg").get<std::string>();
            if (it == expected.end() || it->second->to != row.at("to")) { invalid = true; return; }
            if (status == "Stopped") { failed = path; return; }
            if (status == "Pending") {
                context.transferBatches.pendingMoves[path] = row.at("reason").get<std::string>();
            } else if (remove && status == "Deleted") {
                const auto action = it->second->onGoogle ? SyncAction::MoveOneDrive : SyncAction::MoveGoogle;
                context.transferProgress.ConfirmMove(context.transferBatches.actions.at(action), path, ProgressTime());
            } else if (remove || status != "Verified") { invalid = true; return; }
            expected.erase(it);
            if (context.live) {
                auto& live = *context.live;
                live.moves.Complete(ProgressTime());
                live.pending = context.transferBatches.pendingMoves.size();
                if (row.value("reused", false)) ++live.reused;
            }
        } catch (...) { invalid = true; }
    }
};

bool RunProcess(DialogContext& context, const std::vector<std::wstring>& arguments,
                MigrationStage stage, std::wstring& error, DWORD* processExitCode = nullptr, AnalysisReport* report = nullptr,
                std::string* captured = nullptr, bool privateOutput = false, TransferProgress* transferProgress = nullptr,
                const std::wstring& inventoryCache = {}, MoveBatch* moves = nullptr) {
    // Let an in-flight lock request return its ID and always finish the
    // corresponding unlock. Both run with the shared-history timeouts.
    const bool backend = stage == MigrationStage::History && arguments.size() >= 2 && arguments[0] == L"backend";
    const bool unlocking = backend && arguments[1] == L"cloudnav-unlock";
    const bool lockCommand = unlocking || (backend && arguments[1] == L"cloudnav-lock");
    const auto cancelled = [&] { return context.cancelRequested || (captured && !privateOutput && context.listingFailed); };
    if (!unlocking && cancelled()) return false;
    if (!context.job) { error = L"Unable to contain the transfer processes."; return false; }
    const auto inventoryProgress = inventoryCache.empty() ? L"" : inventoryCache + L".progress-" + std::to_wstring(GetCurrentProcessId());
    if (!inventoryProgress.empty()) DeleteFileW(inventoryProgress.c_str());
    // Serialize only process creation, so concurrent children cannot inherit
    // each other's temporary inheritable pipe handles.
    static std::mutex launchMutex;
    std::unique_lock<std::mutex> launchLock(launchMutex);
    SECURITY_ATTRIBUTES security = {sizeof(security), nullptr, TRUE};
    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (!CreatePipe(&readPipe, &writePipe, &security, 64 * 1024)) { error = L"Unable to read progress."; return false; }
    SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    std::wstring command = QuoteArgument(context.runtimePath);
    for (const auto& argument : arguments) command += L" " + QuoteArgument(argument);
    if (stage != MigrationStage::Connecting && stage != MigrationStage::Preparing) {
        if (!context.cloudRootIds[0].empty()) command += L" --onedrive-root-folder-id " + QuoteArgument(context.cloudRootIds[0]);
        if (!context.cloudRootIds[1].empty()) command += L" --drive-root-folder-id " + QuoteArgument(context.cloudRootIds[1]);
    }
    if (transferProgress) command += L" --log-level INFO";
    const std::wstring combinedPath = context.logPath + L".analysis-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    if (report) command += L" --combined " + QuoteArgument(combinedPath);
    std::vector<wchar_t> mutableCommand(command.begin(), command.end());
    mutableCommand.push_back(L'\0');
    STARTUPINFOW startup = {sizeof(startup)};
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = writePipe;
    startup.hStdError = writePipe;
    HANDLE nullInput = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    startup.hStdInput = nullInput;
    PROCESS_INFORMATION process = {};
    // Bind every operation to this configuration, not ambient rclone remotes,
    // filters, credentials or destructive flags inherited from another tool.
    std::vector<wchar_t> environment;
    LPWCH inherited = GetEnvironmentStringsW();
    if (inherited) {
        for (const wchar_t* entry = inherited; *entry; entry += wcslen(entry) + 1) {
            if (_wcsnicmp(entry, L"RCLONE_", 7) != 0)
                environment.insert(environment.end(), entry, entry + wcslen(entry) + 1);
        }
        FreeEnvironmentStringsW(inherited);
    }
    environment.push_back(0);
    if (environment.size() == 1) environment.push_back(0);
    const BOOL created = CreateProcessW(context.runtimePath.c_str(), mutableCommand.data(), nullptr, nullptr,
                                        TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED, environment.data(), nullptr, &startup, &process);
    if (nullInput != INVALID_HANDLE_VALUE) CloseHandle(nullInput);
    CloseHandle(writePipe);
    if (!created) { CloseHandle(readPipe); error = L"Unable to start the transfer engine."; return false; }
    if (!AssignProcessToJobObject(context.job, process.hProcess)) {
        TerminateProcess(process.hProcess, ERROR_CANCELLED);
        CloseHandle(process.hThread); CloseHandle(process.hProcess); CloseHandle(readPipe);
        error = L"Unable to contain the transfer engine."; return false;
    }
    ResumeThread(process.hThread);
    ++context.processStarts;
    CloseHandle(process.hThread);
    EnterCriticalSection(&context.processLock);
    if (!lockCommand) context.childProcesses.push_back(process.hProcess);
    context.peakChildProcesses = (std::max)(context.peakChildProcesses, static_cast<unsigned>(context.childProcesses.size()));
    if (!lockCommand && cancelled()) TerminateProcess(process.hProcess, ERROR_CANCELLED);
    LeaveCriticalSection(&context.processLock);
    launchLock.unlock();

    context.statisticsUpdates = 0;
    const bool listingOneDrive = arguments.size() > 1 && arguments[1] == context.oneDrivePath;
    const ULONGLONG listingStarted = GetTickCount64();
    // Metadata commands have their own status and must not replace provider rows.
    if (!moves && stage != MigrationStage::History) {
        if (privateOutput) PostProgress(context, -1, stage, L"Connecting account — complete browser sign-in if it opens.");
        else if (captured) PostListingProgress(context, listingOneDrive, stage, SyncListingProgress(listingOneDrive, 0, 0));
        else if (transferProgress) PostTransferProgress(context, *transferProgress, ProgressTime());
        else PostProgress(context, -1, stage, stage == MigrationStage::Copying
            ? L"Preparing copy — opening selected files…"
            : L"Reading accounts — waiting for initial statistics…");
    }
    std::string pending;
    size_t receivedFiles = 0;
    ULONGLONG lastInventoryUpdate = GetTickCount64();
    ULONGLONG nextHeartbeat = listingStarted;
    char buffer[64 * 1024];
    DWORD read = 0;
    HANDLE log = (captured || privateOutput) ? INVALID_HANDLE_VALUE : CreateFileW(context.logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    for (;;) {
        if (!lockCommand && cancelled()) TerminateProcess(process.hProcess, ERROR_CANCELLED);
        // A blocking pipe read freezes progress during provider enumeration.
        // Poll availability so even a silent listing gets an honest heartbeat.
        const auto now = GetTickCount64();
        if (!transferProgress && now >= nextHeartbeat) {
            PublishProgress(context);
            nextHeartbeat = now + 1000;
        }
        if (privateOutput && now - listingStarted > 300000) {
            TerminateProcess(process.hProcess, ERROR_TIMEOUT);
        }
        if (captured && !privateOutput && stage != MigrationStage::History && now - lastInventoryUpdate >= 1000) {
            const auto elapsed = (now - listingStarted) / 1000;
            const auto data = inventoryProgress.empty() ? std::string() : ReadSyncFile(inventoryProgress);
            auto progress = SyncInventoryProgress(listingOneDrive, data, elapsed);
            if (context.live && !inventoryProgress.empty()) {
                const auto page = SyncJson::parse(data, nullptr, false);
                const auto count = page.is_object() && page.contains("items") && page["items"].is_number_unsigned() ?
                    page["items"].get<std::uint64_t>() : 0;
                std::lock_guard<std::mutex> lock(context.live->guard);
                auto& seen = context.live->read[listingOneDrive ? 0 : 1];
                seen = (std::max)({seen, count, static_cast<std::uint64_t>(receivedFiles)});
            }
            if (!progress.empty()) ++context.inventoryProgressUpdates;
            if (progress.empty()) progress = SyncListingProgress(listingOneDrive, receivedFiles, elapsed);
            PostListingProgress(context, listingOneDrive, stage, progress);
            ++context.listingProgressUpdates;
            lastInventoryUpdate = now;
        }
        if (transferProgress && now - lastInventoryUpdate >= 1000) {
            PostTransferProgress(context, *transferProgress, static_cast<double>(now) / 1000.0, captured != nullptr);
            lastInventoryUpdate = now;
        }
        DWORD available = 0;
        if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr)) break;
        if (!available) {
            if (WaitForSingleObject(process.hProcess, 10) == WAIT_OBJECT_0) {
                // Drain final bytes written just before the process exited.
                if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr) || !available) break;
            } else continue;
        }
        if (!ReadFile(readPipe, buffer, (std::min)(available, static_cast<DWORD>(sizeof(buffer))), &read, nullptr) || !read) break;
        if (captured) captured->append(buffer, read);
        if (privateOutput && captured && captured->size() > 4 * 1024 * 1024) {
            TerminateProcess(process.hProcess, ERROR_BUFFER_OVERFLOW);
        }
        if (privateOutput || (captured && stage == MigrationStage::History)) continue;
        if (log != INVALID_HANDLE_VALUE) {
            DWORD logged = 0;
            WriteFile(log, buffer, read, &logged, nullptr);
        }
        pending.append(buffer, read);
        size_t newline = 0;
        while ((newline = pending.find('\n')) != std::string::npos) {
            const std::string line = pending.substr(0, newline);
            pending.erase(0, newline + 1);
            if (captured) {
                // lsjson emits one compact object per line. This is only a
                // heartbeat count; validate the complete inventory once below.
                if (line.find("\"IsDir\":false") != std::string::npos) ++receivedFiles;
                continue;
            }
            if (moves) { moves->Receipt(context, line); continue; }
            if (report) report->Log(line);
            if (transferProgress) {
                transferProgress->Log(line, ProgressTime());
                context.tuning.Observe(line, ProgressTime());
            }
            MigrationStatistics stats;
            if (ParseMigrationStatistics(line, stats)) {
                ++context.statisticsUpdates;
                if (!transferProgress && stage != MigrationStage::History) {
                    const auto progress = FormatMigrationProgress(stage, stats);
                    PostProgress(context, progress.percent, stage, progress.text);
                }
            }
        }
    }
    if (moves && !pending.empty()) moves->Receipt(context, pending);
    if (transferProgress && !pending.empty()) {
        transferProgress->Log(pending, ProgressTime());
        context.tuning.Observe(pending, ProgressTime());
    }
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    CloseHandle(readPipe);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exitCode = ERROR_GEN_FAILURE;
    GetExitCodeProcess(process.hProcess, &exitCode);
    // A folder command emits a receipt for only part of the current batch.
    if (transferProgress && !captured) {
        transferProgress->EndBatch(exitCode == 0 && !context.cancelRequested, ProgressTime());
        PostTransferProgress(context, *transferProgress, ProgressTime());
    }
    if (processExitCode) *processExitCode = exitCode;
    EnterCriticalSection(&context.processLock);
    context.childProcesses.erase(std::remove(context.childProcesses.begin(), context.childProcesses.end(), process.hProcess), context.childProcesses.end());
    LeaveCriticalSection(&context.processLock);
    CloseHandle(process.hProcess);
    if (report) {
        std::ifstream combined(combinedPath, std::ios::binary);
        if (combined) report->Combined(combined);
        else report->malformed = true;
        combined.close();
        DeleteFileW(combinedPath.c_str());
        report->complete = exitCode == 0 && !context.cancelRequested && !report->malformed && report->Count('!') == 0;
    }
    if ((!lockCommand && context.cancelRequested) || exitCode == ERROR_CANCELLED) return false;
    if (exitCode != 0) {
        error = privateOutput ? L"Account connection or root check failed (code " + std::to_wstring(exitCode) +
            L"). Check your sign-in and drive permissions, then reconnect. Authentication output is not logged." :
            L"rclone reported an error (code " + std::to_wstring(exitCode) + L"). Log: " + context.logPath;
        return false;
    }
    if (report && !report->complete) {
        error = L"The analysis report is incomplete. Analyze again before copying.";
        return false;
    }
    return true;
}

std::string ReadSyncFile(const std::wstring& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

std::wstring SyncStatePath(const DialogContext& context) {
    return context.configPath + L".sync-state.json";
}

std::string SyncBinding(const DialogContext& context) {
    auto identity = SyncBindingMaterial(ReadSyncFile(context.configPath));
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        throw std::runtime_error("Account fingerprint unavailable");
    unsigned char digest[32] = {};
    const auto status = BCryptHash(algorithm, nullptr, 0, reinterpret_cast<PUCHAR>(identity.data()),
        static_cast<ULONG>(identity.size()), digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0) throw std::runtime_error("Account fingerprint unavailable");
    std::string result;
    for (auto byte : digest) { result += "0123456789abcdef"[byte >> 4]; result += "0123456789abcdef"[byte & 15]; }
    return result;
}

std::string WideToUtf8(const std::wstring& value) {
    if (value.empty()) return {};
    const int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (count <= 0) return "Invalid Unicode";
    std::string result(static_cast<size_t>(count), 0);
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), result.data(), count, nullptr, nullptr);
    return result;
}

bool ProbeAccount(DialogContext& context, const std::wstring& config, const std::wstring& remote, std::wstring& error) {
    std::string output;
    const bool success = RunProcess(context, {L"lsd", remote + L":", L"--config", config, L"--retries", L"1",
        L"--low-level-retries", L"1", L"--contimeout", L"15s", L"--timeout", L"30s"},
        MigrationStage::Connecting, error, nullptr, nullptr, &output, true);
    if (!success) {
        const auto details = AuthFailureDetails(output);
        if (!details.empty()) error += L"\n" + details;
    }
    return success;
}

bool ConnectAccount(DialogContext& context, bool oneDrive, std::wstring& error) {
    const std::wstring remote = oneDrive ? kOneDriveRemote : kGoogleRemote;
    const auto remoteName = WideToUtf8(remote);
    const auto original = ReadSyncFile(context.configPath);
    const auto fields = AuthFields(original, remoteName);
    const bool existing = !fields.empty();
    const auto preferredDrive = fields.find("drive_id") == fields.end() ? std::string() : fields.at("drive_id");
    std::wstring googleClientId;
    std::wstring googleClientSecret;
    if (!oneDrive) {
        const auto selected = SelectGoogleClient(fields, WideToUtf8(kGoogleOAuthClientId), WideToUtf8(kGoogleOAuthClientSecret));
        googleClientId = Utf8ToWide(selected.first);
        googleClientSecret = Utf8ToWide(selected.second);
        if (googleClientId.empty() || googleClientSecret.empty()) {
            error = L"This CloudNav build has no dedicated Google OAuth client.";
            return false;
        }
    }
    // Same-directory staging permits atomic replacement. No provider failure
    // can leave a new token-only remote in the live configuration.
    const auto staged = context.configPath + L".auth-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    struct Cleanup { std::wstring path; ~Cleanup() { DeleteFileW(path.c_str()); } } cleanup{staged};
    if (!WriteEvidence(staged, original)) { error = L"Unable to stage account configuration."; return false; }
    auto args = AuthenticationArguments(oneDrive, existing, remote, staged, googleClientId, googleClientSecret);
    if (!oneDrive && (fields.find("client_id") == fields.end() || fields.at("client_id") != WideToUtf8(googleClientId)))
        args.push_back(L"token="); // New application identity requires this user's new browser authorization.
    const bool complete = CompleteAuth([&](bool continuation, const std::string& state, const std::string& answer, std::string& output) {
        auto command = continuation ? AuthenticationContinuationArguments(oneDrive, remote, staged,
            Utf8ToWide(state), Utf8ToWide(answer),
            googleClientId, googleClientSecret) : args;
        const bool success = RunProcess(context, command, MigrationStage::Connecting, error, nullptr, nullptr, &output, true);
        if (!success) {
            const auto details = AuthFailureDetails(output);
            if (!details.empty()) error += L"\n" + details;
        }
        return success;
    }, [&](const SyncJson& option, std::string& answer) {
        return !context.cancelRequested && AutomaticAuthAnswer(option, oneDrive, preferredDrive, answer);
    }, error);
    if (!complete) {
        if (error.empty() && !context.cancelRequested)
            error = L"Account setup did not complete. Reconnect to try again.";
        return false;
    }
    const auto stagedConfig = ReadSyncFile(staged);
    if (!AuthReady(stagedConfig, remoteName, oneDrive)) {
        error = L"Account setup is incomplete. Reconnect so CloudNav can identify the account drive."; return false;
    }
    if (!ProbeAccount(context, staged, remote, error) || context.cancelRequested) return false;
    if (ReadSyncFile(context.configPath) != original) { error = L"Account configuration changed during setup. Reconnect to try again."; return false; }
    if (!MoveFileExW(staged.c_str(), context.configPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = L"Unable to save the validated account configuration."; return false;
    }
    return true;
}

// Only inspect new output from a failed, provider-specific probe. Never
// forward raw engine output, paths, or credentials into the activity UI.
const wchar_t* AccountHint(const std::wstring& log, std::uintmax_t start) noexcept {
    try {
        std::error_code ec;
        const auto end = std::filesystem::file_size(log, ec);
        if (ec || end <= start) return L"";
        const auto count = (std::min<std::uintmax_t>)(8192, end - start);
        std::ifstream input(log, std::ios::binary);
        input.seekg(static_cast<std::streamoff>(end - count));
        std::string tail(static_cast<size_t>(count), '\0');
        if (!input.read(tail.data(), static_cast<std::streamsize>(count))) return L"";
        const auto has = [&](const char* text) { return tail.find(text) != std::string::npos; };
        if (has("invalid_grant") && (has("oauth2:") || has("AADSTS"))) return L" Account authorization expired.";
        if (has("RATE_LIMIT_EXCEEDED") || has("rateLimitExceeded") || has("429 Too Many Requests"))
            return L" Service quota exceeded.";
        if (has("i/o timeout") || has("network is unreachable") || has("context deadline exceeded"))
            return L" Network request timed out.";
    } catch (...) {}
    return L"";
}

template<class ReadAccount>
bool ReadAccountsInParallel(DialogContext& context, ReadAccount readAccount, std::wstring& error, int count = 2) {
    const auto binding = SyncBinding(context);
    const auto originalConfig = ReadSyncFile(context.configPath);
    const auto configPrefix = context.configPath + L".parallel-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    struct ListingConfigs {
        std::vector<std::wstring> paths;
        ~ListingConfigs() { for (const auto& path : paths) DeleteFileW(path.c_str()); }
    } configs;
    for (int i = 0; i < count; ++i) configs.paths.push_back(configPrefix + L"-" + std::to_wstring(i) + L".conf");
    for (const auto& path : configs.paths) if (!WriteEvidence(path, originalConfig)) {
        error = L"Unable to prepare account listing configuration."; return false;
    }
    context.listingFailed = false;
    std::vector<std::wstring> errors(count);
    const auto read = [&](int i) {
        bool ok = false;
        const auto log = context.logPath + (i == 0 ? L".onedrive" : L".google");
        std::error_code ec;
        const auto before = std::filesystem::file_size(log, ec);
        try { ok = readAccount(i, configs.paths[i], errors[i]); }
        catch (const std::exception& e) { errors[i] = Utf8ToWide(e.what()); }
        if (!ok) context.listingFailed = true;
        if (!ok && i < 2 && !errors[i].empty())
            errors[i] += AccountHint(log, ec == std::errc::no_such_file_or_directory ? 0 : before);
        return ok;
    };
    std::vector<std::future<bool>> reads;
    for (int i = 0; i < count; ++i) reads.push_back(std::async(std::launch::async, read, i));
    bool success = true;
    for (int i = 0; i < count; ++i) {
        if (i == 2 && count == 4 && (reads[2].wait_for(std::chrono::seconds(0)) != std::future_status::ready ||
            reads[3].wait_for(std::chrono::seconds(0)) != std::future_status::ready))
            PostHistoryProgress(context, L"Reading shared sync history…");
        if (!reads[i].get()) success = false;
    }
    // Each child can refresh its own OAuth token without racing the other.
    // Merge only its own section after all children have stopped.
    if (binding != SyncBinding(context)) { error = L"The accounts changed during analysis. Analyze again."; return false; }
    auto mergedConfig = ReadSyncFile(context.configPath);
    for (int i = 0; i < count; ++i) {
        const auto updated = ReadSyncFile(configs.paths[i]);
        if (SyncBindingMaterial(updated) != SyncBindingMaterial(originalConfig)) {
            error = L"Account configuration changed during analysis. Analyze again."; return false;
        }
        const std::string remote = i % 2 == 0 ? "cloudnav-onedrive" : "cloudnav-gdrive";
        const auto from = SyncConfigSection(updated, remote), old = SyncConfigSection(originalConfig, remote);
        if (from.first != std::string::npos && old.first != std::string::npos &&
            updated.substr(from.first, from.second) != originalConfig.substr(old.first, old.second))
            mergedConfig = MergeRefreshedAccountConfig(mergedConfig, updated, remote);
    }
    if (mergedConfig != ReadSyncFile(context.configPath) && !WriteEvidence(context.configPath, mergedConfig)) {
        error = L"Unable to save refreshed account connections."; return false;
    }
    if (!success) {
        for (int i = 0; i < count; ++i) if (!errors[i].empty()) {
            error = std::wstring(i % 2 == 0 ? L"OneDrive: " : L"Google Drive: ") + errors[i]; break;
        }
        return false;
    }
    return !context.cancelRequested;
}

struct SharedHistoryRead { std::string documents[2]; bool missing[2] = {}; };
bool ReadSharedHistoryAccount(DialogContext& context, int i, const std::wstring& config,
    SharedHistoryRead& history, std::wstring& error);
void ApplySharedHistory(DialogContext& context, SyncAnalysis& analysis, const SharedHistoryRead& history);
bool RecoverArchivedOverwrites(DialogContext& context, SyncAnalysis& analysis, std::wstring& error);

bool ReadCurrentSync(DialogContext& context, SyncAnalysis& analysis, std::wstring& error,
    MigrationStage stage = MigrationStage::Analyzing, bool withHistory = false, bool full = false) {
    analysis.binding = SyncBinding(context);
    analysis.complete = false;
    const auto originalConfig = ReadSyncFile(context.configPath);
    if (!context.demoMode && (context.oneDrivePath == L"cloudnav-onedrive:" || context.googlePath == L"cloudnav-gdrive:")) {
        if (!AuthReady(originalConfig, "cloudnav-onedrive", true) || !AuthReady(originalConfig, "cloudnav-gdrive", false)) {
            error = L"An account configuration is incomplete. Reconnect both accounts before analyzing."; return false;
        }
    }
    context.parallelListing = true;
    context.listingStatus[0] = SyncListingProgress(true, 0, 0);
    context.listingStatus[1] = SyncListingProgress(false, 0, 0);
    SharedHistoryRead history;
    const auto readAccount = [&](int i, const std::wstring& config, std::wstring& accountError) {
        if (i >= 2) {
            const bool read = ReadSharedHistoryAccount(context, i - 2, config, history, accountError);
            if (read && withHistory && stage == MigrationStage::Analyzing)
                PostAnalysisMilestone(context, i == 2 ? kOneDriveHistoryDone : kGoogleHistoryDone);
            return read;
        }
        const bool oneDrive = i == 0;
        try {
        std::string output, parseError;
        const std::wstring remote = oneDrive ? context.oneDrivePath : context.googlePath;
        ++context.inventoryReads;
        const auto log = context.logPath + (oneDrive ? L".onedrive" : L".google");
        const auto cache = context.configPath + L".inventory-" + Utf8ToWide(analysis.binding) + (oneDrive ? L".onedrive.json" : L".google.json");
        // Independent verification after writes must observe a fresh full listing.
        if (!RunProcess(context, SyncInventoryArguments(config, remote, log, cache, full || context.fullInventory || stage == MigrationStage::Verifying),
            stage, accountError, nullptr, nullptr, &output, false, nullptr, cache)) {
            if (!accountError.empty()) accountError += L"\nListing log: " + log;
            context.listingFailed = true;
            return false;
        }
        const bool parsed = oneDrive
            ? ReadSyncInventory(output, analysis.oneDrive, parseError, &analysis.duplicateOneDrive)
            : ReadGoogleSyncInventory(output, analysis.google, analysis.ignoredGooglePaths, parseError);
        if (!parsed) {
            accountError = Utf8ToWide(parseError); context.listingFailed = true; return false;
        }
        const auto fileCount = oneDrive ? analysis.oneDrive.size() :
            analysis.google.size() + analysis.IgnoredGoogleObjectCount();
        if (context.live) {
            std::lock_guard<std::mutex> lock(context.live->guard);
            context.live->read[i] = fileCount;
        }
        auto status = std::wstring(oneDrive ? L"OneDrive : " : L"Google Drive : ") +
            std::to_wstring(fileCount) + L" files read — complete";
        if (!oneDrive && !analysis.ignoredGooglePaths.empty()) {
            const auto paths = analysis.ignoredGooglePaths.size();
            const auto objects = analysis.IgnoredGoogleObjectCount();
            status += L" — " + std::to_wstring(paths) + (paths == 1 ? L" duplicate path ignored (" : L" duplicate paths ignored (") +
                std::to_wstring(objects) + (objects == 1 ? L" file)" : L" files)");
        }
        PostListingProgress(context, oneDrive, stage, status);
        if (withHistory && stage == MigrationStage::Analyzing)
            PostAnalysisMilestone(context, oneDrive ? kOneDriveInventoryDone : kGoogleInventoryDone);
        if (stage == MigrationStage::Verifying) {
            const auto complete = context.verificationMilestones.fetch_or(1u << i) | (1u << i);
            PostSyncMilestone(context, 70 + static_cast<int>(AnalysisStepsCompleted(complete)) * 5,
                stage, L"Checking cloud files");
        }
        return true;
        } catch (const std::exception& e) {
            accountError = Utf8ToWide(e.what()); context.listingFailed = true; return false;
        }
    };
    bool success = false;
    try {
        success = ReadAccountsInParallel(context, readAccount, error, withHistory ? 4 : 2);
    } catch (...) {
        context.parallelListing = false;
        throw;
    }
    context.parallelListing = false;
    if (!success) return false;
    if (analysis.binding != SyncBinding(context)) { error = L"The accounts changed during analysis. Analyze again."; return false; }
    if (withHistory) ApplySharedHistory(context, analysis, history);
    if (!analysis.duplicateOneDrive.empty()) {
        // Distinct native spellings can decode to the same logical name.
        // Only a journaled pair may be held in isolation. Other collisions
        // still invalidate the entire inventory, including the access marker.
        std::set<std::string> journalPaths;
        for (const auto& move : withHistory ? analysis.pendingMoves : context.sync.Moves()) {
            journalPaths.insert(move.from);
            journalPaths.insert(move.to);
        }
        for (const auto& path : analysis.duplicateOneDrive) {
            if (!journalPaths.count(path) || path == context.accessMarker || path == WideToUtf8(kQuickSyncAccessMarker)) {
                error = L"Duplicate OneDrive name: " + Utf8ToWide(path);
                return false;
            }
            analysis.oneDrive.erase(path);
        }
    }
    if (withHistory) {
        analysis.complete = !context.cancelRequested;
        if (!RecoverArchivedOverwrites(context, analysis, error)) { analysis.complete = false; return false; }
    }
    analysis.complete = !context.cancelRequested;
    return analysis.complete;
}

void LoadCurrentBaseline(DialogContext& context, SyncAnalysis& analysis) {
    const auto state = SyncStatePath(context);
    analysis.baselineDocument = ReadSyncFile(state);
    const bool dirty = GetFileAttributesW((state + L".pending").c_str()) != INVALID_FILE_ATTRIBUTES;
    if (dirty || (!analysis.baselineDocument.empty() && !LoadSyncBaseline(analysis.baselineDocument, analysis.binding, analysis))) {
        analysis.hasBaseline = false;
        analysis.recovery = true;
    }
}

bool SharedHistoryCommand(DialogContext& context, const std::vector<std::wstring>& command,
    std::wstring& error, std::string* output = nullptr, DWORD* code = nullptr, const std::wstring& config = {}) {
    PostHistoryProgress(context, command[0] == L"cat" || command[1] == L"cloudnav-history" ? L"Reading shared sync history…" :
        command[0] == L"copyto" ? L"Saving shared sync history…" :
        command[1] == L"cloudnav-lock" ? L"Acquiring sync lock…" :
        command[1] == L"cloudnav-unlock" ? L"Releasing sync lock…" : L"Checking account identity…");
    auto args = command;
    const auto log = command[1] == L"cloudnav-identity" ?
        (command[2] == context.oneDrivePath ? L".onedrive" : L".google") : L".history";
    args.insert(args.end(), {L"--config", config.empty() ? context.configPath : config, L"--retries", L"1", L"--low-level-retries", L"2",
        L"--contimeout", L"15s", L"--timeout", L"30s", L"--log-file", context.logPath + log});
    return RunProcess(context, args, MigrationStage::History, error, code, nullptr, output);
}

std::wstring SharedHistoryPath(const DialogContext& context, bool oneDrive) {
    return (oneDrive ? context.oneDrivePath : context.googlePath) + L".CloudNav-history/.sync/" +
        Utf8ToWide(context.historyBinding) + L"/state.json";
}

// Cloud roots, not login tokens, identify portable history. Fixture roots use the same state flow.
bool PrepareSharedHistory(DialogContext& context, std::wstring& error) {
    context.cloudRootIds[0].clear(); context.cloudRootIds[1].clear();
    std::string roots[2];
    std::wstring rootIds[2];
    if (!ReadAccountsInParallel(context, [&](int i, const std::wstring& config, std::wstring& accountError) {
        const auto& remote = i == 0 ? context.oneDrivePath : context.googlePath;
        if (remote == L"cloudnav-onedrive:" || remote == L"cloudnav-gdrive:") {
            std::string result;
            if (!SharedHistoryCommand(context, {L"backend", L"cloudnav-identity", remote, L"--json"}, accountError, &result, nullptr, config)) return false;
            const auto identity = SyncJson::parse(result);
            roots[i] = identity.at("identity").get<std::string>();
            rootIds[i] = Utf8ToWide(identity.at("rootId").get<std::string>());
            if (roots[i].empty() || rootIds[i].empty()) { accountError = L"Cloud account identity is missing."; return false; }
        } else roots[i] = std::filesystem::path(remote).generic_u8string();
        return true;
    }, error)) return false;
    context.cloudRootIds[0] = rootIds[0]; context.cloudRootIds[1] = rootIds[1];
    context.historyBinding = SyncDigest(roots[0] + "\n" + roots[1] + "\n");
    return true;
}

bool ReadSharedHistoryAccount(DialogContext& context, int i, const std::wstring& config,
    SharedHistoryRead& history, std::wstring& accountError) {
    DWORD code = 0;
    const auto& remote = i == 0 ? context.oneDrivePath : context.googlePath;
    const bool cloud = !context.cloudRootIds[i].empty();
    const auto path = SharedHistoryPath(context, i == 0);
    const auto cache = context.configPath + L".history-" + Utf8ToWide(context.historyBinding) +
        (i == 0 ? L".onedrive.json" : L".google.json");
    const std::vector<std::wstring> command = cloud
        ? std::vector<std::wstring>{L"backend", L"cloudnav-history", remote, path.substr(remote.size()), cache, L"--json"}
        : std::vector<std::wstring>{L"cat", path};
    if (!SharedHistoryCommand(context, command, accountError, &history.documents[i], &code, config)) {
        if (code != 3 && code != 4) return false; // Not-found is distinct from unavailable.
        history.missing[i] = true;
        history.documents[i].clear(); accountError.clear();
    } else if (cloud) history.documents[i] = SyncJson::parse(history.documents[i]).get<std::string>();
    return true;
}

std::uint64_t SyncPendingSince(const std::wstring& state) {
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (!GetFileAttributesExW((state + L".pending").c_str(), GetFileExInfoStandard, &attributes)) return 0;
    ULARGE_INTEGER time{};
    time.LowPart = attributes.ftLastWriteTime.dwLowDateTime;
    time.HighPart = attributes.ftLastWriteTime.dwHighDateTime;
    const auto seconds = time.QuadPart / 10000000ULL;
    return seconds > 11644473600ULL ? seconds - 11644473600ULL : 0;
}

void ApplySharedHistory(DialogContext& context, SyncAnalysis& analysis, const SharedHistoryRead& history) {
    analysis.hasSharedBaseline = false;
    analysis.recoveryExpired = false;
    analysis.historyBinding = context.historyBinding;
    analysis.sharedDocument = SyncJson::array({history.documents[0], history.documents[1]}).dump();
    LoadCurrentBaseline(context, analysis);
    if (history.missing[0] && history.missing[1]) return; // Upgrade an existing, locally validated baseline.
    const auto pendingSince = SyncPendingSince(SyncStatePath(context));
    LoadSharedSyncState(history.documents[0], history.documents[1], context.historyBinding, analysis, SyncClockSeconds(), pendingSince);
    if (GetFileAttributesW((SyncStatePath(context) + L".pending").c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (analysis.hasSharedBaseline) analysis.recoveryExpired = SyncRecoveryExpired(pendingSince);
        analysis.hasBaseline = false; analysis.recovery = true;
    }
}

bool RefreshSharedHistory(DialogContext& context, SyncAnalysis& analysis, std::wstring& error) {
    SharedHistoryRead history;
    if (!ReadAccountsInParallel(context, [&](int i, const std::wstring& config, std::wstring& accountError) {
        return ReadSharedHistoryAccount(context, i, config, history, accountError);
    }, error)) return false;
    ApplySharedHistory(context, analysis, history);
    return true;
}

bool RecoverArchivedOverwrites(DialogContext& context, SyncAnalysis& analysis, std::wstring& error) {
    if ((!analysis.recoveryExpired && analysis.pendingMoves.empty()) || analysis.archiveGenerations.empty()) return true;
    const auto started = GetTickCount64();
    std::set<std::string> candidates[2]; // Look on the missing side, never on the surviving side.
    for (const auto& row : analysis.Plan(SyncMode::Bidirectional)) {
        if (row.action == SyncAction::DeleteGoogle) candidates[0].insert(row.path);
        if (row.action == SyncAction::DeleteOneDrive) candidates[1].insert(row.path);
    }
    context.archiveCandidates = candidates[0].size() + candidates[1].size();
    if (!context.archiveCandidates) return true;
    if (context.live) {
        context.live->archives.total = analysis.archiveGenerations.size() * (!candidates[0].empty() + !candidates[1].empty());
        ChangeStage(context, LiveSync::Archives);
    }
    auto recovered = analysis.recoveryCopies;
    for (int i=0; i<2; ++i) {
        auto& pending = candidates[i];
        if (pending.empty()) continue;
        const auto& remote = i==0 ? context.oneDrivePath : context.googlePath;
        const auto list = [&](const std::string& folder) {
            // Check the root and generation names first. A failed subtree listing
            // (including a vanished child) must never be treated as an empty archive.
            std::vector<std::wstring> args{L"lsjson",remote+Utf8ToWide(folder),L"--config",context.configPath,
                L"--disable",L"ListR",L"--no-modtime",L"--drive-skip-gdocs",L"--log-level",L"ERROR",
                L"--retries",L"1",L"--low-level-retries",L"2",L"--contimeout",L"15s",L"--timeout",L"30s"};
            if (folder.empty()) args.insert(args.end(), {L"--max-depth",L"2",L"--ignore-case",
                L"--include",L"/.CloudNav-history",L"--include",L"/.CloudNav-history/**"});
            else args.push_back(L"--recursive");
            std::string output;
            ++context.archiveListings;
            // Keep stderr in the captured stream. Even a zero-exit incomplete-search
            // warning makes the JSON invalid, so recovery stops without changing files.
            if (!RunProcess(context,args,MigrationStage::History,error,nullptr,nullptr,&output))
                throw std::runtime_error("Archive listing failed");
            return ArchiveIndex(output);
        };
        try {
            const auto root = list("");
            if (!root.Contains(".CloudNav-history",true)) throw std::runtime_error("Missing history directory");
            for (const auto& generation : analysis.archiveGenerations) {
                if (context.cancelRequested) return false;
                const auto folder = ".CloudNav-history/" + generation;
                if (!pending.empty() && root.Contains(folder,true)) {
                    const auto archive = list(folder);
                    for (auto it=pending.begin(); it!=pending.end();) {
                        if (!archive.Contains(*it,false)) { ++it; continue; }
                        recovered.emplace(i==0,*it);
                        it=pending.erase(it);
                    }
                }
                if (context.live) { context.live->archives.Complete(ProgressTime()); PublishProgress(context); }
            }
        } catch (const std::exception&) {
            error = L"Archive check: " + (error.empty() ? std::wstring(L"Missing, incomplete or ambiguous archive. No files changed.") : error);
            return false;
        }
    }
    analysis.recoveryCopies = std::move(recovered);
    context.archiveMs = GetTickCount64() - started;
    return true;
}

bool SaveSharedHistory(DialogContext& context, const SyncJson& baseline, const std::string& generation,
    bool pending, std::wstring& error, const std::vector<SyncMove>& moves = {}, const std::string& movePhase = "copy",
    const std::vector<std::string>& archives = {}) {
    const auto document = SharedSyncState(baseline, generation, pending, SyncClockSeconds(), moves, movePhase, archives);
    const auto path = SyncStatePath(context) + L".upload";
    if (!WriteEvidence(path, document)) { error = L"Unable to prepare cloud sync history."; return false; }
    for (bool oneDrive : {true, false}) {
        if (!SharedHistoryCommand(context, {L"copyto", path, SharedHistoryPath(context, oneDrive), L"--ignore-times"}, error)) return false;
        std::string actual;
        if (!SharedHistoryCommand(context, {L"cat", SharedHistoryPath(context, oneDrive)}, error, &actual) || actual != document) {
            error = L"Cloud sync history could not be verified. Review the next analysis."; return false;
        }
        PostSyncMilestone(context, (pending ? 10 : 85) + (oneDrive ? 5 : 10), MigrationStage::History,
            pending ? L"Preparing sync recovery history" : L"Saving verified sync history");
    }
    DeleteFileW(path.c_str());
    return true;
}

bool ReleaseCloudLock(DialogContext& context, std::wstring& error) {
    if (context.cloudLockId.empty()) return true;
    context.listingFailed = false;
    bool ok = false;
    if (context.oneDrivePath == L"cloudnav-onedrive:") {
        std::vector<std::wstring> command{L"backend", L"cloudnav-unlock", context.oneDrivePath, context.cloudLockId};
        if (!context.cloudLockParentId.empty()) command.push_back(context.cloudLockParentId);
        ok = SharedHistoryCommand(context, command, error);
    } else {
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(context.oneDrivePath) / L".CloudNav-history/.sync/active", ec);
        ok = !ec;
    }
    if (ok) { DeleteFileW((SyncStatePath(context) + L".lock").c_str()); context.cloudLockId.clear(); context.cloudLockParentId.clear(); }
    return ok;
}

bool AcquireCloudLock(DialogContext& context, std::wstring& error) {
    const auto journal = SyncStatePath(context) + L".lock";
    const auto previous = SyncJson::parse(ReadSyncFile(journal), nullptr, false);
    // The local mutex and kill-on-close process job establish that this PC's previous writer has stopped.
    if (previous.is_object() && previous.value("binding", "") == context.historyBinding) {
        context.cloudLockId = Utf8ToWide(previous.at("id").get<std::string>());
        context.cloudLockParentId = Utf8ToWide(previous.value("parentId", ""));
        if (!ReleaseCloudLock(context, error)) return false;
    }
    if (context.oneDrivePath == L"cloudnav-onedrive:") {
        std::string id;
        if (!SharedHistoryCommand(context, {L"backend", L"cloudnav-lock", context.oneDrivePath, L"--json"}, error, &id)) {
            error = L"Another PC may be syncing these accounts, or its cloud lock needs recovery. No files changed. " + error;
            return false;
        }
        const auto lock = SyncJson::parse(id);
        context.cloudLockId = Utf8ToWide(lock.at("id").get<std::string>());
        context.cloudLockParentId = Utf8ToWide(lock.at("parentId").get<std::string>());
    } else {
        const auto folder = std::filesystem::path(context.oneDrivePath) / L".CloudNav-history/.sync/active";
        std::filesystem::create_directories(folder.parent_path());
        if (!std::filesystem::create_directory(folder)) { error = L"Another sync is running."; return false; }
        context.cloudLockId = L"fixture-lock";
    }
    const SyncJson saved = {{"binding", context.historyBinding}, {"id", WideToUtf8(context.cloudLockId)},
        {"parentId", WideToUtf8(context.cloudLockParentId)}};
    if (!WriteEvidence(journal, saved.dump())) { error = L"Unable to save cloud lock recovery state."; return false; }
    return !context.cancelRequested;
}

void DeferRemovals(DialogContext& context, const std::set<std::string>& deferred) {
    context.sync.deferredOneDrive = context.sync.deferredGoogle = 0;
    for (auto& row : context.plan) {
        if (!IsArchiveDeletion(row.action) || !deferred.count(row.path)) continue;
        ++(row.action == SyncAction::DeleteOneDrive ? context.sync.deferredOneDrive : context.sync.deferredGoogle);
        row.action = SyncAction::None;
        row.bytes = 0;
    }
}

// Keep the plan intact for verification and activity. Only the exact paths
// covered by a verified folder receipt may leave the individual work list.
bool ArchiveWholeFolders(DialogContext& context, SyncAction action, const std::wstring& source,
    const std::wstring& stamp, size_t batch, std::vector<SyncRow>& remaining, std::wstring& error) {
    const auto folders = ArchiveFolders(context.sync, context.plan, action);
    if (folders.empty()) return true;
    const auto& inventory = action == SyncAction::DeleteOneDrive ? context.sync.oneDrive : context.sync.google;
    const auto manifest = context.logPath + L".archive-" + stamp;
    std::set<std::string> archived;
    auto& progress = context.transferProgress;
    progress.BeginBatch(batch, ProgressTime());
    for (const auto& folder : folders) {
        if (context.cancelRequested) return false;
        const auto prefix = folder.path + "/";
        SyncInventory expected;
        for (auto it = inventory.lower_bound(prefix); it != inventory.end() && it->first.compare(0, prefix.size(), prefix) == 0; ++it)
            expected.emplace(it->first.substr(prefix.size()), it->second);
        if (expected.size() != folder.files || !WriteEvidence(manifest,
                SyncJson{{"Folder", folder.path}, {"Files", SaveSyncInventory(expected)}}.dump())) {
            error = L"Unable to prepare the approved folder list."; return false;
        }
        std::vector<std::wstring> args = {L"cloudnav-archive", source, stamp, manifest, L"--config", context.configPath,
            L"--drive-show-all-gdocs", L"--drive-skip-gdocs=false", L"--drive-skip-shortcuts=false",
            L"--onedrive-expose-onenote-files", L"--log-file", context.logPath};
        if (folder.files >= 2048) args.push_back(L"--onedrive-delta");
        std::string receipt;
        PostTransferProgress(context, progress, ProgressTime(), true);
        const bool ok = RunProcess(context, args, MigrationStage::History, error, nullptr, nullptr, &receipt, false, &progress);
        DeleteFileW(manifest.c_str());
        if (!ok) {
            if (!context.cancelRequested) error = L"Could not verify or archive this folder. Analyze again before retrying.\n" + Utf8ToWide(folder.path);
            return false;
        }
        if (receipt == "individual") continue;
        if (receipt != "archived" || progress.CompleteFolder(folder.path, ProgressTime()) != folder.files) {
            error = L"The folder move could not be confirmed. Analyze again."; return false;
        }
        ++context.archivedFolders;
        for (const auto& file : expected) archived.emplace(prefix + file.first);
        PostTransferProgress(context, progress, ProgressTime());
    }
    remaining.erase(std::remove_if(remaining.begin(), remaining.end(),
        [&](const SyncRow& row) { return archived.count(row.path); }), remaining.end());
    return true;
}

bool RunMoveBatch(DialogContext& context, const std::vector<SyncMove>& moves, const SyncAnalysis& after,
    const std::string& generation, bool remove, std::wstring& error) {
    auto& held = context.transferBatches.pendingMoves;
    const auto& od = context.oneDrivePath;
    const auto& gd = context.googlePath;
    MoveBatch batch;
    batch.remove = remove;
    auto entries = SyncJson::array();
    for (const auto& move : moves) {
        if (held.count(move.from)) continue;
        const auto& target = move.onGoogle ? after.oneDrive : after.google;
        if (remove && !target.count(move.from)) continue; // Already retired before the interruption.
        if (!batch.expected.emplace(move.from, &move).second) { error = L"Duplicate move journal entry."; return false; }
        auto entry = SaveSyncMoves({move}).front();
        entry["retired"] = !target.count(move.from);
        entry["destination"] = SaveSyncInventory({{move.to, target.at(move.to)}}).front();
        entries.push_back(std::move(entry));
    }
    if (batch.expected.empty()) return true;
    VerificationStep(context, remove ? "remove" : "verify", batch.expected.size());
    if (!context.fixtureRoot.empty()) {
        // Only the embedded self-test has local files instead of provider object IDs.
        if (od != context.fixtureRoot + L"\\sync-one\\" || gd != context.fixtureRoot + L"\\sync-google\\") return false;
        for (const auto& entry : entries) {
            const auto from = entry.at("from").get<std::string>(), to = entry.at("to").get<std::string>();
            const auto old = (entry.at("onGoogle").get<bool>() ? od : gd) + Utf8ToWide(from);
            if (ReadSyncFile(od + Utf8ToWide(to)) != ReadSyncFile(gd + Utf8ToWide(to)) ||
                (remove && !DeleteFileW(old.c_str()))) { error = L"Local move fixture failed."; return false; }
            batch.Receipt(context, SyncJson{{"object", from}, {"to", to}, {"msg", remove ? "Deleted" : "Verified"}}.dump());
        }
    } else {
        const auto manifest = SyncStatePath(context) + L".move-list";
        if (!WriteEvidence(manifest, SyncJson{{"binding", context.historyBinding}, {"generation", generation},
                {"moves", std::move(entries)}}.dump())) { error = L"Unable to prepare move verification."; return false; }
        const bool ok = RunProcess(context, {L"cloudnav-moves", od, gd, remove ? L"remove" : L"verify", manifest,
            SyncStatePath(context) + L".move-receipts", L"--config", context.configPath, L"--use-json-log",
            L"--low-level-retries", L"4", L"--contimeout", L"15s", L"--timeout", L"1m", L"--buffer-size", L"1M"},
            MigrationStage::Verifying, error, nullptr, nullptr, nullptr, false, nullptr, {}, &batch);
        DeleteFileW(manifest.c_str());
        if (!ok) {
            if (!batch.failed.empty()) error = L"Move stopped at " + Utf8ToWide(batch.failed) + L". " + error;
            return false;
        }
    }
    if (batch.invalid || !batch.expected.empty()) {
        error = L"Missing or invalid move receipt. The move journal was kept.";
        if (!batch.expected.empty()) error += L"\n" + Utf8ToWide(batch.expected.begin()->first);
        return false;
    }
    return true;
}

bool ReportPendingMoves(DialogContext& context, std::wstring& error) {
    const auto& pending = context.transferBatches.pendingMoves;
    if (pending.empty()) return false;
    const auto& first = *pending.begin();
    error = std::to_wstring(pending.size()) + L" move(s) pending. Journal kept. " +
        Utf8ToWide(first.first + " — " + first.second) + L"\nSee file activity for the full list.";
    return true;
}

bool ExecuteSyncPlan(DialogContext& context, std::wstring& error, const std::vector<unsigned char>& selection = {},
    std::set<std::string> deferred = {}) {
    if (context.cloudLockId.empty()) { error = L"The cloud sync lock is missing."; return false; }
    if (context.mode != SyncMode::Bidirectional && !context.sync.pendingMoves.empty()) {
        error = L"Finish the interrupted two-way moves before starting a one-way copy."; return false;
    }
    auto& rows = context.plan;
    const auto moves = context.mode == SyncMode::Bidirectional ? context.sync.Moves() : std::vector<SyncMove>{};
    const auto checkpoint = [&](const char* phase) {
        if (context.syncTestStopAfter != phase) return true;
        error = L"Synthetic interruption at " + Utf8ToWide(phase);
        return false;
    };
    if (!context.sync.complete || std::any_of(rows.begin(), rows.end(), [](const auto& row) { return row.action == SyncAction::Blocked; })) {
        error = L"The plan contains blocked items. Fix them, then analyze again."; return false;
    }
    const bool reviewed = !selection.empty();
    if ((reviewed && context.mode != SyncMode::Bidirectional) ||
        (!reviewed && std::any_of(rows.begin(), rows.end(), [&](const auto& row) {
            return IsArchiveDeletion(row.action) && (context.task == Task::Copy || context.sync.NeedsDeletionReview(row.path));
        }))) {
        error = L"Review the removals before syncing."; return false;
    }
    if (context.sync.deletionReviewPending && !context.sync.hasBaseline &&
        !context.sync.recoveryExpired && context.sync.pendingMoves.empty()) {
        error = L"The previous sync was interrupted. Wait for recovery, then review removals again."; return false;
    }
    // Revalidate one-time approvals against fresh inventories under both locks.
    // Ordinary plans still reuse the comparison and recheck just the history.
    SyncAnalysis currentState;
    currentState.binding = SyncBinding(context);
    if (reviewed) {
        if (!ReadCurrentSync(context, currentState, error, MigrationStage::Analyzing, true, true)) return false;
        const auto marker = WideToUtf8(kQuickSyncAccessMarker);
        if ((context.sync.oneDrive.count(marker) || context.sync.google.count(marker) ||
             !UnattendedSyncBlocker(context.sync, rows, kQuickSyncMaxDeletePercent).empty()) &&
            !SyncAccessMarkerPresent(currentState, marker)) {
            error = L"The scheduled sync access marker is missing from an account. No files changed."; return false;
        }
        if (!MatchesDeletionReview(context.sync, rows, selection, currentState)) {
            error = L"The files changed since review. Analyze again before approving removals."; return false;
        }
    } else if (!RefreshSharedHistory(context, currentState, error)) return false;
    if (currentState.binding != context.sync.binding || currentState.baselineDocument != context.sync.baselineDocument ||
        currentState.historyBinding != context.sync.historyBinding ||
        currentState.recovery != context.sync.recovery || currentState.recoveryExpired != context.sync.recoveryExpired ||
        currentState.sharedDocument != context.sync.sharedDocument) {
        error = L"Accounts or sync history changed since analysis. No transfer started: analyze again to review the plan.";
        return false;
    }
    currentState = {};
    if (reviewed) {
        for (size_t i = 0; i < rows.size(); ++i)
            if (IsArchiveDeletion(rows[i].action) && !selection[i]) deferred.insert(rows[i].path);
        DeferRemovals(context, deferred);
    }
    ChangeStage(context, LiveSync::Transfer);
    PostSyncMilestone(context, 10, MigrationStage::History, L"Sync safety checks complete");
    // A verified, unchanged pair needs no recovery journal or post-transfer scan.
    // Matching files with changed inventories still need a new shared baseline.
    if (std::all_of(rows.begin(), rows.end(), [](const auto& row) {
            return row.action == SyncAction::None || row.action == SyncAction::Ignored;
        }) && (context.mode != SyncMode::Bidirectional || SyncBaselineUnchanged(context.sync, deferred))) {
        PostSyncMilestone(context, 99, MigrationStage::History, L"No changes needed — finishing sync");
        return true;
    }
    GUID runId = {};
    wchar_t runText[40] = {};
    if (FAILED(CoCreateGuid(&runId)) || !StringFromGUID2(runId, runText, 40)) {
        error = L"Unable to create a sync run identifier."; return false;
    }
    const std::wstring stamp = runText;
    auto archives = context.sync.archiveGenerations;
    archives.push_back(WideToUtf8(stamp));
    const auto& od = context.oneDrivePath;
    const auto& gd = context.googlePath;
    const auto backup = [&](const std::wstring& remote) { return remote + L".CloudNav-history/" + stamp; };
    const auto state = SyncStatePath(context);
    // Persist move intent before copying, then a verification receipt before
    // deleting old paths. Ordinary removals always retain an archive copy.
    if (!WriteEvidence(state + L".pending", "{\"pending\":true}")) {
        error = L"Unable to save the recovery journal."; return false;
    }
    const auto generation = context.sync.moveGeneration.empty() ? std::filesystem::path(stamp).generic_u8string() : context.sync.moveGeneration;
    // In a crash, no unexecuted approval survives. This includes the move checkpoint.
    const auto pendingBaseline = SyncBaselineDocument(context.historyBinding, context.sync.previousOneDrive,
        context.sync.previousGoogle, reviewed || !deferred.empty() || context.sync.deletionReviewPending);
    // A verified, identical pair of remove journals already records this
    // exact intent. Keep it intact when resuming without any new writes.
    const bool resumeRemoval = context.sync.mirroredRemove && !reviewed && deferred.empty() &&
        std::none_of(rows.begin(), rows.end(), [](const auto& row) {
            return SyncChangesFiles(row.action) && row.action != SyncAction::MoveOneDrive && row.action != SyncAction::MoveGoogle;
        });
    if ((!resumeRemoval && !SaveSharedHistory(context, pendingBaseline, generation, true, error, moves,
            context.sync.removePhase ? "remove" : "copy", archives)) || !checkpoint("journal")) return false;
    const auto baseArgs = [&](const wchar_t* command, const std::wstring& source, const std::wstring& destination) {
        return std::vector<std::wstring>{command, source, destination, L"--config", context.configPath,
            L"--use-json-log", L"--stats", L"1s", L"--stats-log-level", L"NOTICE", L"--drive-skip-gdocs"};
    };
    const auto suffix = L".conflict-Google-" + stamp;
    auto& batches = context.transferBatches;
    batches = PrepareTransferProgress(context.sync, rows, context.transferProgress);
    context.tuning = {};
    context.archivedFolders = 0;
    const auto runTransfer = [&](std::vector<std::wstring>& args, size_t batch, SyncAction action,
                                 const std::vector<SyncRow>& work, size_t phase = 0) {
        context.tuning.Apply(args, context.sync, work, action, ProgressTime(), phase);
        context.transferProgress.BeginBatch(batch, ProgressTime());
        return RunProcess(context, args, MigrationStage::Copying, error, nullptr, nullptr, nullptr, false, &context.transferProgress);
    };
    const auto transfer = [&](SyncAction action, const std::wstring& source, const std::wstring& destination, bool remove) {
        if (!batches.actions.count(action)) return true;
        const auto batch = batches.actions.at(action);
        std::vector<SyncRow> remaining;
        if (remove) {
            for (const auto& row : rows) if (row.action == action) remaining.push_back(row);
            if (!ArchiveWholeFolders(context, action, source, stamp, batch, remaining, error)) return false;
        }
        const auto& work = remove ? remaining : rows;
        const auto list = SyncFileList(work, action);
        if (list.empty()) return true;
        const auto path = context.logPath + L".sync-list-" + stamp;
        if (!WriteEvidence(path, list)) { error = L"Unable to prepare the file list."; return false; }
        auto args = baseArgs(remove ? L"move" : L"copy", source, remove ? backup(source) : destination);
        const auto archiveArgs = SyncArchiveArguments(context.mode, action);
        args.insert(args.end(), archiveArgs.begin(), archiveArgs.end());
        args.insert(args.end(), {L"--files-from-raw", path});
        const auto selected = static_cast<size_t>(std::count(list.begin(), list.end(), '\n'));
        if (remove || !SyncUseTraversal(selected, context.sync.oneDrive.size(), context.sync.google.size()))
            args.push_back(L"--no-traverse");
        if (!remove) {
            if (context.mode == SyncMode::Bidirectional) args.insert(args.end(), {L"--ignore-times", L"--backup-dir", backup(destination)});
            else args.push_back(L"--update");
        }
        const bool ok = runTransfer(args, batch, action, work);
        DeleteFileW(path.c_str());
        return ok;
    };
    // Preserve all Google variants on both providers before replacing any
    // original. Three batches handle the entire conflict set, including nested
    // paths. After the OneDrive copies succeed, rename Google's originals to
    // their sibling names server-side. The journal protects an interrupted rename.
    const auto conflicts = SyncFileList(rows, SyncAction::KeepBoth);
    if (!conflicts.empty()) {
        const auto path = context.logPath + L".sync-conflicts-" + stamp;
        struct FileListCleanup { std::wstring path; ~FileListCleanup() { DeleteFileW(path.c_str()); } } cleanup{path};
        if (!WriteEvidence(path, conflicts)) { error = L"Unable to prepare conflict paths."; return false; }
        for (size_t phase = 0; phase < 3; ++phase) {
            auto args = baseArgs(phase == 1 ? L"convmv" : L"copy", phase < 2 ? gd : od, phase == 0 ? od : gd);
            if (phase == 1) args.erase(args.begin() + 2); // convmv takes one root
            args.insert(args.end(), {L"--files-from-raw", path, L"--no-traverse"});
            if (phase < 2) args.insert(args.end(), {L"--name-transform", L"file,suffix=" + suffix});
            if (phase < 2) args.push_back(L"--immutable");
            else args.insert(args.end(), {L"--ignore-times", L"--backup-dir", backup(gd)});
            if (!runTransfer(args, batches.conflicts[phase], SyncAction::KeepBoth, rows, phase)) return false;
        }
    }
    if (!transfer(SyncAction::ToGoogle, od, gd, false) || !transfer(SyncAction::ToOneDrive, gd, od, false) ||
        !transfer(SyncAction::DeleteGoogle, gd, gd, true) || !transfer(SyncAction::DeleteOneDrive, od, od, true)) return false;
    if (!checkpoint("copy")) return false;
    if (context.mode == SyncMode::Bidirectional) {
        ChangeStage(context, LiveSync::Verify);
        context.verificationMilestones = 0;
        VerificationStep(context, "scan");
        PostSyncMilestone(context, 70, MigrationStage::Verifying, L"Checking cloud files");
        SyncAnalysis after;
        if (!ReadCurrentSync(context, after, error, MigrationStage::Verifying)) return false;
        if (after.binding != context.sync.binding) { error = L"The accounts changed. History was not committed."; return false; }
        if (!moves.empty()) {
            if (!context.accessMarker.empty() && !SyncAccessMarkerPresent(after, context.accessMarker)) {
                error = L"The scheduled sync access marker is missing. Move completion stopped."; return false;
            }
            auto& held = batches.pendingMoves;
            std::set<std::string> planned;
            for (const auto& row : rows)
                if (row.action == SyncAction::MoveGoogle || row.action == SyncAction::MoveOneDrive) planned.insert(row.path);
            for (const auto& move : moves) {
                const auto& target = move.onGoogle ? after.oneDrive : after.google;
                const auto& before = move.onGoogle ? context.sync.oneDrive : context.sync.google;
                if (!context.sync.MoveMatches(move, context.sync.removePhase) || !after.MoveMatches(move, true) ||
                    (before.count(move.to) && !SameReviewedPath(context.sync, after, move.to)) ||
                    (target.count(move.from) && !planned.count(move.from)))
                    held[move.from] = "Changed, missing or ambiguous file at " + move.to;
            }
            if (!RunMoveBatch(context, moves, after, generation, false, error)) return false;
            VerificationStep(context, "checkpoint");
            if ((!resumeRemoval && !SaveSharedHistory(context, pendingBaseline, generation, true, error, moves, "remove", archives)) ||
                !checkpoint("verified") || !RunMoveBatch(context, moves, after, generation, true, error) ||
                !checkpoint("removed")) return false;
            VerificationStep(context, "confirm");
            SyncAnalysis confirmed;
            if (!ReadCurrentSync(context, confirmed, error, MigrationStage::Verifying)) return false;
            if (confirmed.binding != context.sync.binding ||
                (!context.accessMarker.empty() && !SyncAccessMarkerPresent(confirmed, context.accessMarker))) {
                error = L"Accounts or access marker changed. Move history was not committed."; return false;
            }
            for (const auto& move : moves) {
                if (confirmed.oneDrive.count(move.from) || confirmed.google.count(move.from) ||
                    !confirmed.MoveMatches(move, true) || !SameReviewedPath(after, confirmed, move.to))
                    held.emplace(move.from, "Could not confirm move to " + move.to);
            }
            if (ReportPendingMoves(context, error)) return false;
            after = std::move(confirmed);
        }
        LimitSyncVerification(context.sync, after, rows, WideToUtf8(suffix));
        const auto remaining = after.Plan(SyncMode::Bidirectional);
        if (std::any_of(remaining.begin(), remaining.end(), [&](const auto& row) {
            return row.action == SyncAction::Blocked ||
                (row.action != SyncAction::None && row.action != SyncAction::Ignored && !deferred.count(row.path));
        })) {
            error = L"Differences remain after transfer. Analyze again; the previous history has been kept."; return false;
        }
        auto baselineOneDrive = SyncBaselineInventory(after.oneDrive, after.ignoredGooglePaths);
        // The last verified pair remains authoritative for an untouched path.
        // Recording the surviving side alone would turn it into a new upload.
        for (const auto& path : deferred) {
            if (!SameReviewedPath(context.sync, after, path)) {
                error = L"A deferred file changed during sync. Analyze again."; return false;
            }
            baselineOneDrive[path] = context.sync.previousOneDrive.at(path);
            after.google[path] = context.sync.previousGoogle.at(path);
        }
        VerificationStep(context, "history");
        const auto document = SyncBaselineDocument(context.historyBinding, baselineOneDrive, after.google, !deferred.empty(), deferred);
        PostSyncMilestone(context, 85, MigrationStage::History, L"Saving verified sync history");
        if (!SaveSharedHistory(context, document, generation, false, error)) return false;
        if (!WriteEvidence(state, document.dump())) { error = L"History was not saved. A recovery analysis will be needed."; return false; }
        if (!DeleteFileW((state + L".pending").c_str())) { error = L"The recovery journal could not be finalized. Analyze again."; return false; }
        if (!moves.empty()) DeleteFileW((state + L".move-receipts").c_str());
        context.sync.deletionReviewPending = !deferred.empty();
        context.sync.pendingDeletionPaths = std::move(deferred);
    }
    // One-way copies intentionally leave the pair in merge/recovery mode:
    // they do not establish a successful bidirectional baseline.
    PostSyncMilestone(context, 99, MigrationStage::History, L"Finishing sync");
    return true;
}

int RunUnattendedSync(DialogContext& context, bool preview, bool publishHistory,
    const std::wstring& accessMarker, unsigned maxDeletePercent, std::wstring& error) {
    context.mode = SyncMode::Bidirectional;
    context.accessMarker = std::filesystem::path(accessMarker).generic_u8string();
    context.transferBatches = {};
    if (!ExtractRclone(context.instance, context.runtimePath, error, context.fixtureRoot) ||
        !PrepareSharedHistory(context, error) || !AcquireCloudLock(context, error)) return 1;
    context.sync.binding = SyncBinding(context);
    if (publishHistory) {
        if (!RefreshSharedHistory(context, context.sync, error)) return 1;
        if (!context.sync.hasBaseline || context.sync.recovery) {
            error = L"No verified sync history is available to publish. Run a two-way sync in CloudNav first."; return 3;
        }
        const auto baseline = SyncBaselineDocument(context.historyBinding, context.sync.previousOneDrive,
            context.sync.previousGoogle, context.sync.deletionReviewPending, context.sync.pendingDeletionPaths);
        if (!SaveSharedHistory(context, baseline, SyncDigest(baseline.dump()), false, error)) return 1;
        if (!WriteEvidence(SyncStatePath(context), baseline.dump())) {
            error = L"Cloud history was published, but local upgrade state could not be saved."; return 1;
        }
        return 0;
    }
    if (!ReadCurrentSync(context, context.sync, error, MigrationStage::Analyzing, true)) return 1;
    context.plan = context.sync.Plan(context.mode);
    PostAnalysisMilestone(context, kComparisonDone);
    if (!accessMarker.empty()) {
        const auto marker = std::filesystem::path(accessMarker).generic_u8string();
        if (!SyncAccessMarkerPresent(context.sync, marker)) {
            error = L"The scheduled sync access marker is missing from an account. No files changed."; return 3;
        }
    }
    std::set<std::string> deferred;
    const auto blocker = UnattendedSyncBlocker(context.sync, context.plan, maxDeletePercent, &deferred);
    if (!blocker.empty()) {
        error = Utf8ToWide(blocker);
        if (blocker == "Pending moves need review.") {
            for (const auto& move : context.sync.pendingMoves) if (!context.sync.MoveMatches(move, context.sync.removePhase))
                context.transferBatches.pendingMoves[move.from] = "Changed, missing or ambiguous file at " + move.to;
            ReportPendingMoves(context, error);
        }
        return 3;
    }
    DeferRemovals(context, deferred);
    if (preview) return 0;
    context.analysisActive = false;
    return ExecuteSyncPlan(context, error, {}, std::move(deferred)) ? 0 : 1;
}

DWORD WINAPI WorkerProc(void* parameter) {
    auto& context = *static_cast<DialogContext*>(parameter);
    context.transferBatches = {};
    context.accessMarker.clear();
    context.transferProgress = {}; // No receipts from a previous run if this one stops before transfer.
    std::vector<unsigned char> selection;
    selection.swap(context.deletionSelection); // Consume it even if acquiring the lock fails.
    bool success = false;
    int unattendedCode = -1;
    std::wstring error;
    SyncAnalysis sync;
    std::vector<SyncRow> plan;
    const HANDLE mutex = CreateMutexW(nullptr, FALSE, context.demoMode ? nullptr : L"Global\\CloudNav.CloudSync");
    const DWORD lock = mutex ? WaitForSingleObject(mutex, 0) : WAIT_FAILED;
    const bool locked = lock == WAIT_OBJECT_0 || lock == WAIT_ABANDONED;
    if (locked && !context.demoMode && (IsSyncTask(context.task) || context.task == Task::Analyze)) StartProgress(context);
    try {
    if (!locked) {
        error = L"Another CloudNav operation is using these accounts. Try again when it finishes.";
    } else if (!context.demoMode && !ExtractRclone(context.instance, context.runtimePath, error)) {
        success = false;
    } else if (context.demoMode) {
        const auto stage = context.task == Task::Analyze ? MigrationStage::Analyzing :
            context.task == Task::Copy || context.task == Task::QuickSync ? MigrationStage::Copying : MigrationStage::Connecting;
        if (stage == MigrationStage::Connecting) {
            std::string answer;
            const SyncJson option = {{"Name", "config_driveid"}, {"Help", "Select the drive to connect. These are synthetic test accounts."},
                {"Required", true}, {"Exclusive", true}, {"Examples", SyncJson::array({
                    {{"Value", "personal-fixture"}, {"Help", "Personal OneDrive (personal)"}},
                    {{"Value", "business-fixture"}, {"Help", "Work OneDrive (business)"}},
                    {{"Value", "library-fixture"}, {"Help", "Team documents (documentLibrary)"}}})}};
            success = AutomaticAuthAnswer(option, true, "business-fixture", answer) && answer == "business-fixture";
        }
        context.parallelListing = stage == MigrationStage::Analyzing;
        context.listingStatus[0] = SyncListingProgress(true, 0, 0);
        context.listingStatus[1] = SyncListingProgress(false, 0, 0);
        if (context.task == Task::QuickSync) {
            context.parallelListing = true;
            PostListingProgress(context, true, MigrationStage::Analyzing, L"OneDrive : 4 files read — complete");
            PostAnalysisMilestone(context, kOneDriveInventoryDone);
            Sleep(100);
            PostListingProgress(context, false, MigrationStage::Analyzing, L"Google Drive : 3 files read — complete");
            PostAnalysisMilestone(context, kGoogleInventoryDone);
            Sleep(1800);
            PostAnalysisMilestone(context, kOneDriveHistoryDone);
            Sleep(100);
            PostAnalysisMilestone(context, kGoogleHistoryDone);
            Sleep(100);
            PostAnalysisMilestone(context, kComparisonDone);
            Sleep(100);
            context.parallelListing = false;
            context.analysisActive = false;
        }
        TransferProgress demoProgress;
        std::vector<TransferProgress::File> demoFiles;
        if (stage == MigrationStage::Copying) {
            for (const auto& row : context.plan)
                if (row.action != SyncAction::None && row.action != SyncAction::Ignored && row.action != SyncAction::Blocked)
                    demoFiles.push_back({row.path, row.bytes});
            if (context.task == Task::QuickSync) demoFiles.push_back({"Documents/full-sync.bin", 1048576});
            PostHistoryProgress(context, L"Checking sync safety…");
            PostSyncMilestone(context, 10, MigrationStage::History, L"Sync safety checks complete");
            PostHistoryProgress(context, L"Preparing sync recovery history…");
            PostSyncMilestone(context, 20, MigrationStage::History, L"Sync recovery history saved");
            demoProgress.BeginBatch(demoProgress.AddBatch(demoFiles, false, context.mode == SyncMode::ToGoogle ?
                L"Copying to Google Drive" : context.mode == SyncMode::ToOneDrive ? L"Copying to OneDrive" : L"Copying files"), 0);
        }
        for (int percent = 0; percent <= 100 && !context.cancelRequested; percent += 2) {
            MigrationStatistics stats;
            stats.totalBytes = 8ULL * 1024 * 1024 * 1024;
            stats.bytes = stage == MigrationStage::Copying ? stats.totalBytes * percent / 100 : 0;
            stats.listed = 136 * percent;
            stats.checks = stats.totalChecks = 49 * percent;
            stats.elapsed = percent * 0.05;
            stats.speed = 42.0 * 1024 * 1024;
            stats.eta = (100 - percent) * 1.9;
            const auto progress = FormatMigrationProgress(stage, stats);
            if (context.parallelListing) {
                if (percent < 20) PostListingProgress(context, true, stage, SyncListingProgress(true, stats.listed, percent / 20));
                if (percent == 20) {
                    PostListingProgress(context, true, stage, L"OneDrive : 4 files read — complete");
                    PostAnalysisMilestone(context, kOneDriveInventoryDone);
                }
                if (percent < 40) PostListingProgress(context, false, stage, SyncListingProgress(false, stats.listed / 2, percent / 20));
                if (percent == 40) {
                    PostListingProgress(context, false, stage, L"Google Drive : 3 files read — complete");
                    PostAnalysisMilestone(context, kGoogleInventoryDone);
                }
                if (percent == 60) PostAnalysisMilestone(context, kOneDriveHistoryDone);
                if (percent == 80) PostAnalysisMilestone(context, kGoogleHistoryDone);
            } else if (stage == MigrationStage::Copying) {
                const double now = percent * 3.0;
                if (percent == 20 && !demoFiles.empty()) demoProgress.Log(SyncJson{{"level", "error"},
                    {"object", demoFiles.front().path}, {"msg", "googleapi: 403 RATE_LIMIT_EXCEEDED"}}.dump(), now);
                SyncJson active = SyncJson::array();
                for (const auto& file : demoFiles) active.push_back({{"name", file.path},
                    {"bytes", file.bytes * static_cast<unsigned>(percent < 20 ? (std::min)(percent, 8) : percent) / 100}});
                demoProgress.Log(SyncJson{{"stats", {{"bytes", stats.bytes * 3}, {"totalBytes", stats.totalBytes * 4},
                    {"eta", 9223372036ULL}, {"errors", percent >= 20 && percent < 60 ? 1 : 0}, {"transferring", active}}}}.dump(), now);
                if (percent >= 60) for (const auto& file : demoFiles)
                    demoProgress.Log(SyncJson{{"level", "info"}, {"object", file.path}, {"msg", "Copied (new)"}}.dump(), now);
                PostTransferProgress(context, demoProgress, now);
            } else PostProgress(context, progress.percent, stage, progress.text);
            if (stage == MigrationStage::Copying && (percent == 16 || percent == 24)) Sleep(2000);
            Sleep(100);
        }
        context.parallelListing = false;
        success = !context.cancelRequested && (stage != MigrationStage::Connecting || success);
        if (success && stage == MigrationStage::Copying) {
            if (context.mode == SyncMode::Bidirectional) {
                PostSyncMilestone(context, 70, MigrationStage::Verifying, L"Checking cloud files");
                context.parallelListing = true;
                PostListingProgress(context, true, MigrationStage::Verifying, L"OneDrive : 4 files read — complete");
                PostSyncMilestone(context, 75, MigrationStage::Verifying, L"OneDrive verification complete");
                PostListingProgress(context, false, MigrationStage::Verifying, L"Google Drive : 3 files read — complete");
                PostSyncMilestone(context, 80, MigrationStage::Verifying, L"Cloud inventories checked");
                context.parallelListing = false;
                PostSyncMilestone(context, 85, MigrationStage::History, L"Saving verified sync history");
                PostHistoryProgress(context, L"Saving verified sync history");
                Sleep(1800);
                PostSyncMilestone(context, 90, MigrationStage::History, L"OneDrive sync history saved");
                PostSyncMilestone(context, 95, MigrationStage::History, L"Google Drive sync history saved");
            }
            PostSyncMilestone(context, 99, MigrationStage::History, L"Finishing sync");
            PostHistoryProgress(context, L"Releasing sync lock…");
        }
        if (context.task == Task::Analyze) {
            const std::string time = "2026-09-09T10:00:00Z";
            sync.oneDrive = {{"Documents/nouveau.pdf", {1048576, time, {}}}, {"Photos/vacances.jpg", {2097152, time, {}}},
                {"Documents/identique.txt", {10, time, {}}}, {"Photos/doublon.jpg", {4096, time, {}}}};
            sync.google = {{"Archives/conservé.txt", {512, time, {}}}, {"Photos/vacances.jpg", {1024, time, {}}},
                {"Documents/identique.txt", {10, time, {}}}};
            sync.ignoredGooglePaths = {{"Photos/doublon.jpg", {2,
                "Google Drive contains 2 files with this same path. CloudNav ignored all of them; rename them to unique names to sync them with OneDrive."}}};
            sync.complete = success;
            plan = sync.Plan(context.mode);
            if (success) {
                context.listingStatus[0] = L"OneDrive : 4 files read — complete";
                context.listingStatus[1] = L"Google Drive : 3 files read — complete";
                PostHistoryProgress(context, L"Reading shared sync history…");
                Sleep(2000);
                PostAnalysisMilestone(context, kComparisonDone);
            }
        }
    } else if (context.task == Task::AuthenticateOneDrive || context.task == Task::AuthenticateGoogle) {
        const bool oneDrive = context.task == Task::AuthenticateOneDrive;
        success = ConnectAccount(context, oneDrive, error);
    } else if (context.task == Task::Analyze) {
        success = PrepareSharedHistory(context, error) && AcquireCloudLock(context, error) &&
            ReadCurrentSync(context, sync, error, MigrationStage::Analyzing, true);
        plan = sync.Plan(context.mode);
        if (success) PostAnalysisMilestone(context, kComparisonDone);
    } else if (context.task == Task::Copy) {
        success = PrepareSharedHistory(context, error) && AcquireCloudLock(context, error) && ExecuteSyncPlan(context, error, selection);
    } else if (context.task == Task::QuickSync) {
        unattendedCode = RunUnattendedSync(context, false, false, kQuickSyncAccessMarker,
            kQuickSyncMaxDeletePercent, error);
        success = unattendedCode == 0 && !context.cancelRequested;
    }
    } catch (const std::exception& e) { success = false; error = Utf8ToWide(e.what()); }
    std::wstring unlockError;
    if (!ReleaseCloudLock(context, unlockError)) { success = false; error += L" Cloud lock release failed. " + unlockError; }
    context.analysisActive = false;
    if (context.task == Task::QuickSync) {
        sync = std::move(context.sync);
        plan = std::move(context.plan);
        // Keep any inventory recovered before a failed read available for
        // inspection only. A partial comparison can never be applied.
        if (!success && !context.cancelRequested && plan.empty()) {
            sync.complete = false;
            try { plan = sync.Plan(context.mode); }
            catch (const std::exception& e) { error += L" " + Utf8ToWide(e.what()); }
        }
    }
    if (!context.demoMode && IsSyncTask(context.task)) {
        const int result = context.cancelRequested ? 4 : success ? 0 : !locked ? 2 : unattendedCode == 3 ? 3 : 1;
        const bool quick = context.task == Task::QuickSync;
        const auto& analysis = quick ? sync : context.sync;
        const auto& rows = quick ? plan : context.plan;
        RecordActivity(false, context.mode, result, analysis, rows, WideToUtf8(error),
                       context.live ? context.live->VerifySeconds() : 0, quick ? kQuickSyncMaxDeletePercent : 0,
                       context.transferBatches.Details(context.transferProgress, analysis, rows));
    }
    context.live.reset();
    if (locked) ReleaseMutex(mutex);
    if (mutex) CloseHandle(mutex);
    auto* completion = new CompletionUpdate{context.task, success, context.cancelRequested.load(), error,
        std::move(sync), std::move(plan), unattendedCode};
    if (!PostMessageW(context.dialog, WM_MIGRATION_COMPLETE, 0, reinterpret_cast<LPARAM>(completion))) delete completion;
    return 0;
}

void CancelTask(DialogContext& context) {
    context.cancelRequested = true;
    EnterCriticalSection(&context.processLock);
    for (HANDLE child : context.childProcesses) TerminateProcess(child,ERROR_CANCELLED);
    LeaveCriticalSection(&context.processLock);
}

void RestoreAuthenticationFocus(HWND dialog) {
    if (!IsWindow(dialog) || !IsWindowVisible(dialog)) return;

    const HWND foreground = GetForegroundWindow();
    const DWORD currentThread = GetCurrentThreadId();
    const DWORD foregroundThread = foreground ? GetWindowThreadProcessId(foreground, nullptr) : 0;
    const bool attached = foregroundThread && foregroundThread != currentThread &&
        AttachThreadInput(currentThread, foregroundThread, TRUE);

    if (IsIconic(dialog)) ShowWindow(dialog, SW_RESTORE);
    SetWindowPos(dialog, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(dialog);
    SetActiveWindow(dialog);
    SetFocus(dialog);
    if (attached) AttachThreadInput(currentThread, foregroundThread, FALSE);
    if (GetForegroundWindow() != dialog) {
        FLASHWINFO flash{sizeof(flash), dialog, FLASHW_TRAY, 3, 0};
        FlashWindowEx(&flash);
    }
}

bool WriteEvidence(const std::wstring& path, const std::string& json) {
    if (path.empty()) return true;
    if (!EnsureParentDirectory(path)) return false;
    const std::wstring temporary = path + L".tmp";
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = WriteFile(file, json.data(), static_cast<DWORD>(json.size()), &written, nullptr) && written == json.size();
    CloseHandle(file);
    return ok && MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

void WriteMilestone(const DialogContext& context, const wchar_t* name, bool passed) {
    if (!context.demoMode || context.demoResultPath.empty()) return;
    const size_t slash = context.demoResultPath.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    WriteEvidence(context.demoResultPath.substr(0, slash + 1) + name, passed ? "{\"passed\":true}" : "{\"passed\":false}");
}

#include "sync_view_page.h"

} // namespace

std::unique_ptr<view::Page> CreateSyncPage(HWND owner, HINSTANCE instance, bool demo,
        const std::wstring& demoResult, Remedy action, int preview) {
    return std::make_unique<SyncPage>(owner, instance, demo, demoResult, action, preview);
}

std::string CurrentCloudAccountBinding() {
    DialogContext context;
    context.configPath = LocalAppDataPath() + L"\\CloudNav\\Migration\\rclone.conf";
    try { return SyncBinding(context); } catch (...) { return {}; }
}

int RunScheduledCloudSync(HINSTANCE instance, int count, wchar_t** arguments) {
    DialogContext context;
    context.instance = instance;
    context.configPath = LocalAppDataPath() + L"\\CloudNav\\Migration\\rclone.conf";
    context.logPath = LocalAppDataPath() + L"\\CloudNav\\Migration\\scheduled-sync.log";
    const auto defaultConfig = context.configPath;
    const auto defaultResult = LocalAppDataPath() + L"\\CloudNav\\Migration\\scheduled-sync-result.json";
    std::wstring resultPath = defaultResult;
    std::wstring accessMarker, error;
    bool preview = false, publish = false;
    unsigned maxDeletePercent = 10;
    int result = 1;
    InitializeCriticalSection(&context.processLock);
    const HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Global\\CloudNav.CloudSync");
    const auto lock = mutex ? WaitForSingleObject(mutex, 0) : WAIT_FAILED;
    const bool locked = lock == WAIT_OBJECT_0 || lock == WAIT_ABANDONED;
    const auto started = GetTickCount64();
    try {
        for (int i = 2; i < count; ++i) {
            const std::wstring option = arguments[i];
            if (option == L"--preview") preview = true;
            else if (option == L"--full-inventory") context.fullInventory = true;
            else if (option == L"--publish-history") publish = true;
            else if ((option == L"--result" || option == L"--config" || option == L"--check-access" ||
                option == L"--max-delete-percent") && i + 1 < count) {
                const std::wstring value = arguments[++i];
                if (option == L"--result") resultPath = value;
                else if (option == L"--config") context.configPath = value;
                else if (option == L"--check-access") accessMarker = value;
                else {
                    size_t end = 0;
                    maxDeletePercent = std::stoul(value, &end);
                    if (end != value.size() || maxDeletePercent > 100) throw std::runtime_error("Invalid removal percentage");
                }
            } else throw std::runtime_error("Unknown or incomplete scheduled sync option");
        }
        if (preview && publish) throw std::runtime_error("Preview cannot publish history");
        if (context.fullInventory && !preview) throw std::runtime_error("Full inventory requires --preview");
        if (!locked) { error = L"Another CloudNav operation is running. This scheduled run was skipped."; result = 2; }
        else {
            EnsureParentDirectory(context.logPath);
            if (!preview && !publish && context.configPath == defaultConfig && resultPath == defaultResult)
                StartProgress(context);
            result = RunUnattendedSync(context, preview, publish, accessMarker, maxDeletePercent, error);
        }
    } catch (const std::exception& e) { error = Utf8ToWide(e.what()); result = 1; }
    std::wstring unlockError;
    if (!ReleaseCloudLock(context, unlockError)) { error += L" Cloud lock release failed. " + unlockError; result = 1; }
    const bool activityEligible = !preview && !publish && context.configPath == defaultConfig && resultPath == defaultResult;
    const auto removalCount = [&](SyncAction action) {
        return std::count_if(context.plan.begin(), context.plan.end(), [&](const auto& row) { return row.action == action; });
    };
    const auto removeOneDrive = removalCount(SyncAction::DeleteOneDrive), removeGoogle = removalCount(SyncAction::DeleteGoogle);
    const SyncJson report = {{"version", CLOUDNAV_VERSION}, {"exitCode", result}, {"success", result == 0},
        {"activityEligible", activityEligible},
        {"preview", preview}, {"publishedHistory", publish && result == 0}, {"elapsedMs", GetTickCount64() - started},
        {"oneDriveFiles", context.sync.oneDrive.size()}, {"googleDriveFiles", context.sync.google.size()},
        {"fullInventory", context.fullInventory}, {"archiveCandidates", context.archiveCandidates},
        {"archiveListings", context.archiveListings}, {"archiveMs", context.archiveMs},
        {"archiveMatches", context.sync.recoveryCopies.size()},
        {"archivedFolders", context.archivedFolders}, {"pendingMoves", context.transferBatches.pendingMoves.size()},
        {"plannedRemovals", removeOneDrive + removeGoogle}, {"removeOneDrive", removeOneDrive},
        {"removeGoogle", removeGoogle}, {"maxDeletePercent", maxDeletePercent},
        {"deferredOneDrive", context.sync.deferredOneDrive}, {"deferredGoogle", context.sync.deferredGoogle},
        {"message", WideToUtf8(error)}};
    if (!WriteEvidence(resultPath, report.dump(2))) result = 1;
    if (activityEligible) RecordActivity(true, context.mode, result, context.sync, context.plan, {},
                                         context.live ? context.live->VerifySeconds() : 0, maxDeletePercent,
                                         context.transferBatches.Details(context.transferProgress, context.sync, context.plan));
    context.live.reset();
    if (locked) ReleaseMutex(mutex);
    if (mutex) CloseHandle(mutex);
    DeleteCriticalSection(&context.processLock);
    return result;
}

int RunEmbeddedRcloneSelfTest(HINSTANCE instance, const std::wstring& resultPath) {
    std::wstring runtime;
    std::wstring error;
    DialogContext context;
    context.instance = instance;
    context.runtimePath = runtime;
    context.logPath = resultPath + L".log";
    EnsureParentDirectory(context.logPath);
    InitializeCriticalSection(&context.processLock);
    context.fixtureRoot = resultPath + L".fixtures";
    bool passed = ExtractRclone(instance, runtime, error, context.fixtureRoot) && ResourceMatchesFile(instance, runtime);
    context.runtimePath = runtime;
    if (passed) passed = RunProcess(context, {L"version"}, MigrationStage::Preparing, error);
    std::string step = "embeddedEngine";
    try {
        const std::wstring root = resultPath + L".fixtures";
        const std::wstring source = root + L"\\source";
        const std::wstring destination = root + L"\\destination";
        context.configPath = root + L"\\isolated-rclone.conf";
        if (passed) {
            step = "atomicAccountSetup";
            wchar_t module[32768] = {};
            GetModuleFileNameW(nullptr, module, _countof(module));
            context.runtimePath = std::filesystem::path(module).parent_path().wstring() + L"\\CloudNavAuthFixture.exe";
            const auto previousLog = ReadSyncFile(context.logPath);
            for (const auto* scenario : {"provider-failure", "incomplete", "root-failure", "success"}) {
                const std::string original = std::string("# ") + scenario + "\n[unrelated]\ntype=local\n";
                passed = passed && WriteEvidence(context.configPath, original);
                context.listingFailed = true; // A failed listing must not block reconnection.
                const bool connected = passed && ConnectAccount(context, true, error);
                context.listingFailed = false;
                const bool expected = std::string(scenario) == "success";
                passed = passed && connected == expected &&
                    (expected ? AuthReady(ReadSyncFile(context.configPath), "cloudnav-onedrive", true) : ReadSyncFile(context.configPath) == original) &&
                    ReadSyncFile(context.logPath) == previousLog;
                for (const auto& entry : std::filesystem::directory_iterator(root))
                    if (entry.path().filename().wstring().find(L".auth-") != std::wstring::npos) passed = false;
                if (!passed) break;
            }
            for (const auto* client : {"fresh", "", "202264815644.apps.googleusercontent.com", "custom-client"}) {
                if (!passed) break;
                step = "googleFreshAndLegacyUpgrade";
                for (const bool rootFailure : {false, true}) {
                    const std::string original = std::string(rootFailure ? "# root-failure\n" : "# success\n") +
                        "[unrelated]\ntype=local\n" + (std::string(client) == "fresh" ? std::string() :
                        std::string("[cloudnav-gdrive]\ntype=drive\nclient_id=") + client +
                        "\nclient_secret=custom-secret\ntoken={\"access_token\":\"OLD-USER-TOKEN\"}\n");
                    passed = passed && WriteEvidence(context.configPath, original);
                    const bool connected = passed && ConnectAccount(context, false, error);
                    const auto updated = ReadSyncFile(context.configPath);
                    const auto fields = AuthFields(updated, "cloudnav-gdrive");
                    passed = passed && connected == !rootFailure && (rootFailure ? updated == original :
                        AuthReady(updated, "cloudnav-gdrive", false) && fields.at("client_id") ==
                        (std::string(client) == "custom-client" ? client : WideToUtf8(kGoogleOAuthClientId)) &&
                        fields.at("token").find("SYNTHETIC-NEW-USER-TOKEN") != std::string::npos) &&
                        ReadSyncFile(context.logPath) == previousLog;
                }
            }
            if (passed) {
                step = "inventoryReadinessWithoutProbes";
                const std::string config = "# root-failure\n[cloudnav-onedrive]\ntype=onedrive\ndrive_id=fixture\ndrive_type=personal\n"
                    "token={\"access_token\":\"SYNTHETIC\"}\n[cloudnav-gdrive]\ntype=drive\nclient_id=fixture\nclient_secret=fixture\n"
                    "token={\"access_token\":\"SYNTHETIC\",\"refresh_token\":\"SYNTHETIC-REFRESH\"}\n";
                SyncAnalysis inventory;
                const auto starts = context.processStarts.load();
                passed = WriteEvidence(context.configPath, config) && ReadCurrentSync(context, inventory, error) &&
                    inventory.complete && context.processStarts == starts + 2;
                passed = passed && WriteEvidence(context.configPath, config + "# listing-failure\n") &&
                    !ReadCurrentSync(context, inventory, error) && !inventory.complete;
                context.listingFailed = false;
                if (passed) {
                    step = "overlappingAnalysisReads";
                    context.cloudRootIds[0] = L"fixture-od"; context.cloudRootIds[1] = L"fixture-gd";
                    context.historyBinding = "fixture";
                    const auto baselineBefore = ReadSyncFile(SyncStatePath(context));
                    for (const auto* scenario : {"success", "account-change", "history-failure", "cancel"}) {
                        const auto nonce = std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64());
                        const auto original = std::string("# concurrent-analysis=") + scenario + "\n# concurrent-run=" + nonce + "\n" + config;
                        passed = passed && WriteEvidence(context.configPath, original);
                        SyncAnalysis concurrent;
                        context.peakChildProcesses = 0;
                        auto result = std::async(std::launch::async, [&] {
                            return ReadCurrentSync(context, concurrent, error, MigrationStage::Analyzing, true);
                        });
                        if (std::string(scenario) == "cancel") {
                            bool all = false;
                            const auto deadline = GetTickCount64() + 5000;
                            while (!all && GetTickCount64() < deadline) {
                                all = true;
                                for (int i = 0; i < 4; ++i) all &= std::filesystem::exists(root + L"\\concurrent-cancel-" + Utf8ToWide(nonce) + L"-" + std::to_wstring(i));
                                if (!all) Sleep(10);
                            }
                            CancelTask(context);
                            passed = passed && all;
                        }
                        const bool success = result.get();
                        const bool expected = std::string(scenario) == "success";
                        passed = passed && success == expected && concurrent.complete == expected &&
                            context.peakChildProcesses == 4 && context.childProcesses.empty() &&
                            ReadSyncFile(SyncStatePath(context)) == baselineBefore;
                        if (expected) {
                            for (const auto* remote : {"cloudnav-onedrive", "cloudnav-gdrive"})
                                passed = passed && AuthFields(ReadSyncFile(context.configPath), remote)["token"].find("SYNTHETIC-LATER") != std::string::npos;
                        } else {
                            passed = passed && concurrent.sharedDocument.empty() && !concurrent.hasBaseline;
                            if (std::string(scenario) != "history-failure") passed = passed && ReadSyncFile(context.configPath) == original;
                        }
                        for (const auto& entry : std::filesystem::directory_iterator(root))
                            if (entry.path().filename().wstring().find(L".parallel-") != std::wstring::npos) passed = false;
                        context.cancelRequested = false; context.listingFailed = false;
                        if (!passed) { step += std::string(":") + scenario; break; }
                    }
                    context.cloudRootIds[0].clear(); context.cloudRootIds[1].clear();
                    context.historyBinding.clear();
                }
            }
            context.runtimePath = runtime;
            error.clear();
        }
        if (passed) {
            step = "noninteractiveConfigWithoutStdin";
            const auto privateConfig = root + L"\\auth-protocol.conf";
            const auto logBefore = ReadSyncFile(context.logPath);
            std::string response;
            passed = RunProcess(context, {L"config", L"create", L"fixture", L"local", L"--non-interactive",
                L"--config", privateConfig}, MigrationStage::Connecting, error, nullptr, nullptr, &response, true) &&
                !AuthResponse(response).is_null() && AuthResponse(response)["State"] == "" &&
                ProbeAccount(context, privateConfig, L"fixture", error) && ReadSyncFile(context.logPath) == logBefore;
            DeleteFileW(privateConfig.c_str());
        }
        // Only synthetic local paths and an empty config: no account credentials
        // or cloud requests are used by this integration test.
        if (passed) {
            step = "silentListingProgress";
            const auto fixture = root + L"\\delayed-listing.ps1";
            passed = WriteEvidence(fixture, "param([string]$Cache, [string]$Owner)\r\n"
                "if ($Cache) { Set-Content -LiteralPath ($Cache + '.progress-' + $Owner) -Value '{\"mode\":\"changes\",\"items\":25,\"pages\":2}' }\r\n"
                "Start-Sleep -Seconds 3\r\nWrite-Output '['\r\n"
                "Write-Output '{\"Path\":\"sample.txt\",\"Size\":1,\"IsDir\":false,\"ModTime\":\"2026-09-09T10:00:00Z\"}'\r\nWrite-Output ']'\r\n");
            wchar_t systemDirectory[MAX_PATH] = {};
            passed = passed && GetSystemDirectoryW(systemDirectory, MAX_PATH) != 0;
            context.runtimePath = std::wstring(systemDirectory) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
            const auto updates = context.listingProgressUpdates.load();
            const auto providerUpdates = context.inventoryProgressUpdates.load();
            const auto cache = root + L"\\progress-cache";
            std::string output, parseError;
            SyncInventory inventory;
            passed = passed && RunProcess(context, {L"-NoProfile", L"-NonInteractive", L"-ExecutionPolicy", L"Bypass", L"-File", fixture,
                L"-Cache", cache, L"-Owner", std::to_wstring(GetCurrentProcessId())}, MigrationStage::Analyzing,
                error, nullptr, nullptr, &output, false, nullptr, cache) && context.listingProgressUpdates >= updates + 2 &&
                context.inventoryProgressUpdates >= providerUpdates + 2 &&
                ReadSyncInventory(output, inventory, parseError) && inventory.size() == 1;
            if (passed) {
                step = "cancelBothListings";
                const auto delayed = [&] {
                    std::wstring childError; std::string childOutput;
                    return RunProcess(context, {L"-NoProfile", L"-NonInteractive", L"-ExecutionPolicy", L"Bypass", L"-File", fixture},
                        MigrationStage::Analyzing, childError, nullptr, nullptr, &childOutput);
                };
                auto first = std::async(std::launch::async, delayed);
                auto second = std::async(std::launch::async, delayed);
                bool bothRunning = false;
                const auto deadline = GetTickCount64() + 2000;
                while (GetTickCount64() < deadline) {
                    EnterCriticalSection(&context.processLock);
                    bothRunning = context.childProcesses.size() == 2;
                    LeaveCriticalSection(&context.processLock);
                    if (bothRunning) break;
                    Sleep(10);
                }
                CancelTask(context);
                const bool firstOk = first.get(), secondOk = second.get();
                passed = bothRunning && !firstOk && !secondOk && context.childProcesses.empty();
                context.cancelRequested = false;
            }
            context.runtimePath = runtime;
        }
        const auto read = [](const std::filesystem::path& path) {
            std::ifstream file(path, std::ios::binary);
            if (!file) throw std::runtime_error("fixture read failed");
            return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        };
        const auto snapshot = [&](const std::wstring& path) {
            std::map<std::wstring, std::pair<ULONGLONG, std::string>> result;
            for (const auto& entry : std::filesystem::recursive_directory_iterator(path)) {
                // Directory enumeration can return cached timestamps for newly
                // created descendants. Read the current timestamp from a handle
                // so a later traversal cannot look like a write by the checker.
                HANDLE file = CreateFileW(entry.path().c_str(), FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS, nullptr);
                FILETIME writeTime{};
                const bool readTime = file != INVALID_HANDLE_VALUE && GetFileTime(file, nullptr, nullptr, &writeTime);
                if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
                if (!readTime) throw std::runtime_error("fixture timestamp read failed");
                const ULONGLONG ticks = (static_cast<ULONGLONG>(writeTime.dwHighDateTime) << 32) | writeTime.dwLowDateTime;
                result[entry.path().lexically_relative(path).wstring()] = {
                    ticks, entry.is_directory() ? "directory" : "file:" + read(entry.path())};
            }
            return result;
        };
        AnalysisReport analysisReport;
        const auto run = [&](MigrationStage stage, DWORD* exitCode = nullptr) {
            error.clear();
            auto args = MigrationArguments(stage, context.configPath, source, destination);
            if (stage == MigrationStage::Copying) {
                std::string list;
                if (!analysisReport.CopyList(list) || !WriteEvidence(root + L"\\copy-list.txt", list)) return false;
                args.insert(args.end(), {L"--files-from-raw", root + L"\\copy-list.txt"});
            }
            return RunProcess(context, args, stage, error, exitCode,
                stage == MigrationStage::Analyzing ? &analysisReport : nullptr);
        };
        if (passed) {
            step = "fixtures";
            passed = WriteEvidence(context.configPath, "") &&
                WriteEvidence(source + L"\\same.txt", "identical") &&
                WriteEvidence(destination + L"\\same.txt", "identical") &&
                WriteEvidence(source + L"\\changed.txt", "replacement contents") &&
                WriteEvidence(destination + L"\\changed.txt", "old") &&
                WriteEvidence(source + L"\\Personal Vault\\excluded.txt", "excluded") &&
                WriteEvidence(destination + L"\\extra.txt", "keep this file");
            for (int i = 0; passed && i < 32; ++i)
                passed = WriteEvidence(source + L"\\nested " + std::to_wstring(i) + L"\\été.txt", "fixture " + std::to_string(i));
            if (passed) std::filesystem::create_directories(source + L"\\empty directory");
        }
        if (passed) {
            const auto beforeSource = snapshot(source), beforeDestination = snapshot(destination);
            step = "readOnlyAnalysis";
            passed = run(MigrationStage::Analyzing) && snapshot(source) == beforeSource && snapshot(destination) == beforeDestination;
            if (passed) {
                step = "analysisReportCounts";
                passed = analysisReport.complete && analysisReport.Count('+') == 32 && analysisReport.Count('*') == 1 &&
                    analysisReport.Count('=') == 1 && analysisReport.Count('-') == 1 && analysisReport.Count('!') == 0 &&
                    analysisReport.CopySize() != L"unavailable" && analysisReport.files.count("Personal Vault/excluded.txt") == 0;
            }
            if (passed) {
                step = "copyAnalyzedListOnly";
                passed = WriteEvidence(source + L"\\late-file.txt", "not in the plan") && run(MigrationStage::Copying) &&
                    !std::filesystem::exists(destination + L"\\late-file.txt") && read(destination + L"\\changed.txt") == "replacement contents" &&
                    read(destination + L"\\extra.txt") == "keep this file" &&
                    read(destination + L"\\nested 31\\été.txt") == "fixture 31" &&
                    !std::filesystem::exists(destination + L"\\empty directory") &&
                    !std::filesystem::exists(destination + L"\\Personal Vault");
            }

        }
        if (passed) {
            step = "sharedSyncAnalysis";
            context.oneDrivePath = root + L"\\sync-one\\";
            context.googlePath = root + L"\\sync-google\\";
            context.configPath = root + L"\\sync-fixture.conf";
            passed = WriteEvidence(context.configPath, "[cloudnav-onedrive]\ntype = local\n[cloudnav-gdrive]\ntype = local\n") &&
                WriteEvidence(context.oneDrivePath + L"one.txt", "one only") &&
                WriteEvidence(context.googlePath + L"google.txt", "google only") &&
                WriteEvidence(context.oneDrivePath + L"both.txt", "OneDrive version") &&
                WriteEvidence(context.googlePath + L"both.txt", "Google version");
            if (passed) {
                const auto now = std::filesystem::file_time_type::clock::now();
                std::filesystem::last_write_time(context.oneDrivePath + L"both.txt", now - std::chrono::hours(2));
                std::filesystem::last_write_time(context.googlePath + L"both.txt", now - std::chrono::hours(1));
            }
            passed = passed && PrepareSharedHistory(context, error) && AcquireCloudLock(context, error);
            const auto odBefore = snapshot(context.oneDrivePath), gdBefore = snapshot(context.googlePath);
            const auto analyzeSync = [&] {
                context.sync = {};
                if (!ReadCurrentSync(context, context.sync, error, MigrationStage::Analyzing, true)) return false;
                context.plan = context.sync.Plan(context.mode);
                return true;
            };
            context.peakChildProcesses = 0;
            passed = passed && analyzeSync() && context.peakChildProcesses == 4 &&
                snapshot(context.oneDrivePath) == odBefore && snapshot(context.googlePath) == gdBefore;
            if (passed) {
                step = "reverseSyncCopy";
                context.mode = SyncMode::ToOneDrive;
                context.plan = context.sync.Plan(context.mode);
                const auto reads = context.inventoryReads.load();
                passed = WriteEvidence(context.googlePath + L"late-file.txt", "outside reviewed plan") &&
                    ExecuteSyncPlan(context, error) && context.inventoryReads == reads &&
                    context.transferProgress.CopiedFiles() == 2 && context.transferProgress.SkippedFiles() == 0 &&
                    context.transferProgress.CompletedBytes() == context.transferProgress.TotalBytes() &&
                    !std::filesystem::exists(context.oneDrivePath + L"late-file.txt") &&
                    read(context.oneDrivePath + L"both.txt") == "Google version" &&
                    read(context.oneDrivePath + L"google.txt") == "google only" && read(context.oneDrivePath + L"one.txt") == "one only" &&
                    !std::filesystem::exists(context.oneDrivePath + L".CloudNav-history/both.txt");
                passed = DeleteFileW((context.googlePath + L"late-file.txt").c_str()) && passed;
            }
            if (passed) {
                step = "forwardDirectOverwrite";
                context.mode = SyncMode::ToGoogle;
                passed = WriteEvidence(context.oneDrivePath + L"oneway.txt", "new source") &&
                    WriteEvidence(context.googlePath + L"oneway.txt", "old destination");
                const auto now = std::filesystem::file_time_type::clock::now();
                std::filesystem::last_write_time(context.oneDrivePath + L"oneway.txt", now - std::chrono::hours(1));
                std::filesystem::last_write_time(context.googlePath + L"oneway.txt", now - std::chrono::hours(2));
                passed = passed && analyzeSync() && ExecuteSyncPlan(context, error) &&
                    read(context.googlePath + L"oneway.txt") == "new source" &&
                    !std::filesystem::exists(context.googlePath + L".CloudNav-history/oneway.txt");
                if (passed) {
                    step = "preserveNewerDestination";
                    passed = WriteEvidence(context.googlePath + L"oneway.txt", "old destination");
                    std::filesystem::last_write_time(context.googlePath + L"oneway.txt", now - std::chrono::hours(2));
                    passed = passed && analyzeSync() && WriteEvidence(context.googlePath + L"oneway.txt", "destination edited since analysis");
                    std::filesystem::last_write_time(context.googlePath + L"oneway.txt", now);
                    passed = passed && ExecuteSyncPlan(context, error) &&
                        read(context.googlePath + L"oneway.txt") == "destination edited since analysis" &&
                        context.transferProgress.SkippedFiles() > 0;
                }
            }
            if (passed) {
                step = "denseReviewedCopy";
                for (int i = 0; passed && i < 64; ++i)
                    passed = WriteEvidence(context.oneDrivePath + L"dense\\file-" + std::to_wstring(i), "dense fixture");
                passed = passed && analyzeSync() && WriteEvidence(context.oneDrivePath + L"dense\\late-file", "outside plan") &&
                    ExecuteSyncPlan(context, error) && context.transferProgress.CopiedFiles() == 64 &&
                    !std::filesystem::exists(context.googlePath + L"dense\\late-file");
                for (int i = 0; passed && i < 64; ++i)
                    passed = read(context.googlePath + L"dense\\file-" + std::to_wstring(i)) == "dense fixture";
                passed = DeleteFileW((context.oneDrivePath + L"dense\\late-file").c_str()) && passed;
            }
            if (passed) {
                step = "firstBidirectionalMerge";
                context.mode = SyncMode::Bidirectional;
                passed = analyzeSync() && !context.sync.hasBaseline && context.sync.recovery;
                const auto reads = context.inventoryReads.load();
                passed = passed && ExecuteSyncPlan(context, error) && context.inventoryReads == reads + 2 &&
                    read(context.googlePath + L"one.txt") == "one only" && analyzeSync() && context.sync.hasBaseline;
            }
            if (passed) {
                step = "lateArrivalWaitsForNextSync";
                passed = WriteEvidence(context.googlePath + L"planned-addition.txt", "planned") && analyzeSync() &&
                    WriteEvidence(context.googlePath + L"late-addition.txt", "arrived after analysis") &&
                    ExecuteSyncPlan(context, error) && !std::filesystem::exists(context.oneDrivePath + L"late-addition.txt") &&
                    analyzeSync() && context.sync.hasBaseline && !context.sync.previousGoogle.count("late-addition.txt") &&
                    std::any_of(context.plan.begin(), context.plan.end(), [](const auto& row) {
                        return row.path == "late-addition.txt" && row.action == SyncAction::ToOneDrive;
                    }) && ExecuteSyncPlan(context, error) &&
                    read(context.oneDrivePath + L"late-addition.txt") == "arrived after analysis" && analyzeSync();
            }
            if (passed) {
                step = "unchangedBidirectionalSync";
                const auto reads = context.inventoryReads.load(), starts = context.processStarts.load();
                const auto local = ReadSyncFile(SyncStatePath(context));
                const auto one = ReadSyncFile(SharedHistoryPath(context, true));
                const auto google = ReadSyncFile(SharedHistoryPath(context, false));
                passed = SyncBaselineUnchanged(context.sync) && ExecuteSyncPlan(context, error) &&
                    context.inventoryReads == reads && context.processStarts == starts + 2 &&
                    ReadSyncFile(SyncStatePath(context)) == local &&
                    ReadSyncFile(SharedHistoryPath(context, true)) == one &&
                    ReadSyncFile(SharedHistoryPath(context, false)) == google &&
                    !std::filesystem::exists(SyncStatePath(context) + L".pending");
            }
            if (passed) {
                step = "equalAdditionsUpdateHistory";
                passed = WriteEvidence(context.oneDrivePath + L"added-on-both.txt", "same content") &&
                    WriteEvidence(context.googlePath + L"added-on-both.txt", "same content") && analyzeSync();
                const auto reads = context.inventoryReads.load();
                passed = passed && std::all_of(context.plan.begin(), context.plan.end(),
                    [](const auto& row) { return row.action == SyncAction::None; }) &&
                    !SyncBaselineUnchanged(context.sync) && ExecuteSyncPlan(context, error) &&
                    context.inventoryReads == reads + 2 && analyzeSync() && SyncBaselineUnchanged(context.sync);
            }
            if (passed) {
                step = "bidirectionalNewerWins";
                const auto now = std::filesystem::file_time_type::clock::now();
                passed = WriteEvidence(context.oneDrivePath + L"latest-one.txt", "new OneDrive version") &&
                    WriteEvidence(context.googlePath + L"latest-one.txt", "old Google version") &&
                    WriteEvidence(context.oneDrivePath + L"latest-google.txt", "old OneDrive version") &&
                    WriteEvidence(context.googlePath + L"latest-google.txt", "new Google version");
                std::filesystem::last_write_time(context.oneDrivePath + L"latest-one.txt", now);
                std::filesystem::last_write_time(context.googlePath + L"latest-one.txt", now - std::chrono::hours(1));
                std::filesystem::last_write_time(context.oneDrivePath + L"latest-google.txt", now - std::chrono::hours(1));
                std::filesystem::last_write_time(context.googlePath + L"latest-google.txt", now);
                passed = passed && analyzeSync() && UnattendedSyncBlocker(context.sync, context.plan, 10).empty() &&
                    ExecuteSyncPlan(context, error) && read(context.googlePath + L"latest-one.txt") == "new OneDrive version" &&
                    read(context.oneDrivePath + L"latest-google.txt") == "new Google version";
                bool archivedGoogle = false, archivedOneDrive = false;
                for (const auto& entry : std::filesystem::recursive_directory_iterator(context.googlePath + L".CloudNav-history"))
                    if (entry.is_regular_file() && entry.path().filename() == L"latest-one.txt") archivedGoogle |= read(entry.path()) == "old Google version";
                for (const auto& entry : std::filesystem::recursive_directory_iterator(context.oneDrivePath + L".CloudNav-history"))
                    if (entry.is_regular_file() && entry.path().filename() == L"latest-google.txt") archivedOneDrive |= read(entry.path()) == "old OneDrive version";
                passed = passed && archivedGoogle && archivedOneDrive && analyzeSync();
            }
            if (passed) {
                step = "changedLocalHistoryRejected";
                const auto state = context.sync.baselineDocument;
                const auto reads = context.inventoryReads.load();
                passed = WriteEvidence(SyncStatePath(context), state + " ") && !ExecuteSyncPlan(context, error) &&
                    context.inventoryReads == reads && WriteEvidence(SyncStatePath(context), state);
            }
            if (passed) {
                step = "bidirectionalConflicts";
                const auto now = std::filesystem::file_time_type::clock::now();
                for (const auto* path : {L"one.txt", L"nested\\one.txt", L"nested\\été.txt"}) {
                    passed = passed && WriteEvidence(context.oneDrivePath + path, "updated during preview") &&
                        WriteEvidence(context.googlePath + path, "also edited on Google");
                    std::filesystem::last_write_time(context.oneDrivePath + path, now);
                    std::filesystem::last_write_time(context.googlePath + path, now);
                }
                passed = passed && analyzeSync() && UnattendedSyncBlocker(context.sync, context.plan, 10).empty();
                const auto starts = context.processStarts.load();
                passed = passed && ExecuteSyncPlan(context, error) && context.processStarts == starts + 15 &&
                    context.transferProgress.CopiedFiles() == 9 && context.transferProgress.SkippedFiles() == 0;
                size_t preserved = 0;
                for (const auto& entry : std::filesystem::recursive_directory_iterator(context.oneDrivePath)) {
                    if (entry.path().filename().wstring().find(L".conflict-Google-") != std::wstring::npos) {
                        const auto relative = std::filesystem::relative(entry.path(), context.oneDrivePath);
                        preserved += read(entry.path()) == "also edited on Google" &&
                            read(std::filesystem::path(context.googlePath) / relative) == "also edited on Google";
                    }
                }
                passed = passed && preserved == 3;
                for (const auto* path : {L"one.txt", L"nested\\one.txt", L"nested\\été.txt"})
                    passed = passed && read(context.googlePath + path) == "updated during preview";
            }
            if (passed) {
                step = "bidirectionalArchivedDeletion";
                passed = DeleteFileW((context.oneDrivePath + L"google.txt").c_str()) && analyzeSync() && context.sync.hasBaseline &&
                    ExecuteSyncPlan(context, error) && !std::filesystem::exists(context.googlePath + L"google.txt");
                bool archived = false;
                for (const auto& entry : std::filesystem::recursive_directory_iterator(context.googlePath + L".CloudNav-history"))
                    if (entry.is_regular_file() && entry.path().filename() == L"google.txt") archived |= read(entry.path()) == "google only";
                passed = passed && archived;
            }
            if (passed) {
                step = "interruptedSyncRecovery";
                passed = WriteEvidence(SyncStatePath(context) + L".pending", "pending") &&
                    WriteEvidence(context.oneDrivePath + L"both.txt.conflict-Google-interrupted", "Google version") &&
                    MoveFileW((context.googlePath + L"both.txt").c_str(), (context.googlePath + L"both.txt.conflict-Google-interrupted").c_str()) &&
                    analyzeSync() && context.sync.recovery && !context.sync.hasBaseline;
                if (passed) {
                    for (const auto& row : context.sync.Plan(SyncMode::Bidirectional))
                        passed = passed && row.action != SyncAction::DeleteGoogle && row.action != SyncAction::DeleteOneDrive;
                    passed = passed && ExecuteSyncPlan(context, error) && read(context.googlePath + L"both.txt") == "Google version";
                }
            }
            if (passed) {
                step = "automaticExpiredDeletionRecovery";
                for (const bool deletedOnGoogle : {true, false}) {
                    const std::wstring name = deletedOnGoogle ? L"expired-google.txt" : L"expired-onedrive.txt";
                    passed = passed && WriteEvidence(context.oneDrivePath + name, "unchanged survivor") &&
                        WriteEvidence(context.googlePath + name, "unchanged survivor") && analyzeSync() &&
                        ExecuteSyncPlan(context, error);
                    if (!passed) break;
                    const auto baseline = SyncJson::parse(ReadSyncFile(SharedHistoryPath(context, true))).at("data").at("baseline");
                    const auto journal = SharedSyncState(baseline, "expired-deletion", true, SyncClockSeconds() - 31 * 60);
                    passed = WriteEvidence(SharedHistoryPath(context, true), journal) &&
                        WriteEvidence(SharedHistoryPath(context, false), journal) &&
                        DeleteFileW(((deletedOnGoogle ? context.googlePath : context.oneDrivePath) + name).c_str()) &&
                        RunUnattendedSync(context, false, false, L"", 10, error) == 0 &&
                        !std::filesystem::exists(context.oneDrivePath + name) &&
                        !std::filesystem::exists(context.googlePath + name) &&
                        !std::filesystem::exists(SyncStatePath(context) + L".pending");
                    bool archived = false;
                    for (const auto& entry : std::filesystem::recursive_directory_iterator(
                        (deletedOnGoogle ? context.oneDrivePath : context.googlePath) + L".CloudNav-history"))
                        if (entry.is_regular_file() && entry.path().filename() == name) archived |= read(entry.path()) == "unchanged survivor";
                    passed = passed && archived && RunUnattendedSync(context, false, false, L"", 10, error) == 0;
                }
            }
            if (passed) {
                step = "batchedArchiveRecovery";
                SyncAnalysis batch;
                batch.complete = batch.recoveryExpired = true;
                batch.archiveGenerations = {"batch-first", "batch-absent", "batch-last"};
                const std::string first = "été [1]/# déjà vu.txt", last = "other/sub/été + 2.txt";
                const SyncFile survivor{4, "2026-09-09T10:00:00Z"};
                batch.google[first] = batch.google[last] = survivor;
                for (int i = 0; i < 1000; ++i) batch.google["missing/" + std::to_string(i)] = survivor;
                batch.previousOneDrive = batch.previousGoogle = batch.google;
                const auto archive = [&](const std::string& path, bool oneDrive = true) {
                    auto file = (oneDrive ? context.oneDrivePath : context.googlePath) + L".CloudNav-history\\" + Utf8ToWide(path);
                    std::replace(file.begin(), file.end(), L'/', L'\\');
                    return WriteEvidence(file, "archive");
                };
                const auto starts = context.processStarts.load();
                passed = archive("batch-first/" + first) && archive("batch-last/" + first + "/child.txt") &&
                    archive("batch-last/" + last) && archive("batch-first/other/0") &&
                    archive("batch-first/missing/1", false) &&
                    RecoverArchivedOverwrites(context, batch, error) && context.processStarts <= starts + 3 &&
                    batch.recoveryCopies == decltype(batch.recoveryCopies){{true, first}, {true, last}};
                // Without the first match, the same path is a directory and must block recovery.
                batch.recoveryCopies.clear();
                batch.archiveGenerations = {"batch-last"};
                std::wstring directoryError;
                passed = passed && !RecoverArchivedOverwrites(context, batch, directoryError) && !directoryError.empty();
            }
            if (passed) {
                step = "automaticArchivedOverwriteRecovery";
                for (const bool destinationOneDrive : {true, false}) {
                    const std::wstring name = destinationOneDrive ? L"overwrite-onedrive.txt" : L"overwrite-google.txt";
                    passed = passed && WriteEvidence(context.oneDrivePath + name, "newer unchanged source") &&
                        WriteEvidence(context.googlePath + name, "newer unchanged source") && analyzeSync() &&
                        ExecuteSyncPlan(context, error);
                    if (!passed) break;
                    const auto baseline = SyncJson::parse(ReadSyncFile(SharedHistoryPath(context, true))).at("data").at("baseline");
                    const auto journal = SharedSyncState(baseline, "legacy-overwrite", true, SyncClockSeconds() - 31 * 60);
                    const auto overwriteDestination = (destinationOneDrive ? context.oneDrivePath : context.googlePath) + name;
                    const auto archive = (destinationOneDrive ? context.oneDrivePath : context.googlePath) + L".CloudNav-history/legacy-overwrite/" + name;
                    passed = WriteEvidence(overwriteDestination, "older destination archived before crash") && EnsureParentDirectory(archive) &&
                        MoveFileW(overwriteDestination.c_str(), archive.c_str()) && WriteEvidence(SharedHistoryPath(context, true), journal) &&
                        WriteEvidence(SharedHistoryPath(context, false), journal);
                    context.syncTestStopAfter = "journal";
                    passed = passed && RunUnattendedSync(context, false, false, L"", 10, error) == 1 &&
                        error == L"Synthetic interruption at journal";
                    context.syncTestStopAfter.clear();
                    if (!passed) break;
                    auto retry = SyncJson::parse(ReadSyncFile(SharedHistoryPath(context, true)));
                    retry["data"]["pendingSince"] = SyncClockSeconds() - 31 * 60;
                    retry["sha256"] = SyncDigest(retry.at("data").dump());
                    passed = WriteEvidence(SharedHistoryPath(context, true), retry.dump()) &&
                        WriteEvidence(SharedHistoryPath(context, false), retry.dump());
                    std::filesystem::last_write_time(SyncStatePath(context) + L".pending",
                        std::filesystem::file_time_type::clock::now() - std::chrono::minutes(31));
                    error.clear();
                    passed = passed && RunUnattendedSync(context, false, false, L"", 10, error) == 0 &&
                        read(context.oneDrivePath + name) == "newer unchanged source" &&
                        read(context.googlePath + name) == "newer unchanged source" &&
                        read(archive) == "older destination archived before crash";
                }
            }
            if (passed) {
                step = "journaledMoveRecovery";
                unsigned moveCase = 0;
                for (const bool movedOnGoogle : {true, false}) {
                    for (const auto* phase : {"", "legacy", "journal", "copy", "verified", "removed"}) {
                        if (!passed) break;
                        step = "journaledMoveRecovery-" + std::to_string(moveCase) + "-" + phase;
                        const auto original = L"move-" + std::to_wstring(moveCase) + L".txt";
                        const auto replacement = (moveCase++ % 2 ? L"filed\\" : L"renamed-") + original;
                        const auto contents = "keep organized " + std::to_string(moveCase);
                        passed = WriteEvidence(context.oneDrivePath + original, contents) &&
                            WriteEvidence(context.googlePath + original, contents) &&
                            analyzeSync() && ExecuteSyncPlan(context, error) && analyzeSync();
                        const auto completed = ReadSyncFile(SharedHistoryPath(context, true));
                        const auto& movedRoot = movedOnGoogle ? context.googlePath : context.oneDrivePath;
                        const auto& otherRoot = movedOnGoogle ? context.oneDrivePath : context.googlePath;
                        passed = passed && EnsureParentDirectory(movedRoot + replacement) &&
                            MoveFileW((movedRoot + original).c_str(), (movedRoot + replacement).c_str());
                        if (std::string(phase) == "legacy") {
                            const auto baseline = SyncJson::parse(completed).at("data").at("baseline");
                            const auto pending = SharedSyncState(baseline, "legacy-move", true, SyncClockSeconds() - 31 * 60);
                            passed = passed && WriteEvidence(SharedHistoryPath(context, true), pending) &&
                                WriteEvidence(SharedHistoryPath(context, false), pending);
                        } else if (*phase) {
                            context.syncTestStopAfter = phase;
                            passed = passed && RunUnattendedSync(context, false, false, L"", 10, error) == 1 &&
                                error == L"Synthetic interruption at " + Utf8ToWide(phase);
                            context.syncTestStopAfter.clear();
                            if (passed && std::string(phase) == "copy")
                                passed = WriteEvidence(SharedHistoryPath(context, true), completed); // interrupted mirror upload
                            if (passed && std::string(phase) == "verified") {
                                for (const auto& changedPath : {otherRoot + original, movedRoot + replacement, otherRoot + replacement}) {
                                    if (!passed) break;
                                    const auto stamp = std::filesystem::last_write_time(changedPath);
                                    passed = WriteEvidence(changedPath, "edited while interrupted");
                                    error.clear();
                                    passed = passed && RunUnattendedSync(context, false, false, L"", 10, error) == 3 &&
                                        read(changedPath) == "edited while interrupted" && std::filesystem::exists(otherRoot + original);
                                    passed = WriteEvidence(changedPath, contents) && passed;
                                    std::filesystem::last_write_time(changedPath, stamp);
                                }
                            }
                        }
                        error.clear();
                        context.sync = {}; // discard the previous process's in-memory plan
                        passed = passed && RunUnattendedSync(context, false, false, L"", 10, error) == 0 &&
                            !std::filesystem::exists(movedRoot + original) && !std::filesystem::exists(otherRoot + original) &&
                            read(movedRoot + replacement) == contents && read(otherRoot + replacement) == contents &&
                            !std::filesystem::exists(SyncStatePath(context) + L".pending");
                        for (const auto& account : {context.oneDrivePath, context.googlePath})
                            for (const auto& entry : std::filesystem::recursive_directory_iterator(account + L".CloudNav-history"))
                                if (entry.is_regular_file() && entry.path().filename() == original) passed = false;
                        passed = passed && RunUnattendedSync(context, false, false, L"", 10, error) == 0 &&
                            !std::filesystem::exists(movedRoot + original) && !std::filesystem::exists(otherRoot + original);
                    }
                }
                error.clear();
                passed = passed && analyzeSync() && context.sync.hasBaseline;
            }
            if (passed) {
                step = "portableCloudHistory";
                const auto oldConfig = context.configPath;
                context.configPath = root + L"\\another-profile.conf";
                passed = WriteEvidence(context.configPath, ReadSyncFile(oldConfig)) && analyzeSync() &&
                    context.sync.hasBaseline && !context.sync.recovery && context.sync.baselineDocument.empty();
                context.configPath = oldConfig;
            }
            if (passed) {
                step = "parallelHistoryReads";
                context.peakChildProcesses = 0;
                passed = RefreshSharedHistory(context, context.sync, error) && context.peakChildProcesses == 2 &&
                    context.sync.hasBaseline && !context.sync.recovery;
            }
            if (passed) {
                step = "partialCloudHistory";
                const auto path = SharedHistoryPath(context, false);
                const auto complete = ReadSyncFile(path);
                passed = WriteEvidence(path, "{partial") && analyzeSync() && context.sync.recovery && !context.sync.hasBaseline;
                for (const auto& row : context.sync.Plan(SyncMode::Bidirectional))
                    passed = passed && row.action != SyncAction::DeleteGoogle && row.action != SyncAction::DeleteOneDrive;
                passed = WriteEvidence(path, complete) && passed;
                const auto statePath = SyncStatePath(context);
                const auto local = ReadSyncFile(statePath);
                auto legacy = SyncJson::parse(local);
                legacy["binding"] = SyncBinding(context);
                passed = passed && WriteEvidence(statePath, legacy.dump()) && WriteEvidence(path, "") &&
                    WriteEvidence(SharedHistoryPath(context, true), "") && analyzeSync() &&
                    context.sync.recovery && !context.sync.hasBaseline;
                passed = WriteEvidence(statePath, local) && WriteEvidence(path, complete) &&
                    WriteEvidence(SharedHistoryPath(context, true), complete) && passed;
            }
            if (passed) {
                step = "selectiveArchiveReview";
                for (const auto& account : {context.oneDrivePath, context.googlePath})
                    passed = passed && WriteEvidence(account + kQuickSyncAccessMarker, "fixture marker") &&
                        WriteEvidence(account + L"approved.txt", "archive") && WriteEvidence(account + L"deferred.txt", "keep");
                const auto approve = [&](SyncAction action) {
                    std::vector<unsigned char> selected(context.plan.size());
                    for (size_t i = 0; i < selected.size(); ++i) selected[i] = context.plan[i].action == action;
                    return ExecuteSyncPlan(context, error, selected);
                };
                const auto unattended = [&](unsigned limit) {
                    context.sync = {}; // Reload pending approvals from the persisted history.
                    return RunUnattendedSync(context, false, false, kQuickSyncAccessMarker, limit, error) == 0;
                };
                const auto stillPending = [&] {
                    return context.sync.deletionReviewPending && context.sync.deferredGoogle == 1 &&
                        read(context.googlePath + L"deferred.txt") == "keep" &&
                        !std::filesystem::exists(context.oneDrivePath + L"deferred.txt");
                };
                passed = passed && analyzeSync() && ExecuteSyncPlan(context, error) &&
                    DeleteFileW((context.googlePath + L"approved.txt").c_str()) &&
                    DeleteFileW((context.oneDrivePath + L"deferred.txt").c_str()) &&
                    WriteEvidence(context.oneDrivePath + L"ordinary-addition.txt", "copy too") &&
                    unattended(0) && context.sync.deferredOneDrive == 1 && stillPending() &&
                    read(context.oneDrivePath + L"approved.txt") == "archive" &&
                    !std::filesystem::exists(context.googlePath + L"approved.txt") &&
                    read(context.googlePath + L"ordinary-addition.txt") == "copy too" &&
                    analyzeSync() && context.sync.deletionReviewPending && approve(SyncAction::DeleteOneDrive) && stillPending() &&
                    !std::filesystem::exists(context.oneDrivePath + L"approved.txt") &&
                    WriteEvidence(context.googlePath + L"after-review.txt", "sync while pending") &&
                    unattended(10) && context.sync.google.size() > 10 && context.sync.deferredOneDrive == 0 && stillPending() &&
                    read(context.oneDrivePath + L"after-review.txt") == "sync while pending" &&
                    analyzeSync() && context.sync.deletionReviewPending && approve(SyncAction::DeleteGoogle) &&
                    !std::filesystem::exists(context.googlePath + L"deferred.txt") && analyzeSync() &&
                    context.sync.hasSharedBaseline && !context.sync.deletionReviewPending;
                if (passed) {
                    step = "wholeFolderArchive";
                    const auto files = [&](bool create) {
                        for (const auto* folder : {L"whole\\nested\\", L"mixed\\"}) {
                            for (size_t i = 0; i < kArchiveFolderMinFiles; ++i) {
                                const auto file = folder + std::to_wstring(i) + L".txt";
                                if (create ? !WriteEvidence(context.oneDrivePath + file, "reviewed") :
                                    !DeleteFileW((context.googlePath + file).c_str())) return false;
                            }
                        }
                        return true;
                    };
                    const auto extra = context.oneDrivePath + L"mixed\\desktop.ini";
                    passed = files(true) && analyzeSync() && ExecuteSyncPlan(context, error) && files(false);
                    if (passed) {
                        step = "wholeFolderApproval";
                        passed = analyzeSync() && WriteEvidence(extra, "keep outside selection") && approve(SyncAction::DeleteOneDrive) &&
                            context.archivedFolders == 1 && context.transferProgress.CompletedFiles() == 2 * kArchiveFolderMinFiles &&
                            !std::filesystem::exists(context.oneDrivePath + L"whole") && read(extra) == "keep outside selection" &&
                            !std::filesystem::exists(context.oneDrivePath + L"mixed\\0.txt") && analyzeSync();
                    }
                }
            }
            if (passed) {
                step = "unattendedSyncPreview";
                passed = ReleaseCloudLock(context, error) && RunUnattendedSync(context, true, false, L"", 10, error) == 0;
            }
        }
    } catch (const std::exception& e) {
        passed = false; error = Utf8ToWide(e.what());
    }
    std::wstring unlockError;
    if (!ReleaseCloudLock(context, unlockError)) { passed = false; error += unlockError; }
    DeleteCriticalSection(&context.processLock);
    if (!EnsureParentDirectory(resultPath)) return 3;
    HANDLE file = CreateFileW(resultPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 4;
    const std::string json = passed
        ? "{\"passed\":true,\"embeddedVersion\":\"1.75.0-cloudnav.11\",\"readOnlyAnalysis\":true,\"copyAnalyzedListOnly\":true,\"sharedSyncAnalysis\":true,\"reverseCopy\":true,\"bidirectionalConflicts\":true,\"archivedDeletion\":true,\"parallelListings\":true,\"cancelBothListings\":true,\"silentListingProgress\":true,\"reviewedPlanReused\":true,\"changedLocalHistoryRejected\":true,\"interruptedRecovery\":true,\"journaledMoveRecovery\":true,\"moveRecoveryCases\":12,\"verifiedMovesWithoutArchive\":true,\"portableCloudHistory\":true,\"parallelHistoryReads\":true,\"overlappingAnalysisReads\":true,\"cancelAllAnalysisReads\":true,\"partialCloudHistory\":true,\"selectiveArchiveReview\":true,\"wholeFolderArchive\":true,\"unattendedPreview\":true}\n"
        : SyncJson({{"passed", false}, {"failedStep", step}, {"error", WideToUtf8(error)}}).dump();
    DWORD written = 0;
    const bool wrote = WriteFile(file, json.data(), static_cast<DWORD>(json.size()), &written, nullptr) && written == json.size();
    CloseHandle(file);
    return passed && wrote ? 0 : 1;
}

}  // namespace cloudnav
