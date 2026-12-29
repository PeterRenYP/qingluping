#pragma once
#include "recorder.h"
#include <commctrl.h>
#include <objidl.h>
#include <oleacc.h>
#include <wrl/client.h>
#include <gdiplus.h>
#include <array>
#include <map>
#include <vector>

namespace ui {
COLORREF blend(COLORREF from,COLORREF to,float value);
// 所有动效只负责外观。目标值立即生效，快速反向操作从当前显示位置继续。
struct Transition {
    float from{},to{};
    ULONGLONG start{};
    unsigned duration{};
    static ULONGLONG time() {return ULONGLONG(rec::now100ns()/10000);}
    float value(ULONGLONG now=time()) const;
    bool running(ULONGLONG now) const {return duration && now-start<duration;}
    void set(float target,unsigned ms);
};
std::optional<rec::Source> chooseSource(HWND owner,const rec::Source& current,bool recording);
using rec::wstring;
struct Box {
    int x{},y{},w{},h{};
    bool operator==(const Box&) const=default;
    int right() const { return x+w; }
    int bottom() const { return y+h; }
    int cy() const { return y+h/2; }
    RECT rect() const { return {x,y,right(),bottom()}; }
    Box inset(int n) const { return {x+n,y+n,w-2*n,h-2*n}; }
};
struct Theme {
    COLORREF bg, panel, ink, muted, border, well, accent, selected, hot, red, redHover, error, ghost;
    bool dark{},contrast{};
    bool motion{};
    bool operator==(const Theme&) const=default;
    COLORREF canvas() const {return contrast ? panel:RGB(24,34,54);}
    COLORREF onAccent() const {return contrast?GetSysColor(COLOR_HIGHLIGHTTEXT):RGB(255,255,255);}
    COLORREF primary() const {return dark && !contrast?RGB(53,99,207):accent;}
    void load();
    void apply(HWND hwnd) const;
};

struct Font {
    HFONT native{};
    std::unique_ptr<Gdiplus::Font> face;
};
struct Fonts {
    int dpi=96;
    Font body,bold,detail,heading,clock,icon,largeIcon,key;
    void reset(int value);
    void clear();
    ~Fonts() { clear(); }
    int px(int v) const { return MulDiv(v,dpi,96); }
};

enum class Symbol { Screen, Quality, Speaker, Microphone, Folder, OpenFolder, Wave, Window };
// 离屏绘制，避免电平和计时刷新时闪烁。
class Surface {
    HDC target;
    HBITMAP bmp;
    HGDIOBJ old;
    int width,height;
    int originX{},originY{};
public:
    HDC dc;
    Surface(HDC out,int w,int h);
    Surface(HDC out,Box area);
    ~Surface();
    void fill(Box r,COLORREF color);
    void rounded(Box box,int radius,COLORREF fill,COLORREF stroke=CLR_INVALID,int line=1);
    void label(const wstring& str,Box box,const Font& font,COLORREF color,UINT align=DT_LEFT);
    void line(int x1,int y1,int x2,int y2,COLORREF color,int thickness=1);
    void panel(Box box,const Theme& theme,int radius);
    void symbol(Symbol symbol,Box box,COLORREF color);
    void previewBackground(Box box,const Theme& theme,int dpi,bool empty);
};

enum class Kind { Segment, Normal, Flat, Switch, Record, Combo, Number, Link, SourceButton, Confirm, DropButton, Refresh };
struct Item {
    HWND hwnd{};
    Kind kind{};
    bool hover{}, selected{};
    wstring glyph;
    Transition highlight,press,selection;
    int group{},count{};
    bool centered{};
    Box bounds{};
    int dpi{};
};
class Controls {
    std::map<int,Item> items;
    Microsoft::WRL::ComPtr<IAccPropServices> accessibility;
    HBRUSH background{};
    HBRUSH disabled{};
    static LRESULT CALLBACK proc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR id,DWORD_PTR ref);
    void paint(Item& item,HDC out);
    void animate(Item& item);
public:
    HWND root{};
    Theme theme{};
    Fonts fonts;
    ~Controls();
    int px(int v) const {return fonts.px(v);}
    HWND operator[](int id) const { return items.at(id).hwnd; }
    bool contains(int id) const { return items.contains(id); }
    bool keyDown(HWND target,WPARAM key);
    HWND add(int id,Kind kind,const wchar_t* name,const wchar_t* icon=L"");
    void move(int id,Box bounds);
    void group(int first,int count,int selected);
    void centerSource(int id,bool centered);
    void select(int id,bool on);
    void enable(int id,bool on);
    void text(int id,const wstring& value);
    wstring text(int id) const;
    void list(int id,const std::vector<wstring>& labels,int selected);
    int index(int id) const;
    bool appearance(int dpi,bool force=true);
    bool drawItem(const DRAWITEMSTRUCT& draw);
    void show(int id,bool visible);
    void refreshCombo(int id);
    HBRUSH colors(HDC dc,bool enabled=true) const;
};
}
