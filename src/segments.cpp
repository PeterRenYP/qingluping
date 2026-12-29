#include "segments.h"
#include "merge.h"
#include <winrt/base.h>

namespace rec {
namespace {
constexpr uintmax_t mb=1024*1024;
constexpr auto fileError=L"无法创建录制文件，请检查保存目录和磁盘空间。";

wstring timeName() {
    SYSTEMTIME t{};
    GetLocalTime(&t);
    wchar_t text[60]{};
    swprintf_s(text,L"录屏_%04u%02u%02u_%02u%02u%02u",
        t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond);
    return text;
}

bool unchanged(const BY_HANDLE_FILE_INFORMATION& id,const BY_HANDLE_FILE_INFORMATION& now) {
    return id.dwVolumeSerialNumber==now.dwVolumeSerialNumber &&
        id.nFileIndexHigh==now.nFileIndexHigh && id.nFileIndexLow==now.nFileIndexLow &&
        id.nFileSizeLow==now.nFileSizeLow && id.nFileSizeHigh==now.nFileSizeHigh &&
        CompareFileTime(&id.ftLastWriteTime,&now.ftLastWriteTime)==0;
}

// 读取和修改都针对同一个已核验的句柄。合并期间禁止输入被改写或替换。
winrt::file_handle openPart(const fs::path& path,BY_HANDLE_FILE_INFORMATION& info,bool modify=false) {
    winrt::file_handle file{CreateFileW(path.c_str(),FILE_READ_ATTRIBUTES|(modify?DELETE:0),
        FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr)};
    if (!file || !GetFileInformationByHandle(file.get(),&info) ||
        (info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY))) return {};
    return file;
}

bool movePart(HANDLE file,const fs::path& destination) {
    auto name=fs::absolute(destination).wstring();
    auto bytes=DWORD(name.size()*sizeof(wchar_t));
    std::vector<BYTE> data(sizeof(FILE_RENAME_INFO)+bytes);
    auto info=reinterpret_cast<FILE_RENAME_INFO*>(data.data());
    info->ReplaceIfExists=FALSE;
    info->FileNameLength=bytes;
    std::memcpy(info->FileName,name.data(),bytes);
    return SetFileInformationByHandle(file,FileRenameInfo,info,DWORD(data.size()))!=FALSE;
}
}

Space diskStatus(uintmax_t available,int kbps) {
    const auto bytesPerSecond=uintmax_t(std::clamp(kbps,500,200000)+192)*125;
    const auto reserve=std::max<uintmax_t>(128*mb,32*mb+8*bytesPerSecond);
    if (available<=reserve) return Space::Stop;
    if (available<=std::max<uintmax_t>(512*mb,reserve+60*bytesPerSecond)) return Space::Low;
    return Space::Normal;
}

Space checkDisk(const fs::path& folder,int kbps) {
    std::error_code ec;
    const auto space=fs::space(folder,ec);
    // 部分网络文件夹不报告可用容量，仍由实际写入结果判断。
    return ec ? Space::Normal : diskStatus(space.available,kbps);
}

RecordingFiles::RecordingFiles(const Options& cfg)
    :grouped(cfg.segmentSeconds>0),merge(cfg.autoMerge) {
    if (cfg.directory.empty()) throw Failure{L"请选择保存位置。",S_OK};
    if (cfg.segmentSeconds<0 || cfg.segmentSeconds>7200)
        throw Failure{L"分段时长不能超过 120 分钟。",S_OK};
    fs::create_directories(cfg.directory);
    if (checkDisk(cfg.directory,cfg.quality.kbps)==Space::Stop)
        throw Failure{L"磁盘空间不足，请清理磁盘或更改保存目录。",S_OK};
    const auto stem=timeName();
    for (int n=0;n<1000;++n) {
        auto title=stem+(n?L"_"+std::to_wstring(n):L"");
        auto base=cfg.directory/title;
        output=cfg.directory/(title+L".mp4");
        if (fs::exists(output)||fs::exists(base)||fs::exists(cfg.directory/(title+L".录制中.mp4"))) continue;
        if (grouped && !fs::create_directory(base)) continue;
        folder=grouped?base:cfg.directory;
        return;
    }
    throw Failure{fileError,S_OK};
}

