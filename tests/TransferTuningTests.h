#pragma once
#include "../src/transfer_tuning.h"
#include <cassert>

namespace cloudnav {
inline void TestTransferTuning() {
    TransferTuning tuning;
    SyncAnalysis plan;
    std::vector<SyncRow> rows;
    std::vector<std::wstring> args;
    const auto apply = [&](SyncAction action, double now) {
        args.clear();
        tuning.Apply(args, plan, rows, action, now);
    };
    for (int i = 0; i < 128; ++i) {
        const auto name = std::to_string(i);
        plan.oneDrive[name].size = 1024;
        rows.push_back({name, '+', SyncAction::DeleteOneDrive});
        rows.push_back({"add/" + name, '+', SyncAction::ToGoogle, 512});
    }
    apply(SyncAction::DeleteOneDrive, 0);
    assert(args == std::vector<std::wstring>({L"--transfers", L"12", L"--checkers", L"16"}));
    tuning.Observe(R"({"level":"error","object":"429.txt","msg":"not found"})", 1);
    apply(SyncAction::ToGoogle, 2);
    assert(tuning.transfers == 8 && tuning.checkers == 12);
    tuning.Observe(R"({"level":"error","msg":"googleapi: Error 403: userRateLimitExceeded"})", 3);
    apply(SyncAction::ToGoogle, 4);
    assert(tuning.transfers == 2 && tuning.checkers == 4);
    apply(SyncAction::DeleteOneDrive, 4);
    assert(tuning.transfers == 12);
    for (auto& file : plan.oneDrive) file.second.size = 128ULL << 20;
    apply(SyncAction::DeleteOneDrive, 5);
    assert(tuning.transfers == 3);
    apply(SyncAction::ToGoogle, 124);
    assert(tuning.transfers == 8);
    rows.resize(1);
    apply(SyncAction::DeleteOneDrive, 125);
    assert(tuning.transfers == 1 && tuning.checkers == 1);
}
} // namespace cloudnav
