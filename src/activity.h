#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace cloudnav {

enum class SyncMode;
struct SyncAnalysis;
struct SyncRow;

struct ActivityEntry {
    bool success = false;
    std::wstring title, status, time, when, files, size, details;
};

struct DashboardActivity {
    bool oneDriveReady = false, googleReady = false, running = false;
    std::wstring nextRun = L"Schedule unavailable", frequency = L"—";
    std::vector<ActivityEntry> entries;
};

DashboardActivity ReadActivity(bool demoMode) noexcept;
void RecordActivity(bool scheduled, SyncMode mode, int exitCode, const SyncAnalysis& analysis,
                    const std::vector<SyncRow>& plan) noexcept;

namespace activity {
// A local summary only. The sync engine's account-bound recovery journal is separate.
struct Run {
    std::uint64_t completed = 0, files = 0, bytes = 0;
    int result = 1;
    bool scheduled = false, copy = false, measured = false;
    std::string account;
};

inline bool Remember(std::vector<Run>& history, const Run& run) {
    constexpr size_t limit = 64;
    if (!run.completed) return false;
    auto place = std::lower_bound(history.begin(), history.end(), run.completed,
        [](const Run& item, std::uint64_t timestamp) { return item.completed > timestamp; });
    // The scheduled result file and the worker both describe the same completion.
    // Allow a late worker to fill in totals, but never downgrade a reported error.
    if (place != history.end() && place->completed == run.completed && place->scheduled == run.scheduled) {
        if (place->result != 0 || (run.result == 0 && (place->measured || !run.measured))) return false;
        *place = run;
    } else {
        if (place == history.end() && history.size() >= limit) return false;
        history.insert(place, run);
        if (history.size() > limit) history.resize(limit);
    }
    return true;
}
} // namespace activity
} // namespace cloudnav
