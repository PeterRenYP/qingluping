#pragma once
#include <windows.h>

namespace rec {
// 按功能分别判断，避免把构建所用 SDK 的版本当作用户系统的版本。
struct WindowsFeatures {
    DWORD build{};
    constexpr bool windows10OrLater() const { return build>=10240; }
    constexpr bool capture() const { return build>=18362; }
    constexpr bool excludeWindow() const { return build>=19041; }
    // 部分 Windows 10 更新提供进程回环，是否能用还要以实际激活结果为准。
    constexpr bool tryProcessAudio() const { return build>=19041; }
    constexpr bool fluentIcons() const { return build>=22000; }
};

inline WindowsFeatures windowsFeatures() {
    static const auto features=[] {
        // 使用实际内核版本，避免兼容模式或无清单的测试进程返回错误的构建号。
        auto module=GetModuleHandleW(L"ntdll.dll");
        auto entry=module?GetProcAddress(module,"RtlGetVersion"):nullptr;
        using VersionFn=LONG(WINAPI*)(OSVERSIONINFOW*);
        OSVERSIONINFOW version{sizeof version};
        if (entry && reinterpret_cast<VersionFn>(entry)(&version)==0)
            return WindowsFeatures{version.dwBuildNumber};
        return WindowsFeatures{};
    }();
    return features;
}

// 旧版系统会将 0x11 当作 WDA_MONITOR，在录像中留下黑色矩形。
inline bool excludeWindow(HWND hwnd) {
    return windowsFeatures().excludeWindow() &&
        SetWindowDisplayAffinity(hwnd,WDA_EXCLUDEFROMCAPTURE)!=FALSE;
}
}
