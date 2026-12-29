#include "audio.h"
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>
#include <avrt.h>
#include <wrl.h>
#include <winrt/base.h>
#include <thread>
#include <future>

namespace rec {
using namespace Microsoft::WRL;

void Track::add(int64_t offset, std::span<const int16_t> data) {
    if (data.empty() || data.size()%2) return;
    std::scoped_lock guard(lock);
    // 驱动时间戳有少量抖动，连续音频沿用上一个包的终点；真正的间断仍保留。
    if (next >= 0 && std::abs(offset - next) < sampleRate / 250) offset = next;
    if (!parts.empty() && offset < parts.back().offset) return;
    next = offset + int64_t(data.size() / 2);
    while (!parts.empty() && parts.front().offset + sampleRate * 10 < offset) parts.pop_front();
    // 循环使用已消费的音频块，避免每个设备每秒上百次分配。
    auto& packet=parts.emplace_back();
    packet.offset=offset;
    if (!spare.empty()) {
        packet.data=std::move(spare.back());
        spare.pop_back();
    }
    packet.data.assign(data.begin(),data.end());
}

void Track::read(int64_t offset, std::span<int16_t> output) {
    std::fill(output.begin(), output.end(), int16_t{});
    const int64_t end = offset + int64_t(output.size() / 2);
    std::scoped_lock guard(lock);
    while (!parts.empty()) {
        auto& p = parts.front();
        if (p.offset >= end) break;
        int64_t last = p.offset + int64_t(p.data.size() / 2);
        int64_t from = std::max(offset, p.offset), to = std::min(end, last);
        if (to > from) std::copy_n(p.data.data() + 2*(from-p.offset), 2*(to-from),
                                   output.data() + 2*(from-offset));
        if (last > end) break;
        if (spare.size()<32) spare.push_back(std::move(p.data));
        parts.pop_front();
    }
}

void mix(std::span<int16_t> a, std::span<const int16_t> b) {
    // 安静片段保持原音量，两个声源同时很响时软限幅，防止整数回绕爆音。
    for (size_t i = 0; i < std::min(a.size(),b.size()); ++i) {
        int value = int(a[i]) + b[i];
        int peak = std::abs(value);
        if (peak > 28000) {
            int reduced = 28000 + 4767 * (peak - 28000) / (peak - 28000 + 4767);
            value = value < 0 ? -reduced : reduced;
        }
        a[i] = int16_t(value);
    }
}

namespace {
class Activation final : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
    IActivateAudioInterfaceCompletionHandler, FtmBase> {
public:
    winrt::handle done{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    HRESULT result = E_FAIL;
    ComPtr<IAudioClient> client;
    STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation* op) override {
        ComPtr<IUnknown> activated;
        HRESULT hr = op->GetActivateResult(&result, &activated);
        if (FAILED(hr)) result = hr;
        if (SUCCEEDED(result)) result = activated ? activated.As(&client) : E_POINTER;
        SetEvent(done.get());
        return S_OK;
    }
};

ComPtr<IAudioClient> openComputer(const Options& cfg,const std::atomic_bool& stop,HANDLE cancel) {
    const bool single = cfg.sound == Sound::Process;
    if (single && !sameProgram(cfg.program)) throw Failure{L"目标进程已退出，请重新选择。", S_OK};
    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    // 全局模式用排除自身的进程回环，可同时覆盖扬声器、耳机和其他输出设备。
    params.ProcessLoopbackParams.TargetProcessId = single ? cfg.program.pid : GetCurrentProcessId();
    params.ProcessLoopbackParams.ProcessLoopbackMode = single ?
        PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE : PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT blob{};
    blob.vt = VT_BLOB;
    blob.blob.cbSize = sizeof params;
    blob.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
    auto callback = Make<Activation>();
    if (!callback || !callback->done) throw Failure{L"无法初始化声音采集。", E_OUTOFMEMORY};
    ComPtr<IActivateAudioInterfaceAsyncOperation> op;
    constexpr auto error = L"无法采集电脑声音，请检查 Windows 音频服务和进程选择。";
    check(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient),
                                      &blob, callback.Get(), &op), error);
    const auto deadline=GetTickCount64()+8000;
    HANDLE events[]{cancel,callback->done.get()};
    for (;;) {
        auto status=WaitForMultipleObjects(2,events,FALSE,50);
        if (stop || status==WAIT_OBJECT_0) throw Failure{L"已取消声音采集。",S_OK};
        if (status==WAIT_OBJECT_0+1) break;
        if (status!=WAIT_TIMEOUT || GetTickCount64()>=deadline)
            throw Failure{L"等待电脑声音设备超时，请重试。", S_OK};
    }
    check(callback->result, error);
    return callback->client;
}

