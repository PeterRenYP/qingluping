#include "controls.h"
#include "app_ids.h"
#include "resolution.h"
#include "saving.h"
#include "audio.h"
#include "platform.h"
#include "numbers.h"
#include "session.h"
#include <winrt/base.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <shellapi.h>
#include <wrl/client.h>
#include <windowsx.h>
#include <thread>
#include <chrono>
#include <algorithm>

namespace ui {
using namespace rec;
constexpr UINT finished = WM_APP+1;
constexpr UINT tested = WM_APP+2;
constexpr UINT numericCommit = WM_APP+3;
constexpr UINT applyDevice=WM_APP+4;
constexpr UINT cancelProgram=WM_APP+5;
constexpr UINT timerId=1;


static wstring number(int kbps) {
    wstring result=std::to_wstring(kbps/1000);
    if (kbps%1000) {
        result+=L"." + std::to_wstring(1000+kbps%1000).substr(1);
        while (result.back()==L'0') result.pop_back();
    }
    return result;
}
static wstring clockText(int64_t ms) {
    wchar_t stamp[36]{};
    swprintf_s(stamp,L"%02lld:%02lld:%02lld",ms/3600000,ms/60000%60,ms/1000%60);
    return stamp;
}
static fs::path loadDirectory() {
    wstring path(32768,L'\0');
    DWORD len=DWORD(path.size()*sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER,preferenceKey,L"Directory",RRF_RT_REG_SZ,nullptr,path.data(),&len)==ERROR_SUCCESS
        && path.front() && fs::path(path.c_str()).is_absolute()) return path.c_str();
    return defaultDirectory();
}

// 让主窗口保留原生框架、贴靠、键盘和跨屏缩放。
class App {
    HWND hwnd{},tips{};
    wstring tipText;
    Controls ui;
    Box canvas{},left{},right{},qualityPanel{},savePanel{},footer{},picture{},soundMeter{},micMeter{},
        modeBox{},qualityBox{},soundBox{},micHeading{},folderPath{},statusLine{};
    HTHUMBNAIL thumbnail{};
    HWND thumbnailTarget{};
    Options cfg;
    // 没有手动指定时随目标显示器选择默认档，录制中的画布则由当前视频段决定。
    Resolution limit{},capture{};
    std::optional<Resolution> preference;
    bool customQuality=false;
    ULONGLONG nextSizeCheck{};
    Box sizeField{},fpsField{},rateField{},dimensions{};
    std::vector<Program> processes;
    std::vector<Device> devices;
    bool byWindow=true,follow=true,adjusting=false;
    bool recording=false,stopping=false,testing=false,trialStopping=false,closing=false;
    bool hotkey=false,showError=false,selecting=false,autoSilent=false;
    bool hideRecorder=true,screenVisible=false,exclusionFailed=false,sourceMinimized=false;
    bool showingEmpty=true,showingPrograms=false,showingFull=false,showingTest=false;
    bool showingRecording=false,showingMic=false;
    std::array<bool,5> footerState{};
    Sound shownSound=Sound::None;
    Box audioBody{},qualityInfo{},captureHeader{};
    int fullMeterY{},shortMeterY{},testHeight{};
    bool pressedCanvas{},scaling{},minimized{};
    std::atomic_bool taskDone{};
    bool compact{},paintedMinimized{},paintedLow{},paintedEndpoint{},paintedOverload{},paintedClickWarning{};
    int paintedMerge=-1,paintedSegment{},paintedSaved{};
    Resolution paintedInput{};
    uint64_t paintedPreview{};
    int pad{};
    unsigned seen{};
    Box intervalLabel{},mergeLabel{},feedbackBox{},timerText{};
    int64_t duration{};
    double pcPeak{},micPeak{};
    wstring feedback;
    std::pair<wstring,bool> paintedFeedback;
    wstring shortcut;
    std::thread task;
    std::unique_ptr<Session> session;
    std::unique_ptr<Progress> trialProgress;
    Status* progress{};
    Preview preview;
    Changes changes;
    Result result;
    int px(int n) const {return ui.px(n);}
    bool selected() const {return byWindow ? !!cfg.source.window : !!cfg.source.monitor;}
    void invalidate(Box b) {
        auto area=b.rect();
        if (b.w>0 && b.h>0) InvalidateRect(hwnd,&area,FALSE);
    }
    void report(wstring value,bool error=false) {
        feedback=std::move(value); showError=error;
        // 空提示也可能显示推荐码率或文件大小。只在最终可见内容改变时刷新。
        if (feedbackText(recording?progress->mergePercent.load():-1)!=paintedFeedback)
            invalidate(feedbackBox);
    }

    void tipAreas(bool add) {
        if (!tips) return;
        TOOLINFOW tool{sizeof tool};
        tool.hwnd=hwnd;
        tool.uFlags=TTF_SUBCLASS;
        tool.lpszText=LPSTR_TEXTCALLBACKW;
        for (auto b:{folderPath,feedbackBox}) {
            ++tool.uId;
            tool.rect=b.rect();
            SendMessageW(tips,add?TTM_ADDTOOLW:TTM_NEWTOOLRECTW,0,LPARAM(&tool));
        }
        SendMessageW(tips,TTM_SETMAXTIPWIDTH,0,px(450));
    }

    // 只有正文放不下时，悬停才显示完整目录或错误信息。全屏录制期间不弹出提示窗。
    void provideTip(NMTTDISPINFOW& tip) {
        if (recording && !byWindow) return;
        const bool path=tip.hdr.idFrom==1;
        tipText=path?cfg.directory.wstring():paintedFeedback.first;
        if (tipText.empty()) return;
        auto dc=GetDC(hwnd);
        if (!dc) return;
        auto font=SelectObject(dc,path?ui.fonts.body.native:ui.fonts.detail.native);
        SIZE extent{};
        GetTextExtentPoint32W(dc,tipText.c_str(),int(tipText.size()),&extent);
        SelectObject(dc,font);
        ReleaseDC(hwnd,dc);
        if (extent.cx>=(path?folderPath.w:feedbackBox.w)-px(4)) tip.lpszText=tipText.data();
    }

    void create() {
        ui.root=hwnd;
        ui.appearance(GetDpiForWindow(hwnd));
        tips=CreateWindowExW(WS_EX_TOPMOST,TOOLTIPS_CLASSW,nullptr,WS_POPUP|TTS_NOPREFIX|TTS_ALWAYSTIP,
            0,0,0,0,hwnd,nullptr,GetModuleHandleW(nullptr),nullptr);
        tipAreas(true);
        ui.add(Window,Kind::Segment,L"窗口");
        ui.add(Display,Kind::Segment,L"全屏");
        ui.add(HideRecorder,Kind::Switch,L"全屏录制时隐藏本软件");
        ui.add(SourcePicker,Kind::SourceButton,L"选择录制内容");
        ui.add(Daily,Kind::Segment,L"日常");
        ui.add(Lesson,Kind::Segment,L"教学");
        ui.add(Game,Kind::Segment,L"游戏");
        ui.add(Custom,Kind::Segment,L"自定义");
        ui.add(OutputSize,Kind::DropButton,L"输出分辨率");
        ui.add(Fps,Kind::Number,L"帧率");
        ui.add(Rate,Kind::Number,L"码率");
        ui.add(AutoRate,Kind::Link,L"自动");
        ui.add(Test,Kind::Flat,L"试音",L"\uE9D9");
        ui.add(Off,Kind::Segment,L"关闭");
        ui.add(All,Kind::Segment,L"全局");
        ui.add(Process,Kind::Segment,L"指定进程");
        ui.add(ProgramPicker,Kind::Combo,L"声音来源");
        ui.add(Mic,Kind::Switch,L"麦克风");
        ui.add(MicPicker,Kind::Combo,L"麦克风设备");
        ui.add(Interval,Kind::DropButton,L"自动分段");
        ui.add(AutoMerge,Kind::Switch,L"自动合并");
        ui.add(Folder,Kind::Normal,L"更改目录",L"\uE8B7");
        ui.add(Open,Kind::Normal,L"打开目录",L"\uE8DE");
        ui.add(Toggle,Kind::Record,L"开始录制");
        ui.list(Fps,{L"1",L"5",L"10",L"15",L"24",L"25",L"30",L"48",L"50",L"60",L"90",L"120",
            L"144",L"165",L"180",L"200",L"240"},6);
        ui.list(Rate,{L"0.5",L"1",L"2",L"3",L"4",L"5",L"6",L"8",L"10",L"12",L"15",L"20",L"25",
            L"30",L"40",L"50",L"60",L"80",L"100",L"120",L"150",L"200"},7);
        cfg.directory=loadDirectory();
        loadSaving(cfg);
        hideRecorder=windowsFeatures().excludeWindow() && loadHideRecorder();
        cfg.scene=Scene::Daily;
        cfg.sound=windowsFeatures().tryProcessAudio()?Sound::Process:Sound::None;
        cfg.followWindow=true;
        limit=displayLimit({});
        cfg.resolution=defaultResolution(limit);
        cfg.quality=recommend(cfg.scene,cfg.resolution.width,cfg.resolution.height);
        sourceName();
        showProgram();
        // 初始始终使用系统默认输入，展开列表时再枚举实际设备，避免音频服务拖慢首屏。
        devices={{L"",L"系统默认麦克风"}};
        ui.list(MicPicker,{devices.front().label},0);
        writeQuality();
        for (auto [key,title]:std::array<std::pair<UINT,const wchar_t*>,3>{{
            {'R',L"R"},{VK_F9,L"F9"},{VK_F10,L"F10"}}}) {
            if (RegisterHotKey(hwnd,1,MOD_CONTROL|MOD_ALT|MOD_NOREPEAT,key)) {
                hotkey=true; shortcut=title; break;
            }
        }
        layout();
        sync();
        SetTimer(hwnd,timerId,500,nullptr);
    }

