#include "recorder.h"
#include "audio.h"
#include "video.h"
#include "clicks.h"
#include "segments.h"
#include "numbers.h"
#include "session.h"
#include <mmsystem.h>
#include <mfreadwrite.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <iostream>
#include <thread>
#include <fstream>
#include <stdexcept>
#include <chrono>
#include <cwchar>

using namespace rec;
using namespace std::chrono_literals;
static void require(bool ok, const char* reason) { if (!ok) throw std::runtime_error(reason); }

// 独立模拟低分辨率、竖屏和跨屏窗口，不依赖测试机的显示设置。
static void resolutionUnits() {
    const Resolution hd{1280,720}, full{1920,1080}, desktop{2560,1440};
    const Options defaults;
    require(defaults.resolution==full && defaults.autoBitrate,"1080p and auto bitrate defaults");
    require(Resolution{}.native() && !full.native(),"native mode");
    require(defaultResolution(desktop)==full && defaultResolution(full)==full,"1080p default");
    require(defaultResolution({1366,768})==hd,"720p fallback");
    require(defaultResolution({1025,601})==Resolution{1024,600},"small display fallback");
    require(defaultResolution({1440,2560})==Resolution{1080,1920},"portrait display");
    require(fits(desktop,desktop) && !fits({2562,1080},desktop) && !fits({1920,1442},desktop),
            "screen limits apply to both axes");
    require(!fits({0,720},desktop) && !fits({1280,-2},desktop) &&
            !fits({1279,720},desktop) && !fits({1280,719},desktop),"valid even dimensions");
    require(!fits({7680,4320},{7680,4320}),"encoder limit");
    require(resolveOutput(full,{640,360},desktop)==full,"small window on fixed canvas");
    require(resolveOutput({},{640,360},desktop)==Resolution{640,360},"native size");
    require(resolveOutput({},{5120,1440},desktop)==Resolution{2560,720},"wide native source");
    require(resolveOutput({},{1440,2880},desktop)==Resolution{720,1440},"tall native source");
    for (Resolution requested : {Resolution{3840,2160},Resolution{1280,721},Resolution{0,720}}) {
        bool rejected=false;
        try { (void)resolveOutput(requested,{640,360},desktop); }
        catch (const Failure&) { rejected=true; }
        require(rejected,"invalid output rejected");
    }

    for (Scene scene : {Scene::Daily,Scene::Lesson,Scene::Game}) {
        auto normal=recommend(scene,1920,1080,30);
        auto fast=recommend(scene,1920,1080,60);
        require(normal.fps==30 && fast.fps==60 && fast.kbps>normal.kbps,"fps affects bitrate");
        require(recommend(scene,1280,720,30).kbps<normal.kbps,"output dimensions affect bitrate");
        require(recommend(scene,320,180,1).valid() && recommend(scene,3840,2160,240).valid(),
                "recommended bitrate within bounds");
    }
}

// 负坐标显示器、黑边、边缘裁剪和低帧率的首次显示不依赖真实鼠标。
static void clickUnits() {
    constexpr RECT desktop{-1200,-320,-400,280},picture{20,10,420,310};
    auto left=locateClick({-1000,-20},desktop,false);
    auto right=locateClick({-600,-20},desktop,true);
    require(left && right && !left->right && right->right,"button and monitor origin");
    require(!locateClick({-400,-20},desktop,false) && !locateClick({-700,280},desktop,false)
            && !locateClick({0,0},{},false),"outside source");
    Clicks clicks;
    clicks.add(*left);
    clicks.add(*right);
    constexpr int64_t start=90000000;
    auto wave=clicks.frame(picture,start);
    require(wave.size()==2 && std::abs(wave[0].x-120.25f)<.001f && std::abs(wave[0].y-160.25f)<.001f &&
            std::abs(wave[1].x-320.25f)<.001f && wave[0].opacity==1.f,"scaled click hotspots");
    const float initial=wave[0].radius;
    wave=clicks.frame(picture,start+1800000);
    require(wave.size()==2 && wave[0].radius>initial && wave[0].opacity<1.f,"ripple expands and fades");
    constexpr Resolution size{440,320};
    constexpr int area=size.width*size.height;
    std::vector<BYTE> frame(area*3/2,128);
    blendRipples(frame.data(),size,wave);
    for (auto& w:wave) {
        int u=128,v=128;
        for (int y=w.bounds.top;y<w.bounds.bottom;y+=2) for (int x=w.bounds.left;x<w.bounds.right;x+=2) {
            int pos=area+size.width*(y/2)+x;
            u=std::max(u,int(frame[pos]));
            v=std::max(v,int(frame[pos+1]));
        }
        require(w.x<200?(v>188 && u==128):(u>175 && v==128),"left red and right blue");
    }
    require(clicks.frame(picture,start+4800000).empty(),"ripple expired");
    for (int i=0;i<32;++i)
        clicks.add(*locateClick({(i&1)?-1200:-401,(i&2)?-320:279},desktop,false));
    wave=clicks.frame(picture,start+5000000);
    require(wave.size()==24,"bounded rapid clicks");
    blendRipples(frame.data(),size,wave);
    for (int y=0;y<size.height;++y) for (int x=0;x<size.width;++x) {
        if (x>=picture.left && x<picture.right && y>=picture.top && y<picture.bottom) continue;
        require(frame[y*size.width+x]==128 && frame[area+y/2*size.width+x]==128,"letterbox stays clean");
    }
    clicks.clear();
    require(clicks.frame(picture,start+5100000).empty(),"source switch drops old clicks");
    left->onRecorder=true;
    clicks.add(*left);clicks.add(*right);
    require(clicks.frame(picture,start+5200000).size()==2 &&
            clicks.frame(picture,start+5300000,true).size()==1 &&
            clicks.frame(picture,start+5400000).size()==1,"hide drops only recorder ripples");
}

