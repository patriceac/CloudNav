#pragma once

#include <windows.h>
#include <memory>
#include <string>

struct CloudFolderHandoff {
    bool copyCompleted = false;
    std::string accountBinding;
};

namespace cloudnav {

namespace view { struct Page; }
std::unique_ptr<view::Page> CreateSyncPage(HWND owner, HINSTANCE instance, bool demo,
    const std::wstring& demoResult, bool quick, int preview);
std::string CurrentCloudAccountBinding();
int RunScheduledCloudSync(HINSTANCE instance, int count, wchar_t** arguments);
int RunEmbeddedRcloneSelfTest(HINSTANCE instance, const std::wstring& resultPath);

}  // namespace cloudnav
