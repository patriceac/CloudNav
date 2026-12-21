// Dashboard and Settings share the detected PC state owned by CloudNav.cpp.
using namespace cloudnav::view;

void Navigate(Tab target, bool quick = false, const CloudFolderHandoff* handoff = nullptr) {
    if (g_page && !g_page->leave()) return;
    if ((g_clientDownloading || g_clientProcess) && target != g_tab) return;
    if (!handoff) g_handoff.reset();
    g_pendingTab.reset();
    // Keep a request made during initial discovery or the post-sync refresh.
    // Folder redirection in particular needs the newly checked provider roots.
    if ((!g_stateReady || g_stateBusy) && (target==Tab::Folders || target==Tab::Sync)) {
        g_pendingTab=target;
        if (!g_stateBusy) RefreshState();
        return;
    }
    if (target != g_tab || quick || handoff) {
        clearActions();
        g_page.reset();
        g_tab = target;
        if (target == Tab::Sync) {
            g_page = cloudnav::CreateSyncPage(g_window, g_instance, g_demoMode, g_demoMigrationResult,
                                             quick, quick ? 0 : g_syncPreview);
        } else if (target == Tab::Folders) {
            cloudnav::FolderProviders providers;
            providers.oneDriveLabel = g_state.oneDrive.label;
            providers.oneDriveRoot = g_state.oneDrive.path;
            providers.googleDriveRoot = g_state.myDrivePath;
            providers.rootMirrorTaskDetected = g_demoMode || DetectRootMirrorTask();
            providers.preloadDemoPlan = g_demoPlan || (handoff && g_demoMode);
            providers.simulateRepointFailure = g_demoFailure;
            providers.simulateOneDriveBackupActive = g_demoPlan && !g_demoFailure;
            if (handoff) {
                providers.copyCompleted = handoff->copyCompleted;
                providers.copyAccountBinding = handoff->accountBinding;
            }
            g_page = cloudnav::CreateFolderPage(g_window, g_instance, providers, g_demoMode, g_folderPreview);
        }
    }
    g_handoff.reset();
    g_history = false;
    SetFocus(g_window);
    redraw(g_window);
}

void ActivityRows(Canvas& c, int top, int count) {
    const auto& entries = g_activity.entries;
    const int first = g_history ? g_historyOffset : 0;
    const int limit = (std::min)(count, static_cast<int>(entries.size()) - first);
    c.rect({360,top,1142,70*(std::max)(1,limit)+1});
    if (limit <= 0) c.text(395,top+34,1080,g_stateReady ? L"No sync activity yet." : L"Checking this PC…",25,400,Muted);
    for (int i=0; i<limit; ++i) {
        const auto& item = entries[first+i];
        const int cy=top+35+i*68;
        if (i) c.line(380,cy-33,1484,cy-33);
        if (item.success) c.check(410,cy,15,false);
        else c.glyph(410,cy,0xE7BA,30,RGB(177,83,2));
        c.text(454,cy-1,358,item.title);
        c.text(835,cy-1,226,item.files,26,400,item.success?Ink:RGB(155,57,9));
        c.text(1078,cy-1,166,item.size);
        c.text(1268,cy-1,180,item.time);
        c.chevron(1465,cy);
        c.hit({362,cy-34,1138,68},item.title + L" — " + item.when + L" — " + item.files,
            [item] {
                const auto message = item.title + L"\n" + item.when + L"\n\n" + item.status + L"\n" + item.details;
                MessageBoxW(g_window, message.c_str(), L"CloudNav — activity", MB_OK | (item.success?MB_ICONINFORMATION:MB_ICONWARNING));
            });
    }
}
void ScrollHistory(int rows) {
    g_historyOffset=std::clamp(g_historyOffset+rows,0,(std::max)(0,static_cast<int>(g_activity.entries.size())-10));
    redraw(g_window);
}
void History(Canvas& c) {
    c.title(L"Sync history");
    c.button({1220,100,283,57},g_tab==Tab::Dashboard?L"Dashboard":L"Synchronization",
        []{g_history=false;},false,true,0xE72B);
    g_historyOffset=(std::min)(g_historyOffset,(std::max)(0,static_cast<int>(g_activity.entries.size())-10));
    ActivityRows(c,187,10);
    const int total=static_cast<int>(g_activity.entries.size());
    if (total>10) {
        c.text(360,947,535,std::to_wstring(g_historyOffset+1)+L"–"+std::to_wstring(g_historyOffset+10)+
            L" of "+std::to_wstring(total),25,400,Muted);
        c.button({1147,918,180,56},L"Previous",[]{ScrollHistory(-10);},false,g_historyOffset>0);
        c.button({1340,918,162,56},L"Next",[]{ScrollHistory(10);},false,g_historyOffset+10<total);
    }
}

