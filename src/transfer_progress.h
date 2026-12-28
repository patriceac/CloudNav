#pragma once

#include "migration_logic.h"
#include "sync_logic.h"
#include "activity_store.h"
#include "../third_party/nlohmann/json.hpp"
#include <deque>
#include <array>
#include <map>
#include <set>
#include <stdexcept>

namespace cloudnav {

// Count logical work by batch and path. The engine's byte counters include retries.
class TransferProgress {
public:
    using Json = nlohmann::json;
    struct File {
        std::string path;
        std::uint64_t bytes = 0;
        bool complete = false;
        bool confirmed = false;
        const char* failure = nullptr;
        std::uint64_t reportedBytes = UINT64_MAX;
    };
    struct Display {
        int percent = 0;
        std::wstring text, details;
        double eta = -1;
        bool batchEta = false;
    };

    size_t AddBatch(const std::vector<File>& files, bool move = false, const wchar_t* label = nullptr) {
        Batch batch;
        batch.move = move;
        batch.label = label ? label : move ? L"Moving files" : L"Copying files";
        batch.remaining = files.size();
        for (const auto& file : files) {
            if (!batch.files.emplace(file.path, file).second) throw std::runtime_error("Duplicate progress path");
            if (file.bytes > (std::numeric_limits<std::uint64_t>::max)() - totalBytes_)
                throw std::runtime_error("Transfer plan is too large");
            totalBytes_ += file.bytes;
            batch.bytes += file.bytes;
            if (!file.bytes) ++zeroFiles_;
            ++totalFiles_;
        }
        batches_.push_back(std::move(batch));
        return batches_.size() - 1;
    }

    void BeginBatch(size_t batch, double now) {
        current_ = batch;
        active_.clear();
        failed_.clear();
        engineErrors_ = false;
        googleQuota_ = false;
        lastAdvance_ = now;
        lastLogical_ = static_cast<double>(completedBytes_);
        // A new provider or a different operation needs its own measured rate.
        samples_.clear();
        Sample(now);
    }

    void ConfirmMove(size_t batch, const std::string& path, double now) {
        current_ = batch;
        Complete(path, now, false);
    }

    size_t CompleteFolder(const std::string& path, double now) {
        if (current_ >= batches_.size() || !batches_[current_].move || !SafeSyncPath(path)) return 0;
        const auto& files = batches_[current_].files;
        const auto prefix = path + "/";
        const auto before = completedFiles_;
        for (auto it = files.lower_bound(prefix); it != files.end() && it->first.compare(0, prefix.size(), prefix) == 0; ++it)
            Complete(it->first, now, false);
        // One directory move says nothing about the speed of individual moves.
        if (completedFiles_ != before) { samples_.clear(); Sample(now); }
        return completedFiles_ - before;
    }

