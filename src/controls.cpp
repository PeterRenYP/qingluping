#include <windows.h>
#include <initguid.h>
#include "controls.h"
#include "platform.h"
#include <dwmapi.h>
#include <uxtheme.h>
#include <windowsx.h>

namespace ui {
namespace {
constexpr UINT_PTR transitionTimer=0x51;
}
COLORREF blend(COLORREF a,COLORREF b,float v) {
    auto channel=[v](int x,int y){return int(x+(y-x)*v+.5f);};
    return RGB(channel(GetRValue(a),GetRValue(b)),channel(GetGValue(a),GetGValue(b)),
               channel(GetBValue(a),GetBValue(b)));
}
float Transition::value(ULONGLONG now) const {
    if (!running(now)) return to;
    float t=1.f-float(now-start)/duration;
    return to+(from-to)*t*t*(2.f-t);
}
void Transition::set(float target,unsigned ms) {
    auto now=time();
    if (target==to && ms) return;
    from=ms?value(now):target;
    to=target;
    start=now;
    duration=from==to?0:ms;
}

void Theme::load() {
    DWORD light=1,size=sizeof light;
    RegGetValueW(HKEY_CURRENT_USER,L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",RRF_RT_REG_DWORD,nullptr,&light,&size);
    HIGHCONTRASTW hc{sizeof hc};
    SystemParametersInfoW(SPI_GETHIGHCONTRAST,sizeof hc,&hc,0);
    if (hc.dwFlags&HCF_HIGHCONTRASTON) {
        const auto paper=GetSysColor(COLOR_WINDOW), fg=GetSysColor(COLOR_WINDOWTEXT);
        auto focus=GetSysColor(COLOR_HIGHLIGHT);
        *this={paper,paper,fg,fg,fg,paper,focus,paper,paper,focus,focus,fg,GetSysColor(COLOR_GRAYTEXT),
            GetRValue(paper)<128,true};
    } else if (light) {
        *this={RGB(243,246,251),RGB(255,255,255),RGB(27,37,56),RGB(88,102,125),
            RGB(216,224,236),RGB(240,243,249),RGB(39,91,206),RGB(231,239,255),
            RGB(241,246,255),RGB(215,33,64),RGB(188,21,49),RGB(181,25,49),RGB(105,118,139)};
    } else {
        *this={RGB(19,23,31),RGB(32,37,49),RGB(242,245,251),RGB(178,191,211),
            RGB(62,72,91),RGB(24,29,40),RGB(150,183,255),RGB(45,66,106),
            RGB(45,55,74),RGB(220,39,70),RGB(196,26,57),RGB(255,142,157),RGB(150,162,183),true};
    }
    BOOL animate{};
    motion=!contrast && SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION,0,&animate,0) && animate;
}
void Theme::apply(HWND hwnd) const {
    BOOL darkCaption=dark;
    DwmSetWindowAttribute(hwnd,DWMWA_USE_IMMERSIVE_DARK_MODE,&darkCaption,sizeof darkCaption);
    if (rec::windowsFeatures().build>=22000) DwmSetWindowAttribute(hwnd,DWMWA_CAPTION_COLOR,&bg,sizeof bg);
}
void Fonts::clear() {
    for (auto f:{&body,&bold,&detail,&heading,&clock,&icon,&largeIcon,&key}) {
        if (f->native) DeleteObject(f->native);
        *f={};
    }
}
void Fonts::reset(int value) {
    clear();
    dpi=value>0?value:96;
    auto create=[&](int h,int weight=FW_NORMAL,const wchar_t* font=L"Microsoft YaHei UI"){
        // 原生编辑框保留系统文字行为，自绘控件复用同尺寸的抗锯齿字体。
        Font result;
        result.native=CreateFontW(-px(h),0,0,0,weight,FALSE,FALSE,FALSE,DEFAULT_CHARSET,OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS,DEFAULT_QUALITY,DEFAULT_PITCH,font);
        result.face=std::make_unique<Gdiplus::Font>(font,float(px(h)),
            weight>=FW_SEMIBOLD?Gdiplus::FontStyleBold:Gdiplus::FontStyleRegular,Gdiplus::UnitPixel);
        return result;
    };
    body=create(14);
    bold=create(14,FW_SEMIBOLD);
    detail=create(13);
    heading=create(16,FW_SEMIBOLD);
    clock=create(30,FW_SEMIBOLD,L"Segoe UI");
    key=create(13,FW_SEMIBOLD,L"Segoe UI");
    const auto symbols=rec::windowsFeatures().fluentIcons()?L"Segoe Fluent Icons":L"Segoe MDL2 Assets";
    icon=create(17,FW_NORMAL,symbols);
    largeIcon=create(38,FW_NORMAL,symbols);
}

Surface::Surface(HDC out,int w,int h) :Surface(out,{0,0,w,h}) {}
// 只为需要更新的区域创建缓冲，绘制函数仍使用客户区坐标。
Surface::Surface(HDC out,Box area) :target(out),width(area.w),height(area.h),originX(area.x),originY(area.y) {
    dc=CreateCompatibleDC(out);
    bmp=CreateCompatibleBitmap(out,width,height);
    old=SelectObject(dc,bmp);
    SetBkMode(dc,TRANSPARENT);
    SetViewportOrgEx(dc,-originX,-originY,nullptr);
}
Surface::~Surface() {
    BitBlt(target,originX,originY,width,height,dc,originX,originY,SRCCOPY);
    SelectObject(dc,old);
    DeleteObject(bmp);
    DeleteDC(dc);
}
void Surface::fill(Box r,COLORREF color) {
    RECT bounds=r.rect();
    SetDCBrushColor(dc,color);
    FillRect(dc,&bounds,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}
void Surface::rounded(Box box,int radius,COLORREF color,COLORREF stroke,int lineWidth) {
    if (box.w<1 || box.h<1) return;
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    Gdiplus::Color ink;
    ink.SetFromCOLORREF(color);
    Gdiplus::SolidBrush fillBrush(ink);
    Gdiplus::GraphicsPath shape;
    float inset=stroke==CLR_INVALID ? 0.f:lineWidth*.5f;
    float x=box.x+inset,y=box.y+inset,w=box.w-2*inset,h=box.h-2*inset;
    float d=std::min({radius*2.f,w,h});
    if (d<=0) return;
    shape.AddArc(x,y,d,d,180,90);
    shape.AddArc(x+w-d,y,d,d,270,90);
    shape.AddArc(x+w-d,y+h-d,d,d,0,90);
    shape.AddArc(x,y+h-d,d,d,90,90);
    shape.CloseFigure();
    g.FillPath(&fillBrush,&shape);
    if (stroke!=CLR_INVALID) {
        ink.SetFromCOLORREF(stroke);
        Gdiplus::Pen pen(ink,float(lineWidth));
        g.DrawPath(&pen,&shape);
    }
}
void Surface::label(const wstring& str,Box box,const Font& font,COLORREF color,UINT align) {
    if (str.empty() || box.w<=0 || box.h<=0) return;
    if (font.face && font.face->IsAvailable()) {
        Gdiplus::Graphics graphic(dc);
        graphic.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        Gdiplus::StringFormat fmt(Gdiplus::StringFormat::GenericTypographic());
        fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        fmt.SetAlignment((align&DT_CENTER)?Gdiplus::StringAlignmentCenter:
            (align&DT_RIGHT)?Gdiplus::StringAlignmentFar:Gdiplus::StringAlignmentNear);
        fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
        fmt.SetTrimming((align&DT_PATH_ELLIPSIS)?Gdiplus::StringTrimmingEllipsisPath:
            Gdiplus::StringTrimmingEllipsisCharacter);
        Gdiplus::Color c; c.SetFromCOLORREF(color);
        Gdiplus::SolidBrush brush(c);
        Gdiplus::RectF bounds(float(box.x),float(box.y),float(box.w),float(box.h));
        // 字形抗锯齿有时会越过排版框一列像素。完整绘制和局部刷新使用相同的硬裁剪边界。
        graphic.SetClip(bounds,Gdiplus::CombineModeIntersect);
        if (graphic.DrawString(str.c_str(),int(str.size()),font.face.get(),bounds,&fmt,&brush)==Gdiplus::Ok)
            return;
    }
    auto prev=SelectObject(dc,font.native);
    SetTextColor(dc,color);
    auto r=box.rect();
    UINT ellipsis=(align&DT_PATH_ELLIPSIS) ? 0 : DT_END_ELLIPSIS;
    DrawTextW(dc,str.c_str(),int(str.size()),&r,DT_VCENTER|DT_SINGLELINE|DT_NOPREFIX|ellipsis|align);
    SelectObject(dc,prev);
}
void Surface::line(int x1,int y1,int x2,int y2,COLORREF color,int thickness) {
    HPEN pen=CreatePen(PS_SOLID,thickness,color);
    auto prev=SelectObject(dc,pen);
    MoveToEx(dc,x1,y1,nullptr); LineTo(dc,x2,y2);
    SelectObject(dc,prev); DeleteObject(pen);
}

// 标题与常用操作使用相同笔宽的矢量图形，避免不同 Windows 版本的图标字体字形不一致。
void Surface::symbol(Symbol symbol,Box box,COLORREF color) {
    using namespace Gdiplus;
    Graphics g(dc);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    float scale=std::min(box.w,box.h)/24.f;
    g.TranslateTransform(box.x+(box.w-24*scale)*.5f,box.y+(box.h-24*scale)*.5f);
    g.ScaleTransform(scale,scale);
    Color ink;ink.SetFromCOLORREF(color);
    Pen pen(ink,1.75f);
    pen.SetLineCap(LineCapRound,LineCapRound,DashCapRound);
    pen.SetLineJoin(LineJoinRound);
    auto stroke=[&](std::initializer_list<Point> points) {
        g.DrawLines(&pen,points.begin(),int(points.size()));
    };
    auto outline=[&](int x,int y,int w,int h) {
        GraphicsPath path;
        path.AddArc(x,y,4,4,180,90); path.AddArc(x+w-4,y,4,4,270,90);
        path.AddArc(x+w-4,y+h-4,4,4,0,90); path.AddArc(x,y+h-4,4,4,90,90);
        path.CloseFigure();
        g.DrawPath(&pen,&path);
    };
    switch (symbol) {
    case Symbol::Screen:
        outline(2,4,20,13);g.DrawLine(&pen,12,17,12,21);g.DrawLine(&pen,8,21,16,21);break;
    case Symbol::Window:
        outline(2,4,20,16);g.DrawLine(&pen,2,9,22,9);break;
    case Symbol::Quality:
        for (int i=0;i<3;++i) {
            int x=i==1?15:9,y=5+7*i;
            g.DrawLine(&pen,3,y,x-2,y);g.DrawLine(&pen,x+2,y,21,y);
            g.DrawEllipse(&pen,x-2,y-2,4,4);
        }
        break;
    case Symbol::Speaker:
        stroke({{3,9},{7,9},{12,5},{12,19},{7,15},{3,15},{3,9}});
        g.DrawArc(&pen,6,2,16,20,-44,88);g.DrawArc(&pen,8,6,10,12,-45,90);break;
    case Symbol::Microphone:
        outline(9,2,6,12);g.DrawArc(&pen,5,4,14,14,0,180);
        g.DrawLine(&pen,12,18,12,22);g.DrawLine(&pen,9,22,15,22);break;
    case Symbol::Folder: case Symbol::OpenFolder:
        stroke({{2,17},{2,6},{4,4},{9,4},{12,7},{20,7},{21,8},{21,10}});
        if (symbol==Symbol::Folder) {
            stroke({{2,17},{3,19},{20,19},{21,18},{21,10},{2,10}});
        } else stroke({{2,17},{3,19},{20,19},{23,11},{6,11},{3,19}});
        break;
    case Symbol::Wave:
        for (int i=0;i<5;++i) {
            int h=std::array{3,8,5,9,3}[i];
            g.DrawLine(&pen,4+4*i,12-h,4+4*i,12+h);
        }
        break;
    }
}
void Surface::panel(Box b,const Theme& t,int radius) {
    if (!t.contrast) {
        auto shadow=b; shadow.y+=2;
        rounded(shadow,radius,blend(t.bg,t.ink,t.dark?.02f:.035f));
    }
    rounded(b,radius,t.panel,blend(t.panel,t.border,t.contrast?1.f:.8f));
}

// 空画布使用取景框与录制标记，实录画面不叠加任何装饰。
void Surface::previewBackground(Box b,const Theme& t,int dpi,bool empty) {
    auto px=[dpi](int n){return MulDiv(n,dpi,96);};
    const auto bg=t.canvas();
    rounded(b,px(12),bg,t.contrast?t.border:CLR_INVALID);
    if (!empty || t.contrast || b.h<px(105)) return;
    const int cx=b.x+b.w/2,cy=b.cy(),step=std::max(8,px(18));
    for (int i=1;i*step<b.w/2-px(12);++i) {
        float alpha=std::clamp((i*step-px(80))/float(px(120)),0.f,1.f);
        if (alpha==0) continue;
        auto dot=blend(bg,RGB(59,78,111),alpha*.66f);
        for (int j=-(b.h/2-px(14))/step;j*step<b.h/2-px(14);++j)
            for (int sign:{-1,1}) fill({cx+sign*i*step,cy+j*step,px(1),px(1)},dot);
    }
    auto marker=RGB(87,111,151);
    for (int a:{-1,1}) for (int d:{-1,1}) {
        const int x0=cx+a*(b.w/2-px(18)),y0=cy+d*(b.h/2-px(18));
        line(x0,y0,x0-a*px(15),y0,marker,px(2));
        line(x0,y0,x0,y0-d*px(15),marker,px(2));
    }
    if (b.h<px(144)) return;
    const int mid=cy-px(26);
    rounded({cx-px(38),mid-px(28),px(64),px(44)},px(7),RGB(39,58,93),RGB(80,110,163),px(2));
    rounded({cx-px(27),mid-px(18),px(64),px(44)},px(7),RGB(44,72,126),RGB(167,195,249),px(2));
    line(cx-px(26),mid-px(7),cx+px(36),mid-px(7),RGB(120,152,213),px(1));
    for (int i=0;i<3;++i)
        rounded({cx-px(20)+i*px(5),mid-px(13),px(3),px(3)},px(2),RGB(194,215,255));
    rounded({cx-px(5),mid-px(1),px(20),px(20)},px(10),RGB(35,49,79),RGB(215,230,255),px(2));
    rounded({cx,mid+px(4),px(10),px(10)},px(5),RGB(255,91,111));
}

Controls::~Controls() {
    if (background) DeleteObject(background);
    if (disabled) DeleteObject(disabled);
}

static bool isCombo(Kind k) { return k==Kind::Combo || k==Kind::Number; }
static bool checkable(Kind k) { return k==Kind::Switch || k==Kind::Segment; }
HWND Controls::add(int id,Kind kind,const wchar_t* name,const wchar_t* icon) {
    const bool combo=isCombo(kind);
    DWORD flags=WS_CHILD|WS_VISIBLE|WS_TABSTOP|WS_CLIPSIBLINGS;
    if (combo) {
        flags|=WS_VSCROLL|WS_CLIPCHILDREN|CBS_OWNERDRAWFIXED|CBS_HASSTRINGS|CBS_NOINTEGRALHEIGHT;
        flags|=kind==Kind::Number ? (CBS_DROPDOWN|CBS_AUTOHSCROLL) : CBS_DROPDOWNLIST;
    } else {
        // 普通 BUTTON 会在启用、改文字和焦点变化时绕开 WM_PAINT，直接绘制系统皮肤。
        // OWNERDRAW 把这些即时绘制也交给同一套样式，保留原生鼠标和键盘行为。
        flags|=BS_NOTIFY|BS_OWNERDRAW;
    }
    HWND h=CreateWindowExW(0,combo?L"COMBOBOX":L"BUTTON",name,flags,0,0,1,1,root,
        reinterpret_cast<HMENU>(INT_PTR(id)),GetModuleHandleW(nullptr),nullptr);
    if (!h) throw rec::Failure{L"无法创建界面控件。",E_FAIL};
    items.emplace(id,Item{h,kind,false,false,icon});
    if (!SetWindowSubclass(h,proc,id,reinterpret_cast<DWORD_PTR>(this))) {
        DestroyWindow(h);
        items.erase(id);
        throw rec::Failure{L"无法初始化界面控件。",E_FAIL};
    }
    SendMessageW(h,WM_SETFONT,WPARAM(fonts.body.native),FALSE);
    if (combo || checkable(kind)) {
        if (!accessibility && FAILED(CoCreateInstance(CLSID_AccPropServices,nullptr,CLSCTX_INPROC_SERVER,
                                                     IID_PPV_ARGS(&accessibility))))
            accessibility.Reset();
    }
    if (checkable(kind) && accessibility) {
        // 自绘改变了原生按钮的默认角色，明确声明开关和互斥选项，选中状态仍由 BM_GETSTATE 提供。
        VARIANT role{};
        role.vt=VT_I4;
        role.lVal=kind==Kind::Switch?ROLE_SYSTEM_CHECKBUTTON:ROLE_SYSTEM_RADIOBUTTON;
        accessibility->SetHwndProp(h,DWORD(OBJID_CLIENT),CHILDID_SELF,PROPID_ACC_ROLE,role);
    }
    if (combo) {
        // 画在父窗口上的标签不会自动关联到原生输入框，给读屏软件提供稳定的中文名称。
        if (accessibility)
            accessibility->SetHwndPropStr(h,DWORD(OBJID_CLIENT),CHILDID_SELF,PROPID_ACC_NAME,name);
        SendMessageW(h,CB_SETITEMHEIGHT,0,px(32));
        SendMessageW(h,CB_SETMINVISIBLE,10,0);
        SendMessageW(h,CB_SETEXTENDEDUI,TRUE,0);
        if (kind==Kind::Number) SendMessageW(h,CB_LIMITTEXT,7,0);
    }
    return h;
}
bool Controls::appearance(int dpi,bool force) {
    Theme next{};
    next.load();
    // 系统环境变量、输入设备等设置也会广播 WM_SETTINGCHANGE，外观未变时无需重建字体和布局。
    if (!force && next==theme && dpi==fonts.dpi) return false;
    theme=next;
    theme.apply(root);
    // 所有编辑子窗及列表换用新字体后再释放旧字体。
    Fonts previous;
    std::swap(previous.body,fonts.body);
    fonts.reset(dpi);
    if (background) DeleteObject(background);
    background=CreateSolidBrush(theme.panel);
    if (disabled) DeleteObject(disabled);
    disabled=CreateSolidBrush(theme.well);
    for (auto& [id,item]:items) {
        item.dpi=0;
        if (!theme.motion) {
            item.highlight.set(item.hover?1.f:0.f,0);
            item.press.set(0.f,0);
            item.selection.set(item.selection.to,0);
            KillTimer(item.hwnd,transitionTimer);
        }
        SendMessageW(item.hwnd,WM_SETFONT,WPARAM(fonts.body.native),FALSE);
        if (isCombo(item.kind)) {
            SendMessageW(item.hwnd,CB_SETITEMHEIGHT,0,px(32));
            refreshCombo(id);
        } else InvalidateRect(item.hwnd,nullptr,FALSE);
    }
    return true;
}
void Controls::refreshCombo(int id) {
    auto h=(*this)[id];
    RedrawWindow(h,nullptr,nullptr,RDW_INVALIDATE|RDW_NOERASE|RDW_ALLCHILDREN);
    COMBOBOXINFO info{sizeof info};
    if (GetComboBoxInfo(h,&info) && info.hwndList && IsWindowVisible(info.hwndList))
        InvalidateRect(info.hwndList,nullptr,FALSE);
}
void Controls::show(int id,bool visible) {
    auto h=(*this)[id];
    if (bool(GetWindowLongPtrW(h,GWL_STYLE)&WS_VISIBLE)==visible) return;
    ShowWindow(h,visible?SW_SHOWNA:SW_HIDE);
}
void Controls::move(int id,Box bounds) {
    auto& item=items.at(id);
    auto last=item.bounds.rect(),next=bounds.rect();
    if (item.dpi==fonts.dpi && EqualRect(&last,&next)) return;
    item.bounds=bounds;
    item.dpi=fonts.dpi;
    HWND h=item.hwnd;
    bool combo=isCombo(item.kind);
    if (combo) {
        SendMessageW(h,CB_SETITEMHEIGHT,WPARAM(-1),std::max(1,bounds.h-2*GetSystemMetricsForDpi(SM_CYEDGE,fonts.dpi)-2));
        // 主题边框随系统缩放而变化，用实际高度校正。
        RECT actual{}; GetWindowRect(h,&actual);
        int delta=bounds.h-int(actual.bottom-actual.top);
        if (std::abs(delta)<px(10) && delta)
            SendMessageW(h,CB_SETITEMHEIGHT,WPARAM(-1),SendMessageW(h,CB_GETITEMHEIGHT,WPARAM(-1),0)+delta);
    }
    MoveWindow(h,bounds.x,bounds.y,bounds.w,bounds.h+(combo?px(310):0),FALSE);
    if (item.kind==Kind::Number) {
        COMBOBOXINFO info{sizeof info};
        if (GetComboBoxInfo(h,&info) && info.hwndItem) {
            MoveWindow(info.hwndItem,px(12),(bounds.h-px(22))/2,bounds.w-px(47),px(22),FALSE);
            if (GetFocus()!=info.hwndItem) {
                int length=GetWindowTextLengthW(info.hwndItem);
                SendMessageW(info.hwndItem,EM_SETSEL,length,length);
            }
        }
    }
    RedrawWindow(h,nullptr,nullptr,RDW_INVALIDATE|RDW_NOERASE|RDW_ALLCHILDREN);
}
void Controls::animate(Item& item) {
    InvalidateRect(item.hwnd,nullptr,FALSE);
    const auto now=Transition::time();
    if (item.highlight.running(now) || item.press.running(now) || item.selection.running(now))
        SetTimer(item.hwnd,transitionTimer,USER_TIMER_MINIMUM,nullptr);
}
void Controls::group(int first,int count,int selected) {
    for (int i=0;i<count;++i) {
        auto& item=items.at(first+i);
        const bool initial=!item.count;
        item.group=i;
        item.count=count;
        if (initial || item.selection.to!=float(selected)) {
            item.selection.set(float(selected),!initial && theme.motion?175:0);
            // 只刷新滑块会经过的按钮。快速反向时从当前的插值位置计算范围。
            const float start=item.selection.from;
            if (initial || (i>=std::floor(std::min(start,float(selected))) &&
                            i<=std::ceil(std::max(start,float(selected))))) animate(item);
        }
        select(first+i,i==selected);
    }
}
void Controls::centerSource(int id,bool centered) {
    auto& item=items.at(id);
    if (item.centered==centered) return;
    item.centered=centered;
    InvalidateRect(item.hwnd,nullptr,FALSE);
}
bool Controls::keyDown(HWND target,WPARAM key) {
    const int id=GetDlgCtrlID(target);
    auto it=items.find(id);
    if (it==items.end() || it->second.hwnd!=target || !IsWindowEnabled(target)) return false;
    const auto& item=it->second;
    if (key==VK_RETURN && !isCombo(item.kind)) {
        SendMessageW(target,BM_CLICK,0,0);
        return true;
    }
    if (!item.count || (key!=VK_LEFT && key!=VK_RIGHT && key!=VK_HOME && key!=VK_END)) return false;
    // 在同一组内移动焦点，跳过不可用项。由回车或空格确认，避免方向键意外切换录制源。
    const int dir=key==VK_RIGHT || key==VK_HOME?1:-1;
    int pos=key==VK_HOME?-1:key==VK_END?item.count:item.group;
    for (int i=0;i<item.count;++i) {
        pos=(pos+dir+item.count)%item.count;
        HWND h=(*this)[id-item.group+pos];
        if (IsWindowEnabled(h)) {
            SendMessageW(root,WM_CHANGEUISTATE,MAKEWPARAM(UIS_CLEAR,UISF_HIDEFOCUS),0);
            SetFocus(h);
            break;
        }
    }
    return true;
}
void Controls::select(int id,bool on) {
    auto& item=items.at(id);
    if (item.selected!=on) {
        item.selected=on;
        if (!item.count) item.selection.set(on?1.f:0.f,theme.motion && IsWindowVisible(item.hwnd)?155:0);
        NotifyWinEvent(EVENT_OBJECT_STATECHANGE,item.hwnd,OBJID_CLIENT,0);
        animate(item);
    }
}
void Controls::enable(int id,bool on) {
    HWND h=(*this)[id];
    if (bool(IsWindowEnabled(h))==on) return;
    if (!on && (GetFocus()==h || IsChild(h,GetFocus()))) {
        auto next=GetNextDlgTabItem(root,h,FALSE);
        if (next && next!=h) SetFocus(next);
    }
    EnableWindow(h,on);
    if (isCombo(items.at(id).kind)) refreshCombo(id);
    else InvalidateRect(h,nullptr,FALSE);
}
void Controls::text(int id,const wstring& value) {
    auto h=(*this)[id];
    if (text(id)==value) return;
    SetWindowTextW(h,value.c_str());
    if (items.at(id).kind==Kind::Number) {
        COMBOBOXINFO info{sizeof info};
        if (GetComboBoxInfo(h,&info) && info.hwndItem)
            SendMessageW(info.hwndItem,EM_SETSEL,value.size(),value.size());
    }
}
wstring Controls::text(int id) const {
    HWND h=(*this)[id];
    int length=GetWindowTextLengthW(h);
    wstring result(size_t(length)+1,0);
    result.resize(GetWindowTextW(h,result.data(),length+1));
    return result;
}
void Controls::list(int id,const std::vector<wstring>& labels,int selected) {
    HWND h=(*this)[id];
    if (labels.size()==1 && selected==0 && SendMessageW(h,CB_GETCOUNT,0,0)==1 &&
        index(id)==0 && text(id)==labels.front()) return;
    if (labels.size()>16) {
        size_t bytes{};
        for (auto& label:labels) bytes+=(label.size()+1)*sizeof(wchar_t);
        SendMessageW(h,CB_INITSTORAGE,labels.size(),LPARAM(bytes));
    }
    SendMessageW(h,CB_RESETCONTENT,0,0);
    for (const auto& label:labels) SendMessageW(h,CB_ADDSTRING,0,LPARAM(label.c_str()));
    SendMessageW(h,CB_SETCURSEL,selected,0);
    InvalidateRect(h,nullptr,FALSE);
}
int Controls::index(int id) const {return int(SendMessageW((*this)[id],CB_GETCURSEL,0,0));}

HBRUSH Controls::colors(HDC dc,bool enabled) const {
    SetTextColor(dc,enabled?theme.ink:theme.ghost);
    SetBkColor(dc,enabled?theme.panel:theme.well);
    return enabled?background:disabled;
}

bool Controls::drawItem(const DRAWITEMSTRUCT& draw) {
    auto it=items.find(int(draw.CtlID));
    if (it==items.end() || it->second.hwnd!=draw.hwndItem) return false;
    if (draw.CtlType==ODT_BUTTON) {
        // 系统同步请求重画时只登记该按钮，等同一批状态更新完成后由 WM_PAINT 统一提交。
        InvalidateRect(draw.hwndItem,nullptr,FALSE);
        return true;
    }
    if (draw.CtlType!=ODT_COMBOBOX) return false;
    if (draw.itemID==UINT(-1) || (draw.itemState&ODS_COMBOBOXEDIT)) return true;
    HDC dc=draw.hDC;
    int length=int(SendMessageW(draw.hwndItem,CB_GETLBTEXTLEN,draw.itemID,0));
    if (length<0) return true;
    wstring str(length+1,0);
    SendMessageW(draw.hwndItem,CB_GETLBTEXT,draw.itemID,LPARAM(str.data()));
    bool selected=draw.itemState&ODS_SELECTED;
    auto r=draw.rcItem;
    SetDCBrushColor(dc,selected?(theme.contrast?theme.accent:theme.selected):theme.panel);
    FillRect(dc,&r,static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    if (draw.itemState&ODS_FOCUS) DrawFocusRect(dc,&r);
    r.left+=px(10); r.right-=px(7);
    SetTextColor(dc,selected?(theme.contrast?theme.onAccent():theme.accent):theme.ink);
    SetBkMode(dc,TRANSPARENT);
    auto old=SelectObject(dc,fonts.body.native);
    DrawTextW(dc,str.c_str(),length,&r,DT_SINGLELINE|DT_VCENTER|DT_NOPREFIX|DT_END_ELLIPSIS);
    SelectObject(dc,old);
    return true;
}

void Controls::paint(Item& item,HDC out) {
    HWND h=item.hwnd;
    RECT client{};
    GetClientRect(h,&client);
    Box b{0,0,client.right,client.bottom};
    if (b.w<=0||b.h<=0) return;
    Surface draw(out,b.w,b.h);
    const auto& t=theme;
    const bool enabled=IsWindowEnabled(h);
    const bool focus=GetFocus()==h || IsChild(h,GetFocus());
    const auto now=Transition::time();
    const float press=enabled?item.press.value(now):0.f;
    const float hover=enabled?item.highlight.value(now):0.f;
    const float selected=item.selection.value(now);
    const int nudge=int(px(2)*press+.5f);
    auto fg=enabled?t.ink:t.ghost;
    auto title=text(GetDlgCtrlID(h));
    auto base=item.centered?t.canvas():item.kind==Kind::Refresh?t.bg:t.panel;
    draw.fill(b,base);
    auto edge=focus?t.accent:blend(t.border,t.accent,hover*.62f);
    auto hoverFill=blend(t.panel,t.hot,hover);
    auto button=blend(hoverFill,t.selected,press);
    const int radius=px(9);
    if (isCombo(item.kind)) {
        draw.rounded(b,radius,enabled?t.panel:t.well,edge,focus?px(2):1);
        if (item.kind!=Kind::Number)
            draw.label(title,{px(12),0,b.w-px(46),b.h},fonts.body,fg);
        draw.label(L"\uE70D",{b.w-px(33),0,px(26),b.h},fonts.icon,
            enabled?blend(t.muted,t.accent,hover):t.ghost,DT_CENTER);
        return;
    }
    if (item.centered) {
        auto bg=t.contrast?t.primary():blend(RGB(46,64,98),RGB(64,89,135),hover);
        auto border=t.contrast?t.ink:blend(RGB(87,112,154),RGB(151,187,255),hover);
        auto textColor=t.contrast?t.onAccent():RGB(241,246,255);
        draw.rounded(b.inset(nudge),radius,bg,border);
        draw.label(title,{0,nudge,b.w-px(15),b.h-nudge},fonts.bold,textColor,DT_CENTER);
        draw.label(L"\uE76C",{b.w-px(35)+int(hover*px(2)),0,px(20),b.h},fonts.icon,textColor,DT_CENTER);
    } else if (item.kind==Kind::SourceButton || item.kind==Kind::DropButton) {
        draw.rounded(b.inset(nudge),radius,enabled?button:t.well,edge,focus?px(2):1);
        const bool compact=item.kind==Kind::DropButton && b.w<px(115);
        int inset=compact?px(7):item.kind==Kind::DropButton?px(10):px(12);
        draw.label(title,{inset,nudge,b.w-inset-px(29),b.h-nudge},compact?fonts.detail:fonts.body,fg);
        auto glyph=item.kind==Kind::DropButton?L"\uE70D":L"\uE8A9";
        draw.label(glyph,{b.w-px(32),0,px(26),b.h},fonts.icon,enabled?t.muted:t.ghost,DT_CENTER);
    } else if (item.kind==Kind::Confirm) {
        auto color=enabled?blend(t.primary(),RGB(29,77,180),t.contrast?0.f:hover):t.ghost;
        draw.rounded(b.inset(nudge),radius,color);
        draw.label(title,b,fonts.bold,t.onAccent(),DT_CENTER);
    } else if (item.kind==Kind::Segment) {
        // 多个原生按钮共同绘制连续滑块，仍保留各自的焦点、点击区域和辅助功能状态。
        const int count=std::max(1,item.count);
        Box track{-item.group*b.w,0,b.w*count,b.h};
        draw.rounded(track,px(10),t.well,t.contrast?t.ink:CLR_INVALID);
        int gap=px(3);
        Box slider{int(std::lround((selected-item.group)*b.w)),0,b.w,b.h};
        slider=slider.inset(gap+nudge/2);
        const auto distance=std::min(1.f,std::abs(selected-item.group));
        if (hover>0 && distance>.01f)
            draw.rounded(b.inset(gap),px(7),blend(t.well,t.selected,hover*distance));
        if (slider.x<b.w && slider.right()>0) {
            if (!t.contrast) {
                auto shade=slider; shade.y+=px(1);
                draw.rounded(shade,px(7),blend(t.well,t.ink,.09f));
            }
            draw.rounded(slider,px(7),t.contrast?t.primary():t.panel,t.contrast?t.primary():blend(t.panel,t.border,.6f));
        }
        auto active=t.contrast?t.onAccent():t.accent;
        auto ink=enabled?blend(active,blend(t.muted,t.accent,hover*.6f),distance):t.ghost;
        if (t.contrast && item.selected) ink=active;
        draw.label(title,{0,nudge/2,b.w,b.h},item.selected?fonts.bold:fonts.body,ink,DT_CENTER);
    } else if (item.kind==Kind::Switch) {
        // 带文字的开关将标签也纳入点击区域，窄窗口使用短标签。
        int left=std::max(0,b.w-px(50));
        if (left) {
            const auto caption=b.w>=px(186)?title:b.w>=px(160)?wstring(L"录像中隐藏本软件"):wstring(L"隐藏本软件");
            draw.label(caption,{0,0,left-px(2),b.h},fonts.detail,fg,DT_RIGHT);
        }
        Box track{left+px(3),(b.h-px(24))/2,b.w-left-px(6),px(24)};
        auto off=t.contrast?t.panel:blend(t.ghost,t.border,.36f);
        auto trackColor=enabled?blend(off,t.primary(),selected):blend(t.border,t.ghost,selected);
        if (t.contrast && !enabled) trackColor=t.panel;
        draw.rounded(track,px(12),blend(trackColor,t.ink,hover*.08f),t.contrast?(enabled?t.ink:t.ghost):CLR_INVALID);
        int dot=px(18),gap=(track.h-dot)/2,extent=int(px(4)*press);
        int dx=int((track.w-2*gap-dot-extent)*selected+.5f);
        draw.rounded({track.x+gap+dx,track.y+gap,dot+extent,dot},dot/2,
            !t.contrast?t.onAccent():!enabled?t.ghost:item.selected?t.onAccent():t.ink);
    } else if (item.kind==Kind::Record) {
        auto color=enabled?blend(t.red,t.redHover,hover):t.ghost;
        auto shape=b.inset(nudge);
        draw.rounded(shape,px(13),color);
        auto white=t.onAccent();
        int circle=px(15);
        int x0=b.w/2-px(51),y0=(b.h-circle)/2+nudge/2;
        draw.rounded({x0,y0,circle,circle},std::max(1,int(circle*.5f-selected*px(4))),white);
        draw.label(title,{px(24),nudge,b.w-px(24),b.h-nudge},fonts.heading,white,DT_CENTER);
    } else {
        const bool flat=item.kind==Kind::Flat || item.kind==Kind::Refresh,link=item.kind==Kind::Link;
        int offset=item.glyph.empty()?0:px(22);
        if (link || flat) {
            float alpha=flat?.8f:item.selected?.75f:.1f;
            auto tone=blend(t.panel,t.selected,std::max(alpha,hover));
            draw.rounded(b.inset(nudge),px(8),enabled?tone:t.well);
        } else draw.rounded(b.inset(nudge),radius,button,edge);
        if (offset) {
            auto tint=enabled?(flat?t.accent:t.muted):t.ghost;
            auto box=Box{(b.w-offset-int(title.size())*px(14))/2-px(2),nudge,px(18),b.h-nudge};
            if (item.kind==Kind::Refresh) draw.label(item.glyph,box,fonts.icon,tint,DT_CENTER);
            else draw.symbol(flat?Symbol::Wave:item.glyph==L"\uE8B7"?Symbol::Folder:Symbol::OpenFolder,box,tint);
        }
        draw.label(title,{offset,nudge,b.w-offset,b.h-nudge},link?fonts.detail:fonts.body,
            enabled && (flat||link)?t.accent:fg,DT_CENTER);
    }
    if (focus && !(SendMessageW(h,WM_QUERYUISTATE,0,0)&UISF_HIDEFOCUS)) {
        auto r=b.inset(px(3)).rect();
        DrawFocusRect(draw.dc,&r);
    }
}

// 保留系统下拉框的键盘、输入法、列表及焦点行为，只接管折叠时的外观。
LRESULT CALLBACK Controls::proc(HWND hwnd,UINT msg,WPARAM wp,LPARAM lp,UINT_PTR id,DWORD_PTR ref) {
    auto& all=*reinterpret_cast<Controls*>(ref);
    auto& item=all.items.at(int(id));
    switch (msg) {
    // 自绘按钮没有原生复选框类型，仍须向自动化和键盘调用方报告真实选中状态。
    case BM_GETCHECK:
        if (checkable(item.kind)) return item.selected?BST_CHECKED:BST_UNCHECKED;
        break;
    case BM_SETCHECK:
        if (checkable(item.kind)) { all.select(int(id),wp==BST_CHECKED); return 0; }
        break;
    case BM_GETSTATE:
        if (checkable(item.kind))
            return DefSubclassProc(hwnd,msg,wp,lp)|(item.selected?BST_CHECKED:0);
        break;
    case BM_SETSTYLE:
        if (!isCombo(item.kind)) wp=(wp&~WPARAM(BS_TYPEMASK))|BS_OWNERDRAW;
        break;
    case WM_ERASEBKGND: return 1;
    case WM_UPDATEUISTATE: {
        // 切换鼠标与键盘时系统广播给每个子窗。保留系统的焦点提示标志，
        // 仅持有焦点的按钮需要擦除或显示虚线框，其他控件的内容未发生变化。
        auto result=DefWindowProcW(hwnd,msg,wp,lp);
        if ((HIWORD(wp)&UISF_HIDEFOCUS) && GetFocus()==hwnd && !isCombo(item.kind))
            InvalidateRect(hwnd,nullptr,FALSE);
        return result;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc=BeginPaint(hwnd,&ps);
        all.paint(item,dc);
        EndPaint(hwnd,&ps);
        return 0;
    }
    case WM_PRINTCLIENT: all.paint(item,reinterpret_cast<HDC>(wp)); return 0;
    case WM_CTLCOLOREDIT: case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORLISTBOX: return LRESULT(all.colors(reinterpret_cast<HDC>(wp),IsWindowEnabled(hwnd)!=FALSE));
    case WM_TIMER: {
        if (wp!=transitionTimer) break;
        auto now=Transition::time();
        bool finished=!item.highlight.running(now) && !item.press.running(now) && !item.selection.running(now);
        if (finished) KillTimer(hwnd,transitionTimer);
        if (finished || !IsIconic(all.root)) InvalidateRect(hwnd,nullptr,FALSE);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (!item.hover) {
            item.hover=true;
            item.highlight.set(1.f,all.theme.motion?115:0);
            TRACKMOUSEEVENT event{sizeof event,TME_LEAVE,hwnd,0};
            TrackMouseEvent(&event);
            all.animate(item);
        }
        break;
    case WM_MOUSELEAVE:
        item.hover=false;
        item.highlight.set(0.f,all.theme.motion?145:0);
        all.animate(item);
        break;
    case WM_SETCURSOR:
        if (item.kind!=Kind::Number && IsWindowEnabled(hwnd)) {
            SetCursor(LoadCursorW(nullptr,IDC_HAND));
            return TRUE;
        }
        break;
    case BM_SETSTATE:
        if (!isCombo(item.kind)) {
            item.press.set(wp?1.f:0.f,all.theme.motion?(wp?65:130):0);
            all.animate(item);
        }
        break;
    case WM_ENABLE:
        if (!wp) {
            item.hover=false;
            item.highlight.set(0.f,0);
            item.press.set(0.f,0);
        }
        [[fallthrough]];
    case WM_SETFOCUS: case WM_KILLFOCUS: case WM_LBUTTONDOWN: case WM_LBUTTONUP:
    case CB_SETCURSEL: case WM_SETTEXT: case CB_SHOWDROPDOWN:
    case WM_THEMECHANGED: case WM_SYSCOLORCHANGE: case WM_CANCELMODE: case WM_CAPTURECHANGED: {
        auto result=DefSubclassProc(hwnd,msg,wp,lp);
        if (IsWindow(hwnd)) InvalidateRect(hwnd,nullptr,FALSE);
        return result;
    }
    case WM_MOUSEWHEEL:
        if (isCombo(item.kind) && !SendMessageW(hwnd,CB_GETDROPPEDSTATE,0,0)) return 0;
        break;
    case WM_NCDESTROY:
        KillTimer(hwnd,transitionTimer);
        if (all.accessibility && isCombo(item.kind))
            all.accessibility->ClearHwndProps(hwnd,DWORD(OBJID_CLIENT),CHILDID_SELF,&PROPID_ACC_NAME,1);
        if (all.accessibility && checkable(item.kind))
            all.accessibility->ClearHwndProps(hwnd,DWORD(OBJID_CLIENT),CHILDID_SELF,&PROPID_ACC_ROLE,1);
        RemoveWindowSubclass(hwnd,proc,id);
        break;
    }
    return DefSubclassProc(hwnd,msg,wp,lp);
}
}