void Dashboard(Canvas& c) {
    const auto& a=g_activity;
    const bool ready=g_stateReady && !ClientBusy();
    const bool connected=a.oneDriveReady && a.googleReady;
    c.title(L"Dashboard");
    c.button({1057,101,216,57},L"Detailed sync",[]{ Navigate(Tab::Sync); },false,ready);
    c.button({1288,101,215,57},L"Sync now",[]{ Navigate(Tab::Sync,true); },true,ready && connected && !a.running,0xE895);
    c.rect({359,187,1143,471});
    std::wstring title, detail;
    if (!g_stateReady || a.running) {
        c.glyph(422,246,0xE895,49,Blue);
        title = a.running ? L"Sync in progress" : L"Checking this PC…";
        detail = a.running ? L"Scheduled two-way sync" : L"Reading accounts and sync history";
        if (!g_stateReady && g_statusIsError) {
            title = L"Unable to check this PC";
            detail = g_status;
        }
    } else if (!connected || a.entries.empty()) {
        c.glyph(422,246,0xE946,52,Blue);
        title = !connected ? L"Connect your accounts" : L"Ready to sync";
        detail = !connected ? L"Open Detailed sync to connect OneDrive and Google Drive." :
                             L"Open Detailed sync to review the first transfer.";
    } else {
        const auto& last=a.entries.front();
        if (last.success) c.check(422,246);
        else c.glyph(422,246,0xE7BA,51,RGB(182,87,0));
        title=last.status;
        detail=last.when+L"  ·  "+(last.success ? last.files+(last.size==L"—"?L"":L" synced  ·  "+last.size) : last.details);
        c.hit({382,200,1097,114},title+L" — "+last.when,[]{openHistory(g_window);});
    }
    c.text(472,238,1008,title,40,700);
    c.text(475,282,1000,detail,c.measure(detail)>996?23:26,400,Muted);
    c.logo({497,340,181,118},true);
    c.logo({1197,326,146,132},false);
    c.text(445,488,284,L"OneDrive",33,700,Ink,Center);
    c.text(1100,488,340,L"Google Drive",33,700,Ink,Center);
    for (int i=0; i<2; ++i) {
        const bool present=i?a.googleReady:a.oneDriveReady;
        const int cx=i?1270:587;
        const std::wstring status=!g_stateReady?L"Checking…":present?L"Connected":L"Not connected";
        const int start=cx-(c.measure(status)+26)/2;
        c.circle(start+7,529,7,present?Green:RGB(148,157,170));
        c.text(start+25,528,233,status,26,400,Muted);
    }
    for (const int left : {713,1001})
        for (int i=0;i<10;++i) c.line(left+i*16,414,left+i*16+8,414,RGB(47,136,250),2);
    c.arrow(926,400,false,51);
    c.arrow(942,426,true,51);
    c.text(767,467,330,L"Two-way sync",27,400,Muted,Center);
    c.line(389,578,1474,578);
    c.glyph(414,614,0xE823,33);
    c.text(452,613,690,a.nextRun);
    const int frequencyWidth=(std::min)(290,c.measure(a.frequency));
    const int calendar=1429-frequencyWidth;
    c.rect({calendar-15,600,30,29},White,Ink,4,2);
    c.line(calendar-8,597,calendar-8,603,Ink,2);
    c.line(calendar+8,597,calendar+8,603,Ink,2);
    c.line(calendar-14,607,calendar+14,607,Ink,2);
    c.circle(calendar+12,623,14,White);
    c.glyph(calendar+12,623,0xE895,22);
    c.text(1155,613,314,a.frequency,26,400,Ink,Right);
    c.text(359,717,765,L"Recent activity",38,700);
    c.text(1301,719,173,L"View history",26,400,Blue,Right);
    c.chevron(1495,720,false,Blue);
    c.hit({1301,692,204,55},L"View history",[]{openHistory(g_window);});
    ActivityRows(c,764,3);
}

