#include "controls.h"
#include "platform.h"
#include <dwmapi.h>
#include <windowsx.h>
#include <shellapi.h>

namespace ui {
namespace {
using rec::Source;
using rec::wstring;
enum { Refresh=1,Cancel,Confirm,Scroll };
struct Tile {
    Source source;
    int group{};
    HICON icon{};
    Box box;
    HTHUMBNAIL thumb{};
    HBITMAP desktop{};
    Transition highlight,selection;
    Box previous{};
};
struct Group {
    wstring name;
    HICON icon{};
    Box box;
};

static bool contains(Box b,POINT pt) {
    return pt.x>=b.x && pt.y>=b.y && pt.x<b.right() && pt.y<b.bottom();
}
static Box fitted(Box b,int width,int height) {
    if (width<=0 || height<=0) return b;
    double k=std::min(double(b.w)/width,double(b.h)/height);
    int w=int(width*k),h=int(height*k);
    return {b.x+(b.w-w)/2,b.y+(b.h-h)/2,w,h};
}
static bool same(const Source& a,const Source& b) {
    return a.window==b.window && a.pid==b.pid && a.monitor==b.monitor;
}
static HICON windowIcon(HWND h) {
    DWORD_PTR icon=GetClassLongPtrW(h,GCLP_HICONSM);
    if (!icon) icon=GetClassLongPtrW(h,GCLP_HICON);
    if (!icon) SendMessageTimeoutW(h,WM_GETICON,ICON_SMALL2,0,SMTO_ABORTIFHUNG|SMTO_BLOCK,20,&icon);
    HICON result=icon?CopyIcon(reinterpret_cast<HICON>(icon)):nullptr;
    if (!result) result=CopyIcon(LoadIconW(nullptr,IDI_APPLICATION));
    return result;
}

// 屏幕缩略图仅保存在这个选择窗口的内存中。取图在显示选择窗口之前进行，避免递归。
static HBITMAP screenImage(HMONITOR monitor) {
    MONITORINFO info{sizeof info};
    if (!GetMonitorInfoW(monitor,&info)) return nullptr;
    auto r=info.rcMonitor;
    auto dest=fitted({0,0,480,270},r.right-r.left,r.bottom-r.top);
    HDC screen=GetDC(nullptr);
    if (!screen) return nullptr;
    HDC memory=CreateCompatibleDC(screen);
    if (!memory) { ReleaseDC(nullptr,screen); return nullptr; }
    HBITMAP bitmap=CreateCompatibleBitmap(screen,dest.w,dest.h);
    if (!bitmap) { DeleteDC(memory); ReleaseDC(nullptr,screen); return nullptr; }
    HGDIOBJ prev=SelectObject(memory,bitmap);
    SetStretchBltMode(memory,HALFTONE);
    SetBrushOrgEx(memory,0,0,nullptr);
    BOOL ok=StretchBlt(memory,0,0,dest.w,dest.h,screen,r.left,r.top,r.right-r.left,r.bottom-r.top,SRCCOPY);
    SelectObject(memory,prev);
    DeleteDC(memory);
    ReleaseDC(nullptr,screen);
    if (!ok) { DeleteObject(bitmap); return nullptr; }
    return bitmap;
}

class Picker {
    HWND hwnd{},owner{},scroll{};
    Controls ui;
    Source original;
    std::optional<Source> choice;
    std::vector<Tile> tiles;
    std::vector<Group> groups;
    std::vector<int> matching;
    Box content{},bar{},back{},forward{},screensBack{},screensNext{};
    Box scrollBox{};
    int numScreens{},columns=4,rows=2,screenStart{},offset{},filter{},firstGroup=1,available{};
    int shownFilter=-1,shownFirst=-1;
    int chosen=-1,hover=-1,hoverGroup=-1,wheel{};
    bool recording{},closed{},scaling{};
    wstring message;
    int px(int x) const {return ui.px(x);}
    Box summaryBox() const {return {px(20),content.h-px(66),content.w-px(260),px(64)};}
    void invalidate(Box box) {
        if (box.w<=0 || box.h<=0) return;
        auto rect=box.rect();
        InvalidateRect(hwnd,&rect,FALSE);
    }
    void transition(int index,bool active,bool select) {
        if (index<0) return;
        auto& tile=tiles[index];
        auto& state=select?tile.selection:tile.highlight;
        state.set(active?1.f:0.f,ui.theme.motion && tile.box.w?(select?150:105):0);
        invalidate(tile.box);
        if (state.duration) SetTimer(hwnd,1,USER_TIMER_MINIMUM,nullptr);
    }
    void setHover(int index,int group) {
        if (hover==index && hoverGroup==group) return;
        transition(hover,false,false);
        transition(index,true,false);
        if (hoverGroup>=0) invalidate(groups[hoverGroup].box);
        if (group>=0) invalidate(groups[group].box);
        hover=index;hoverGroup=group;
        invalidate(summaryBox());
    }
    void choose(int index) {
        if (chosen==index) return;
        transition(chosen,false,true);
        transition(index,true,true);
        chosen=index;
        ui.enable(Confirm,chosen>=0);
        invalidate(summaryBox());
    }
    void release() {
        for (auto& t:tiles) {
            if (t.thumb) DwmUnregisterThumbnail(t.thumb);
            if (t.icon) DestroyIcon(t.icon);
            if (t.desktop) DeleteObject(t.desktop);
        }
        tiles.clear(); groups.clear(); matching.clear();
    }
    void load() {
        auto target=chosen>=0?tiles[chosen].source:original;
        KillTimer(hwnd,1);
        release();
        numScreens=wheel=0;
        filter=offset=screenStart=0;
        firstGroup=1;
        hover=hoverGroup=chosen=-1;
        groups.push_back({L"全部"});
        for (auto& src:rec::monitors()) {
            Tile t{src};
            t.desktop=screenImage(src.monitor);
            tiles.push_back(t);
        }
        numScreens=int(tiles.size());
        std::map<wstring,int> ids;
        for (auto& src:rec::windows()) {
            if (src.window==owner || src.window==hwnd) continue;
            auto program=rec::windowProgram(src);
            auto name=program.label.empty()?src.label:program.label;
            if (name.size()>4 && _wcsicmp(name.c_str()+name.size()-4,L".exe")==0) name.resize(name.size()-4);
            auto icon=windowIcon(src.window);
            if (!ids.contains(name)) {
                ids.emplace(name,int(groups.size()));
                groups.push_back({name,icon});
            }
            tiles.push_back({src,ids.at(name),icon});
        }
        // 保留前台应用优先顺序，同一应用的多个独立窗口相邻展示。
        std::stable_sort(tiles.begin()+numScreens,tiles.end(),[](auto& a,auto& b){return a.group<b.group;});
        for (int i=0;i<int(tiles.size());++i) if (same(target,tiles[i].source)) {
            chosen=i;tiles[i].selection.set(1.f,0);break;
        }
        message.clear();
        arrange(true,true);
    }
    void setThumbnail(Tile& t) {
        if (!t.source.window) return;
        if (!t.box.w) {
            if (t.thumb) { DwmUnregisterThumbnail(t.thumb); t.thumb=nullptr; }
            return;
        }
        if (!t.thumb && FAILED(DwmRegisterThumbnail(hwnd,t.source.window,&t.thumb))) return;
        SIZE size{};
        if (FAILED(DwmQueryThumbnailSourceSize(t.thumb,&size))) {
            DwmUnregisterThumbnail(t.thumb); t.thumb=nullptr; return;
        }
        Box area=t.box.inset(px(7));
        area.h-=px(28);
        DWM_THUMBNAIL_PROPERTIES props{};
        props.dwFlags=DWM_TNP_VISIBLE|DWM_TNP_RECTDESTINATION|DWM_TNP_OPACITY;
        props.rcDestination=fitted(area,size.cx,size.cy).rect();
        props.fVisible=TRUE;
        props.opacity=255;
        if (FAILED(DwmUpdateThumbnailProperties(t.thumb,&props))) {
            DwmUnregisterThumbnail(t.thumb);t.thumb=nullptr;
        }
    }
    int maxScroll() const { return std::max(0,(int(matching.size())+columns-1)/columns-rows); }

