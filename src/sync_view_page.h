// Included by migration.cpp next to the worker and its private message types.
class SyncPage final : public view::Page {
    DialogContext state;
    sync_view::PlanView plan;
    HWND window;
    SyncMode direction;
    std::wstring phase = L"Ready to analyze", stats, details, resultInfo;
    double startedAt = 0;
    bool interrupted = false;
    bool reviewRequested = false;
    size_t pendingDeletions = 0;
    bool reviewOpen() const {
        return state.analyzed && plan.browsing && plan.browser.group == sync_view::Group::Deletions;
    }
    bool canAnalyze() const { return state.oneDriveReady && state.googleReady && !state.running; }
    bool canApply() const {
        return !state.running && state.analyzed && state.sync.complete && state.sync.error.empty() &&
            !plan.summary.count(sync_view::Group::Blocked);
    }

    static LRESULT CALLBACK receive(HWND hwnd, UINT message, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR data) {
        auto& self = *reinterpret_cast<SyncPage*>(data);
        if (message == WM_MIGRATION_PROGRESS) {
            std::unique_ptr<ProgressUpdate> update(reinterpret_cast<ProgressUpdate*>(l));
            if (!self.state.cancelRequested) self.progress(*update);
        } else if (message == WM_MIGRATION_COMPLETE) {
            std::unique_ptr<CompletionUpdate> update(reinterpret_cast<CompletionUpdate*>(l));
            self.complete(*update);
        } else {
            if (message == WM_NCDESTROY) RemoveWindowSubclass(hwnd,receive,id);
            return DefSubclassProc(hwnd,message,w,l);
        }
        view::redraw(hwnd);
        return 0;
    }

    void start(Task task) {
        if (!state.dialog || state.running || (task == Task::Analyze && !canAnalyze()) || (task == Task::Copy && !canApply())) return;
        if (task != Task::Copy) {
            pendingDeletions = 0;
            state.deletionSelection.clear();
            state.sync = {};
            state.plan.clear();
            plan.reset();
        }
        InvalidateMigrationValidation(task,state.analyzed,state.copied);
        plan.browsing = false;
        state.mode = direction;
        state.task = task;
        state.quickSync = task == Task::QuickSync;
        startedAt = ProgressTime();
        resultInfo.clear();
        state.running = true;
        state.cancelRequested = false;
        state.listingFailed = false;
        state.analysisActive = task == Task::Analyze || state.quickSync;
        if (state.analysisActive) state.sawAnalyzeProgress = state.sawHistoryProgress = false;
        state.sawCopyProgress = state.sawVerifyProgress = false;
        state.analysisMilestones = state.verificationMilestones = 0;
        state.operationPercent = 0;
        state.listingStatus[0].clear();
        state.listingStatus[1].clear();
        state.indeterminate = !state.analysisActive && !IsSyncTask(task);
        interrupted = false;
        phase = MigrationStageTitle(MigrationStage::Preparing);
        stats = L"Waiting for progress…";
        details = MigrationStageDetails(MigrationStage::Preparing);
        state.worker = CreateThread(nullptr,0,WorkerProc,&state,0,nullptr);
        if (!state.worker) {
            state.running = false;
            state.analyzed = false;
            state.analysisActive = false;
            interrupted = true;
            phase = L"Unable to start the operation";
            stats = L"Try again in a moment.";
            details.clear();
        }
        view::redraw(window);
    }

    void cancel() {
        if (!state.running || state.cancelRequested) return;
        CancelTask(state);
        phase = L"Cancelling…";
        details = L"Files already copied will be reused when resuming.";
        view::redraw(window);
    }

