#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <taskschd.h>
#include <wrl/client.h>

#include <filesystem>
#include <fstream>

#include "activity.h"
#include "auth_logic.h"
#include "sync_state.h"

#pragma comment(lib, "taskschd.lib")
#pragma comment(lib, "oleaut32.lib")

namespace cloudnav {
namespace activity {
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Run, completed, files, bytes, result, scheduled, copy, measured, account)
}
namespace {
using activity::Run;
using Microsoft::WRL::ComPtr;
using Path = std::filesystem::path;

Path MigrationDirectory() {
    PWSTR local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local))) return {};
    Path root(local);
    CoTaskMemFree(local);
    return root / L"CloudNav" / L"Migration";
}

std::string ReadConfig(const Path& root) {
    std::ifstream input(root / L"rclone.conf", std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), {});
}

std::string AccountId(const std::string& config) {
    try { return SyncDigest(SyncBindingMaterial(config)); }
    catch (...) { return {}; }
}

std::uint64_t Ticks(FILETIME time) {
    return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

std::wstring Clock(const SYSTEMTIME& local) {
    wchar_t text[8] = {};
    swprintf_s(text, L"%02u:%02u", local.wHour, local.wMinute);
    return text;
}

std::wstring When(const SYSTEMTIME& local, const wchar_t* today) {
    SYSTEMTIME now = {};
    GetLocalTime(&now);
    if (now.wYear == local.wYear && now.wMonth == local.wMonth && now.wDay == local.wDay)
        return std::wstring(today) + Clock(local);
    wchar_t date[32] = {};
    GetDateFormatEx(L"en-GB", 0, &local, L"d MMM yyyy", date, ARRAYSIZE(date), nullptr);
    return std::wstring(date) + L" at " + Clock(local);
}

std::wstring Frequency(IRegisteredTask* task) {
    ComPtr<ITaskDefinition> definition;
    ComPtr<ITriggerCollection> triggers;
    LONG count = 0;
    if (SUCCEEDED(task->get_Definition(&definition)) && SUCCEEDED(definition->get_Triggers(&triggers)) &&
        SUCCEEDED(triggers->get_Count(&count))) {
        for (LONG i = 1; i <= count; ++i) {
            ComPtr<ITrigger> trigger;
            ComPtr<IRepetitionPattern> repetition;
            VARIANT_BOOL enabled = VARIANT_FALSE;
            BSTR interval = nullptr;
            if (FAILED(triggers->get_Item(i, &trigger)) || FAILED(trigger->get_Enabled(&enabled)) || !enabled ||
                FAILED(trigger->get_Repetition(&repetition)) || FAILED(repetition->get_Interval(&interval)) || !interval) continue;
            const std::wstring text(interval);
            SysFreeString(interval);
            if (text == L"PT1H" || text == L"PT60M") return L"Every hour";
            if (text == L"P1D" || text == L"PT24H") return L"Daily";
            if (text.size() > 3 && text.compare(0, 2, L"PT") == 0 &&
                text.find_first_not_of(L"0123456789", 2) == text.size() - 1) {
                if (text.back() == L'M') return L"Every " + text.substr(2, text.size() - 3) + L" min";
                if (text.back() == L'H') return L"Every " + text.substr(2, text.size() - 3) + L" hours";
            }
        }
    }
    return L"Scheduled";
}

// Task Scheduler returns local DATE values. Compare its start time to the last
// completed run to catch a crash before the worker could replace its report.
Run Schedule(DashboardActivity& dashboard) {
    ComPtr<ITaskService> scheduler;
    const VARIANT empty = {};
    if (FAILED(CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&scheduler))) ||
        FAILED(scheduler->Connect(empty, empty, empty, empty))) return {};
    ComPtr<ITaskFolder> folder;
    BSTR name = SysAllocString(L"\\");
    const HRESULT opened = scheduler->GetFolder(name, &folder);
    SysFreeString(name);
    if (FAILED(opened)) return {};
    ComPtr<IRegisteredTask> task;
    name = SysAllocString(L"OneDrive-GDrive-Bidirectional-Sync");
    const HRESULT found = folder->GetTask(name, &task);
    SysFreeString(name);
    if (found == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {
        dashboard.nextRun = L"No scheduled sync";
        dashboard.frequency = L"Manual only";
    }
    if (FAILED(found)) return {};
    TASK_STATE state = TASK_STATE_UNKNOWN;
    if (FAILED(task->get_State(&state))) return {};
    dashboard.running = state == TASK_STATE_RUNNING || state == TASK_STATE_QUEUED;
    DATE date = 0;
    SYSTEMTIME local = {};
    if (state == TASK_STATE_DISABLED) {
        dashboard.nextRun = L"No upcoming sync";
        dashboard.frequency = L"Disabled";
    } else {
        dashboard.frequency = Frequency(task.Get());
        if (SUCCEEDED(task->get_NextRunTime(&date)) && date > 0 && VariantTimeToSystemTime(date, &local)) {
            const auto time = When(local, L"at ");
            dashboard.nextRun = L"Next sync " + time;
        } else dashboard.nextRun = L"No upcoming sync";
    }
    LONG result = 0;
    SYSTEMTIME utc = {};
    FILETIME stamp = {};
    if (dashboard.running || FAILED(task->get_LastRunTime(&date)) || date <= 0 ||
        !VariantTimeToSystemTime(date, &local) || local.wYear < 2000 ||
        !TzSpecificLocalTimeToSystemTime(nullptr, &local, &utc) || !SystemTimeToFileTime(&utc, &stamp) ||
        FAILED(task->get_LastTaskResult(&result)) || result == SCHED_S_TASK_HAS_NOT_RUN) return {};
    Run run;
    run.scheduled = true;
    run.completed = Ticks(stamp);
    run.result = result == 0 ? 5 : result == 2 || result == 3 ? result : 1;
    return run;
}

