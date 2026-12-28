#pragma once
#include "../src/transfer_progress.h"
#include "../src/sync_progress.h"

inline void TestTransferProgress() {
    using namespace cloudnav;
    ItemProgress archive;
    archive.total = 100;
    for (int i = 1; i <= 4; ++i) archive.Complete(i * 5.);
    assert(archive.Eta(20) < 0);
    for (int i = 5; i <= 40; ++i) archive.Complete(i * 5.);
    assert(archive.Eta(200) == 300 && archive.Eta(230) < 0);
    archive.Complete(231);
    assert(archive.Eta(231) < 0); // A stall invalidates the old rate.
    archive.total = archive.done;
    assert(archive.Eta(232) < 0);
    ItemProgress checks;
    checks.total = 1954;
    for (int i = 1; i <= 160; ++i) checks.Complete(i * 0.1);
    assert(checks.Eta(16) > 179 && checks.Eta(16) < 180 && checks.Eta(46) < 0);
    using J = nlohmann::json;
    const auto copied = [](const std::string& path) {
        return J{{"level", "info"}, {"object", path}, {"msg", "Copied (new)"}}.dump();
    };
    const auto stats = [](std::uint64_t traffic, std::uint64_t active, unsigned errors = 0) {
        return J{{"stats", {{"bytes", traffic}, {"totalBytes", traffic * 10}, {"eta", 9223372036ULL},
            {"speed", 0.5}, {"errors", errors}, {"transferring", J::array({{{"name", "large.bin"}, {"bytes", active}}})}}}}.dump();
    };
    TransferProgress p;
    const auto first = p.AddBatch({{"large.bin", 10000}, {"small.txt", 1000}, {"unchanged", 50}});
    const auto second = p.AddBatch({{"large.bin", 5000}}); // same path in the other direction
    p.BeginBatch(first, 0);
    for (unsigned t = 1; t <= 40; ++t) p.Log(stats(t * 100, t * 100), t);
    const auto running = p.Format(40);
    assert(p.TotalBytes() == 16050 && p.CompletedBytes() == 0);
    assert(running.percent == 25); // A large in-flight file advances the bar before completing.
    assert(running.batchEta && running.eta > 70 && running.eta < 71); // The next provider has no measured rate yet.
    assert(running.text.find(L"160.5") == std::wstring::npos); // engine total is irrelevant
    assert(running.details == L"Copying files · About 1 min left for this step");
    assert(p.Format(60).eta < 0 && p.Format(60).details.find(L"Waiting for transfer progress") == 0);

    p.Log(R"json({"level":"error","object":"large.bin","msg":"Failed to copy: googleapi 403 RATE_LIMIT_EXCEEDED"})json", 61);
    p.Log(stats(40000, 1000, 1), 62); // retry traffic and partial bytes cannot finish a file
    assert(p.CompletedBytes() == 0 && p.Format(62).eta < 0);
    assert(p.Format(62).percent == 6); // Retried bytes do not accumulate as completed work.
    assert(p.Format(62).details.find(L"Google Drive quota") != std::wstring::npos);
    p.Log(R"json({"level":"info","object":"small.txt","msg":"Moved (server-side)"})json", 63);
    assert(p.CompletedFiles() == 0); // a backup move is not a successful copy
    p.Log(copied("small.txt"), 64);
    p.Log(copied("small.txt"), 65);
    assert(p.CompletedFiles() == 1 && p.CompletedBytes() == 1000);
    p.Log(stats(60000, 10000), 66);
    p.Log(copied("large.bin"), 67);
    p.Log(copied("outside-plan"), 68);
    assert(p.CompletedFiles() == 2 && p.CompletedBytes() == 11000);
    p.EndBatch(true, 69);
    assert(p.SkippedFiles() == 1 && p.CopiedFiles() == 2 && p.CompletedBytes() == 11050);
    p.BeginBatch(second, 70);
    p.Log(stats(100, 100), 71); // Logical work survives a new batch, its old speed does not.
    assert(p.CompletedBytes() == 11050 && p.TotalBytes() == 16050);
    assert(p.Format(71).eta < 0 && p.Format(71).text.find(L"1 skipped") != std::wstring::npos);
    p.EndBatch(false, 72);
    assert(p.CompletedFiles() == 3); // failed or cancelled subprocesses cannot resolve the rest
    p.Log(copied("large.bin"), 73);
    assert(p.CompletedFiles() == 4 && p.CompletedBytes() == 16050);
    assert(p.Format(73).percent == 99); // only the worker's successful exit can show 100%
    assert(p.Format(73).details.find(L"Finishing") == 0);

    TransferProgress zero;
    zero.BeginBatch(zero.AddBatch({{"empty", 0}}), 0);
    zero.Log(copied("empty"), 1);
    assert(zero.CompletedFiles() == 1 && zero.Format(1).percent == 99);
    TransferProgress move;
    move.BeginBatch(move.AddBatch({{"archived", 0}}, true), 0);
    move.Log(R"json({"level":"info","object":"archived","msg":"Moved (server-side)"})json", 1);
    assert(move.CompletedFiles() == 1);

    // At 3 seconds per file plus 1 second per byte the final two small files take 10 seconds.
    TransferProgress mixed;
    mixed.BeginBatch(mixed.AddBatch({{"a",2},{"b",7},{"c",2},{"d",7},{"e",2},{"f",2}}), 0);
    mixed.Log(copied("a"), 5); mixed.Log(copied("b"), 15);
    mixed.Log(copied("c"), 20); mixed.Log(copied("d"), 30);
    assert(std::abs(mixed.Format(30).eta - 10) < 0.01);
    TransferProgress unknown;
    unknown.BeginBatch(unknown.AddBatch({{"a",1},{"b",1},{"c",1},{"d",1},{"huge",1000000}}), 0);
    unknown.Log(copied("a"), 7); unknown.Log(copied("b"), 15);
    unknown.Log(copied("c"), 22); unknown.Log(copied("d"), 30);
    assert(unknown.Format(30).eta < 0); // No evidence yet for a very different remaining workload.

    TransferProgress archiveMoves;
    std::vector<SyncRow> actions = {{"copy",'+',SyncAction::ToGoogle,1000},
        {"dir/a",'+',SyncAction::DeleteOneDrive},{"dir/sub/b",'+',SyncAction::DeleteOneDrive}};
    for (int i=0; i<10; ++i) actions.push_back({"dir2/"+std::to_string(i),'+',SyncAction::DeleteOneDrive});
    const auto work = PrepareTransferProgress({}, actions, archiveMoves);
    archiveMoves.BeginBatch(work.actions.at(SyncAction::ToGoogle),0);
    assert(archiveMoves.Format(0).details.find(L"Copying to Google Drive") == 0);
    archiveMoves.Log(copied("copy"),1);
    archiveMoves.EndBatch(true,1);
    assert(archiveMoves.Format(1).percent < 10); // Twelve zero-byte moves are still outstanding.
    const auto archiving = work.actions.at(SyncAction::DeleteOneDrive);
    archiveMoves.BeginBatch(archiving,2);
    assert(archiveMoves.CompleteFolder("dir",3)==2 && !archiveMoves.CompleteFolder("dir",3));
    archiveMoves.BeginBatch(archiving,4);
    for (int i=0; i<6; ++i) archiveMoves.Log(J{{"level","info"},{"object","dir2/"+std::to_string(i)},
        {"msg","Moved (server-side)"}}.dump(),9+i*5.);
    const auto remaining = archiveMoves.Format(34);
    assert(remaining.eta==20 && !remaining.batchEta && remaining.details.find(L"Archiving on OneDrive") == 0);
    assert(archiveMoves.CompletedFiles()==9 && archiveMoves.CompletedBytes()==1000);
    archiveMoves.EndBatch(true,35);
    assert(archiveMoves.CompletedFiles()==13 && archiveMoves.SkippedFiles()==0);
    TransferProgress malformed;
    malformed.BeginBatch(malformed.AddBatch({{"x", 1}}), 0);
    for (const auto* bad : {"{", "null", "[]", R"json({"stats":null})json", R"json({"stats":{"bytes":-1,"transferring":[{},null]}})json",
        R"json({"level":true,"object":[],"msg":1})json"}) malformed.Log(bad, 1);
    assert(malformed.CompletedFiles() == 0);
    bool overflow = false;
    try { TransferProgress huge; huge.AddBatch({{"a", UINT64_MAX}, {"b", 1}}); }
    catch (const std::runtime_error&) { overflow = true; }
    assert(overflow);

    SyncAnalysis plan;
    plan.complete = true;
    plan.oneDrive = {{"both.bin", {20, "2026-09-09T10:00:00Z", {}}}, {"same", {1, "2026-09-09T10:00:00Z", {}}}};
    plan.google = {{"both.bin", {30, "2026-09-09T10:00:00Z", {}}}, {"same", {1, "2026-09-09T10:00:00Z", {}}}};
    plan.oneDrive["nested/both.bin"] = plan.oneDrive.at("both.bin");
    plan.google["nested/both.bin"] = plan.google.at("both.bin");
    TransferProgress merge;
    const auto rows = plan.Plan(SyncMode::Bidirectional);
    const auto batches = PrepareTransferProgress(plan, rows, merge);
    assert(SyncPlanSummary(rows, plan.complete) == SyncPlanSummary(plan, SyncMode::Bidirectional));
    assert(merge.TotalBytes() == 160 && merge.TotalFiles() == 6 && SyncPlannedBytes(plan, rows) == merge.TotalBytes());
    for (auto batch : batches.conflicts) {
        merge.BeginBatch(batch, 1);
        for (const auto* path : {"both.bin", "nested/both.bin"})
            merge.Log(J{{"level", "info"}, {"object", path}, {"msg", batch == batches.conflicts[1] ? "Moved (server-side)" : "Copied (new)"}}.dump(), 2);
        merge.EndBatch(true, 3);
    }
    assert(merge.CopiedFiles() == 6 && merge.CompletedBytes() == 160);
    const auto resolved = batches.Details(merge, plan, rows);
    assert(resolved.size() == 2 && resolved[0].kind == activity::FileKind::Conflict && resolved[0].bytes == 50);
    PrepareTransferProgress(plan, SyncMode::ToGoogle, merge);
    assert(merge.TotalBytes() == 0 && merge.TotalFiles() == 0); // equal-time destination is preserved

    // Activity uses receipts, not an unexecuted plan, and a retry supersedes its earlier error.
    const std::vector<SyncRow> changes = {{"good", '*', SyncAction::ToOneDrive, 10},
        {"bad", '-', SyncAction::ToOneDrive, 20}, {"later", '-', SyncAction::ToOneDrive, 30},
        {"dir/old", '+', SyncAction::DeleteOneDrive}};
    plan.oneDrive["dir/old"].size = 42;
    const auto operations = PrepareTransferProgress(plan, changes, merge);
    merge.BeginBatch(operations.actions.at(SyncAction::ToOneDrive), 0);
    for (const auto* path : {"good", "bad"})
        merge.Log(J{{"level","error"},{"object",path},{"msg","timeout"}}.dump(), 1);
    merge.Log(R"json({"level":"info","object":"good","msg":"Copied (replaced existing)","size":12})json", 2);
    merge.EndBatch(false, 3);
    const auto partial = operations.Details(merge, plan, changes);
    assert(partial.size() == 2 && partial[0].action == "Updated on OneDrive" && partial[0].bytes == 12);
    assert(partial[1].action == "Failed · Timeout" && partial[1].bytes == 20);
    merge.Log(copied("bad"), 4);
    merge.EndBatch(true, 5);
    merge.BeginBatch(operations.actions.at(SyncAction::DeleteOneDrive), 6);
    merge.CompleteFolder("dir", 7);
    const auto complete = operations.Details(merge, plan, changes);
    assert(complete.size() == 4 && complete[1].kind == activity::FileKind::Copied && complete[2].kind == activity::FileKind::Skipped);
    assert(complete[3].action == "Archived on OneDrive" && complete[3].bytes == 42);
}