static void units() {
    resolutionUnits();
    clickUnits();
    int v{};
    require(ui::readNumber(L"240",true,v) && v==240 &&
            ui::readNumber(L"0.5",false,v) && v==500 &&
            ui::readNumber(L"11,005",false,v) && v==11005 &&
            ui::readNumber(L"200.000",false,v) && v==200000,"strict numeric inputs");
    for (auto invalid:{L"",L"+19",L"-5",L"12a",L"120 ",L"1.25",L"10000000"})
        require(!ui::readNumber(invalid,true,v),"pasted integer junk rejected");
    for (auto invalid:{L",",L"3.",L"1.0001",L"1..5",L"3,45.",L"9MB"})
        require(!ui::readNumber(invalid,false,v),"invalid bitrate rejected");
    constexpr uintmax_t mib=1024*1024;
    require(diskStatus(100*mib,8000)==Space::Stop,"stop before disk is full");
    require(diskStatus(420*mib,8000)==Space::Low,"warn on low disk");
    require(diskStatus(3000*mib,200000)==Space::Normal,"enough disk space");
    require(diskStatus(180*mib,200000)==Space::Stop,"high bitrate reserve");
    const Options defaults;
    require(defaults.segmentSeconds==600 && !defaults.autoMerge,"10 minute split, merge off by default");
    require(Progress{}.mergePercent==-1 && !Result{}.merged,"idle merge defaults");
    require(recommend(Scene::Daily,1920,1080).kbps==8000,"daily");
    require(recommend(Scene::Game,1920,1080).fps==60,"game");
    require(recommend(Scene::Game,1920,1080).kbps==20000,"game bitrate");
    require(recommend(Scene::Lesson,1920,1080).kbps==5000,"lesson");
    require(recommend(Scene::Game,3840,2160).kbps>20000,"scale");
    require(Quality{1,500}.valid() && Quality{240,200000}.valid() &&
        !Quality{0,500}.valid() && !Quality{241,1000}.valid() &&
        !Quality{10,499}.valid() && !Quality{10,200001}.valid(),"limits");
    Track t;
    std::array<int16_t,6> input{1,2,3,4,5,6};
    t.add(2,input);
    t.add(480,input);
    AudioBlock output;
    t.read(0,output);
    require(output[3]==0 && output[4]==1 && output[9]==6 && output[10]==0 && output[959]==0,"timeline");
    t.read(481,output);
    require(output[0]==3 && output[3]==6 && output[4]==0,"overlap");
    std::array<int16_t,4> a{21000,-23000,20,100};
    std::array<int16_t,4> b{29000,-28000,-20,50};
    mix(a,b);
    require(a[0]>28000 && a[1]<-28000 && a[2]==0 && a[3]==150,"limiter");
    require(!sameProgram({}),"invalid pid");
    require(!WindowsFeatures{7601}.windows10OrLater() && !WindowsFeatures{9600}.windows10OrLater() &&
            WindowsFeatures{10240}.windows10OrLater(),"pre-Win10 launch warning");
    require(!WindowsFeatures{17763}.capture() && WindowsFeatures{18362}.capture() &&
            WindowsFeatures{18363}.capture(),"Win10 capture boundary");
    require(!WindowsFeatures{18363}.excludeWindow() && WindowsFeatures{19041}.excludeWindow(),
        "Win10 display affinity boundary");
    require(!WindowsFeatures{18363}.tryProcessAudio() && WindowsFeatures{19045}.tryProcessAudio() &&
        !WindowsFeatures{19045}.fluentIcons() && WindowsFeatures{22000}.fluentIcons(),"Win10 feature fallback");
    require(defaultResolution({})==Resolution{} && !fits({4096,4096},{4096,4096}),"invalid monitor or encoder");
    for (Resolution limit:std::array<Resolution,6>{{{3840,2160},{852,479},{1080,1920},
            {7680,4320},{3840,3840},{640,480}}}) {
        require(fits(defaultResolution(limit),limit),"display default is usable");
        for (auto source:std::array<Resolution,4>{{{201,750},{12,10},{8000,9000},{8181,489}}})
            require(fits(resolveOutput({},source,limit),limit),"native resolution stays within bounds");
    }
    // 倒序包不能污染下一包的时间，分两次读取也不能丢失余下样本。
    Track packets;
    std::vector<int16_t> loud(960,9000),quiet(960,20);
    packets.add(480,loud);
    packets.add(0,quiet);
    packets.add(965,quiet);
    packets.read(240,output);
    require(output[479]==0 && output[480]==9000,"late packet rejected");
    packets.read(720,output);
    require(output[479]==9000 && output[480]==20,"packet jitter and partial reads");
    packets.add(2000,quiet);
    packets.read(1440,output);
    require(std::all_of(output.begin(),output.end(),[](auto x){return x==0;}),"real gap remains silent");
    std::array<int16_t,3> limits{INT16_MIN,INT16_MAX,45};
    mix(limits,std::array<int16_t,2>{INT16_MIN,INT16_MAX});
    require(limits[0]<-28000 && limits[1]>28000 && limits[2]==45,"limiter extremes");
    Changes queue;
    require(queue.submit(defaults) && !queue.submit(defaults) && queue.take() && !queue.take(),
            "only one pending change");
    queue.complete(defaults,L"已回滚");
    require(!queue.busy && queue.version==1 && !queue.error.empty(),"rollback acknowledgement");
    Progress cancelled;
    cancelled.stop=true;
    auto aborted=record(defaults,cancelled);
    require(!aborted.ok && aborted.file.empty() && !cancelled.active,"early cancel");
    std::cout<<"settings, timeline and mix: OK\n";
}

// 只输出到显式选择的虚拟声卡，防止测试音进入真实扬声器。
static int tone(const wchar_t* endpoint,int hz,int duration) {
    require(*endpoint && hz>=20 && hz<=20000 && duration>=1 && duration<=600,"invalid test tone");
    UINT id = UINT_MAX;
    for (UINT i=0;i<waveOutGetNumDevs();++i) {
        WAVEOUTCAPSW caps{};
        if (!waveOutGetDevCapsW(i,&caps,sizeof caps) && wcsstr(caps.szPname,endpoint)) { id=i; break; }
    }
    require(id!=UINT_MAX,"no test endpoint");
    WAVEFORMATEX fmt{WAVE_FORMAT_PCM,2,sampleRate,sampleRate*4,4,16,0};
    HWAVEOUT out{};
    require(waveOutOpen(&out,id,&fmt,0,0,CALLBACK_NULL)==0,"wave out");
    std::vector<int16_t> data(sampleRate*duration*2);
    for (int i=0;i<duration*sampleRate;++i)
        data[2*i]=data[2*i+1]=int16_t(6000*std::sin(6.283185307179586*hz*i/sampleRate));
    WAVEHDR hdr{};
    hdr.lpData = reinterpret_cast<char*>(data.data());
    hdr.dwBufferLength = DWORD(data.size()*2);
    require(!waveOutPrepareHeader(out,&hdr,sizeof hdr),"header");
    require(!waveOutWrite(out,&hdr,sizeof hdr),"write");
    while (!(hdr.dwFlags&WHDR_DONE)) Sleep(10);
    waveOutUnprepareHeader(out,&hdr,sizeof hdr);
    waveOutClose(out);
    return 0;
}

