#include "session.h"
#include <winrt/base.h>
#include <array>
#include <string_view>

namespace rec {
namespace {
constexpr auto startupError=L"无法启动录制进程，请检查系统资源和程序权限。";
constexpr auto invalidData=L"录制设置过长或无效，请重新选择。";
constexpr std::wstring_view workerPrefix=L"--recording-session ";
// 1.4 的共享状态增加了指针可见时间，旧版进程不能按旧偏移访问新映射。
constexpr DWORD signature=0x4c520104;

// 只传递值和定长字符串，绝不在另一进程解引用 STL 对象、窗口文本指针或 COM 接口。
template<size_t N>
struct Text {
    wchar_t data[N]{};
    void put(const wstring& s) {
        if (s.size()>=N) throw Failure{invalidData,E_INVALIDARG};
        std::copy_n(s.c_str(),s.size()+1,data);
    }
    wstring get() const {
        size_t n=wcsnlen_s(data,N);
        if (n==N) throw Failure{invalidData,E_INVALIDARG};
        return {data,n};
    }
};

struct Settings {
    HWND window{};
    HMONITOR monitor{};
    DWORD windowPid{},audioPid{};
    uint64_t birth{};
    Text<1024> sourceName;
    Text<2048> programName,micId;
    int width{},height{};
    bool follow{},mic{};
    Sound sound{};
    void put(const Options& o) {
        window=o.source.window; monitor=o.source.monitor; windowPid=o.source.pid;
        sourceName.put(o.source.label); width=o.source.width; height=o.source.height;
        audioPid=o.program.pid; birth=o.program.birth; programName.put(o.program.label);
        sound=o.sound; follow=o.followWindow; mic=o.microphone; micId.put(o.microphoneId);
    }
    void get(Options& o) const {
        o.source={window,monitor,windowPid,sourceName.get(),width,height};
        o.program={audioPid,programName.get(),birth};
        o.sound=sound; o.followWindow=follow; o.microphone=mic; o.microphoneId=micId.get();
    }
};

struct Channel {
    DWORD magic=signature;
    HWND owner{};
    DWORD ownerPid{};
    // 固定参数只初始化一次，实时消息无法改变保存目录或编码规格。
    Text<32768> directory;
    Resolution resolution;
    Quality quality;
    Scene scene{};
    int segmentSeconds{};
    bool automatic{},merge{};
    Settings request,actual;
    std::atomic_bool pending{};
    std::atomic<unsigned> version{};
    int actualKbps{};
    Text<2048> reason;
    Progress progress; // 其中的接口指针仅由采集进程读写，界面只访问基类 Status。
    std::atomic_bool previewOn{true};
    std::atomic_flag painting{};
    std::atomic<uint64_t> frame{};
    int width{},height{};
    std::array<uint32_t,640*360> pixels{};
    Text<32768> path;
    Text<2048> message;
    bool ok{},merged{};
    std::atomic_bool finished{};
    Options options() const {
        Options o;
        o.directory=directory.get(); o.resolution=resolution; o.quality=quality; o.scene=scene;
        o.segmentSeconds=segmentSeconds; o.autoBitrate=automatic; o.autoMerge=merge;
        request.get(o);
        return o;
    }
};
static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<int>::is_always_lock_free &&
              std::atomic_bool::is_always_lock_free && std::is_trivially_destructible_v<Channel>);

struct Mapping {
    Channel* data{};
    explicit Mapping(HANDLE handle) :data(static_cast<Channel*>(
        MapViewOfFile(handle,FILE_MAP_READ|FILE_MAP_WRITE,0,0,sizeof(Channel)))) {
        if (!data) throw Failure{startupError,HRESULT_FROM_WIN32(GetLastError())};
    }
    ~Mapping() { UnmapViewOfFile(data); }
};

struct Worker final : Control,PreviewSink {
    Channel& link;
    explicit Worker(Channel& data) :link(data) {}
    std::optional<Options> take() override {
        if (!link.pending.exchange(false)) return {};
        return link.options();
    }
    void complete(const Options& actual,wstring reason) override {
        // 同一时刻仅有一项待确认变更，发布版本号后界面才读取本次完整答复。
        link.actual.put(actual);
        link.actualKbps=actual.quality.kbps;
        link.reason.put(reason);
        ++link.version;
    }
    bool wanted() const override { return link.previewOn; }
    bool publish(int w,int h,std::vector<uint32_t>& image) override {
        if (image.size()>link.pixels.size() || link.painting.test_and_set()) return false;
        std::copy(image.begin(),image.end(),link.pixels.begin());
        link.width=w; link.height=h;
        ++link.frame;
        link.painting.clear();
        return true;
    }
    void capture() {
        auto& p=link.progress;
        p.changes=this; p.preview=this; p.recorderPid=link.ownerPid;
        auto result=record(link.options(),p);
        p.changes=nullptr; p.preview=nullptr;
        link.path.put(result.file.native());
        link.message.put(result.message);
        link.ok=result.ok; link.merged=result.merged;
        link.finished=true;
    }
};

// 只允许子进程继承本次匿名映射。没有命名管道、磁盘配置副本或全局共享对象。
winrt::handle createChannel() {
    SECURITY_ATTRIBUTES attributes{sizeof attributes,nullptr,TRUE};
    winrt::handle mapping{CreateFileMappingW(INVALID_HANDLE_VALUE,&attributes,PAGE_READWRITE,
                                           0,sizeof(Channel),nullptr)};
    if (!mapping) throw Failure{startupError,HRESULT_FROM_WIN32(GetLastError())};
    return mapping;
}

winrt::handle spawn(HANDLE mapping,DWORD& pid) {
    wstring path(32768,L'\0');
    DWORD n=GetModuleFileNameW(nullptr,path.data(),DWORD(path.size()));
    if (!n || n>=path.size()) return {};
    path.resize(n);
    wstring command=L"\""+path+L"\" "+wstring(workerPrefix)+
                    std::to_wstring(reinterpret_cast<uintptr_t>(mapping));
    SIZE_T bytes{};
    InitializeProcThreadAttributeList(nullptr,1,0,&bytes);
    if (!bytes) return {};
    std::vector<BYTE> storage(bytes);
    STARTUPINFOEXW start{};
    start.StartupInfo.cb=sizeof start;
    start.StartupInfo.dwFlags=STARTF_FORCEOFFFEEDBACK;
    start.lpAttributeList=reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(start.lpAttributeList,1,0,&bytes)) return {};
    PROCESS_INFORMATION info{};
    const bool created=UpdateProcThreadAttribute(start.lpAttributeList,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                           &mapping,sizeof mapping,nullptr,nullptr) &&
        CreateProcessW(path.c_str(),command.data(),nullptr,nullptr,TRUE,EXTENDED_STARTUPINFO_PRESENT,
                       nullptr,nullptr,&start.StartupInfo,&info);
    DeleteProcThreadAttributeList(start.lpAttributeList);
    if (!created) return {};
    CloseHandle(info.hThread);
    pid=info.dwProcessId;
    return winrt::handle{info.hProcess};
}

