#include "clicks.h"
#include <dwmapi.h>
#ifdef RECORDER_CLICK_SHADER
#include "click_vs.h"
#include "click_ps.h"
#endif

namespace rec {
namespace {
constexpr int64_t duration=4800000; // 480 毫秒，时间单位与采集时钟相同。

bool onRecorder(POINT point,DWORD recorderPid) {
    if (!recorderPid) return false;
    DWORD pid{};
    GetWindowThreadProcessId(WindowFromPoint(point),&pid);
    return pid==recorderPid;
}

// 使用与 Windows 窗口捕获一致的可见边界，排除透明的缩放边框。
bool targetBounds(PointerTarget target,POINT point,DWORD hiddenPid,RECT& bounds) {
    const auto& source=target.source;
    if (source.window) {
        auto window=source.window;
        if ((hiddenPid && hiddenPid==source.pid) || IsIconic(window) || !IsWindowVisible(window)) return false;
        auto hit=GetAncestor(WindowFromPoint(point),GA_ROOT);
        if (hit!=window && (!target.secondaryWindows || !isAttachedPopup(source,hit))) return false;
        return SUCCEEDED(DwmGetWindowAttribute(window,DWMWA_EXTENDED_FRAME_BOUNDS,&bounds,sizeof bounds))
            || GetWindowRect(window,&bounds);
    }
    MONITORINFO monitor{sizeof monitor};
    if (!source.monitor || !GetMonitorInfoW(source.monitor,&monitor)) return false;
    if (onRecorder(point,hiddenPid)) return false;
    bounds=monitor.rcMonitor;
    return true;
}
}

std::optional<Click> locateClick(POINT point,RECT bounds,bool right) {
    if (!PtInRect(&bounds,point)) return {};
    return Click{(point.x-bounds.left+.5f)/(bounds.right-bounds.left),
                 (point.y-bounds.top+.5f)/(bounds.bottom-bounds.top),right};
}

bool CursorImage::load(HCURSOR cursor,Resolution from,Resolution to) {
    ICONINFO icon{};
    if (!GetIconInfo(cursor,&icon)) return false;
    BITMAP bitmap{};
    auto ok=GetObjectW(icon.hbmColor?icon.hbmColor:icon.hbmMask,sizeof bitmap,&bitmap);
    if (!icon.hbmColor) bitmap.bmHeight/=2; // 单色光标的掩码上下两半分别为 AND 和 XOR。
    if (icon.hbmMask) DeleteObject(icon.hbmMask);
    if (icon.hbmColor) DeleteObject(icon.hbmColor);
    if (!ok || bitmap.bmWidth<1 || bitmap.bmHeight<1) return false;
    const int w=std::clamp(MulDiv(bitmap.bmWidth,to.width,from.width),1,512);
    const int h=std::clamp(MulDiv(bitmap.bmHeight,to.height,from.height),1,512);
    std::vector<Pixel> next(w*h);
    BITMAPINFO info{};
    auto& header=info.bmiHeader;
    header.biSize=sizeof header;
    header.biWidth=w; header.biHeight=-2*h;
    header.biPlanes=1; header.biBitCount=32;
    HDC dc=CreateCompatibleDC(nullptr);
    if (!dc) return false;
    void* data{};
    auto dib=CreateDIBSection(dc,&info,DIB_RGB_COLORS,&data,nullptr,0);
    if (!dib) { DeleteDC(dc); return false; }
    auto old=SelectObject(dc,dib);
    // 分别画在黑、白底上，从合成结果还原透明度，兼容带阴影的彩色和无 alpha 的旧式指针。
    auto black=static_cast<RGBQUAD*>(data),white=black+w*h;
    std::memset(black,0,w*h*4);
    std::memset(white,255,w*h*4);
    bool drawn=DrawIconEx(dc,0,0,cursor,w,h,0,nullptr,DI_NORMAL) &&
               DrawIconEx(dc,0,h,cursor,w,h,0,nullptr,DI_NORMAL);
    GdiFlush();
    if (drawn) for (int i=0;i<w*h;++i) {
        auto ink=black[i];
        int a=std::clamp(255+ink.rgbGreen-white[i].rgbGreen,0,255);
        if (!a) continue;
        auto channel=[a](int value){return std::min(255,(value*255+a/2)/a);};
        int r=channel(ink.rgbRed),g=channel(ink.rgbGreen),b=channel(ink.rgbBlue);
        next[i]={BYTE(16+((47*r+157*g+16*b+128)>>8)),
                 BYTE(128+((-26*r-87*g+113*b+128)>>8)),
                 BYTE(128+((112*r-102*g-10*b+128)>>8)),BYTE(a)};
    }
    SelectObject(dc,old);
    DeleteObject(dib);
    DeleteDC(dc);
    if (!drawn) return false;
    pixels=std::move(next);
    width=w; height=h;
    hotX=MulDiv(icon.xHotspot,w,bitmap.bmWidth);
    hotY=MulDiv(icon.yHotspot,h,bitmap.bmHeight);
    handle=cursor; sourceSize=from; targetSize=to;
    ++revision;
    return true;
}

bool CursorImage::sample(PointerTarget target,RECT picture,DWORD hiddenPid) {
    CURSORINFO cursor{sizeof cursor};
    if (!GetCursorInfo(&cursor) || !(cursor.flags&CURSOR_SHOWING) || !cursor.hCursor) return false;
    const auto point=cursor.ptScreenPos;
    RECT bounds{};
    if (!targetBounds(target,point,hiddenPid,bounds)) return false;
    auto hit=locateClick(point,bounds,false);
    if (!hit) return false;
    Resolution from{bounds.right-bounds.left,bounds.bottom-bounds.top};
    Resolution to{picture.right-picture.left,picture.bottom-picture.top};
    if ((handle!=cursor.hCursor || sourceSize!=from || targetSize!=to) &&
        !load(cursor.hCursor,from,to)) return false;
    left=picture.left+int(hit->x*to.width)-hotX;
    top=picture.top+int(hit->y*to.height)-hotY;
    clip={std::max(picture.left,left&~1L),std::max(picture.top,top&~1L),
          std::min(picture.right,(left+width+1)&~1L),std::min(picture.bottom,(top+height+1)&~1L)};
    return !IsRectEmpty(&clip);
}

void CursorImage::blend(BYTE* nv12,Resolution output) const {
    auto mix=[](BYTE& dst,int src,int alpha,int total) {
        dst=BYTE(((total-alpha)*dst+src+total/2)/total);
    };
    for (int y=clip.top;y<clip.bottom;y+=2) for (int x=clip.left;x<clip.right;x+=2) {
        int u=0,v=0,a=0;
        for (int j=0;j<2;++j) for (int i=0;i<2;++i) {
            int sx=x+i-left,sy=y+j-top;
            if (sx<0 || sx>=width || sy<0 || sy>=height) continue;
            auto p=pixels[sy*width+sx];
            if (!p.a) continue;
            mix(nv12[(y+j)*output.width+x+i],p.y*p.a,p.a,255);
            a+=p.a; u+=p.u*p.a; v+=p.v*p.a;
        }
        if (a) {
            auto uv=nv12+(output.height+y/2)*output.width+x;
            mix(uv[0],u,a,1020);
            mix(uv[1],v,a,1020);
        }
    }
}

bool Clicks::start() {
    // 仅在本次录制期间接收鼠标按下事件。消息窗无桌面图层，不阻断应用正常收取鼠标输入。
    receiver=CreateWindowExW(0,L"STATIC",L"",0,0,0,0,0,HWND_MESSAGE,nullptr,GetModuleHandleW(nullptr),nullptr);
    if (!receiver) return false;
    RAWINPUTDEVICE mouse{1,2,RIDEV_INPUTSINK,receiver};
    if (RegisterRawInputDevices(&mouse,1,sizeof mouse)) return true;
    DestroyWindow(receiver);
    receiver=nullptr;
    return false;
}

void Clicks::stop() {
    if (!receiver) return;
    RAWINPUTDEVICE mouse{1,2,RIDEV_REMOVE,nullptr};
    RegisterRawInputDevices(&mouse,1,sizeof mouse);
    DestroyWindow(receiver);
    receiver=nullptr;
    clear();
}

void Clicks::receive(PointerTarget target,DWORD recorderPid,bool exclude) {
    if (!receiver) return;
    MSG message{};
    // 使用事件产生时的屏幕坐标，不能用下一帧时鼠标已经移到的新位置。
    for (int i=0;i<512 && PeekMessageW(&message,receiver,WM_INPUT,WM_INPUT,PM_REMOVE);++i) {
        RAWINPUT input{};
        UINT size=sizeof input;
        auto bytes=GetRawInputData(reinterpret_cast<HRAWINPUT>(message.lParam),RID_INPUT,
                                   &input,&size,sizeof(RAWINPUTHEADER));
        DefWindowProcW(receiver,WM_INPUT,message.wParam,message.lParam);
        if (bytes==UINT(-1) || input.header.dwType!=RIM_TYPEMOUSE) continue;
        const auto buttons=input.data.mouse.usButtonFlags;
        if (!(buttons&(RI_MOUSE_LEFT_BUTTON_DOWN|RI_MOUSE_RIGHT_BUTTON_DOWN))) continue;
        RECT bounds{};
        if (!targetBounds(target,message.pt,0,bounds)) continue;
        const bool own=target.source.monitor && onRecorder(message.pt,recorderPid);
        if (own && exclude) continue;
        for (auto flag:{RI_MOUSE_LEFT_BUTTON_DOWN,RI_MOUSE_RIGHT_BUTTON_DOWN}) {
            if (!(buttons&flag)) continue;
            if (auto hit=locateClick(message.pt,bounds,flag==RI_MOUSE_RIGHT_BUTTON_DOWN)) {
                hit->onRecorder=own;
                add(*hit);
            }
        }
    }
}

void Clicks::add(Click click) {
    if (count==events.size()) {
        std::move(events.begin()+1,events.end(),events.begin());
        --count;
    }
    events[count++]=click;
}

Ripple rippleAt(const Click& click,RECT picture,int64_t now) {
    float age=std::clamp(float(now-click.start)/duration,0.f,1.f);
    auto w=picture.right-picture.left,h=picture.bottom-picture.top;
    const float scale=std::clamp(std::min(w,h)/1080.f,.7f,2.f);
    const float x=picture.left+click.x*w,y=picture.top+click.y*h;
    const float radius=(9.f+32.f*age*(2.f-age))*scale;
    const float halfWidth=(2.f-.65f*age)*scale;
    float edge=radius+halfWidth+3;
    // 包围盒与画布都按 NV12 的 2×2 色度采样对齐，边缘波纹不能画进黑边。
    RECT rect{std::max(picture.left,LONG(x-edge)&~1L),std::max(picture.top,LONG(y-edge)&~1L),
              std::min(picture.right,(LONG(x+edge)+2)&~1L),std::min(picture.bottom,(LONG(y+edge)+2)&~1L)};
    // BT.709 有限范围，红、蓝分别对应左右键。双圈共享同一个点击热点。
    return {x,y,radius,halfWidth,click.right?101.f:91.f,click.right?201.f:113.f,
            click.right?82.f:222.f,1.f-age*age,rect};
}

std::span<const Ripple> Clicks::frame(RECT picture,int64_t now,bool exclude) {
    size_t live=0;
    for (size_t i=0;i<count;++i) {
        auto event=events[i];
        // 用户点开隐藏开关后，只清掉本软件上的残余波纹，不打断其他窗口的点击。
        if (event.onRecorder && exclude) continue;
        // 从首次真正提交的画面计时，低帧率下也能看见瞬间完成的点击。
        if (!event.start) event.start=now;
        if (now-event.start>=duration) continue;
        events[live]=event;
        waves[live++]=rippleAt(event,picture,now);
    }
    count=live;
    return {waves.data(),live};
}

// 无硬件平面混合能力时只计算小范围的亮度和色度，公式与显卡着色器保持一致。
void blendRipples(BYTE* nv12,Resolution output,std::span<const Ripple> ripples) {
    for (auto& wave:ripples) for (int step:{1,2}) {
        const auto& b=wave.bounds;
        const float width=wave.halfWidth+.5f*step;
        auto clamp=[](float v){return std::clamp(v,0.f,1.f);};
        auto base=step==1?nv12:nv12+output.width*output.height;
        for (int y=b.top;y<b.bottom;y+=step) {
            auto row=base+(y/step)*output.width;
            float dy=y+.5f*step-wave.y;
            for (int x=b.left;x<b.right;x+=step) {
                float dx=x+.5f*step-wave.x,d=std::sqrt(dx*dx+dy*dy);
                float delta=width-std::abs(d-wave.radius);
                float edge=clamp(delta/step);
                float echo=clamp((width*.78f-std::abs(d-wave.radius*.60f))/step);
                float a=std::max({edge,.62f*echo,.10f*clamp((wave.radius-d)/step)});
                // 淡色细边让红、蓝波纹落在同色画面上时仍可辨认。
                float rim=.38f*clamp((delta+1.2f)/step)*(1.f-a);
                auto mix=[=](BYTE& to,float ink) {
                    auto paper=step==1?235.f:128.f;
                    to=BYTE(to+((ink-to)*a+(paper-to)*rim)*wave.opacity+.5f);
                };
                if (step==1) mix(row[x],wave.luma);
                else {mix(row[x],wave.u);mix(row[x+1],wave.v);}
            }
        }
    }
}

#ifdef RECORDER_CLICK_SHADER
bool RippleRenderer::init(ID3D11Device* dev) {
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth=32;
    buffer.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    D3D11_BLEND_DESC alpha{};
    auto& rt=alpha.RenderTarget[0];
    rt.BlendEnable=TRUE;
    rt.SrcBlend=D3D11_BLEND_SRC_ALPHA; rt.DestBlend=D3D11_BLEND_INV_SRC_ALPHA;
    rt.SrcBlendAlpha=D3D11_BLEND_ONE; rt.DestBlendAlpha=D3D11_BLEND_ZERO;
    rt.BlendOp=rt.BlendOpAlpha=D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask=D3D11_COLOR_WRITE_ENABLE_ALL;
    return SUCCEEDED(dev->CreateVertexShader(click_vs,sizeof click_vs,nullptr,&vertex)) &&
           SUCCEEDED(dev->CreatePixelShader(click_ps,sizeof click_ps,nullptr,&pixel)) &&
           SUCCEEDED(dev->CreateBuffer(&buffer,nullptr,&constants)) &&
           SUCCEEDED(dev->CreateBlendState(&alpha,&blend)) &&
           SUCCEEDED(dev->CreateDeferredContext(0,&commands));
}

bool RippleRenderer::upload(ID3D11Device* dev,const CursorImage& cursor) {
    if (sprite && imageRevision==cursor.revision) return true;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width=cursor.width; desc.Height=cursor.height;
    desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
    desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.Usage=D3D11_USAGE_IMMUTABLE;
    desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA src{cursor.pixels.data(),UINT(cursor.width*4),0};
    Ptr<ID3D11Texture2D> image;
    if (FAILED(dev->CreateTexture2D(&desc,&src,&image)) ||
        FAILED(dev->CreateShaderResourceView(image.Get(),nullptr,&sprite))) return false;
    imageRevision=cursor.revision;
    return true;
}
#endif

bool RippleRenderer::draw(ID3D11Device* dev,ID3D11DeviceContext* context,ID3D11Texture2D* base,ID3D11Texture2D* dest,
                          std::span<const Ripple> waves,const CursorImage* cursor) {
#ifdef RECORDER_CLICK_SHADER
    if (unsupported) return false;
    unsupported=true;
    if (!commands && !init(dev)) return false;
    if (cursor && !upload(dev,*cursor)) return false;
    // 分别混合 Y 和 UV 平面，不把整幅画面读回 CPU，也不修改采集或编码器的上下文状态。
    Ptr<ID3D11RenderTargetView> planes[2];
    for (int i=0;i<2;++i) {
        D3D11_RENDER_TARGET_VIEW_DESC view{};
        view.Format=i==0?DXGI_FORMAT_R8_UNORM:DXGI_FORMAT_R8G8_UNORM;
        view.ViewDimension=D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(dev->CreateRenderTargetView(dest,&view,&planes[i]))) return false;
    }
    commands->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commands->VSSetShader(vertex.Get(),nullptr,0);
    commands->PSSetShader(pixel.Get(),nullptr,0);
    if (cursor) commands->PSSetShaderResources(0,1,sprite.GetAddressOf());
    commands->PSSetConstantBuffers(0,1,constants.GetAddressOf());
    commands->OMSetBlendState(blend.Get(),nullptr,UINT_MAX);
    for (int i=0;i<2;++i) {
        commands->OMSetRenderTargets(1,planes[i].GetAddressOf(),nullptr);
        const float step=float(i+1);
        auto drawRect=[&](const RECT& b,const std::array<float,8>& args) {
            D3D11_VIEWPORT box{b.left/step,b.top/step,(b.right-b.left)/step,(b.bottom-b.top)/step,0.f,1.f};
            commands->RSSetViewports(1,&box);
            commands->UpdateSubresource(constants.Get(),0,nullptr,args.data(),0,0);
            commands->Draw(3,0);
        };
        for (const auto& w:waves)
            drawRect(w.bounds,{w.x,w.y,w.radius,w.halfWidth,(i?w.u:w.luma)/255.f,w.v/255.f,w.opacity,step});
        // 波纹在下，指针在上。负步长选择指针纹理，避免遮挡点击热点。
        if (cursor) drawRect(cursor->clip,{float(cursor->left),float(cursor->top),0,0,0,0,0,-step});
    }
    Ptr<ID3D11CommandList> list;
    if (FAILED(commands->FinishCommandList(FALSE,&list))) return false;
    context->CopyResource(dest,base);
    context->ExecuteCommandList(list.Get(),TRUE);
    unsupported=false;
    return true;
#else
    (void)dev; (void)context; (void)base; (void)dest; (void)waves; (void)cursor;
    return false;
#endif
}
}