Run ScheduledReport(const Path& root) {
    // Read the time and body from one file handle, even while the next run
    // atomically replaces the report. Inventory counts are not transfer totals.
    const HANDLE file = CreateFileW((root / L"scheduled-sync-result.json").c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    FILETIME stamp = {};
    char text[8192] = {};
    DWORD length = 0;
    const bool read = GetFileTime(file, nullptr, nullptr, &stamp) && ReadFile(file, text, sizeof(text), &length, nullptr);
    CloseHandle(file);
    if (!read) return {};
    const auto report = SyncJson::parse(text, text + length, nullptr, false);
    Run run;
    run.completed = Ticks(stamp);
    run.scheduled = true;
    run.result = 5; // No trustworthy transfer result.
    if (!report.is_object()) return run;
    if ((report.contains("activityEligible") && report["activityEligible"] != true) ||
        (report.contains("preview") && report["preview"] == true) ||
        (report.contains("publishedHistory") && report["publishedHistory"] == true)) return {};
    if (report.contains("exitCode") && report["exitCode"].is_number_integer() && report.contains("success")) {
        const auto code = report["exitCode"].get<long long>();
        run.result = code == 0 && report["success"] == true ? 0 : code == 2 || code == 3 ? static_cast<int>(code) : 1;
    }
    return run;
}

// Serialize concurrent app and scheduled writes independently of the sync lock.
struct LogLock {
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\CloudNav.Activity");
    DWORD wait = mutex ? WaitForSingleObject(mutex, 1000) : WAIT_FAILED;
    bool acquired = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
    ~LogLock() {
        if (acquired) ReleaseMutex(mutex);
        if (mutex) CloseHandle(mutex);
    }
};

std::vector<Run> UpdateLog(const Path& root, const Run& run) {
    LogLock lock;
    const Path path = root / L"activity.json";
    std::vector<Run> entries;
    {
        std::ifstream file(path, std::ios::binary);
        if (file) {
            const auto saved = SyncJson::parse(file, nullptr, false);
            if (saved.is_array()) for (const auto& item : saved) {
                try { activity::Remember(entries, item.get<Run>()); }
                catch (const SyncJson::exception&) {} // Ignore a malformed row.
            }
        }
    }
    if (activity::Remember(entries, run) && lock.acquired) {
        const Path temporary = root / L"activity.json.tmp";
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        out << SyncJson(entries);
        out.close();
        if (out) MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }
    return entries;
}

ActivityEntry Describe(const Run& run) {
    ActivityEntry entry;
    entry.success = run.result == 0;
    entry.title = run.scheduled ? L"Scheduled sync" : run.copy ? L"Manual copy" : L"Manual sync";
    const FILETIME time = {static_cast<DWORD>(run.completed), static_cast<DWORD>(run.completed >> 32)};
    SYSTEMTIME utc = {}, local = {};
    if (FileTimeToSystemTime(&time, &utc) && SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) {
        entry.time = Clock(local);
        entry.when = When(local, L"Today at ");
    }
    entry.size = L"—";
    switch (run.result) {
    case 0:
        entry.status = run.copy ? L"Last copy successful" : L"Last sync successful";
        if (!run.measured) entry.files = L"Completed";
        else if (!run.files) entry.files = L"No changes";
        else {
            entry.files = std::to_wstring(run.files) + (run.files == 1 ? L" file" : L" files");
            entry.size = FormatBytes(run.bytes);
            const auto decimal = entry.size.find(L".0 ");
            if (decimal != std::wstring::npos) entry.size.erase(decimal, 2);
        }
        entry.details = entry.files + (entry.size == L"—" ? L"" : L"  ·  " + entry.size);
        break;
    case 2:
        entry.status = L"Sync skipped"; entry.files = L"Skipped";
        entry.details = L"Another CloudNav operation was already running.";
        break;
    case 3:
        entry.status = L"Sync needs review"; entry.files = L"Needs review";
        entry.details = L"Open Detailed sync to check the plan before retrying.";
        break;
    case 4:
        entry.status = run.copy ? L"Copy cancelled" : L"Sync cancelled"; entry.files = L"Cancelled";
        entry.details = L"Analyze again to review remaining changes.";
        break;
    case 5:
        entry.status = L"Sync result unavailable"; entry.files = L"Unknown";
        entry.details = L"No valid result was found for this scheduled run.";
        break;
    default:
        entry.status = run.copy ? L"Last copy failed" : L"Last sync failed"; entry.files = L"Failed";
        entry.details = L"Open Detailed sync to check both accounts and analyze again.";
    }
    return entry;
}
} // namespace