    void segment(int first,int n,Box b) {
        for (int i=0;i<n;++i) {
            int x=b.x+b.w*i/n;
            ui.move(first+i,{x,b.y,b.x+b.w*(i+1)/n-x,b.h});
        }
    }

    // 极小工作区只在原生布局放不下时降低界面密度，不影响捕获和输出像素。
    int layoutDpi(int width,int height) const {
        return std::max(72,std::min({int(GetDpiForWindow(hwnd)),width*96/760,height*96/482}));
    }

    // 只有录制源从空变为已选或反向变化时才移动选择按钮和预览。
    void placeSource() {
        int x=left.x+pad,cw=left.w-2*pad;
        const int height=modeBox.h;
        const int extra=std::clamp(MulDiv(canvas.h,96,ui.fonts.dpi)-482,0,214);
        auto v=[&](int a,int b){return px(a+MulDiv(b-a,extra,214));};
        auto top=captureHeader.bottom();
        showingEmpty=!selected() && !recording;
        picture={x,top,cw,left.bottom()-top-v(9,17)-(showingEmpty?0:v(34,46))};
        ui.centerSource(SourcePicker,showingEmpty);
        if (showingEmpty) {
            dimensions={};
            int btnH=v(32,38);
            int offset=picture.h<px(144)||ui.theme.contrast?0:px(37);
            ui.move(SourcePicker,{x+(cw-px(168))/2,picture.cy()+offset-btnH/2,px(168),btnH});
        } else {
            int infoWidth=compact?px(139):px(160);
            dimensions={x+cw-infoWidth,picture.bottom()+v(5,9),infoWidth,height};
            ui.move(SourcePicker,{x,dimensions.y,cw-infoWidth,height});
        }
        updateThumbnail(false);
        invalidate({x,top,cw,left.bottom()-top-px(6)});
    }

    void placeTest() {
        showingTest=testing;
        const int width=testing?px(99):px(78);
        int y=right.y+(soundBox.y-right.y-testHeight)/2;
        ui.move(Test,{right.right()-pad-width,y,width,testHeight});
        invalidate({right.right()-pad-px(99),y,px(99),testHeight});
    }

    void placePrograms() {
        showingPrograms=cfg.sound==Sound::Process;
        ui.show(ProgramPicker,showingPrograms);
        soundMeter.y=showingPrograms?fullMeterY:shortMeterY;
        invalidate(audioBody);
    }

    void layout() {
        RECT bounds{}; GetClientRect(hwnd,&bounds);
        if (bounds.right<=0 || bounds.bottom<=0 || !ui.root) return;
        canvas={0,0,bounds.right,bounds.bottom};
        auto dpi=layoutDpi(canvas.w,canvas.h);
        if (dpi!=ui.fonts.dpi) ui.appearance(dpi);
        // 矮屏先压缩留白，保持按钮、预览和保存选项均在可用工作区内。
        const int extra=std::clamp(MulDiv(canvas.h,96,dpi)-482,0,214);
        auto v=[&](int minimum,int regular){return px(minimum+MulDiv(regular-minimum,extra,214));};
        compact=canvas.w<px(890) || canvas.h<px(576);
        int margin=v(10,18),gap=v(9,14);
        pad=compact?px(13):px(19);
        int w=canvas.w-2*margin-gap;
        const bool wide=canvas.w>=px(1200) && canvas.h>=px(854);
        int side=wide?std::clamp(w/3,px(452),px(492)):std::clamp(w*37/100,px(310),px(432));
        int barHeight=v(66,86),lower=v(147,184);
        int upper=canvas.h-2*margin-gap-barHeight-lower;
        left={margin,margin,w-side,upper};
        right={left.right()+gap,left.y,side,upper};
        qualityPanel={left.x,left.bottom()+gap,left.w,lower};
        savePanel={right.x,qualityPanel.y,side,lower};
        if (wide) {
            // 大窗口将设置收在右侧，预览使用完整高度，输入框不随窗口无限拉宽。
            left.h=upper+gap+lower;
            qualityPanel={right.x,left.y,side,lower};
            right.y=qualityPanel.bottom()+gap;
            right.h=std::min(px(410),upper-lower-gap);
            savePanel.y=right.bottom()+gap;
        }
        footer={0,canvas.h-barHeight,canvas.w,barHeight};
        timerText={left.x+px(28),footer.cy()-px(24),px(165)-px(28),px(46)};

        int x=left.x+pad, cw=left.w-2*pad;
        int header=v(43,62),row=v(29,37);
        modeBox={left.right()-pad-px(166),left.y+(header-row)/2,px(166),row};
        segment(Window,2,modeBox);
        captureHeader={x,left.y,cw,header};
        const int available=modeBox.x-x-px(110);
        const int hideWidth=std::min(px(190),available);
        ui.move(HideRecorder,{modeBox.x-px(9)-hideWidth,modeBox.y,hideWidth,row});
        placeSource();

        x=qualityPanel.x+pad;cw=qualityPanel.w-2*pad;
        int q=qualityPanel.y+v(9,16);
        int qWidth=std::min(cw-px(82),px(392));
        qualityBox={x+cw-qWidth,q,qWidth,row};
        segment(Daily,4,qualityBox);
        int space=compact?px(9):px(14),fields=cw-space*2;
        int fieldY=qualityBox.bottom()+v(33,42);
        sizeField={x,fieldY,fields*36/100,row};
        fpsField={sizeField.right()+space,fieldY,fields*27/100,row};
        int rateX=fpsField.right()+space;
        rateField={rateX,fieldY,x+cw-rateX,row};
        qualityInfo={x,rateField.bottom(),cw,qualityPanel.bottom()-rateField.bottom()};
        ui.move(OutputSize,sizeField);
        ui.move(Fps,fpsField);
        ui.move(Rate,rateField);
        ui.move(AutoRate,{rateField.right()-px(44),fieldY-v(28,32),px(44),px(24)});

        x=right.x+pad; cw=right.w-2*pad;
        testHeight=v(27,32);
        soundBox={x,right.y+header,cw,row};
        placeTest();
        segment(Off,3,soundBox);
        int audioY=soundBox.bottom()+v(6,11);
        ui.move(ProgramPicker,{x,audioY,cw,row});
        int meterH=v(18,25);
        fullMeterY=audioY+row+v(2,6);
        shortMeterY=audioY+row/2;
        soundMeter={x,fullMeterY,cw,meterH};
        int micY=right.bottom()-v(11,22)-meterH-v(2,7)-row-v(5,12)-v(27,34);
        micY=std::min(micY,fullMeterY+meterH+px(85));
        micHeading={x,micY,cw,v(27,34)};
        audioBody={x,soundBox.bottom(),cw,micY-soundBox.bottom()};
        placePrograms();
        ui.move(Mic,{x+cw-px(50),micY,px(50),micHeading.h});
        int deviceY=micHeading.bottom()+v(5,12);
        ui.move(MicPicker,{x,deviceY,cw,row});
        micMeter={x,deviceY+row+v(2,7),cw,meterH};

        const int saveRow=savePanel.y+v(63,81);
        folderPath={x,savePanel.y+v(34,44),cw,v(22,26)};
        intervalLabel={x,saveRow,px(56),row};
        mergeLabel={x+cw-px(108),saveRow,px(58),row};
        ui.move(Interval,{x+px(61),saveRow,std::min(px(139),cw-px(179)),row});
        ui.move(AutoMerge,{x+cw-px(50),saveRow,px(50),row});
        int half=(cw-px(12))/2;
        int directoryY=savePanel.bottom()-v(10,15)-row;
        ui.move(Folder,{x,directoryY,half,row});
        ui.move(Open,{x+half+px(12),directoryY,cw-half-px(12),row});
        int btnW=compact?px(161):px(185),btnH=v(45,52);
        int recordX=canvas.w-margin-btnW;
        ui.move(Toggle,{recordX,footer.cy()-btnH/2,btnW,btnH});
        const int infoX=margin+px(184);
        feedbackBox={infoX,footer.cy(),recordX-px(16)-infoX,px(24)};
        statusLine={infoX,footer.cy()-px(24),feedbackBox.w,px(24)};
        tipAreas(false);
        SendMessageW(ui[ProgramPicker],CB_SETDROPPEDWIDTH,std::min(canvas.w-px(80),px(535)),0);
        SendMessageW(ui[MicPicker],CB_SETDROPPEDWIDTH,px(428),0);
        InvalidateRect(hwnd,nullptr,FALSE);
    }

