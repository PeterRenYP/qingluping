#include "app_ids.h"
#include <windows.h>
#include <uxtheme.h>
#include <iostream>
#include <stdexcept>

namespace {
using namespace ui;
bool passed{};

void require(bool ok,const char* why) {
    if (!ok) throw std::runtime_error(why);
}

// 同线程同步检查更新区域。若先截图或调用 PrintWindow，会把瞬间被系统覆盖的样式重新画好。
void verify(HWND root) {
    auto child=[&](Id id) {
        auto handle=GetDlgItem(root,id);
        require(handle!=nullptr,"missing control");
        return handle;
    };
    auto flush=[&] { RedrawWindow(root,nullptr,nullptr,RDW_UPDATENOW|RDW_ALLCHILDREN); };
    auto dirty=[&](Id id) { return GetUpdateRect(child(id),nullptr,FALSE)!=FALSE; };
    auto click=[&](Id id) { SendMessageW(child(id),BM_CLICK,0,0); };
    auto checked=[&](Id id) { return SendMessageW(child(id),BM_GETCHECK,0,0)==BST_CHECKED; };
    auto previewDirty=[&] {
        RECT r{};
        GetWindowRect(child(SourcePicker),&r);
        MapWindowPoints(nullptr,root,reinterpret_cast<POINT*>(&r),2);
        auto area=CreateRectRgn(0,0,0,0);
        if (!area) throw std::runtime_error("create region");
        auto type=GetUpdateRgn(root,area,FALSE);
        auto hit=PtInRegion(area,(r.left+r.right)/2,r.top-4);
        DeleteObject(area);
        require(type!=ERROR,"read update region");
        return hit!=FALSE;
    };
    for (auto id:{Window,Display,SourcePicker,Daily,Lesson,Game,Custom,OutputSize,AutoRate,Off,All,
                  Process,Mic,Test,Folder,Open,Toggle,Interval,AutoMerge,HideRecorder}) {
        auto button=child(id);
        SetWindowTheme(button,L"",L"");
        SendMessageW(button,BM_SETSTYLE,BS_DEFPUSHBUTTON,TRUE);
        require((GetWindowLongPtrW(button,GWL_STYLE)&BS_TYPEMASK)==BS_OWNERDRAW,"native button style");
    }
    require(!checked(Mic) && !IsWindowEnabled(child(MicPicker)),"microphone defaults");
    SetFocus(child(Mic));
    flush();
    click(Mic);
    require(checked(Mic) && IsWindowEnabled(child(MicPicker)),"microphone state");
    require(!dirty(Daily) && !dirty(SourcePicker) && !dirty(OutputSize) && !dirty(Toggle) &&
            !previewDirty(),"microphone repainted unrelated regions");
    flush();
    SendMessageW(root,WM_CHANGEUISTATE,MAKEWPARAM(UIS_SET,UISF_HIDEFOCUS),0);
    SendMessageW(root,WM_CHANGEUISTATE,MAKEWPARAM(UIS_CLEAR,UISF_HIDEFOCUS),0);
    require(!(SendMessageW(child(Mic),WM_QUERYUISTATE,0,0)&UISF_HIDEFOCUS),"keyboard focus not restored");
    require(!dirty(Folder) && !dirty(Off) && !dirty(Daily) && !dirty(SourcePicker),"broadcast repainted all");
    flush();
    SendMessageW(root,WM_SETTINGCHANGE,0,LPARAM(L"Environment"));
    require(!dirty(Daily) && !dirty(Mic) && !dirty(Rate) && !previewDirty(),"unrelated setting repainted UI");
    RECT client{};
    GetClientRect(root,&client);
    SendMessageW(root,WM_SIZE,SIZE_RESTORED,MAKELPARAM(client.right,client.bottom));
    require(!dirty(Daily) && !dirty(SourcePicker) && !previewDirty(),"unchanged size repainted UI");
    SetFocus(child(Lesson));
    flush();
    click(Lesson);
    require(checked(Lesson) && !checked(Daily),"quality selection");
    require(!dirty(Game) && !dirty(Custom) && !dirty(MicPicker) && !dirty(Interval) &&
            !previewDirty(),"quality repainted unrelated regions");
    click(Mic);
    for (int n=0;n<6;++n) {
        SendMessageW(root,WM_THEMECHANGED,0,0);
        for (auto id:{Test,Mic,Fps,Rate,SourcePicker,Folder,Toggle}) {
            EnableWindow(child(id),FALSE);
            EnableWindow(child(id),TRUE);
        }
        flush();
    }
    require(!checked(Mic) && checked(Lesson) && !IsWindowEnabled(child(MicPicker)),"state lost on repaint");
}

// 在真实主窗口的消息循环中运行，不切系统主题、不写用户偏好、不启动录音。
void CALLBACK runChecks(HWND,UINT,UINT_PTR timer,DWORD) {
    HWND root{};
    EnumThreadWindows(GetCurrentThreadId(),[](HWND h,LPARAM arg)->BOOL {
        wchar_t name[64]{};
        if (!GetClassNameW(h,name,64) || wcscmp(name,L"LightRecorderWindow")) return TRUE;
        *reinterpret_cast<HWND*>(arg)=h;
        return FALSE;
    },LPARAM(&root));
    if (!root || !IsWindowVisible(root)) return;
    KillTimer(nullptr,timer);
    try {
        verify(root);
        passed=true;
    } catch (const std::exception& e) {
        std::cerr<<e.what()<<std::endl;
    }
    PostMessageW(root,WM_CLOSE,0,0);
}
}

int wmain() {
    if (!SetTimer(nullptr,0,350,runChecks)) return 1;
    wchar_t args[]=L"";
    auto result=wWinMain(GetModuleHandleW(nullptr),nullptr,args,SW_SHOWNORMAL);
    return result==0 && passed?0:1;
}