static LRESULT CALLBACK fixture(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp) {
    if (msg==WM_PAINT) {
        PAINTSTRUCT paint{};
        HDC dc=BeginPaint(hwnd,&paint);
        RECT r{};
        GetClientRect(hwnd,&r);
        const bool alt = GetWindowLongPtrW(hwnd,GWLP_USERDATA) != 0;
        HBRUSH bg = CreateSolidBrush(alt?RGB(33,164,75):RGB(24,72,202));
        FillRect(dc,&r,bg);
        DeleteObject(bg);
        int x = int((GetTickCount64()/4)%std::max(1,int(r.right-72)));
        RECT moving{x,100,x+72,180};
        FillRect(dc,&moving,static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
        SetBkMode(dc,TRANSPARENT);
        SetTextColor(dc,RGB(255,255,255));
        TextOutW(dc,24,30,L"录制测试",4);
        EndPaint(hwnd,&paint);
        return 0;
    }
    if (msg==WM_TIMER) { InvalidateRect(hwnd,nullptr,FALSE); return 0; }
    return DefWindowProcW(hwnd,msg,wp,lp);
}

static HWND window(int w,int h,bool alt=false,HWND owner=nullptr,DWORD style=WS_POPUP) {
    WNDCLASSW cls{};
    cls.hInstance=GetModuleHandleW(nullptr);
    cls.lpszClassName=L"RecorderTestSurface";
    cls.hCursor=LoadCursorW(nullptr,IDC_ARROW);
    cls.lpfnWndProc=fixture;
    RegisterClassW(&cls);
    HWND hwnd = CreateWindowExW(WS_EX_NOACTIVATE,cls.lpszClassName,alt?L"绿色测试窗口":L"蓝色测试窗口",
        style,60,60,w,h,owner,nullptr,cls.hInstance,nullptr);
    if (!hwnd) throw std::runtime_error("fixture");
    SetWindowLongPtrW(hwnd,GWLP_USERDATA,alt);
    ShowWindow(hwnd,SW_SHOWNOACTIVATE);
    SetTimer(hwnd,1,16,nullptr);
    return hwnd;
}

static void pump() {
    MSG msg;
    while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) {
        TranslateMessage(&msg); DispatchMessageW(&msg);
    }
    Sleep(5);
}

static std::vector<fs::path> clips(const fs::path& folder,bool recursive=false) {
    std::vector<fs::path> files;
    if (fs::exists(folder)) {
        auto collect=[&](const fs::directory_entry& entry) {
            if (entry.is_regular_file() && !_wcsicmp(entry.path().extension().c_str(),L".mp4"))
                files.push_back(entry.path());
        };
        if (recursive) for (const auto& entry : fs::recursive_directory_iterator(folder)) collect(entry);
        else for (const auto& entry : fs::directory_iterator(folder)) collect(entry);
    }
    std::sort(files.begin(),files.end());
    return files;
}

struct Readback {
    Readback() { require(SUCCEEDED(MFStartup(MF_VERSION)),"readback startup"); }
    ~Readback() { MFShutdown(); }
};

// 在同一采集会话中打开、关闭附属弹窗，检查被遮住的区域和原窗口的其余部分。
static int popupRecording() {
#ifdef RECORDER_FORCE_LEGACY_POPUPS
    constexpr bool legacy=true;
#else
    using winrt::Windows::Foundation::Metadata::ApiInformation;
    const bool legacy=!ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession",
                                                        L"IncludeSecondaryWindows");
#endif
    Readback media;
    auto main=window(640,360);
    KillTimer(main,1); // 页面静止时，菜单的出现和消失也要能独立触发更新。
    Source source{main,nullptr,GetCurrentProcessId(),L"测试",640,360};
    Video video(source);
    Preview preview;
    enum class Visible { None, Left, Right };
    auto expect=[&](Visible popup,const char* reason) {
        auto end=GetTickCount64()+4000;
        do {
            pump();
            video.update();
            if (!video.preview(preview) || preview.pixels.empty()) continue;
            // 避开上方的文字和移动色块，分别检查左右两处是否露出原来的蓝色底图。
            auto matches=[&](int x,Visible side) {
                auto c=preview.pixels[(preview.height*3/4)*preview.width+x];
                int blueMinusGreen=int(c&255)-int((c>>8)&255);
                return popup==side ? blueMinusGreen < -40 : blueMinusGreen > 60;
            };
            if (matches(preview.width/4,Visible::Left) && matches(preview.width*3/4,Visible::Right)) return;
        } while (GetTickCount64()<end);
        require(false,reason);
    };
    expect(Visible::None,"initial blue window missing");
    auto popup=window(320,340,true,main);
    KillTimer(popup,1);
    require(isAttachedPopup(source,popup),"owned popup pointer target");
    expect(Visible::Left,"owned popup missing");
    auto independent=window(320,340,true);
    require(!isAttachedPopup(source,independent),"independent popup pointer target");
    if (legacy) {
        // 独立窗口仍在左侧，附属窗口向右移动并越界 80 像素。只应录到右侧的可见部分。
        RECT bounds{};
        require(GetWindowRect(main,&bounds)!=0,"main window position");
        auto movePopup=[&](int offset) {
            require(SetWindowPos(popup,nullptr,bounds.left+offset,bounds.top,0,0,
                                 SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE)!=0,"move popup");
        };
        movePopup(400);
        expect(Visible::Right,"popup not clipped or independent window captured");
        require(video.width()==640 && video.height()==360,"popup changed output size");
        movePopup(0);
    } else {
        // 原生合成只能整组开关，存在冲突时应只显示主窗口。
        expect(Visible::None,"independent popup captured");
    }
    DestroyWindow(independent);
    expect(Visible::Left,"owned popup did not return");
    // 用同进程的独立普通窗口遮住同一位置，关闭弹窗后应重新看到蓝色底图。
    auto other=window(320,340,true,nullptr,WS_OVERLAPPEDWINDOW);
    UpdateWindow(other);
    DestroyWindow(popup);
    expect(Visible::None,"popup remained or unrelated window captured");
    DestroyWindow(other);
    DestroyWindow(main);
    std::cout<<(legacy?"legacy":"native")<<" popup, dismissal and window isolation: OK\n";
    return 0;
}

// 对同一组点击和一个贴边的半透明指针比较逐像素结果，检测 UV 平面偏移及透明度差异。
static void compareOverlayPaths(ID3D11Device* device) {
    constexpr int width=128,height=96;
    std::vector<BYTE> cpu(width*height*3/2,128);
    D3D11_TEXTURE2D_DESC d{};
    d.Width=width;d.Height=height;
    d.MipLevels=d.ArraySize=d.SampleDesc.Count=1;
    d.Format=DXGI_FORMAT_NV12;
    d.Usage=D3D11_USAGE_DEFAULT;
    d.BindFlags=D3D11_BIND_RENDER_TARGET;
    D3D11_SUBRESOURCE_DATA data{cpu.data(),width,0};
    ComPtr<ID3D11Texture2D> input,output,readback;
    if (FAILED(device->CreateTexture2D(&d,&data,&input)) ||
        FAILED(device->CreateTexture2D(&d,nullptr,&output))) {
        std::cout<<"NV12 surface unavailable, using software overlays\n";
        return;
    }
    ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(&context);
    CursorImage cursor;
    cursor.width=11;cursor.height=13;cursor.top=85;cursor.left=-1;cursor.revision=1;
    cursor.clip={0,84,10,96};
    cursor.pixels.assign(cursor.width*cursor.height,{190,89,159,192});
    RECT rect{0,0,width,height};
    std::array waves{rippleAt({.25f,.5f,false,1},rect,1290001),
                     rippleAt({.75f,.5f,true,1},rect,2240001)};
    RippleRenderer renderer;
    if (!renderer.draw(device,context.Get(),input.Get(),output.Get(),waves,&cursor)) {
        std::cout<<"GPU overlay unavailable, using software overlays\n";
        return;
    }
    blendRipples(cpu.data(),{width,height},waves);
    cursor.blend(cpu.data(),{width,height});
    d.BindFlags=0;d.Usage=D3D11_USAGE_STAGING;d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    require(SUCCEEDED(device->CreateTexture2D(&d,nullptr,&readback)),"overlay readback");
    context->CopyResource(readback.Get(),output.Get());
    D3D11_MAPPED_SUBRESOURCE map{};
    require(SUCCEEDED(context->Map(readback.Get(),0,D3D11_MAP_READ,0,&map)),"map overlay");
    int error=0;
    for (int y=0;y<height*3/2;++y) for (int x=0;x<width;++x) {
        auto gpu=static_cast<const BYTE*>(map.pData)[y*map.RowPitch+x];
        error=std::max(error,std::abs(int(gpu)-cpu[y*width+x]));
    }
    context->Unmap(readback.Get(),0);
    std::cout<<"GPU vs CPU overlay, max difference="<<error<<std::endl;
    require(error<=2,"overlay paths disagree");
}