    void progress(ProgressUpdate& update) {
        const int before = state.operationPercent;
        const bool sync = IsSyncTask(state.task);
        state.operationPercent = OperationProgressPercent(state.task,update.stage,update.percent,update.syncMilestone,before);
        state.indeterminate = state.operationPercent < 0;
        phase = update.title.empty() ? (sync && update.stage == MigrationStage::Copying ? L"Syncing files" :
            sync && update.stage == MigrationStage::Verifying ? L"Checking cloud files" : MigrationStageTitle(update.stage)) : update.title;
        stats = std::move(update.statistics);
        details = std::move(update.details);
        if (!state.demoMode) return;
        state.progressConsistent &= !sync || (state.operationPercent >= before && state.operationPercent < 100);
        if (update.stage == MigrationStage::Analyzing && state.operationPercent >= 20 && !state.sawAnalyzeProgress) {
            state.sawAnalyzeProgress = stats.find(L"OneDrive") == 0 && details.find(L"Google Drive") == 0;
            WriteMilestone(state,L"analysis-progress.json",state.sawAnalyzeProgress);
        }
        if (update.stage == MigrationStage::History && stats.find(L"files read — complete") != std::wstring::npos) {
            state.sawHistoryProgress = details.find(L"files read — complete") != std::wstring::npos;
            WriteMilestone(state,L"history-progress.json",state.sawHistoryProgress);
        }
        if (update.stage == MigrationStage::Copying) {
            if (details.find(L"Waiting for transfer progress") == 0)
                WriteMilestone(state,L"copy-waiting.json",details.find(L"ETA unavailable") != std::wstring::npos);
            if (details.find(L"Retrying after a Google Drive quota") == 0)
                WriteMilestone(state,L"copy-retrying.json",stats.find(L"processed") != std::wstring::npos);
            if (state.operationPercent >= 30 && !state.sawCopyProgress) {
                state.sawCopyProgress = true;
                WriteMilestone(state,L"copy-progress.json",state.progressConsistent);
            }
        }
        if (update.stage == MigrationStage::Verifying && !state.sawVerifyProgress) {
            state.sawVerifyProgress = true;
            WriteMilestone(state,L"verify-progress.json",state.progressConsistent);
        }
    }

    void complete(CompletionUpdate& update) {
        CloseHandle(state.worker);
        state.worker = nullptr;
        state.running = false;
        const bool cancelled = update.cancelled || state.cancelRequested;
        const bool auth = update.task == Task::AuthenticateGoogle || update.task == Task::AuthenticateOneDrive;
        interrupted = cancelled || !update.success;
        state.analyzed = !interrupted && update.task == Task::Analyze;
        state.copied = !interrupted && IsSyncTask(update.task);
        if (update.task == Task::Analyze || state.quickSync) {
            state.sync = std::move(update.sync);
            state.plan = std::move(update.plan);
            plan.reset();
            if (state.copied) pendingDeletions = state.sync.deferredOneDrive + state.sync.deferredGoogle;
        } else if (update.task == Task::Copy) {
            plan.reset();
        }
        const double seconds = ProgressTime() - startedAt;
        resultInfo = seconds < 1 ? L"Less than 1 second elapsed" : FormatEta(seconds).substr(4) + L" elapsed";
        if (state.copied) resultInfo = sync_view::Files(state.plan.size()) + L" compared   ·   " + resultInfo;
        if (interrupted) {
            const bool review = state.quickSync && update.unattendedCode == 3;
            phase = cancelled ? L"Operation cancelled" : review ? L"Sync needs review" : L"Operation interrupted";
            stats = review ? L"No files changed. Analyze again to review the changes." : L"No transfer running";
            details = cancelled ? L"Analyze again to resume. Files already copied and archives are kept." : update.message;
            if (cancelled) {
                state.cancellationConsistent &= !state.copied && !canApply();
                WriteMilestone(state,L"cancelled.json",state.cancellationConsistent);
            }
        } else if (auth) {
            const bool od = update.task == Task::AuthenticateOneDrive;
            (od ? state.oneDriveReady : state.googleReady) = true;
            phase = od ? L"OneDrive account connected." : L"Google Drive account connected.";
            stats = L"Analysis required after reconnecting";
            details.clear();
        } else {
            state.operationPercent = 100;
            phase = state.copied ? direction == SyncMode::Bidirectional ? L"Synchronization complete" : L"Copy complete" :
                canApply() ? L"Analysis complete" : L"Analysis requires attention";
            stats = state.copied ? (state.quickSync ? L"Full sync complete" : L"Transfer complete") : L"";
            details = state.copied ? (direction == SyncMode::Bidirectional ?
                L"The two-way synchronization finished successfully." : L"You can now set up your personal folders.") : L"";
            if (state.analyzed) {
                WriteMilestone(state,L"analysis-ready.json",state.sawAnalyzeProgress && canApply());
                WriteMilestone(state,L"analysis-summary.json",state.sync.complete);
                if (direction == SyncMode::Bidirectional && plan.summary.count(sync_view::Group::Deletions) &&
                    (reviewRequested || state.sync.deletionReviewPending)) plan.browse(sync_view::Group::Deletions);
            } else if (state.copied && pendingDeletions) {
                phase = state.quickSync ? L"Other files synced" : L"Selected changes applied";
                stats = sync_view::Files(pendingDeletions) + L" still awaiting deletion approval.";
                details = L"Other files continue syncing automatically. Review deletions when you’re ready.";
            }
            if (state.copied && !state.quickSync) WriteMilestone(state,L"copied.json",state.progressConsistent);
        }
        reviewRequested = false;
        if (state.closeRequested) PostMessageW(window,WM_CLOSE,0,0);
        else if (auth) RestoreAuthenticationFocus(window);
        if (auth || IsSyncTask(update.task)) view::refreshState(window);
    }

