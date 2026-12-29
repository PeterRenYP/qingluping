#pragma once
#include "recorder.h"

namespace rec {
// 调用方已初始化多线程 COM 和 Media Foundation。仅重封装同格式的录屏分段，保留全部原文件。
BY_HANDLE_FILE_INFORMATION mergeClips(const std::vector<fs::path>& files,
                                    const fs::path& output, std::atomic<int>& percent);
}
