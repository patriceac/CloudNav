#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <cwctype>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>
#include "../src/resource.h"
#include "../src/version.h"

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")

namespace {

std::wstring evidenceDirectory;

void Capture(HWND window, const wchar_t* name) {
    RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    RECT rect = {};
    GetWindowRect(window, &rect);
    HDC dc = GetDC(window);
    HDC memory = CreateCompatibleDC(dc);
    HBITMAP bitmap = CreateCompatibleBitmap(dc, rect.right - rect.left, rect.bottom - rect.top);
    HGDIOBJ previous = SelectObject(memory, bitmap);
    const BOOL printed = PrintWindow(window, memory, PW_RENDERFULLCONTENT);
    Gdiplus::Status saved = Gdiplus::GenericError;
    if (printed) {
        const CLSID png = {0x557cf406, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
        Gdiplus::Bitmap image(bitmap, nullptr);
        saved = image.Save((evidenceDirectory + name).c_str(), &png);
    }
    SelectObject(memory, previous);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(window, dc);
    if (!printed || saved != Gdiplus::Ok) throw std::runtime_error("window screenshot failed");
}

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

bool Wait(const std::function<bool()>& condition, ULONGLONG timeoutMilliseconds = 15000) {
    const ULONGLONG deadline = GetTickCount64() + timeoutMilliseconds;
    do {
        MSG message = {};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (condition()) return true;
        Sleep(50);
    } while (GetTickCount64() < deadline);
    return false;
}

class FocusSink {
public:
    FocusSink() {
        WNDCLASSW type = {};
        type.lpfnWndProc = DefWindowProcW;
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = L"CloudNavFocusSink";
        RegisterClassW(&type);
        window_ = CreateWindowExW(WS_EX_TOOLWINDOW, type.lpszClassName, L"Browser sign-in simulation",
            WS_OVERLAPPED | WS_CAPTION | WS_VISIBLE, 40, 40, 300, 90,
            nullptr, nullptr, type.hInstance, nullptr);
        Require(window_ != nullptr, "focus simulation window could not be created");
        ShowWindow(window_, SW_SHOW);
        const HWND foreground = GetForegroundWindow();
        const DWORD currentThread = GetCurrentThreadId();
        const DWORD foregroundThread = foreground ? GetWindowThreadProcessId(foreground, nullptr) : 0;
        const bool attached = foregroundThread && foregroundThread != currentThread &&
            AttachThreadInput(currentThread, foregroundThread, TRUE);
        SetForegroundWindow(window_);
        SetActiveWindow(window_);
        SetFocus(window_);
        if (attached) AttachThreadInput(currentThread, foregroundThread, FALSE);
        Require(Wait([&] { return GetForegroundWindow() == window_; }),
            "focus simulation window did not become foreground");
    }

    ~FocusSink() { if (window_) DestroyWindow(window_); }

private:
    HWND window_ = nullptr;
};

std::wstring Text(HWND window) {
    const LRESULT length = SendMessageW(window, WM_GETTEXTLENGTH, 0, 0);
    std::wstring result(static_cast<size_t>(length) + 1, L'\0');
    const LRESULT copied = SendMessageW(window, WM_GETTEXT, result.size(), reinterpret_cast<LPARAM>(result.data()));
    result.resize(static_cast<size_t>(copied));
    return result;
}

std::wstring Text(HWND dialog, int id) { return Text(GetDlgItem(dialog, id)); }

struct Search {
    DWORD pid;
    const wchar_t* title;
    HWND found = nullptr;
};

BOOL CALLBACK Find(HWND window, LPARAM parameter) {
    auto& search = *reinterpret_cast<Search*>(parameter);
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == search.pid && IsWindowVisible(window) && Text(window) == search.title) {
        search.found = window; return FALSE;
    }
    return TRUE;
}

HWND Window(DWORD pid, const wchar_t* title) {
    Search search{pid, title};
    Require(Wait([&] { EnumWindows(Find, reinterpret_cast<LPARAM>(&search)); return search.found != nullptr; }),
            "expected application dialog did not open");
    return search.found;
}

HWND VisibleWindow(DWORD pid, const wchar_t* title) {
    Search search{pid, title};
    EnumWindows(Find, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

void Click(HWND dialog, int id) {
    HWND control = GetDlgItem(dialog, id);
    Require(control && IsWindowEnabled(control), "expected action is unavailable");
    PostMessageW(dialog, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), reinterpret_cast<LPARAM>(control));
}

constexpr int RenderedText = 3901;

bool Shows(HWND window, const std::wstring& label) {
    return Text(window, RenderedText).find(label) != std::wstring::npos;
}

std::string Diagnostic(const std::wstring& label) {
    std::wstring escaped;
    for (wchar_t ch : label) {
        if (ch == L'\n') { escaped += L"\\n"; continue; }
        if (ch == L'\\' || ch == L'"') escaped += L'\\';
        if (ch >= 32) escaped += ch;
    }
    const int count = static_cast<int>(escaped.size());
    std::string result(WideCharToMultiByte(CP_UTF8, 0, escaped.data(), count, nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_UTF8, 0, escaped.data(), count, result.data(), static_cast<int>(result.size()), nullptr, nullptr);
    return result;
}

[[noreturn]] void Missing(HWND window, std::string reason) {
    if (Text(window) == CLOUDNAV_TITLE L" — visual test") {
        reason += "\\n" + Diagnostic(Text(window, RenderedText));
        try { Capture(window, L"ui-failure.png"); } catch (const std::exception&) {}
    }
    throw std::runtime_error(reason);
}

void Expect(HWND window, const std::wstring& text, ULONGLONG timeout = 15000) {
    if (!Wait([&] { return Shows(window, text); }, timeout))
        Missing(window, "missing page text: " + Diagnostic(text));
}

HWND Button(HWND window, const std::wstring& label) {
    for (HWND button = FindWindowExW(window, nullptr, L"BUTTON", nullptr); button;
         button = FindWindowExW(window, button, L"BUTTON", nullptr)) {
        if (IsWindowVisible(button) && IsWindowEnabled(button) && Text(button) == label) return button;
    }
    return nullptr;
}

HWND ExpectButton(HWND window, const std::wstring& label) {
    HWND found = nullptr;
    if (!Wait([&] { found = Button(window, label); return found != nullptr; }))
        Missing(window, "missing action: " + Diagnostic(label));
    return found;
}

void Press(HWND window, const std::wstring& label) {
    Require(PostMessageW(ExpectButton(window, label), BM_CLICK, 0, 0) != FALSE, "button click failed");
}

// Address only the test process's popup. Do not send desktop-wide keyboard input.
void ChooseMenu(HWND window, int index, bool blocked, const wchar_t* screenshot = nullptr) {
    const auto thread = GetWindowThreadProcessId(window, nullptr);
    GUITHREADINFO info{sizeof(info)};
    Require(Wait([&] { return GetGUIThreadInfo(thread, &info) && info.hwndMenuOwner == window &&
        (info.flags & GUI_POPUPMENUMODE); }), "selection menu did not open");
    HMENU menu = nullptr;
    Require(Wait([&] {
        for (auto h = FindWindowExW(nullptr, nullptr, L"#32768", nullptr); h;
             h = FindWindowExW(nullptr, h, L"#32768", nullptr)) {
            if (GetWindowThreadProcessId(h, nullptr) != thread || !IsWindowVisible(h)) continue;
            menu = reinterpret_cast<HMENU>(SendMessageW(h, MN_GETHMENU, 0, 0));
            if (menu && screenshot) Capture(h, screenshot);
            if (menu) return true;
        }
        return false;
    }), "missing selection menu");
    const int count = GetMenuItemCount(menu);
    Require(index >= 0 && index < count, "missing menu item");
    const auto flags = GetMenuState(menu, index, MF_BYPOSITION);
    if (blocked) {
        PostMessageW(window, WM_KEYDOWN, VK_ESCAPE, 1);
        Require(flags != static_cast<UINT>(-1) && (flags & (MF_DISABLED | MF_GRAYED)),
            "protected client can be uninstalled");
    } else {
        Require(!(flags & (MF_DISABLED | MF_GRAYED | MF_SEPARATOR)), "menu action unavailable");
        const auto highlighted = [&] {
            for (int i = 0; i < count; ++i)
                if (GetMenuState(menu, i, MF_BYPOSITION) & MF_HILITE) return i;
            return -1;
        };
        // A popup can start without a highlighted entry or under the pointer.
        int current = highlighted();
        for (int steps = 0; steps < count && current != index; ++steps) {
            PostMessageW(window, WM_KEYDOWN, VK_DOWN, 1);
            Require(Wait([&] { return highlighted() != current; }, 2000), "menu selection did not advance");
            current = highlighted();
        }
        Require(current == index, "wrong menu item highlighted");
        PostMessageW(window, WM_KEYDOWN, VK_RETURN, 1);
    }
    Require(Wait([&] { return !IsWindow(window) || (GetGUIThreadInfo(thread, &info) && !(info.flags & GUI_POPUPMENUMODE)); }),
        "selection menu did not close");
}

void Choose(HWND window, const std::wstring& label, int index, bool blocked = false) {
    Press(window, label);
    ChooseMenu(window, index, blocked);
}

// Demo windows save their positions too. Restore these preferences after the driver exits.
struct Preference {
    const wchar_t* key;
    const wchar_t* name;
    DWORD value = 0, bytes = sizeof(value);
    bool existed = false;
    Preference(const wchar_t* path, const wchar_t* field) : key(path), name(field) {
        const auto code = RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr, &value, &bytes);
        Require(code == ERROR_SUCCESS || code == ERROR_FILE_NOT_FOUND, "cannot preserve CloudNav preferences");
        existed = code == ERROR_SUCCESS;
    }
    ~Preference() {
        if (existed) RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_DWORD, &value, sizeof(value));
        else RegDeleteKeyValueW(HKEY_CURRENT_USER, key, name);
    }
};

BOOL CALLBACK Bounds(HWND child, LPARAM parameter) {
    auto& valid = *reinterpret_cast<bool*>(parameter);
    if (!IsWindowVisible(child)) return TRUE;
    HWND parent = GetParent(child);
    RECT rect = {}, client = {};
    GetWindowRect(child, &rect);
    MapWindowPoints(nullptr, parent, reinterpret_cast<POINT*>(&rect), 2);
    GetClientRect(parent, &client);
    valid &= rect.left >= 0 && rect.top >= 0 && rect.right <= client.right && rect.bottom <= client.bottom;
    return TRUE;
}

void CheckBounds(HWND dialog) {
    bool valid = true;
    EnumChildWindows(dialog, Bounds, reinterpret_cast<LPARAM>(&valid));
    Require(valid, "a visible control extends outside its parent");
}

class App {
public:
    PROCESS_INFORMATION process = {};
    HWND main = nullptr;
    explicit App(const std::wstring& executable, const wchar_t* args,
                 const wchar_t* title = CLOUDNAV_TITLE L" — visual test") {
        std::wstring command = L"\"" + executable + L"\" " + args;
        std::vector<wchar_t> buffer(command.begin(), command.end());
        buffer.push_back(0);
        STARTUPINFOW startup = {sizeof(startup)};
        Require(CreateProcessW(executable.c_str(), buffer.data(), nullptr, nullptr, FALSE, 0,
                               nullptr, nullptr, &startup, &process) != FALSE, "application launch failed");
        CloseHandle(process.hThread);
        try { main = Window(process.dwProcessId, title); }
        catch (...) {
            TerminateProcess(process.hProcess, 1);
            CloseHandle(process.hProcess);
            throw;
        }
    }
    ~App() {
        DWORD pid = 0;
        if (main && GetWindowThreadProcessId(main, &pid) && pid == process.dwProcessId)
            PostMessageW(main, WM_COMMAND, IDM_TRAY_QUIT, 0);
        if (WaitForSingleObject(process.hProcess, 3000) != WAIT_OBJECT_0) TerminateProcess(process.hProcess, 1);
        CloseHandle(process.hProcess);
    }
};

void RunScreens(const std::wstring& executable) {
    struct Screen { const wchar_t* name; const wchar_t* anchor; const wchar_t* png; };
    const Screen screens[] = {
        {L"dashboard", L"Last sync successful", L"01-Dashboard.png"},
        {L"sync", L"Trip plan.pdf", L"02-Synchronization.png"},
        {L"summary", L"12,480 changes", L"02a-Sync-summary.png"},
        {L"files", L"Itinerary.pdf", L"02b-Sync-files.png"},
        {L"folders", L"1 pending change", L"03-Personal-folders.png"},
        {L"settings", L"Cloud clients", L"04-Settings.png"},
        {L"error", L"Google Drive authorization expired.", L"07-Dashboard-actionable-error.png"},
        {L"review", L"Deletions pending review", L"10-Dashboard-review.png"},
        {L"live", L"328 of 820 archive entries checked", L"08-Synchronization-ETA.png"}
    };
    for (const auto& screen : screens) {
        App app(executable, (std::wstring(L"--demo-screen ") + screen.name).c_str());
        Expect(app.main, screen.anchor);
        Require(Shows(app.main,CLOUDNAV_TITLE),"visible title is missing the current version");
        CheckBounds(app.main);
        Capture(app.main, screen.png);
        if (std::wstring(screen.name)==L"review") {
            Press(app.main,L"Review deletions");
            Expect(app.main,L"0 selected");
            Press(app.main,L"Select node_modules");
            ExpectButton(app.main,L"Approve 40,468 & sync");
            Expect(app.main,L"319 pending");
            CheckBounds(app.main);
            Capture(app.main,L"11-Review-deletions.png");
            Press(app.main,L"Approve 40,468 & sync");
            const auto confirm = Window(app.process.dwProcessId,L"CloudNav — review changes");
            PostMessageW(confirm,TDM_CLICK_BUTTON,IDCANCEL,0);
            Require(Wait([&]{return !IsWindow(confirm);}),"confirmation did not close");
            Press(app.main,L"Back to summary");
            Press(app.main,L"Review deletions");
            ExpectButton(app.main,L"Clear node_modules");
            Press(app.main,L"Cancel");
            Press(app.main,L"Review deletions");
            Expect(app.main,L"0 selected");
        }
        if (std::wstring(screen.name)==L"live") {
            Require(Shows(app.main,L"ETA: 16:24") && !Button(app.main,L"Analyze"),"active sync did not open directly");
            Press(app.main,L"Dashboard");
            Expect(app.main,L"A new sync started at 16:01:55.");
            Require(!Button(app.main,L"Sync now"),"running sync offers a duplicate");
            Capture(app.main,L"09-Dashboard-ETA.png");
            Press(app.main,L"View progress");
            Expect(app.main,L"About 14 min left");
            Press(app.main,L"Dashboard");
            Press(app.main,L"Synchronization");
            Expect(app.main,L"Scheduled sync in progress");
        }
        if (std::wstring(screen.name)==L"error") {
            Press(app.main,L"Technical details");
            Expect(app.main,L"CloudNav exit code");
            Press(app.main,L"Reconnect Google Drive");
            Expect(app.main,L"Google Drive account connected.");
        }
        if (std::wstring(screen.name) == L"summary") {
            Press(app.main, L"To Google Drive");
            Press(app.main, L"Travel");
            ExpectButton(app.main, L"Travel/Itinerary.pdf");
            const auto search = GetDlgItem(app.main, 3900);
            Require(IsWindowVisible(search) && SendMessageW(search, WM_SETTEXT, 0,
                reinterpret_cast<LPARAM>(L"travel\\bookings.xlsx")), "search input unavailable");
            Expect(app.main, L"Search results");
            ExpectButton(app.main, L"Travel/Bookings.xlsx");
            Require(Shows(app.main, L"1 file") && !Button(app.main, L"Travel/Itinerary.pdf"),
                "path search did not narrow the transfer group");
            Press(app.main, L"Back to summary");
            ExpectButton(app.main, L"Review deletions");
            Require(!IsWindowVisible(search), "search stayed visible on the summary");
        }
    }
}

void Run(const std::wstring& executable) {
    {
        App loading(executable, L"--demo-slow-detection");
        DWORD_PTR response = 0;
        Require(SendMessageTimeoutW(loading.main, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 500, &response) != 0,
            "startup discovery blocked the UI thread");
        ExpectButton(loading.main, L"Detailed sync");
        Press(loading.main, L"Settings");
        Expect(loading.main, L"Google Drive — Drive G:");
        Press(loading.main, L"Refresh");
        Require(Wait([&] { return !Button(loading.main, L"Refresh"); }), "refresh did not start");
        Require(SendMessageTimeoutW(loading.main, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 500, &response) != 0,
            "refresh blocked the UI thread");
        PostMessageW(loading.main, WM_CLOSE, 0, 0);
        Require(Wait([&] { return WaitForSingleObject(loading.process.hProcess, 0) == WAIT_OBJECT_0; }), "close during discovery failed");
        loading.main = nullptr;
    }
    App app(executable, L"--demo-plan");
    const auto page = app.main;
    ExpectButton(page, L"Detailed sync");
    CheckBounds(page);
    Capture(page, L"ui-main.png");
    Press(page, L"Sync now");
    ExpectButton(page, L"Cancel");
    Require(!Button(page, L"Analyze"), "quick sync also offers manual analysis");
    int lastProgress = 0;
    const auto milestone = [&](int expected, const wchar_t* image) {
        Require(Wait([&] {
            const auto text = Text(page, RenderedText);
            const auto end = text.find(L"% overall");
            if (end == text.npos) return false;
            auto begin = end;
            while (begin && iswdigit(text[begin-1])) --begin;
            const int percent = _wtoi(text.substr(begin, end - begin).c_str());
            Require(percent >= lastProgress && percent < 100, "quick sync progress reset or ended prematurely");
            lastProgress = percent;
            return percent == expected;
        }), "quick sync milestone missing");
        Capture(page, image);
    };
    milestone(16, L"ui-full-sync-analysis.png");
    milestone(91, L"ui-full-sync-history.png");
    Expect(page, L"Synchronization complete");
    Require(!Button(page, L"Set up folders"), "quick sync wrongly offered a folder handoff");
    Press(page, L"Dashboard");
    Press(page, L"Detailed sync");
    ExpectButton(page, L"Analyze");
    Require(!Button(page, L"Cancel"), "detailed sync started a task automatically");

    Press(page, L"Settings");
    RECT folder{}, drive{}, oneDrive{};
    const auto entry = L"Google Drive — My Drive";
    GetWindowRect(ExpectButton(page, entry), &folder);
    GetWindowRect(ExpectButton(page, L"Google Drive — Drive G:"), &drive);
    GetWindowRect(ExpectButton(page, L"OneDrive — Personal account"), &oneDrive);
    Require(folder.top < drive.top && drive.top < oneDrive.top, "Google Drive entries are not grouped before OneDrive");
    Require(!Button(page, L"Apply changes"), "visibility apply should start disabled");
    Press(page, entry);
    Press(page, L"Apply changes");
    Require(Wait([&] { return !Button(page, L"Apply changes"); }), "applied visibility stays dirty");

    Press(page, L"Personal folders");
    const auto originalDocuments = L"Documents — C:\\Users\\Example\\OneDrive\\Documents";
    const auto originalPictures = L"Pictures — C:\\Users\\Example\\OneDrive\\Images";
    const auto transfer = L"File handling: Copy files and keep originals";
    ExpectButton(page, transfer);
    ExpectButton(page, originalDocuments);
    ExpectButton(page, originalPictures);
    Expect(page, L"C:\\Users\\Example\\My Drive\\Documents");
    CheckBounds(page);
    Capture(page, L"ui-unverified.png");
    Choose(page, L"Pictures: No change", 2);
    ExpectButton(page, L"Pictures: No change");
    // Selecting the same location must not add another operation. Copy must not stop backup.
    Press(page, L"Review changes");
    const HWND blocked = Window(app.process.dwProcessId, L"CloudNav — copy before redirecting");
    Click(blocked, GetDlgItem(blocked, IDOK) ? IDOK : IDCANCEL);
    Require(Wait([&] { return !IsWindow(blocked); }), "backup guard could not be dismissed");
    ExpectButton(page, originalDocuments);
    Choose(page, transfer, 2);
    ExpectButton(page, L"File handling: Redirect only — no file transfer");
    Require(Shows(page, L"1 pending change"), "an unchanged folder was added to the plan");
    Capture(page, L"ui-folder-preview.png");
    Press(page, L"Review changes");
    HWND review = Window(app.process.dwProcessId, L"CloudNav — review changes");
    CheckBounds(review);
    const auto plan = Text(review, IDC_REVIEW_PLAN);
    Require(plan.find(L"C:\\Users\\Example\\OneDrive\\Documents") != plan.npos && plan.find(L"Images") == plan.npos,
        "review omits the original path or includes an unselected folder");
    Require(Text(review, IDC_REVIEW_EFFECTS).find(L"only the selected folders") != std::wstring::npos &&
        Text(review, IDC_REVIEW_EFFECTS).find(L"opens OneDrive backup settings") != std::wstring::npos,
        "review omits the user-controlled backup step");
    Require(Text(review, IDC_REVIEW_NOTES).find(L"not be copied, downloaded, or checked") != std::wstring::npos,
        "redirect-only review omits the impact on files");
    Require(LOWORD(SendMessageW(review, DM_GETDEFID, 0, 0)) == IDCANCEL && Text(review, IDOK) == L"Confirm redirection",
        "redirection confirmation has an unsafe default or ambiguous action");
    Capture(review, L"ui-folder-confirm.png");
    Click(review, IDCANCEL);
    Require(Wait([&] { return !IsWindow(review); }), "review cancellation did not close");
    ExpectButton(page, originalDocuments);
    ExpectButton(page, originalPictures);
    Press(page, L"Review changes");
    review = Window(app.process.dwProcessId, L"CloudNav — review changes");
    Click(review, IDOK);
    ExpectButton(page, L"Documents — C:\\Users\\Example\\My Drive\\Documents");
    ExpectButton(page, originalPictures);
    Require(!Button(page, L"Review changes"), "completed plan was not reset");
    Capture(page, L"ui-folder-applied.png");

    Press(page, L"Dashboard");
    ExpectButton(page, L"Sync now");
    Press(page, L"Personal folders");
    Press(page, L"Reset");
    Expect(page, L"No pending changes");
    Choose(page, L"Pictures: No change", 3);
    Expect(page, L"C:\\Users\\Example\\My Drive\\Images");
    Choose(page, transfer, 2);
    ExpectButton(page, L"File handling: Redirect only — no file transfer");
    Press(page, L"Review changes");
    review = Window(app.process.dwProcessId, L"CloudNav — review changes");
    Require(Text(review, IDC_REVIEW_PLAN).find(L"My Drive\\Images") != std::wstring::npos,
        "localized picture destination is missing from preview");
    Click(review, IDOK);
    ExpectButton(page, L"Pictures — C:\\Users\\Example\\My Drive\\Images");
    Require(!Button(page, L"Review changes"), "localized folder plan was not reset");
}

void RunTray(const std::wstring& executable) {
    App app(executable, L"--demo-plan --demo-tray");
    const HWND page = app.main;
    const auto hide = [&] {
        PostMessageW(page, WM_CLOSE, 0, 0);
        Require(Wait([&] { return IsWindow(page) && !IsWindowVisible(page); }), "close did not hide to tray");
    };
    Press(page, L"Sync now");
    Expect(page, L"16% overall");
    hide();
    PostMessageW(page, WM_CLOUDNAV_TRAY, 0, MAKELPARAM(NIN_SELECT, 1));
    ExpectButton(page, L"Cancel");
    hide();
    PostMessageW(page, WM_COMMAND, IDM_TRAY_QUIT, 0);
    const HWND confirm = Window(app.process.dwProcessId, L"CloudNav — quit");
    Capture(confirm, L"tray-quit.png");
    // Test the actual default action of the native task dialog.
    PostMessageW(confirm, WM_KEYDOWN, VK_RETURN, 1);
    Require(Wait([&] { return !IsWindow(confirm); }), "quit confirmation did not close");
    PostMessageW(page, WM_COMMAND, IDM_TRAY_OPEN, 0);
    Expect(page, L"Synchronization complete", 30000);
    hide();
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    PostMessageW(page, WM_CLOUDNAV_TRAY, MAKEWPARAM(work.right - 150, work.bottom - 5), MAKELPARAM(WM_CONTEXTMENU, 1));
    ChooseMenu(page, 2, false, L"tray-menu.png");
    Require(WaitForSingleObject(app.process.hProcess, 5000) == WAIT_OBJECT_0, "idle tray quit did not exit");
    app.main = nullptr;
}

void RunOneDrive(const std::wstring& executable) {
    App app(executable, L"--demo-safe-onedrive");
    Press(app.main, L"Settings");
    ExpectButton(app.main, L"Start at sign-in");
    Capture(app.main, L"cloudnav-onedrive-safe.png");
    Press(app.main, L"Start at sign-in");
    Expect(app.main, L"Test mode: startup disabled.");
    Capture(app.main, L"cloudnav-onedrive-startup-disabled.png");
    Choose(app.main, L"Manage OneDrive", 0);
    const auto dialog = Window(app.process.dwProcessId, L"CloudNav — uninstall OneDrive");
    Capture(dialog, L"cloudnav-onedrive-uninstall-confirm.png");
    PostMessageW(dialog, TDM_CLICK_BUTTON, IDYES, 0);
    Expect(app.main, L"Test mode: OneDrive uninstall simulated.");
    ExpectButton(app.main, L"Install OneDrive");
    Capture(app.main, L"cloudnav-onedrive-uninstall-simulated.png");
}

void RunClients(const std::wstring& executable) {
    for (bool unknown : {false, true}) {
        App app(executable, unknown ? L"--demo-clients-unknown-roots" : L"--demo-plan");
        Press(app.main, L"Settings");
        ExpectButton(app.main, L"Manage OneDrive");
        if (unknown) ExpectButton(app.main, L"OneDrive (folder unavailable)");
        Require(!Button(app.main, L"Start at sign-in"), "startup ignores folder dependency");
        Choose(app.main, L"Manage OneDrive", 0, true);
        Choose(app.main, L"Manage Google Drive", 0, true);
        CheckBounds(app.main);
        Capture(app.main, unknown ? L"clients-unknown.png" : L"clients-protected.png");
    }
    {
        App app(executable, L"--demo-clients-missing");
        Press(app.main, L"Settings");
        ExpectButton(app.main, L"Install Google Drive");
        ExpectButton(app.main, L"Install OneDrive");
        Require(Shows(app.main, L"Not installed") && !Button(app.main, L"Google Drive — Drive G:"),
            "missing client or virtual drive reported available");
        ExpectButton(app.main, L"My Drive — local folder");
        CheckBounds(app.main);
        Capture(app.main, L"clients-missing.png");
        for (bool google : {false, true}) {
            const std::wstring name = google ? L"Google Drive" : L"OneDrive";
            const auto install = L"Install " + name, manage = L"Manage " + name;
            for (bool remove : {false, true}) {
                const auto title = (remove ? L"CloudNav — uninstall " : L"CloudNav — install ") + name;
                for (int answer : {IDCANCEL, IDYES}) {
                    if (remove) Choose(app.main, manage, 0);
                    else Press(app.main, install);
                    const auto dialog = Window(app.process.dwProcessId, title.c_str());
                    CheckBounds(dialog);
                    if (answer == IDCANCEL) {
                        if (remove) Capture(dialog, google ? L"clients-uninstall-google.png" : L"clients-uninstall-onedrive.png");
                        else Capture(dialog, google ? L"clients-install-google.png" : L"clients-install-onedrive.png");
                    }
                    PostMessageW(dialog, TDM_CLICK_BUTTON, answer, 0);
                    Require(Wait([&] { return !IsWindow(dialog); }), "client confirmation did not close");
                    const bool installed = remove ? answer == IDCANCEL : answer == IDYES;
                    ExpectButton(app.main, installed ? manage : install);
                    Require(!Button(app.main, installed ? install : manage), "client has inconsistent installation state");
                }
            }
        }
    }
    {
        App app(executable, L"--demo-client-failure");
        Press(app.main, L"Settings");
        Press(app.main, L"Install Google Drive");
        const auto dialog = Window(app.process.dwProcessId, L"CloudNav — install Google Drive");
        PostMessageW(dialog, TDM_CLICK_BUTTON, IDYES, 0);
        Expect(app.main, L"failed");
        Require(Shows(app.main, L"Not installed") && Button(app.main, L"Install Google Drive"),
            "failed download marked installed or blocked retry");
        Capture(app.main, L"clients-download-failure.png");
    }
}

constexpr auto DemoKey = L"Software\\CloudNav\\Demo";
void RunSyncDirectionPersistence(const std::wstring& executable) {
    const DWORD invalid = 99;
    Require(RegSetKeyValueW(HKEY_CURRENT_USER, DemoKey, L"SyncDirection", REG_DWORD, &invalid, sizeof(invalid)) ==
        ERROR_SUCCESS, "cannot write isolated preference fixture");
    const wchar_t* labels[] = {L"To Google Drive", L"To OneDrive", L"Two-way sync"};
    int expected = 0;
    for (int selection : {1, 2, 0}) {
        App app(executable, L"--demo-migration");
        Expect(app.main, labels[expected]);
        Require(Button(app.main, L"Analyze") && !Button(app.main, L"Cancel"), "restoring direction started a task");
        if (expected == 2) Capture(app.main, L"sync-direction-restored.png");
        Choose(app.main, L"Transfer direction", selection);
        Expect(app.main, labels[selection]);
        DWORD value = 99, size = sizeof(value);
        Require(RegGetValueW(HKEY_CURRENT_USER, DemoKey, L"SyncDirection", RRF_RT_REG_DWORD,
            nullptr, &value, &size) == ERROR_SUCCESS && value == static_cast<DWORD>(selection),
            "sync direction was not saved immediately");
        Press(app.main, L"Dashboard");
        Press(app.main, L"Detailed sync");
        Expect(app.main, labels[selection]);
        expected = selection;
    }
}

void RunAuth(const std::wstring& executable) {
    App app(executable, L"--demo-migration");
    const auto page = app.main;
    for (const std::wstring name : {L"OneDrive", L"Google Drive"}) {
        Press(page, L"Reconnect " + name);
        ExpectButton(page, L"Cancel");
        Require(!Button(page, L"Reconnect OneDrive") && !Button(page, L"Reconnect Google Drive"),
            "authentication permits concurrent attempts");
        FocusSink browser;
        Require(Wait([&] {
            Require(!VisibleWindow(app.process.dwProcessId, L"CloudNav — connect account"),
                "unexpected account selection dialog");
            return Shows(page, name + L" account connected.") && GetForegroundWindow() == page;
        }), "account setup failed or focus was not restored");
    }
    Capture(page, L"auth-dialog-free.png");
    Press(page, L"Reconnect OneDrive");
    Press(page, L"Cancel");
    Expect(page, L"Operation cancelled");
    Require(!Button(page, L"Review & copy") && !Button(page, L"Review & sync"), "cancelled login permits copy");
}

void RunMigrationReport(const std::wstring& executable) {
    RunSyncDirectionPersistence(executable);
    App app(executable, L"--demo-migration");
    const auto page = app.main;
    Press(page, L"Analyze");
    ExpectButton(page, L"Review & copy");
    Require(Button(page, L"Ignored") && Button(page, L"To Google Drive") && !Button(page, L"To OneDrive"),
        "forward plan did not isolate ignored paths or keep destination-only files");
    CheckBounds(page);
    Capture(page, L"report-summary.png");
    Choose(page, L"Transfer direction", 1);
    ExpectButton(page, L"To OneDrive");
    Require(!Button(page, L"To Google Drive") && Button(page, L"Review & copy"), "reverse plan discarded analysis");
    Capture(page, L"report-reverse.png");
    Choose(page, L"Transfer direction", 2);
    ExpectButton(page, L"Review & sync");
    Require(Button(page, L"Conflicts") && Shows(page, L"Keep both versions"), "conflict policy missing");
    Capture(page, L"report-bidirectional.png");
    Press(page, L"Browse all changes");
    ExpectButton(page, L"Back to summary");
    Expect(page, L"3 files");
    Capture(page, L"report-planned-bidirectional.png");
    Press(page, L"Back to summary");
    Choose(page, L"Transfer direction", 0);
    ExpectButton(page, L"Review & copy");
    Press(page, L"Browse all changes");
    ExpectButton(page, L"Back to summary");
    Expect(page, L"1 file");
    Capture(page, L"report-planned.png");
    Choose(page, L"Planned changes", 1);
    ExpectButton(page, L"All files");
    Expect(page, L"5 files");
    CheckBounds(page);
    Capture(page, L"report-all.png");
    Press(page, L"Grouped by folder");
    ExpectButton(page, L"Flat list");
    for (const auto* path : {L"Documents/nouveau.pdf", L"Photos/vacances.jpg", L"Archives/conservé.txt",
                             L"Documents/identique.txt", L"Photos/doublon.jpg"}) ExpectButton(page, path);
    Choose(page, L"All actions", 1);
    Expect(page, L"1 file");
    Require(Button(page, L"Documents/nouveau.pdf") && !Button(page, L"Documents/identique.txt"),
        "copy filter does not isolate new files");
    Capture(page, L"report-new.png");
    Choose(page, L"All actions", 7);
    ExpectButton(page, L"Photos/doublon.jpg");
    Require(!Button(page, L"Documents/nouveau.pdf"), "ignored path filter includes copied files");
    Capture(page, L"report-ignored.png");
    Press(page, L"Back to summary");
    Press(page, L"Review & copy");
    const auto review = Window(app.process.dwProcessId, L"CloudNav — review changes");
    PostMessageW(review, TDM_CLICK_BUTTON, IDYES, 0);
    Expect(page, L"Syncing files");
    Expect(page, L"Copying to Google Drive");
    Require(!Shows(page,L"View operation details"),"progress repeats the operation details link");
    Require(!Shows(page, L"Traffic (") && !Shows(page, L"for this plan"), "technical transfer status is visible");
    Capture(page, L"report-copying.png");
    ExpectButton(page, L"Set up folders");
    Require(Shows(page,L"5 files compared") && Shows(page,L"elapsed") &&
        !Shows(page,L"Transfer complete") && !Shows(page,L"View operation details"),
        "completed copy did not show an inline summary");
    Capture(page,L"report-complete.png");
    Press(page,L"View changes");
    ExpectButton(page,L"Back to summary");
    Press(page,L"Back to summary");
    Press(page, L"Analyze again");
    ExpectButton(page, L"Cancel");
    Require(!Button(page, L"Browse all changes") && !Button(page, L"Review & copy"), "stale report remained available");
    Press(page, L"Cancel");
    Expect(page, L"Operation cancelled");
    Require(!Button(page, L"Review & copy"), "partial report can authorize a transfer");
    Capture(page, L"report-partial.png");
}

void RunHostGoogleReconnect(const std::wstring& executable) {
    App app(executable, L"", CLOUDNAV_TITLE);
    Press(app.main, L"Detailed sync");
    Press(app.main, L"Reconnect Google Drive");
    ExpectButton(app.main, L"Cancel");
    Expect(app.main, L"Google Drive account connected.", 300000);
    Capture(app.main, L"host-google-reconnect.png");
    Press(app.main, L"Analyze");
    ExpectButton(app.main, L"Cancel");
    Expect(app.main, L"Analysis complete", 600000);
    Require(Button(app.main, L"Planned changes") != nullptr, "host analysis did not produce a reviewable plan");
    Capture(app.main, L"host-google-analysis.png");
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2 && argc != 3) return 2;
    const bool screens = argc == 3 && std::wstring(argv[2]) == L"--screens";
    const bool tray = argc == 3 && std::wstring(argv[2]) == L"--tray";
    const bool oneDrive = argc == 3 && std::wstring(argv[2]) == L"--onedrive";
    const bool migrationReport = argc == 3 && std::wstring(argv[2]) == L"--migration-report";
    const bool clients = argc == 3 && std::wstring(argv[2]) == L"--clients";
    const bool auth = argc == 3 && std::wstring(argv[2]) == L"--auth";
    const bool hostGoogleReconnect = argc == 3 && std::wstring(argv[2]) == L"--host-google-reconnect";
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    wchar_t module[32768] = {};
    GetModuleFileNameW(nullptr, module, ARRAYSIZE(module));
    const std::wstring executable = std::wstring(module).substr(0, std::wstring(module).find_last_of(L"\\/")) + L"\\CloudNav.exe";
    std::string error;
    evidenceDirectory = std::wstring(argv[1]).substr(0, std::wstring(argv[1]).find_last_of(L"\\/") + 1);
    ULONG_PTR token = 0;
    Gdiplus::GdiplusStartupInput graphicsInput;
    if (Gdiplus::GdiplusStartup(&token, &graphicsInput, nullptr) != Gdiplus::Ok) return 4;
    try {
        Preference left(L"Software\\CloudNav", L"WindowLeft"), top(L"Software\\CloudNav", L"WindowTop");
        Preference direction(DemoKey, L"SyncDirection");
        if (screens) RunScreens(executable);
        else if (tray) RunTray(executable);
        else if (oneDrive) RunOneDrive(executable);
        else if (hostGoogleReconnect) RunHostGoogleReconnect(executable);
        else if (auth) RunAuth(executable);
        else if (clients) RunClients(executable);
        else if (migrationReport) RunMigrationReport(executable);
        else if (argc == 2) Run(executable);
        else throw std::runtime_error("unknown scenario");
    } catch (const std::exception& exception) { error = exception.what(); }
    Gdiplus::GdiplusShutdown(token);
    const std::string json = error.empty() && screens ? "{\"passed\":true,\"screens\":11}" :
        error.empty() && tray ? "{\"passed\":true,\"traySync\":true,\"quitConfirmation\":true}" :
        error.empty() && oneDrive ? "{\"passed\":true,\"startupDisabled\":true,\"uninstallSimulated\":true}" :
        error.empty() && hostGoogleReconnect ? "{\"passed\":true,\"host\":true,\"googleReconnect\":true,\"analysis\":true,\"copyStarted\":false}" : error.empty() && auth ? "{\"passed\":true,\"dialogFreeSetup\":true,\"singleAttemptGuard\":true,\"focusRestored\":true,\"cancelSetup\":true,\"simulated\":true}" : error.empty()
        ? (clients ? "{\"passed\":true,\"clientControls\":true,\"cancelPreservesState\":true,\"folderGuards\":true,\"downloadFailure\":true,\"simulated\":true}" : migrationReport ? "{\"passed\":true,\"summary\":true,\"filters\":true,\"partialResults\":true,\"staleReportCleared\":true,\"bounds\":true}" : "{\"passed\":true,\"visibility\":true,\"providerLabels\":true,\"unverifiedCopyDefault\":true,\"backupCopyGuard\":true,\"fullPaths\":true,\"selectedFoldersOnly\":true,\"safeConfirmation\":true,\"cancelPreservesPaths\":true,\"bounds\":true}")
        : "{\"passed\":false,\"error\":\"" + error + "\"}";
    HANDLE file = CreateFileW(argv[1], GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 3;
    DWORD written = 0;
    const bool wrote = WriteFile(file, json.data(), static_cast<DWORD>(json.size()), &written, nullptr) && written == json.size();
    CloseHandle(file);
    return wrote && error.empty() ? 0 : 1;
}