    void Log(const std::string& line, double now) {
        const auto json = Json::parse(line, nullptr, false);
        if (!json.is_object() || current_ >= batches_.size()) return;
        auto& batch = batches_[current_];
        const auto string = [&](const char* key) {
            const auto it = json.find(key);
            return it != json.end() && it->is_string() ? it->get<std::string>() : std::string();
        };
        const auto message = string("msg"), path = string("object"), level = string("level");
        if (level == "error" || level == "critical") {
            engineErrors_ = true;
            const auto file = batch.files.find(path);
            if (file != batch.files.end() && !file->second.complete) {
                // Don't retain raw provider errors (which may contain private URLs or tokens).
                const auto has = [&](const char* s) { return message.find(s) != std::string::npos; };
                file->second.failure = has("timeout") || has("timed out") || has("deadline exceeded") ? "Timeout" :
                    has("locked") || has("Locked") || has("sharing violation") ? "File locked" :
                    has("accessDenied") || has("Access denied") || has("permission denied") || has("forbidden") ? "Access denied" :
                    has("quota") || has("rateLimitExceeded") || has("RATE_LIMIT_EXCEEDED") ? "Quota limit" :
                    has("not found") ? "File not found" : "Transfer error";
                failed_.insert(path);
                active_.erase(path);
            }
            googleQuota_ |= message.find("RATE_LIMIT_EXCEEDED") != std::string::npos || message.find("rateLimitExceeded") != std::string::npos ||
                (message.find("googleapi") != std::string::npos && message.find("429") != std::string::npos);
            samples_.clear();
        }
        // INFO is emitted by the pinned engine only after copy verification.
        // A backup-dir move must never complete the copy that caused it.
        const bool copied = message.rfind("Copied (", 0) == 0 || message.rfind("Multi-thread Copied (", 0) == 0;
        const bool moved = message.rfind("Moved (", 0) == 0 || message == "Deleted";
        if (level == "info" && (batch.move ? moved : copied)) {
            const auto size = json.find("size");
            if (size != json.end() && size->is_number_unsigned()) {
                const auto file = batch.files.find(path);
                if (file != batch.files.end()) file->second.reportedBytes = size->get<std::uint64_t>();
            }
            Complete(path, now, false);
            Sample(now);
        }

        const auto stats = json.find("stats");
        if (stats == json.end() || !stats->is_object()) return;
        const auto counter = [](const Json& object, const char* key) -> std::uint64_t {
            const auto value = object.find(key);
            return value != object.end() && value->is_number_unsigned() ? value->get<std::uint64_t>() : 0;
        };
        engineErrors_ = counter(*stats, "errors") > 0;
        if (!engineErrors_ && failed_.empty()) googleQuota_ = false;
        active_.clear();
        const auto transferring = stats->find("transferring");
        if (transferring != stats->end() && transferring->is_array()) for (const auto& item : *transferring) {
            if (!item.is_object() || !item.contains("name") || !item["name"].is_string()) continue;
            const auto name = item["name"].get<std::string>();
            const auto file = batch.files.find(name);
            if (file != batch.files.end() && !file->second.complete)
                active_[name] = (std::min)(counter(item, "bytes"), file->second.bytes);
        }
        Sample(now);
    }

    void EndBatch(bool success, double now) {
        // --update can legitimately skip a planned file that changed meanwhile.
        // Resolve such work only on exit code 0; do not call it a copied file.
        if (success) {
            for (const auto& file : batches_.at(current_).files) Complete(file.first, now, !batches_.at(current_).move, false);
            failed_.clear();
            engineErrors_ = false;
        } else samples_.clear();
        active_.clear();
        Sample(now);
    }

    Display Format(double now) {
        Sample(now);
        Display display;
        auto currentBytes = completedBytes_;
        for (const auto& active : active_) currentBytes += active.second;
        display.percent = MigrationPercent(currentBytes, totalBytes_, completedFiles_, totalFiles_);
        if (totalBytes_ && zeroFiles_) {
            // A server-side move advances one operation even though it sends no bytes.
            const auto operations = completedZero_ + (totalFiles_ - zeroFiles_) * (static_cast<double>(currentBytes) / totalBytes_);
            display.percent = static_cast<int>(100 * operations / totalFiles_ + 0.5);
        }
        display.percent = (std::min)(99, display.percent);
        display.text = std::to_wstring(completedFiles_) + L" of " + std::to_wstring(totalFiles_) +
            (totalFiles_ == 1 ? L" file processed" : L" files processed");
        if (totalBytes_) display.text += L" · " + FormatBytes(currentBytes) + L" of " + FormatBytes(totalBytes_);
        if (skippedFiles_) display.text += L" (" + std::to_wstring(skippedFiles_) + L" skipped)";
        const bool retrying = engineErrors_ || !failed_.empty();
        const bool stalled = now - lastAdvance_ >= 15;
        if (retrying) display.details = googleQuota_ ? L"Retrying after a Google Drive quota limit…" : L"Retrying failed transfers…";
        else if (current_ >= batches_.size() || !batches_[current_].remaining) display.details = L"Finishing — waiting for confirmation.";
        else if (stalled) display.details = L"Waiting for transfer progress — ETA unavailable.";
        else {
            const auto& batch = batches_[current_];
            display.batchEta = batch.remaining < totalFiles_ - completedFiles_;
            display.eta = Estimate(batch, currentBytes - completedBytes_, now);
            display.details = batch.label + L" · ";
            if (display.eta < 0) display.details += L"Estimating time left…";
            else if (display.eta < 60) display.details += L"Under 1 min left for this step";
            else {
                const auto minutes = static_cast<unsigned>(std::round(display.eta / 60));
                display.details += L"About ";
                if (minutes >= 60) display.details += std::to_wstring(minutes / 60) + L" h ";
                if (minutes % 60) display.details += std::to_wstring(minutes % 60) + L" min ";
                display.details += L"left for this step";
            }
        }
        return display;
    }

