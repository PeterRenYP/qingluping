#include "merge.h"
#include <array>
#include <limits>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include <winrt/base.h>

namespace rec {
namespace {
using Microsoft::WRL::ComPtr;
constexpr auto inputError = L"无法读取录制分段，请检查文件是否完整。";
constexpr auto outputError = L"写入合并文件失败，请检查保存目录和磁盘空间。";
constexpr auto incompatible = L"分段的画面或声音格式不一致，无法无损合并。";
constexpr auto invalid = L"分段中的音视频数据不完整，无法合并。";
constexpr auto verificationError = L"合并视频未通过完整性校验，已保留原分段。";
constexpr auto existsError = L"目标文件已存在，请另选合并文件名。";
constexpr int video = 0, audio = 1;
using Types = std::array<ComPtr<IMFMediaType>,2>;

void require(bool ok,const wchar_t* message) {
    if (!ok) throw Failure{message,S_OK};
}

int64_t addTime(int64_t start,int64_t delta) {
    require(start>=0 && delta>=0 && start<=std::numeric_limits<int64_t>::max()-delta,invalid);
    return start+delta;
}

// 在目标目录独占创建临时文件，验证前不对最终文件名做任何写操作。
class PendingFile {
    fs::path path;
    bool owned=false;
public:
    ComPtr<IMFByteStream> stream;
    explicit PendingFile(const fs::path& output) {
        require(!output.filename().empty(),outputError);
        require(!fs::exists(output),existsError);
        GUID id{};
        check(CoCreateGuid(&id),outputError);
        wchar_t unique[40]{};
        require(StringFromGUID2(id,unique,40)>0,outputError);
        path=output.parent_path()/(wstring(L".合并中_")+unique+L".mp4");
        check(MFCreateFile(MF_ACCESSMODE_READWRITE,MF_OPENMODE_FAIL_IF_EXIST,
            MF_FILEFLAGS_NONE,path.c_str(),&stream),outputError);
        owned=true;
    }
    ~PendingFile() {
        if (stream) { stream->Close(); stream.Reset(); }
        if (owned) DeleteFileW(path.c_str());
    }
    const fs::path& close() {
        // MP4 写入器在 Finalize 成功后已封装并关闭文件，不能对已关闭的流再次 Flush。
        stream.Reset();
        return path;
    }
    void publish(const fs::path& output) {
        // 不使用 REPLACE_EXISTING。校验过程中同名文件突然出现也不得覆盖。
        if (!MoveFileExW(path.c_str(),output.c_str(),MOVEFILE_WRITE_THROUGH)) {
            DWORD error=GetLastError();
            throw Failure{error==ERROR_FILE_EXISTS||error==ERROR_ALREADY_EXISTS ? existsError:outputError,
                          HRESULT_FROM_WIN32(error)};
        }
        owned=false;
    }
};

// 只比较影响解码的参数。各段的实测平均码率会随画面内容变化。
void compatible(const Types& expected,const Types& actual) {
    require(bool(expected[audio])==bool(actual[audio]),incompatible);
    auto sameField=[&](int index,const GUID& key) {
        BOOL match=FALSE;
        PROPVARIANT value{};
        check(expected[index]->GetItem(key,&value),incompatible);
        HRESULT hr=actual[index]->CompareItem(key,value,&match);
        PropVariantClear(&value);
        require(SUCCEEDED(hr)&&match,incompatible);
    };
    sameField(video,MF_MT_FRAME_SIZE);
    sameField(video,MF_MT_MPEG_SEQUENCE_HEADER);
    if (actual[audio]) {
        sameField(audio,MF_MT_AUDIO_SAMPLES_PER_SECOND);
        sameField(audio,MF_MT_AUDIO_NUM_CHANNELS);
        sameField(audio,MF_MT_USER_DATA);
    }
}

struct Statistics {
    std::array<uint64_t,2> samples{};
    std::array<int64_t,2> end{};
    int64_t duration() const {return std::max(end[video],end[audio]);}
};

class Reader {
    ComPtr<IMFSourceReader> reader;
    std::array<DWORD,2> id{};
public:
    Types types;
    int64_t duration{};
    explicit Reader(const fs::path& file) {
        ComPtr<IMFAttributes> settings;
        check(MFCreateAttributes(&settings,1),inputError);
        check(settings->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS,TRUE),inputError);
        check(MFCreateSourceReaderFromURL(file.c_str(),settings.Get(),&reader),inputError);
        PROPVARIANT length{};
        check(reader->GetPresentationAttribute(DWORD(MF_SOURCE_READER_MEDIASOURCE),MF_PD_DURATION,&length),inputError);
        if (length.vt==VT_UI8 && length.uhVal.QuadPart<=uint64_t(INT64_MAX))
            duration=int64_t(length.uhVal.QuadPart);
        PropVariantClear(&length);
        require(duration>0,invalid);
        for (DWORD i=0;i<=2;++i) {
            ComPtr<IMFMediaType> type;
            auto hr=reader->GetNativeMediaType(i,0,&type);
            if (hr==MF_E_INVALIDSTREAMNUMBER) break;
            check(hr,inputError);
            GUID major{},subtype{};
            check(type->GetMajorType(&major),inputError);
            check(type->GetGUID(MF_MT_SUBTYPE,&subtype),inputError);
            int index;
            if (major==MFMediaType_Video && subtype==MFVideoFormat_H264) index=video;
            else if (major==MFMediaType_Audio && subtype==MFAudioFormat_AAC) index=audio;
            else throw Failure{incompatible,S_OK};
            require(!types[index],incompatible);
            types[index]=type;
            id[index]=i;
            check(reader->SetCurrentMediaType(i,nullptr,type.Get()),inputError);
            check(reader->SetStreamSelection(i,TRUE),inputError);
        }
        require(types[video]!=nullptr,incompatible);
    }

