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
    for (unsigned i = 1; i < 100; ++i) {
        report.completed = i;
        Remember(history, report);
    }
    assert(history.size() == 64 && history.front().result == 1 && history[1].files == 12);
}