    void dropThumbnail() {
        if (thumbnail) DwmUnregisterThumbnail(thumbnail);
        thumbnail=nullptr;
        thumbnailTarget=nullptr;
    }
    // 开始录制前也画出最终画布的比例，用户选其它宽高比时可直接看到将保留的黑边。
    Box previewCanvas() const {
        auto bounds=picture.inset(px(4));
        auto size=outputSize();
        if (size.width<2 || size.height<2) return bounds;
        double scale=std::min(double(bounds.w)/size.width,double(bounds.h)/size.height);
        int w=std::max(1,int(std::round(size.width*scale)));
        int h=std::max(1,int(std::round(size.height*scale)));
        return {bounds.x+(bounds.w-w)/2,bounds.y+(bounds.h-h)/2,w,h};
    }
    void updateThumbnail(bool change) {
        if (change || thumbnailTarget!=cfg.source.window) dropThumbnail();
        if (recording || !byWindow || !cfg.source.window || picture.w<1 || picture.h<1) return;
        DWORD pid{};
        if (!GetWindowThreadProcessId(cfg.source.window,&pid) || pid!=cfg.source.pid || IsIconic(cfg.source.window)) {
            dropThumbnail();
            return;
        }
        if (!thumbnail) {
            if (FAILED(DwmRegisterThumbnail(hwnd,cfg.source.window,&thumbnail))) return;
            thumbnailTarget=cfg.source.window;
        }
        SIZE original{};
        if (FAILED(DwmQueryThumbnailSourceSize(thumbnail,&original)) || !original.cx || !original.cy) {
            dropThumbnail(); return;
        }
        auto frame=previewCanvas();
        double fit=std::min(double(frame.w)/original.cx,double(frame.h)/original.cy);
        int w=int(fit*original.cx),h=int(fit*original.cy);
        DWM_THUMBNAIL_PROPERTIES prop{};
        prop.dwFlags=DWM_TNP_VISIBLE|DWM_TNP_RECTDESTINATION|DWM_TNP_OPACITY|DWM_TNP_SOURCECLIENTAREAONLY;
        prop.rcDestination=Box{frame.x+(frame.w-w)/2,frame.y+(frame.h-h)/2,w,h}.rect();
        prop.fVisible=TRUE;
        prop.opacity=255;
        prop.fSourceClientAreaOnly=FALSE;
        if (FAILED(DwmUpdateThumbnailProperties(thumbnail,&prop))) dropThumbnail();
    }

    struct MeterReading {
        int count,lit,decibels;
        bool operator==(const MeterReading&) const=default;
    };
    MeterReading reading(Box r,double peak) const {
        int count=std::clamp((r.w-px(66))/px(7),24,56);
        double db=peak>1 ? 20*std::log10(peak/32768.): -80.;
        double ratio=std::clamp((db+60.)/60.,0.,1.);
        return {count,int(std::ceil(ratio*count)),db < -60.?-61:int(std::round(db))};
    }
    void drawMeter(Surface& g,Box r,double peak,bool enabled) {
        auto& t=ui.theme;
        const auto [count,litCount,db]=reading(r,peak);
        int span=r.w-px(71);
        // 只按当前平滑电平从左向右连续点亮，音量回落时不保留孤立的峰值格。
        for (int i=0;i<count;++i) {
            const bool lit=enabled && i<litCount;
            int x=r.x+span*i/count;
            COLORREF signal = i*30>=count*27 ? RGB(226,53,72) : i*30>=count*22 ? RGB(232,160,39) :
                (t.dark?RGB(55,207,166):RGB(10,155,121));
            int h=px(8);
            g.rounded({x,r.cy()-h/2,std::max(2,r.x+span*(i+1)/count-x-px(2)),h},
                px(2),lit?(t.contrast?t.accent:signal):t.contrast?t.ghost:t.border);
        }
        wstring readout=!enabled ? L"关闭" : db < -60 ? L"−∞ dB" : std::to_wstring(db)+L" dB";
        g.label(readout,{r.x+span,r.y,r.w-span-px(1),r.h},ui.fonts.detail,enabled?t.muted:t.ghost,DT_RIGHT);
    }

    void paintPreview(Surface& g) {
        auto& f=ui.fonts;
        auto& t=ui.theme;
        const bool empty=!selected() && !recording;
        g.previewBackground(picture,t,ui.fonts.dpi,empty);
        if (empty) return;
        if (recording && !screenVisible) {
            std::scoped_lock guard(preview.lock);
            if (!preview.pixels.empty()) {
                BITMAPINFO info{};
                auto& head=info.bmiHeader;
                head.biSize=sizeof head; head.biWidth=preview.width; head.biHeight=-preview.height;
                head.biPlanes=1; head.biBitCount=32; head.biCompression=BI_RGB;
                auto b=picture.inset(px(5));
                double scale=std::min(double(b.w)/preview.width,double(b.h)/preview.height);
                int w=std::max(1,int(scale*preview.width)),h=std::max(1,int(scale*preview.height));
                // 预览专用的缩放和画刷设置不能影响同一轮绘制中的文字与图标。
                const int saved=SaveDC(g.dc);
                SetStretchBltMode(g.dc,HALFTONE);
                SetBrushOrgEx(g.dc,0,0,nullptr);
                StretchDIBits(g.dc,b.x+(b.w-w)/2,b.y+(b.h-h)/2,w,h,0,0,preview.width,preview.height,
                              preview.pixels.data(),&info,DIB_RGB_COLORS,SRCCOPY);
                if (saved) RestoreDC(g.dc,saved);
                return;
            }
        }
        if (thumbnail) {
            g.fill(previewCanvas(),RGB(0,0,0));
            return;
        }
        auto label=screenVisible?L"全屏预览已暂停":recording?L"正在获取画面":
            sourceMinimized?L"请还原录制窗口":
            byWindow?L"窗口预览不可用":L"全屏录制";
        auto line=t.contrast?t.ink:RGB(202,214,234);
        auto icon=byWindow?L"\uE737":L"\uE7F4";
        int center=picture.cy();
        if (picture.h>px(98))
            g.label(icon,{picture.x,center-px(42),picture.w,px(50)},f.largeIcon,line,DT_CENTER);
        g.label(label,{picture.x,center+(picture.h>px(98)?px(10):-px(12)),picture.w,px(24)},f.body,line,DT_CENTER);
    }

    Resolution inputSize() const {
        if (recording && progress->inputWidth)
            return {progress->inputWidth.load(),progress->inputHeight.load()};
        return capture;
    }
    void paintDimensions(Surface& g) {
        auto input=inputSize();
        if (selected() && input.width)
            g.label(L"采集 "+pixels(input),dimensions,ui.fonts.detail,ui.theme.muted,DT_RIGHT);
    }
    void paintFooter(Surface& g) {
        auto& t=ui.theme; auto& f=ui.fonts;
        g.fill(footer,t.panel);
        g.line(0,footer.y,footer.w,footer.y,t.border);
        int mid=footer.cy();
        int mergeStatus=recording ? progress->mergePercent.load() : -1;
        auto state=testing?(trialStopping?L"正在结束试音":L"试音中"):mergeStatus>=0?L"合并中":stopping?L"保存中":recording?
            (progress->active?L"录制中":L"准备中"):L"待录制";
        const auto signal=recording?t.red:testing?t.accent:t.ghost;
        g.rounded({left.x+px(2),mid-px(9),px(18),px(18)},px(9),blend(t.panel,signal,.15f));
        g.rounded({left.x+px(6),mid-px(5),px(10),px(10)},px(5),signal);
        g.label(clockText(duration),timerText,f.clock,t.ink);
        g.line(left.x+px(166),mid-px(17),left.x+px(166),mid+px(17),t.border);
        wstring status=state;
        if (recording && !stopping && progress->segment>1) status+=L"   ·   第 "+std::to_wstring(progress->segment.load())+L" 段";
        if (recording && !stopping && progress->endpointAudio) status+=L"   ·   默认播放设备";
        Box line=statusLine;
        if (hotkey && !testing && !stopping) {
            int x=line.right()-px(6);
            for (const auto& key:{shortcut,wstring(L"Alt"),wstring(L"Ctrl")}) {
                int w=px(key==L"Ctrl"?39:key==L"Alt"?33:key.size()>2?35:28);
                x-=w;
                Box cap{x,line.y,w,px(23)};
                g.rounded(cap,px(6),t.well,t.border);
                g.label(key,cap,f.key,t.muted,DT_CENTER);
                x-=px(5);
            }
            line.w=x-line.x-px(5);
        }
        g.label(status,line,f.bold,t.ink);
        paintFeedback(g,feedbackBox,mergeStatus);
        if (mergeStatus>=0) {
            const int span=MulDiv(feedbackBox.w,mergeStatus,100);
            g.fill({feedbackBox.x,footer.bottom()-px(7),feedbackBox.w,px(3)},t.well);
            g.fill({feedbackBox.x,footer.bottom()-px(7),span,px(3)},t.accent);
        }
    }