    void arrange(bool reveal=false,bool refresh=false) {
        RECT rect{}; GetClientRect(hwnd,&rect);
        if (!rect.right || !rect.bottom || !scroll || groups.empty()) return;
        int dpi=std::max(72,std::min({int(GetDpiForWindow(hwnd)),int(rect.right)*96/584,int(rect.bottom)*96/420}));
        if (dpi!=ui.fonts.dpi) ui.appearance(dpi);
        content={0,0,rect.right,rect.bottom};
        int x=px(20),gap=px(12),width=content.w-2*x-px(16);
        columns=std::clamp((width+gap)/px(184),3,6);
        int tw=(width-(columns-1)*gap)/columns;
        int top=px(54);
        int sh=std::clamp(content.h/4-px(20),px(95),px(149));
        bar={0,top+sh+px(13),content.w,px(52)};
        int begin=bar.bottom()+px(13);
        int hh=content.h-px(80)-begin;
        rows=std::max(1,(hh+gap)/px(127));
        int th=std::min(px(215),(hh-(rows-1)*gap)/rows);
        int last=int(tiles.size());
        const bool empty=matching.empty();
        matching.clear();
        for (int i=0;i<last;++i) {
            tiles[i].box={};
            if (i>=numScreens && (!filter||tiles[i].group==filter)) matching.push_back(i);
        }
        if (reveal && chosen>=0) {
            if (chosen<numScreens) screenStart=chosen/columns*columns;
            else {
                auto iter=std::find(matching.begin(),matching.end(),chosen);
                if (iter!=matching.end()) {
                    int row=int(iter-matching.begin())/columns;
                    offset=std::clamp(offset,row-rows+1,row);
                }
            }
        }
        screenStart=std::clamp(screenStart,0,std::max(0,numScreens-columns));
        for (int n=0;n<columns && n+screenStart<numScreens;++n)
            tiles[screenStart+n].box={x+n*(tw+gap),top,tw,sh};
        offset=std::clamp(offset,0,maxScroll());
        for (int n=0;n<rows*columns && offset*columns+n<int(matching.size());++n)
            tiles[matching[offset*columns+n]].box={x+(n%columns)*(tw+gap),begin+(n/columns)*(th+gap),tw,th};
        // 翻页只更新进出视口或移动的缩略图。滚动窗口列表不触碰屏幕预览。
        for (auto& t:tiles) {
            if (t.previous==t.box) continue;
            if (!refresh) { invalidate(t.previous); invalidate(t.box); }
            setThumbnail(t);
            t.previous=t.box;
        }

        int side=px(36);
        groups[0].box={x+px(77),bar.cy()-side/2,px(58),side};
        for (size_t i=1;i<groups.size();++i) groups[i].box={};
        int base=groups[0].box.right()+px(10);
        available=std::max(1,(content.w-base-px(94))/px(43));
        firstGroup=std::clamp(firstGroup,1,std::max(1,int(groups.size())-available));
        for (int i=0;i<available && firstGroup+i<int(groups.size());++i)
            groups[firstGroup+i].box={base+i*px(43),bar.cy()-side/2,side,side};
        back=forward=screensBack=screensNext={};
        if (int(groups.size())-1>available) {
            back={content.w-px(91),bar.cy()-side/2,side,side};
            forward={content.w-px(51),bar.cy()-side/2,side,side};
        }
        if (numScreens>columns) {
            screensBack={x+px(98),px(10),side,side};
            screensNext={x+px(140),px(10),side,side};
        }
        ui.move(Refresh,{content.w-x-px(86),px(10),px(86),px(34)});
        ui.move(Confirm,{content.w-x-px(100),content.h-px(53),px(100),px(37)});
        ui.move(Cancel,{content.w-x-px(200),content.h-px(53),px(90),px(37)});
        ui.enable(Confirm,chosen>=0);
        const Box nextScroll{content.w-px(24),begin,px(16),hh};
        if (scrollBox!=nextScroll) {
            scrollBox=nextScroll;
            MoveWindow(scroll,scrollBox.x,scrollBox.y,scrollBox.w,scrollBox.h,TRUE);
        }
        SCROLLINFO info{sizeof info,SIF_PAGE|SIF_POS|SIF_RANGE,0,
            std::max(0,(int(matching.size())+columns-1)/columns-1),UINT(rows),offset};
        SCROLLINFO old{sizeof old,info.fMask};
        if (!GetScrollInfo(scroll,SB_CTL,&old) || old.nPage!=info.nPage ||
            old.nPos!=info.nPos || old.nMax!=info.nMax) SetScrollInfo(scroll,SB_CTL,&info,TRUE);
        if (bool(GetWindowLongPtrW(scroll,GWL_STYLE)&WS_VISIBLE)!=(maxScroll()>0))
            ShowWindow(scroll,maxScroll()?SW_SHOWNA:SW_HIDE);
        if (refresh) InvalidateRect(hwnd,nullptr,FALSE);
        else {
            if (shownFilter!=filter || shownFirst!=firstGroup) invalidate(bar);
            if (empty!=matching.empty()) invalidate({0,begin,content.w,hh});
            if (shownFilter!=filter) invalidate(summaryBox());
        }
        shownFilter=filter; shownFirst=firstGroup;
    }