// 等待回调退场后再释放共享区，避免异常结束与父进程退出同时发生时读写已释放的内存。
class OwnerWatch {
    PTP_WAIT wait{};
public:
    OwnerWatch(HANDLE owner,Channel& link) {
        wait=CreateThreadpoolWait([](PTP_CALLBACK_INSTANCE,void* data,PTP_WAIT,TP_WAIT_RESULT) {
            static_cast<Channel*>(data)->progress.stop=true;
        },&link,nullptr);
        if (!wait) throw Failure{startupError,E_OUTOFMEMORY};
        SetThreadpoolWait(wait,owner,nullptr);
    }
    ~OwnerWatch() {
        SetThreadpoolWait(wait,nullptr,nullptr);
        WaitForThreadpoolWaitCallbacks(wait,TRUE);
        CloseThreadpoolWait(wait);
    }
};
}

struct Session::Impl {
    winrt::handle mapping=createChannel();
    Mapping view{mapping.get()};
    Channel& link=*::new(view.data) Channel{};
    std::atomic<DWORD> pid{};
    unsigned seen{};
    uint64_t previewFrame{};
    Options accepted;
    Impl(HWND owner,const Options& o) :accepted(o) {
        link.owner=owner;link.ownerPid=GetCurrentProcessId();
        link.directory.put(o.directory.native());link.request.put(o);
        link.resolution=o.resolution;link.quality=o.quality;link.scene=o.scene;
        link.segmentSeconds=o.segmentSeconds;link.automatic=o.autoBitrate;link.merge=o.autoMerge;
    }
};

Session::Session(HWND owner,const Options& options) :state(std::make_unique<Impl>(owner,options)) {}
Session::~Session()=default;
Status& Session::status() {return state->link.progress;}
DWORD Session::processId() const {return state->pid;}
bool Session::accepts(WPARAM pid,LPARAM mapping) const {
    return pid && pid==state->pid && mapping==reinterpret_cast<LPARAM>(state->mapping.get());
}

