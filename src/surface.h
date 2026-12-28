#pragma once
#include <windows.h>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct CloudFolderHandoff;
namespace cloudnav::view {
struct Box { int x, y, w, h; };
constexpr COLORREF Ink = RGB(4,4,5), Muted = RGB(55,65,81), Blue = RGB(0,103,192),
    Green = RGB(9,148,19), Border = RGB(162,177,197), Line = RGB(213,220,229),
    White = RGB(255,255,255), Tint = RGB(229,242,255), Clear = CLR_INVALID;
enum Align { Left, Center, Right };
using Action = std::function<void()>;
struct Canvas {
    HWND window;
    HDC dc;
    double scale;
    int width, height;   // virtual client dimensions, at least 1536 by 1024
    void text(int x, int cy, int w, const std::wstring& label, int size=26,
        int weight=400, COLORREF color=Ink, Align align=Left);
    void paragraph(Box b, const std::wstring& label, int size, COLORREF color);
    int measure(const std::wstring& label, int size=26, int weight=400);
    void glyph(int cx, int cy, wchar_t code, int size=30, COLORREF color=Ink);
    void rect(Box b, COLORREF fill=White, COLORREF stroke=Border, int radius=10, int thickness=1);
    void line(int x, int y, int x2, int y2, COLORREF color=Line, int thickness=1);
    void circle(int cx, int cy, int radius, COLORREF fill, COLORREF stroke=Clear, int thickness=1);
    void logo(Box b, bool oneDrive);
    void check(int cx, int cy, int radius=27, bool solid=true);
    void arrow(int cx, int cy, bool right, int size=32, COLORREF color=Blue);
    void chevron(int cx, int cy, bool down=false, COLORREF color=Ink, int size=18);
    void hit(Box b, const std::wstring& label, Action click);
    void button(Box b, const std::wstring& label, Action click, bool primary=false,
        bool enabled=true, wchar_t icon=0);
    void search(Box b, const std::wstring& value, std::function<void(std::wstring)> changed,
                const wchar_t* placeholder=L"Search by file name or path");
    void scrollThumb(Box b, int travel, int range, int first, std::function<void(int)> move);
    void title(const std::wstring& label);
};
struct Page {
    virtual ~Page() = default;
    virtual void paint(Canvas&) = 0;
    virtual bool leave() { return true; }
    virtual bool syncing() const { return false; }
    virtual bool close() { return leave(); }
    virtual void scroll(int) {}
    virtual void key(UINT) {}
};
// Returns a zero-based index or -1 on cancel.
int popup(HWND window, Box anchor, const std::vector<std::wstring>& labels, int selected=-1);
bool copyText(HWND owner, const std::wstring& text);
enum class Tab { Dashboard, Sync, Folders, Settings };
using NavigationHandler = std::function<void(Tab)>;
void clearActions();
void paintWindow(HWND owner, HDC dest, Tab current, const NavigationHandler& navigate,
                 const std::function<void(Canvas&)>& content);
bool surfaceMessage(HWND owner, UINT msg, WPARAM w, LPARAM l, LRESULT& result);
bool surfaceKey(HWND owner, const MSG& msg);
void openFolders(HWND owner, const CloudFolderHandoff& handoff);
void openHistory(HWND owner);
void refreshState(HWND owner);
inline void redraw(HWND owner) { InvalidateRect(owner, nullptr, FALSE); }
}