ComPtr<IAudioClient> openEndpoint(bool mic,const wstring& id={}) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)),
          L"无法访问音频设备。");
    check(id.empty() ? enumerator->GetDefaultAudioEndpoint(mic?eCapture:eRender, eConsole, &device) :
          enumerator->GetDevice(id.c_str(), &device), mic?L"找不到麦克风，请重新选择输入设备。":
          L"找不到默认播放设备，请连接或启用扬声器。");
    check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client),
          mic?L"无法打开麦克风，请检查麦克风隐私设置。":L"无法打开默认播放设备。");
    return client;
}

struct Input {
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    winrt::handle ready;
    Track track;
    std::atomic<int>* level{};
    bool mic{};
    bool endpoint{};

    void configure(ComPtr<IAudioClient> device) {
        client=std::move(device);
        ready.attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!ready) throw Failure{L"无法创建音频事件。", E_FAIL};
        WAVEFORMATEX fmt{WAVE_FORMAT_PCM, 2, sampleRate, sampleRate*4, 4, 16, 0};
        DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM;
        if (!mic) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
        else flags |= AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        auto reason = mic ? L"麦克风不可用，请检查权限或更换设备。" : L"无法启动电脑声音采集。";
        check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 200000, 0, &fmt, nullptr), reason);
        check(client->SetEventHandle(ready.get()), reason);
        check(client->GetService(IID_PPV_ARGS(&capture)), reason);
    }

    void init(const Options& cfg, bool isMic, Progress& progress,WindowsFeatures system,HANDLE cancel) {
        mic=isMic;
        level=mic?&progress.micLevel:&progress.pcLevel;
        if (mic) return configure(openEndpoint(true,cfg.microphoneId));
        if (system.tryProcessAudio()) {
            try { return configure(openComputer(cfg,progress.stop,cancel)); }
            catch (const Failure& error) {
                if (progress.stop || WaitForSingleObject(cancel,0)==WAIT_OBJECT_0) throw;
                if (cfg.sound==Sound::Process) {
                    if (error.code==S_OK) throw;
                    throw Failure{L"无法单独采集该进程。请检查系统支持，或手动选择全局声音。",error.code};
                }
                capture.Reset();
                client.Reset();
            }
        }
        // 只有用户明确选择全局声音时才允许回退，绝不把指定进程扩大成全部声音。
        if (cfg.sound!=Sound::All)
            throw Failure{L"当前系统不支持指定进程录音，请选择关闭或全局。",S_OK};
        configure(openEndpoint(false));
        endpoint=true;
    }

    void drain(int64_t origin) {
        auto reason = mic ? L"麦克风已断开，录制已停止。" : L"电脑声音采集中断，录制已停止。";
        UINT32 size{};
        // 限制单轮读包数，驱动持续补包时也能返回等待循环响应停止和另一条音轨。
        for (unsigned packet=0;packet<32;++packet) {
            check(capture->GetNextPacketSize(&size), reason);
            if (!size) return;
            BYTE* bytes{};
            DWORD flags{};
            UINT64 position{};
            HRESULT hr = capture->GetBuffer(&bytes, &size, &flags, nullptr, &position);
            check(hr, reason);
            if (hr == AUDCLNT_S_BUFFER_EMPTY) return;
            const int64_t now = now100ns();
            // WASAPI 的 QPC 时间是包内第一帧的时间，单位为百纳秒。
            int64_t stamp = int64_t(position);
            if ((flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) || stamp<now-20000000 || stamp>now+20000000)
                stamp = now - int64_t(size)*10000000/sampleRate;
            int peak = 0;
            if (bytes && !(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                auto samples = std::span(reinterpret_cast<const int16_t*>(bytes), size_t(size)*2);
                for (auto s : samples) peak = std::max(peak, std::abs(int(s)));
                try { track.add((stamp-origin)*sampleRate/10000000, samples); }
                catch (...) { capture->ReleaseBuffer(size); throw; }
            }
            check(capture->ReleaseBuffer(size), reason);
            auto seen=level->load(std::memory_order_relaxed);
            while (peak>seen && !level->compare_exchange_weak(seen,peak,std::memory_order_relaxed)) {}
        }
    }
};
}

