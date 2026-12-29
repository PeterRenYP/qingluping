#include "saving.h"
#include "numbers.h"
#include <array>

namespace ui {
using namespace rec;
namespace {
DWORD readPreference(const wchar_t* name,DWORD fallback) {
    DWORD value{},size=sizeof value;
    return RegGetValueW(HKEY_CURRENT_USER,preferenceKey,name,RRF_RT_REG_DWORD,
        nullptr,&value,&size)==ERROR_SUCCESS ? value : fallback;
}

INT_PTR CALLBACK intervalDialog(HWND h,UINT message,WPARAM wp,LPARAM lp) {
    if (message==WM_INITDIALOG) {
        SendDlgItemMessageW(h,IDC_MINUTES,EM_SETLIMITTEXT,3,0);
        SetDlgItemInt(h,IDC_MINUTES,UINT(lp),FALSE);
        SetFocus(GetDlgItem(h,IDC_MINUTES));
        SendDlgItemMessageW(h,IDC_MINUTES,EM_SETSEL,0,-1);
        return FALSE;
    }
    if (message!=WM_COMMAND) return FALSE;
    if (LOWORD(wp)==IDCANCEL) { EndDialog(h,0);return TRUE; }
    if (LOWORD(wp)!=IDOK && HIWORD(wp)!=EN_CHANGE) return FALSE;
    int minutes=dialogInteger(h,IDC_MINUTES);
    const bool ok=minutes>=1 && minutes<=120;
    EnableWindow(GetDlgItem(h,IDOK),ok);
    SetDlgItemTextW(h,IDC_RANGE_HINT,ok?L"可设置 1 至 120 分钟。":L"请输入 1 至 120 之间的整数。");
    if (LOWORD(wp)==IDOK && ok) EndDialog(h,minutes);
    return TRUE;
}
}

void loadSaving(Options& cfg) {
    const DWORD minutes=readPreference(L"SegmentMinutes",10);
    cfg.segmentSeconds=minutes<=120?int(minutes)*60:600;
    cfg.autoMerge=readPreference(L"AutoMerge",0)==1;
}

// 全屏可见性允许在录制中单独修改，不与目录或分段策略一并写回。
bool loadHideRecorder() {
    return readPreference(L"HideInFullscreen",1)!=0;
}
bool storeHideRecorder(bool hide) {
    const DWORD value=hide?1:0;
    return RegSetKeyValueW(HKEY_CURRENT_USER,preferenceKey,L"HideInFullscreen",
                           REG_DWORD,&value,sizeof value)==ERROR_SUCCESS;
}

bool storeSaving(const Options& cfg) {
    const DWORD minutes=cfg.segmentSeconds/60;
    const DWORD merge=cfg.autoMerge?1:0;
    return RegSetKeyValueW(HKEY_CURRENT_USER,preferenceKey,L"SegmentMinutes",
               REG_DWORD,&minutes,sizeof minutes)==ERROR_SUCCESS &&
           RegSetKeyValueW(HKEY_CURRENT_USER,preferenceKey,L"AutoMerge",
               REG_DWORD,&merge,sizeof merge)==ERROR_SUCCESS;
}

// 用 0 表示关闭分段；菜单取消返回空值，不能把取消误当成关闭分段。
std::optional<int> chooseInterval(HWND owner,HWND button,int currentSeconds) {
    constexpr std::array<int,6> minutes{0,5,10,15,30,60};
    HMENU menu=CreatePopupMenu();
    if (!menu) return {};
    UINT checked=7;
    for (UINT i=0;i<minutes.size();++i) {
        if (currentSeconds==minutes[i]*60) checked=i+1;
        auto label=minutes[i]?std::to_wstring(minutes[i])+L" 分钟":L"关闭分段";
        AppendMenuW(menu,MF_STRING,i+1,label.c_str());
    }
    AppendMenuW(menu,MF_SEPARATOR,0,nullptr);
    AppendMenuW(menu,MF_STRING,7,L"自定义…");
    CheckMenuRadioItem(menu,1,7,checked,MF_BYCOMMAND);
    RECT bounds{};
    GetWindowRect(button,&bounds);
    TPMPARAMS pos{sizeof pos,bounds};
    int item=TrackPopupMenuEx(menu,TPM_LEFTALIGN|TPM_TOPALIGN|TPM_RETURNCMD|TPM_NONOTIFY,
                             bounds.left,bounds.bottom,owner,&pos);
    DestroyMenu(menu);
    if (item>=1 && item<=6) return minutes[item-1]*60;
    if (item==7) {
        auto result=DialogBoxParamW(GetModuleHandleW(nullptr),MAKEINTRESOURCEW(IDD_SEGMENT_TIME),
                                   owner,intervalDialog,currentSeconds>0?currentSeconds/60:10);
        if (result>=1 && result<=120) return int(result)*60;
    }
    return {};
}
}
