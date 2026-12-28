#define WIN32_LEAN_AND_MEAN
#include "surface.h"
#include "version.h"
#include "ui.h"
#include <windowsx.h>
#include <cmath>
#include <map>
#include <tuple>

namespace cloudnav::view {
namespace {
constexpr int FirstButton = 4000, SearchId = 3900;
struct Target { RECT bounds; std::wstring name; Action invoke; };
struct Display {
    HDC buffer = nullptr;
    HBITMAP image = nullptr;
    HGDIOBJ original = nullptr;
    int w = 0, h = 0, offset = 0;
    double zoom = 1;
    HWND edit = nullptr;
    HWND description = nullptr;
    std::wstring visibleText, cue;
    std::function<void(std::wstring)> changed;
    std::vector<HWND> buttons;
    std::vector<Target> targets;
    std::map<std::tuple<int,int,bool>, HFONT> fonts;
    ui::ProviderImages logos;
    bool building = false, keyboard = false, dragging = false;
    HWND hover = nullptr;
    RECT thumb{};
    int travel = 0, range = 0, first = 0, dragStart = 0, dragFirst = 0;
    std::function<void(int)> moveThumb;

    int px(int logical) const { return static_cast<int>(std::lround(zoom * logical)); }
    RECT bounds(Box b) const {
        return {offset + px(b.x), px(b.y), offset + px(b.x+b.w), px(b.y+b.h)};
    }
    HFONT font(int size, int weight, bool icon = false) {
        HFONT& f = fonts[{px(size),weight,icon}];
        if (!f) f = CreateFontW(-px(size),0,0,0,weight,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,ANTIALIASED_QUALITY,DEFAULT_PITCH,
            icon ? L"Segoe Fluent Icons" : L"Segoe UI");
        return f;
    }
    void release() {
        if (buffer) {
            SelectObject(buffer, original);
            DeleteObject(image);
            DeleteDC(buffer);
            buffer = nullptr;
        }
        for (auto& f : fonts) DeleteObject(f.second);
        fonts.clear();
    }
    ~Display() { release(); }
} display;

Gdiplus::Color colorOf(COLORREF c);
void drawText(HDC dc, int x, int center, int width, const std::wstring& label,
              int size, int weight, COLORREF color, Align align, bool icon) {
    if (label.empty() || width <= 0) return;
    // Keep fractional spacing and stroke weights when scaling the reference
    // layout. Use the Windows shaper for fallback fonts and long, elided paths.
    if (size*display.zoom>=13 && label.size()<192 &&
        label.find_first_of(L"\r\n")==label.npos &&
        (icon || std::all_of(label.begin(),label.end(),[](wchar_t ch){return ch<0x2500;}))) {
        using namespace Gdiplus;
        const auto fontName=icon?L"Segoe Fluent Icons":weight==600?L"Segoe UI Semibold":L"Segoe UI";
        const FontFamily family(fontName);
        const int style=weight>=700?FontStyleBold:FontStyleRegular;
        const float em=static_cast<float>(display.zoom*size);
        const auto units=family.GetEmHeight(style);
        const float ascent=units?em*family.GetCellAscent(style)/units:0.0f;
        const float baseline=static_cast<float>(display.px(center))+em*(size>=45?0.40f:0.37f);
        GraphicsPath outline;
        outline.AddString(label.c_str(),static_cast<int>(label.size()),&family,style,em,
            PointF(0,baseline-ascent),StringFormat::GenericTypographic());
        RectF bounds;
        outline.GetBounds(&bounds);
        const float available=static_cast<float>(display.px(width));
        if (bounds.Width>0 && bounds.Width<available+3) {
            const float dx=align==Center?(available-bounds.Width)*0.5f-bounds.X:
                align==Right?available-bounds.Width-bounds.X:0.0f;
            Graphics g(dc);
            g.SetSmoothingMode(SmoothingModeAntiAlias);
            g.TranslateTransform(static_cast<float>(display.px(x))+dx,
                icon?static_cast<float>(display.px(center))-bounds.Y-bounds.Height/2:0.0f);
            SolidBrush brush(colorOf(color));
            g.FillPath(&brush,&outline);
            const BYTE alpha=icon?101:weight>=600?43:color==Muted?81:95;
            Pen edge(Color(alpha,GetRValue(color),GetGValue(color),GetBValue(color)),em*0.018f);
            edge.SetLineJoin(LineJoinRound);
            g.DrawPath(&edge,&outline);
            return;
        }
    }
    const auto old = SelectObject(dc, display.font(size, weight, icon));
    SetTextColor(dc, color);
    const int cy = display.px(center);
    RECT bounds{display.px(x), cy-display.px(size), display.px(x+width), cy+display.px(size)};
    DrawTextW(dc, label.c_str(), static_cast<int>(label.size()), &bounds, DT_SINGLELINE | DT_VCENTER |
              DT_NOPREFIX | (icon ? DT_NOCLIP : DT_END_ELLIPSIS) |
              (align == Center ? DT_CENTER : align == Right ? DT_RIGHT : DT_LEFT));
    SelectObject(dc,old);
}
Gdiplus::Color colorOf(COLORREF c) {
    return Gdiplus::Color(GetRValue(c),GetGValue(c),GetBValue(c));
}
void shape(HDC dc, Gdiplus::GraphicsPath& path, COLORREF fill, COLORREF stroke, int thickness) {
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    if (fill != Clear) {
        Gdiplus::SolidBrush brush(colorOf(fill));
        g.FillPath(&brush,&path);
    }
    if (stroke != Clear) {
        Gdiplus::Pen pen(colorOf(stroke), static_cast<float>((std::max)(1,display.px(thickness))));
        pen.SetLineJoin(Gdiplus::LineJoinRound);
        g.DrawPath(&pen,&path);
    }
}
}

void Canvas::text(int x, int cy, int w, const std::wstring& label, int size, int weight, COLORREF color, Align align) {
    display.visibleText.append(label).append(L"\n");
    drawText(dc,x,cy,w,label,size,weight,color,align,false);
}
void Canvas::paragraph(Box b, const std::wstring& label, int size, COLORREF color) {
    display.visibleText.append(label).append(L"\n");
    RECT bounds{display.px(b.x),display.px(b.y),display.px(b.x+b.w),display.px(b.y+b.h)};
    const auto old = SelectObject(dc,display.font(size,400));
    SetTextColor(dc,color);
    DrawTextW(dc,label.c_str(),static_cast<int>(label.size()),&bounds,DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS | DT_EDITCONTROL);
    SelectObject(dc,old);
}
int Canvas::measure(const std::wstring& label, int size, int weight) {
    auto old = SelectObject(dc,display.font(size,weight));
    SIZE s = {};
    GetTextExtentPoint32W(dc,label.c_str(),static_cast<int>(label.size()),&s);
    SelectObject(dc,old);
    return static_cast<int>(std::ceil(s.cx/scale));
}
void Canvas::glyph(int cx, int cy, wchar_t code, int size, COLORREF color) {
    drawText(dc,cx-size,cy,size*2,std::wstring(1,code),size,400,color,Center,true);
}
void Canvas::rect(Box b, COLORREF fill, COLORREF stroke, int radius, int thickness) {
    if (b.w <= 0 || b.h <= 0) return;
    const int x=display.px(b.x), y=display.px(b.y), w=display.px(b.x+b.w)-x, h=display.px(b.y+b.h)-y;
    const int d=(std::min)({display.px(radius*2),w,h});
    Gdiplus::GraphicsPath p;
    if (d > 1) {
        p.AddArc(x,y,d,d,180,90);
        p.AddArc(x+w-d,y,d,d,270,90);
        p.AddArc(x+w-d,y+h-d,d,d,0,90);
        p.AddArc(x,y+h-d,d,d,90,90);
        p.CloseFigure();
    } else p.AddRectangle(Gdiplus::Rect(x,y,w,h));
    shape(dc,p,fill,stroke,thickness);
}
void Canvas::circle(int cx, int cy, int radius, COLORREF fill, COLORREF stroke, int thickness) {
    Gdiplus::GraphicsPath p;
    const int r=display.px(radius);
    p.AddEllipse(display.px(cx)-r,display.px(cy)-r,r*2,r*2);
    shape(dc,p,fill,stroke,thickness);
}
void Canvas::line(int x, int y, int x2, int y2, COLORREF color, int thickness) {
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::Pen p(colorOf(color),static_cast<float>((std::max)(1,display.px(thickness))));
    p.SetLineCap(Gdiplus::LineCapRound,Gdiplus::LineCapRound,Gdiplus::DashCapRound);
    g.DrawLine(&p,display.px(x),display.px(y),display.px(x2),display.px(y2));
}
void Canvas::logo(Box b, bool oneDrive) {
    // The provider PNGs have different transparent margins. Fit the actual marks.
    auto* image = display.logos.images[oneDrive ? 0 : 1];
    if (!image) return;
    const int sw=oneDrive?144:112, sh=oneDrive?95:103;
    const double ratio=(std::min)(double(b.w)/sw,double(b.h)/sh);
    const int w=static_cast<int>(std::round(sw*ratio)), h=static_cast<int>(std::round(sh*ratio));
    Gdiplus::Graphics g(dc);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    g.DrawImage(image, Gdiplus::Rect(display.px(b.x+(b.w-w)/2), display.px(b.y+(b.h-h)/2),
        display.px(w),display.px(h)),oneDrive?0:8,oneDrive?25:9,sw,sh,Gdiplus::UnitPixel);
}
void Canvas::check(int cx, int cy, int radius, bool solid) {
    circle(cx,cy,radius,solid?Green:White,solid?Clear:Green,2);
    const int r=radius, t=(std::max)(2,r/5);
    line(cx-r*5/10,cy,cx-r/7,cy+r/3,solid?White:Green,t);
    line(cx-r/7,cy+r/3,cx+r/2,cy-r/3,solid?White:Green,t);
}
void Canvas::arrow(int cx, int cy, bool right, int size, COLORREF color) {
    const int r=(right?1:-1)*size/2, t=(std::max)(2,size/9);
    line(cx-r,cy,cx+r,cy,color,t);
    line(cx+r,cy,cx+r-r*2/3,cy-size/4,color,t);
    line(cx+r,cy,cx+r-r*2/3,cy+size/4,color,t);
}
void Canvas::chevron(int cx, int cy, bool down, COLORREF color, int size) {
    const int h=size/2, q=h/2;
    if (down) {
        line(cx-h,cy-q,cx,cy+q,color,3);
        line(cx,cy+q,cx+h,cy-q,color,3);
    } else {
        line(cx-q,cy-h,cx+q,cy,color,3);
        line(cx+q,cy,cx-q,cy+h,color,3);
    }
}
void Canvas::hit(Box b, const std::wstring& label, Action click) {
    if (click) display.targets.push_back({display.bounds(b),label,std::move(click)});
}
void Canvas::button(Box b, const std::wstring& label, Action click, bool primary, bool enabled, wchar_t icon) {
    const auto fg=enabled?(primary?White:Ink):RGB(111,118,129);
    rect(b,enabled?(primary?Blue:White):RGB(234,237,241),enabled?(primary?Blue:Border):RGB(177,187,198),7);
    int size=26;
    const int inset=icon ? 48 : 0;
    while (size>19 && measure(label,size)+inset>b.w-20) --size;
    const int cy=b.y+b.h/2-1;
    if (icon) glyph(b.x+(b.w-measure(label,size)-inset)/2+16,cy,icon,31,fg);
    text(b.x+inset,cy-1,b.w-inset,label,size,400,fg,Center);
    if (enabled) hit(b,label,std::move(click));
}
void Canvas::title(const std::wstring& label) { text(360,125,735,label,48,700); }
bool copyText(HWND owner, const std::wstring& text) {
    const size_t bytes = (text.size()+1)*sizeof(wchar_t);
    HGLOBAL data=GlobalAlloc(GMEM_MOVEABLE,bytes);
    if (!data) return false;
    void* memory=GlobalLock(data);
    if (!memory) { GlobalFree(data); return false; }
    CopyMemory(memory,text.c_str(),bytes);
    GlobalUnlock(data);
    bool ok=false;
    if (OpenClipboard(owner)) {
        ok=EmptyClipboard() && SetClipboardData(CF_UNICODETEXT,data);
        CloseClipboard();
    }
    if (!ok) GlobalFree(data);
    return ok;
}
int popup(HWND window, Box anchor, const std::vector<std::wstring>& labels, int selected) {
    HMENU menu=CreatePopupMenu();
    if (!menu) return -1;
    int i=0;
    for (const auto& label:labels) {
        const UINT flags = (i==selected?MF_CHECKED:0) | (label.empty()?MF_SEPARATOR:MF_STRING);
        AppendMenuW(menu,flags,static_cast<UINT_PTR>(++i),label.c_str());
    }
    const RECT r=display.bounds(anchor);
    POINT p{r.left,r.bottom};
    ClientToScreen(window,&p);
    const int result=TrackPopupMenuEx(menu,TPM_RETURNCMD|TPM_NONOTIFY|TPM_LEFTALIGN|TPM_TOPALIGN,p.x,p.y,window,nullptr);
    DestroyMenu(menu);
    return result-1;
}

namespace {
void contours(Canvas& c) {
    // Smooth elevation lines, anchored above Settings on every monitor.
    using P = Gdiplus::PointF;
    Gdiplus::Graphics g(c.dc);
    g.ScaleTransform(static_cast<float>(c.scale),static_cast<float>(c.scale));
    g.TranslateTransform(0.0f,static_cast<float>(c.height-1024));
    g.SetClip(Gdiplus::Rect(0,566,320,388));
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    auto curve=[&](std::initializer_list<P> points, int alpha) {
        Gdiplus::Pen p(Gdiplus::Color(static_cast<BYTE>(alpha),100,177,247),1.0f);
        g.DrawCurve(&p,points.begin(),static_cast<int>(points.size()),0.47f);
    };
    curve({{-10,645},{35,627},{94,611},{168,645},{199,634},{243,590},{328,570}},64);
    curve({{-8,676},{22,664},{82,636},{177,668},{239,626},{268,600},{323,590}},90);
    curve({{-8,711},{39,693},{74,670},{112,675},{136,698},{128,742},{159,775},{199,798},{254,816},{272,855},{257,881},{208,900},{174,920},{115,908},{85,914},{71,935}},87);
    curve({{-8,736},{27,717},{78,698},{98,710},{108,746},{136,779},{180,806},{230,834},{228,860},{188,880},{152,890},{95,889},{65,901},{34,932}},88);
    curve({{-8,752},{34,728},{69,726},{89,748},{110,782},{171,816},{185,842},{166,867},{75,877},{37,919},{-9,941}},78);
    curve({{-8,774},{22,747},{56,739},{77,752},{100,793},{153,821},{164,845},{142,860},{66,863},{16,912},{-9,920}},82);
    curve({{-8,805},{25,763},{49,757},{64,767},{84,799},{116,823},{109,840},{56,848},{11,893},{-8,901}},101);
    curve({{-8,842},{24,789},{48,792},{51,818},{17,856},{-8,866}},132);
    curve({{331,609},{284,614},{251,649},{217,693},{175,719},{170,742},{207,769},{263,788},{298,832},{332,846}},90);
    curve({{331,630},{296,629},{262,653},{234,701},{200,730},{212,748},{268,767},{305,803},{335,818}},132);
    curve({{331,652},{294,649},{265,678},{259,721},{271,741},{302,755},{335,782}},94);
    curve({{331,672},{304,670},{284,686},{286,717},{329,749}},78);
}
void chrome(Canvas& c, Tab current, const NavigationHandler& navigate) {
    const int width=c.width, height=c.height;
    c.rect({0,0,width,height},current==Tab::Dashboard?RGB(243,247,252):
        current==Tab::Sync?RGB(238,245,254):RGB(240,245,252),Clear,0);
    {
        Gdiplus::Graphics background(c.dc);
        const auto top=display.px(68);
        Gdiplus::LinearGradientBrush sky(Gdiplus::Point(0,top),Gdiplus::Point(0,display.h),
            Gdiplus::Color(229,243,254),Gdiplus::Color(215,236,254));
        background.FillRectangle(&sky,0,top,display.px(320),display.h-top);
    }
    contours(c);
    c.rect({0,0,width,68},RGB(217,237,254),Clear,0);
    c.line(0,68,width,68,RGB(201,226,250));
    if (auto* icon=display.logos.images[2]) {
        Gdiplus::Graphics g(c.dc);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.DrawImage(icon,display.px(28),display.px(1),display.px(72),display.px(72));
    }
    c.text(113,34,350,CLOUDNAV_TITLE,30,600);
    const auto window=c.window;
    const bool maximized=IsZoomed(window)!=FALSE;
    for (int i=0; i<3; ++i) {
        const int x=width-248+i*82;
        const wchar_t symbol=i==0?0xE921:i==1?(maximized?0xE923:0xE922):0xE8BB;
        c.glyph(x+41,32,symbol,19);
        const WPARAM command=i==0?SC_MINIMIZE:i==1?(maximized?SC_RESTORE:SC_MAXIMIZE):SC_CLOSE;
        c.hit({x,0,82,67},i==0?L"Minimize":i==1?(maximized?L"Restore":L"Maximize"):L"Close",
            [window,command]{ PostMessageW(window,WM_SYSCOMMAND,command,0); });
    }
    const wchar_t* labels[]={L"Dashboard",L"Synchronization",L"Personal folders",L"Settings"};
    for (int i=0; i<4; ++i) {
        const auto tab=static_cast<Tab>(i);
        const int y=i==3?height-57:148+69*i;
        const Box box{12,y-(i==3?28:31),298,i==3?57:62};
        if (tab==current) {
            c.rect(box,RGB(207,230,252),Clear,9);
            c.rect({13,y-(i==3?22:25),7,i==3?45:50},RGB(0,108,222),Clear,4);
        }
        if (!i) {
            for (int j=0; j<4; ++j) c.rect({40+16*(j%2),135+16*(j/2),11,11},Clear,Ink,2,2);
        } else c.glyph(54,y,i==1?0xE895:i==2?0xE8B7:0xE713,32);
        c.text(96,y-1,211,labels[i],25,tab==current?600:400);
        c.hit(box,labels[i],[tab,navigate]{navigate(tab);});
    }
}
LRESULT CALLBACK ButtonProc(HWND button,UINT msg,WPARAM w,LPARAM l,UINT_PTR,DWORD_PTR) {
    if (msg==WM_ERASEBKGND) return TRUE; // WM_DRAWITEM supplies the whole background.
    if (msg==WM_MOUSEMOVE && display.hover!=button) {
        display.hover=button;
        TRACKMOUSEEVENT tracking{sizeof(tracking),TME_LEAVE,button,0};
        TrackMouseEvent(&tracking);
        InvalidateRect(button,nullptr,FALSE);
    } else if (msg==WM_MOUSELEAVE) {
        if (display.hover==button) display.hover=nullptr;
        InvalidateRect(button,nullptr,FALSE);
    } else if (msg==WM_LBUTTONDOWN) display.keyboard=false;
    else if (msg==WM_SETCURSOR) { SetCursor(LoadCursorW(nullptr,IDC_HAND)); return TRUE; }
    return DefSubclassProc(button,msg,w,l);
}
void place(HWND h,const RECT& r) {
    RECT old{};
    GetWindowRect(h,&old);
    MapWindowPoints(nullptr,GetParent(h),reinterpret_cast<POINT*>(&old),2);
    if (!EqualRect(&r,&old) || !(GetWindowLongPtrW(h,GWL_STYLE)&WS_VISIBLE))
        SetWindowPos(h,nullptr,r.left,r.top,r.right-r.left,r.bottom-r.top,
            SWP_NOZORDER|SWP_NOACTIVATE|SWP_NOREDRAW|SWP_SHOWWINDOW);
}

// Hit regions are real, named Windows buttons. Render their pixels from the same
// frame as the labels so keyboard, Narrator and pointer input share one layout.
void reconcile(HWND window) {
    auto& d=display;
    // Expose the reading order, including full unclipped paths and progress, to
    // accessibility clients in addition to the individually named controls.
    if (!d.description) d.description=CreateWindowExW(0,L"STATIC",L"",WS_CHILD|WS_VISIBLE|SS_NOPREFIX,
        0,0,0,0,window,reinterpret_cast<HMENU>(static_cast<INT_PTR>(3901)),GetModuleHandleW(nullptr),nullptr);
    if (ui::ControlText(window,3901)!=d.visibleText) SetWindowTextW(d.description,d.visibleText.c_str());
    for (size_t i=0;i<d.targets.size();++i) {
        const auto& t=d.targets[i];
        if (d.buttons.size()<=i) {
            const HWND child=CreateWindowExW(0,L"BUTTON",L"",WS_CHILD|WS_TABSTOP|BS_OWNERDRAW|BS_NOTIFY,
                0,0,0,0,window,reinterpret_cast<HMENU>(FirstButton+i),GetModuleHandleW(nullptr),nullptr);
            SetWindowSubclass(child,ButtonProc,1,0);
            d.buttons.push_back(child);
        }
        const HWND button=d.buttons[i];
        if (ui::ControlText(window,FirstButton+static_cast<int>(i))!=t.name) SetWindowTextW(button,t.name.c_str());
        place(button,t.bounds);
    }
    for (size_t i=d.targets.size();i<d.buttons.size();++i) {
        if (GetWindowLongPtrW(d.buttons[i],GWL_STYLE)&WS_VISIBLE) ShowWindow(d.buttons[i],SW_HIDE);
    }
    if (!d.changed && d.edit && (GetWindowLongPtrW(d.edit,GWL_STYLE)&WS_VISIBLE)) ShowWindow(d.edit,SW_HIDE);
}
}

void Canvas::search(Box b,const std::wstring& value,std::function<void(std::wstring)> changed,const wchar_t* placeholder) {
    auto& d=display;
    if (!d.edit) {
        d.edit=CreateWindowExW(0,L"EDIT",L"",WS_CHILD|WS_TABSTOP|ES_AUTOHSCROLL,
            0,0,0,0,window,reinterpret_cast<HMENU>(static_cast<INT_PTR>(SearchId)),GetModuleHandleW(nullptr),nullptr);
        SendMessageW(d.edit,EM_SETLIMITTEXT,32767,0);
    }
    if (d.cue!=placeholder) {
        d.cue=placeholder;
        SendMessageW(d.edit,EM_SETCUEBANNER,TRUE,reinterpret_cast<LPARAM>(placeholder));
    }
    const bool focus=GetFocus()==d.edit;
    rect(b,White,focus?Blue:Border,8,focus?2:1);
    glyph(b.x+42,b.y+b.h/2,0xE721,31,Muted);
    SendMessageW(d.edit,WM_SETFONT,reinterpret_cast<WPARAM>(d.font(25,400)),FALSE);
    if (ui::ControlText(window,SearchId)!=value) SetWindowTextW(d.edit,value.c_str());
    place(d.edit,d.bounds({b.x+75,b.y+b.h/2-19,b.w-89,36}));
    d.changed=std::move(changed);
}
void Canvas::scrollThumb(Box b,int travel,int range,int first,std::function<void(int)> move) {
    auto& d=display;
    rect(b,d.dragging?Muted:Border,Clear,4);
    d.thumb=d.bounds({b.x-8,b.y,b.w+15,b.h});
    d.travel=d.px(travel);
    d.range=range;
    d.first=first;
    d.moveThumb=std::move(move);
}
void clearActions() {
    display.targets.clear();
    display.changed=nullptr;
    display.moveThumb=nullptr;
}
void paintWindow(HWND owner,HDC dest,Tab current,const NavigationHandler& navigate,const std::function<void(Canvas&)>& content) {
    auto& d=display;
    RECT r{};
    GetClientRect(owner,&r);
    if (r.right<=0 || r.bottom<=0 || d.building) return;
    d.building=true;
    d.logos.Load(GetModuleHandleW(nullptr));
    if (!d.buffer || d.w!=r.right || d.h!=r.bottom) {
        d.release();
        d.w=r.right; d.h=r.bottom;
        d.zoom=(std::min)(d.w/1536.0,d.h/1024.0);
        d.buffer=CreateCompatibleDC(dest);
        d.image=CreateCompatibleBitmap(dest,d.w,d.h);
        d.original=SelectObject(d.buffer,d.image);
        SetBkMode(d.buffer,TRANSPARENT);
    }
    clearActions();
    d.visibleText.clear();
    d.offset=0;
    Canvas c{owner,d.buffer,d.zoom,static_cast<int>(std::lround(d.w/d.zoom)),static_cast<int>(std::lround(d.h/d.zoom))};
    chrome(c,current,navigate);
    d.offset=(d.w-d.px(1536))/2;
    // At other aspect ratios, keep the page centered and its controls undistorted.
    const int saved=SaveDC(d.buffer);
    SetViewportOrgEx(d.buffer,d.offset,0,nullptr);
    c.width=1536;
    content(c);
    RestoreDC(d.buffer,saved);
    if (!IsZoomed(owner)) c.rect({0,0,static_cast<int>(std::lround((d.w-1)/d.zoom)),
        static_cast<int>(std::lround((d.h-1)/d.zoom))},Clear,RGB(191,210,226),14);
    reconcile(owner);
    d.building=false;
    BitBlt(dest,0,0,d.w,d.h,d.buffer,0,0,SRCCOPY);
    for (size_t i=0;i<d.targets.size();++i) InvalidateRect(d.buttons[i],nullptr,FALSE);
    if (d.changed) InvalidateRect(d.edit,nullptr,FALSE);
}

bool surfaceMessage(HWND owner,UINT msg,WPARAM w,LPARAM l,LRESULT& result) {
    auto& d=display;
    switch (msg) {
    case WM_PRINT: {
        // The frame already contains every owner-drawn button. Printing those
        // controls twice can overwrite rows with the default button background.
        if (l&PRF_CLIENT) SendMessageW(owner,WM_PRINTCLIENT,w,PRF_CLIENT);
        if ((l&PRF_CHILDREN) && d.changed && IsWindowVisible(d.edit)) {
            const auto dc=reinterpret_cast<HDC>(w);
            POINT origin{};
            MapWindowPoints(d.edit,owner,&origin,1);
            const int saved=SaveDC(dc);
            OffsetViewportOrgEx(dc,origin.x,origin.y,nullptr);
            SendMessageW(d.edit,WM_PRINTCLIENT,w,PRF_CLIENT|PRF_ERASEBKGND);
            RestoreDC(dc,saved);
        }
        return true;
    }
    case WM_LBUTTONDOWN: {
        const POINT pt{GET_X_LPARAM(l),GET_Y_LPARAM(l)};
        if (!d.moveThumb || !PtInRect(&d.thumb,pt)) return false;
        d.dragStart=pt.y;
        d.dragFirst=d.first;
        SetCapture(owner);
        d.dragging=GetCapture()==owner;
        redraw(owner);
        return true;
    }
    case WM_MOUSEMOVE:
        if (!d.dragging || !d.moveThumb || !d.travel) return false;
        d.moveThumb(std::clamp(d.dragFirst+MulDiv(GET_Y_LPARAM(l)-d.dragStart,d.range,d.travel),0,d.range));
        return true;
    case WM_LBUTTONUP:
        if (!d.dragging) return false;
        ReleaseCapture();
        return true;
    case WM_CAPTURECHANGED:
        if (d.dragging) { d.dragging=false; redraw(owner); }
        return false;
    case WM_DRAWITEM: {
        const auto* item=reinterpret_cast<DRAWITEMSTRUCT*>(l);
        if (!item || item->CtlType!=ODT_BUTTON || item->CtlID<FirstButton) return false;
        const size_t index=item->CtlID-FirstButton;
        if (d.building || index>=d.targets.size()) return true;
        const auto& r=d.targets[index].bounds;
        BitBlt(item->hDC,0,0,r.right-r.left,r.bottom-r.top,d.buffer,r.left,r.top,SRCCOPY);
        const bool pressed=(item->itemState&ODS_SELECTED)!=0;
        if (pressed || d.hover==item->hwndItem) {
            Gdiplus::Graphics g(item->hDC);
            Gdiplus::SolidBrush brush(index==2?Gdiplus::Color(90,250,57,51):
                Gdiplus::Color(static_cast<BYTE>(pressed?35:13),0,99,170));
            g.FillRectangle(&brush,0,0,static_cast<int>(r.right-r.left),static_cast<int>(r.bottom-r.top));
        }
        if (d.keyboard && (item->itemState&ODS_FOCUS)) {
            RECT outline=item->rcItem;
            InflateRect(&outline,-2,-2);
            DrawFocusRect(item->hDC,&outline);
        }
        result=TRUE;
        return true;
    }
    case WM_COMMAND:
        if (d.building) return true;
        if (LOWORD(w)==SearchId && d.changed) {
            if (HIWORD(w)==EN_CHANGE) {
                auto changed=d.changed;
                changed(ui::ControlText(owner,SearchId));
            }
            if (HIWORD(w)==EN_CHANGE || HIWORD(w)==EN_SETFOCUS || HIWORD(w)==EN_KILLFOCUS) redraw(owner);
            return true;
        }
        if (LOWORD(w)>=FirstButton && HIWORD(w)==BN_CLICKED) {
            const size_t i=LOWORD(w)-FirstButton;
            if (i<d.targets.size() && reinterpret_cast<HWND>(l)==d.buttons[i]) {
                // A callback may replace the page or open a nested message loop.
                auto action=d.targets[i].invoke;
                action();
                if (IsWindow(owner)) { redraw(owner); UpdateWindow(owner); }
            }
            return true;
        }
        break;
    case WM_NCHITTEST: {
        POINT p{GET_X_LPARAM(l),GET_Y_LPARAM(l)};
        ScreenToClient(owner,&p);
        if (!IsZoomed(owner)) {
            const int m=(std::max)(4,d.px(6));
            const bool top=p.y<m, bottom=p.y>=d.h-m;
            if (p.x<m) result=top?HTTOPLEFT:bottom?HTBOTTOMLEFT:HTLEFT;
            else if (p.x>=d.w-m) result=top?HTTOPRIGHT:bottom?HTBOTTOMRIGHT:HTRIGHT;
            else if (top||bottom) result=top?HTTOP:HTBOTTOM;
            else result=0;
            if (result) return true;
        }
        result=p.y<d.px(68) && p.x<d.w-d.px(246)?HTCAPTION:HTCLIENT;
        return true;
    }
    case WM_NCCALCSIZE:
        result=0;
        return true;
    case WM_ERASEBKGND:
        result=1;
        return true;
    }
    return false;
}

bool surfaceKey(HWND owner,const MSG& msg) {
    if (msg.message!=WM_KEYDOWN || (msg.hwnd!=owner && !IsChild(owner,msg.hwnd))) return false;
    auto& d=display;
    if (msg.wParam==VK_TAB) {
        d.keyboard=true;
        const auto next=GetNextDlgTabItem(owner,GetFocus(),(GetKeyState(VK_SHIFT)&0x8000)!=0);
        if (next) SetFocus(next);
        return true;
    }
    if (msg.wParam=='F' && GetKeyState(VK_CONTROL)<0 && d.changed) {
        SetFocus(d.edit);
        SendMessageW(d.edit,EM_SETSEL,0,-1);
        return true;
    }
    if (msg.hwnd==d.edit && msg.wParam!=VK_ESCAPE) return false;
    if (msg.wParam==VK_RETURN && msg.hwnd!=owner) {
        SendMessageW(msg.hwnd,BM_CLICK,0,0);
        return true;
    }
    if (msg.hwnd!=owner && (msg.wParam==VK_ESCAPE || (msg.wParam>=VK_PRIOR && msg.wParam<=VK_DOWN))) {
        SendMessageW(owner,WM_KEYDOWN,msg.wParam,msg.lParam);
        return true;
    }
    return false;
}
} // namespace cloudnav::view
