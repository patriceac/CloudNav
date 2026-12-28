#pragma once

#include "activity_store.h"
#include "sync_progress.h"
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string>
#include <vector>

namespace cloudnav {

enum class SyncMode;
struct SyncAnalysis;
struct SyncRow;
enum class Remedy { None, Analyze, Retry, OneDrive, Google, ReviewDeletions };

struct ActivityEntry {
    bool success = false;
    std::wstring title, status, time, when, files, size, details;
    std::wstring reason, technical;
    Remedy remedy = Remedy::None;
    std::wstring summary;
    std::string account;
    std::uint64_t completed = 0;
    activity::FileCounts counts{};
};

struct DashboardActivity {
    bool oneDriveReady = false, googleReady = false, running = false;
    std::wstring nextRun = L"Schedule unavailable", frequency = L"—";
    std::vector<ActivityEntry> entries;
    std::uint64_t started = 0, updated = 0, done = 0, total = 0, deadline = 0;
    int stage = -1, percent = -1, mode = 2;
    double eta = -1;
    bool stale = false, manual = false, batchEta = false;
    unsigned verifyingSeconds = 0, idleSeconds = 0, retrySeconds = 0;
    std::wstring retryReason;
    std::string step;
    std::uint64_t pending = 0, reused = 0, oneDriveRead = 0, googleRead = 0;
};

DashboardActivity ReadActivity(bool demoMode, int fixture=0) noexcept;
void RecordActivity(bool scheduled, SyncMode mode, int exitCode, const SyncAnalysis& analysis,
                    const std::vector<SyncRow>& plan, const std::string& message, unsigned verifySeconds,
                    unsigned maxDeletePercent, const std::vector<activity::FileDetail>& details) noexcept;

namespace activity {
enum class Cause { Unknown, Interrupted, ArchiveInterrupted, Google, OneDrive, Network, Quota, Marker, RemovalLimit, Ambiguous, History, DeletionPending, MovePending };
// A local summary only. The sync engine's account-bound recovery journal is separate.
struct Run {
    std::uint64_t completed = 0, files = 0, bytes = 0;
    int result = 1;
    bool scheduled = false, copy = false, measured = false;
    std::string account;
    Cause cause = Cause::Unknown;
    std::int64_t engineCode = -1;
    unsigned verifySeconds = 0;
    std::uint64_t plannedRemovals = 0, removeOneDrive = 0, removeGoogle = 0, oneDriveFiles = 0, googleDriveFiles = 0;
    unsigned maxDeletePercent = 101; // Older reports did not record the configured limit.

    void setDeferred(std::uint64_t oneDrive, std::uint64_t google) {
        if (result != 0 || (!oneDrive && !google)) return;
        cause = Cause::DeletionPending;
        removeOneDrive = oneDrive;
        removeGoogle = google;
        plannedRemovals = oneDrive + google;
    }

    bool reviewDeletions() const {
        return (result == 3 && cause == Cause::RemovalLimit) ||
            ((result == 0 || result == 3) && cause == Cause::DeletionPending);
    }
};

// A two-way transfer still needs a fresh inventory and a history commit.
// Include their duration only when we have comparable runs for this pair.
inline void EstimateFinish(DashboardActivity& a, const std::vector<Run>& history, const std::string& account) {
    if (a.stale || a.batchEta || (a.stage==3 && a.total) || a.mode!=2 || (a.stage!=2 && a.stage!=3) || account.empty()) return;
    unsigned samples=0, seconds=0;
    for (const auto& r:history) if (r.account==account && r.result==0 && !r.copy && r.verifySeconds && r.verifySeconds<86400) {
        seconds+=r.verifySeconds;
        if (++samples==3) break;
    }
    if (samples<2) return;
    const double verification=static_cast<double>(seconds)/samples;
    if (a.stage==2 && a.eta>0) a.eta+=verification;
    if (a.stage==3 && verification>a.verifyingSeconds) a.eta=verification-a.verifyingSeconds;
}

// Never persist the report text, which can include local paths or account data.
inline void Diagnose(Run& run, const std::string& message) {
    const auto has = [&](const char* text) { return message.find(text) != std::string::npos; };
    const auto offset = message.find("(code ");
    if (offset != std::string::npos) {
        std::uint32_t code = 0;
        const auto end = message.data() + message.size();
        const auto parsed = std::from_chars(message.data() + offset + 6, end, code);
        if (parsed.ec == std::errc{} && parsed.ptr < end && *parsed.ptr == ')') run.engineCode = code;
    }
    if (has("move(s) pending")) run.cause = Cause::MovePending;
    else if (run.engineCode == 4294967295) run.cause = has("Archive check: ") ? Cause::ArchiveInterrupted : Cause::Interrupted;
    else if (has("invalid_grant") || has("authorization expired") || has("authorization has expired")) {
        const bool google = has("Google Drive") || has("cloudnav-gdrive");
        const bool oneDrive = has("OneDrive") || has("cloudnav-onedrive");
        if (google != oneDrive) run.cause = google ? Cause::Google : Cause::OneDrive;
    } else if (has("access marker is missing")) run.cause = Cause::Marker;
    else if (has("Deletion review pending")) run.cause = Cause::DeletionPending;
    else if (has("Removal limit exceeded")) run.cause = Cause::RemovalLimit;
    else if (has("Ambiguous paths")) run.cause = Cause::Ambiguous;
    else if (has("Sync history needs review")) run.cause = Cause::History;
    else if (has("rateLimitExceeded") || has("RATE_LIMIT_EXCEEDED") || has("quota exceeded")) run.cause = Cause::Quota;
    else if (has("timed out") || has("timeout") || has("network is unreachable")) run.cause = Cause::Network;
}

inline bool Remember(std::vector<Run>& history, const Run& run) {
    constexpr size_t limit = 64;
    if (!run.completed) return false;
    auto place = std::lower_bound(history.begin(), history.end(), run.completed,
        [](const Run& item, std::uint64_t timestamp) { return item.completed > timestamp; });
    // The scheduled result file and the worker both describe the same completion.
    // Allow a late worker to fill in totals, but never downgrade a reported error.
    if (place != history.end() && place->completed == run.completed && place->scheduled == run.scheduled) {
        // A pre-upgrade history row can lack counts still present in the last report.
        if (run.reviewDeletions() && place->result == run.result && place->account == run.account &&
            (place->cause == Cause::Unknown || place->cause == run.cause) &&
            ((!place->plannedRemovals && run.plannedRemovals) ||
             (!(place->removeOneDrive || place->removeGoogle) && (run.removeOneDrive || run.removeGoogle)))) {
            *place = run;
            return true;
        }
        if (place->result == run.result && run.result != 0 && place->account == run.account &&
            place->cause == Cause::Unknown && (run.cause != Cause::Unknown || (place->engineCode < 0 && run.engineCode >= 0))) {
            place->cause = run.cause;
            place->engineCode = run.engineCode;
            return true;
        }
        if (run.measured && !place->measured && place->account == run.account && place->result == run.result) {
            *place = run;
            return true;
        }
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
