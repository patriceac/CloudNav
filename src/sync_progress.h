#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include "../third_party/nlohmann/json.hpp"

namespace cloudnav {

inline std::wstring RetryCountdown(unsigned seconds) {
    return seconds ? L"Retry in " + std::to_wstring(seconds) + L" s" : L"Retrying…";
}

// Measure the current archive or move phase independently.
// Measure completed candidates, never the number of remote requests.
struct ItemProgress {
    std::uint64_t done = 0, total = 0;
    std::array<double, 256> times{};
    std::size_t count = 0;
    double last = 0;
    std::string retryReason;
    double retryAt = 0;

    // A provider notice is diagnostic only. It never completes a file.
    void Retry(const nlohmann::json& row, double now) {
        if (!row.contains("msg") || row["msg"] != "MoveRetry" || !row.contains("provider") ||
            !row.contains("status") || !row.contains("retrySeconds") || !row["retrySeconds"].is_number_integer()) return;
        const auto delay = row["retrySeconds"].get<std::int64_t>();
        if (delay < 0 || delay > 86400 || (row["provider"] != "OneDrive" && row["provider"] != "Google Drive")) return;
        if (!row["status"].is_number_integer() || now + static_cast<double>(delay) < retryAt) return;
        const auto status = row["status"].get<int>();
        const auto reason = status == 429 || (status == 403 && row["provider"] == "Google Drive") ? " rate limit" :
            status == 503 ? " unavailable" : " retry";
        retryReason = row["provider"].get<std::string>() + reason;
        retryAt = now + static_cast<double>(delay);
        count = 0;
    }

    unsigned RetrySeconds(double now) const {
        return retryAt > now ? static_cast<unsigned>(std::ceil(retryAt - now)) : 0;
    }

    void Complete(double now) {
        ++done;
        // An in-flight worker can still finish during a provider cooldown.
        if (now < retryAt) { last = now; return; }
        retryReason.clear();
        retryAt = 0;
        if (now - last >= 15) count = 0;
        times[count++ % times.size()] = last = now;
    }

    double Eta(double now) const {
        if (done >= total || count < 5 || now - last >= 15) return -1;
        const auto samples = (std::min)(count, times.size());
        const auto span = last - times[(count - samples) % times.size()];
        return span >= 10 ? span * static_cast<double>(total - done) / static_cast<double>(samples - 1) : -1;
    }
};

} // namespace cloudnav