    // 原生类型读取，每次只持有当前压缩样本。按轨道的实际编号处理，音轨可能排在视频之前。
    template<class Visit>
    Statistics scan(Visit visit) {
        Statistics result;
        bool eof[2]={false,!types[audio]};
        while (!eof[video] || !eof[audio]) {
            DWORD stream{},flags{};
            LONGLONG stamp{};
            ComPtr<IMFSample> sample;
            check(reader->ReadSample(DWORD(MF_SOURCE_READER_ANY_STREAM),0,&stream,&flags,&stamp,&sample),inputError);
            require(!(flags&(MF_SOURCE_READERF_ERROR|MF_SOURCE_READERF_NEWSTREAM|
                    MF_SOURCE_READERF_NATIVEMEDIATYPECHANGED|MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)),invalid);
            int index=stream==id[video]?video:audio;
            require(stream==id[index] && !eof[index],invalid);
            if (flags&MF_SOURCE_READERF_ENDOFSTREAM) eof[index]=true;
            if (!sample) continue;
            DWORD bytes{};
            require(SUCCEEDED(sample->GetTotalLength(&bytes)) && bytes>0,invalid);
            LONGLONG length{};
            check(sample->GetSampleTime(&stamp),invalid);
            check(sample->GetSampleDuration(&length),invalid);
            require(length>0,invalid);
            result.end[index]=std::max(result.end[index],addTime(stamp,length));
            ++result.samples[index];
            visit(index,sample.Get(),stamp,result.duration());
        }
        require(result.samples[video] && (!types[audio]||result.samples[audio]),invalid);
        return result;
    }
};

struct Muxer {
    ComPtr<IMFSinkWriter> writer;
    std::array<DWORD,2> id{};
    Muxer(IMFByteStream* file,const Types& types) {
        ComPtr<IMFAttributes> settings;
        check(MFCreateAttributes(&settings,2),outputError);
        check(settings->SetGUID(MF_TRANSCODE_CONTAINERTYPE,MFTranscodeContainerType_MPEG4),outputError);
        check(settings->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS,TRUE),outputError);
        check(MFCreateSinkWriterFromURL(nullptr,file,settings.Get(),&writer),outputError);
        // 输入和输出均为同一压缩媒体类型，不经过解码器或编码器。
        for (int i:{video,audio}) if (types[i])
            check(writer->AddStream(types[i].Get(),&id[i]),incompatible);
        for (int i:{video,audio}) if (types[i])
            check(writer->SetInputMediaType(id[i],types[i].Get(),nullptr),incompatible);
        check(writer->BeginWriting(),outputError);
    }
    void write(int index,IMFSample* sample,int64_t pts,int64_t offset) {
        check(sample->SetSampleTime(addTime(pts,offset)),invalid);
        // B 帧的解码时间与显示时间可能不同，必须平移相同的量。
        UINT64 dts{};
        if (SUCCEEDED(sample->GetUINT64(MFSampleExtension_DecodeTimestamp,&dts))) {
            require(dts<=uint64_t(INT64_MAX),invalid);
            check(sample->SetUINT64(MFSampleExtension_DecodeTimestamp,addTime(int64_t(dts),offset)),invalid);
        }
        check(writer->WriteSample(id[index],sample),outputError);
    }
};

