// Included by folder_manager.cpp alongside the folder setup and recovery model.
class FolderPage final : public view::Page {
    HWND owner;
    FolderContext state;
    size_t focusRow = 0;
    bool applying = false;
    bool closeRequested = false;

    const std::vector<std::wstring> modes = {
        L"Copy files and keep originals", L"Move files and remove originals",
        L"Redirect only — no file transfer"
    };

    FolderLocationKind location(const FolderRow& row, const std::wstring& path) const {
        return ClassifyFolderLocation(path, row.defaultPath,
            state.providers.oneDriveRoot, state.providers.googleDriveRoot);
    }

    static std::wstring locationName(FolderLocationKind kind, const std::wstring& path) {
        switch (kind) {
        case FolderLocationKind::ThisComputer: return L"This PC";
        case FolderLocationKind::OneDrive: return L"OneDrive";
        case FolderLocationKind::GoogleDrive: return L"Google Drive";
        case FolderLocationKind::Other: return path;
        default: return L"Unavailable";
        }
    }

    // The full paths stay readable and copyable even when a row is ellipsized.
    void showPaths(size_t index) {
        const auto& row = state.rows[index];
        const auto target = ResolveTarget(state, row);
        const bool changed = !target.empty() && !PathEquals(row.currentPath, target);
        const std::wstring paths = L"Current location\n" + row.currentPath +
            (changed ? L"\n\nNew location\n" + target : L"");
        const TASKDIALOG_BUTTON buttons[] = {{100, L"Copy current path"}, {101, L"Copy new path"}};
        TASKDIALOGCONFIG dialog = {sizeof(dialog)};
        dialog.hwndParent = owner;
        dialog.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_SIZE_TO_CONTENT;
        dialog.dwCommonButtons = TDCBF_CLOSE_BUTTON;
        dialog.pszWindowTitle = L"CloudNav — personal folders";
        dialog.pszMainInstruction = row.spec->label;
        dialog.pszContent = paths.c_str();
        dialog.cButtons = changed ? 2 : 1;
        dialog.pButtons = buttons;
        dialog.nDefaultButton = IDCLOSE;
        int button = 0;
        if (SUCCEEDED(TaskDialogIndirect(&dialog, &button, nullptr, nullptr)) &&
            (button == 100 || button == 101) && !view::copyText(owner, button == 100 ? row.currentPath : target))
            MessageBoxW(owner, L"Unable to copy the path to the clipboard.", L"CloudNav", MB_ICONWARNING);
    }

    void selectTarget(size_t index, view::Box anchor) {
        auto& row = state.rows[index];
        const auto& providers = state.providers;
        const int chosen = view::popup(owner, anchor, {L"No change", L"This PC",
            providers.oneDriveRoot.empty() ? L"OneDrive (not detected)" :
                ProviderAccountLabel(L"OneDrive", providers.oneDriveLabel),
            providers.googleDriveRoot.empty() ? L"Google Drive (not detected)" : L"Google Drive",
            L"Other folder…"}, static_cast<int>(row.choice));
        if (chosen < 0) return;
        const auto choice = static_cast<TargetChoice>(chosen);
        if (choice == TargetChoice::Custom) {
            const auto path = PickFolder(owner, L"Choose the new location for " + std::wstring(row.spec->label));
            if (path.empty()) return;
            row.customPath = path;
        }
        const auto previous = row.choice;
        row.choice = choice;
        const auto target = ResolveTarget(state, row);
        if (target.empty()) {
            row.choice = previous;
            MessageBoxW(owner, L"This destination is unavailable on this PC.", L"CloudNav", MB_ICONINFORMATION);
            return;
        }
        if (PathEquals(row.currentPath, target)) row.choice = TargetChoice::Keep;
        if (row.choice != TargetChoice::Custom) row.customPath.clear();
        focusRow = index;
        SetStatus(state, L"");
        UpdateTransferGuidance(state, true);
    }