    void changeMode(view::Box box) {
        if (state.running) return;
        const int chosen = view::popup(window,box,{SyncModeLabel(SyncMode::ToGoogle),SyncModeLabel(SyncMode::ToOneDrive),
            SyncModeLabel(SyncMode::Bidirectional)},static_cast<int>(direction));
        if (state.running || chosen < 0 || chosen > 2 || chosen == static_cast<int>(direction)) return;
        direction = static_cast<SyncMode>(chosen);
        state.deletionSelection.clear();
        pendingDeletions = 0;
        if (!SaveSyncMode(state.demoMode,direction))
            MessageBoxW(window,L"The direction was changed for this session only.",L"CloudNav",MB_ICONWARNING);
        if (state.analyzed) {
            state.plan = state.sync.Plan(direction);
            plan.reset();
            phase = canApply() ? L"Analysis complete" : L"Analysis requires attention";
        } else if (state.copied || !state.plan.empty()) {
            state.copied = false;
            state.sync = {};
            state.plan.clear();
            plan.reset();
            state.task = Task::None;
            interrupted = false;
            phase = L"Ready to analyze"; stats.clear(); details.clear();
        }
        view::redraw(window);
    }

    void transfer() {
        if (!canApply()) return;
        const bool sync = direction == SyncMode::Bidirectional;
        const auto& summary = plan.summary;
        const auto removals = summary.count(sync_view::Group::Deletions);
        if (removals && !reviewOpen()) {
            plan.browse(sync_view::Group::Deletions);
            return;
        }
        const auto selected = removals ? plan.selectedCount() : 0;
        if (removals && (!sync || !selected || selected > removals || plan.selected.size() != state.plan.size())) return;
        const auto pending = removals - selected;
        if (summary.large() || removals || summary.count(sync_view::Group::Moves) ||
            summary.count(sync_view::Group::Conflicts) || state.sync.recovery) {
            std::wstring review = std::wstring(SyncModeLabel(direction)) + L"\r\n" + sync_view::Number(summary.changes - pending) +
                L" changes  ·  " + summary.size + L" to transfer.\r\n";
            for (auto group : summary.groups) {
                if (group == sync_view::Group::Deletions) {
                    size_t od = 0;
                    for (size_t i = 0; i < state.plan.size(); ++i)
                        if (plan.selected[i] && state.plan[i].action == SyncAction::DeleteOneDrive) ++od;
                    if (od) review += L"\r\nRemove from OneDrive  " + sync_view::Number(od);
                    if (selected > od) review += L"\r\nRemove from Google Drive  " + sync_view::Number(selected - od);
                    if (pending) review += L"\r\nKeep pending for review  " + sync_view::Number(pending);
                } else review += std::wstring(L"\r\n") + sync_view::Label(group) + L"  " + sync_view::Number(summary.count(group));
            }
            review += sync ? L"\r\n\r\nRemoved and overwritten files are saved in .CloudNav-history." :
                L"\r\n\r\nNewer source files overwrite older copies without archiving. Other destination files are kept.";
            if (summary.count(sync_view::Group::Moves)) review += L"\r\nMoves remove the old path after verification.";
            if (state.sync.recovery) review += L"\r\nThis sync will recover from an interrupted operation.";
            if (pending) review += L"\r\nUnchecked removals require a separate approval.";
            if (!ui::Confirm(window,L"CloudNav — review changes",L"Apply the reviewed changes?",review,
                             removals ? L"Approve once and sync" : sync ? L"Sync files" : L"Copy files", true)) return;
        }
        pendingDeletions = pending;
        if (removals) state.deletionSelection = plan.selected;
        start(Task::Copy);
    }