void ManageClient(bool one, Box anchor, bool allowed) {
    const auto label=one?L"Uninstall OneDrive…":L"Uninstall Google Drive…";
    HMENU menu=CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu,MF_STRING|(allowed?0:MF_GRAYED),1,label);
    AppendMenuW(menu,MF_STRING,2,L"Personal folders…");
    RECT rect{};
    GetClientRect(g_window,&rect);
    const double scale=(std::min)(rect.right/1536.0,rect.bottom/1024.0);
    POINT p{static_cast<LONG>(rect.right/2+(anchor.x+anchor.w-768)*scale),
            static_cast<LONG>((anchor.y+anchor.h)*scale)};
    ClientToScreen(g_window,&p);
    const int choice=TrackPopupMenuEx(menu,TPM_RETURNCMD|TPM_NONOTIFY|TPM_RIGHTALIGN,p.x,p.y,g_window,nullptr);
    DestroyMenu(menu);
    if (choice==1 && allowed) {
        if (one) UninstallOneDrive(); else UninstallGoogleDrive();
    } else if (choice==2) Navigate(Tab::Folders);
}
void ClientRow(Canvas& c, bool one) {
    const auto client=one?cloudnav::CloudClient::OneDrive:cloudnav::CloudClient::GoogleDrive;
    const auto& info=one?g_state.oneDriveClient:g_state.googleClient;
    const auto& names=one?g_state.oneDrivePersonalFolders:g_state.googlePersonalFolders.names;
    const bool paths=one?!g_state.oneDrive.path.empty():g_state.googleRootsKnown;
    const bool scan=one?g_state.personalFolderScanComplete:g_state.googlePersonalFolders.complete;
    const auto actions=cloudnav::AvailableClientActions(info,paths,scan,!names.empty(),ClientBusy() || !g_stateReady);
    const int cy=one?770:884;
    const std::wstring name=cloudnav::ClientName(client);
    c.logo(one?Box{391,743,82,56}:Box{395,853,70,62},one);
    c.text(507,cy-18,395,name,31,700);
    const std::wstring detail=!g_stateReady?L"Checking this PC…":!info.detectionComplete?L"Installation status unavailable":
        !info.installed?L"Not installed":!names.empty()?L"Installed  ·  Used by "+JoinFolderNames(names):
        !paths || !scan?L"Installed  ·  Folder check unavailable":L"Installed  ·  No personal folders in use";
    const int room=one && info.installed?464:770;
    c.text(507,cy+19,room,detail,c.measure(detail,23)>room?20:23,400,Muted);
    if (info.installed) {
        c.hit({390,cy-47,room+105,94},name+L" — "+detail,[detail,info,paths,scan,names]{
            const std::wstring reason=!names.empty()?L"Move these folders before disabling or uninstalling this client.":
                !paths || !scan?L"CloudNav cannot verify the locations of all six personal folders.":
                info.uninstallExecutable.empty()?L"Uninstaller not found. Use Windows Installed apps.":
                L"Only the six managed personal folders have been checked.";
            MessageBoxW(g_window,(detail+L"\n\n"+reason).c_str(),L"CloudNav — cloud client",MB_OK|MB_ICONINFORMATION);
        });
    }
    if (one && info.installed) {
        const bool enabled=g_stateReady && !ClientBusy() && info.detectionComplete &&
            (!g_state.oneDriveAutoStart || cloudnav::CanDetachOneDrive(true,paths,scan,!names.empty()));
        c.text(987,769,185,L"Start at sign-in",25,400,enabled?Ink:Muted);
        const bool on=g_state.oneDriveAutoStart;
        c.rect({1174,750,80,40},on?(enabled?Blue:Border):White,on?Clear:Border,20,2);
        c.circle(on?1233:1195,770,16,on?White:Muted);
        if (enabled) c.hit({980,737,295,65},L"Start at sign-in",ToggleOneDriveStartup);
    }
    if (info.installed) {
        const Box box{1307,cy-28,177,56};
        c.rect(box,White,Border,7);
        c.text(1338,cy-1,111,L"Manage",25,400,ClientBusy()?Muted:Ink);
        c.chevron(1451,cy,true);
        if (g_stateReady && !ClientBusy())
            c.hit(box,L"Manage "+name,[one,box,actions]{ManageClient(one,box,actions.uninstall);});
    } else {
        const bool cancel=g_clientDownloading && g_activeClient==client;
        c.button({1210,cy-28,274,56},cancel?L"Cancel download":L"Install "+name,
            [client]{InstallClient(client);},false,actions.install || cancel);
    }
}