    void paint(HDC dc,const RECT* dirty=nullptr) {
        if (canvas.w<=0 || canvas.h<=0) return;
        auto& t=ui.theme; auto& f=ui.fonts;
        Box area=dirty?Box{dirty->left,dirty->top,dirty->right-dirty->left,dirty->bottom-dirty->top}:canvas;
        if (area.w<1 || area.h<1) return;
        // 合并到同一 WM_PAINT 的多个脏矩形之间可能隔着整个预览，按实际裁剪区跳过无关内容。
        auto visible=[&](Box b){auto r=b.rect();return !dirty || RectVisible(dc,&r)!=FALSE;};
        Surface g(dc,area);
        g.fill(canvas,t.bg);
        for (auto r:{left,right,qualityPanel,savePanel}) {
            auto shadow=r;shadow.h+=2;
            if (visible(shadow)) g.panel(r,t,px(16));
        }
        auto heading=[&](int x,int center,Symbol icon,const wchar_t* str) {
            if (!visible({x,center-px(16),px(136),px(32)})) return;
            g.symbol(icon,{x,center-px(16),px(21),px(32)},t.accent);
            g.label(str,{x+px(29),center-px(16),px(107),px(32)},f.heading,t.ink);
        };
        int x=left.x+pad;
        heading(x,modeBox.cy(),Symbol::Screen,L"录制画面");
        if (visible(picture)) paintPreview(g);
        if (visible(dimensions)) paintDimensions(g);
        x=qualityPanel.x+pad;
        heading(x,qualityBox.cy(),Symbol::Quality,L"画质");
        auto fieldName=[&](Box field,const wchar_t* title,int reserved=0) {
            g.label(title,{field.x,field.y-px(29),field.w-reserved,px(24)},f.detail,t.muted);
        };
        if (visible(qualityPanel)) {
            fieldName(sizeField,L"输出分辨率");
            fieldName(fpsField,fpsField.w<px(90)?L"帧率":L"帧率（帧/秒）");
            fieldName(rateField,rateField.w<px(135)?L"码率":L"码率（Mbps）",px(45));
            auto size=outputSize();
            int y=rateField.bottom();
            auto info=qualityInfo;
            wstring detail=size.width?L"输出 "+pixels(size):L"输出跟随录制源";
            if (recording) {
                g.label(L"\uE72E",{x,y,px(19),info.h},f.icon,t.muted,DT_CENTER);
                info.x+=px(24);info.w-=px(24);
                detail+=L"    ·    录制中画质和保存设置已锁定";
        } else detail+=L"    ·    H.264";
        g.label(detail,info,f.detail,t.muted);
        }
        x=right.x+pad;
        int cw=right.w-2*pad;
        heading(x,right.y+(soundBox.y-right.y)/2,Symbol::Speaker,L"电脑声音");
        if (visible(soundMeter)) drawMeter(g,soundMeter,pcPeak,cfg.sound!=Sound::None);
        int divider=(soundMeter.bottom()+micHeading.y)/2;
        g.line(x,divider,x+cw,divider,t.border);
        heading(x,micHeading.cy(),Symbol::Microphone,L"麦克风");
        if (visible(micMeter)) drawMeter(g,micMeter,micPeak,cfg.microphone);
        if (visible(savePanel)) {
            heading(x,savePanel.y+(folderPath.y-savePanel.y+px(7))/2,Symbol::Folder,L"保存设置");
            g.label(cfg.directory.wstring(),folderPath,f.body,t.muted,DT_PATH_ELLIPSIS);
            g.label(L"自动分段",intervalLabel,f.detail,recording?t.muted:t.ink);
            g.label(L"自动合并",mergeLabel,f.detail,cfg.segmentSeconds && !recording?t.ink:t.muted);
        }
        if (visible(footer)) paintFooter(g);
    }

    std::pair<wstring,bool> feedbackText(int mergeStatus) const {
        wstring info=feedback;
        if (recording && !stopping && progress->clickWarning && info.empty())
            info=L"点击波纹不可用，录制继续。";
        if (recording && !stopping && progress->overloaded && info.empty())
            info=L"录制有掉帧，已降低预览刷新率。";
        if (recording && exclusionFailed && !stopping && !showError)
            info=L"当前系统无法隐藏录屏窗口，请最小化后录制。";
        if (!byWindow && !recording && info.empty() && !windowsFeatures().excludeWindow())
            info=L"隐藏本软件需要 Windows 10 2004 或更新版本。";
        if (testing && progress->endpointAudio) info=L"正在试音默认播放设备。";
        if (recording && progress->minimized && !stopping)
            info=L"窗口已最小化，画面保持上一帧，声音继续录制。";
        if (recording && !stopping && progress->lowSpace)
            info=L"磁盘空间不足，即将停止并保存。";
        if (mergeStatus>=0) {
            info=(mergeStatus>=75?L"正在校验视频  ":L"正在合并分段  ")+std::to_wstring(mergeStatus)+L"%";
        } else if (info.empty() && recording && cfg.segmentSeconds>0) {
            const auto saved=progress->savedSegments.load();
            if (saved>0) info=L"已保存 "+std::to_wstring(saved)+L" 段";
            else info=L"每 "+std::to_wstring(cfg.segmentSeconds/60)+L" 分钟保存一段";
            if (cfg.autoMerge) info+=L"   ·   停止后自动合并";
        } else if (info.empty() && recording) info=L"不自动分段";
        if (info.empty() && !recording && !testing && autoSilent && !byWindow)
            info=L"已关闭电脑声音，可选择全局或指定进程。";
        if (info.empty() && !cfg.autoBitrate)
            info=L"推荐码率 "+number(suggested(cfg.quality.fps).kbps)+L" Mbps";
        if (info.empty() && customQuality) info=L"1–240 帧/秒   ·   0.5–200 Mbps";
        if (info.empty() && !recording && !testing) info=L"MP4   ·   预计每分钟 "+std::to_wstring((cfg.quality.kbps+192)*60/8000)+L" MB";
        const bool warning=showError || (recording && !stopping && (progress->lowSpace || progress->overloaded));
        return {std::move(info),warning};
    }
    void paintFeedback(Surface& g,Box area,int mergeStatus) {
        paintedFeedback=feedbackText(mergeStatus);
        g.label(paintedFeedback.first,area,ui.fonts.detail,paintedFeedback.second?ui.theme.error:ui.theme.muted);
    }

    Resolution outputSize() const {
        // 录制中切换来源不会改变已打开的视频尺寸，跟随源也只在新建画布时取尺寸。
        if (recording && progress->width)
            return {progress->width.load(),progress->height.load()};
        if (!cfg.resolution.native()) return cfg.resolution;
        Resolution src=capture;
        if (recording && progress->inputWidth)
            src={progress->inputWidth.load(),progress->inputHeight.load()};
        if (!src.width || !limit.width) return {};
        try { return resolveOutput({},src,limit); }
        catch (const Failure&) { return {}; }
    }
    Quality suggested(int fps) const {
        auto size=outputSize();
        if (!size.width) size=defaultResolution(limit);
        return recommend(cfg.scene,size.width,size.height,fps);
    }
    void rateLabel() {
        ui.text(AutoRate,cfg.autoBitrate?L"自动":L"推荐");
        ui.select(AutoRate,cfg.autoBitrate);
    }
    void writeQuality() {
        adjusting=true;
        ui.text(OutputSize,resolutionLabel(cfg.resolution));
        ui.text(Fps,std::to_wstring(cfg.quality.fps));
        ui.text(Rate,number(cfg.quality.kbps));
        rateLabel();
        adjusting=false;
    }
    void refreshRate() {
        int fps{};
        if (!readNumber(ui.text(Fps),true,fps) || fps<1 || fps>240) return;
        if (!cfg.autoBitrate) return;
        auto value=suggested(fps);
        adjusting=true;
        ui.text(Rate,number(value.kbps));
        adjusting=false;
        cfg.quality=value;
    }

    void updateBounds(bool force=false) {
        auto screen=displayLimit(cfg.source);
        auto src=captureSize(cfg.source);
        if (!screen.width) return;
        if (!force && limit==screen && capture==src) return;
        limit=screen;
        capture=src;
        if (!recording) {
            auto preferred=preference.value_or(defaultResolution(limit));
            if (!preferred.native() && !fits(preferred,limit))
                preferred=defaultResolution(limit);
            cfg.resolution=preferred;
            ui.text(OutputSize,resolutionLabel(preferred));
            refreshRate();
            updateThumbnail(false);
        }
        invalidate(picture);
        invalidate(dimensions);
        invalidate(qualityInfo);
        invalidate(feedbackBox);
    }
    void chooseScene(Scene scene) {
        customQuality=scene==Scene::Custom;
        if (!customQuality) {
            cfg.scene=scene;
            cfg.autoBitrate=true;
            cfg.quality=suggested(0);
            writeQuality();
        }
    }
    bool readQuality() {
        Quality input;
        if (!readNumber(ui.text(Fps),true,input.fps) ||
            !readNumber(ui.text(Rate),false,input.kbps) || !input.valid()) {
            report(L"请输入 1–240 帧/秒和 0.5–200 Mbps。",true);
            return false;
        }
        if (cfg.autoBitrate) input=suggested(input.fps);
        cfg.quality=input;
        return true;
    }
    void changeOutput() {
        if (recording || selecting || stopping || testing) return;
        updateBounds();
        selecting=true;
        auto selectedSize=pickResolution(hwnd,ui[OutputSize],cfg.resolution,outputSize(),limit,recording);
        selecting=false;
        if (!selectedSize || stopping || closing) return;
        updateBounds();
        if (!selectedSize->native() && !fits(*selectedSize,limit)) {
            report(L"该尺寸超过显示器上限，请重新选择。",true);
            return;
        }
        if (*selectedSize==cfg.resolution) {
            preference=cfg.resolution;
            return;
        }
        cfg.resolution=*selectedSize;
        preference=cfg.resolution;
        ui.text(OutputSize,resolutionLabel(cfg.resolution));
        refreshRate();
        updateThumbnail(false);
        invalidate(picture);
        invalidate(qualityInfo);
        submit();
    }
    void editNumber(int id) {
        if (adjusting || stopping || recording || testing || closing) return;
        // 在组合框处理完选择/输入通知后再读数字，避免按上一项的帧率算码率。
        if (id==Rate) cfg.autoBitrate=false;
        if (id==AutoRate) cfg.autoBitrate=true;
        customQuality=true;
        ui.group(Daily,4,3);
        rateLabel();
        if (id!=Rate) refreshRate();
        if (readQuality()) report(L"");
    }

