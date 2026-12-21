#pragma once

#include "sync_logic.h"
#include <array>

namespace cloudnav::sync_view {

// Each planned path belongs to one group, including an edited file restored
// after deletion. Completing a move does not archive the old path.
enum class Group { Blocked, Conflicts, Deletions, Moves, Google, OneDrive, Ignored,
                   Changes, All, OnlyOneDrive, OnlyGoogle, Different, Identical };

inline Group Classify(const SyncRow& row) {
    switch (row.action) {
    case SyncAction::Blocked: return Group::Blocked;
    case SyncAction::Ignored: return Group::Ignored;
    case SyncAction::KeepBoth: return Group::Conflicts;
    case SyncAction::DeleteGoogle: case SyncAction::DeleteOneDrive: return Group::Deletions;
    case SyncAction::MoveGoogle: case SyncAction::MoveOneDrive: return Group::Moves;
    case SyncAction::ToGoogle: return row.editDeleteConflict ? Group::Conflicts : Group::Google;
    case SyncAction::ToOneDrive: return row.editDeleteConflict ? Group::Conflicts : Group::OneDrive;
    default: return Group::All;
    }
}

inline const wchar_t* Label(Group group) {
    constexpr const wchar_t* labels[] = {L"Blocked", L"Conflicts", L"Deletions", L"Moves",
        L"To Google Drive", L"To OneDrive", L"Ignored", L"Planned changes", L"All files",
        L"OneDrive only", L"Google Drive only", L"Different", L"Identical"};
    return labels[static_cast<size_t>(group)];
}

inline bool Matches(Group group, const SyncRow& row) {
    switch (group) {
    case Group::Changes: return SyncChangesFiles(row.action);
    case Group::All: return true;
    case Group::OnlyOneDrive: return row.category == '+';
    case Group::OnlyGoogle: return row.category == '-';
    case Group::Different: return row.category == '*';
    case Group::Identical: return row.category == '=';
    default: return Classify(row) == group;
    }
}

inline std::wstring Number(size_t value) {
    auto label = std::to_wstring(value);
    for (size_t end = label.size(); end > 3; end -= 3) label.insert(end - 3, 1, L',');
    return label;
}

inline std::wstring Files(size_t count) {
    return Number(count) + (count == 1 ? L" file" : L" files");
}

inline std::wstring Size(std::uint64_t bytes) {
    auto label = FormatBytes(bytes);
    const auto decimal = label.find(L".0 ");
    if (decimal != std::wstring::npos) label.erase(decimal, 2);
    return label;
}

struct Summary {
    std::array<size_t, static_cast<size_t>(Group::Changes)> counts{};
    std::vector<Group> groups;
    std::vector<size_t> first;
    size_t changes = 0;
    bool restores = false;
    std::wstring size;

    size_t count(Group group) const { return counts.at(static_cast<size_t>(group)); }
    bool large() const { return changes > 4 || count(Group::Blocked) || count(Group::Ignored); }

    Summary() = default;
    Summary(const SyncAnalysis& analysis, const std::vector<SyncRow>& rows) {
        for (size_t i = 0; i < rows.size(); ++i) {
            const auto group = Classify(rows[i]);
            if (group == Group::All) continue;
            ++counts[static_cast<size_t>(group)];
            restores |= group == Group::Conflicts && rows[i].editDeleteConflict;
            if (SyncChangesFiles(rows[i].action) && ++changes <= 4) first.push_back(i);
        }
        for (size_t i = 0; i < counts.size(); ++i) if (counts[i]) groups.push_back(static_cast<Group>(i));
        size = Size(SyncPlannedBytes(analysis, rows));
    }
};

inline std::wstring Wide(const std::string& path) {
    const int size = static_cast<int>(path.size());
    std::wstring result(path.size(), 0);
    if (size) result.resize(MultiByteToWideChar(CP_UTF8, 0, path.data(), size, result.data(), size));
    return result;
}

enum class Filter { All, Copy, Update, Remove, Conflict, Move, Keep, Ignored, Blocked };
inline Filter Operation(const SyncRow& row) {
    switch (Classify(row)) {
    case Group::Google: case Group::OneDrive: return row.category == '*' ? Filter::Update : Filter::Copy;
    case Group::Moves: return Filter::Move;
    case Group::Deletions: return Filter::Remove;
    case Group::Conflicts: return Filter::Conflict;
    case Group::Ignored: return Filter::Ignored;
    case Group::Blocked: return Filter::Blocked;
    default: return Filter::Keep;
    }
}

// The tree owns only indices into the immutable plan. Changing a filter or
// expanding a row never changes the approved set of operations.
struct Browser {
    struct Branch {
        std::map<std::string, size_t> children;
        std::vector<size_t> files;
        size_t count = 0;
        std::string name;
        bool expanded = false;
    };
    struct Item { size_t index; int depth; bool folder; };
    Group group = Group::Changes;
    Filter filter = Filter::All;
    bool grouped = true;
    std::wstring query;
    std::vector<Branch> branches;
    std::vector<Item> visible;
    int top = 0;

    bool tree() const { return grouped && query.empty(); }
    size_t count() const { return branches.empty() ? 0 : branches.front().count; }

    void rebuild(const std::vector<SyncRow>& rows) {
        top = 0;
        branches.clear();
        branches.emplace_back();
        auto needle = query;
        std::replace(needle.begin(), needle.end(), L'\\', L'/');
        for (size_t i = 0; i < rows.size(); ++i) {
            const auto& row = rows[i];
            if (!Matches(group, row) || (filter != Filter::All && Operation(row) != filter)) continue;
            if (!needle.empty() && FindNLSStringEx(LOCALE_NAME_INVARIANT, FIND_FROMSTART | NORM_IGNORECASE,
                Wide(row.path).c_str(), -1, needle.c_str(), -1, nullptr, nullptr, nullptr, 0) < 0) continue;
            size_t node = 0;
            ++branches[node].count;
            if (tree()) {
                for (size_t start = 0; ; ) {
                    const auto end = row.path.find('/', start);
                    if (end == std::string::npos) break;
                    auto name = row.path.substr(start, end - start);
                    auto& children = branches[node].children;
                    const auto child = children.try_emplace(name, branches.size());
                    node = child.first->second;
                    if (child.second) {
                        branches.emplace_back();
                        branches.back().name = std::move(name);
                    }
                    ++branches[node].count;
                    start = end + 1;
                }
            }
            branches[node].files.push_back(i);
        }
        visible.clear();
        flatten(0, 0);
    }

    void flatten(size_t index, int depth) {
        const auto& node = branches[index];
        for (const auto& pair : node.children) {
            visible.push_back({pair.second, depth, true});
            if (branches[pair.second].expanded) flatten(pair.second, depth + 1);
        }
        for (size_t file : node.files) visible.push_back({file, depth, false});
    }

    void toggle(size_t index) {
        auto& branch = branches.at(index);
        branch.expanded = !branch.expanded;
        visible.clear();
        flatten(0, 0);
    }
};

} // namespace cloudnav::sync_view