RecordingFiles::~RecordingFiles() {
    // 只移除空的本次会话目录。异常退出、未合并或部分文件被占用时目录保留。
    if (grouped && !folder.empty()) RemoveDirectoryW(folder.c_str());
}

fs::path RecordingFiles::name(int number) const {
    if (!grouped && number==1) return output;
    wchar_t suffix[40]{};
    swprintf_s(suffix,L"_%03d.mp4",number);
    return folder/((grouped?wstring(L"录屏"):output.stem().wstring())+suffix);
}

void RecordingFiles::saved(const fs::path& path) {
    Part part{path};
    part.identified=bool(openPart(path,part.identity));
    parts.push_back(std::move(part));
}

Result RecordingFiles::complete(const wstring& notice,Progress& progress) {
    if (parts.empty()) throw Failure{L"未能生成录制文件。",S_OK};
    const auto& last=parts.back().path;
    const auto message=notice.empty()?wstring{}:notice+L" 已保存 "+std::to_wstring(parts.size())+L" 段。";
    if (parts.size()==1) {
        // 不足一段时直接交付原文件，避免产生一层多余的文件夹。
        auto& part=parts.front();
        BY_HANDLE_FILE_INFORMATION now{};
        auto handle=openPart(last,now,grouped);
        if (!handle || !part.identified) {
            if (!fs::is_regular_file(last))
                return {{},L"录制文件已移动或无法访问，请检查保存目录。"};
            return {last,message.empty()?L"录像已保留在原位置，请检查文件权限。":message,true};
        }
        if (!unchanged(part.identity,now))
            return {{},L"录制文件已被替换或修改，未移动同名文件。"};
        if (grouped && movePart(handle.get(),output)) return {output,message,true};
        return {last,message,true};
    }
    if (!notice.empty() || !merge) return {last,message,true};
    std::vector<fs::path> input;
    std::vector<winrt::file_handle> locked;
    uintmax_t total{};
    for (auto& part:parts) {
        BY_HANDLE_FILE_INFORMATION now{};
        auto& id=part.identity;
        auto handle=openPart(part.path,now);
        if (!part.identified || !handle || !unchanged(id,now))
            return {last,L"分段文件已变化，已取消合并并保留原文件。",true};
        total+=(uint64_t(id.nFileSizeHigh)<<32)|id.nFileSizeLow;
        input.push_back(part.path);
        locked.push_back(std::move(handle));
    }
    std::error_code ec;
    auto space=fs::space(folder,ec);
    if (!ec && space.available<total+std::max<uintmax_t>(64*mb,total/50))
        return {last,L"合并空间不足，已保留全部分段。",true};
    progress.mergePercent=0;
    BY_HANDLE_FILE_INFORMATION verified{};
    try {
        verified=mergeClips(input,output,progress.mergePercent);
    } catch (const Failure& e) {
        return {last,e.message.find(L"已保留")==wstring::npos?e.message+L" 已保留原分段。":e.message,true};
    } catch (...) {
        return {last,L"自动合并失败，已保留全部分段。",true};
    }
    // 只有已完成输出校验且最终文件存在时才可清理原件。
    BY_HANDLE_FILE_INFORMATION published{};
    auto guard=openPart(output,published);
    if (progress.mergePercent!=100 || !guard || !unchanged(verified,published))
        return {last,L"合并验证失败，已保留全部分段。",true};
    locked.clear();
    bool allRemoved=true;
    for (auto& part:parts) {
        BY_HANDLE_FILE_INFORMATION now{};
        auto handle=openPart(part.path,now,true);
        FILE_DISPOSITION_INFO action{TRUE};
        if (!handle || !unchanged(part.identity,now) ||
            !SetFileInformationByHandle(handle.get(),FileDispositionInfo,&action,sizeof action)) allRemoved=false;
    }
    return {output,allRemoved?L"":L"合并成功，部分原分段仍在录制目录中。",true,true};
}
}