BY_HANDLE_FILE_INFORMATION merge(const std::vector<fs::path>& files,const fs::path& output,std::atomic<int>& percent) {
    require(files.size()>=2,L"至少需要两个录制分段。");
    PendingFile result(output);
    Types original;
    Statistics expected;
    {
        std::optional<Muxer> mux;
        for (size_t i=0;i<files.size();++i) {
            Reader part(fs::absolute(files[i]));
            if (!mux) {
                original=part.types;
                mux.emplace(result.stream.Get(),original);
            } else compatible(original,part.types);
            // 两路共享同一分段起点。音频按 AAC 帧编码，末尾常比视频多或少十几毫秒。
            int64_t offset=expected.duration();
            auto stats=part.scan([&](int index,IMFSample* sample,int64_t pts,int64_t position) {
                mux->write(index,sample,pts,offset);
                auto fraction=std::min(1.,double(position)/part.duration);
                percent.store(int(75.*(double(i)+fraction)/double(files.size())),std::memory_order_relaxed);
            });
            for (int j:{video,audio}) if (original[j]) {
                expected.samples[j]+=stats.samples[j];
                expected.end[j]=addTime(offset,stats.end[j]);
            }
        }
        check(mux->writer->Finalize(),outputError);
    }
    BY_HANDLE_FILE_INFORMATION verified{};
    {
        const auto& pending=result.close();
        winrt::file_handle lock{CreateFileW(pending.c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ,
            nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr)};
        require(lock && GetFileInformationByHandle(lock.get(),&verified) &&
            !(verified.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT),verificationError);
        Reader verify(pending);
        compatible(original,verify.types);
        auto actual=verify.scan([&](int,IMFSample*,int64_t,int64_t position) {
            percent.store(75+int(24.*std::min(1.,double(position)/verify.duration)),std::memory_order_relaxed);
        });
        // 重读封装后的实际样本并核对轨道时长，允许容器时间基转换的微小舍入误差。
        constexpr int64_t tolerance=50000; // 5 毫秒
        require(actual.samples==expected.samples &&
            std::abs(verify.duration-expected.duration())<=tolerance,verificationError);
        for (int j:{video,audio})
            require(std::abs(actual.end[j]-expected.end[j])<=tolerance,verificationError);
    }
    result.publish(output);
    percent.store(100);
    return verified;
}
}

BY_HANDLE_FILE_INFORMATION mergeClips(const std::vector<fs::path>& files,const fs::path& output,std::atomic<int>& percent) {
    percent.store(0);
    try { return merge(files,fs::absolute(output),percent); }
    catch (const Failure&) { throw; }
    catch (const fs::filesystem_error&) { throw Failure{L"无法访问合并路径，请检查目录和文件权限。",S_OK}; }
    catch (...) { throw Failure{L"合并未完成，已保留原分段。",S_OK}; }
}
}
