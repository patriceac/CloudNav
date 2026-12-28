#pragma once
#include "sync_logic.h"
#include <bcrypt.h>
#include <ctime>
#pragma comment(lib, "bcrypt.lib")

namespace cloudnav {
inline std::string SyncDigest(const std::string& value) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    unsigned char digest[32] = {};
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        throw std::runtime_error("Sync history checksum unavailable");
    const auto status = BCryptHash(algorithm, nullptr, 0,
        reinterpret_cast<PUCHAR>(const_cast<char*>(value.data())), static_cast<ULONG>(value.size()), digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0) throw std::runtime_error("Sync history checksum failed");
    std::string result;
    for (auto byte : digest) { result += "0123456789abcdef"[byte >> 4]; result += "0123456789abcdef"[byte & 15]; }
    return result;
}

inline std::uint64_t SyncClockSeconds() { return static_cast<std::uint64_t>(std::time(nullptr)); }
inline bool SyncRecoveryExpired(std::uint64_t since, std::uint64_t now = SyncClockSeconds()) {
    return since != 0 && now >= since && now - since >= 30 * 60;
}

// Archive evidence must be a unique, literal path in the requested generation.
// Refuse aliases, shortcuts and malformed or partial inventories before planning removals.
struct ArchiveIndex {
    std::map<std::wstring, std::pair<std::string,bool>> entries;

    explicit ArchiveIndex(const std::string& listing) {
        const auto rows = SyncJson::parse(listing);
        if (!rows.is_array()) throw std::runtime_error("Invalid archive inventory");
        for (const auto& row : rows) {
            const auto path = row.at("Path").get<std::string>();
            const auto key = SyncPathKey(path);
            if (!SafeSyncPath(path) || key.empty() || row.value("ID", std::string()).find('\t') != std::string::npos ||
                row.value("MimeType", std::string()) == "application/vnd.google-apps.shortcut.dangling" ||
                !entries.emplace(key, std::make_pair(path, row.at("IsDir").get<bool>())).second)
                throw std::runtime_error("Ambiguous recovery archive");
        }
    }

    bool Contains(const std::string& path, bool directory) const {
        const auto it = entries.find(SyncPathKey(path));
        if (it == entries.end()) return false;
        if (it->second.first != path || it->second.second != directory)
            throw std::runtime_error("Unexpected archive path or type");
        return true;
    }
};

inline SyncJson SaveSyncMoves(const std::vector<SyncMove>& moves) {
    auto result = SyncJson::array();
    for (const auto& move : moves) result.push_back({{"from", move.from}, {"to", move.to}, {"onGoogle", move.onGoogle},
        {"original", SaveSyncInventory({{move.from, move.original}}).front()},
        {"replacement", SaveSyncInventory({{move.to, move.replacement}}).front()}});
    return result;
}

inline std::vector<SyncMove> ReadSyncMoves(const SyncJson& rows) {
    if (!rows.is_array()) throw std::runtime_error("Invalid move journal");
    std::vector<SyncMove> moves;
    std::set<std::wstring> paths;
    for (const auto& row : rows) {
        SyncMove move{row.at("from").get<std::string>(), row.at("to").get<std::string>(), row.at("onGoogle").get<bool>()};
        if (!SafeSyncPath(move.from) || !SafeSyncPath(move.to) || SyncPathKey(move.from) == SyncPathKey(move.to) ||
            !paths.emplace(SyncPathKey(move.from)).second || !paths.emplace(SyncPathKey(move.to)).second)
            throw std::runtime_error("Invalid move journal path");
        move.original = ReadSyncFileRow(row.at("original"), move.from);
        move.replacement = ReadSyncFileRow(row.at("replacement"), move.to);
        moves.push_back(std::move(move));
    }
    return moves;
}

inline std::string SharedSyncState(const SyncJson& baseline, const std::string& generation, bool pending,
    std::uint64_t pendingSince = SyncClockSeconds(), const std::vector<SyncMove>& moves = {}, const std::string& movePhase = "copy",
    const std::vector<std::string>& archives = {}) {
    SyncJson data = {{"baseline", baseline}, {"generation", generation}, {"pending", pending}};
    if (pending) data["pendingSince"] = pendingSince;
    if (pending && !archives.empty()) data["archives"] = archives;
    if (pending && !moves.empty()) { data["moves"] = SaveSyncMoves(moves); data["movePhase"] = movePhase; }
    return SyncJson{{"version", data.contains("moves") ? 2 : 1}, {"data", data}, {"sha256", SyncDigest(data.dump())}}.dump();
}

