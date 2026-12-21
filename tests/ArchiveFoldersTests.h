#pragma once
#include "../src/archive_folders.h"
#include <cassert>

inline void TestArchiveFolders() {
    using namespace cloudnav;
    for (bool od : {true, false}) {
        SyncAnalysis a;
        a.complete = a.hasBaseline = a.hasSharedBaseline = true;
        auto& source = od ? a.oneDrive : a.google;
        auto& peer = od ? a.google : a.oneDrive;
        const auto action = od ? SyncAction::DeleteOneDrive : SyncAction::DeleteGoogle;
        const SyncFile file{1, "2026-09-09T10:00:00Z"};
        for (const auto* folder : {"Trips/April/", "Trips/Été/"})
            for (size_t i = 0; i < kArchiveFolderMinFiles; ++i) source[folder + std::to_string(i)] = file;
        a.previousOneDrive = a.previousGoogle = source;
        auto rows = a.Plan(SyncMode::Bidirectional);
        const auto only = [&](const std::string& path, size_t count) {
            const auto result = ArchiveFolders(a, rows, action);
            return result.size() == 1 && result.front().path == path && result.front().files == count;
        };
        assert(only("Trips", 2 * kArchiveFolderMinFiles));
        for (const auto veto : {SyncAction::None, SyncAction::Blocked, SyncAction::MoveGoogle, SyncAction::ToOneDrive}) {
            rows.front().action = veto;
            assert(only("Trips/Été", kArchiveFolderMinFiles));
        }
        rows.front().action = action;
        source["Trips/April/new"] = file;
        assert(only("Trips/Été", kArchiveFolderMinFiles));
        source.erase("Trips/April/new");
        source.begin()->second.id = "recreated";
        assert(only("Trips/Été", kArchiveFolderMinFiles));
        source.begin()->second = file;
        a.ignoredGooglePaths["Trips/Été"] = {1, "shortcut", true};
        assert(only("Trips/April", kArchiveFolderMinFiles));
        a.ignoredGooglePaths.clear();
        peer["Trips"] = file;
        assert(ArchiveFolders(a, rows, action).empty()); // File in place of a directory.
        peer.clear();
        peer["TRIPS/elsewhere"] = file;
        assert(ArchiveFolders(a, rows, action).empty());
        peer.clear();
        a.recovery = true;
        assert(ArchiveFolders(a, rows, action).empty());
        a.recovery = false;
        a.hasSharedBaseline = false;
        assert(ArchiveFolders(a, rows, action).empty());
    }
}