    void draw(Surface& s,HDC targetDC) {
        auto& c=ui.theme;
        auto& f=ui.fonts;
        // 内存缓冲只有矩形边界，真实的非连续无效区域由目标 DC 提供。
        auto visible=[&](Box b){auto r=b.rect();return RectVisible(targetDC,&r)!=FALSE;};
        s.fill(content,c.bg);
        if (visible({0,0,content.w,px(54)})) {
            s.symbol(Symbol::Screen,{px(20),0,px(21),px(54)},c.accent);
            s.label(L"屏幕",{px(49),0,px(60),px(54)},f.heading,c.ink);
        }
        if (visible(bar)) {
            s.fill(bar,c.panel);
            s.symbol(Symbol::Window,{px(20),bar.y,px(21),bar.h},c.accent);
            s.label(L"窗口",{px(49),bar.y,px(46),bar.h},f.heading,c.ink);
        }
        int i=0;
        for (auto& group:groups) {
            Box b=group.box;
            if (b.w && visible(b)) {
                if (i==filter || i==hoverGroup)
                    s.rounded(b,px(9),i==filter?c.selected:c.hot,i==filter?c.accent:c.border);
                if (!i) s.label(group.name,b,f.bold,c.accent,DT_CENTER);
                else DrawIconEx(s.dc,b.x+(b.w-px(24))/2,b.y+(b.h-px(24))/2,group.icon,
                    px(24),px(24),0,nullptr,DI_NORMAL);
            }
            ++i;
        }
        auto arrow=[&](Box box,bool next) {
            if (box.w && visible(box)) s.label(next?L"\uE76C":L"\uE76B",box,f.icon,c.muted,DT_CENTER);
        };
        arrow(back,false); arrow(forward,true); arrow(screensBack,false); arrow(screensNext,true);
        for (int index=0;index<int(tiles.size());++index) {
            auto& tile=tiles[index];
            Box b=tile.box;
            if (!b.w || !visible(b)) continue;
            bool active=index==chosen;
            auto selected=tile.selection.value(),hot=tile.highlight.value();
            auto background=blend(blend(c.panel,c.hot,hot),c.selected,selected);
            s.rounded(b,px(12),background,blend(c.border,c.accent,std::max(selected,hot*.65f)),active?px(2):1);
            Box image=b.inset(px(7));
            image.h-=px(28);
            s.rounded(image,px(5),c.well);
            if (tile.desktop) {
                BITMAP bmp{};
                GetObjectW(tile.desktop,sizeof bmp,&bmp);
                Box target=fitted(image,bmp.bmWidth,bmp.bmHeight);
                HDC mem=CreateCompatibleDC(s.dc);
                auto prev=SelectObject(mem,tile.desktop);
                const int saved=SaveDC(s.dc);
                SetStretchBltMode(s.dc,HALFTONE); SetBrushOrgEx(s.dc,0,0,nullptr);
                StretchBlt(s.dc,target.x,target.y,target.w,target.h,mem,0,0,bmp.bmWidth,bmp.bmHeight,SRCCOPY);
                if (saved) RestoreDC(s.dc,saved);
                SelectObject(mem,prev); DeleteDC(mem);
            } else if (!tile.thumb) {
                s.label(L"暂无预览",image,f.detail,c.muted,DT_CENTER);
            }
            int pad=px(9);
            Box caption{b.x+pad,b.bottom()-px(33),b.w-2*pad,px(29)};
            if (tile.icon) {
                DrawIconEx(s.dc,caption.x,caption.cy()-px(9),tile.icon,px(18),px(18),0,nullptr,DI_NORMAL);
                caption.x+=px(24); caption.w-=px(24);
            }
            if (active) {
                Box check{caption.right()-px(19),caption.cy()-px(9),px(18),px(18)};
                s.rounded(check,px(9),c.primary());
                s.label(L"\uE73E",check,f.icon,c.onAccent(),DT_CENTER);
                caption.w-=px(24);
            }
            auto text=tile.source.label;
            if (tile.source.window && IsIconic(tile.source.window)) text=L"［已最小化］ "+text;
            if (index<numScreens) text=text.substr(0,text.find(L"    "));
            s.label(text,caption,f.detail,active?c.accent:c.ink,index<numScreens?DT_CENTER:DT_LEFT);
        }
        if (matching.empty()) s.label(L"没有可录制的窗口",{0,bar.bottom()+px(12),
            content.w,content.h-bar.bottom()-px(92)},f.body,c.muted,DT_CENTER);
        int bottom=content.h-px(68);
        if (!visible({0,bottom,content.w,content.h-bottom})) return;
        s.fill({0,bottom,content.w,content.h-bottom},c.panel);
        s.line(0,bottom,content.w,bottom,c.border);
        auto summary=message;
        if (summary.empty()) {
            if (hoverGroup>0) summary=groups[hoverGroup].name;
            else if (hover>=0) summary=tiles[hover].source.label;
            else if (chosen>=0) summary=tiles[chosen].source.label;
            else summary=std::to_wstring(matching.size())+L" 个窗口";
        }
        s.label(summary,summaryBox(),f.body,message.empty()?c.muted:c.error);
    }

