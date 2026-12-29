#pragma once
#include <windows.h>
#include <string_view>

namespace ui {
// 帧率输入为整数，码率输入的单位是 Mbps，统一按千分位转为 kbps，避免浮点误差。
inline bool readNumber(std::wstring_view str,bool whole,int& value) {
    if (str.empty() || str.size()>7) return false;
    bool frac=false;
    int places=0, n=0;
    for (wchar_t c:str) {
        if (!whole && (c==L'.'||c==L',') && !frac) { frac=true; continue; }
        if (c<L'0'||c>L'9') return false;
        if (frac && ++places>3) return false;
        n=n*10+int(c-L'0');
    }
    if (frac && !places) return false;
    if (!whole) {
        if (n>200000) return false;
        for (;places<3;++places) n*=10;
    }
    value=n;
    return true;
}

// ES_NUMBER 不会过滤所有粘贴内容。整段检查，不能把“12abc”误读为 12。
inline int dialogInteger(HWND dialog,int id) {
    wchar_t text[9]{};
    int value{};
    const int length=GetDlgItemTextW(dialog,id,text,ARRAYSIZE(text));
    if (!length || length>=int(ARRAYSIZE(text))-1 || !readNumber(text,true,value)) return 0;
    return value;
}
}
