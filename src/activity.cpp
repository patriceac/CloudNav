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
#include "sync_view.h"

#pragma comment(lib, "taskschd.lib")
#pragma comment(lib, "oleaut32.lib")

namespace cloudnav {
namespace activity {
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Run, completed, files, bytes, result, scheduled, copy, measured,
    account, cause, engineCode, verifySeconds, plannedRemovals, removeOneDrive, removeGoogle, oneDriveFiles,
    googleDriveFiles, maxDeletePercent)
}
namespace {
using activity::Run;
using activity::Cause;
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

std::uint64_t ExecutionLimit(ITaskDefinition* definition) {
    ComPtr<ITaskSettings> settings;
    BSTR interval = nullptr;
    if (FAILED(definition->get_Settings(&settings)) || FAILED(settings->get_ExecutionTimeLimit(&interval)) || !interval) return 0;
    const std::wstring text(interval);
    SysFreeString(interval);
    if (text.compare(0, 2, L"PT") != 0) return 0;
    std::uint64_t seconds = 0;
    for (const wchar_t* p = text.c_str() + 2; *p;) {
        wchar_t* unit = nullptr;
        const auto count = wcstoul(p, &unit, 10);
        if (unit == p || count > 31536000 || (*unit != L'H' && *unit != L'M' && *unit != L'S')) return 0;
        seconds += static_cast<std::uint64_t>(count) * (*unit == L'H' ? 3600 : *unit == L'M' ? 60 : 1);
        p = unit + 1;
    }
    return seconds * 10000000ULL;
}

std::wstring Frequency(IRegisteredTask* task, std::uint64_t& limit) {
    ComPtr<ITaskDefinition> definition;
    ComPtr<ITriggerCollection> triggers;
    LONG count = 0;
    if (FAILED(task->get_Definition(&definition))) return L"Scheduled";
    limit = ExecutionLimit(definition.Get());
    if (SUCCEEDED(definition->get_Triggers(&triggers)) &&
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
Run Schedule(DashboardActivity& dashboard, std::uint64_t& limit) {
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
        dashboard.frequency = Frequency(task.Get(), limit);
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

SyncJson ReadReport(const Path& path, std::uint64_t& written) {
    // Read the time and body from one file handle, even while the next run
    // atomically replaces the report. Inventory counts are not transfer totals.
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    FILETIME stamp = {};
    char text[8192] = {};
    DWORD length = 0;
    const bool read = GetFileTime(file, nullptr, nullptr, &stamp) && ReadFile(file, text, sizeof(text), &length, nullptr);
    CloseHandle(file);
    if (!read) return {};
    written = Ticks(stamp);
    return SyncJson::parse(text, text + length, nullptr, false);
}

// A PID may have been reused. Match the executable and its creation time before
// showing another process's progress. The current window owns its manual UI.
bool LiveWorker(DWORD pid, std::uint64_t started) {
    if (!pid || pid == GetCurrentProcessId()) return false;
    const HANDLE worker = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!worker) return false;
    FILETIME created{}, exited{}, kernel{}, user{};
    wchar_t image[32768] = {};
    DWORD size = ARRAYSIZE(image);
    const bool live = GetProcessTimes(worker, &created, &exited, &kernel, &user) && Ticks(created) == started &&
        QueryFullProcessImageNameW(worker, 0, image, &size) && WaitForSingleObject(worker, 0) == WAIT_TIMEOUT;
    CloseHandle(worker);
    const auto name = wcsrchr(image, L'\\');
    return live && name && _wcsicmp(name + 1, L"CloudNav.exe") == 0;
}

void ReadProgress(const Path& root, DashboardActivity& a, std::uint64_t limit) {
    std::uint64_t written = 0;
    const auto data = ReadReport(root / L"scheduled-sync-progress.json", written);
    if (!data.is_object()) return;
    try {
        const auto created = data.at("started").get<std::uint64_t>();
        if (!LiveWorker(data.at("pid").get<DWORD>(), created)) return;
        const auto began = data.value("began", 0ULL);
        const auto started = (std::max)(began, created);
        const auto updated = data.at("updated").get<std::uint64_t>();
        const auto manual = data.value("manual", false);
        const auto mode = data.value("mode", 2);
        const auto stage = data.at("stage").get<int>();
        const auto done = data.value("done", 0ULL), total = data.value("total", 0ULL);
        const auto percent = data.value("percent", -1);
        const auto eta = data.value("eta", -1.0);
        FILETIME time{};
        GetSystemTimeAsFileTime(&time);
        const auto now = Ticks(time);
        if (updated < started || updated > now || stage < 0 || stage > 3 ||
            mode < 0 || mode > 2 || percent < -1 || percent > 100) return;
        const bool stale = now - updated > 15ULL * 10000000;
        if (manual && stale) return; // A GUI can outlive its sync.
        a.started = started; a.updated = updated; a.manual = manual; a.mode = mode;
        a.stage = stage; a.done = done; a.total = total; a.percent = percent;
        a.step = data.value("step", "");
        a.pending = data.value("pending", 0ULL);
        a.reused = data.value("reused", 0ULL);
        a.idleSeconds = data.value("idleSeconds", 0u);
        if (!stale && stage == 3 && total) {
            const auto retry = data.value("retryReason", "");
            a.retryReason.assign(retry.begin(), retry.end());
            const auto delay = data.value("retrySeconds", 0u);
            const auto elapsed = static_cast<unsigned>((now - updated) / 10000000);
            a.retrySeconds = delay > elapsed ? delay - elapsed : 0;
        }
        a.oneDriveRead = data.value("oneDriveRead", 0ULL);
        a.googleRead = data.value("googleRead", 0ULL);
        a.batchEta = (stage==2 && data.value("batchEta", false)) || (stage==3 && total);
        a.verifyingSeconds = data.value("verifyingSeconds", 0u);
        a.stale = stale;
        a.eta = stale || !a.retryReason.empty() || a.idleSeconds >= 15 || eta < 0 || eta > 31536000 ? -1 : eta;
        if (!manual && a.running && limit) a.deadline = created + limit;
        a.running = true;
    } catch (const SyncJson::exception&) {} // A malformed snapshot must not hide activity.
}

Run ScheduledReport(const Path& root) {
    Run run;
    const auto report = ReadReport(root / L"scheduled-sync-result.json", run.completed);
    if (!run.completed) return {};
    run.scheduled = true;
    run.result = 5; // No trustworthy transfer result.
    if (!report.is_object()) return run;
    if ((report.contains("activityEligible") && report["activityEligible"] != true) ||
        (report.contains("preview") && report["preview"] == true) ||
        (report.contains("publishedHistory") && report["publishedHistory"] == true)) return {};
    if (report.contains("exitCode") && report["exitCode"].is_number_integer() && report.contains("success")) {
        const auto code = report["exitCode"].get<long long>();
        run.result = code == 0 && report["success"] == true ? 0 : code == 2 || code == 3 ? static_cast<int>(code) : 1;
        if (run.result && report.contains("message") && report["message"].is_string())
            activity::Diagnose(run, report["message"].get_ref<const std::string&>());
        const auto count = [&](const char* key) -> std::uint64_t {
            const auto n = report.find(key);
            return n != report.end() && n->is_number_unsigned() ? n->get<std::uint64_t>() : 0;
        };
        run.setDeferred(count("deferredOneDrive"), count("deferredGoogle"));
        if (run.reviewDeletions()) {
            if (run.result != 0) {
                run.plannedRemovals = count("plannedRemovals");
                run.removeOneDrive = count("removeOneDrive");
                run.removeGoogle = count("removeGoogle");
            }
            run.oneDriveFiles = count("oneDriveFiles");
            run.googleDriveFiles = count("googleDriveFiles");
            if (report.contains("maxDeletePercent") && report["maxDeletePercent"].is_number_unsigned() &&
                count("maxDeletePercent") <= 100) run.maxDeletePercent = static_cast<unsigned>(count("maxDeletePercent"));
        }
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

void DescribeDeletions(const Run& run, ActivityEntry& entry) {
    using sync_view::Files;
    const auto od = run.removeOneDrive, gd = run.removeGoogle;
    const bool pending = run.cause == Cause::DeletionPending;
    const auto percent = [](std::uint64_t count, std::uint64_t total) {
        wchar_t value[24]{};
        swprintf_s(value, L"%.1f%%", 100.0 * count / total);
        return std::wstring(value);
    };
    entry.remedy = Remedy::ReviewDeletions;
    entry.status = run.result == 0 ? L"Deletions pending review" : L"Last sync stopped for review";
    entry.files = L"Needs review";
    entry.reason = pending ? L"Some deletions still need your approval." : L"The planned removals exceed the safety limit.";
    entry.details = L"No files were changed.";
    if (!pending && run.maxDeletePercent <= 100)
        entry.details = L"The automatic limit is " + std::to_wstring(run.maxDeletePercent) + L"%. No files were changed.";
    if (od && gd) {
        entry.summary = L"CloudNav would remove " + Files(od) + L" from OneDrive and " + Files(gd) + L" from Google Drive.";
        if (od <= run.oneDriveFiles && gd <= run.googleDriveFiles)
            entry.reason = L"These deletions affect " + percent(od, run.oneDriveFiles) + L" of OneDrive files and " +
                percent(gd, run.googleDriveFiles) + L" of Google Drive files.";
    } else if (od || gd) {
        const auto count = od ? od : gd;
        const auto total = od ? run.oneDriveFiles : run.googleDriveFiles;
        entry.summary = Files(count) + (od ? L" would be removed from OneDrive." : L" would be removed from Google Drive.");
        if (count <= total) entry.reason = percent(count, total) + (od ?
            L" of OneDrive files are missing from Google Drive." : L" of Google Drive files are missing from OneDrive.");
    } else {
        // 2.0.2 recorded a total without identifying which side would lose files.
        entry.summary = run.plannedRemovals ? Files(run.plannedRemovals) + L" would be removed." :
            L"Review the proposed deletions before syncing.";
    }
    if (pending) entry.details = run.result == 0 ?
        L"Other files continue syncing. These deletions need your approval." :
        L"Unchecked files were awaiting review. No files were changed.";
}

ActivityEntry Describe(const Run& run, activity::FileCounts counts = {}) {
    ActivityEntry entry;
    entry.completed = run.completed;
    entry.account = run.account;
    entry.counts = counts;
    entry.success = run.result == 0 && !run.reviewDeletions();
    entry.title = run.scheduled ? L"Scheduled sync" : run.copy ? L"Manual copy" : L"Manual sync";
    const FILETIME time = {static_cast<DWORD>(run.completed), static_cast<DWORD>(run.completed >> 32)};
    SYSTEMTIME utc = {}, local = {};
    if (FileTimeToSystemTime(&time, &utc) && SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) {
        entry.time = Clock(local);
        if (!entry.success && !run.reviewDeletions()) entry.time += (local.wSecond < 10 ? L":0" : L":") + std::to_wstring(local.wSecond);
        entry.when = When(local, L"Today at ");
    }
    entry.size = counts[0] ? sync_view::Size(run.bytes) : L"—";
    if (run.reviewDeletions()) {
        DescribeDeletions(run, entry);
        return entry;
    }
    if (!entry.success) {
        entry.remedy = Remedy::Analyze;
        entry.technical = L"CloudNav exit code " + std::to_wstring(run.result);
        if (run.engineCode >= 0) entry.technical += L"  ·  rclone exit code " + std::to_wstring(run.engineCode);
    }
    if (run.cause == Cause::MovePending) {
        entry.status = L"Some moves need review";
        entry.files = L"Moves pending";
        entry.reason = L"CloudNav could not safely finish every move.";
        entry.details = L"Check the pending files in this run’s activity, then analyze again.";
        return entry;
    }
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
        entry.reason = L"Another CloudNav operation was already running.";
        entry.details = L"Retry when the other operation finishes.";
        if (run.scheduled) entry.remedy = Remedy::Retry;
        break;
    case 3:
        entry.status = L"Sync needs review"; entry.files = L"Needs review";
        entry.reason = run.cause == Cause::Marker ? L"The access marker is missing from an account." :
            run.cause == Cause::Ambiguous ? L"Some file paths are ambiguous." :
            run.cause == Cause::History ? L"CloudNav could not verify the shared sync history." :
            L"A safety check stopped this sync.";
        entry.details = run.cause == Cause::Marker ? L"Check the selected accounts and restore the missing marker." :
            L"Analyze again and review the plan before syncing.";
        break;
    case 4:
        entry.status = run.copy ? L"Copy cancelled" : L"Sync cancelled"; entry.files = L"Cancelled";
        entry.reason = L"The operation was cancelled before it finished.";
        entry.details = L"Analyze again to review remaining changes.";
        entry.technical = L"CloudNav received a cancellation request.";
        break;
    case 5:
        entry.status = L"Sync result unavailable"; entry.files = L"Unknown";
        entry.reason = L"No valid result was found for this scheduled run.";
        entry.details = L"Analyze again to check for remaining changes.";
        entry.technical = L"The scheduled sync report is missing or unreadable.";
        break;
    default:
        entry.status = run.copy ? L"Last copy failed" : L"Last sync failed"; entry.files = L"Failed";
        entry.reason = L"CloudNav could not finish this operation.";
        entry.details = L"Analyze again to check what still needs syncing.";
        if (run.cause == Cause::Interrupted || run.cause == Cause::ArchiveInterrupted) {
            entry.status = run.copy ? L"Copy interrupted" : L"Sync interrupted"; entry.files = L"Interrupted";
            entry.reason = run.cause == Cause::ArchiveInterrupted ? L"The archive check was interrupted." :
                L"The sync engine was interrupted.";
            if (run.scheduled) {
                entry.details = L"Retry the sync to check for remaining changes.";
                entry.remedy = Remedy::Retry;
            }
        } else if (run.cause == Cause::Google || run.cause == Cause::OneDrive) {
            const std::wstring name = run.cause == Cause::Google ? L"Google Drive" : L"OneDrive";
            entry.status = name + L" needs attention";
            entry.reason = name + L" authorization expired.";
            entry.details = L"Reconnect your account, then retry the sync.";
            entry.remedy = run.cause == Cause::Google ? Remedy::Google : Remedy::OneDrive;
        } else if (run.cause == Cause::Network || run.cause == Cause::Quota) {
            const bool quota = run.cause == Cause::Quota;
            entry.reason = quota ? L"The provider temporarily limited sync requests." : L"The cloud connection timed out.";
            entry.details = quota ? L"Wait a few minutes, then retry." : L"Check your internet connection, then retry.";
            if (run.scheduled) entry.remedy = Remedy::Retry;
        }
    }
    return entry;
}
} // namespace

DashboardActivity ReadActivity(bool demoMode, int fixture) noexcept {
    DashboardActivity dashboard;
    try {
        if (demoMode) {
            dashboard.oneDriveReady = dashboard.googleReady = true;
            dashboard.nextRun = L"Next sync at 15:00";
            dashboard.frequency = L"Every hour";
            if (fixture) {
                const auto time=[](WORD h,WORD m,WORD s) {
                    SYSTEMTIME local{2026,12,0,21,h,m,s}, utc{};
                    FILETIME ft{};
                    TzSpecificLocalTimeToSystemTime(nullptr,&local,&utc);
                    SystemTimeToFileTime(&utc,&ft);
                    return Ticks(ft);
                };
                dashboard.nextRun=L"Next sync at 17:00";
                Run last;
                last.scheduled=true;
                dashboard.running=fixture==1;
                if (dashboard.running) {
                    dashboard.started=time(16,1,55);
                    dashboard.updated=time(16,10,0);
                    dashboard.stage=1; dashboard.eta=840;
                    dashboard.done=328; dashboard.total=820; dashboard.percent=40;
                    last.completed=time(16,1,29);
                    activity::Diagnose(last,"Archive check: rclone reported an error (code 4294967295).");
                } else if (fixture==4) {
                    dashboard.nextRun=L"Next sync at 18:00";
                    last.completed=time(17,0,0);
                    last.result=0; last.setDeferred(40787,0);
                    last.oneDriveFiles=49079; last.maxDeletePercent=10;
                } else {
                    last.completed=time(15,58,24);
                    activity::Diagnose(last,"Google Drive: invalid_grant");
                }
                dashboard.entries={Describe(last)};
                return dashboard;
            }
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
        std::uint64_t limit = 0;
        const auto task = Schedule(dashboard, limit);
        if (SUCCEEDED(initialized)) CoUninitialize();
        ReadProgress(root, dashboard, limit);
        auto report = ScheduledReport(root);
        report.account = account;
        auto history = UpdateLog(root, report);
        if (dashboard.running) activity::EstimateFinish(dashboard,history,account);
        if (task.completed && std::none_of(history.begin(), history.end(), [&](const Run& item) {
                return item.scheduled && item.completed >= task.completed;
            })) {
            auto missing = task;
            missing.account = account;
            activity::Remember(history, missing);
        }
        auto counts = activity::ReadRunCounts(account);
        for (const auto& run : history) if (run.account == account)
            dashboard.entries.push_back(Describe(run, counts[run.completed]));
    } catch (...) {} // An unavailable activity log must not prevent access to the settings.
    return dashboard;
}

void RecordActivity(bool scheduled, SyncMode mode, int exitCode, const SyncAnalysis& analysis,
                    const std::vector<SyncRow>& plan, const std::string& message, unsigned verifySeconds,
                    unsigned maxDeletePercent, const std::vector<activity::FileDetail>& details) noexcept {
    try {
        const auto root = MigrationDirectory();
        if (root.empty()) return;
        FILETIME now = {};
        GetSystemTimeAsFileTime(&now);
        Run run;
        run.completed = Ticks(now);
        if (scheduled) {
            const Run report = ScheduledReport(root);
            if (report.result == exitCode && run.completed - report.completed < 5ULL * 10000000) run = report;
        } else if (exitCode) activity::Diagnose(run, message);
        run.scheduled = scheduled;
        run.copy = !scheduled && mode != SyncMode::Bidirectional;
        run.result = exitCode;
        run.account = analysis.binding.empty() ? AccountId(ReadConfig(root)) : analysis.binding;
        run.setDeferred(analysis.deferredOneDrive, analysis.deferredGoogle);
        if (run.reviewDeletions() && (!scheduled || !exitCode)) {
            if (!scheduled) run.maxDeletePercent = maxDeletePercent;
            run.oneDriveFiles = analysis.oneDrive.size();
            run.googleDriveFiles = analysis.google.size();
            if (exitCode) for (const auto& row : plan) {
                run.removeOneDrive += row.action == SyncAction::DeleteOneDrive;
                run.removeGoogle += row.action == SyncAction::DeleteGoogle;
            }
            run.plannedRemovals = run.removeOneDrive + run.removeGoogle;
        }
        if (exitCode == 0 && analysis.complete) {
            run.measured = true;
            run.verifySeconds = verifySeconds;
            run.files = std::count_if(plan.begin(), plan.end(), [](const SyncRow& row) { return SyncChangesFiles(row.action); });
            run.bytes = SyncPlannedBytes(analysis, plan);
        }
        if (activity::SaveFiles(run.account, run.completed, details) && !details.empty()) {
            using activity::FileKind;
            run.measured = true;
            run.files = details.size();
            run.bytes = 0;
            for (const auto& file : details)
                if (file.kind == FileKind::Copied || file.kind == FileKind::Updated || file.kind == FileKind::Conflict)
                    run.bytes += file.bytes;
        }
        UpdateLog(root, run);
    } catch (...) {} // Activity is informational and never changes the engine's result.
}
} // namespace cloudnav
