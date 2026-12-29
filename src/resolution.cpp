#include "resolution.h"
#include "numbers.h"
#include "platform.h"
#include "resolution_ids.h"
#include <array>
#include <dwmapi.h>

namespace ui {
using namespace rec;
static constexpr const wchar_t* names[]={L"720P",L"1080P",L"2K",L"4K"};

wstring pixels(Resolution size) {
    return std::to_wstring(size.width)+L" × "+std::to_wstring(size.height);
}

wstring resolutionLabel(Resolution size) {
    if (size.native()) return L"跟随录制源";
    for (int i=0;i<4;++i) if (size==orient(presets[i],size)) return names[i];
    return pixels(size);
}

namespace {
struct CustomSize {
    Resolution value;
    Resolution limit;
    bool recording;
};

// 在输入时校验，非法宽高不会提交到录制线程。取消时保留原选择。
bool checkFields(HWND dialog,CustomSize& state) {
    Resolution result{dialogInteger(dialog,IDC_OUTWIDTH),dialogInteger(dialog,IDC_OUTHEIGHT)};
    const bool ok=fits(result,state.limit);
    EnableWindow(GetDlgItem(dialog,IDOK),ok);
    wstring hint=L"屏幕上限 "+pixels(state.limit)+L"，宽高需为偶数。";
    if (result.width>state.limit.width || result.height>state.limit.height)
        hint=L"不能超过当前显示器的 "+pixels(state.limit)+L"。";
    else if (result.width<2 || result.height<2 || result.width%2 || result.height%2)
        hint=L"宽度和高度都要填写大于零的偶数。";
    else if (!ok) hint=L"超过视频编码器支持的尺寸，请减小宽高。";
    else state.value=result;
    SetDlgItemTextW(dialog,IDC_SIZEHINT,hint.c_str());
    return ok;
}

INT_PTR CALLBACK sizeDialog(HWND h,UINT msg,WPARAM wp,LPARAM lp) {
    auto state=reinterpret_cast<CustomSize*>(GetWindowLongPtrW(h,DWLP_USER));
    if (msg==WM_INITDIALOG) {
        state=reinterpret_cast<CustomSize*>(lp);
        if (state->recording) excludeWindow(h);
        for (int field:{IDC_OUTWIDTH,IDC_OUTHEIGHT})
            SendDlgItemMessageW(h,field,EM_SETLIMITTEXT,5,0);
        SetDlgItemInt(h,IDC_OUTWIDTH,state->value.width,FALSE);
        SetDlgItemInt(h,IDC_OUTHEIGHT,state->value.height,FALSE);
        SetWindowLongPtrW(h,DWLP_USER,lp);
        checkFields(h,*state);
        SetFocus(GetDlgItem(h,IDC_OUTWIDTH));
        SendDlgItemMessageW(h,IDC_OUTWIDTH,EM_SETSEL,0,-1);
        return FALSE;
    }
    if (msg!=WM_COMMAND || !state) return FALSE;
    if (LOWORD(wp)==IDCANCEL) EndDialog(h,IDCANCEL);
    else if (LOWORD(wp)==IDOK) {
        if (checkFields(h,*state)) EndDialog(h,IDOK);
    } else if (HIWORD(wp)==EN_CHANGE) checkFields(h,*state);
    else return FALSE;
    return TRUE;
}
}

std::optional<Resolution> pickResolution(HWND owner,HWND button,Resolution current,
                                         Resolution output,Resolution limit,bool recording) {
    // 原生弹出菜单支持键盘导航，同时阻止鼠标和键盘选中超出显示器能力的预设。
    HMENU menu=CreatePopupMenu();
    if (!menu) return {};
    int checked=current.native()?1:6;
    AppendMenuW(menu,MF_STRING,1,L"跟随录制源");
    for (int i=0;i<4;++i) {
        auto size=orient(presets[i],limit);
        bool enabled=fits(size,limit);
        wstring label=wstring(names[i])+L"\t"+pixels(size);
        if (!enabled) label+=L"（超过屏幕上限）";
        AppendMenuW(menu,MF_STRING|(enabled?MF_ENABLED:MF_GRAYED),UINT_PTR(i+2),label.c_str());
        if (size==current) checked=i+2;
    }
    AppendMenuW(menu,MF_SEPARATOR,0,nullptr);
    AppendMenuW(menu,MF_STRING,6,L"自定义…");
    CheckMenuRadioItem(menu,1,6,checked,MF_BYCOMMAND);
    RECT r{};GetWindowRect(button,&r);
    TPMPARAMS anchor{sizeof anchor,r};
    int item=TrackPopupMenuEx(menu,TPM_LEFTALIGN|TPM_TOPALIGN|TPM_RETURNCMD|TPM_NONOTIFY,
                             r.left,r.bottom,owner,&anchor);
    DestroyMenu(menu);
    if (item==1) return Resolution{};
    if (item>=2 && item<=5) {
        auto size=orient(presets[item-2],limit);
        if (fits(size,limit)) return size;
    } else if (item==6) {
        CustomSize state{fits(output,limit)?output:defaultResolution(limit),limit,recording};
        if (DialogBoxParamW(GetModuleHandleW(nullptr),MAKEINTRESOURCEW(IDD_SIZE),owner,
                            sizeDialog,LPARAM(&state))==IDOK) return state.value;
    }
    return {};
}
}