void Settings(Canvas& c) {
    c.title(L"Settings");
    c.button({1303,101,200,56},L"Refresh",RefreshState,false,!ClientBusy(),0xE895);
    c.rect({359,187,1144,415});
    c.text(390,229,805,L"File Explorer",37,700);
    c.text(390,272,832,VisibilityPending()?L"Applying changes will restart File Explorer.":
        L"Choose what appears in the navigation pane.",24,400,Muted);
    c.button({1243,223,241,57},L"Apply changes",ApplySelections,true,VisibilityPending() && !ClientBusy());
    c.line(387,320,1479,320);
    c.line(387,407,1479,407);
    c.line(387,507,1479,507);
    const bool oneAvailable=cloudnav::IsCloudNavigationAvailable(g_state.oneDriveClient.installed,
        g_state.oneDriveClient.detectionComplete,g_state.oneDrive.detected,g_state.oneDriveFolderAvailable);
    const std::wstring oneLabel=oneAvailable ? cloudnav::ProviderAccountLabel(L"OneDrive",g_state.oneDrive.label):
        !g_state.oneDriveClient.detectionComplete?L"OneDrive (availability unknown)":!g_state.oneDriveClient.installed?
        L"OneDrive (not installed)":!g_state.oneDrive.detected?L"OneDrive (no account connected)":L"OneDrive (folder unavailable)";
    const auto row=[&](int i,int y,Box mark,bool available,const std::wstring& label,const std::wstring& detail){
        const bool enabled=g_stateReady && !ClientBusy() && available;
        c.logo(mark,i==2);
        c.text(483,detail.empty()?y-4:y-20,901,g_stateReady?label:L"Checking this PC…",29,400,enabled?Ink:Muted);
        if (!detail.empty() && g_stateReady) c.text(484,y+14,907,detail,23,400,Muted);
        const bool checked=g_visibility[i];
        c.rect({1421,y-17,34,34},checked?(enabled?Blue:Border):White,checked?Clear:enabled?Muted:Border,5,2);
        if (checked) {
            c.line(1428,y,1435,y+7,White,3);
            c.line(1435,y+7,1448,y-7,White,3);
        }
        if (enabled) c.hit({382,y-42,1090,84},label,[i]{g_visibility[i]=!g_visibility[i];g_status.clear();});
    };
    row(0,362,{397,340,50,46},cloudnav::CanChangeNavigationVisibility(!g_state.myDrivePath.empty(),g_state.myDriveVisible),
        g_state.googleClient.installed?L"Google Drive — My Drive":L"My Drive — local folder",
        g_state.myDrivePath.empty()?L"Connect one Drive account, then refresh.":L"");
    row(1,457,{397,433,50,46},g_state.googleDriveLetter!=0,GoogleDriveLabel(g_state),
        g_state.googleDriveLetter?L"Files stay accessible when the drive is hidden.":GoogleDriveDetail(g_state));
    row(2,550,{392,529,63,42},cloudnav::CanChangeNavigationVisibility(oneAvailable,g_state.oneDrive.visible),
        oneLabel,!oneAvailable && g_state.oneDrive.visible?L"Uncheck to hide this unavailable entry.":L"");
    c.text(360,664,700,L"Cloud clients",39,700);
    c.rect({359,710,1144,236});
    c.line(374,827,1485,827);
    ClientRow(c,true);
    ClientRow(c,false);
    if (!g_status.empty()) c.text(360,982,1144,g_status,22,400,g_statusIsError?RGB(177,42,38):Muted);
}