    void cutover() {
        if (!state.copied || state.quickSync || state.running) return;
        CloudFolderHandoff handoff;
        if (direction == SyncMode::ToGoogle) {
            handoff.accountBinding = state.demoMode ? "demo" : state.sync.binding;
            handoff.copyCompleted = !handoff.accountBinding.empty() &&
                (state.demoMode || handoff.accountBinding == CurrentCloudAccountBinding());
        }
        if (state.demoMode) {
            const bool passed = state.sawAnalyzeProgress && state.sawHistoryProgress && state.sawCopyProgress &&
                state.progressConsistent && state.cancellationConsistent;
            WriteEvidence(state.demoResultPath,passed ?
                R"({"passed":true,"copied":true,"progressConsistent":true,"cutoverPrimary":true})" : R"({"passed":false})");
        }
        view::openFolders(window,handoff);
    }

    void accounts(view::Canvas& c, bool condensed) {
        using namespace view;
        const int dx = c.width-1536, y = condensed ? 370 : 407;
        for (bool od : {true,false}) {
            const int x = od ? 526 : (condensed ? 1255 : 1260)+dx;
            const bool ready = od ? state.oneDriveReady : state.googleReady;
            const std::wstring name = od ? L"OneDrive" : L"Google Drive";
            c.logo(od ? (condensed ? Box{434,343,67,46} : Box{405,371,96,64}) :
                         (condensed ? Box{1168+dx,341,55,50} : Box{1155+dx,365,77,70}),od);
            c.text(x,y-(condensed ? 21 : 22),235,name,condensed ? 28 : 32,700);
            c.circle(x+(condensed ? 8 : 3),y+(condensed ? 15 : 17),7,ready ? Green : RGB(202,114,0));
            c.text(x+(condensed ? 22 : 20),y+(condensed ? 13 : 15),209,ready ? (state.analyzed || state.copied || state.demoMode ? L"Connected" : L"Saved") :
                L"Connect…",condensed ? 24 : 26,400,ready ? Muted : Blue);
            if (!state.running) c.hit({x-122,y-49,327,96},(ready ? L"Reconnect " : L"Connect ") + name,
                [this,od]{start(od ? Task::AuthenticateOneDrive : Task::AuthenticateGoogle);});
        }
        const Box box{742+dx/2,y-29,337,58};
        c.rect(box,state.running ? RGB(243,245,248) : White,Border,8);
        const bool two = direction == SyncMode::Bidirectional;
        if (two) {
            c.arrow(box.x+46,y-7,false,27);
            c.arrow(box.x+58,y+6,true,27);
        } else c.arrow(box.x+44,y,direction == SyncMode::ToGoogle,31);
        c.text(box.x+73,y-2,202,two ? L"Two-way sync" : direction == SyncMode::ToGoogle ? L"To Google Drive" : L"To OneDrive",
            26,400,Ink,Center);
        c.chevron(box.x+307,y,true);
        if (!state.running) c.hit(box,L"Transfer direction",[this,box]{changeMode(box);});
    }

