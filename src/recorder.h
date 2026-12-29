#pragma once
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <utility>
#include <string>
#include <vector>

namespace rec {
using std::wstring;
namespace fs = std::filesystem;
enum class Scene { Daily, Lesson, Game, Custom };
enum class Sound { None, All, Process };
inline constexpr wchar_t lockedReason[]=L"录制过程中不支持修改参数，如需修改请重新录制";

struct Quality {
    int fps = 30;
    int kbps = 8000;
    bool valid() const { return fps >= 1 && fps <= 240 && kbps >= 500 && kbps <= 200000; }
};

// 分辨率为 0 × 0 时，按当前录制源的实际像素确定新视频的尺寸。
struct Resolution {
    int width{},height{};
    bool native() const { return !width && !height; }
    bool operator==(const Resolution&) const = default;
};

inline constexpr Resolution presets[]={{1280,720},{1920,1080},{2560,1440},{3840,2160}};
inline Resolution orient(Resolution size,Resolution limit) {
    return limit.width<limit.height ? Resolution{size.height,size.width} : size;
}

// 保留原有 H.264 编码上限，NV12 要求宽高为偶数。宽高必须分别适合目标显示器。
inline bool fits(Resolution size,Resolution limit) {
    return size.width>=2 && size.height>=2 && !(size.width%2) && !(size.height%2)
        && size.width<=limit.width && size.height<=limit.height
        && std::max(size.width,size.height)<=4096 && int64_t(size.width)*size.height<=9437184;
}
inline Resolution defaultResolution(Resolution limit) {
    for (auto size : {presets[1],presets[0]}) {
        auto target=orient(size,limit);
        if (fits(target,limit)) return target;
    }
    if (limit.width<2 || limit.height<2) return {};
    return {std::min(limit.width,4096)&~1,std::min(limit.height,4096)&~1};
}

Resolution resolveOutput(Resolution request,Resolution source,Resolution limit);

// 场景以 1080P 的默认帧率为基准。帧间压缩能复用相邻帧，码率随像素数和帧率次线性增长。
inline Quality recommend(Scene scene,int width,int height,int fps=0) {
    const int baseFps = scene==Scene::Game ? 60 : 30;
    const int baseKbps = scene==Scene::Game ? 20000 : scene==Scene::Lesson ? 5000 : 8000;
    if (!fps) fps=baseFps;
    const double pixels=std::clamp(double(width)*height/(1920*1080),0.01,16.);
    const double scale=std::pow(pixels,0.8)*std::pow(std::clamp(fps,1,240)/double(baseFps),0.7);
    return {fps,std::clamp(int(std::round(baseKbps*scale/100))*100,500,200000)};
}
struct Source {
    HWND window{};
    HMONITOR monitor{};
    DWORD pid{};
    wstring label;
    int width{}, height{};
};
struct Program {
    DWORD pid{};
    wstring label;
    uint64_t birth{};
};
struct Device { wstring id, label; };
struct Options {
    Source source;
    Resolution resolution{1920,1080};
    bool autoBitrate = true;
    Quality quality;
    Scene scene = Scene::Custom;
    Sound sound = Sound::None;
    Program program;
    bool followWindow = false;
    bool microphone = false;
    wstring microphoneId;
    fs::path directory;
    int segmentSeconds=600;  // 0 关闭定时分段，界面上按分钟设置
    bool autoMerge=false;
};
// 只允许替换画面和音源。自动码率以编码器确认的值为准，界面估算值不参与比较。
inline bool sameRecordingSettings(const Options& a,const Options& b) {
    return a.resolution==b.resolution && a.scene==b.scene && a.autoBitrate==b.autoBitrate &&
           a.quality.fps==b.quality.fps && (a.autoBitrate || a.quality.kbps==b.quality.kbps) &&
           a.segmentSeconds==b.segmentSeconds && a.autoMerge==b.autoMerge && a.directory==b.directory;
}
// 预览允许丢弃来不及展示的帧；主界面慢时，编码始终优先。
struct PreviewSink {
    virtual ~PreviewSink()=default;
    virtual bool wanted() const=0;
    virtual bool publish(int w,int h,std::vector<uint32_t>& image)=0;
};
struct Preview final : PreviewSink {
    std::mutex lock;
    std::vector<uint32_t> pixels;
    int width{}, height{};
    std::atomic_bool enabled{true};
    std::atomic<uint64_t> version{};
    bool wanted() const override {return enabled;}
    bool publish(int w,int h,std::vector<uint32_t>& image) override {
        std::unique_lock guard(lock,std::try_to_lock);
        if (!guard) return false;
        width=w; height=h;
        pixels.swap(image);
        ++version;
        return true;
    }
};
// 界面提交整份配置，录制线程只在安全的帧边界切换并回报实际生效的配置。
struct Control {
    virtual ~Control()=default;
    virtual std::optional<Options> take()=0;
    virtual void complete(const Options& actual,wstring reason={})=0;
};
struct Changes final : Control {
    std::mutex lock;
    Options current;
    std::optional<Options> pending;
    wstring error;
    unsigned version{};
    bool busy = false;
    bool submit(Options next) {
        std::scoped_lock guard(lock);
        if (busy) return false;
        pending = std::move(next);
        busy = true;
        return true;
    }
    std::optional<Options> take() override {
        std::scoped_lock guard(lock);
        return std::exchange(pending, std::nullopt);
    }
    void complete(const Options& actual, wstring reason = {}) override {
        std::scoped_lock guard(lock);
        current = actual;
        error = std::move(reason);
        busy = false;
        ++version;
    }
};
struct Status {
    // 与采集帧同一 QPC 时间轴。0 表示一直可见，INT64_MAX 表示从录像中排除。
    std::atomic<int64_t> controlsVisibleFrom{};
    std::atomic_bool clickWarning{false};
    std::atomic<int> mergePercent{-1}, savedSegments{0};
    std::atomic_bool lowSpace{false},overloaded{false};
    std::atomic<int> segment{1}, width{}, height{}, inputWidth{}, inputHeight{};
    std::atomic_bool stop{false}, active{false}, minimized{false};
    std::atomic<int64_t> elapsedMs{0};
    std::atomic<unsigned> frames{0}, missed{0};
    std::atomic<int> pcLevel{0}, micLevel{0};
    std::atomic_bool endpointAudio{false};
};
struct Progress : Status {
    Control* changes{};
    PreviewSink* preview{};
    DWORD recorderPid{};
};
struct Result {
    fs::path file;
    wstring message;
    bool ok = false;
    bool merged = false;
};

Resolution displayLimit(const Source& src);
Resolution captureSize(const Source& src);
bool isAttachedPopup(const Source& source,HWND hwnd);
// 从最上层开始记录与主窗口相交的附属窗口。限制并行采集数量，避免耗尽显存。
struct PopupLayout {
    struct Entry { HWND window; LONG left,top; };
    static constexpr size_t capacity=8;
    Entry items[capacity]{};
    size_t count{};
    bool conflict{};
};
PopupLayout capturePopups(const Source& source);
std::vector<Source> windows();
std::vector<Source> monitors();
std::vector<Program> programs();
std::vector<Device> microphones();
fs::path defaultDirectory();
Program windowProgram(const Source& source);
bool sameProgram(const Program& program);
Result record(Options options, Progress& progress) noexcept;

struct Failure {
    wstring message;
    HRESULT code;
};
inline void check(HRESULT code, const wchar_t* message) {
    if (FAILED(code)) throw Failure{message, code};
}
inline int64_t now100ns() {
    static const int64_t frequency = []{
        LARGE_INTEGER v;
        QueryPerformanceFrequency(&v);
        return v.QuadPart;
    }();
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    // 分拆商和余数，避免长时间开机后计数器换算溢出。
    return (v.QuadPart / frequency) * 10000000 + (v.QuadPart % frequency) * 10000000 / frequency;
}
}
