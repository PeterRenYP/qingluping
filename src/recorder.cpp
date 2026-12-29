#include "audio.h"
#include "video.h"
#include "clicks.h"
#include "segments.h"
#include <mfreadwrite.h>
#include <codecapi.h>
#include <winrt/base.h>
#include <timeapi.h>
#include <memory>
#include <future>

namespace rec {
namespace {
constexpr int64_t second = 10000000;
constexpr auto codecError = L"无法进行视频编码，请降低帧率或码率后重试。";
constexpr auto fileError = L"无法写入视频，请检查保存位置和剩余空间。";
constexpr auto soundError = L"无法编码音频，请检查系统媒体组件。";
constexpr auto sampleError = L"无法创建音视频样本。";

// 首次录制时才从系统目录加载，失败时在界面报告原因，避免延迟导入异常结束进程。
void ensureMediaRuntime() {
    static const auto load=[] {
        if (!LoadLibraryExW(L"d3d11.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32))
            return L"无法加载 Direct3D 11，请检查系统图形组件。";
        for (auto dll:{L"mfplat.dll",L"mfreadwrite.dll"})
            if (!LoadLibraryExW(dll,nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32))
                return L"缺少 Windows 媒体组件，请在“可选功能”中安装媒体功能包。";
        return static_cast<const wchar_t*>(nullptr);
    }();
    if (load) throw Failure{load,S_OK};
}

struct Runtime {
    winrt::handle clock;
    bool period{};
    Runtime() {
        ensureMediaRuntime();
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        HRESULT hr = MFStartup(MF_VERSION);
        if (FAILED(hr)) winrt::uninit_apartment();
        check(hr,L"无法启动系统媒体服务，请检查 Windows 媒体功能。");
        // 优先使用线程自己的高精度等待对象，避免老版 Windows 10 全局提高计时器频率。
        clock.attach(CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_MODIFY_STATE|SYNCHRONIZE));
        if (!clock) period=timeBeginPeriod(1)==TIMERR_NOERROR;
    }
    void wait(int64_t ticks) {
        if (ticks<=0) return;
        if (clock) {
            LARGE_INTEGER due{};
            due.QuadPart=-ticks;
            if (SetWaitableTimer(clock.get(),&due,0,nullptr,nullptr,FALSE) &&
                WaitForSingleObject(clock.get(),INFINITE)==WAIT_OBJECT_0) return;
            clock.close();
            period=timeBeginPeriod(1)==TIMERR_NOERROR;
        }
        Sleep(DWORD(std::max<int64_t>(1,ticks/10000)));
    }
    ~Runtime() { if (period) timeEndPeriod(1); MFShutdown(); winrt::uninit_apartment(); }
};

// 独占创建新文件。成功封装后再改为最终文件名，绝不覆盖已有视频。
struct Destination {
    fs::path temporary;
    fs::path finalName;
    ComPtr<IMFByteStream> stream;
    bool keep = false;
    explicit Destination(const fs::path& path) : finalName(path) {
        temporary=path;
        temporary.replace_extension(L".录制中.mp4");
        if (fs::exists(finalName)) throw Failure{L"保存目录出现同名文件，已保留原录像。",S_OK};
        check(MFCreateFile(MF_ACCESSMODE_READWRITE,MF_OPENMODE_FAIL_IF_EXIST,
                           MF_FILEFLAGS_NONE,temporary.c_str(),&stream),fileError);
    }
    void close() {
        if (stream) { stream->Close(); stream.Reset(); }
    }
    ~Destination() {
        close();
        if (!keep) DeleteFileW(temporary.c_str());
    }
    fs::path save() {
        close();
        keep = true;
        if (!MoveFileW(temporary.c_str(),finalName.c_str()))
            throw Failure{L"视频已封装，重命名失败，请查看目录中带“录制中”的文件。",S_OK};
        return finalName;
    }
};

ComPtr<IMFMediaType> videoFormat(const GUID& subtype, int w, int h, Quality q) {
    ComPtr<IMFMediaType> type;
    check(MFCreateMediaType(&type),codecError);
    check(type->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video),codecError);
    check(type->SetGUID(MF_MT_SUBTYPE,subtype),codecError);
    check(type->SetUINT32(MF_MT_INTERLACE_MODE,MFVideoInterlace_Progressive),codecError);
    check(MFSetAttributeSize(type.Get(),MF_MT_FRAME_SIZE,w,h),codecError);
    check(MFSetAttributeRatio(type.Get(),MF_MT_FRAME_RATE,q.fps,1),codecError);
    check(MFSetAttributeRatio(type.Get(),MF_MT_PIXEL_ASPECT_RATIO,1,1),codecError);
    type->SetUINT32(MF_MT_VIDEO_PRIMARIES,MFVideoPrimaries_BT709);
    type->SetUINT32(MF_MT_YUV_MATRIX,MFVideoTransferMatrix_BT709);
    type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE,MFNominalRange_16_235);
    if (subtype == MFVideoFormat_H264) {
        check(type->SetUINT32(MF_MT_AVG_BITRATE,q.kbps*1000),codecError);
        check(type->SetUINT32(MF_MT_MPEG2_PROFILE,eAVEncH264VProfile_High),codecError);
    } else {
        type->SetUINT32(MF_MT_DEFAULT_STRIDE,w);
        type->SetUINT32(MF_MT_SAMPLE_SIZE,w*h*3/2);
        type->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES,TRUE);
    }
    return type;
}