    std::uint64_t TotalBytes() const { return totalBytes_; }
    std::uint64_t CompletedBytes() const { return completedBytes_; }
    size_t TotalFiles() const { return totalFiles_; }
    size_t CompletedFiles() const { return completedFiles_; }
    size_t CopiedFiles() const { return completedFiles_ - skippedFiles_; }
    size_t SkippedFiles() const { return skippedFiles_; }
    const File& Result(size_t batch, const std::string& path) const { return batches_.at(batch).files.at(path); }

private:
    struct Batch {
        std::map<std::string, File> files;
        std::wstring label;
        size_t remaining = 0;
        std::uint64_t bytes = 0;
        bool move = false;
    };
    struct SamplePoint { double time, bytes; size_t files; };
    std::vector<Batch> batches_;
    size_t current_ = (std::numeric_limits<size_t>::max)();
    size_t totalFiles_ = 0, completedFiles_ = 0, skippedFiles_ = 0;
    size_t zeroFiles_ = 0, completedZero_ = 0;
    std::uint64_t totalBytes_ = 0, completedBytes_ = 0;
    std::map<std::string, std::uint64_t> active_;
    std::set<std::string> failed_;
    std::deque<SamplePoint> samples_;
    double lastAdvance_ = 0, lastLogical_ = 0, lastEstimate_ = -1, estimateTime_ = 0;
    bool engineErrors_ = false, googleQuota_ = false;

    void Complete(const std::string& path, double now, bool skipped, bool confirmed = true) {
        auto& files = batches_.at(current_).files;
        const auto found = files.find(path);
        if (found == files.end() || found->second.complete) return;
        found->second.complete = true;
        found->second.confirmed = confirmed;
        found->second.failure = nullptr; // A successful retry supersedes earlier failures.
        completedBytes_ += found->second.bytes;
        if (!found->second.bytes) ++completedZero_;
        --batches_[current_].remaining;
        batches_[current_].bytes -= found->second.bytes;
        ++completedFiles_;
        skippedFiles_ += skipped;
        failed_.erase(path);
        active_.erase(path);
        if (skipped || now - lastAdvance_ >= 15) samples_.clear();
        lastAdvance_ = now;
    }

    void Sample(double now) {
        double logical = static_cast<double>(completedBytes_);
        for (const auto& active : active_) logical += static_cast<double>(active.second);
        if (logical < lastLogical_ || now - lastAdvance_ >= 15 || engineErrors_ || !failed_.empty()) samples_.clear();
        if (logical > lastLogical_) lastAdvance_ = now;
        lastLogical_ = logical;
        if (samples_.empty()) lastEstimate_ = -1;
        if (samples_.empty() || now - samples_.back().time >= 1) samples_.push_back({now, logical, completedFiles_});
        while (samples_.size() > 1 && now - samples_.front().time > 90) samples_.pop_front();
    }

