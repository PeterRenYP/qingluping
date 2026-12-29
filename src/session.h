#pragma once
#include "recorder.h"

namespace rec {
inline constexpr UINT confirmSession=WM_APP+6;
// 每次录制有独立的媒体运行时。界面只共享状态、设置和缩略图，不跨进程传输原始音视频。
class Session {
    struct Impl;
    std::unique_ptr<Impl> state;
public:
    Session(HWND owner,const Options& options);
    ~Session();
    Status& status();
    DWORD processId() const;
    bool accepts(WPARAM pid,LPARAM mapping) const;
    void sync(Changes& changes,Preview& preview);
    Result run() noexcept;
};

// 仅识别由同一程序的主窗口传递的匿名会话句柄。
std::optional<int> runSessionWorker(const wchar_t* arguments);
}