    void paintStatus(view::Canvas& c) {
        using namespace view;
        const int w = c.width-393, dy = state.running ? 58 : 0;
        const bool idle = state.task == Task::None;
        const bool results = !state.running && !state.plan.empty();
        const bool longError = interrupted && (details.find_first_of(L"\r\n") != std::wstring::npos || c.measure(details,24) > w-63);
        const int body = longError ? 205 : 149+dy;
        c.text(360,555,w,state.running ? L"Progress" : L"Details",36,700);
        c.rect({360,602,w,body+(idle || results ? 115 : 0)});
        if (state.running) {
            c.rect({391,636,w-62,14},Line,Clear,7);
            const int length = state.indeterminate ? (w-62)/5 : MulDiv(w-62,state.operationPercent,100);
            if (length>0) c.rect({391,636,length,14},Blue,Clear,7);
        }
        if (longError) {
            // The status already appears above the accounts. Wrap the error here.
            c.paragraph({391,623,w-63,body-42},details,24,RGB(157,65,21));
        } else {
            const auto line1 = idle ? L"Select a direction and analyze both accounts before transferring files." :
                resultInfo.empty() ? stats : resultInfo;
            const auto line2 = idle && details.empty() ?
                L"Personal Vault, native Google documents and CloudNav archives are excluded." : details;
            c.text(391,650+dy,w-63,line1,25,400,Muted);
            c.text(391,701+dy,w-63,line2,24,400,interrupted ? RGB(157,65,21) : Muted);
        }
        if (!idle && !results) return;
        const int footer = 602+body;
        c.line(390,footer,c.width-64,footer);
        if (idle) c.text(391,footer+57,705,L"Analysis does not transfer files.",25,400,Muted);
        if (results) {
            const auto action = state.copied ? L"View changes" : L"View results";
            c.text(c.width-390,footer+57,295,action,26,400,Blue,Right);
            c.chevron(c.width-72,footer+57,false,Blue);
            c.hit({c.width-390,footer+30,343,55},action,[this]{plan.browse(sync_view::Group::All);});
            if (interrupted) {
                int x = 363;
                for (auto group : {sync_view::Group::Blocked,sync_view::Group::Conflicts,sync_view::Group::Ignored}) {
                    if (!plan.summary.count(group)) continue;
                    const auto label = sync_view::Label(group);
                    const auto text = label + std::wstring(L"  ·  ") + sync_view::Files(plan.summary.count(group));
                    const int width = c.measure(text,25) + 35;
                    c.text(x,footer+168,width,text,25,400,Blue);
                    c.chevron(x+width-14,footer+168,false,Blue);
                    c.hit({x,footer+140,width,56},label,[this,group]{plan.browse(group);});
                    x += width+40;
                }
            }
        }
    }