    double Estimate(const Batch& batch, std::uint64_t activeBytes, double now) {
        if (samples_.size() < 2 || now - lastAdvance_ >= 5) return -1;
        const auto& start = samples_.front();
        const auto& end = samples_.back();
        const double span = end.time - start.time;
        if (span < 30) return -1;
        const auto files = end.files - start.files;
        const double bytes = end.bytes - start.bytes;
        const auto left = batch.bytes - activeBytes;
        double eta = -1;
        if (!left && files >= 4) eta = span * batch.remaining / files;
        else if (bytes > 0 && left) {
            const double byBytes = span * left / bytes;
            if (files < 4) {
                // A few large files can progress for minutes without finishing one.
                if (activeBytes && batch.remaining <= (std::max)(size_t{4}, active_.size())) eta = byBytes;
            } else {
                const double byFiles = span * batch.remaining / files;
                // Fit each interval's share of elapsed time to its shares of files
                // and bytes. Variation in file size reveals the per-file overhead.
                double signal = 0, spread = 0;
                const auto* prev = &start;
                for (const auto& point : samples_) {
                    if (point.time - prev->time < 5) continue;
                    const double b = (point.bytes - prev->bytes) / bytes;
                    const double diff = static_cast<double>(point.files - prev->files) / files - b;
                    signal += diff * ((point.time - prev->time) / span - b);
                    spread += diff * diff;
                    prev = &point;
                }
                // Don't extrapolate tiny-file speeds to an unobserved large-file workload.
                if (spread < 0.005 && (byBytes > 4 * byFiles || byFiles > 4 * byBytes)) return -1;
                const double weight = spread < 0.005 ? 0.5 : std::clamp(signal / spread, 0.0, 1.0);
                eta = byFiles * weight + byBytes * (1 - weight);
            }
        }
        if (!std::isfinite(eta) || eta <= 0 || eta > 7 * 86400) return -1;
        // Smooth changes in the predicted finish time, independent of UI refresh rate.
        const double elapsed = now - estimateTime_;
        if (lastEstimate_ > elapsed) eta += (lastEstimate_ - elapsed - eta) * std::exp(-elapsed / 8);
        estimateTime_ = now;
        return lastEstimate_ = eta;
    }
};

struct TransferBatches {
    std::map<SyncAction, size_t> actions;
    std::array<size_t, 3> conflicts{};
    std::map<std::string, std::string> pendingMoves;

