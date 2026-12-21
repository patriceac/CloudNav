#pragma once
#include "../src/sync_view.h"
#include <cassert>

namespace cloudnav {
inline void RunSyncViewTests() {
    using namespace sync_view;
    std::vector<SyncRow> rows{
        {"Projects/Été/Notes.docx", '*', SyncAction::ToGoogle, 8},
        {"Projects/Plan.pdf", '+', SyncAction::ToGoogle, 4},
        {"Previous", '-', SyncAction::MoveGoogle},
        {"Removed", '+', SyncAction::DeleteOneDrive},
        {"Kept", '=', SyncAction::None}};
    const Summary condensed({}, rows);
    assert(!condensed.large() && condensed.changes == 4 && condensed.count(Group::Moves) == 1 && condensed.count(Group::Deletions) == 1);
    rows.push_back({"Restored", '-', SyncAction::ToOneDrive, 2, true});
    assert(Summary({}, rows).large());
    assert(Summary({}, {{"Stop", '!', SyncAction::Blocked}}).large());
    rows.push_back({"Skipped", '~', SyncAction::Ignored});
    rows.push_back({"Stop", '!', SyncAction::Blocked});
    const Summary summary({}, rows);
    assert(summary.large() && summary.changes == 5 && summary.restores && summary.count(Group::Conflicts) == 1);
    assert(summary.count(Group::OneDrive) == 0 && summary.count(Group::Google) == 2 && summary.count(Group::Blocked) == 1);
    Browser browser;
    browser.group = Group::Google;
    browser.rebuild(rows);
    assert(browser.count() == 2 && browser.visible.size() == 1 && browser.visible.front().folder);
    browser.toggle(browser.visible.front().index);
    assert(browser.visible.size() == 3 && browser.visible.back().index == 1);
    browser.query = L"été\\NOTES";
    browser.filter = Filter::Update;
    browser.rebuild(rows);
    assert(!browser.tree() && browser.visible.size() == 1 && browser.visible[0].index == 0);
    browser.filter = Filter::Copy;
    browser.rebuild(rows);
    assert(browser.visible.empty());
    browser.group = Group::All;
    browser.query.clear();
    for (auto filter : {Filter::Conflict, Filter::Ignored, Filter::Blocked, Filter::Keep}) {
        browser.filter = filter;
        browser.rebuild(rows);
        assert(browser.visible.size() == 1 && Operation(rows[browser.visible[0].index]) == filter);
    }
    // An unverified move can block an edit/delete previously flagged by the planner.
    rows[5].action = SyncAction::Blocked;
    assert(Classify(rows[5]) == Group::Blocked && Operation(rows[5]) == Filter::Blocked);
    assert(Number(186742) == L"186,742" && Size(2ULL << 20) == L"2 MB");

    const std::vector<SyncRow> pending{
        {"Dev/Test/node_modules/pkg/a.js",'+',SyncAction::DeleteOneDrive},
        {"Dev/Test/node_modules/b.js",'+',SyncAction::DeleteOneDrive},
        {"Dev/Test/.git/config",'-',SyncAction::DeleteGoogle},
        {"Dev/Test/readme.txt",'+',SyncAction::DeleteOneDrive},
        {"Dev/Test/notes.txt",'+',SyncAction::DeleteOneDrive},
        {"Dev/Test/node_modules/new.js",'+',SyncAction::ToGoogle}};
    std::vector<unsigned char> selected(pending.size());
    Browser review;
    review.group=Group::Deletions;
    review.rebuild(pending);
    assert(review.count()==5 && review.visible.size()==4);
    assert(review.branches[review.visible[0].index].name=="Dev / Test");
    const size_t modules=review.visible[1].index;
    assert(review.branches[modules].name=="node_modules" && review.branches[review.visible[3].index].count==2);
    review.checkFolder(modules,true,selected);
    review.reviewCounts(pending,selected);
    assert(review.branches.front().checked==2 && review.branches.front().onOneDrive==4 && !selected.back());
    review.query=L".git";
    review.rebuild(pending);
    review.checkFolder(0,true,selected);
    assert(selected==std::vector<unsigned char>({1,1,1,0,0,0}));
    review.checkFolder(0,false,selected);
    assert(selected==std::vector<unsigned char>({1,1,0,0,0,0}));
}
}