inline SyncJson ReadSharedSyncData(const std::string& text, const std::string& binding) {
    if (text.empty()) return {};
    const auto document = SyncJson::parse(text);
    const auto& data = document.at("data");
    const bool pending = data.at("pending").get<bool>();
    SyncAnalysis baseline;
    if ((document.at("version") != 1 && document.at("version") != 2) ||
        document.at("sha256") != SyncDigest(data.dump()) || data.at("generation").get<std::string>().empty() ||
        !LoadSyncBaseline(data.at("baseline").dump(), binding, baseline)) throw std::runtime_error("Invalid sync history");
    if (document.at("version") == 2) {
        const auto phase = data.at("movePhase").get<std::string>();
        if (!pending || ReadSyncMoves(data.at("moves")).empty() ||
            (phase != "copy" && phase != "remove")) throw std::runtime_error("Invalid move journal");
    } else if (data.contains("moves")) throw std::runtime_error("Invalid move journal version");
    for (const auto& archive : data.value("archives", pending ? std::vector<std::string>{data.at("generation").get<std::string>()} : std::vector<std::string>{}))
        if (!SafeSyncPath(archive) || archive.find('/') != std::string::npos) throw std::runtime_error("Invalid recovery archive path");
    return data;
}

inline bool SameSyncBaseline(const SyncJson& a, const SyncJson& b, const std::string& binding) {
    SyncAnalysis left, right;
    return LoadSyncBaseline(a.dump(), binding, left) && LoadSyncBaseline(b.dump(), binding, right) &&
        SaveSyncInventory(left.previousOneDrive) == SaveSyncInventory(right.previousOneDrive) &&
        SaveSyncInventory(left.previousGoogle) == SaveSyncInventory(right.previousGoogle);
}

// Matching history authorizes archived removals of unchanged survivors once an
// interrupted run expires. Recorded moves are reverified before direct deletion.
inline bool LoadSharedSyncState(const std::string& oneDrive, const std::string& google,
    const std::string& binding, SyncAnalysis& analysis, std::uint64_t now = SyncClockSeconds(), std::uint64_t localPendingSince = 0) {
    analysis.hasBaseline = false;
    analysis.hasSharedBaseline = false;
    analysis.recovery = true;
    analysis.recoveryExpired = false;
    analysis.deletionReviewPending = false;
    analysis.pendingDeletionPaths.clear();
    analysis.pendingMoves.clear();
    analysis.removePhase = analysis.mirroredRemove = false;
    analysis.archiveGenerations.clear();
    analysis.recoveryCopies.clear();
    analysis.moveGeneration.clear();
    try {
        auto data = ReadSharedSyncData(oneDrive, binding);
        auto other = oneDrive == google ? SyncJson{} : ReadSharedSyncData(google, binding);
        const auto held = [](const SyncJson& item) {
            return !item.empty() && item.at("baseline").value("deletionReviewPending", false);
        };
        const bool reviewPending = held(data) || held(other);
        analysis.deletionReviewPending = reviewPending;
        if (oneDrive != google) {
            // A crash can interrupt either mirrored journal upload or final
            // commit. Replay the same intent and verify the files again.
            if (!data.contains("moves")) {
                if (other.contains("moves")) std::swap(data, other);
                else if (data.empty() || other.empty() ||
                    (!data.at("pending").get<bool>() && !other.at("pending").get<bool>()) ||
                    (!SameSyncBaseline(data.at("baseline"), other.at("baseline"), binding) &&
                     !(reviewPending && data.at("generation") == other.at("generation") &&
                       data.at("pending") != other.at("pending")))) return false;
                else if (!data.at("pending").get<bool>()) std::swap(data, other);
            }
            const auto& peer = other;
            if (!peer.is_null() && !peer.empty()) {
                if (peer.contains("moves")) {
                    if (peer.at("generation") != data.at("generation") || peer.at("moves") != data.at("moves") ||
                        !SameSyncBaseline(peer.at("baseline"), data.at("baseline"), binding)) return false;
                } else if (peer.at("generation") != data.at("generation") &&
                    !SameSyncBaseline(peer.at("baseline"), data.at("baseline"), binding)) return false;
            }
        }
        if (data.empty()) return false;
        const bool pending = data.at("pending").get<bool>();
        if (!LoadSyncBaseline(data.at("baseline").dump(), binding, analysis)) return false;
        // A crash between the two mirrored writes must not lose a hold.
        analysis.deletionReviewPending = reviewPending;
        if (oneDrive != google) analysis.pendingDeletionPaths.clear();
        if (pending) {
            // Keep recovery explicit; expiry permits comparison with this validated baseline.
            analysis.hasBaseline = false;
            auto since = (std::max)(data.value("pendingSince", std::uint64_t{0}), localPendingSince);
            if (!other.empty() && other.at("pending").get<bool>()) since = (std::max)(since, other.value("pendingSince", std::uint64_t{0}));
            analysis.recoveryExpired = SyncRecoveryExpired(since, now);
            if (data.contains("moves")) {
                analysis.pendingMoves = ReadSyncMoves(data.at("moves"));
                analysis.removePhase = data.at("movePhase") == "remove" || (other.contains("movePhase") && other.at("movePhase") == "remove");
                analysis.mirroredRemove = analysis.removePhase && oneDrive == google;
                analysis.moveGeneration = data.at("generation").get<std::string>();
            }
            for (const auto* journal : {&data, &other}) if (!journal->empty() && journal->at("pending").get<bool>()) {
                for (const auto& archive : journal->value("archives", std::vector<std::string>{journal->at("generation").get<std::string>()}))
                    if (std::find(analysis.archiveGenerations.begin(), analysis.archiveGenerations.end(), archive) == analysis.archiveGenerations.end())
                        analysis.archiveGenerations.push_back(archive);
            }
            return false;
        }
        analysis.hasSharedBaseline = true;
        analysis.recovery = false;
        return true;
    } catch (...) { return false; }
}