    std::vector<activity::FileDetail> Details(const TransferProgress& progress,
        const SyncAnalysis& analysis, const std::vector<SyncRow>& rows) const noexcept {
        using activity::FileKind;
        try {
            std::vector<activity::FileDetail> details;
            details.reserve(progress.CompletedFiles() + pendingMoves.size());
            for (const auto& pending : pendingMoves)
                details.push_back({pending.first, FileKind::Failed, "Move pending · " + pending.second, 0});
            if (!progress.TotalFiles()) return details;
            for (const auto& row : rows) {
                if (!SyncChangesFiles(row.action) || pendingMoves.count(row.path)) continue;
                const auto& path = row.path;
                if (row.action == SyncAction::KeepBoth) {
                    // Report one logical conflict, even though its resolution takes three batches.
                    const auto& copy = progress.Result(conflicts[0], path);
                    const auto& rename = progress.Result(conflicts[1], path);
                    const auto& replace = progress.Result(conflicts[2], path);
                    const auto failure = replace.failure ? replace.failure : rename.failure ? rename.failure : copy.failure;
                    if (failure) details.push_back({path, FileKind::Failed, std::string("Failed · ") + failure, row.bytes});
                    else if (replace.confirmed && rename.complete && copy.confirmed)
                        details.push_back({path, FileKind::Conflict, "Kept both versions", row.bytes});
                    else if (copy.confirmed)
                        details.push_back({path, FileKind::Conflict, rename.complete ? "Preserved Google version on both" :
                            "Preserved Google version on OneDrive", copy.bytes});
                    continue;
                }
                const auto& file = progress.Result(actions.at(row.action), path);
                if (!file.complete && !file.failure) continue; // Never started or interrupted without a receipt.
                const bool google = row.action == SyncAction::ToGoogle || row.action == SyncAction::DeleteGoogle ||
                    row.action == SyncAction::MoveGoogle;
                const auto provider = google ? "Google Drive" : "OneDrive";
                const auto& inventory = google ? analysis.google : analysis.oneDrive;
                const bool copy = row.action == SyncAction::ToGoogle || row.action == SyncAction::ToOneDrive;
                // Server-side operations use zero progress bytes but still have a real file size.
                const auto bytes = file.reportedBytes != UINT64_MAX ? file.reportedBytes :
                    copy ? file.bytes : inventory.at(path).size;
                if (file.failure) details.push_back({path, FileKind::Failed, std::string("Failed · ") + file.failure, bytes});
                else if (!file.confirmed) details.push_back({path, FileKind::Skipped, std::string("Skipped on ") + provider, bytes});
                else if (IsArchiveDeletion(row.action))
                    details.push_back({path, FileKind::Archived, std::string("Archived on ") + provider, bytes});
                else if (!copy) details.push_back({path, FileKind::Moved, std::string("Moved on ") + provider, bytes});
                else if (row.category == '*') details.push_back({path, FileKind::Updated, std::string("Updated on ") + provider, bytes});
                else details.push_back({path, FileKind::Copied, std::string("Copied to ") + provider, bytes});
            }
            return details;
        } catch (...) { return {}; } // History must never change the result of a sync.
    }
};

inline TransferBatches PrepareTransferProgress(const SyncAnalysis& analysis, const std::vector<SyncRow>& rows, TransferProgress& progress) {
    progress = {};
    TransferBatches batches;
    std::vector<TransferProgress::File> googleConflicts, oneDriveConflicts;
    for (const auto& row : rows) if (row.action == SyncAction::KeepBoth) {
        googleConflicts.push_back({row.path, analysis.google.at(row.path).size});
        oneDriveConflicts.push_back({row.path, analysis.oneDrive.at(row.path).size});
    }
    if (!googleConflicts.empty()) {
        batches.conflicts[0] = progress.AddBatch(googleConflicts, false, L"Copying to OneDrive");
        batches.conflicts[1] = progress.AddBatch(googleConflicts, true, L"Renaming copies on Google Drive");
        batches.conflicts[2] = progress.AddBatch(oneDriveConflicts, false, L"Copying to Google Drive");
    }
    for (const auto action : {SyncAction::ToGoogle, SyncAction::ToOneDrive, SyncAction::DeleteGoogle, SyncAction::DeleteOneDrive,
        SyncAction::MoveGoogle, SyncAction::MoveOneDrive}) {
        std::vector<TransferProgress::File> files;
        const bool move = action == SyncAction::DeleteGoogle || action == SyncAction::DeleteOneDrive ||
            action == SyncAction::MoveGoogle || action == SyncAction::MoveOneDrive;
        for (const auto& row : rows) if (row.action == action) files.push_back({row.path, row.bytes});
        if (files.empty()) continue;
        const auto label = action == SyncAction::ToGoogle ? L"Copying to Google Drive" :
            action == SyncAction::ToOneDrive ? L"Copying to OneDrive" :
            action == SyncAction::DeleteGoogle ? L"Archiving on Google Drive" :
            action == SyncAction::DeleteOneDrive ? L"Archiving on OneDrive" :
            action == SyncAction::MoveGoogle ? L"Finishing moves on Google Drive" : L"Finishing moves on OneDrive";
        batches.actions[action] = progress.AddBatch(files, move, label);
    }
    return batches;
}

inline TransferBatches PrepareTransferProgress(const SyncAnalysis& analysis, SyncMode mode, TransferProgress& progress) {
    return PrepareTransferProgress(analysis, analysis.Plan(mode), progress);
}

} // namespace cloudnav
