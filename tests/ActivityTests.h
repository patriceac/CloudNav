#pragma once
#include "../src/activity.h"
#include <cassert>

inline void TestActivity() {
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
    live.stage=2; live.eta=60; live.stepEta=true;
    worker.account="pair"; worker.verifySeconds=45;
    EstimateFinish(live,{worker,worker},"other");
    assert(live.stepEta && live.eta==60);
    live.batchEta=true;
    EstimateFinish(live,{worker,worker},"pair");
    assert(live.stepEta && live.eta==60);
    live.batchEta=false;
    EstimateFinish(live,{worker,worker},"pair");
    assert(!live.stepEta && live.eta==105);
    for (unsigned i = 1; i < 100; ++i) {
        report.completed = i;
        Remember(history, report);
    }
    assert(history.size() == 64 && history.front().result == 1 && history[1].files == 12);
}
