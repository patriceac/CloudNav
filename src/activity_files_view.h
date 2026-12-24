// Per-run file browser. One in-flight query coalesces rapid typing and scrollbar drags.
namespace activity_files {
using namespace cloudnav::activity;
using namespace cloudnav::sync_view;
using cloudnav::ActivityEntry;
constexpr int Preview=6, Row=54;
constexpr const wchar_t* Labels[]={L"All",L"Copied",L"Updated",L"Archived",L"Failed",L"Moved",L"Conflicts",L"Skipped"};
constexpr UINT_PTR ReadTimer=52, ExportTimer=53;
FileQuery query;
FilePage page;
std::future<FilePage> reading;
std::future<bool> exporting;
bool full=false, dirty=false;

int Selected() {
    const auto& entries=g_activity.entries;
    if (!g_history && g_tab!=Tab::Dashboard) return -1;
    const int i=g_expanded==-2 && !g_history && !entries.empty() && !entries.front().success ? 0 : g_expanded;
    return i>=0 && i<static_cast<int>(entries.size()) && entries[i].counts[0] ? i : -1;
}

void Change(size_t first=0) {
    query.offset=first;
    dirty=true;
    redraw(g_window);
}

void Load(const ActivityEntry& item,int limit) {
    if (item.completed!=query.completed || item.account!=query.account) {
        query={};
        query.account=item.account;
        query.completed=item.completed;
        page={};
        Change();
    }
    if (query.limit!=static_cast<size_t>(limit)) {
        query.limit=limit;
        Change((std::min)(query.offset,page.total>query.limit?page.total-query.limit:0));
    }
    if (!dirty || reading.valid()) return;
    dirty=false;
    try {
        reading=std::async(std::launch::async,[request=query] { return ReadFiles(request); });
        SetTimer(g_window,ReadTimer,20,[](HWND owner,UINT,UINT_PTR id,DWORD) {
            if (!reading.valid() || reading.wait_for(std::chrono::seconds(0))!=std::future_status::ready) return;
            KillTimer(owner,id);
            auto result=reading.get();
            if (!dirty) page=std::move(result);
            redraw(owner);
        });
    } catch (...) { page={}; }
}

void Export() {
    if (exporting.valid()) return;
    const auto request=query;
    wchar_t file[MAX_PATH]=L"CloudNav sync.csv";
    OPENFILENAMEW dialog{sizeof(dialog)};
    dialog.hwndOwner=g_window;
    dialog.lpstrFilter=L"CSV files (*.csv)\0*.csv\0";
    dialog.lpstrDefExt=L"csv";
    dialog.lpstrFile=file;
    dialog.nMaxFile=ARRAYSIZE(file);
    dialog.Flags=OFN_OVERWRITEPROMPT|OFN_NOCHANGEDIR|OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameW(&dialog)) return;
    try {
        exporting=std::async(std::launch::async,[request,path=std::filesystem::path(file)] { return ExportFiles(request,path); });
        SetTimer(g_window,ExportTimer,100,[](HWND owner,UINT,UINT_PTR id,DWORD) {
            if (!exporting.valid() || exporting.wait_for(std::chrono::seconds(0))!=std::future_status::ready) return;
            KillTimer(owner,id);
            if (!exporting.get()) MessageBoxW(owner,L"Could not save this CSV file.",L"CloudNav",MB_ICONERROR);
            redraw(owner);
        });
    } catch (...) { MessageBoxW(g_window,L"Could not start the export.",L"CloudNav",MB_ICONERROR); }
}

int Range() { return page.total>query.limit ? static_cast<int>(page.total-query.limit) : 0; }
void Scroll(int delta) {
    const int first=std::clamp(static_cast<int>(query.offset)+delta,0,Range());
    if (static_cast<size_t>(first)!=query.offset) Change(first);
}

std::wstring Summary(const ActivityEntry& item) {
    const auto& n=item.counts;
    if (!n[0]) return item.files;
    const auto failed=n[static_cast<size_t>(FileKind::Failed)];
    if (failed) return Files(n[0])+L" · "+Number(failed)+L" failed";
    if (n[0]>Preview) return Files(n[0]);
    std::wstring result;
    for (size_t i=1;i<n.size();++i) if (n[i]) {
        if (!result.empty()) result+=L" · ";
        std::wstring label=Labels[i];
        label[0]=static_cast<wchar_t>(towlower(label[0]));
        if (n[i]==1 && i==static_cast<size_t>(FileKind::Conflict)) label.pop_back();
        result+=Number(n[i])+L" "+label;
    }
    return result.size()>26 ? Files(n[0]) : result;
}