ComPtr<IMFMediaType> audioFormat(bool compressed) {
    ComPtr<IMFMediaType> type;
    check(MFCreateMediaType(&type),soundError);
    check(type->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Audio),soundError);
    check(type->SetGUID(MF_MT_SUBTYPE,compressed ? MFAudioFormat_AAC : MFAudioFormat_PCM),soundError);
    check(type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS,2),soundError);
    check(type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE,16),soundError);
    check(type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND,sampleRate),soundError);
    check(type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,compressed ? 24000 : sampleRate*4),soundError);
    if (!compressed) type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT,4);
    else type->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE,0);
    return type;
}

struct Format {
    ComPtr<ID3D11Device> device;
    int width{},height{};
    bool accelerated{};
    explicit Format(Video& source) : device(source.device()), width(source.width()),
        height(source.height()), accelerated(source.gpuFrames()) {}
};

class Writer {
    ComPtr<IMFSinkWriter> sink;
    ComPtr<IMFDXGIDeviceManager> manager;
    ComPtr<IMFMediaBuffer> silence;
    DWORD picture{}, sound{};
    int64_t audioFrames{};
    bool gpu{};
    void write(DWORD stream, IMFMediaBuffer* buffer, int64_t time, int64_t duration) {
        ComPtr<IMFSample> sample;
        check(MFCreateSample(&sample),sampleError);
        check(sample->AddBuffer(buffer),sampleError);
        check(sample->SetSampleTime(time),sampleError);
        check(sample->SetSampleDuration(duration),sampleError);
        check(sink->WriteSample(stream,sample.Get()),L"写入失败，请检查磁盘空间或降低录制参数。");
    }
public:
    Writer(Destination& target, const Format& video, Quality quality, bool hasSound, bool useGpu) : gpu(useGpu) {
        ComPtr<IMFAttributes> settings;
        check(MFCreateAttributes(&settings,6),codecError);
        settings->SetGUID(MF_TRANSCODE_CONTAINERTYPE,MFTranscodeContainerType_MPEG4);
        settings->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS,gpu);
        settings->SetUINT32(MF_LOW_LATENCY,TRUE);
        if (gpu) {
            UINT token{};
            check(MFCreateDXGIDeviceManager(&token,&manager),codecError);
            check(manager->ResetDevice(video.device.Get(),token),codecError);
            check(settings->SetUnknown(MF_SINK_WRITER_D3D_MANAGER,manager.Get()),codecError);
        }
        check(MFCreateSinkWriterFromURL(nullptr,target.stream.Get(),settings.Get(),&sink),fileError);
        auto out = videoFormat(MFVideoFormat_H264,video.width,video.height,quality);
        auto in = videoFormat(MFVideoFormat_NV12,video.width,video.height,quality);
        check(sink->AddStream(out.Get(),&picture),codecError);
        if (hasSound) check(sink->AddStream(audioFormat(true).Get(),&sound),soundError);
        check(sink->SetInputMediaType(picture,in.Get(),nullptr),codecError);
        if (hasSound) check(sink->SetInputMediaType(sound,audioFormat(false).Get(),nullptr),soundError);
        check(sink->BeginWriting(),codecError);
    }
    ComPtr<IMFMediaBuffer> data(Video& video) { return video.buffer(gpu); }
    void frame(IMFMediaBuffer* data, int64_t time, int64_t duration) {
        write(picture,data,time,duration);
    }
    void audioUntil(Audio& audio, int64_t now, int64_t offset, bool flush=false) {
        // 在整条时间线上取整，相邻分段共享同一个采样边界。
        int64_t end = std::max<int64_t>(0,now)*sampleRate/second-offset;
        const bool muted=audio.silent();
        // 实时切换需要保留音轨。静音时按 40 毫秒批量提交同一只读零缓冲，切换时精确补齐尾部。
        const int count=muted?chunkFrames*4:chunkFrames;
        while (end-audioFrames >= count || (flush && end>audioFrames)) {
            int n = int(std::min<int64_t>(count,end-audioFrames));
            ComPtr<IMFMediaBuffer> buffer;
            if (muted && n==count && silence) buffer=silence;
            else {
                check(MFCreateMemoryBuffer(n*4,&buffer),soundError);
                BYTE* dest{};
                check(buffer->Lock(&dest,nullptr,nullptr),soundError);
                try {
                    if (muted) std::memset(dest,0,n*4);
                    else audio.block(offset+audioFrames,{reinterpret_cast<int16_t*>(dest),size_t(n)*2});
                } catch (...) { buffer->Unlock(); throw; }
                check(buffer->Unlock(),soundError);
                check(buffer->SetCurrentLength(n*4),soundError);
                if (muted && n==count) silence=buffer;
            }
            const int64_t start = audioFrames*second/sampleRate;
            write(sound,buffer.Get(),start,(audioFrames+n)*second/sampleRate-start);
            audioFrames += n;
        }
    }
    void finish() {
        check(sink->Finalize(),L"视频封装失败，已保留录制中的文件。请检查磁盘空间。");
        sink.Reset();
    }
};

