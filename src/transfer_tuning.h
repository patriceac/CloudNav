#pragma once

#include "sync_logic.h"
#include <cctype>

namespace cloudnav {

// rclone fixes its worker pools at launch. Its provider pacers handle retries
// within a batch. Carry explicit throttling across the next process boundary.
struct TransferTuning {
    unsigned transfers = 0, checkers = 0;
    double googleUntil = 0, oneDriveUntil = 0;

    void Observe(const std::string& line, double now) {
        if (line.find("\"error\"") == line.npos && line.find("\"critical\"") == line.npos) return;
        const auto log = SyncJson::parse(line, nullptr, false);
        if (!log.contains("level") || (log["level"] != "error" && log["level"] != "critical") ||
            !log.contains("msg") || !log["msg"].is_string()) return;
        auto message = log["msg"].get<std::string>();
        for (char& ch : message) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        const auto has = [&](const char* text) { return message.find(text) != message.npos; };
        if (has("ratelimitexceeded") || has("rate_limit_exceeded") || (has("googleapi") && has("429")))
            googleUntil = now + 120;
        else if (has("activitylimitreached") || has("throttledrequest") || has("resourcethrottled"))
            oneDriveUntil = now + 120;
        else if (has("too many requests") || has("http 429") || has("retry-after"))
            googleUntil = oneDriveUntil = now + 120;
    }

    void Apply(std::vector<std::wstring>& args, const SyncAnalysis& analysis, const std::vector<SyncRow>& rows,
               SyncAction action, double now, size_t phase = 0) {
        const bool googleOnly = action == SyncAction::DeleteGoogle || action == SyncAction::MoveGoogle ||
            (action == SyncAction::KeepBoth && phase == 1);
        const bool oneDriveOnly = action == SyncAction::DeleteOneDrive || action == SyncAction::MoveOneDrive;
        size_t count = 0, smallFiles = 0, largeFiles = 0;
        for (const auto& row : rows) if (row.action == action) {
            ++count;
            auto bytes = googleOnly ? 0ULL : row.bytes;
            // OneDrive archives can stream the file even though planned
            // removal traffic is zero. Conflicts copy in both directions.
            if (action == SyncAction::DeleteOneDrive || (action == SyncAction::KeepBoth && phase != 1)) {
                const auto& source = action == SyncAction::KeepBoth && phase == 0 ? analysis.google : analysis.oneDrive;
                const auto file = source.find(row.path);
                if (file == source.end()) continue;
                bytes = file->second.size;
            }
            smallFiles += bytes <= (1ULL << 20);
            largeFiles += bytes >= (64ULL << 20);
        }
        if (!count) { transfers = checkers = 0; return; }
        // Keep the 4/8 default for mixed traffic. More independent small
        // requests can overlap, while large streams consume upload buffers.
        unsigned workers = 4;
        if ((!oneDriveOnly && now < googleUntil) || (!googleOnly && now < oneDriveUntil)) workers = 2;
        else if (largeFiles >= count - count/2) workers = 3;
        else if (count >= 16 && smallFiles >= count - count/4)
            workers = count < 128 ? 6 : oneDriveOnly ? 12 : 8;
        transfers = static_cast<unsigned>((std::min<size_t>)(count, workers));
        checkers = static_cast<unsigned>((std::min<size_t>)(count, (std::min)(workers*2, oneDriveOnly ? 16u : 12u)));
        args.insert(args.end(), {L"--transfers", std::to_wstring(transfers), L"--checkers", std::to_wstring(checkers)});
    }
};

} // namespace cloudnav