void RunRow(Canvas& c,int cy,int index,bool expanded) {
    const auto& item=g_activity.entries[index];
    const auto files=Summary(item);
    const auto size=item.size+(item.counts[0] && item.size!=L"—" ? L" transferred" : L"");
    const bool ok=item.success && !item.counts[static_cast<size_t>(FileKind::Failed)];
    if (ok) c.check(408,cy,15,false);
    else c.glyph(408,cy,0xE7BA,32,Amber);
    c.text(453,cy-(g_history?11:1),244,item.title,25);
    if (g_history) c.text(453,cy+15,260,item.when,17,400,Muted);
    c.text(720,cy-1,268,files,c.measure(files,25)>266?21:25);
    c.text(1002,cy-1,g_history?405:281,size,c.measure(size,25)>280?21:25);
    if (!g_history) c.text(1296,cy-1,137,item.time,25);
    c.chevron(1464,cy,expanded);
    c.hit({362,cy-33,1138,66},expanded ? L"Collapse "+item.title : item.title+L" — "+item.when+L" — "+files,
        [index,expanded] {g_expanded=expanded?-1:index; g_technical=false; full=false;});
}

void Toolbar(Canvas& c,int y,const ActivityEntry& item) {
    const bool expanded=full || g_history;
    c.search({386,y+15,expanded?854:690,45},query.search,[](std::wstring text) {
        query.search=std::move(text); Change();
    },L"Search files or folders");
    const int x=expanded?1290:1119;
    c.glyph(x,y+38,0xE896,24,Blue);
    c.text(x+24,y+37,146,exporting.valid()?L"Exporting…":L"Export CSV",23,400,Blue);
    c.hit({x-20,y+10,176,52},L"Export CSV",Export);
    if (!expanded) {
        c.glyph(1339,y+38,0xE8A7,23,Blue);
        c.text(1362,y+37,115,L"View all",23,400,Blue);
        c.hit({1317,y+10,160,52},L"View all",[]{full=true;});
    }
    const auto& counts=page.available?page.counts:item.counts;
    std::vector<std::pair<FileKind,std::wstring>> tabs;
    for (size_t i=0;i<counts.size();++i) if (!i || item.counts[i])
        tabs.emplace_back(static_cast<FileKind>(i),Labels[i]+std::wstring(L" ")+Number(counts[i]));
    int font=22, gap=40;
    const auto width=[&]{int w=0; for (const auto& t:tabs) w+=c.measure(t.second,font,600)+gap+4; return w-gap;};
    if (width()>1080) gap=14;
    while (width()>1080 && font>15) --font;
    int left=396;
    for (const auto& [kind,name]:tabs) {
        const int w=c.measure(name,font,600)+4;
        const bool active=query.filter==kind;
        c.text(left,y+90,w,name,font,active?600:400);
        if (active) c.rect({left-7,y+108,w+14,4},Blue,Clear,2);
        c.hit({left-6,y+67,w+12,44},name,[filter=kind]{query.filter=filter; Change();});
        left+=w+gap;
    }
    c.line(380,y+113,1482,y+113);
}

void Header(Canvas& c,int y,int x,int width,const wchar_t* title,FileSort sort) {
    const bool active=query.sort==sort;
    c.text(x,y,width,title,21,600,active?Blue:Ink);
    if (active) {
        const int cx=x+c.measure(title,21,600)+16, dy=query.descending?4:-4;
        c.line(cx-6,y-dy,cx,y+dy,Blue,2);
        c.line(cx,y+dy,cx+6,y-dy,Blue,2);
    }
    c.hit({x-6,y-22,width,44},std::wstring(L"Sort by ")+title,[sort]{
        query.descending=query.sort==sort && !query.descending;
        query.sort=sort; Change();
    });
}