    void reset() {
        if (!state.pendingPlan.empty() || state.savedPlanInvalid) {
            if (MessageBoxW(owner,
                L"Discard the saved setup plan and read the current Windows locations? Files and locations will stay unchanged.",
                L"CloudNav — discard saved setup", MB_OKCANCEL | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDOK) return;
            ClearFolderRecovery(state);
        }
        if (!state.demoMode) LoadRows(state);
        for (auto& row : state.rows) {
            row.choice = TargetChoice::Keep;
            row.customPath.clear();
        }
        SetStatus(state, L"");
        UpdateTransferGuidance(state, true);
    }

    void review() {
        if (applying || !state.canReview) return;
        applying = true;
        ApplyPlan(owner, state);
        UpdateTransferGuidance(state, false);
        applying = false;
        if (state.changed) {
            state.changed = false;
            if (!state.demoMode) view::refreshState(owner);
        }
        if (closeRequested) PostMessageW(owner, WM_CLOSE, 0, 0);
    }

    static void drawIcon(view::Canvas& c, int x, int y, FolderIcon icon, COLORREF background = view::White) {
        using namespace view;
        const auto stroke = [&](int x1, int y1, int x2, int y2, int thickness = 3) {
            c.line(x+x1, y+y1, x+x2, y+y2, Ink, thickness);
        };
        switch (icon) {
        case FolderIcon::Desktop:
            c.rect({x-16, y-13, 32, 21}, Clear, Ink, 3, 3);
            stroke(0, 8, 0, 14);
            stroke(-9, 14, 9, 14);
            break;
        case FolderIcon::Documents:
            c.rect({x-11, y-15, 23, 30}, Clear, Ink, 3, 3);
            c.rect({x+2, y-17, 13, 12}, background, Clear, 0);
            stroke(2,-15,12,-5);
            stroke(2,-15,2,-5,2);
            stroke(2,-5,12,-5,2);
            break;
        case FolderIcon::Pictures:
            c.rect({x-15, y-13, 30, 26}, Clear, Ink, 3, 3);
            c.circle(x-6, y-6, 2, Clear, Ink, 2);
            stroke(-14, 9,-6, 2);
            stroke(-6, 2,-2, 6);
            stroke(-2, 6, 6,-2);
            stroke(6,-2, 15, 7);
            break;
        case FolderIcon::Downloads:
            stroke(0,-15, 0, 8);
            stroke(-9,-1, 0, 8);
            stroke(9,-1, 0, 8);
            stroke(-13,15,13,15);
            break;
        case FolderIcon::Music:
            stroke(-6,12,-6,-10);
            stroke(-6,-10,13,-14);
            stroke(-6,-6,13,-10,2);
            stroke(13,-14,13,8);
            c.rect({x-14, y+10, 8, 5}, Clear, Ink, 3, 3);
            c.rect({x+5, y+6, 8, 5}, Clear, Ink, 3, 3);
            break;
        case FolderIcon::Videos:
            c.rect({x-16, y-12, 32, 23}, Clear, Ink, 3, 3);
            for (int d : {-1,1}) {
                stroke(d*10,-12,d*10,11);
                for (int dy : {-6,0,6}) stroke(d*10,dy,d*16,dy,2);
            }
            break;
        }
    }

    static void drawLocation(view::Canvas& c, int x, int cy, int width, FolderLocationKind kind,
                             const std::wstring& path, bool destination) {
        const int iconWidth = destination ? 32 : 36;
        if (kind == FolderLocationKind::OneDrive || kind == FolderLocationKind::GoogleDrive)
            c.logo({x, cy - iconWidth / 2, iconWidth, iconWidth}, kind == FolderLocationKind::OneDrive);
        else if (kind == FolderLocationKind::ThisComputer)
            drawIcon(c, x + iconWidth / 2, cy, FolderIcon::Desktop);
        else
            c.glyph(x + iconWidth / 2, cy, 0xE8B7, iconWidth - 1, view::Muted);
        const int offset = destination ? 48 : kind == FolderLocationKind::ThisComputer ? 58 : 56;
        c.text(x + offset, cy-1, width - offset, locationName(kind, path),25);
    }

    void drawRow(view::Canvas& c, size_t index) {
        using namespace view;
        const auto& row = state.rows[index];
        const int top = 259 + static_cast<int>(index) * 69;
        const int y = top + 34;
        const auto target = ResolveTarget(state, row);
        const bool changed = !PathEquals(row.currentPath, target);
        if (changed) {
            c.rect({360, top, 1142, 69}, RGB(229, 241, 254), Clear, 0);
            c.arrow(1020, y, true, 35);
        } else if (index && state.rows[index - 1].choice == TargetChoice::Keep) {
            c.line(360, top, 1502, top);
        }
        drawIcon(c, 409, y, row.spec->icon, changed ? RGB(229, 241, 254) : White);
        c.text(450, y-1, 257, row.spec->label,25);
        drawLocation(c, 722, y, 273, location(row, row.currentPath), row.currentPath, false);
        const std::wstring name = row.spec->label;
        if (!applying && !row.currentPath.empty())
            c.hit({378, top, 682, 68}, name + L" — " + row.currentPath, [this, index] { showPaths(index); });

        const bool enabled = !applying && row.redirectable && !row.currentPath.empty() &&
            state.pendingPlan.empty() && !state.savedPlanInvalid;
        const Box box{1087, y - 21, 395, 44};
        c.rect(box, enabled ? White : RGB(244, 246, 249), changed ? Blue : RGB(148, 162, 183),
            6, changed ? 2 : 1);
        const auto kind = location(row, target);
        if (changed) drawLocation(c, 1110, y, 324, kind, target, true);
        else c.text(1106, y-1, 326, L"No change", 25, 400, enabled ? Ink : Muted);
        c.chevron(1456, y + 1, true, enabled ? Ink : Muted, 16);
        if (enabled)
            c.hit(box, name + L": " + (changed ? locationName(kind, target) : L"No change"),
                [this, index, box] { selectTarget(index, box); });
    }

    void drawPreview(view::Canvas& c) {
        using namespace view;
        c.rect({359, 713, 1144, 251});
        const auto count = state.selectedChanges;
        const std::wstring heading = !count ? L"No pending changes" :
            std::to_wstring(count) + (count == 1 ? L" pending change" : L" pending changes");
        c.text(387, 752, 812, heading, 36, 700);
        if (count) {
            // Show the last edited row. The review always contains the entire approved plan.
            if (state.rows[focusRow].choice == TargetChoice::Keep) {
                for (size_t i = 0; i < state.rows.size(); ++i)
                    if (state.rows[i].choice != TargetChoice::Keep) { focusRow = i; break; }
            }
            const auto& row = state.rows[focusRow];
            const auto target = ResolveTarget(state, row);
            const int arrowX = (std::min)(925, 439 + c.measure(row.currentPath));
            c.text(390, 815, arrowX - 426, row.currentPath);
            c.arrow(arrowX, 816, true, 35);
            c.text(arrowX + 49, 815, 1428 - arrowX, target);
            if (!applying) c.hit({387, 786, 1092, 64}, row.currentPath + L" → " + target,
                [this] { showPaths(focusRow); });
        } else {
            c.text(390, 815, 1090, state.guidance, 25, 400, Muted);
        }
        c.line(388, 857, 1483, 857, Border);
        c.text(391, 904, 335, L"File handling", 27, 700);
        const bool enabled = count && !applying && state.pendingPlan.empty() && !state.savedPlanInvalid;
        const auto& mode = modes[static_cast<size_t>(state.transfer)];
        const Box box{734, 883, 743, 48};
        c.rect(box, enabled ? White : RGB(244, 246, 249), RGB(148, 162, 183), 6);
        c.text(755, 905, 662, mode, 26, 400, enabled ? Ink : Muted);
        c.chevron(1449, 907, true, enabled ? Ink : Muted, 16);
        if (enabled) c.hit(box, L"File handling: " + mode, [this, box] {
            const int selection = popup(owner, box, modes, static_cast<int>(state.transfer));
            if (selection < 0) return;
            state.transfer = static_cast<TransferChoice>(selection);
            SetStatus(state, L"");
            UpdateTransferGuidance(state, false);
        });
        if (!state.status.empty()) {
            c.text(360, 993, 1143, state.status, 20, 400, state.statusIsError ? RGB(176,32,37) : Muted);
        } else if (count) {
            c.text(360, 993, 1143, state.guidance, 20, 400, state.guidanceIsWarning ? ui::Warning : Muted);
        }
    }

public:
    FolderPage(HWND window, const FolderProviders& providers, bool demo, bool preview) : owner(window) {
        state.providers = providers;
        state.demoMode = demo || preview;
        state.preview = preview;
        if (preview) {
            state.providers = {};
            state.providers.oneDriveRoot = L"C:\\Users\\Patrice\\OneDrive";
            state.providers.googleDriveRoot = L"C:\\Users\\Patrice\\My Drive";
        }
        if (state.providers.copyCompleted && !state.demoMode &&
            (providers.copyAccountBinding.empty() || providers.copyAccountBinding != CurrentCloudAccountBinding()))
            state.providers.copyCompleted = false;
        LoadRows(state);
        if (preview) state.rows[4].choice = TargetChoice::GoogleDrive;
        LoadFolderRecovery(state);
        UpdateTransferGuidance(state, true);
    }

    bool leave() override { return !applying; }

    bool close() override {
        if (!applying) return true;
        closeRequested = true;
        if (state.busy) state.cancelled = true;
        return false;
    }

    void paint(view::Canvas& c) override {
        using namespace view;
        c.title(L"Personal folders");
        c.button({1105, 100, 154, 57}, state.busy ? L"Cancel" : L"Reset",
            [this] { if (state.busy) state.cancelled = true; else reset(); }, false, !applying || state.busy);
        c.button({1273, 100, 230, 57}, state.pendingPlan.empty() ? L"Review changes" : L"Continue setup",
            [this] { review(); }, true, !applying && state.canReview);
        c.rect({359, 187, 1144, 496});
        c.rect({360, 188, 1142, 71}, RGB(227,235,245), Clear, 9);
        c.rect({360, 243, 1142, 16}, RGB(227,235,245), Clear, 0);
        c.text(388, 223, 319, L"Folder", 25, 700);
        c.text(719, 223, 345, L"Current location", 25, 700);
        c.text(1085, 223, 397, L"New location", 25, 700);
        for (size_t index = 0; index < state.rows.size(); ++index) drawRow(c, index);
        drawPreview(c);
    }
};