// 只取一次底图。依次合成点击、清除、预览，检查静止画面没有残影且未改写已提交的帧。
static void rippleRecording() {
    Readback media;
    auto hwnd=window(640,360,true);
    Video video({hwnd,nullptr,GetCurrentProcessId(),L"测试",640,360});
    compareOverlayPaths(video.device());
    auto start=GetTickCount64();
    while (!video.update()) {
        require(GetTickCount64()-start<4000,"waiting for click test surface");
        pump();
    }
    auto read=[](IMFMediaBuffer* buffer) {
        BYTE* data{};
        DWORD length{};
        require(SUCCEEDED(buffer->Lock(&data,nullptr,&length)),"read NV12");
        std::vector<BYTE> result(data,data+length);
        buffer->Unlock();
        return result;
    };
    const auto clean=read(video.buffer(false).Get());
    require(clean.size()==640*360*3/2,"initial frame");
    Clicks clicks;
    clicks.add({.25f,.75f,false});
    clicks.add({.75f,.75f,true});
    // 指针恰好停留在测试窗上时排除自身，保留合成事件以便逐字节比较。
    Progress visibility;
    visibility.recorderPid=GetCurrentProcessId();
    visibility.controlsVisibleFrom=INT64_MAX;
    require(video.compose(clicks,visibility),"overlay");
    auto painted=video.buffer(false);
    auto marks=read(painted.Get());
    for (int x:{160,480}) {
        int maxU=0,maxV=0;
        for (int j=246;j<294;j+=2) for (int i=x-24;i<x+24;i+=2) {
            int pos=640*(360+j/2)+i;
            maxU=std::max(maxU,int(marks[pos])-clean[pos]);
            maxV=std::max(maxV,int(marks[pos+1])-clean[pos+1]);
        }
        require(x==160?maxV>55:maxU>55,"NV12 ripple color");
        require(marks[640*270+x+6]!=clean[640*270+x+6],"ring luminance");
    }
    Preview preview;
    auto publish=[&] {
        auto previous=preview.version.load();
        auto end=GetTickCount64()+2500;
        do {
            video.preview(preview);
            if (preview.version!=previous) return;
            pump();
        } while (GetTickCount64()<end);
        require(false,"new preview on static source");
    };
    publish();
    auto frame=preview.pixels;
    clicks.clear();
    require(video.compose(clicks,visibility),"clear overlay");
    publish();
    require(frame!=preview.pixels && read(video.buffer(false).Get())==clean,"clean restored");
    require(read(painted.Get())==marks,"asynchronous frame protected");
    video.pausePreview();
    preview.pixels.clear();
    publish();
    require(!preview.pixels.empty(),"static preview restored after pause");
    DestroyWindow(hwnd);
    std::cout<<"static source overlays and preview: OK, GPU="<<video.gpuFrames()<<std::endl;
}

struct ClipInfo {
    Resolution size;
    int64_t ms;
};

