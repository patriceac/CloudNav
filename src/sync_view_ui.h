#pragma once

#include "surface.h"
#include "migration_report.h"
#include "sync_view.h"
#include <commctrl.h>

namespace cloudnav::sync_view {

using namespace view;

inline void FileIcon(Canvas& c, int x, int y, const std::string& path) {
    const auto dot = path.rfind('.');
    auto ext = dot == std::string::npos ? std::string() : path.substr(dot + 1);
    for (auto& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (ext == "xlsx" || ext == "xls" || ext == "docx" || ext == "doc") {
        const bool excel = ext[0] == 'x';
        const auto color = excel ? RGB(14,124,66) : RGB(4,84,177);
        c.rect({x-14, y-21, 37, 42}, color, Clear, 3);
        c.rect({x-14, y-21, 37, 14}, excel ? RGB(34,179,112) : RGB(60,158,240), Clear, 3);
        c.rect({x+5,y-7,18,14},excel ? RGB(16,117,62) : RGB(37,111,205),Clear,0);
        c.rect({x+5,y+7,18,13},excel ? RGB(6,89,45) : RGB(11,82,168),Clear,0);
        if (excel) c.rect({x+6,y-21,16,14},RGB(26,149,84),Clear,3);
        c.rect({x-24, y-14, 29, 28}, excel ? RGB(7,103,54) : RGB(0,69,154), Clear, 3);
        c.text(x-24, y, 29, excel ? L"X" : L"W", 21, 700, White, Center);
    } else if (ext == "jpg" || ext == "png" || ext == "jpeg" || ext == "webp") {
        const auto gray = RGB(137,151,166);
        c.rect({x-20,y-20,40,40},White,gray,4,2);
        c.circle(x+8,y-9,4,RGB(127,175,205));
        for (int i=-14; i<=14; ++i) {
            const int peak = (std::min)(-7+std::abs(i+7),1+std::abs(i-8));
            c.line(x+i,y+peak,x+i,y+13,RGB(49,153,220),2);
        }
    } else if (ext == "pdf") {
        const auto red = RGB(211,14,14);
        c.rect({x-19,y-21,38,42},White,red,3,2);
        c.rect({x+6,y-23,15,14},White,Clear,0);
        c.line(x+6,y-21,x+19,y-9,red,2);
        c.line(x+6,y-21,x+6,y-9,red,2);
        c.line(x+6,y-9,x+19,y-9,red,2);
        constexpr POINT stroke[] = {{-3,-9},{-4,-6},{1,1},{5,5},{10,7},{11,5},{8,4},{0,5},
            {-8,8},{-11,12},{-8,12},{-3,6},{0,-4},{-1,-9},{-3,-9}};
        for (size_t i=1;i<ARRAYSIZE(stroke);++i)
            c.line(x+stroke[i-1].x,y+stroke[i-1].y,x+stroke[i].x,y+stroke[i].y,red,2);
    } else c.glyph(x,y,0xe7c3,36,Muted);
}

inline std::wstring ActionText(const SyncRow& row, bool shortLabel) {
    if (row.action == SyncAction::ToOneDrive || row.action == SyncAction::ToGoogle) {
        if (row.editDeleteConflict) return L"Restore edited version";
        const bool update = row.category == '*';
        if (shortLabel) return update ? L"Update" : L"Copy";
        return std::wstring(update ? L"Update on " : L"Copy to ") +
            (row.action == SyncAction::ToGoogle ? L"Google Drive" : L"OneDrive");
    }
    if (row.action == SyncAction::KeepBoth) return L"Keep both versions";
    if (row.action == SyncAction::Ignored) return L"Ignored";
    if (row.action == SyncAction::DeleteGoogle) return L"Archive on Google Drive";
    if (row.action == SyncAction::DeleteOneDrive) return L"Archive on OneDrive";
    if (row.action == SyncAction::MoveGoogle) return L"Move on Google Drive";
    if (row.action == SyncAction::MoveOneDrive) return L"Move on OneDrive";
    return SyncActionLabel(row.action);
}

inline void GroupIcon(Canvas& c, Group group, int x, int y) {
    constexpr auto amber = RGB(227,139,0);
    if (group == Group::OneDrive || group == Group::Google) c.arrow(x,y,group == Group::Google,43);
    else if (group == Group::Deletions) {
        c.rect({x-18,y-9,36,27},Clear,amber,3,3);
        c.rect({x-22,y-17,44,10},RGB(255,250,242),amber,3,3);
        c.line(x-6,y+2,x+6,y+2,amber,3);
    } else if (group == Group::Conflicts) {
        c.line(x,y+21,x,y,amber,4);
        for (int d : {-1,1}) {
            c.line(x,y,x+d*19,y-18,amber,4);
            c.line(x+d*19,y-18,x+d*19,y-8,amber,4);
            c.line(x+d*19,y-18,x+d*9,y-18,amber,4);
        }
    } else c.glyph(x,y,group == Group::Moves ? 0xe8de : 0xe7ba,38,group == Group::Moves ? Blue : amber);
}

struct PlanView {
    HWND owner;
    const SyncAnalysis& analysis;
    const std::vector<SyncRow>& rows;
    const bool& busy;
    Summary summary;
    Browser browser;
    bool browsing = false;
    int capacity = 9;

    void reset() {
        browsing = false;
        browser = {};
        summary = Summary(analysis, rows);
    }
    void browse(Group group) {
        if (busy) return;
        browsing = true;
        browser = {};
        browser.group = group;
        browser.rebuild(rows);
        redraw(owner);
    }
    void scroll(int delta) {
        browser.top = std::clamp(browser.top + delta, 0, (std::max)(0, static_cast<int>(browser.visible.size()) - capacity));
        redraw(owner);
    }
    void selectGroup(Box box) {
        if (busy) return;
        std::vector<std::wstring> labels;
        std::vector<Group> groups{Group::Changes, Group::All, Group::OnlyOneDrive, Group::OnlyGoogle, Group::Different, Group::Identical};
        groups.insert(groups.end(), summary.groups.begin(), summary.groups.end());
        for (auto group : groups) labels.emplace_back(Label(group));
        const int choice = popup(owner, box, labels);
        if (choice >= 0) browse(groups[choice]);
    }
    std::wstring fileSize(const SyncRow& row) const {
        if (row.bytes || row.action == SyncAction::ToOneDrive || row.action == SyncAction::ToGoogle) return Size(row.bytes);
        const auto od = analysis.oneDrive.find(row.path);
        if (od != analysis.oneDrive.end()) return Size(od->second.size);
        const auto gd = analysis.google.find(row.path);
        return gd != analysis.google.end() ? Size(gd->second.size) : L"—";
    }
    void inspect(size_t index) const {
        if (busy || index >= rows.size()) return;
        const auto& row = rows[index];
        const auto path = Wide(row.path);
        std::wstring details = std::wstring(AnalysisCategory(row.category)) + L"  ·  " + fileSize(row);
        if (row.action == SyncAction::Ignored) {
            if (const auto* reason = FindIgnoredGooglePath(analysis.ignoredGooglePaths, row.path)) details = Wide(reason->reason);
        } else if (row.action == SyncAction::Blocked) {
            details = analysis.complete ? L"Ambiguous name, path collision or unverified move." :
                L"The analysis is incomplete. Analyze both accounts again before transferring files.";
        } else if (row.editDeleteConflict) {
            details = L"One copy was edited and the other was deleted. Restore the edited file on both accounts.";
        }
        details += L"\r\n\r\n" + path;
        const TASKDIALOG_BUTTON buttons[] = {{IDYES,L"Copy path"}, {IDCANCEL,L"Close"}};
        TASKDIALOGCONFIG dialog = {sizeof(dialog)};
        dialog.hwndParent = owner;
        dialog.dwFlags = TDF_POSITION_RELATIVE_TO_WINDOW | TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
        dialog.pszWindowTitle = L"CloudNav";
        dialog.pszMainInstruction = SyncActionLabel(row.action);
        dialog.pszContent = details.c_str();
        dialog.cButtons = ARRAYSIZE(buttons);
        dialog.pButtons = buttons;
        dialog.nDefaultButton = IDCANCEL;
        int answer = 0;
        if (SUCCEEDED(TaskDialogIndirect(&dialog,&answer,nullptr,nullptr)) && answer == IDYES && !copyText(owner,path))
            MessageBoxW(owner,L"The clipboard is unavailable.",L"CloudNav",MB_OK | MB_ICONWARNING);
    }
    void file(Canvas& c, size_t index, int y, int indent, bool compact) {
        const auto& row = rows[index];
        const auto path = Wide(row.path);
        const int dx = c.width - 1536, x = compact ? 413 : 442 + indent;
        const int action = (compact ? 785 : 1008) + dx;
        FileIcon(c,x,y,row.path);
        const auto label = !compact && browser.tree() ? path.substr(path.find_last_of(L'/')+1) : path;
        c.text(x+(compact ? 46 : 49),y-1,action-x-76,label,compact?26:27);
        const auto group = Classify(row);
        if (group == Group::All) c.glyph(action,y,0xe73e,23,Muted);
        else if (group == Group::Google || group == Group::OneDrive) c.arrow(action,y,group == Group::Google,compact ? 32 : 29);
        else GroupIcon(c,group,action,y);
        const bool shortLabel = !compact && (browser.group == Group::Google || browser.group == Group::OneDrive);
        c.text(action+(compact ? 38 : 43),y-1,(compact ? 443 : 271),ActionText(row,shortLabel),compact || shortLabel ? 26 : 23);
        c.text(1256+dx,y-1,compact ? 138 : 217,fileSize(row),26,400,Ink,Center);
        if (compact) c.chevron(1466+dx,y);
        c.hit({362,y-(compact ? 35 : 30),c.width-418,compact ? 70 : 60},path,[this,index]{ inspect(index); });
    }
    void compactTable(Canvas& c) {
        const int w = c.width-393, dx = c.width-1536;
        const int count = static_cast<int>(summary.first.size());
        c.rect({360,599,w,73+(std::max)(count,1)*70});
        c.rect({361,600,w-2,62},RGB(237,241,247),Clear,9);
        c.rect({361,648,w-2,14},RGB(237,241,247),Clear,0);
        c.text(388,628,360,L"File",26,400,Muted);
        c.text(766+dx,628,460,L"Planned action",26,400,Muted);
        c.text(1294+dx,628,140,L"Size",26,400,Muted);
        c.line(360,662,c.width-34,662,Border);
        for (int i=0; i<count; ++i) {
            if (i) c.line(382,666+i*70,c.width-53,666+i*70);
            file(c,summary.first[i],697+i*70,0,true);
        }
        if (!count) c.text(389,700,w-56,L"No file changes for this direction.",26,400,Muted);
    }
    void groups(Canvas& c) {
        const int count = static_cast<int>(summary.groups.size());
        if (!count) return;
        const int rowHeight = (std::min)(94,(c.height-648)/count), w = c.width - 393;
        constexpr const wchar_t* descriptions[] = {L"Resolve before syncing", L"Keep both versions",
            L"Archive before removal", L"Verify the new path before removal", L"Copy or update",
            L"Copy or update", L"Duplicate Google Drive paths"};
        c.rect({359,531,w,rowHeight*count});
        for (int i=0; i<count; ++i) {
            const auto group = summary.groups[i];
            const int y = 531+i*rowHeight, center = y + rowHeight/2 - (rowHeight==94?2*i:0);
            if (group == Group::Conflicts || group == Group::Deletions || group == Group::Blocked || group == Group::Ignored)
                c.rect({360,y+1,w-2,rowHeight-1},RGB(255,250,242),Clear,(i == 0 || i == count-1) ? 9 : 0);
            if (i) c.line(376,y,c.width-51,y);
            GroupIcon(c,group,416,center);
            const auto description = group == Group::Conflicts && summary.restores ?
                L"Preserve edited files and keep conflicting versions" : descriptions[static_cast<size_t>(group)];
            const bool tight = rowHeight < 68;
            c.text(472,center-(tight ? 0 : 15),tight ? 265 : 640,Label(group),tight ? 26 : 30,700);
            c.text(tight ? 749 : 473,center+(tight ? 0 : 18),w-(tight ? 595 : 346),description,tight ? 21 : 24,400,Muted);
            c.text(c.width-349,center-1,227,Files(summary.count(group)),29,700,Ink,Right);
            c.chevron(c.width-64,center);
            c.hit({360,y,w-2,rowHeight},Label(group),[this,group]{ browse(group); });
        }
        const int bottom = 531+rowHeight*count+44;
        c.text(c.width-302,bottom-1,240,L"Browse all changes",26,400,Blue,Right);
        c.chevron(c.width-40,bottom,false,Blue);
        c.hit({c.width-312,bottom-27,285,54},L"Browse all changes",[this]{ browse(Group::Changes); });
    }
    void overview(Canvas& c) {
        const bool large = summary.large();
        const int y = large ? 486 : 551;
        c.text(360,y-2,355,L"Planned changes",37,700);
        if (!large) c.chevron(683,y,true);
        const Box box{360,y-29,360,58};
        c.hit(box,L"Planned changes",[this,box]{selectGroup(box);});
        c.text(c.width-233,y+2,171,L"View history",26,400,Blue,Right);
        c.chevron(c.width-41,y+2,false,Blue);
        c.hit({c.width-231,y-28,204,56},L"View history",[this]{openHistory(owner);});
        if (large) groups(c); else compactTable(c);
    }
    void detail(Canvas& c) {
        const Box back{c.width-318,101,288,54};
        c.rect(back,White,Border,8);
        c.arrow(back.x+40,128,false,30);
        c.text(back.x+65,126,204,L"Back to summary",26,400,Ink,Center);
        c.hit(back,L"Back to summary",[this]{ browsing = false; redraw(owner); });
        const auto group = browser.group;
        const bool provider = group == Group::Google || group == Group::OneDrive;
        if (provider) c.logo({357,209,51,46},group == Group::OneDrive);
        const int titleX = provider ? 428 : 355;
        const int width = c.measure(Label(group),36,700);
        c.text(titleX,232,width+12,Label(group),37,700);
        c.text(titleX+width+31,234,345,Files(browser.count()),30,400,Muted);
        const Box scope{355,199,titleX+width-335,68};
        c.hit(scope,Label(group),[this,scope]{selectGroup(scope);});
        const auto grouping = browser.tree() ? L"Grouped by folder" : browser.query.empty() ? L"Flat list" : L"Search results";
        c.glyph(c.width-274,233,0xe8b7,32,Muted);
        c.text(c.width-244,233,212,grouping,25,400,Muted);
        if (browser.query.empty()) c.hit({c.width-303,206,270,54},grouping,[this]{
            if (busy || !browsing) return;
            browser.grouped = !browser.grouped; browser.rebuild(rows); redraw(owner);
        });
        c.search({352,287,c.width-746,55},browser.query,[this](std::wstring value) {
            if (busy || !browsing || value == browser.query) return;
            browser.query = std::move(value); browser.rebuild(rows); redraw(owner);
        });
        const Box filterBox{c.width-374,287,343,55};
        static const std::vector<std::wstring> filters {L"All actions", L"Copy", L"Update", L"Deletions",
            L"Conflicts", L"Moves", L"Keep", L"Ignored", L"Blocked"};
        c.rect(filterBox);
        c.glyph(filterBox.x+44,315,0xe71c,28,Muted);
        c.text(filterBox.x+81,312,213,filters[static_cast<size_t>(browser.filter)]);
        c.chevron(c.width-60,315,true);
        c.hit(filterBox,L"All actions",[this,filterBox]{
            if (busy || !browsing) return;
            const int selected = popup(owner,filterBox,filters,static_cast<int>(browser.filter));
            if (selected < 0 || busy || !browsing) return;
            browser.filter = static_cast<Filter>(selected); browser.rebuild(rows); redraw(owner);
        });
        const int widthList = c.width-383;
        c.rect({352,376,widthList,c.height-398});
        c.rect({353,377,widthList-2,61},RGB(234,239,247),Clear,9);
        c.rect({353,430,widthList-2,8},RGB(234,239,247),Clear,0);
        c.text(382,404,380,L"Name",26,400,Muted);
        c.text(c.width-533,404,215,L"Action",26,400,Muted);
        c.text(c.width-206,404,145,L"Size",26,400,Muted);
        const int total = static_cast<int>(browser.visible.size());
        capacity = (c.height-460)/62;
        browser.top = (std::min)(browser.top,(std::max)(0,total-capacity));
        if (!total) c.text(382,479,widthList-60,L"No matching files.",26,400,Muted);
        for (int i=0; i<capacity && i+browser.top<total; ++i) {
            const auto item = browser.visible[i+browser.top];
            const int y = 469+i*62, indent = (std::min)(item.depth,9)*35;
            const Box b{353,y-31,widthList-24,62};
            if (item.folder) {
                const auto& node = browser.branches[item.index];
                if (node.expanded) c.rect({353,y-31,widthList-2,62},RGB(209,231,255),Clear,0);
                c.chevron(389+indent,y,node.expanded);
                c.rect({425+indent,y-16,16,10},RGB(250,173,10),Clear,3);
                c.rect({425+indent,y-11,36,25},RGB(255,213,48),RGB(239,162,9),3);
                const auto name = Wide(node.name);
                const int nameWidth = (std::min)(c.width-705-indent,c.measure(name,27,700)+3);
                c.text(488+indent,y-2,nameWidth,name,27,700);
                c.text(506+indent+nameWidth,y-2,176,Files(node.count),25,400,Muted);
                c.hit(b,name,[this,item]{
                    if (busy || !browsing || item.index >= browser.branches.size()) return;
                    browser.toggle(item.index); redraw(owner);
                });
            } else file(c,item.index,y-3,indent,false);
            c.line(353,y-31,c.width-32,y-31);
        }
        if (total) c.line(353,438+62*(std::min)(capacity,total),c.width-32,438+62*(std::min)(capacity,total));
        if (total > capacity) {
            const int track = c.height-480, thumb = (std::max)(36,track*capacity/total);
            const int offset = MulDiv(browser.top,track-thumb,total-capacity);
            c.scrollThumb({c.width-46,448+offset,8,thumb},track-thumb,total-capacity,browser.top,
                [this](int first){scroll(first-browser.top);});
            c.hit({c.width-54,438,21,offset+10},L"Previous files",[this]{scroll(-capacity);});
            c.hit({c.width-54,448+offset+thumb,21,track-offset-thumb+10},L"Next files",[this]{scroll(capacity);});
        }
    }
};

} // namespace cloudnav::sync_view