    void previewPlan(int preview);

public:
    SyncPage(HWND owner, HINSTANCE instance, bool demo, const std::wstring& demoResult, Remedy action, int preview)
        : plan{owner,state.sync,state.plan,state.running}, window(owner) {
        state.dialog = owner;
        state.instance = instance;
        state.demoMode = demo || preview != 0;
        state.demoResultPath = demoResult;
        reviewRequested = action == Remedy::ReviewDeletions;
        direction = action == Remedy::Retry || action == Remedy::Analyze || reviewRequested || preview ?
            SyncMode::Bidirectional : LoadSyncMode(state.demoMode);
        state.configPath = LocalAppDataPath() + L"\\CloudNav\\Migration\\rclone.conf";
        state.logPath = LocalAppDataPath() + L"\\CloudNav\\Migration\\migration.log";
        if (!state.demoMode) EnsureParentDirectory(state.configPath);
        const auto config = state.demoMode ? std::string{} : ReadSyncFile(state.configPath);
        state.oneDriveReady = state.demoMode || AuthReady(config,"cloudnav-onedrive",true);
        state.googleReady = state.demoMode || AuthReady(config,"cloudnav-gdrive",false);
        if (!state.googleReady && !AuthFields(config,"cloudnav-gdrive").empty())
            details = L"Reconnect Google Drive once to update this connection.";
        if (!canAnalyze()) phase = L"Connect both accounts";
        InitializeCriticalSection(&state.processLock);
        if (!SetWindowSubclass(owner,receive,reinterpret_cast<UINT_PTR>(this),reinterpret_cast<DWORD_PTR>(this))) {
            state.dialog = nullptr;
            state.oneDriveReady = state.googleReady = false;
            phase = L"Unable to start synchronization";
            interrupted = true;
        } else if (action == Remedy::Retry) start(Task::QuickSync);
        else if (reviewRequested && state.demoMode) previewPlan(4);
        else if (action == Remedy::Analyze || reviewRequested) start(Task::Analyze);
        else if (action == Remedy::Google) start(Task::AuthenticateGoogle);
        else if (action == Remedy::OneDrive) start(Task::AuthenticateOneDrive);
        else if (preview) previewPlan(preview);
    }
    ~SyncPage() override {
        RemoveWindowSubclass(window,receive,reinterpret_cast<UINT_PTR>(this));
        if (state.worker) {
            cancel();
            WaitForSingleObject(state.worker,INFINITE);
            CloseHandle(state.worker);
        }
        DeleteCriticalSection(&state.processLock);
    }
    // A scheduled run may start while the confirmation dialog owns this page.
    bool leave() override { return !state.running && IsWindowEnabled(window); }
    bool syncing() const override { return state.running && IsSyncTask(state.task); }
    bool close() override {
        if (!state.running) return true;
        state.closeRequested = true;
        cancel();
        return false;
    }
    void scroll(int rows) override { if (!state.running && plan.browsing) plan.scroll(rows); }
    void key(UINT vk) override {
        if (state.running || !plan.browsing) return;
        switch (vk) {
        case VK_ESCAPE: plan.browsing = false; view::redraw(window); break;
        case VK_UP: scroll(-1); break;
        case VK_DOWN: scroll(1); break;
        case VK_PRIOR: scroll(-plan.capacity); break;
        case VK_NEXT: scroll(plan.capacity); break;
        case VK_HOME: scroll(-plan.browser.top); break;
        case VK_END: scroll(static_cast<int>(plan.browser.visible.size())); break;
        }
    }
    void paint(view::Canvas& c) override {
        using namespace view;
        using namespace sync_view;
        if (!state.running && reviewOpen()) {
            c.title(L"Review deletions");
            plan.review(c,canApply(),[this]{transfer();});
            return;
        }
        c.title(L"Synchronization");
        if (!state.running && plan.browsing) { plan.detail(c); return; }
        const int right = c.width-33;
        const auto& summary = plan.summary;
        const bool ready = state.analyzed && !state.running;
        const bool large = ready && summary.large();
        if (state.running)
            c.button({right-197,101,197,56},L"Cancel",[this]{cancel();},false,!state.cancelRequested);
        else if (ready || (state.copied && (!state.quickSync || pendingDeletions))) {
            const bool sync = direction == SyncMode::Bidirectional;
            const bool review = state.copied ? pendingDeletions > 0 : summary.count(Group::Deletions) > 0;
            const auto primary = review ? L"Review deletions" : state.copied ? L"Set up folders" : large ? (sync ? L"Review & sync" : L"Review & copy") :
                summary.changes ? (sync ? L"Sync " : L"Copy ") + Files(summary.changes) : L"Finish";
            const int w = review ? 274 : large || state.copied ? 248 : 223;
            c.button({right-w-(large ? 222 : 226),101,212,56},L"Analyze again",[this]{start(Task::Analyze);});
            c.button({right-w,101,w,56},primary,[this]{
                if (state.copied && pendingDeletions) {reviewRequested = true; start(Task::Analyze);}
                else if (state.copied) cutover();
                else transfer();
            },true,state.copied || canApply(),review ? 0 : state.copied ? 0xe8b7 : 0xe895);
        } else {
            c.button({right-206,101,206,56},state.copied ? L"Analyze again" : L"Analyze",
                [this]{start(Task::Analyze);},true,canAnalyze(),0xe721);
        }
        c.rect(large ? Box{359,195,right-360,232} : Box{359,187,right-360,305});
        if ((ready && canApply()) || state.copied) c.check(422,246);
        else c.glyph(422,246,interrupted || ready ? 0xe7ba : 0xe895,49,interrupted || ready ? RGB(205,114,0) : Blue);
        c.text(474,237,right-502,phase,c.measure(phase,38,700) > right-510 ? 29 : 38,700);
        std::wstring subtitle = canAnalyze() ? L"Compare files before copying or syncing." : L"Select a cloud account to connect it.";
        if (state.running) subtitle = state.indeterminate ? L"Connecting…" :
            std::to_wstring(state.operationPercent) + (IsSyncTask(state.task) ? L"% overall" : L"% complete");
        else if (ready) {
            subtitle = large ? Files(state.plan.size()) + L" compared   ·   " + Number(summary.changes) + L" changes   ·   " +
                summary.size + L" to transfer" : Files(summary.changes) + L"   ·   " + summary.size;
            if (!large && !summary.count(Group::Deletions) && !summary.count(Group::Conflicts) && !summary.count(Group::Moves))
                subtitle += L"   ·   No deletions or conflicts";
        } else if (!stats.empty()) subtitle = stats;
        c.text(475,280,right-501,subtitle,25,400,Muted);
        c.line(large ? 376 : 382,large ? 313 : 327,right-23,large ? 313 : 327);
        accounts(c,large);
        if (ready) plan.overview(c); else paintStatus(c);
    }
};