void Session::sync(Changes& changes,Preview& preview) {
    auto& link=state->link;
    link.previewOn=preview.enabled.load();
    const auto version=link.version.load();
    if (version!=state->seen) {
        link.actual.get(state->accepted);
        state->accepted.quality.kbps=link.actualKbps;
        changes.complete(state->accepted,link.reason.get());
        state->seen=version;
    }
    if (auto next=changes.take()) {
        try {
            if (!sameRecordingSettings(*next,state->accepted))
                throw Failure{lockedReason,S_OK};
            link.request.put(*next);
            link.pending=true;
        } catch (const Failure& failure) {
            changes.complete(state->accepted,failure.message);
        }
    }
    if (!link.previewOn) { state->previewFrame=link.frame.load(); return; }
    if (link.frame==state->previewFrame) return;
    // 只复制有变化的缩略图，绘制期间不持有跨进程锁。
    std::scoped_lock guard(preview.lock);
    if (preview.pixels.capacity()<link.pixels.size()) preview.pixels.reserve(link.pixels.size());
    if (link.painting.test_and_set()) return;
    if (link.width>0 && link.width<=640 && link.height>0 && link.height<=360) {
        preview.width=link.width; preview.height=link.height;
        preview.pixels.assign(link.pixels.data(),link.pixels.data()+link.width*link.height);
        ++preview.version;
    }
    state->previewFrame=link.frame;
    link.painting.clear();
}

Result Session::run() noexcept {
    try {
        auto& link=state->link;
        DWORD pid{};
        if (link.progress.stop) return {{},L"已取消录制。"};
        auto child=spawn(state->mapping.get(),pid);
        if (child) {
            state->pid=pid;
            // finished 在视频封装和结果写入都完成后发布。驱动卸载可能慢于录制结束，
            // 子进程有独立的映射视图，界面可安全取回最终结果，无需等待系统卸载所有 DLL。
            while (WaitForSingleObject(child.get(),500)==WAIT_TIMEOUT && !link.finished) {}
            state->pid=0;
        } else {
            // 受限桌面禁止创建子进程时仍保留原来的线程内录制能力。
            Worker{link}.capture();
        }
        if (!link.finished)
            return {{},L"录制进程意外结束，请检查保存目录中的分段和临时文件。"};
        return {link.path.get(),link.message.get(),link.ok,link.merged};
    } catch (...) {return {{},startupError};}
}

std::optional<int> runSessionWorker(const wchar_t* arguments) {
    if (!arguments) return {};
    std::wstring_view command(arguments);
    if (!command.starts_with(workerPrefix)) return {};
    wchar_t* end{};
    auto id=wcstoull(arguments+workerPrefix.size(),&end,10);
    if (!id || !end || *end || id==UINTPTR_MAX) return 1;
    try {
        winrt::handle mapping{reinterpret_cast<HANDLE>(id)};
        Mapping view(mapping.get());
        auto& link=*view.data;
        DWORD pid{};
        wchar_t name[64]{};
        if (link.magic!=signature || !GetWindowThreadProcessId(link.owner,&pid) || pid!=link.ownerPid ||
            !GetClassNameW(link.owner,name,ARRAYSIZE(name)) || wcscmp(name,L"LightRecorderWindow")!=0) return 1;
        winrt::handle owner{OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid)};
        if (!owner || WaitForSingleObject(owner.get(),0)!=WAIT_TIMEOUT) return 1;
        // 同名窗口不构成授权。确认父窗口由同一程序创建，并核对当前会话及工作进程编号。
        wstring parentImage(32768,L'\0'),workerImage(32768,L'\0');
        DWORD parentLength=DWORD(parentImage.size()),workerLength=DWORD(workerImage.size());
        if (!QueryFullProcessImageNameW(owner.get(),0,parentImage.data(),&parentLength) ||
            !QueryFullProcessImageNameW(GetCurrentProcess(),0,workerImage.data(),&workerLength) ||
            CompareStringOrdinal(parentImage.c_str(),-1,workerImage.c_str(),-1,TRUE)!=CSTR_EQUAL) return 1;
        DWORD_PTR approved{};
        for (int i=0;i<5 && !approved;++i) {
            if (!SendMessageTimeoutW(link.owner,confirmSession,GetCurrentProcessId(),LPARAM(id),
                SMTO_BLOCK|SMTO_ABORTIFHUNG,2000,&approved)) return 1;
            if (!approved) Sleep(10);
        }
        if (!approved) return 1;
        // 主窗口异常退出时自动停止并尝试封装，避免留下仍在录制的后台进程。
        OwnerWatch watch(owner.get(),link);
        Worker{link}.capture();
        return 0;
    } catch (...) {return 1;}
}
}
