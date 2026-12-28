// Read-only view shared by scheduled jobs and syncs owned by another window.
constexpr COLORREF Amber=RGB(160,77,0);
constexpr std::uint64_t Second=10000000ULL;

std::wstring LocalClock(std::uint64_t ticks, bool seconds=false, std::uint64_t relativeTo=0) {
    const auto local=[](std::uint64_t time) {
        const FILETIME ft{static_cast<DWORD>(time),static_cast<DWORD>(time>>32)};
        SYSTEMTIME utc{}, value{};
        FileTimeToSystemTime(&ft,&utc);
        SystemTimeToTzSpecificLocalTime(nullptr,&utc,&value);
        return value;
    };
    const auto t=local(ticks);
    wchar_t time[16]{}, day[24]{};
    swprintf_s(time,L"%02u:%02u:%02u",t.wHour,t.wMinute,t.wSecond);
    if (!seconds) time[5]=0;
    if (relativeTo && (t.wDay!=local(relativeTo).wDay || t.wMonth!=local(relativeTo).wMonth))
        GetDateFormatEx(L"en-GB",0,&t,L"d MMM ",day,ARRAYSIZE(day),nullptr);
    return std::wstring(day)+time;
}

std::wstring TimeSpan(std::uint64_t seconds) {
    if (seconds<60) return std::to_wstring(seconds)+L" s";
    const auto minutes=seconds/60;
    if (minutes<60) return std::to_wstring(minutes)+L" min";
    return std::to_wstring(minutes/60)+L" h"+(minutes%60?L" "+std::to_wstring(minutes%60)+L" min":L"");
}

std::wstring StageName(int stage) {
    switch (stage) {
    case 0: return L"Comparing files";
    case 1: return L"Checking recovery archives";
    case 2: return L"Transferring changes";
    case 3: return L"Verifying and saving history";
    default: return L"Waiting for progress";
    }
}

std::uint64_t EstimatedEnd(const cloudnav::DashboardActivity& a) {
    if (a.stale || !a.updated || !(a.eta>0 && a.eta<365*86400)) return 0;
    return a.updated+static_cast<std::uint64_t>(a.eta*Second);
}

void DrawEta(Canvas& c, const cloudnav::DashboardActivity& a) {
    if (!a.retryReason.empty()) {
        c.text(1107,238,366,a.retryReason,26,700,Amber,Right);
        c.text(1100,278,373,cloudnav::RetryCountdown(a.retrySeconds),26,400,Muted,Right);
        return;
    }
    const auto end=EstimatedEnd(a);
    const auto color=a.deadline && end>a.deadline ? Amber : Blue;
    const auto label=end ? L"ETA: "+LocalClock(end,false,a.updated) : a.stale || a.idleSeconds>=15 ? L"ETA unavailable" : L"Estimating…";
    const int size=c.measure(label,36,700)>350?28:36;
    c.text(1107,238,366,label,size,700,color,Right);
    if (end) {
        const auto secs=static_cast<std::uint64_t>(a.eta);
        const auto remaining=TimeSpan(secs<60 ? (std::max)(1ULL,secs) : (secs+30)/60*60);
        c.text(1100,278,373,L"About "+remaining+L" left",26,400,Muted,Right);
    }
}

std::wstring LiveNumber(std::uint64_t n) {
    auto number=std::to_wstring(n);
    for (int i=static_cast<int>(number.size())-3; i>0; i-=3) number.insert(i,L",");
    return number;
}