// 回读 MP4 的视频尺寸、时长和实际视频样本，防止只有文件名或容器头的空文件通过验证。
static ClipInfo probeClip(const fs::path& file) {
    Microsoft::WRL::ComPtr<IMFSourceReader> reader;
    Microsoft::WRL::ComPtr<IMFMediaType> type;
    auto path=fs::absolute(file);
    require(SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(),nullptr,&reader)),"open MP4");
    constexpr DWORD video=DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
    require(SUCCEEDED(reader->GetNativeMediaType(video,0,&type)),"video track");
    UINT32 width{},height{};
    require(SUCCEEDED(MFGetAttributeSize(type.Get(),MF_MT_FRAME_SIZE,&width,&height)),"video frame size");
    PROPVARIANT duration{};
    require(SUCCEEDED(reader->GetPresentationAttribute(DWORD(MF_SOURCE_READER_MEDIASOURCE),MF_PD_DURATION,&duration)),
            "MP4 duration");
    int64_t ms=duration.vt==VT_UI8 ? int64_t(duration.uhVal.QuadPart/10000) : 0;
    PropVariantClear(&duration);
    require(ms>0,"empty MP4");
    Microsoft::WRL::ComPtr<IMFSample> sample;
    DWORD flags{},length{};
    for (int i=0;i<8 && !sample;++i) {
        require(SUCCEEDED(reader->ReadSample(video,0,nullptr,&flags,nullptr,&sample)),"read video sample");
        if (flags&MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    require(sample && SUCCEEDED(sample->GetTotalLength(&length)) && length>0,"empty video sample");
    return {{int(width),int(height)},ms};
}

static void checkClips(const fs::path& directory,const std::vector<fs::path>& previous) {
    auto files=clips(directory);
    std::erase_if(files,[&](const auto& file){return std::binary_search(previous.begin(),previous.end(),file);});
    const std::array<Resolution,4> expected{{{1920,1080},{1280,720},{960,540},{640,360}}};
    require(files.size()==expected.size(),"wrong MP4 count");
    Readback startup;
    for (size_t i=0;i<files.size();++i)
        require(probeClip(files[i]).size==expected[i],"wrong MP4 dimensions");
}

// 输出规格在录制期间锁定。每档分辨率单独启动一次采集，首档还会验证运行中切源与拒绝改画质。
static void recordResolution(Options cfg,Resolution output,HWND alternate=nullptr) {
    Progress progress;
    Changes changes;
    progress.changes=&changes;
    Result result;
    std::atomic_bool done=false;
    std::thread worker([&,initial=cfg]{result=record(initial,progress);done=true;});
    unsigned version=0;
    auto expect=[&](bool rejected=false) {
        auto deadline=GetTickCount64()+10000;
        for (;;) {
            require(!done && GetTickCount64()<deadline,"recording ended or change timed out");
            pump();
            std::scoped_lock guard(changes.lock);
            if (changes.version==version) continue;
            ++version;
            require(changes.version==version && !changes.busy,"change acknowledgement");
            require(changes.error.empty()!=rejected,"change accepted or rejected incorrectly");
            const Options& current=changes.current;
            require(current.source.window==cfg.source.window && current.resolution==cfg.resolution,
                    "wrong source or output selection");
            require(progress.segment==1 && progress.width==output.width && progress.height==output.height,
                    "unexpected split or dimensions");
            auto expected=recommend(cfg.scene,output.width,output.height,cfg.quality.fps);
            require(current.autoBitrate && current.quality.kbps==expected.kbps &&
                    current.scene==cfg.scene && current.quality.fps==cfg.quality.fps,
                    "unexpected quality setting");
            // 使用实际生效的推荐码率提交下一项，确保一次只改变待检验的设置。
            cfg=current;
            std::cout<<"output="<<output.width<<"x"<<output.height<<" kbps="<<current.quality.kbps
                     <<" rejected="<<rejected<<std::endl;
            break;
        }
        auto end=GetTickCount64()+(rejected?120:800);
        while (!done && GetTickCount64()<end) pump();
        require(!done,"recording stopped early");
    };
    try {
        expect();
        if (alternate) {
            cfg.source={alternate,nullptr,GetCurrentProcessId(),L"绿色测试窗口",640,360};
            require(changes.submit(cfg),"submit window");
            expect();
            auto deny=[&](auto change) {
                auto update=cfg;
                change(update);
                require(changes.submit(update),"submit locked change");
                expect(true);
            };
            deny([](Options& o){o.scene=Scene::Game;});
            deny([](Options& o){o.resolution={1280,720};});
            deny([](Options& o){o.quality.fps=60;});
            deny([](Options& o){o.autoBitrate=false;o.quality.kbps+=500;});
        }
    } catch (...) {
        progress.stop=true;
        worker.join();
        throw;
    }
    progress.stop=true;
    worker.join();
    require(result.ok && result.message.empty() && fs::exists(result.file),"finalize resolution recording");
}

static int resolutionRecording(const fs::path& directory) {
    auto previous=clips(directory);
    auto blue=window(720,540);
    auto green=window(640,360,true);
    try {
        Options cfg;
        cfg.directory=directory;
        cfg.source={blue,nullptr,GetCurrentProcessId(),L"蓝色测试窗口",720,540};
        require(fits(cfg.resolution,displayLimit(cfg.source)),"1080p test needs a 1920x1080 or larger display");
        cfg.scene=Scene::Daily;
        cfg.segmentSeconds=0;
        cfg.quality={30,1000}; // 故意提供非推荐码率，检查编码端是否按实际输出重新计算。
        cfg.sound=Sound::None;
        cfg.microphone=false;
        recordResolution(cfg,{1920,1080},green);
        cfg.source={green,nullptr,GetCurrentProcessId(),L"绿色测试窗口",640,360};
        cfg.resolution={1280,720};
        recordResolution(cfg,cfg.resolution);
        cfg.resolution={960,540};
        recordResolution(cfg,cfg.resolution);
        cfg.resolution={};
        recordResolution(cfg,{640,360});
    } catch (...) {
        DestroyWindow(blue); DestroyWindow(green);
        throw;
    }
    DestroyWindow(blue); DestroyWindow(green);
    checkClips(directory,previous);
    return 0;
}

enum class SplitCase { Single, Parts, Merged, Changed };

static void segmentCase(HWND hwnd,const fs::path& folder,int seconds,SplitCase mode) {
    const bool single=mode==SplitCase::Single, change=mode==SplitCase::Changed;
    const bool merge=mode==SplitCase::Merged || change;
    const int target=single?1:mode==SplitCase::Merged?3:2;
    const int period=seconds*1000;
    const Resolution full{640,360}, reduced{512,288};
    Options cfg;
    cfg.directory=folder;
    cfg.source={hwnd,nullptr,GetCurrentProcessId(),L"分段测试窗口",full.width,full.height};
    cfg.resolution=full;
    cfg.sound=Sound::None;
    cfg.microphone=false;
    cfg.segmentSeconds=single?0:seconds;
    cfg.autoMerge=merge;
    Progress progress;
    Changes changes;
    progress.changes=&changes;
    Result result;
    std::atomic_bool done=false;
    bool submitted=false, rejected=false, firstReadable=false;
    int64_t stopAt=single?period+650:-1;
    auto deadline=GetTickCount64()+30000+ULONGLONG(target)*period;
    std::thread worker([&]{result=record(cfg,progress);done=true;});
    try {
        while (!done) {
            pump();
            require(GetTickCount64()<deadline,"timed split timeout");
            const int64_t elapsed=progress.elapsedMs;
            if (change && !submitted && elapsed>=350) {
                auto update=cfg;
                update.resolution=reduced;
                update.quality.fps=24;
                submitted=changes.submit(update);
            }
            if (submitted && !rejected) {
                std::scoped_lock guard(changes.lock);
                if (!changes.busy && changes.version>=2) {
                    require(!changes.error.empty() && changes.current.resolution==full &&
                            changes.current.quality.fps==cfg.quality.fps,"quality change not rejected");
                    rejected=true;
                }
            }
            // 以已完成的切换为准，避免编码器启动耗时导致刚创建最后一段就停止。
            if (progress.segment>=target && stopAt<0) stopAt=elapsed+std::clamp(period/3,350,750);
            if (!firstReadable && progress.savedSegments>0) {
                for (const auto& path:clips(folder,true)) {
                    if (path.filename().wstring().find(L"录制中")!=wstring::npos) continue;
                    auto first=probeClip(path);
                    require(progress.active && first.size==full,"first segment not readable while recording");
                    require(std::abs(first.ms-period)<=std::max(800,period/5),"split interval");
                    firstReadable=true;
                    break;
                }
            }
            if (stopAt>=0 && elapsed>=stopAt) { progress.stop=true; break; }
        }
    } catch (...) {
        progress.stop=true;
        worker.join();
        throw;
    }
    worker.join();
    if (!result.message.empty())
        std::cout<<reinterpret_cast<const char*>(fs::path(result.message).u8string().c_str())<<std::endl;
    require(result.ok && fs::exists(result.file),"recording not saved");
    require(progress.segment==target && progress.savedSegments==target && (single || firstReadable),
            "wrong active or saved segment count");
    require(result.merged==merge,"unexpected merge result");
    if (merge) require(progress.mergePercent==100,"merge progress not complete");
    if (change) require(rejected,"missing rejection for locked quality");

    // 检查全部子目录，修改画质被拒后定时分段仍应正常合并，且不遗留原片。
    auto files=clips(folder,true);
    require(files.size()==size_t(merge?1:target),"unexpected final MP4 count");
    int64_t total=0;
    for (const auto& file:files) {
        auto info=probeClip(file);
        require(info.size==full,"wrong segment dimensions");
        total+=info.ms;
    }
    require(total>=stopAt-450 && std::abs(total-progress.elapsedMs.load())<=500,"missing or duplicated media time");
    std::cout<<folder.filename().string()<<" segments="<<progress.segment<<" files="<<files.size()
             <<" merged="<<result.merged<<" duration_ms="<<total<<std::endl;
}

// 用本次测试生成的副本模拟异常结束和合并目标冲突，不触碰目录中已有的录像。
static void protectParts(const fs::path& folder) {
    const auto original=clips(folder/L"parts",true);
    require(original.size()==2,"expected two split sources");
    // 单段同名文件被替换后，保留该文件，不将它当作成片移动。
    {
        Options cfg;
        cfg.directory=folder/L"changed_single";
        RecordingFiles single(cfg);
        auto path=single.name(1);
        fs::copy_file(original[0],path);
        single.saved(path);
        fs::rename(path,cfg.directory/L"原录像.mp4");
        fs::copy_file(original[1],path);
        Progress progress;
        auto changed=single.complete(L"",progress);
        require(!changed.ok && !changed.message.empty() && fs::exists(path) &&
            fs::file_size(path)==fs::file_size(original[1]),"replaced single clip was moved");
    }
    for (int mode=0;mode<4;++mode) {
        Options cfg;
        cfg.autoMerge=true;
        cfg.directory=folder/(L"protect_"+std::to_wstring(mode));
        RecordingFiles files(cfg);
        for (int index:{1,2}) {
            auto path=files.name(index);
            fs::copy_file(original[index-1],path);
            files.saved(path);
        }
        auto conflict=files.name(1).parent_path();
        conflict+=L".mp4";
        if (mode==1) fs::copy_file(original[0],conflict);
        if (mode==2) fs::rename(files.name(1),cfg.directory/L"用户另存.mp4");
        if (mode==3) {
            fs::rename(files.name(1),cfg.directory/L"原录像.mp4");
            fs::copy_file(original[0],files.name(1));
        }
        Progress progress;
        auto result=files.complete(mode==0 ? L"录制窗口已关闭。" : L"",progress);
        require(result.ok && !result.merged && !result.message.empty(),"failure must preserve recordings");
        auto first=mode==2 ? cfg.directory/L"用户另存.mp4" : files.name(1);
        require(fs::file_size(first)==fs::file_size(original[0]) &&
                fs::file_size(files.name(2))==fs::file_size(original[1]),"split data lost");
        if (mode==1) require(fs::file_size(conflict)==fs::file_size(original[0]),"target overwritten");
        require(clips(cfg.directory,true).size()==size_t((mode==1 || mode==3)?3:2),"left partial merge");
    }
    std::cout<<"interruption, target conflict and renamed file protection OK"<<std::endl;
}

static int segmentRecording(const fs::path& directory,int seconds) {
    require(seconds>=1 && seconds<=7200,"segment seconds must be 1..7200");
    auto folder=directory/(L"segments_"+std::to_wstring(GetCurrentProcessId())+L"_"+std::to_wstring(GetTickCount64()));
    require(fs::create_directories(folder),"create isolated test folder");
    Readback startup;
    auto hwnd=window(640,360);
    try {
        segmentCase(hwnd,folder/L"single",seconds,SplitCase::Single);
        segmentCase(hwnd,folder/L"parts",seconds,SplitCase::Parts);
        segmentCase(hwnd,folder/L"merged",seconds,SplitCase::Merged);
        segmentCase(hwnd,folder/L"changed",seconds,SplitCase::Changed);
        protectParts(folder);
    } catch (...) {
        DestroyWindow(hwnd);
        throw;
    }
    DestroyWindow(hwnd);
    return 0;
}

// 只激活默认播放设备，不保存任何声音。低版本分支必须拒绝单进程请求，不能扩大收音范围。
static void endpointCheck() {
    Progress progress;
    Options cfg;
    cfg.sound=Sound::Process;
    bool denied=false;
    try {
        Audio isolated(cfg,progress,WindowsFeatures{18363});
        isolated.waitReady();
    } catch (const Failure& error) {
        denied=error.message.find(L"不支持指定进程")!=wstring::npos;
    }
    require(denied,"process loopback must not broaden capture on old builds");
    cfg.sound=Sound::All;
    Audio endpoint(cfg,progress,WindowsFeatures{18363});
    endpoint.waitReady();
    require(endpoint.endpointOnly(),"expected Win10 endpoint fallback");
    endpoint.start(now100ns());
    Sleep(180);
    endpoint.finish();
    std::cout<<"Windows 10 endpoint branch and isolation check OK\n";
}

// 实际驱动窗口尺寸变化、预览暂停和录制源消失，检查失败时已录制的视频仍能回读。
static int stressRecording(const fs::path& directory) {
    Readback startup;
    HWND hwnd=window(640,360);
    Options cfg;
    cfg.directory=directory/(L"stress_"+std::to_wstring(GetTickCount64()));
    cfg.source={hwnd,nullptr,GetCurrentProcessId(),L"压力测试",640,360};
    cfg.resolution={640,360};
    cfg.segmentSeconds=1;
    cfg.autoMerge=true;
    cfg.sound=Sound::None;
    Progress progress;
    Preview preview;
    Changes changes;
    progress.preview=&preview;
    progress.changes=&changes;
    Result result;
    std::atomic_bool done=false;
    std::thread worker([&]{result=record(cfg,progress);done=true;});
    auto deadline=GetTickCount64()+20000;
    unsigned phase{};
    uint64_t pausedVersion{};
    int64_t nextResize=100;
    bool closed=false,disabled=false,resumed=false,badMic=false,rejected=false;
    try {
        while (!done) {
            pump();
            require(GetTickCount64()<deadline,"stress timed out");
            const auto time=progress.elapsedMs.load();
            if (time>=nextResize && time<1700) {
                nextResize+=65;
                ++phase;
                SetWindowPos(hwnd,nullptr,60,60,(phase%2)?511:720,(phase%2)?451:405,SWP_NOACTIVATE|SWP_NOZORDER);
            }
            if (time>=300 && !badMic) {
                Options updated=cfg;
                updated.microphone=true;
                updated.microphoneId=L"non-existent-recorder-test-device";
                badMic=changes.submit(updated);
            }
            if (badMic && !rejected) {
                std::scoped_lock guard(changes.lock);
                if (!changes.busy && changes.version>=2) {
                    require(!changes.error.empty() && !changes.current.microphone,"invalid mic not rolled back");
                    rejected=true;
                }
            }
            if (time>=1800 && !disabled) {
                preview.enabled=false;
                disabled=true;
            }
            if (time>=2000 && !pausedVersion) {
                pausedVersion=preview.version;
                require(pausedVersion>0,"preview never arrived");
            }
            if (time>=2450 && !resumed) {
                require(preview.version==pausedVersion,"disabled preview still updated");
                preview.enabled=true;
                resumed=true;
            }
            if (time>=3550 && !closed) {
                require(preview.version>pausedVersion,"preview did not resume");
                std::scoped_lock guard(preview.lock);
                require(preview.width>0 && preview.height>0 &&
                    preview.pixels.size()==size_t(preview.width)*preview.height,"preview dimensions");
                auto color=preview.pixels[preview.width*preview.height/2+preview.width/2];
                require((color&255)>((color>>16)&255)+50,"preview pixel format or scaling");
                DestroyWindow(hwnd);
                closed=true;
            }
        }
    } catch (...) {
        progress.stop=true;
        worker.join();
        if (IsWindow(hwnd)) DestroyWindow(hwnd);
        throw;
    }
    worker.join();
    if (IsWindow(hwnd)) DestroyWindow(hwnd);
    require(closed && rejected && result.ok && !result.merged && !result.message.empty(),"lost source not preserved");
    auto files=clips(cfg.directory,true);
    require(files.size()==size_t(progress.savedSegments.load()) && files.size()>=3,"unexpected split cleanup");
    for (auto& file:files) {
        require(file.filename().wstring().find(L"录制中")==wstring::npos,"left stale pending file");
        require(probeClip(file).size==cfg.resolution,"resize changed encoded size");
    }
    std::cout<<"resize="<<phase<<" previews="<<preview.version<<" saved="<<progress.savedSegments
             <<" frames="<<progress.frames<<" missed="<<progress.missed<<" rollback=OK\n";
    return 0;
}

// 与正式界面走同一条匿名会话通道，不改注册表，不接触实际麦克风和桌面画面。
static int sessionRecording(const fs::path& directory) {
    WNDCLASSW cls{};
    cls.hInstance=GetModuleHandleW(nullptr);
    cls.lpszClassName=L"LightRecorderWindow";
    cls.lpfnWndProc=[](HWND h,UINT msg,WPARAM wp,LPARAM lp)->LRESULT {
        auto session=reinterpret_cast<Session*>(GetWindowLongPtrW(h,GWLP_USERDATA));
        if (msg==confirmSession) return session && session->accepts(wp,lp);
        return DefWindowProcW(h,msg,wp,lp);
    };
    require(RegisterClassW(&cls)!=0,"register session test");
    auto owner=CreateWindowExW(0,cls.lpszClassName,L"会话测试",WS_OVERLAPPED,0,0,100,100,
        nullptr,nullptr,cls.hInstance,nullptr);
    if (!owner) throw std::runtime_error("owner");
    auto blue=window(640,360),green=window(512,400,true);
    Options cfg;
    cfg.directory=directory/(L"会话_"+std::to_wstring(GetTickCount64()));
    cfg.source={blue,nullptr,GetCurrentProcessId(),L"蓝色窗口",640,360};
    cfg.resolution={640,360};
    cfg.segmentSeconds=1;
    cfg.autoMerge=true;
    Session session(owner,cfg);
    SetWindowLongPtrW(owner,GWLP_USERDATA,LONG_PTR(&session));
    auto& progress=session.status();
    Changes changes;
    Preview preview;
    Result result;
    std::atomic_bool done{};
    std::thread worker([&]{result=session.run(); done=true;});
    int phase=0;
    bool bluePreview=false,greenPreview=false;
    auto deadline=GetTickCount64()+25000;
    try {
        while (!done) {
            pump();
            require(GetTickCount64()<deadline,"session timeout");
            session.sync(changes,preview);
            if (!preview.pixels.empty()) {
                auto c=preview.pixels[size_t(preview.height/2)*preview.width+preview.width/2];
                bluePreview|=(c&255)>((c>>8)&255)+60;
                greenPreview|=((c>>8)&255)>(c&255)+40;
            }
            if (phase==0 && changes.version==1 && progress.elapsedMs>400) {
                require(session.processId() && session.processId()!=GetCurrentProcessId(),"media worker isolation");
                auto next=changes.current;
                next.source={green,nullptr,GetCurrentProcessId(),L"绿色窗口",512,400};
                require(changes.submit(next),"request switch");
                phase=1;
            } else if (phase==1 && changes.version==2) {
                require(changes.error.empty() && changes.current.source.window==green,"worker switch receipt");
                auto bad=changes.current;
                bad.microphone=true;
                bad.microphoneId=L"non-existent-recorder-test-device";
                require(changes.submit(bad),"submit rollback");
                phase=2;
            } else if (phase==2 && changes.version==3) {
                require(!changes.error.empty() && !changes.current.microphone &&
                        changes.current.source.label==L"绿色窗口","rollback receipt");
                auto updated=changes.current;
                updated.directory=directory/L"invalid";
                require(changes.submit(updated),"submit locked directory");
                phase=3;
            } else if (phase==3 && changes.version==4) {
                require(changes.error==lockedReason && changes.current.directory==cfg.directory,
                        "session ignored a locked setting instead of rejecting it");
                phase=4;
            }
            if (progress.elapsedMs>=2450) progress.stop=true;
        }
    } catch (...) {
        progress.stop=true;
        worker.join();
        DestroyWindow(blue);DestroyWindow(green);DestroyWindow(owner);
        throw;
    }
    worker.join();
    DestroyWindow(blue);DestroyWindow(green);DestroyWindow(owner);
    require(phase==4 && bluePreview && greenPreview && !session.processId(),"incomplete session");
    require(result.ok && result.merged && progress.savedSegments==3 && progress.mergePercent==100 &&
        clips(cfg.directory,true).size()==1,"worker merge failed");
    Readback startup;
    auto info=probeClip(result.file);
    require(info.size==cfg.resolution && std::abs(info.ms-progress.elapsedMs.load())<250,"worker output");
    std::cout<<"worker, live preview, change, rollback, merge OK\n";
    return 0;
}

// 每个测试分支（含失败退出）都应对称释放主线程的 COM/WinRT 资源。
struct TestApartment {
    TestApartment() {winrt::init_apartment(winrt::apartment_type::single_threaded);}
    ~TestApartment() {winrt::uninit_apartment();}
};

int wmain(int argc,wchar_t** argv) try {
    if (argc==3 && wstring(argv[1])==L"--recording-session") {
        return runSessionWorker((wstring(argv[1])+L" "+argv[2]).c_str()).value_or(1);
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetConsoleOutputCP(CP_UTF8);
    if (argc==1) { units(); return 0; }
    if (argc>=5 && wstring(argv[1])==L"tone") return tone(argv[2],_wtoi(argv[3]),_wtoi(argv[4]));
    if (argc>=3 && wstring(argv[1])==L"fixture") {
        auto h = window(640,360);
        auto until = GetTickCount64()+_wtoi(argv[2])*1000;
        while (IsWindow(h) && GetTickCount64()<until) pump();
        return 0;
    }
    TestApartment apartment;
    if (argc==2 && wstring(argv[1])==L"popup") return popupRecording();
    if (argc==2 && wstring(argv[1])==L"ripples") { rippleRecording(); return 0; }
    if (argc==2 && wstring(argv[1])==L"endpoint") { endpointCheck(); return 0; }
    if (argc==3 && wstring(argv[1])==L"stress") return stressRecording(argv[2]);
    if (argc==3 && wstring(argv[1])==L"session") return sessionRecording(argv[2]);
    if (argc==3 && wstring(argv[1])==L"resolution") return resolutionRecording(argv[2]);
    if (wstring(argv[1])==L"segments") {
        require(argc==3 || argc==4,"usage: recorder_test segments outputdir [seconds]");
        return segmentRecording(argv[2],argc==4?_wtoi(argv[3]):2);
    }
    if (wstring(argv[1])==L"monitor") {
        // 显示器切换测试只在内存中获取帧并验证格式，不将桌面内容保存到文件。
        auto hwnd=window(720,400);
        auto displays=monitors();
        require(!displays.empty(),"display");
        Source src{hwnd,nullptr,GetCurrentProcessId(),L"测试",720,400};
        require(SUCCEEDED(MFStartup(MF_VERSION)),"media startup");
        std::unique_ptr<Video> video;
        for (auto& source:std::array<Source,3>{src,displays.front(),src}) {
            auto candidate=std::make_unique<Video>(source,video.get());
            auto start=GetTickCount64();
            while(!candidate->update()) {
                require(GetTickCount64()-start<4000,"no video");
                pump();
            }
            require(candidate->width()==720 && candidate->height()==400,"resolution changed");
            if(video) require(candidate->device()==video->device(),"device changed");
            DWORD length{};
            require(SUCCEEDED(candidate->buffer(candidate->gpuFrames())->GetCurrentLength(&length))
                && length==720*400*3/2,"buffer size");
            std::cout<<(source.window?"window":"monitor")<<" buffer "<<length<<" GPU="<<candidate->gpuFrames()
                <<" elapsed "<<GetTickCount64()-start<<" ms"<<std::endl;
            video=std::move(candidate);
        }
        video.reset();
        MFShutdown();
        DestroyWindow(hwnd);
        return 0;
    }
    require(argc>=8,"usage: test outputdir width height fps kbps ms mode [pid] [virtual input match]");
    Options cfg;
    // 原有命令行以实录窗口大小和给定码率为准，不套用界面的默认画质。
    cfg.resolution={};
    cfg.autoBitrate=false;
    cfg.segmentSeconds=0;
    cfg.directory=argv[1];
    int w=_wtoi(argv[2]), h=_wtoi(argv[3]);
    auto hwnd=window(w,h);
    cfg.source={hwnd,nullptr,GetCurrentProcessId(),L"测试",w,h};
    cfg.quality={_wtoi(argv[4]),_wtoi(argv[5])};
    int duration=_wtoi(argv[6]);
    wstring mode=argv[7];
    if (mode==L"process" || mode==L"mixed") {
        require(argc>=9,"pid required");
        for (auto& p:programs()) if (p.pid==DWORD(_wtoi(argv[8]))) cfg.program=p;
        cfg.sound=Sound::Process;
        require(sameProgram(cfg.program),"target not found");
    }
    if (mode==L"all") cfg.sound=Sound::All;
    if (mode==L"mic" || mode==L"mixed") {
        require(argc>=10,"device required");
        for (auto& d:microphones()) if (!d.id.empty() && d.label.find(argv[9])!=wstring::npos)
            cfg.microphoneId=d.id;
        require(!cfg.microphoneId.empty(),"test mic not found");
        cfg.microphone=true;
    }
    Progress p;
    Preview preview;
    p.preview=&preview;
    Changes changes;
    HWND other{};
    if (mode==L"switch") {
        p.changes=&changes;
        other=window(420,500,true);
    }
    int step=0;
    Result res;
    std::atomic_bool done=false;
    int pc=0, mic=0;
    std::thread worker([&]{res=record(cfg,p); done=true;});
    bool resized=false, qualityRejected=false;
    while (!done) {
        pump();
        if (p.elapsedMs>=duration) p.stop=true;
        if (mode==L"resize" && p.elapsedMs>duration/2 && !resized) {
            SetWindowPos(hwnd,nullptr,100,100,421,501,SWP_NOACTIVATE|SWP_NOZORDER);
            resized=true;
        }
        if (mode==L"switch") {
            if (step==0 && p.elapsedMs>700) {
                auto invalid=cfg;
                invalid.source.pid=1;
                if (changes.submit(invalid)) ++step;
            } else if (step==1 && p.elapsedMs>1200) {
                cfg.source={other,nullptr,GetCurrentProcessId(),L"测试二",420,500};
                cfg.sound=Sound::Process;
                cfg.followWindow=true;
                if (changes.submit(cfg)) ++step;
            } else if (step==2 && p.elapsedMs>2400) {
                auto update=cfg;
                // 只改手动码率，确认锁定检查不会因场景和帧率保持不变而漏判。
                update.quality.kbps=cfg.quality.kbps==4000?5000:4000;
                if (changes.submit(update)) ++step;
            } else if (step==3 && p.elapsedMs>3300) {
                {
                    std::scoped_lock guard(changes.lock);
                    if (changes.busy) continue;
                    const auto& actual=changes.current;
                    qualityRejected=changes.version==4 && !changes.error.empty() &&
                        actual.quality.fps==cfg.quality.fps && actual.quality.kbps==cfg.quality.kbps &&
                        actual.source.window==other && actual.sound==Sound::Process;
                }
                cfg.source={hwnd,nullptr,GetCurrentProcessId(),L"测试",w,h};
                cfg.sound=Sound::None;
                cfg.followWindow=false;
                if (changes.submit(cfg)) ++step;
            }
        }
        pc=std::max(pc,p.pcLevel.load()); mic=std::max(mic,p.micLevel.load());
    }
    worker.join();
    DestroyWindow(hwnd);
    if (other) {
        DestroyWindow(other);
        std::cout<<"versions="<<changes.version<<" segments="<<p.segment<<"\n";
        require(qualityRejected && changes.version==5 && p.segment==1 && changes.error.empty() &&
                changes.current.source.window==hwnd && changes.current.sound==Sound::None,"switch and quality lock");
    }
    std::cout<<"ok="<<res.ok<<" duration="<<p.elapsedMs<<" frames="<<p.frames
        <<" missed="<<p.missed<<" preview="<<preview.width<<"x"<<preview.height
        <<" pc="<<pc<<" mic="<<mic<<" msg="<<reinterpret_cast<const char*>(fs::path(res.message).u8string().c_str())<<std::endl;
    std::cout<<"file="<<reinterpret_cast<const char*>(res.file.u8string().c_str())<<std::endl;
    return res.ok ? 0 : 2;
} catch (const Failure& e) {
    std::cerr<<"failure: "<<std::hex<<e.code<<std::endl;
    return 2;
} catch (const std::exception& e) {
    std::cerr<<e.what()<<std::endl;
    return 1;
}