wstring explain(const Failure& error) {
    if (!FAILED(error.code)) return error.message;
    wchar_t code[32]{};
    swprintf_s(code,L"（0x%08X）",unsigned(error.code));
    return error.message + code;
}

// 每段从时间零开始写 MP4，音频采样位置始终相对于整次录制。
struct Clip {
    fs::path path;
    std::unique_ptr<Destination> file;
    std::unique_ptr<Writer> writer;
    int64_t start{};
    int64_t frameIndex=1;
    int fps{};
    bool hardware{};
    ComPtr<IMFMediaBuffer> held;
    int64_t heldTime{};
    void open(const Options& opt,const Format& format,bool track,bool gpu) {
        writer.reset();
        file.reset();
        file = std::make_unique<Destination>(path);
        writer = std::make_unique<Writer>(*file,format,opt.quality,track,gpu);
        hardware = gpu;
    }
    Clip(fs::path destination,const Options& opt,const Format& format,bool audioTrack)
        : path(std::move(destination)),fps(opt.quality.fps) {
        if (format.accelerated) {
            try { open(opt,format,audioTrack,true); return; }
            catch (const Failure&) {}
        }
        open(opt,format,audioTrack,false);
    }
    void first(Video& video,const Options& opt,bool audioTrack,Clicks& clicks,Progress& progress) {
        video.update();
        if (!video.compose(clicks,progress)) progress.clickWarning=true;
        try { push(video,0); }
        catch (const Failure&) {
            if (!hardware) throw;
            open(opt,Format(video),audioTrack,false);
            push(video,0);
        }
    }
    void push(Video& video,int64_t time) {
        auto frame = writer->data(video);
        // 低帧率时延后一帧提交，停止时才能把最后一帧精确截到实际停止时间。
        if (fps<16) {
            if (held) writer->frame(held.Get(),heldTime,time-heldTime);
            heldTime=time;
            held=std::move(frame);
        } else writer->frame(frame.Get(),time,frameIndex*second/fps-time);
    }
    void flushVideo(int64_t elapsed) {
        if (held) {
            writer->frame(held.Get(),heldTime,std::max<int64_t>(10000,elapsed-start-heldTime));
            held.Reset();
        }
    }
    void sound(Audio& audio,int64_t now,bool flush=false) {
        writer->audioUntil(audio,now,start*sampleRate/second,flush);
    }
    fs::path finish() {
        writer->finish();
        writer.reset();
        return file->save();
    }
};

