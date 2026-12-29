#pragma once
#include "recorder.h"

namespace rec {
// 仅跟踪本次独占创建的文件，不从目录中扫描或推测需要合并的录像。
class RecordingFiles {
    struct Part {
        fs::path path;
        BY_HANDLE_FILE_INFORMATION identity{};
        bool identified{};
    };
    fs::path folder,output;
    std::vector<Part> parts;
    bool grouped{},merge{};
public:
    explicit RecordingFiles(const Options& cfg);
    ~RecordingFiles();
    fs::path name(int number) const;
    void saved(const fs::path& path);
    Result complete(const wstring& notice,Progress& progress);
};

// 保留写完当前视频索引所需的余量，另预留一段音视频缓冲空间。
enum class Space { Normal, Low, Stop };
Space diskStatus(uintmax_t available,int kbps);
Space checkDisk(const fs::path& folder,int kbps);
}