    // 保存选项不改变布局。只提交有变化的控件状态，避免重复发送窗口文本和重绘消息。
    void syncSaving(bool available) {
        const auto interval=cfg.segmentSeconds ? std::to_wstring(cfg.segmentSeconds/60)+L" 分钟" : L"关闭";
        ui.text(Interval,interval);
        const bool on=cfg.segmentSeconds && cfg.autoMerge;
        ui.select(AutoMerge,on);
        ui.enable(AutoMerge,available && cfg.segmentSeconds);
    }

    // 两个保存偏好独立记忆。暂时关闭分段不丢失之前的合并选择。
    void changeSaving(int id) {
        if (recording || testing || selecting || closing) return;
        const bool wasSegmented=cfg.segmentSeconds>0;
        if (id==Interval) {
            selecting=true;
            auto seconds=chooseInterval(hwnd,ui[Interval],cfg.segmentSeconds);
            selecting=false;
            if (!seconds || !IsWindow(hwnd)) return;
            cfg.segmentSeconds=*seconds;
        } else if (cfg.segmentSeconds>0) cfg.autoMerge=!cfg.autoMerge;
        else return;
        syncSaving(true);
        if (wasSegmented!=(cfg.segmentSeconds>0)) {
            const auto label=mergeLabel.rect();
            InvalidateRect(hwnd,&label,FALSE);
        }
        const bool saved=storeSaving(cfg);
        const auto message=!saved ? L"设置本次有效，无法记住选择。" :
            cfg.segmentSeconds && cfg.autoMerge ? L"合并校验通过后只保留完整视频。" : L"";
        report(message,!saved);
    }

    void sourceName() {
        auto value=selected()?cfg.source.label:L"选择窗口或屏幕";
        if (cfg.source.monitor) value=value.substr(0,value.find(L"    "));
        sourceMinimized=cfg.source.window && IsIconic(cfg.source.window);
        if (sourceMinimized) value=L"［已最小化］ "+value;
        ui.text(SourcePicker,value);
    }
    // 先把预览换成静态占位，再移除排除标志，避免把旧预览递归录入下一帧。
    bool updateExclusion(bool screen) {
        const bool hide=screen && hideRecorder;
        const bool wasVisible=screenVisible;
        if (recording && screen && !hide && !screenVisible) {
            screenVisible=true;
            preview.enabled=false;
            if (session) session->sync(changes,preview);
            if (!IsIconic(hwnd)) { redraw(picture); DwmFlush(); }
        }
        bool ok=true;
        if (progress && hide) progress->controlsVisibleFrom=INT64_MAX;
        if (windowsFeatures().excludeWindow()) {
            DWORD current{};
            const DWORD desired=hide?WDA_EXCLUDEFROMCAPTURE:WDA_NONE;
            // 切换收音设置也会收到会话确认，不重复改变已生效的窗口捕获属性。
            if (!GetWindowDisplayAffinity(hwnd,&current) || current!=desired)
                ok=SetWindowDisplayAffinity(hwnd,desired)!=FALSE;
        }
        if (screen && !ok) {
            DWORD actual{};
            screenVisible=!GetWindowDisplayAffinity(hwnd,&actual) || actual!=WDA_EXCLUDEFROMCAPTURE;
        } else screenVisible=screen && !hide;
        exclusionFailed=screen && screenVisible && (hide || !windowsFeatures().excludeWindow());
        if (progress) {
            if (screen && !screenVisible) progress->controlsVisibleFrom=INT64_MAX;
            else if (!recording || !screen) progress->controlsVisibleFrom=0;
            else if (progress->controlsVisibleFrom==INT64_MAX) {
                // 帧池可能还存着窗口被隐藏时的图像。等待桌面完成显示，标记指针恢复时间。
                DwmFlush();
                progress->controlsVisibleFrom=now100ns();
            }
        }
        preview.enabled=!screenVisible && !IsIconic(hwnd);
        if (session && recording) session->sync(changes,preview);
        if (screenVisible!=wasVisible || !ok) {
            std::scoped_lock lock(preview.lock);
            preview.pixels.clear();
            invalidate(picture);
        }
        return ok;
    }
    void toggleExclusion() {
        if (byWindow || stopping || selecting || !windowsFeatures().excludeWindow()) return;
        const bool old=hideRecorder;
        hideRecorder=recording?screenVisible:!old;
        if (recording && !updateExclusion(true)) {
            hideRecorder=old;
            ui.select(HideRecorder,!screenVisible);
            report(screenVisible?L"系统未能隐藏录屏窗口，请将它最小化。":L"未能显示录屏窗口，仍保持隐藏。",true);
            return;
        }
        ui.select(HideRecorder,hideRecorder);
        if (!storeHideRecorder(hideRecorder)) report(L"设置本次有效，无法记住选择。",true);
        else report(L"");
    }
    void selectPicture(bool directDisplay=false) {
        if (testing || stopping || closing || selecting || !IsWindowEnabled(ui[SourcePicker])) return;
        const bool live=recording;
        std::optional<Source> chosen;
        if (directDisplay) {
            auto displays=monitors();
            if (displays.size()==1) chosen=displays.front();
        }
        if (!chosen) {
            if (selecting) return;
            selecting=true;
            chosen=chooseSource(hwnd,cfg.source,recording && !byWindow && !screenVisible);
            selecting=false;
        }
        if (!chosen || !IsWindow(hwnd) || live!=recording || stopping || closing) return;
        if (chosen->monitor && recording) updateExclusion(true);
        // 从窗口切到全屏时保留原声音进程，切回窗口后恢复跟随。
        if (chosen->monitor && follow && cfg.source.window && !cfg.program.pid)
            cfg.program=windowProgram(cfg.source);
        cfg.source=*chosen;
        byWindow=!!cfg.source.window;
        // 首次直接选全屏时没有可跟随的进程，默认静音，不擅自扩大收音范围。
        if (!recording && !byWindow && follow && cfg.sound==Sound::Process && !cfg.program.pid) {
            cfg.sound=Sound::None;
            autoSilent=true;
        } else if (!recording && byWindow && autoSilent) {
            cfg.sound=Sound::Process;
            autoSilent=false;
        }
        sourceName();
        showProgram();
        updateBounds(true);
        submit();
    }