// A caller that can omit removals receives the exact paths to leave pending.
// Incomplete history and ambiguous items always stop the entire operation.
inline std::string UnattendedSyncBlocker(const SyncAnalysis& analysis, const std::vector<SyncRow>& rows,
    unsigned maxDeletePercent, std::set<std::string>* deferred = nullptr) {
    if (!analysis.complete) return "Account analysis did not finish.";
    if ((!analysis.hasBaseline || analysis.recovery) && !analysis.recoveryExpired && analysis.pendingMoves.empty()) return "Sync history needs review. Run a two-way sync in CloudNav first.";
    size_t od = 0, gd = 0;
    for (const auto& row : rows) {
        if (row.action == SyncAction::Blocked)
            return "Ambiguous paths prevent synchronization. No files were changed.";
        if ((row.action == SyncAction::MoveGoogle || row.action == SyncAction::MoveOneDrive) &&
            analysis.pendingMoves.empty() && analysis.NeedsDeletionReview(row.path))
            return "Deletion review pending.";
        od += row.action == SyncAction::DeleteOneDrive;
        gd += row.action == SyncAction::DeleteGoogle;
    }
    if (std::any_of(rows.begin(), rows.end(), [](const auto& r) { return r.action == SyncAction::PendingMove; }) &&
        std::none_of(rows.begin(), rows.end(), [](const auto& r) { return SyncChangesFiles(r.action); }))
        return "Pending moves need review.";
    const bool overLimit = od * 100.0 > analysis.oneDrive.size() * static_cast<double>(maxDeletePercent) ||
        gd * 100.0 > analysis.google.size() * static_cast<double>(maxDeletePercent);
    for (const auto& row : rows) {
        if (!IsArchiveDeletion(row.action) || (!overLimit && !analysis.NeedsDeletionReview(row.path))) continue;
        if (!deferred) return overLimit ? "Removal limit exceeded. Review the plan in CloudNav." : "Deletion review pending.";
        deferred->insert(row.path);
    }
    return {};
}

inline bool SyncAccessMarkerPresent(const SyncAnalysis& analysis, const std::string& marker) {
    return analysis.oneDrive.count(marker) && analysis.google.count(marker);
}
} // namespace cloudnav
