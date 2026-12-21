#pragma once

#include "sync_logic.h"
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace cloudnav {

inline constexpr size_t kArchiveFolderMinFiles = 16;
struct ArchiveFolder { std::string path; size_t files = 0; };

// Propose only whole subtrees of reviewed, unchanged survivors. The caller
// must still compare the unfiltered remote directory just before moving it.
inline std::vector<ArchiveFolder> ArchiveFolders(const SyncAnalysis& a, const std::vector<SyncRow>& rows,
                                               SyncAction action) {
    if (!IsArchiveDeletion(action) || !a.complete || !a.hasBaseline || !a.hasSharedBaseline ||
        a.recovery || a.recoveryExpired || !a.pendingMoves.empty() || !a.recoveryCopies.empty() || !a.archiveGenerations.empty() ||
        !a.error.empty()) return {};
    const bool od = action == SyncAction::DeleteOneDrive;
    const auto& source = od ? a.oneDrive : a.google;
    const auto& before = od ? a.previousOneDrive : a.previousGoogle;
    const auto& peer = od ? a.previousGoogle : a.previousOneDrive;
    if (std::count_if(rows.begin(), rows.end(), [&](const auto& r) { return r.action == action; }) <
        static_cast<std::ptrdiff_t>(kArchiveFolderMinFiles)) return {};

    // Include unplanned and ignored paths as vetoes even if absent from rows.
    std::unordered_map<std::string_view, bool> files;
    files.reserve(rows.size());
    for (const auto& row : rows) {
        const auto result = files.emplace(row.path, row.action == action && !row.editDeleteConflict);
        if (!result.second) result.first->second = false;
    }
    for (const auto& file : source) files.try_emplace(file.first, false);
    for (const auto& file : od ? a.google : a.oneDrive) files[file.first] = false;
    for (const auto& file : a.ignoredGooglePaths) files[file.first] = false;

    struct Node {
        ArchiveFolder folder;
        Node* parent = nullptr;
        bool mixed = false, skip = false;
    };
    std::map<std::wstring, Node> tree;
    std::unordered_set<std::wstring> leaves;
    for (const auto& file : files) {
        const std::string path(file.first);
        const auto key = SyncPathKey(path);
        if (key.empty() || !SafeSyncPath(path)) return {};
        bool eligible = leaves.insert(key).second && file.second;
        Node* parent = nullptr;
        for (size_t s = path.find('/'), k = key.find(L'/'); s != std::string::npos;
             s = path.find('/', s + 1), k = key.find(L'/', k + 1)) {
            const auto prefix = key.substr(0, k);
            auto& node = tree[prefix];
            if (node.folder.path.empty()) {
                node.folder.path = path.substr(0, s);
                node.parent = parent;
                node.skip = prefix == L".cloudnav-history" || prefix == L"personal vault" || prefix == L"personal vault.lnk" ||
                    prefix == L".849c9593-d756-4e56-8d6e-42412f2a707b" ||
                    prefix == L".onedrive-gdrive-sync-access" || prefix.back() == L'.' || prefix.back() == L' ' ||
                    prefix.find_first_of(L":*?\t") != std::wstring::npos;
            } else if (node.folder.path != path.substr(0, s)) node.skip = true;
            parent = &node;
        }
        if (!parent) continue;
        if (eligible) {
            const auto current = source.find(path), old = before.find(path), other = peer.find(path);
            eligible = current != source.end() && old != before.end() && other != peer.end() &&
                current->second.id.find('\t') == std::string::npos && other->second.id.find('\t') == std::string::npos &&
                current->second.id == old->second.id &&
                current->second == old->second && SyncEquivalent(old->second, other->second);
        }
        if (eligible) ++parent->folder.files;
        else parent->mixed = true;
    }
    // Prefixes precede their children in the map. A mixed parent can still
    // have clean subfolders. An ambiguous spelling or a file alias cannot.
    for (auto it = tree.rbegin(); it != tree.rend(); ++it) {
        auto& node = it->second;
        if (leaves.count(it->first)) node.skip = true;
        if (node.parent) {
            node.parent->folder.files += node.folder.files;
            node.parent->mixed |= node.mixed || node.skip;
        }
    }
    std::vector<ArchiveFolder> result;
    for (auto& item : tree) {
        auto& node = item.second;
        if (node.parent && node.parent->skip) node.skip = true;
        if (!node.skip && !node.mixed && node.folder.files >= kArchiveFolderMinFiles) {
            result.push_back(std::move(node.folder));
            node.skip = true;
        }
    }
    return result;
}

} // namespace cloudnav