void LiveSync(Canvas& c) {
    const auto& a=g_activity;
    const bool live=!a.stale && a.updated;
    c.title(L"Synchronization");
    const std::wstring status=live?L"Live   ·   Updated just now":a.stale?L"Waiting for an update":L"Connecting to sync…";
    c.circle(1477-c.measure(status,25),129,9,live?Green:Amber);
    c.text(1040,127,461,status,25,400,Muted,Right);
    c.rect({359,187,1143,305});
    c.glyph(422,249,0xE895,56,Blue);
    c.text(475,237,620,a.manual?(a.mode==2?L"Manual sync in progress":L"Copy in progress"):L"Scheduled sync in progress",37,700);
    std::wstring subtitle=StageName(a.stage);
    if (a.started) {
        subtitle=L"Started at "+LocalClock(a.started,true);
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        const auto now=g_demoMode?a.updated:(static_cast<std::uint64_t>(ft.dwHighDateTime)<<32)|ft.dwLowDateTime;
        if (now>=a.started) subtitle+=L"   ·   "+TimeSpan((now-a.started)/Second)+L" elapsed";
    }
    c.text(476,279,620,subtitle,25,400,Muted);
    DrawEta(c,a);
    c.line(382,327,1481,327);
    for (bool od : {true,false}) {
        const int x=od?526:1260;
        const bool ready=od?a.oneDriveReady:a.googleReady;
        c.logo(od?Box{405,371,96,64}:Box{1155,365,77,70},od);
        c.text(x,385,235,od?L"OneDrive":L"Google Drive",32,700);
        c.circle(x+3,424,7,ready?Green:Amber);
        c.text(x+20,422,210,ready?L"Connected":L"Checking…",26,400,Muted);
    }
    if (a.mode==2) { c.arrow(819,400,false,29); c.arrow(832,413,true,29); }
    else c.arrow(826,406,a.mode==0,31);
    c.text(875,405,238,a.mode==2?L"Two-way sync":a.mode==0?L"To Google Drive":L"To OneDrive");
    c.text(359,547,378,L"Progress",37,700);
    if (a.deadline && EstimatedEnd(a)>a.deadline)
        c.text(625,549,875,L"This step may exceed the Windows time limit at "+LocalClock(a.deadline,true)+L".",24,600,Amber,Right);
    c.rect({359,591,1143,379});
    const wchar_t* labels[]={L"Compare files",L"Check recovery archives",L"Transfer changes",L"Verify and save history"};
    int y=591;
    for (int i=0;i<4;++i) {
        const bool active=i==a.stage, complete=i<a.stage;
        if (active) c.rect({360,y+1,1141,135},RGB(228,241,255),Clear,i==0||i==3?9:0);
        if (i) c.line(360,y,1501,y);
        const int cy=y+(active?34:39);
        if (complete) c.check(410,cy+1,20,false);
        else if (active) c.glyph(410,cy+10,0xE895,41,Blue);
        else c.circle(411,cy+1,20,Clear,RGB(154,154,154),3);
        const auto label = !active || i!=3 ? labels[i] :
            a.step=="verify" ? L"Verify moved files" : a.step=="remove" ? L"Recheck and retire old copies" :
            a.step=="confirm" ? L"Confirm final cloud inventories" : a.step=="checkpoint" ? L"Save move checkpoint" :
            a.step=="history" ? L"Save verified sync history" : L"Check cloud inventories";
        c.text(464,cy,788,label,31,700);
        c.text(1240,cy,236,active?L"In progress":complete?L"Complete":L"Waiting",active?28:27,active?600:400,active?Blue:Muted,Right);
        if (active) {
            const bool known=a.total && a.percent>=0;
            auto stats=known ? LiveNumber(a.done)+L" of "+LiveNumber(a.total)+
                (i==1 ? L" archive entries checked" : i==3 && a.step=="verify" ? L" file pairs checked" :
                    i==3 ? L" old copies processed" : L" files processed") : std::wstring(label)+L"…";
            if (i==3 && known) {
                if (a.pending) stats+=L" · "+LiveNumber(a.pending)+L" pending";
                if (a.idleSeconds>=15 && a.retryReason.empty()) stats+=L" · No progress for "+TimeSpan(a.idleSeconds);
                else if (a.reused && a.step=="verify") stats+=L" · "+LiveNumber(a.reused)+L" reused";
            } else if ((i==0 || i==3) && (a.oneDriveRead || a.googleRead)) {
                stats=L"Items read · OneDrive "+LiveNumber(a.oneDriveRead)+L" · Google Drive "+LiveNumber(a.googleRead);
            }
            c.text(466,cy+35,920,stats,25,400,Muted);
            if (known) {
                c.text(1370,cy+35,106,!a.percent && a.done ? L"<1%" : std::to_wstring(a.percent)+L"%",24,400,Muted,Right);
                c.rect({466,cy+65,1010,13},RGB(194,214,237),Clear,7);
                c.rect({466,cy+65,(std::max)(a.done?6:0,MulDiv(a.percent,1010,100)),13},RGB(0,120,246),Clear,7);
            } else c.text(466,cy+69,986,a.stale?L"Waiting for a fresh update.":L"Waiting for measured progress.",23,400,Muted);
        }
        y+=active?136:i==0?79:81;
    }
}