// Isolated screenshot fixtures. Use the same planner, counters, filters and
// virtual rows as a live comparison, without connecting to either service.
void SyncPage::previewPlan(int preview) {
    if (!state.demoMode) return;
    auto& data = state.sync;
    data.complete = true;
    constexpr std::uint64_t mb = 1024 * 1024;
    const std::string now = "2026-10-11T11:00:00Z", before = "2026-10-10T11:00:00Z";
    if (preview == 4) {
        data.hasBaseline = true;
        const auto batch = [&](const std::string& folder, int count) {
            for (int i=1; i<=count; ++i) data.oneDrive[folder+"/"+std::to_string(i)+".dat"] = {1024,now};
        };
        batch("Unchanged",8292);
        data.google = data.oneDrive;
        batch("Dev/Sample project/node_modules",40468);
        batch("Dev/Sample project/.git",59);
        batch("Dev/Sample project",260);
        data.previousOneDrive = data.previousGoogle = data.oneDrive;
    } else if (preview == 1) {
        data.oneDrive = {{"Trip plan.pdf",{2*mb,now}}, {"Budget.xlsx",{8*mb,now}}, {"Notes.docx",{mb,before}}};
        data.google = {{"Coast.jpg",{12*mb,now}}, {"Notes.docx",{2*mb,now}}, {"Budget.xlsx",{7*mb,before}}};
    } else {
        data.hasBaseline = true;
        const auto batch = [&](SyncInventory& files, const std::string& folder, int count) {
            for (int i=1; i<=count; ++i)
                files.emplace(folder+"/"+std::to_string(i)+".dat", SyncFile{2809000,now});
        };
        batch(data.oneDrive,"Documents",1200);
        batch(data.oneDrive,"Music",52);
        batch(data.oneDrive,"Photos",6800);
        batch(data.oneDrive,"Projects",265);
        batch(data.google,"Work",4140);
        data.oneDrive["Travel/Itinerary.pdf"] = {2*mb,now};
        data.oneDrive["Travel/Bookings.xlsx"] = {640*1024,now};
        data.google["Travel/Bookings.xlsx"] = {512*1024,before};
        data.oneDrive["Travel/Packing list.docx"] = {384*1024,now};
        for (int i=0; i<18; ++i) {
            const auto key = "Archive/Old "+std::to_string(i)+".txt";
            data.previousOneDrive[key] = data.previousGoogle[key] = data.google[key] = {128,before};
        }
        for (const auto* key : {"Documents/Version A.txt","Documents/Version B.txt"}) {
            data.oneDrive[key] = {320,now};
            data.google[key] = {480,now};
        }
        batch(data.oneDrive,"Unchanged",174262);
        batch(data.google,"Unchanged",174262);
    }
    state.plan = data.Plan(direction);
    if (preview == 1 && state.plan.size() == 4) {
        std::swap(state.plan[0],state.plan[3]);
        std::swap(state.plan[2],state.plan[3]);
    } else {
        const auto it = std::find_if(state.plan.begin(),state.plan.end(),[](const auto& row){return row.path == "Travel/Bookings.xlsx";});
        if (it != state.plan.end() && it+1 != state.plan.end()) std::iter_swap(it,it+1);
    }
    state.analyzed = true;
    phase = L"Analysis complete";
    plan.reset();
    if (preview == 4) plan.browse(sync_view::Group::Deletions);
    if (preview == 3) {
        plan.browse(sync_view::Group::Google);
        const auto& folders = plan.browser.branches.front().children;
        const auto travel = folders.find("Travel");
        if (travel != folders.end()) plan.browser.toggle(travel->second);
    }
}