void validate(Options& cfg,int w,int h) {
    if (cfg.autoBitrate) cfg.quality.kbps = recommend(cfg.scene,w,h,cfg.quality.fps).kbps;
    if (!cfg.quality.valid()) throw Failure{L"帧率应为 1–240 帧/秒，码率应为 0.5–200 兆比特/秒。", S_OK};
    if (cfg.sound == Sound::Process && cfg.followWindow) {
        cfg.program = windowProgram(cfg.source);
        if (!cfg.program.pid) throw Failure{L"无法跟随窗口声音，请手动选择进程。", S_OK};
    }
    if (cfg.sound == Sound::Process && !sameProgram(cfg.program))
        throw Failure{L"请重新选择要录制声音的进程。", S_OK};
}

bool soundChanged(const Options& a,const Options& b) {
    return a.microphone!=b.microphone || (a.microphone && a.microphoneId!=b.microphoneId) ||
        a.sound!=b.sound || (a.sound==Sound::Process &&
        (a.program.pid!=b.program.pid || a.program.birth!=b.program.birth));
}

struct Apartment {
    Apartment() { winrt::init_apartment(winrt::apartment_type::multi_threaded); }
    ~Apartment() { winrt::uninit_apartment(); }
};

// 下一段在独立线程上打开编码器。只有成功送入首帧后，才接替当前段。
auto prepareClip(const fs::path& path,const Options& options,Video& video,bool hasAudio) {
    return std::async(std::launch::async,[path,options,format=Format(video),hasAudio]{
        Apartment scope;
        return std::make_unique<Clip>(path,options,format,hasAudio);
    });
}