    void accept() {
        if (chosen<0) return;
        auto& s=tiles[chosen].source;
        DWORD pid{};
        MONITORINFO mi{sizeof mi};
        if (s.window && (!GetWindowThreadProcessId(s.window,&pid) || pid!=s.pid || !IsWindowVisible(s.window)))
            message=L"窗口已关闭，请刷新后重新选择。";
        else if (s.monitor && !GetMonitorInfoW(s.monitor,&mi))
            message=L"显示器已断开，请重新选择。";
        else {
            if (s.window && IsIconic(s.window)) ShowWindowAsync(s.window,SW_RESTORE);
            choice=s;
            closed=true;
            return;
        }
        invalidate(summaryBox());
    }
    void move(POINT pt) {
        int a=-1,b=-1;
        for (int i=0;i<int(tiles.size());++i) if (contains(tiles[i].box,pt)) {a=i;break;}
        for (int i=0;i<int(groups.size());++i) if (contains(groups[i].box,pt)) {b=i;break;}
        setHover(a,b);
        if (a>=0||b>=0||contains(back,pt)||contains(forward,pt)||contains(screensBack,pt)||contains(screensNext,pt))
            SetCursor(LoadCursorW(nullptr,IDC_HAND));
    }
    void click(POINT pt,bool twice) {
        move(pt);
        if (!message.empty()) { message.clear(); invalidate(summaryBox()); }
        if (hoverGroup>=0) {
            filter=hoverGroup; offset=0;
            if (filter && chosen>=numScreens && tiles[chosen].group!=filter) choose(-1);
        } else if (hover>=0) {
            choose(hover);
            if (twice) { accept(); return; }
            SetFocus(hwnd);
            return;
        } else if (contains(back,pt)) firstGroup-=available;
        else if (contains(forward,pt)) firstGroup+=available;
        else if (contains(screensBack,pt)) screenStart-=columns;
        else if (contains(screensNext,pt)) screenStart+=columns;
        else { SetFocus(hwnd); return; }
        SetFocus(hwnd);
        arrange();
    }
    void keyboard(int key) {
        if (key==VK_ESCAPE) {closed=true;return;}
        if (key==VK_RETURN) {
            if (GetFocus()==ui[Cancel]) closed=true;
            else if (GetFocus()==ui[Refresh]) load();
            else accept();
            return;
        }
        int count=numScreens+int(matching.size());
        if (!count) return;
        int pos=chosen<numScreens ? chosen : numScreens+
            int(std::find(matching.begin(),matching.end(),chosen)-matching.begin());
        if (key==VK_HOME) pos=0;
        else if (key==VK_END) pos=count-1;
        else if (key==VK_RIGHT) ++pos;
        else if (key==VK_LEFT) --pos;
        else if (key==VK_DOWN) pos=pos<numScreens ? numScreens+std::max(0,pos%columns):pos+columns;
        else if (key==VK_UP) {
            if (pos>=numScreens && pos<numScreens+columns) pos=std::min(numScreens-1,pos-numScreens);
            else pos-=columns;
        } else if (key==VK_NEXT) pos+=columns*rows;
        else if (key==VK_PRIOR) pos-=columns*rows;
        else return;
        pos=std::clamp(pos,0,count-1);
        if (!message.empty()) { message.clear(); invalidate(summaryBox()); }
        setHover(-1,-1);
        choose(pos<numScreens?pos:matching[pos-numScreens]);
        SetFocus(hwnd);
        if (!tiles[chosen].box.w) arrange(true);
    }
    LRESULT handle(UINT msg,WPARAM wp,LPARAM lp) {
        switch (msg) {
        case WM_CREATE:
            ui.root=hwnd;
            ui.appearance(GetDpiForWindow(hwnd));
            ui.add(Refresh,Kind::Refresh,L"刷新",L"\uE72C");
            ui.add(Cancel,Kind::Normal,L"取消");
            ui.add(Confirm,Kind::Confirm,L"确定");
            scroll=CreateWindowExW(0,L"SCROLLBAR",L"窗口列表",SBS_VERT|WS_CHILD,0,0,0,0,
                hwnd,HMENU(INT_PTR(Scroll)),GetModuleHandleW(nullptr),nullptr);
            load();
            return 0;
        case WM_SIZE:
            if (wp!=SIZE_MINIMIZED && !scaling && (content.w!=LOWORD(lp) || content.h!=HIWORD(lp)))
                arrange(true,true);
            return 0;
        case WM_SETTINGCHANGE: case WM_THEMECHANGED: case WM_SYSCOLORCHANGE:
            if (ui.root && ui.appearance(ui.fonts.dpi,msg!=WM_SETTINGCHANGE)) arrange(true,true);
            return 0;
        case WM_DISPLAYCHANGE: if (scroll) load(); return 0;
        case WM_GETMINMAXINFO: {
            auto limits=reinterpret_cast<MINMAXINFO*>(lp);
            int dpi=GetDpiForWindow(hwnd);
            limits->ptMinTrackSize={MulDiv(625,dpi,96),MulDiv(496,dpi,96)};
            MONITORINFO monitor{sizeof monitor};
            if (GetMonitorInfoW(MonitorFromWindow(hwnd,MONITOR_DEFAULTTONEAREST),&monitor)) {
                const auto& work=monitor.rcWork;
                limits->ptMinTrackSize.x=std::min(limits->ptMinTrackSize.x,work.right-work.left);
                limits->ptMinTrackSize.y=std::min(limits->ptMinTrackSize.y,work.bottom-work.top);
            }
            return 0;
        }
        case WM_DPICHANGED: {
            auto r=reinterpret_cast<RECT*>(lp);
            scaling=true;
            SetWindowPos(hwnd,nullptr,r->left,r->top,r->right-r->left,r->bottom-r->top,SWP_NOACTIVATE|SWP_NOZORDER);
            scaling=false;
            arrange(true,true); return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_TIMER: {
            if (wp!=1) break;
            const auto now=Transition::time();
            bool moving=false;
            for (auto& tile:tiles) {
                if (!tile.highlight.duration && !tile.selection.duration) continue;
                invalidate(tile.box);
                if (tile.highlight.running(now) || tile.selection.running(now)) moving=true;
                else tile.highlight.duration=tile.selection.duration=0;
            }
            if (!moving) KillTimer(hwnd,1);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};auto dc=BeginPaint(hwnd,&ps);
            auto r=ps.rcPaint;
            if (content.w>0 && !IsRectEmpty(&r)) {
                Surface s(dc,Box{r.left,r.top,r.right-r.left,r.bottom-r.top});
                draw(s,dc);
            }
            EndPaint(hwnd,&ps); return 0;
        }
        case WM_PRINTCLIENT: {
            Surface s(reinterpret_cast<HDC>(wp),content.w,content.h);
            draw(s,reinterpret_cast<HDC>(wp));return 0;
        }
        case WM_DRAWITEM: if (ui.drawItem(*reinterpret_cast<DRAWITEMSTRUCT*>(lp))) return TRUE;break;
        case WM_COMMAND:
            if (HIWORD(wp)==BN_CLICKED) switch (LOWORD(wp)) {
            case Refresh: load();break;
            case Cancel: closed=true;break;
            case Confirm: accept();break;
            }
            return 0;
        case WM_VSCROLL:
            switch (LOWORD(wp)) {
            case SB_LINEUP: --offset;break;
            case SB_LINEDOWN: ++offset;break;
            case SB_PAGEUP: offset-=rows;break;
            case SB_PAGEDOWN: offset+=rows;break;
            case SB_THUMBTRACK: case SB_THUMBPOSITION: offset=HIWORD(wp);break;
            default:return 0;
            }
            setHover(-1,-1);arrange();return 0;
        case WM_MOUSEWHEEL: {
            POINT pt{GET_X_LPARAM(lp),GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd,&pt);
            wheel+=GET_WHEEL_DELTA_WPARAM(wp);
            int step=-wheel/WHEEL_DELTA;
            wheel%=WHEEL_DELTA;
            if (!step) return 0;
            if (contains(bar,pt)) firstGroup+=step;
            else if (pt.y<bar.y && numScreens>columns) screenStart+=step;
            else offset+=step;
            setHover(-1,-1);
            arrange(); return 0;
        }
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT event{sizeof event,TME_LEAVE,hwnd,0};
            TrackMouseEvent(&event);
            move({GET_X_LPARAM(lp),GET_Y_LPARAM(lp)}); return 0;
        }
        case WM_MOUSELEAVE: setHover(-1,-1); return 0;
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
            click({GET_X_LPARAM(lp),GET_Y_LPARAM(lp)},msg==WM_LBUTTONDBLCLK); return 0;
        case WM_CLOSE: closed=true;return 0;
        case WM_DESTROY: closed=true; return 0;
        }
        return DefWindowProcW(hwnd,msg,wp,lp);
    }
    static LRESULT CALLBACK dispatch(HWND h,UINT msg,WPARAM wp,LPARAM lp) {
        auto self=reinterpret_cast<Picker*>(GetWindowLongPtrW(h,GWLP_USERDATA));
        if (msg==WM_NCCREATE) {
            self=static_cast<Picker*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(h,GWLP_USERDATA,LONG_PTR(self)); self->hwnd=h;
        }
        if (!self) return DefWindowProcW(h,msg,wp,lp);
        try {return self->handle(msg,wp,lp);}
        catch (...) {self->closed=true; return msg==WM_CREATE?-1:0;}
    }
public:
    ~Picker() {release();}
    std::optional<Source> run(HWND parent,const Source& src,bool live) {
        owner=parent; original=src; recording=live;
        WNDCLASSEXW cls{sizeof cls};
        cls.lpfnWndProc=dispatch;
        cls.style=CS_DBLCLKS;
        cls.hCursor=LoadCursorW(nullptr,IDC_ARROW);
        cls.hInstance=GetModuleHandleW(nullptr);
        cls.lpszClassName=L"LightRecorderPicker";
        cls.hIcon=LoadIconW(cls.hInstance,MAKEINTRESOURCEW(1));
        RegisterClassExW(&cls);
        int dpi=GetDpiForWindow(owner);
        MONITORINFO info{sizeof info};
        GetMonitorInfoW(MonitorFromWindow(owner,MONITOR_DEFAULTTONEAREST),&info);
        auto work=info.rcWork;
        RECT r{}; GetWindowRect(owner,&r);
        int w=std::min(MulDiv(872,dpi,96),int(work.right-work.left));
        int h=std::min(MulDiv(666,dpi,96),int(work.bottom-work.top));
        int x=std::clamp(int((r.left+r.right-w)/2),int(work.left),int(work.right)-w);
        int y=std::clamp(int((r.top+r.bottom-h)/2),int(work.top),int(work.bottom)-h);
        auto created=CreateWindowExW(WS_EX_DLGMODALFRAME,cls.lpszClassName,L"选择录制内容",
            WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_THICKFRAME|WS_CLIPCHILDREN,
            x,y,w,h,owner,nullptr,cls.hInstance,this);
        if (!created) return {};
        auto previousFocus=GetFocus();
        EnableWindow(owner,FALSE);
        if (recording) rec::excludeWindow(hwnd);
        ShowWindow(hwnd,SW_SHOWNORMAL); SetFocus(hwnd);
        // 保留父窗口的计时、电平刷新及热键，关闭弹窗只影响本次选择。
        MSG msg{};
        while (!closed) {
            int code=GetMessageW(&msg,nullptr,0,0);
            if (code<=0) { if (!code) PostQuitMessage(int(msg.wParam)); break; }
            if (msg.message==WM_KEYDOWN && msg.wParam!=VK_TAB && msg.wParam!=VK_SPACE) {
                keyboard(int(msg.wParam));
                if (msg.wParam==VK_F5) load();
                continue;
            }
            if (msg.message==WM_HOTKEY && msg.hwnd==owner) closed=true;
            if (!IsDialogMessageW(hwnd,&msg)) { TranslateMessage(&msg);DispatchMessageW(&msg); }
        }
        if (IsWindow(owner)) EnableWindow(owner,TRUE);
        if (IsWindow(hwnd)) DestroyWindow(hwnd);
        release();
        if (IsWindow(owner)) {
            SetActiveWindow(owner);
            if (IsChild(owner,previousFocus) && IsWindowEnabled(previousFocus)) SetFocus(previousFocus);
        }
        return choice;
    }
};
}
std::optional<rec::Source> chooseSource(HWND owner,const rec::Source& current,bool recording) {
    return Picker{}.run(owner,current,recording);
}
}