    void reloadMics() {
        devices=microphones();
        std::vector<wstring> labels;
        int chosen=-1;
        for (auto& dev:devices) {
            if (dev.id==cfg.microphoneId) chosen=int(labels.size());
            labels.push_back(dev.label);
        }
        if (chosen<0) {
            chosen=int(labels.size());
            devices.push_back({cfg.microphoneId,L"设备已断开，请重新选择"});
            labels.push_back(devices.back().label);
        }
        ui.list(MicPicker,labels,chosen);
    }
    void showProgram() {
        // 仅在用户主动展开声音列表时枚举后台进程。普通跟随只访问窗口拥有者。
        if (byWindow && follow) {
            cfg.followWindow=true;
            cfg.program=windowProgram(cfg.source);
        } else cfg.followWindow=false;
        wstring label;
        if (cfg.followWindow) label=cfg.program.pid?L"跟随窗口  ·  "+cfg.program.label:L"跟随录制窗口";
        else label=cfg.program.pid ? cfg.program.label:L"请选择声音进程";
        ui.list(ProgramPicker,{label},0);
    }
    void expandPrograms() {
        processes=programs();
        if (session) {
            auto worker=session->processId();
            std::erase_if(processes,[worker](const auto& p){return worker==p.pid;});
        }
        std::vector<wstring> labels;
        int chosen=0;
        auto p=windowProgram(cfg.source);
        if (byWindow) labels.push_back(p.pid?L"跟随窗口  ·  "+p.label:L"跟随录制窗口");
        else labels.push_back(L"请选择声音进程");
        for (auto& item:processes) {
            if (!cfg.followWindow && item.pid==cfg.program.pid && item.birth==cfg.program.birth)
                chosen=int(labels.size());
            labels.push_back(item.label);
        }
        ui.list(ProgramPicker,labels,chosen);
    }
    void sync() {
        ui.group(Window,2,byWindow?0:1);
        ui.group(Daily,4,int(customQuality?Scene::Custom:cfg.scene));
        ui.group(Off,3,int(cfg.sound));
        ui.select(Mic,cfg.microphone);
        ui.select(Toggle,recording);
        ui.text(Toggle,recording?(stopping?L"正在保存":L"停止录制"):L"开始录制");
        ui.text(Test,testing?L"停止试音":L"试音");
        bool available=!stopping && !testing && !closing;
        if (recording) {
            std::scoped_lock guard(changes.lock);
            available=available && progress->active && !changes.busy;
        }
        for (int id : {Window,Display,SourcePicker,Off,All,ProgramPicker,Mic})
            ui.enable(id,available);
        ui.enable(Process,available && windowsFeatures().tryProcessAudio());
        // 画质与保存策略在开始后锁定。窗口与收音来源可以在同一条时间线上继续切换。
        for (int id : {Daily,Lesson,Game,Custom,Fps,Rate,OutputSize,AutoRate,Interval})
            ui.enable(id,available && !recording);
        syncSaving(available && !recording);
        ui.enable(Toggle,!stopping && !testing && !closing);
        ui.enable(Test,!closing && !recording && !trialStopping && (testing || cfg.microphone || cfg.sound!=Sound::None));
        ui.enable(MicPicker,available && cfg.microphone);
        ui.enable(Folder,!recording && !testing);
        ui.enable(HideRecorder,available && !byWindow && windowsFeatures().excludeWindow());
        ui.select(HideRecorder,recording && !byWindow?!screenVisible:hideRecorder);
        ui.show(HideRecorder,!byWindow);
        // 状态变化只影响对应区域。仅窗口尺寸、DPI、主题变化才重新布局整个窗口。
        if (showingEmpty!=(!selected() && !recording)) placeSource();
        if (showingFull!=!byWindow) {
            showingFull=!byWindow;
            invalidate(captureHeader);
            invalidate(picture);
        }
        if (showingPrograms!=(cfg.sound==Sound::Process)) placePrograms();
        if (shownSound!=cfg.sound) { shownSound=cfg.sound; invalidate(soundMeter); }
        if (showingMic!=cfg.microphone) { showingMic=cfg.microphone; invalidate(micMeter); }
        if (showingTest!=testing) {
            placeTest();
            invalidate(soundMeter); invalidate(micMeter);
        }
        if (showingRecording!=recording) {
            showingRecording=recording;
            invalidate(picture); invalidate(qualityInfo); invalidate(dimensions);
            invalidate(intervalLabel); invalidate(mergeLabel);
            invalidate(soundMeter); invalidate(micMeter);
        }
        const std::array state{recording,testing,stopping,trialStopping,recording && progress->active};
        if (footerState!=state) {
            footerState=state;
            invalidate(footer);
        }
    }
    void refreshAfterSwitch(const Options& actual,bool restore) {
        cfg=actual;
        byWindow=cfg.source.window!=nullptr;
        if (byWindow) follow=cfg.followWindow;
        updateExclusion(!byWindow);
        sourceName();
        if (restore) reloadMics();
        showProgram();
        writeQuality();
        sync();
    }
    void submit() {
        report(L"");
        if (!recording) {
            sync();
            return;
        }
        if (!selected()) {
            report(L"选好新画面后切换，当前录制继续。");
            sync(); return;
        }
        if (cfg.sound==Sound::Process && !cfg.followWindow && !cfg.program.pid) {
            report(L"请选择声音进程，当前录制继续。");
            sync(); return;
        }
        if (changes.submit(cfg)) {
            session->sync(changes,preview);
            report(L"正在切换设置…");
            sync();
        }
    }
    void chooseDirectory() {
        Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dialog)))) {
            report(L"无法打开目录选择器。",true); return;
        }
        FILEOPENDIALOGOPTIONS opts{};
        dialog->GetOptions(&opts);
        dialog->SetOptions(opts|FOS_PICKFOLDERS|FOS_FORCEFILESYSTEM|FOS_PATHMUSTEXIST|FOS_DONTADDTORECENT);
        dialog->SetTitle(L"选择录屏保存目录");
        dialog->SetOkButtonLabel(L"选择目录");
        Microsoft::WRL::ComPtr<IShellItem> selectedFolder;
        if (SUCCEEDED(SHCreateItemFromParsingName(cfg.directory.c_str(),nullptr,IID_PPV_ARGS(&selectedFolder))))
            dialog->SetFolder(selectedFolder.Get());
        selecting=true;
        auto selectedResult=dialog->Show(hwnd);
        selecting=false;
        if (selectedResult!=S_OK || closing || !IsWindow(hwnd)) return;
        selectedFolder.Reset();
        PWSTR path{};
        if (FAILED(dialog->GetResult(&selectedFolder)) ||
            FAILED(selectedFolder->GetDisplayName(SIGDN_FILESYSPATH,&path))) return;
        cfg.directory=path;
        auto area=folderPath.rect();
        InvalidateRect(hwnd,&area,FALSE);
        auto rc=RegSetKeyValueW(HKEY_CURRENT_USER,preferenceKey,L"Directory",REG_SZ,path,
                               DWORD((wcslen(path)+1)*sizeof(wchar_t)));
        CoTaskMemFree(path);
        if (rc==ERROR_SUCCESS) report(L"");
        else report(L"本次保存位置已更改，无法记住选择。",true);
    }
    void openDirectory() {
        std::error_code error;
        fs::create_directories(cfg.directory,error);
        if (error || INT_PTR(ShellExecuteW(hwnd,L"open",cfg.directory.c_str(),nullptr,nullptr,
                SW_SHOWNORMAL))<=32) report(L"无法打开目录，请更改保存位置。",true);
    }
    bool ready(bool trial) {
        if (!trial) {
            if (!selected()) { report(L"请选择要录制的画面。",true); SetFocus(ui[SourcePicker]); return false; }
            updateBounds(true);
            if (!readQuality()) return false;
        }
        if (cfg.sound==Sound::Process) {
            if (cfg.followWindow) cfg.program=windowProgram(cfg.source);
            if (!sameProgram(cfg.program)) {
                report(cfg.followWindow?L"请选择录制窗口，或手动指定声音进程。":L"请选择可用的声音进程。",true);
                SetFocus(ui[ProgramPicker]); return false;
            }
        }
        return true;
    }
    // 试音和录制共用任务生命周期。线程启动失败时也要解除控件锁定并恢复窗口状态。
    void launch(bool trialMode) {
        taskDone=false;
        paintedEndpoint=paintedLow=paintedMinimized=paintedOverload=paintedClickWarning=false;
        SetTimer(hwnd,timerId,50,nullptr);
        try {
            task=std::thread([this,options=cfg,trialMode]() mutable {
                if (!trialMode) result=session->run();
                else {
                    result={};
                    try {
                        Audio audio(options,*trialProgress);
                        audio.waitReady();
                        if (progress->stop) throw Failure{L"已取消试音。",S_OK};
                        progress->endpointAudio=audio.endpointOnly();
                        const auto origin=now100ns();
                        audio.start(origin);
                        // 试音只读电平，不创建音视频文件，30 秒后自动结束。
                        while (!progress->stop && now100ns()-origin<300000000) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(50));
                            if (progress->stop) break;
                            AudioBlock block;
                            audio.block((now100ns()-origin)*sampleRate/10000000,block);
                        }
                        audio.finish();
                    } catch (const Failure& error) {
                        if (!progress->stop) result.message=error.message;
                    } catch (...) { result.message=L"无法试音，请检查声音设置。"; }
                }
                taskDone=true;
                PostMessageW(hwnd,trialMode?tested:finished,0,0);
            });
        } catch (...) {
            recording=testing=false;
            progress=nullptr;
            session.reset();
            trialProgress.reset();
            updateExclusion(false);
            SetTimer(hwnd,timerId,500,nullptr);
            sync();
            report(L"无法创建工作线程，请检查系统资源。",true);
        }
    }

    void start() {
        if (testing || stopping || closing || (selecting && !recording)) return;
        if (recording) {
            stopping=true;
            progress->stop=true;
            report(L"正在保存视频…");
            sync();
            return;
        }
        if (!ready(false)) return;
        session=std::make_unique<Session>(hwnd,cfg);
        progress=&session->status();
        dropThumbnail();
        updateExclusion(!byWindow);
        recording=true; duration=0;
        changes.pending.reset(); changes.busy=false; changes.version=seen=0;
        session->sync(changes,preview);
        report(L"");
        paintedPreview=preview.version;
        sync();
        launch(false);
    }
    void trial() {
        if (recording || trialStopping) return;
        if (testing) {
            trialStopping=true;
            progress->stop=true;
            sync();
            return;
        }
        if (!ready(true)) return;
        trialProgress=std::make_unique<Progress>();
        progress=trialProgress.get();
        testing=true;
        report(L""); sync();
        launch(true);
    }
    void complete(bool trialDone) {
        if (!taskDone || trialDone!=testing || !task.joinable()) return;
        task.join();
        taskDone=false;
        if (!trialDone) {
            session->sync(changes,preview);
            updateExclusion(false);
            if (changes.version) {
                cfg=changes.current;
                byWindow=cfg.source.window!=nullptr;
                if (byWindow) follow=cfg.followWindow;
            }
            if (result.ok) {
                if (!result.message.empty()) report(result.message,!result.merged);
                else if (result.merged)
                    report(L"已合并 "+std::to_wstring(progress->savedSegments.load())+L" 段  ·  "+result.file.filename().wstring());
                else if (progress->savedSegments>1)
                    report(L"已保存 "+std::to_wstring(progress->savedSegments.load())+L" 段  ·  "+result.file.parent_path().filename().wstring());
                else report(L"已保存  "+result.file.filename().wstring());
            } else report(result.message,true);
            recording=false;
            duration=progress->elapsedMs;
            if (byWindow && !IsWindow(cfg.source.window)) cfg.source={};
            sourceName();
            showProgram();
            updateBounds(true);
            if (cfg.autoBitrate) cfg.quality=suggested(cfg.quality.fps);
            writeQuality();
            preview.pixels.clear();
            preview.width=preview.height=0;
        } else report(result.message,!result.message.empty());
        recording=testing=stopping=trialStopping=false;
        pcPeak=micPeak=0;
        progress=nullptr;
        session.reset();
        trialProgress.reset();
        SetTimer(hwnd,timerId,500,nullptr);
        if (closing) { DestroyWindow(hwnd); return; }
        if (!trialDone) updateThumbnail(true);
        sync();
    }

    void redraw(Box box) {
        auto r=box.rect();
        RedrawWindow(hwnd,&r,nullptr,RDW_INVALIDATE|RDW_UPDATENOW|RDW_NOCHILDREN);
    }
    void tick() {
        const auto now=GetTickCount64();
        if (now>=nextSizeCheck && !selecting && !closing && !recording && selected()) {
            nextSizeCheck=now+500;
            DWORD pid{};
            if (byWindow && (!GetWindowThreadProcessId(cfg.source.window,&pid) || pid!=cfg.source.pid)) {
                dropThumbnail();
                cfg.source={};
                sourceName();showProgram();sync();
                report(L"窗口已关闭，请重新选择。",true);
            } else if (!byWindow && !displayLimit(cfg.source).width) {
                cfg.source={};
                byWindow=true;
                sourceName();showProgram();sync();
                report(L"显示器已断开，请重新选择。",true);
            } else {
                if (byWindow && sourceMinimized!=bool(IsIconic(cfg.source.window))) {
                    sourceName();
                    updateThumbnail(true);
                    invalidate(picture);
                }
                updateBounds();
            }
        }
        if (!progress) return;
        if (taskDone) { complete(testing); return; }
        bool footerChanged=false,clockChanged=false;
        if (recording) {
            session->sync(changes,preview);
            const auto elapsed=progress->elapsedMs.load();
            clockChanged=duration/1000!=elapsed/1000;
            duration=elapsed;
            std::optional<Options> actual;
            wstring message;
            {
                std::scoped_lock guard(changes.lock);
                if (seen!=changes.version) {
                    actual=changes.current;
                    message=changes.error;
                    seen=changes.version;
                }
            }
            if (actual && !stopping) {
                refreshAfterSwitch(*actual,!message.empty());
                if (seen>1 || !showError) report(message,!message.empty());
            }
        }
        // 最小化时仍处理控制消息和切换结果，但暂停预览及绘制。
        if (IsIconic(hwnd)) return;
        auto changed=[](auto& previous,auto current) {
            return std::exchange(previous,current)!=current;
        };
        footerChanged|=changed(paintedMerge,progress->mergePercent.load());
        footerChanged|=changed(paintedSegment,progress->segment.load());
        footerChanged|=changed(paintedSaved,progress->savedSegments.load());
        footerChanged|=changed(paintedLow,progress->lowSpace.load());
        footerChanged|=changed(paintedOverload,progress->overloaded.load());
        footerChanged|=changed(paintedClickWarning,progress->clickWarning.load());
        if (changed(paintedMinimized,progress->minimized.load())) {
            footerChanged=true;
            sourceName();
        }
        footerChanged|=changed(paintedEndpoint,progress->endpointAudio.load());
        if (footerChanged) redraw(footer);
        else if (clockChanged) redraw(timerText);
        if (recording && !stopping) {
            if (changed(paintedInput,inputSize())) redraw(dimensions);
            if (changed(paintedPreview,preview.version.load())) redraw(picture);
        }
        auto updateMeter=[&](double& peak,std::atomic<int>& level,Box box,bool enabled) {
            double current=std::max(double(level.exchange(0)),peak*.73);
            if (!enabled || current<32.768) current=0;
            // 保留完整的平滑值，只有亮格数量或显示的整数分贝变化时才绘制。
            const auto previous=std::exchange(peak,current);
            if (enabled && previous!=current && reading(box,previous)!=reading(box,current)) redraw(box);
        };
        updateMeter(pcPeak,progress->pcLevel,soundMeter,cfg.sound!=Sound::None);
        updateMeter(micPeak,progress->micLevel,micMeter,cfg.microphone);
    }
    void paintChange(HDC dc,const RECT& area) {
        for (auto b:{&feedbackBox,&timerText,&footer,&picture,&dimensions,&soundMeter,&micMeter}) {
            auto rect=b->rect();
            if (b->w<=0 || b->h<=0 || !EqualRect(&rect,&area)) continue;
            Surface g(dc,*b);
            g.fill(*b,ui.theme.panel);
            if (b==&footer) paintFooter(g);
            else if (b==&timerText) g.label(clockText(duration),*b,ui.fonts.clock,ui.theme.ink);
            else if (b==&feedbackBox) paintFeedback(g,*b,recording?progress->mergePercent.load():-1);
            else if (b==&picture) paintPreview(g);
            else if (b==&dimensions) paintDimensions(g);
            else if (b==&micMeter) drawMeter(g,*b,micPeak,cfg.microphone);
            else drawMeter(g,*b,pcPeak,cfg.sound!=Sound::None);
            return;
        }
        paint(dc,&area);
    }

    void command(int id,int event) {
        if ((id==Fps || id==Rate || id==ProgramPicker || id==MicPicker) && ui.contains(id) &&
            (event==CBN_CLOSEUP || event==CBN_SELCHANGE || event==CBN_SETFOCUS || event==CBN_KILLFOCUS))
            ui.refreshCombo(id);
        if (adjusting || closing || !ui.contains(id) || !IsWindowEnabled(ui[id])) return;
        if (recording && ((id>=Daily && id<=Rate) || id==OutputSize || id==AutoRate ||
                          id==Folder || id==Interval || id==AutoMerge)) return;
        if (id==Fps || id==Rate) {
            if (event==CBN_SELENDOK || event==CBN_EDITCHANGE)
                PostMessageW(hwnd,numericCommit,WPARAM(id),0);
            return;
        }
        if (id==MicPicker || id==ProgramPicker) {
            if (event==CBN_DROPDOWN) {
                adjusting=true;
                if (id==ProgramPicker) expandPrograms();
                if (id==MicPicker) reloadMics();
                adjusting=false;
            } else if (event==CBN_SELENDOK) {
                // 下拉列表先关闭，再更新数据，避免列表项重建期间触发递归通知。
                PostMessageW(hwnd,applyDevice,WPARAM(id),0);
            } else if (event==CBN_SELENDCANCEL && id==ProgramPicker) {
                PostMessageW(hwnd,cancelProgram,0,0);
            }
            return;
        }
        if (event!=BN_CLICKED) return;
        switch (id) {
        case Window: case SourcePicker: selectPicture(); break;
        case Display: selectPicture(byWindow); break;
        case HideRecorder: toggleExclusion(); break;
        case Daily: case Lesson: case Game: case Custom:
            chooseScene(Scene(id-Daily));
            if (id==Custom) { sync(); SetFocus(ui[Fps]); report(L"1–240 帧/秒   ·   0.5–200 Mbps"); }
            else submit();
            break;
        case OutputSize: changeOutput(); break;
        case AutoRate:
            if (!cfg.autoBitrate) editNumber(AutoRate);
            else report(L"码率会随输出分辨率和帧率自动调整。");
            break;
        case Interval: case AutoMerge: changeSaving(id); break;
        case Off: case All: case Process:
            autoSilent=false;
            cfg.sound=Sound(id-Off);
            showProgram();
            submit();
            if (cfg.sound==Sound::Process && !cfg.followWindow && !cfg.program.pid)
                SendMessageW(ui[ProgramPicker],CB_SHOWDROPDOWN,TRUE,0);
            break;
        case Mic: cfg.microphone=!cfg.microphone; submit(); break;
        case Toggle: start(); break;
        case Folder: chooseDirectory(); break;
        case Open: openDirectory(); break;
        case Test: trial(); break;
        }
    }
    void picked(int id) {
        if (closing || stopping || testing || (id!=MicPicker && id!=ProgramPicker) ||
            !IsWindowEnabled(ui[id]) || !IsWindowVisible(ui[id])) return;
        if (id==MicPicker) {
            int which=ui.index(MicPicker);
            if (which<0 || which>=int(devices.size())) return;
            cfg.microphoneId=devices[which].id;
        } else if (id==ProgramPicker) {
            int which=ui.index(ProgramPicker);
            if (which<0 || which>int(processes.size())) return;
            if (!which && !byWindow && recording) {
                PostMessageW(hwnd,cancelProgram,0,0); return;
            }
            follow=which==0 && byWindow;
            cfg.program=which?processes[which-1]:Program{};
            showProgram();
        }
        submit();
    }
    LRESULT handle(UINT msg,WPARAM wp,LPARAM lp) {
        switch (msg) {
        case WM_CREATE: create(); return 0;
        case WM_SIZE: {
            const bool restored=std::exchange(minimized,wp==SIZE_MINIMIZED) && wp!=SIZE_MINIMIZED;
            preview.enabled=wp!=SIZE_MINIMIZED && !screenVisible;
            if (!minimized && !scaling && ui.root) {
                if (canvas.w!=LOWORD(lp) || canvas.h!=HIWORD(lp)) layout();
                else if (restored && progress) {
                    invalidate(picture); invalidate(footer); invalidate(dimensions);
                    invalidate(micMeter); invalidate(soundMeter);
                }
            }
            return 0;
        }
        case WM_DPICHANGED: {
            // SetWindowPos 会同步触发 WM_SIZE，等最终尺寸确定后只做一次缩放和布局。
            auto r=reinterpret_cast<RECT*>(lp);
            scaling=true;
            SetWindowPos(hwnd,nullptr,r->left,r->top,r->right-r->left,r->bottom-r->top,SWP_NOZORDER|SWP_NOACTIVATE);
            scaling=false;
            layout(); return 0;
        }
        case WM_DISPLAYCHANGE:
            nextSizeCheck=0;
            if (ui.root && !recording) updateBounds(true);
            return 0;
        case WM_SETTINGCHANGE: case WM_THEMECHANGED: case WM_SYSCOLORCHANGE:
            if (ui.root && ui.appearance(ui.fonts.dpi,msg!=WM_SETTINGCHANGE)) layout();
            return 0;
        case WM_GETMINMAXINFO: {
            auto info=reinterpret_cast<MINMAXINFO*>(lp);
            int dpi=GetDpiForWindow(hwnd);
            RECT r{0,0,MulDiv(760,dpi,96),MulDiv(482,dpi,96)};
            AdjustWindowRectExForDpi(&r,WS_OVERLAPPEDWINDOW,FALSE,0,dpi);
            info->ptMinTrackSize={r.right-r.left,r.bottom-r.top};
            MONITORINFO monitor{sizeof monitor};
            if (GetMonitorInfoW(MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST),&monitor)) {
                const auto& work=monitor.rcWork;
                info->ptMinTrackSize.x=std::min(info->ptMinTrackSize.x,work.right-work.left);
                info->ptMinTrackSize.y=std::min(info->ptMinTrackSize.y,work.bottom-work.top);
            }
            return 0;
        }
        case WM_COMMAND: command(LOWORD(wp),HIWORD(wp)); return 0;
        case WM_NOTIFY: {
            auto header=reinterpret_cast<NMHDR*>(lp);
            if (header && header->hwndFrom==tips && header->code==TTN_GETDISPINFOW) {
                provideTip(*reinterpret_cast<NMTTDISPINFOW*>(lp));
                return 0;
            }
            break;
        }
        case confirmSession: return recording && session && session->accepts(wp,lp);
        case WM_HOTKEY: if (wp==1) start(); return 0;
        case WM_TIMER: if (wp==timerId) tick(); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{}; HDC dc=BeginPaint(hwnd,&ps);
            paintChange(dc,ps.rcPaint);
            EndPaint(hwnd,&ps); return 0;
        }
        case WM_PRINTCLIENT: paint(reinterpret_cast<HDC>(wp)); return 0;
        case WM_MEASUREITEM: {
            auto draw=reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
            draw->itemHeight=px(32); return TRUE;
        }
        case WM_DRAWITEM: if (ui.drawItem(*reinterpret_cast<DRAWITEMSTRUCT*>(lp))) return TRUE; break;
        case WM_CTLCOLORLISTBOX: case WM_CTLCOLOREDIT: case WM_CTLCOLORSTATIC:
            return LRESULT(ui.colors(reinterpret_cast<HDC>(wp),IsWindowEnabled(reinterpret_cast<HWND>(lp))!=FALSE));
        case WM_LBUTTONDOWN: {
            POINT pt{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
            auto bounds=picture.rect();
            if (!recording && !testing && PtInRect(&bounds,pt)) {
                pressedCanvas=true;
                SetCapture(hwnd);
            }
            return 0;
        }
        case WM_CAPTURECHANGED: pressedCanvas=false; return 0;
        case WM_LBUTTONUP: {
            if (!std::exchange(pressedCanvas,false)) return 0;
            if (GetCapture()==hwnd) ReleaseCapture();
            POINT pt{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
            auto bounds=picture.rect();
            if (!recording && !testing && PtInRect(&bounds,pt)) selectPicture();
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(lp)==HTCLIENT && !recording && !testing) {
                POINT pt{};GetCursorPos(&pt); ScreenToClient(hwnd,&pt);
                RECT b=picture.rect();
                if (PtInRect(&b,pt)) { SetCursor(LoadCursorW(nullptr,IDC_HAND)); return TRUE; }
            }
            break;
        case numericCommit:
            if (wp==Fps || wp==Rate) editNumber(int(wp));
            return 0;
        case applyDevice: picked(int(wp)); return 0;
        case cancelProgram:
            if (recording && !stopping && !cfg.followWindow && !cfg.program.pid) {
                Options current;
                { std::scoped_lock guard(changes.lock); current=changes.current; }
                refreshAfterSwitch(current,true);
                report(L"已保留原声音设置。");
            } else showProgram();
            return 0;
        case finished: case tested: complete(msg==tested); return 0;
        case WM_CLOSE:
            if (recording || testing) {
                closing=true; stopping=true; progress->stop=true;
                report(L"正在结束…"); sync();
            } else DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd,timerId);
            if (hotkey) UnregisterHotKey(hwnd,1);
            dropThumbnail();
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd,msg,wp,lp);
    }
    static LRESULT CALLBACK dispatch(HWND wnd,UINT msg,WPARAM wp,LPARAM lp) {
        auto app=reinterpret_cast<App*>(GetWindowLongPtrW(wnd,GWLP_USERDATA));
        if (msg==WM_NCCREATE) {
            app=static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(wnd,GWLP_USERDATA,LONG_PTR(app));
            app->hwnd=wnd;
        }
        if (!app) return DefWindowProcW(wnd,msg,wp,lp);
        try { return app->handle(msg,wp,lp); }
        catch (const Failure& failure) {
            if (msg==WM_CREATE) return -1;
            app->report(failure.message,true);
            return 0;
        } catch (...) {
            if (msg==WM_CREATE) return -1;
            app->report(L"操作失败，请检查当前设置。",true);
            return 0;
        }
    }