void FileRow(Canvas& c,int y,const FileDetail& file,bool large) {
    const auto path=Wide(file.path),action=Wide(file.action),size=Size(file.bytes);
    const auto split=path.find_last_of(L"/\\")+1;
    const int ax=large?840:942;
    c.glyph(405,y,0xE7C3,large?24:29);
    c.text(438,y-11,ax-44-438,path.substr(split),large?21:20,600);
    c.text(438,y+12,ax-44-438,split?path.substr(0,split):L"/",large?17:18,400,Muted);
    switch(file.kind) {
    case FileKind::Failed:
        c.circle(ax,y,11,Clear,RGB(195,28,30),2);
        c.line(ax-5,y-5,ax+5,y+5,RGB(195,28,30),2);
        c.line(ax-5,y+5,ax+5,y-5,RGB(195,28,30),2); break;
    case FileKind::Archived: {
        const auto color=large?RGB(91,24,164):RGB(196,121,0);
        c.rect({ax-11,y-6,22,17},Clear,color,2,2);
        c.rect({ax-13,y-10,26,6},White,color,1,2);
        c.line(ax-4,y+2,ax+4,y+2,color,2); break;
    }
    case FileKind::Copied: c.glyph(ax,y,0xE8C8,25,large?Blue:Green); break;
    case FileKind::Updated: c.glyph(ax,y,0xE895,25,Green); break;
    case FileKind::Moved: c.glyph(ax,y,0xE8DE,24,Blue); break;
    default: c.glyph(ax,y,0xE7BA,23,Amber); break;
    }
    c.text(ax+30,y-1,1256-ax,action,large?21:22);
    c.text(1291,y-1,167,size,large?21:22,400,Ink,Right);
    c.hit({386,y-(large?26:34),1076,large?52:68},path+L" — "+action+L" — "+size,[path,action,size]{
        MessageBoxW(g_window,(path+L"\n\n"+action+L"  ·  "+size).c_str(),L"CloudNav — File details",MB_OK);
    });
}

int Height(const ActivityEntry& item) {
    const auto n=item.counts[0];
    return 56+(n>Preview?114+Preview*Row:static_cast<int>(n)*72);
}
void Details(Canvas& c,int y,int index,int height) {
    const auto& item=g_activity.entries[index];
    const bool large=item.counts[0]>Preview;
    const int row=large?Row:72;
    const int bottom=y+height;
    c.rect({362,y,1138,height},RGB(242,246,252),Clear,0);
    c.line(362,y,1500,y);
    Load(item,large?(height-170)/Row:Preview);
    if (large) { Toolbar(c,y,item); y+=114; }
    Header(c,y+23,395,large?430:530,L"File",FileSort::File);
    Header(c,y+23,large?828:930,large?490:390,L"Action",FileSort::Action);
    Header(c,y+23,1347,115,L"Size",FileSort::Size);
    y+=46;
    c.line(380,y,1482,y);
    if (reading.valid() || dirty || !page.available || !page.total)
        c.text(396,y+26,980,reading.valid() || dirty?L"Loading files…":page.available?L"No matching files.":L"File details unavailable.",21,400,Muted);
    else for (size_t i=0;i<page.rows.size();++i) {
        const int cy=y+static_cast<int>(i)*row+row/2;
        FileRow(c,cy,page.rows[i],large);
        c.line(380,cy+row/2,1470,cy+row/2);
    }
    if (Range()>0) {
        const int range=Range(),first=static_cast<int>(query.offset);
        const int track=bottom-y-13,thumb=(std::max)(30,MulDiv(track,static_cast<int>(query.limit),static_cast<int>(page.total)));
        const int offset=MulDiv(first,track-thumb,range);
        c.rect({1480,y+3,8,track},Line,Clear,4);
        c.scrollThumb({1480,y+3+offset,8,thumb},track-thumb,range,first,[](int pos){Change(pos);});
        c.hit({1473,y,21,offset+3},L"Previous files",[]{Scroll(-static_cast<int>(query.limit));});
        c.hit({1473,y+offset+thumb+3,21,track-offset-thumb+3},L"Next files",[]{Scroll(static_cast<int>(query.limit));});
    }
    c.line(362,bottom,1500,bottom);
}

void AllFiles(Canvas& c,int index) {
    const auto& item=g_activity.entries[index];
    c.title(L"Sync files");
    c.button({1220,100,283,57},g_history?L"Sync history":L"Recent activity",[]{full=false; if (g_history) g_expanded=-1;},false,true,0xE72B);
    c.text(364,190,1100,item.title+L"  ·  "+item.when+L"  ·  "+Summary(item),25,400,Muted);
    c.rect({360,224,1142,c.height-270});
    Details(c,233,index,c.height-290);
}
} // namespace activity_files

bool ScrollActivityFiles(int rows) {
    if (activity_files::Selected()<0) return false;
    activity_files::Scroll(rows);
    return true;
}
bool KeyActivityFiles(UINT key) {
    using namespace activity_files;
    if (Selected()<0) return false;
    switch(key) {
    case VK_ESCAPE:
        if (!query.search.empty()) {query.search.clear(); Change();}
        else if (full && !g_history) full=false;
        else {full=false; g_expanded=-1;}
        redraw(g_window); break;
    case VK_NEXT: Scroll(static_cast<int>(query.limit)); break;
    case VK_PRIOR: Scroll(-static_cast<int>(query.limit)); break;
    case VK_UP: Scroll(-1); break;
    case VK_DOWN: Scroll(1); break;
    case VK_HOME: Change(); break;
    case VK_END: Change(Range()); break;
    default: return false;
    }
    return true;
}
