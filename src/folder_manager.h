#pragma once

#include <windows.h>

#include <memory>
#include <string>

namespace cloudnav {
namespace view { struct Page; }

struct FolderProviders {
    std::wstring oneDriveLabel;
    std::wstring oneDriveRoot;
    std::wstring googleDriveRoot;
    bool rootMirrorTaskDetected = false;
    // A completed transfer is a recommendation, never proof for redirection.
    bool copyCompleted = false;
    std::string copyAccountBinding;
    bool preloadDemoPlan = false;
    bool simulateRepointFailure = false;
    bool simulateOneDriveBackupActive = false;
};

std::unique_ptr<view::Page> CreateFolderPage(HWND owner, HINSTANCE instance,
    const FolderProviders& providers, bool demo, bool preview);

int RunFolderRedirectionSelfTest(const std::wstring& resultPath);

}  // namespace cloudnav