public:
    ~App() {
        if (task.joinable()) {progress->stop=true; task.join();}
    }
    int run(HINSTANCE instance,int show) {
        WNDCLASSEXW cls{sizeof cls};
        cls.hInstance=instance;
        cls.hIcon=LoadIconW(instance,MAKEINTRESOURCEW(1));
        cls.hIconSm=static_cast<HICON>(LoadImageW(instance,MAKEINTRESOURCEW(1),IMAGE_ICON,16,16,0));
        cls.hCursor=LoadCursorW(nullptr,IDC_ARROW);
        cls.lpszClassName=L"LightRecorderWindow";
        cls.lpfnWndProc=dispatch;
        RegisterClassExW(&cls);
        int dpi=GetDpiForSystem();
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA,0,&work,0);
        RECT bounds{0,0,MulDiv(1000,dpi,96),MulDiv(696,dpi,96)};
        AdjustWindowRectExForDpi(&bounds,WS_OVERLAPPEDWINDOW,FALSE,0,dpi);
        int w=std::min(bounds.right-bounds.left,work.right-work.left);
        int h=std::min(bounds.bottom-bounds.top,work.bottom-work.top);
        auto created=CreateWindowExW(0,cls.lpszClassName,L"轻录屏",WS_OVERLAPPEDWINDOW|WS_CLIPCHILDREN,
            work.left+(work.right-work.left-w)/2,work.top+(work.bottom-work.top-h)/2,
            w,h,nullptr,nullptr,instance,this);
        if (!created) throw Failure{L"窗口创建失败。",E_FAIL};
        ShowWindow(hwnd,show); UpdateWindow(hwnd);
        MSG msg{};
        while (GetMessageW(&msg,nullptr,0,0)>0) {
            if (msg.message==WM_KEYDOWN && msg.wParam==VK_RETURN && (msg.lParam&(1LL<<30))) continue;
            if (msg.message==WM_KEYDOWN && ui.keyDown(msg.hwnd,msg.wParam)) continue;
            if (msg.message==WM_KEYDOWN && msg.wParam==VK_RETURN) {
                auto focus=GetFocus();
                if ((IsChild(ui[Fps],focus) || IsChild(ui[Rate],focus)) &&
                    !SendMessageW(ui[Fps],CB_GETDROPPEDSTATE,0,0) &&
                    !SendMessageW(ui[Rate],CB_GETDROPPEDSTATE,0,0)) {
                    if (!recording && readQuality()) { writeQuality(); report(L""); }
                    continue;
                }
            }
            if (!IsDialogMessageW(hwnd,&msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        }
        return int(msg.wParam);
    }
};
}