DashboardActivity ReadActivity(bool demoMode) noexcept {
    DashboardActivity dashboard;
    try {
        if (demoMode) {
            dashboard.oneDriveReady = dashboard.googleReady = true;
            dashboard.nextRun = L"Next sync at 15:00";
            dashboard.frequency = L"Every hour";
            dashboard.entries = {
                {true, L"Scheduled sync", L"Last sync successful", L"14:00", L"Today at 14:00", L"12 files", L"24 MB", L"12 files  ·  24 MB"},
                {true, L"Scheduled sync", L"Last sync successful", L"13:00", L"Today at 13:00", L"No changes", L"—", L"No changes"},
                {true, L"Manual sync", L"Last sync successful", L"12:24", L"Today at 12:24", L"3 files", L"8 MB", L"3 files  ·  8 MB"}
            };
            return dashboard;
        }
        const auto root = MigrationDirectory();
        if (root.empty()) return dashboard;
        const auto config = ReadConfig(root);
        dashboard.oneDriveReady = AuthReady(config, "cloudnav-onedrive", true);
        dashboard.googleReady = AuthReady(config, "cloudnav-gdrive", false);
        const auto account = AccountId(config);
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const auto task = Schedule(dashboard);
        if (SUCCEEDED(initialized)) CoUninitialize();
        auto report = ScheduledReport(root);
        report.account = account;
        auto history = UpdateLog(root, report);
        if (task.completed && std::none_of(history.begin(), history.end(), [&](const Run& item) {
                return item.scheduled && item.completed >= task.completed;
            })) {
            auto missing = task;
            missing.account = account;
            activity::Remember(history, missing);
        }
        for (const auto& run : history) if (run.account == account) dashboard.entries.push_back(Describe(run));
    } catch (...) {} // An unavailable activity log must not prevent access to the settings.
    return dashboard;
}

void RecordActivity(bool scheduled, SyncMode mode, int exitCode, const SyncAnalysis& analysis,
                    const std::vector<SyncRow>& plan) noexcept {
    try {
        const auto root = MigrationDirectory();
        if (root.empty()) return;
        FILETIME now = {};
        GetSystemTimeAsFileTime(&now);
        Run run;
        run.completed = Ticks(now);
        if (scheduled) {
            const Run report = ScheduledReport(root);
            if (report.result == exitCode && run.completed - report.completed < 5ULL * 10000000)
                run.completed = report.completed;
        }
        run.scheduled = scheduled;
        run.copy = !scheduled && mode != SyncMode::Bidirectional;
        run.result = exitCode;
        run.account = analysis.binding.empty() ? AccountId(ReadConfig(root)) : analysis.binding;
        if (exitCode == 0 && analysis.complete) {
            run.measured = true;
            run.files = std::count_if(plan.begin(), plan.end(), [](const SyncRow& row) { return SyncChangesFiles(row.action); });
            run.bytes = SyncPlannedBytes(analysis, plan);
        }
        UpdateLog(root, run);
    } catch (...) {} // Activity is informational and never changes the engine's result.
}
} // namespace cloudnav