Result run(Options& cfg,Progress& progress) {
    if (progress.stop) return {{},L"已取消录制。"};
    Runtime runtime;
    auto video = std::make_unique<Video>(cfg.source,nullptr,cfg.resolution,cfg.quality.fps);
    auto publishSize = [&] {
        auto input=video->inputSize();
        progress.inputWidth=input.width;
        progress.inputHeight=input.height;
        progress.width=video->width();
        progress.height=video->height();
    };
    publishSize();
    validate(cfg,video->width(),video->height());
    // 设备激活与首帧等待并行。预留 AAC 音轨时，无声状态无需启动音频线程。
    const bool hasAudio = progress.changes || cfg.microphone || cfg.sound!=Sound::None;
    std::unique_ptr<Audio> audio;
    if (hasAudio) audio = std::make_unique<Audio>(cfg,progress);
    int64_t waitBegan = now100ns();
    while (!video->update()) {
        if (progress.stop) return {{},L"已取消录制。"};
        if (video->closed() || now100ns()-waitBegan > 5*second)
            throw Failure{L"未收到画面，请检查窗口是否已还原且允许录制。", S_OK};
        runtime.wait(50000);
    }
    if (audio) audio->waitReady();
    if (progress.stop) return {{},L"已取消录制。"};
    RecordingFiles files(cfg);
    int sequence=1;
    auto clip = std::make_unique<Clip>(files.name(sequence),cfg,Format(*video),hasAudio);
    if (progress.stop) return {{},L"已取消录制。"};
    Clicks clicks;
    clip->first(*video,cfg,hasAudio,clicks,progress);
    const int64_t origin = now100ns();
    if (audio) {
        audio->start(origin);
        progress.endpointAudio=audio->endpointOnly();
    }
    // 从写入第一帧开始保护录制数据，即使封装异常也保留临时文件供恢复。
    clip->file->keep=true;
    if (!clicks.start()) progress.clickWarning=true;
    progress.active = true;
    if (progress.changes) progress.changes->complete(cfg);
    progress.frames = 1;
    int64_t previewTime=0, lastCheck=0, elapsed=0, deadline=0;
    bool previewPending=false,previewEnabled=false;
    int64_t loadCheck=second*2;
    unsigned lastMissed=0;
    wstring notice;
    std::optional<Options> next;
    std::unique_ptr<Video> candidate;
    std::unique_ptr<Audio> nextAudio;
    bool candidateReady=false;
    std::future<std::unique_ptr<Clip>> scheduled;
    const int64_t interval=cfg.segmentSeconds*second;
    int64_t nextSpaceCheck=0;
    // 旧段延后 80 毫秒收齐最后一批音频，随后后台封装，采集线程继续写新段。
    std::unique_ptr<Clip> tail;
    std::future<fs::path> finalizing;
    auto finishPrevious=[&](bool wait) {
        if (tail && (wait || elapsed>=clip->start+800000)) {
            if (audio) tail->sound(*audio,clip->start,true);
            finalizing=std::async(std::launch::async,[previous=std::move(tail)]() mutable {
                Apartment scope;
                auto path=previous->finish();
                previous.reset();
                return path;
            });
        }
        if (finalizing.valid() && (wait || finalizing.wait_for(std::chrono::seconds(0))==std::future_status::ready)) {
            files.saved(finalizing.get());
            ++progress.savedSegments;
        }
    };
    auto rotate=[&](std::unique_ptr<Clip> replacement) {
        finishPrevious(true);
        replacement->start=elapsed;
        replacement->file->keep=true;
        clip->flushVideo(elapsed);
        tail=std::move(clip);
        clip=std::move(replacement);
        progress.segment=++sequence;
        ++progress.frames;
    };
    try {
        while (!progress.stop) {
            elapsed = now100ns()-origin;
            progress.elapsedMs = elapsed/10000;
            clicks.receive(video->pointerTarget(),progress.recorderPid,progress.controlsVisibleFrom==INT64_MAX);
            finishPrevious(false);
            if (elapsed>=nextSpaceCheck) {
                nextSpaceCheck=elapsed+second;
                const auto disk=checkDisk(cfg.directory,cfg.quality.kbps);
                progress.lowSpace=disk!=Space::Normal;
                if (disk==Space::Stop) {notice=L"磁盘空间不足，已提前停止录制。";break;}
            }
            if (progress.changes) {
                // 新来源收到首帧之前，原画面和声音继续录制。任一步失败均不提交部分设置。
                bool ready = false;
                wstring reason;
                try {
                    if (!next) {
                        next = progress.changes->take();
                        if (next) {
                            // 录制线程也拒绝画质和保存策略变更，避免快捷键或延后送达的消息绕过禁用状态。
                            if (!sameRecordingSettings(*next,cfg))
                                throw Failure{lockedReason,S_OK};
                            next->quality=cfg.quality;
                            validate(*next,video->width(),video->height());
                            if (soundChanged(cfg,*next))
                                nextAudio=std::make_unique<Audio>(*next,progress);
                            candidateReady=false;
                            if (cfg.source.window!=next->source.window ||
                                cfg.source.monitor!=next->source.monitor || cfg.source.pid!=next->source.pid) {
                                candidate=std::make_unique<Video>(next->source,video.get());
                                deadline=elapsed+3*second;
                            }
                        }
                    }
                    if (next) {
                        if (candidate && (candidate->closed() || (!candidateReady && elapsed>deadline)))
                            throw Failure{L"新画面不可用，已保留原设置。", S_OK};
                        if (candidate && !candidateReady) candidateReady=candidate->update();
                        if ((!candidate || candidateReady) && (!nextAudio || nextAudio->ready())) {
                            if (nextAudio) nextAudio->start(origin);
                            ready=true;
                        }
                    }
                } catch (const Failure& error) { reason = explain(error); }
                  catch (const winrt::hresult_error& e) { reason = explain({L"无法切换画面。",e.code()}); }
                  catch (...) { reason = L"无法切换，已保留原设置。"; }
                if (!reason.empty()) {
                    candidate.reset(); nextAudio.reset(); next.reset();
                    progress.changes->complete(cfg,reason);
                } else if (ready) {
                    elapsed = now100ns()-origin;
                    if (nextAudio) {
                        finishPrevious(true);
                        audio->finish();
                        clip->sound(*audio,elapsed,true);
                        audio = std::move(nextAudio);
                        progress.endpointAudio=audio->endpointOnly();
                        progress.pcLevel=0;
                        progress.micLevel=0;
                    }
                    if (candidate) {
                        clicks.clear();
                        video=std::move(candidate);
                    }
                    publishSize();
                    cfg = std::move(*next);
                    next.reset();
                    lastCheck=previewTime=0;
                    previewPending=false;
                    progress.changes->complete(cfg);
                }
            }
            if (elapsed >= lastCheck) {
                lastCheck = elapsed + second/4;
                publishSize();
                if (video->closed()) { notice = L"录制窗口已关闭。"; break; }
                if (cfg.sound == Sound::Process && !sameProgram(cfg.program)) {
                    notice = L"声音进程已退出。"; break;
                }
                progress.minimized=cfg.source.window && IsIconic(cfg.source.window);
                if (progress.minimized) clicks.clear();
            }
            if (elapsed>=loadCheck) {
                // 连续掉帧时减少预览负载，保留用户指定的编码参数。短暂抖动无需提示。
                const unsigned missed=progress.missed.load();
                const unsigned delta=missed-lastMissed;
                if (delta>=std::max(2u,unsigned(clip->fps)/10)) progress.overloaded=true;
                else if (!delta) progress.overloaded=false;
                lastMissed=missed;
                loadCheck=elapsed+2*second;
            }
            // 按每段的实际起点计时。只切换录制源或收音方式时不重置定时器。
            if (interval) {
                const int64_t until=clip->start+interval-elapsed;
                if (until<=std::min(second,interval/4) && !scheduled.valid())
                    scheduled=prepareClip(files.name(sequence+1),cfg,*video,hasAudio);
                if (until<=0 && scheduled.valid() &&
                    scheduled.wait_for(std::chrono::seconds(0))==std::future_status::ready) {
                    auto replacement=scheduled.get();
                    if (progress.stop) break;
                    replacement->first(*video,cfg,hasAudio,clicks,progress);
                    rotate(std::move(replacement));
                }
            }
            if (audio) clip->sound(*audio,elapsed-800000);
            int64_t local = elapsed-clip->start;
            int64_t due = clip->frameIndex*second/clip->fps;
            const bool wanted=progress.preview && progress.preview->wanted();
            if (!wanted && previewEnabled) {
                video->pausePreview();
                previewPending=false;
                previewTime=0;
            }
            previewEnabled=wanted;
            if (wanted && (previewPending || elapsed>=previewTime)) {
                // GPU 回读未结束时下轮再取，编码线程不等待预览。
                if (!previewPending) previewTime=elapsed+second/(progress.overloaded?4:12);
                previewPending=!video->preview(*progress.preview);
            }
            if (local < due) {
                // 扣除写盘、音频和缩略图处理耗时，按绝对帧时刻等待，避免慢帧继续累积漂移。
                const bool fetching=previewPending && wanted;
                const int64_t cap=fetching?25000:next?50000:200000;
                const auto remaining=origin+clip->start+due-now100ns();
                runtime.wait(std::min(remaining,cap));
                continue;
            }
            int64_t actual = std::max(clip->frameIndex,local*clip->fps/second);
            if (actual > clip->frameIndex) progress.missed += unsigned(actual-clip->frameIndex);
            if (!progress.minimized) video->update();
            if (!video->compose(clicks,progress)) progress.clickWarning=true;
            int64_t time = actual*second/clip->fps;
            clip->frameIndex = actual+1;
            clip->push(*video,time);
            ++progress.frames;
        }
        elapsed = now100ns()-origin;
        finishPrevious(true);
        if (audio) {
            audio->finish();
            clip->sound(*audio,elapsed,true);
        }
    } catch (const Failure& failure) { notice = explain(failure); }
      catch (const winrt::hresult_error& e) { notice = explain({L"画面采集中断。",e.code()}); }
      catch (const std::exception&) { notice=L"写入分段失败，已停止录制。"; }
    progress.active = false;
    clicks.stop();
    progress.elapsedMs = elapsed/10000;
    // 先结束采集、释放待写分段。合并期间无需持有麦克风或录屏权限。
    scheduled={};
    candidate.reset();
    nextAudio.reset();
    try { finishPrevious(true); }
    catch (...) { notice=L"上一段封装异常，请检查带“录制中”的文件。"; }
    audio.reset();
    video.reset();
    clip->flushVideo(elapsed);
    files.saved(clip->finish());
    ++progress.savedSegments;
    clip.reset();
    return files.complete(notice,progress);
}
}

Result record(Options options, Progress& progress) noexcept {
    try { return run(options,progress); }
    catch (const Failure& error) { progress.active = false; return {{},explain(error)}; }
    catch (const fs::filesystem_error&) { progress.active = false; return {{},fileError}; }
    catch (const winrt::hresult_error& e) {
        progress.active = false;
        return {{},explain({L"无法捕获画面，请检查窗口和录制权限。",e.code()})};
    }
    catch (...) { progress.active = false; return {{},L"录制异常中止，请检查资源和磁盘空间。"}; }
}
}