struct Audio::Impl {
    Input computer, microphone;
    winrt::handle quit{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    winrt::handle begin{CreateEventW(nullptr,TRUE,FALSE,nullptr)};
    std::thread worker;
    std::exception_ptr error;
    std::atomic_bool failed = false;
    bool hasComputer{},hasMic{};
    std::promise<void> prepared,started;
    std::shared_future<void> preparation=prepared.get_future();
    std::atomic<int64_t> origin{};

    // 激活、启动、读包和释放都由同一条音频线程完成。等待设备时，原画面仍可正常编码。
    void run(const Options& cfg,Progress& progress,WindowsFeatures system) noexcept {
        bool apartment=false,initialized=false,running=false;
        HANDLE scheduling{};
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            apartment=true;
            auto cancelled=[&] {
                if (progress.stop || WaitForSingleObject(quit.get(),0)==WAIT_OBJECT_0)
                    throw Failure{L"已取消声音采集。",S_OK};
            };
            cancelled();
            if (hasComputer) computer.init(cfg,false,progress,system,quit.get());
            cancelled();
            if (hasMic) microphone.init(cfg,true,progress,system,quit.get());
            prepared.set_value();
            initialized=true;
            HANDLE controls[]{quit.get(),begin.get()};
            if (WaitForMultipleObjects(2,controls,FALSE,INFINITE)!=WAIT_OBJECT_0+1)
                throw Failure{L"已取消声音采集。",S_OK};
            cancelled();
            const int64_t epoch=origin.load();
            DWORD task{};
            scheduling = AvSetMmThreadCharacteristicsW(L"Audio", &task);
            HANDLE events[3]{quit.get()};
            DWORD count = 1;
            for (auto input:{&computer,&microphone}) if (input->client) {
                check(input->client->Start(),input->mic?L"无法开始录制麦克风。":L"无法开始录制电脑声音。");
                events[count++]=input->ready.get();
            }
            started.set_value();
            running=true;
            for (;;) {
                DWORD wake = WaitForMultipleObjects(count, events, FALSE, 100);
                if (wake == WAIT_FAILED) throw Failure{L"等待声音采集失败。", E_FAIL};
                if (hasComputer) computer.drain(epoch);
                if (hasMic) microphone.drain(epoch);
                if (wake == WAIT_OBJECT_0) break;
            }
        } catch (...) {
            error = std::current_exception();
            failed = true;
            if (!initialized) prepared.set_exception(error);
            else if (!running) started.set_exception(error);
        }
        for (auto input:{&computer,&microphone}) {
            if (input->client) input->client->Stop();
            input->capture.Reset();
            input->client.Reset();
        }
        if (scheduling) AvRevertMmThreadCharacteristics(scheduling);
        if (apartment) winrt::uninit_apartment();
    }
    void stop() {
        if (worker.joinable()) {
            SetEvent(quit.get());
            worker.join();
        }
    }
    ~Impl() { stop(); }
};

Audio::Audio(const Options& cfg, Progress& progress,WindowsFeatures system) : state(std::make_unique<Impl>()) {
    auto& s=*state;
    if (!s.quit || !s.begin) throw Failure{L"无法创建声音控制事件。", E_FAIL};
    s.hasComputer=cfg.sound!=Sound::None;
    s.hasMic=cfg.microphone;
    if (s.hasComputer || s.hasMic)
        s.worker=std::thread([&s,cfg,&progress,system]{s.run(cfg,progress,system);});
    else s.prepared.set_value();
}
Audio::~Audio() = default;

bool Audio::ready() const {
    return state->preparation.wait_for(std::chrono::seconds(0))==std::future_status::ready;
}
void Audio::waitReady() { state->preparation.get(); }

void Audio::start(int64_t origin) {
    auto& s = *state;
    waitReady();
    if (!s.hasComputer && !s.hasMic) return;
    s.origin=origin;
    SetEvent(s.begin.get());
    s.started.get_future().get();
}

void Audio::block(int64_t offset, std::span<int16_t> output) {
    auto& s = *state;
    if (s.failed) std::rethrow_exception(s.error);
    if (!s.hasComputer) {
        if (s.hasMic) s.microphone.track.read(offset,output);
        else std::fill(output.begin(),output.end(),int16_t{});
        return;
    }
    s.computer.track.read(offset, output);
    if (s.hasMic) {
        if (output.size()>chunkFrames*2) throw Failure{L"音频块过大。",E_INVALIDARG};
        AudioBlock mic;
        auto buffer = std::span(mic).first(output.size());
        s.microphone.track.read(offset, buffer);
        mix(output, buffer);
    }
}

bool Audio::endpointOnly() const { return state->computer.endpoint; }
bool Audio::silent() const { return !state->hasComputer && !state->hasMic; }

void Audio::finish() {
    state->stop();
    if (state->failed) std::rethrow_exception(state->error);
}
}