_Use_decl_annotations_ int WINAPI wWinMain(HINSTANCE instance,HINSTANCE,PWSTR arguments,int show) {
    // 先检查系统，再进入录制子进程或初始化 WinRT 和高分屏界面。
    const auto system=rec::windowsFeatures();
    if (!system.windows10OrLater()) {
        MessageBoxW(nullptr,L"该软件最低的运行环境是Win10以上系统，此电脑运行的操作系统不被支持",L"轻录屏",MB_OK|MB_ICONERROR);
        return 1;
    }
    if (!system.capture()) {
        MessageBoxW(nullptr,L"请使用 Windows 10 1903 或更新版本以录制窗口和屏幕。",L"轻录屏",MB_OK|MB_ICONERROR);
        return 1;
    }
    if (auto result=rec::runSessionWorker(arguments)) return *result;
    INITCOMMONCONTROLSEX init{sizeof init,ICC_STANDARD_CLASSES|ICC_WIN95_CLASSES};
    InitCommonControlsEx(&init);
    Gdiplus::GdiplusStartupInput settings;
    ULONG_PTR token{};
    if (Gdiplus::GdiplusStartup(&token,&settings,nullptr)!=Gdiplus::Ok) {
        MessageBoxW(nullptr,L"无法初始化图形组件。",L"轻录屏",MB_OK|MB_ICONERROR);
        return 1;
    }
    int result=1;
    try {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        { ui::App app; result=app.run(instance,show); }
        winrt::uninit_apartment();
    } catch (...) {
        MessageBoxW(nullptr,L"无法启动轻录屏，请检查系统组件。",L"轻录屏",MB_OK|MB_ICONERROR);
    }
    Gdiplus::GdiplusShutdown(token);
    return result;
}
