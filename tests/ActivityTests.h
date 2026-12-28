#pragma once
#include "../src/activity.h"
#include "../src/activity_store.h"
#include <cassert>
#include <chrono>
#include <fstream>

inline void TestActivityStore() {
    using namespace cloudnav::activity;
    const auto temp = std::filesystem::temp_directory_path() /
        ("cloudnav-files-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    assert(std::filesystem::create_directory(temp));
    const auto db = temp / "history.sqlite3", csv = temp / "files.csv";
    const std::vector<FileDetail> files{
        {"Été/B.txt", FileKind::Copied, "Copied to OneDrive", 23},
        {"=A,\"x\"", FileKind::Failed, "Failed · Timeout", 2},
        {"Archives/C.txt", FileKind::Archived, "Archived on OneDrive", 101}};
    FileQuery q;
    q.account = "pair";
    q.completed = 1;
    assert(SaveFiles(q.account, 1, files, db));
    q.account = "other";
    assert(!ReadFiles(q, db).available);
    q.account = "pair";
    const auto page = ReadFiles(q, db);
    assert(page.available && page.total == 3 && page.rows.front().kind == FileKind::Failed);
    assert(page.counts == ReadCounts(q.account, 1, db));
    q.limit = 1;
    q.sort = FileSort::Size;
    q.descending = true;
    assert(ReadFiles(q, db).rows.at(0).bytes == 101);
    q.offset = 1;
    q.sort = FileSort::File;
    assert(ReadFiles(q, db).rows.at(0).bytes == 23);
    q.sort = FileSort::Action;
    q.offset = 0;
    assert(ReadFiles(q, db).rows.at(0).kind == FileKind::Failed);
    assert(ExportFiles(q, csv, db));
    std::ifstream input(csv, std::ios::binary);
    const std::string contents(std::istreambuf_iterator<char>(input), {});
    assert(contents.find("\"'=A,\"\"x\"\"\"") != std::string::npos && contents.find("Archives/C.txt") != std::string::npos);
    input.close();
    q.search = L"été\\";
    assert(ReadFiles(q, db).total == 1);
    q.filter = FileKind::Archived;
    assert(ReadFiles(q, db).total == 0);
    assert(SaveFiles(q.account, 1, {files.front()}, db));
    assert(ReadCounts(q.account, 1, db)[0] == 1);
    for (unsigned i = 2; i <= 65; ++i) assert(SaveFiles(q.account, i, {}, db));
    assert(ReadRunCounts(q.account, db).size() == 64 && !ReadFiles(q, db).available);
    std::filesystem::remove_all(temp);
}

inline void TestActivity() {
    TestActivityStore();
    using namespace cloudnav::activity;
    std::vector<Run> history;
    Run report;
    report.completed = 100;
    report.scheduled = true;
    report.result = 0;
    assert(Remember(history, report));
    assert(!Remember(history, report));
    auto worker = report;
    worker.measured = true;
    worker.files = 12;
    assert(Remember(history, worker));
    assert(!Remember(history, report));
    assert(history.size() == 1 && history.front().files == 12);

    Run failure;
    failure.completed = 200;
    assert(Remember(history, failure));
    auto interrupted = failure;
    Diagnose(interrupted, "rclone reported an error (code 4294967295). Log: private");
    assert(interrupted.cause == Cause::Interrupted && interrupted.engineCode == 4294967295);
    assert(Remember(history, interrupted) && !Remember(history, failure));
    assert(history.size() == 2 && history.front().cause == Cause::Interrupted);
    Run unknown, expired, safety;
    Diagnose(unknown, "rclone reported an error (code 1). Log: Google Drive");
    Diagnose(expired, "Google Drive: invalid_grant");
    Diagnose(safety, "Removal limit exceeded. Review the plan in CloudNav.");
    assert(unknown.cause == Cause::Unknown && expired.cause == Cause::Google && safety.cause == Cause::RemovalLimit);
    safety.result = 3; safety.completed = 300; safety.scheduled = true;
    std::vector<Run> reviews{safety};
    safety.plannedRemovals = 40787;
    assert(safety.reviewDeletions() && Remember(reviews, safety));
    assert(!reviews.front().removeOneDrive && !reviews.front().removeGoogle); // Legacy total has no direction.
    safety.removeOneDrive = 40787;
    assert(Remember(reviews, safety) && !Remember(reviews, safety) && reviews.size() == 1);
    safety.setDeferred(0, 7);
    assert(safety.result == 3 && safety.cause == Cause::RemovalLimit && safety.removeOneDrive == 40787);
    auto successful = worker;
    successful.setDeferred(0, 0);
    assert(!successful.reviewDeletions());
    successful.setDeferred(40787, 2);
    assert(successful.reviewDeletions() && successful.result == 0 && successful.files == 12);
    assert(successful.plannedRemovals == 40789 && successful.removeGoogle == 2);
    Run deferred;
    Diagnose(deferred, "Deletion review pending.");
    deferred.result = 0;
    assert(deferred.cause == Cause::DeletionPending && deferred.reviewDeletions());
    deferred.result = 3;
    assert(deferred.reviewDeletions());
    cloudnav::DashboardActivity live;
    live.stage=2; live.eta=60;
    worker.account="pair"; worker.verifySeconds=45;
    EstimateFinish(live,{worker,worker},"other");
    assert(live.eta==60);
    live.batchEta=true;
    EstimateFinish(live,{worker,worker},"pair");
    assert(live.eta==60);
    live.batchEta=false;
    EstimateFinish(live,{worker,worker},"pair");
    assert(live.eta==105);
    live.stage=3; live.total=1954; live.eta=220;
    EstimateFinish(live,{worker,worker},"pair");
    assert(live.eta==220); // A measured verification batch overrides historical duration.
    live.eta=-1;
    EstimateFinish(live,{worker,worker},"pair");
    assert(live.eta<0); // A stalled batch must not inherit a past run’s ETA.
    cloudnav::ItemProgress batch;
    batch.total = 1954;
    for (unsigned i = 1; i <= 6; ++i) batch.Complete(i * 2.);
    assert(batch.Eta(26) > 0 && batch.Eta(27) < 0);
    batch.Retry({{"msg","MoveRetry"},{"provider","OneDrive"},{"status",429},{"retrySeconds",34}}, 13);
    assert(batch.done == 6 && batch.Eta(14) < 0 && batch.retryReason == "OneDrive rate limit");
    assert(cloudnav::RetryCountdown(batch.RetrySeconds(14.5)) == L"Retry in 33 s");
    batch.Complete(15);
    assert(batch.done == 7 && batch.retryReason == "OneDrive rate limit" && batch.RetrySeconds(16) == 31);
    assert(cloudnav::RetryCountdown(batch.RetrySeconds(47)) == L"Retrying…");
    batch.Complete(48);
    assert(batch.done == 8 && batch.retryReason.empty() && batch.Eta(48) < 0);
    for (unsigned i = 1; i < 100; ++i) {
        report.completed = i;
        Remember(history, report);
    }
    assert(history.size() == 64 && history.front().result == 1 && history[1].files == 12);
}
