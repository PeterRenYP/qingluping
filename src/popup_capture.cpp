#include "popup_capture.h"
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

namespace rec {
using namespace winrt::Windows::Graphics;
using namespace winrt::Windows::Graphics::Capture;
using Microsoft::WRL::ComPtr;
using DxDevice=winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice;
using SurfaceAccess=::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;
constexpr auto popupFormat=winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized;

struct PopupCapture::Stream {
    HWND window{};
    GraphicsCaptureItem item{nullptr};
    Direct3D11CaptureFramePool pool{nullptr};
    GraphicsCaptureSession session{nullptr};
    SizeInt32 size{};
    ComPtr<ID3D11Texture2D> image;
    std::shared_ptr<std::atomic_bool> ended=std::make_shared<std::atomic_bool>(false);
    int64_t retryAt{};

    ~Stream() { close(); }
    void close() noexcept {
        try { if (session) session.Close(); } catch (...) {}
        try { if (pool) pool.Close(); } catch (...) {}
        session=nullptr;
        pool=nullptr;
        item=nullptr;
        image.Reset();
    }

    void start(const DxDevice& dx,bool drawCursor) {
        auto interop=winrt::get_activation_factory<GraphicsCaptureItem,IGraphicsCaptureItemInterop>();
        winrt::check_hresult(interop->CreateForWindow(window,winrt::guid_of<GraphicsCaptureItem>(),
                                                      winrt::put_abi(item)));
        item.Closed([flag=ended](auto&&,auto&&){ *flag=true; });
        size=item.Size();
        pool=Direct3D11CaptureFramePool::CreateFreeThreaded(dx,popupFormat,2,size);
        session=pool.CreateCaptureSession(item);
        // Win10 1909 没有关闭系统指针的接口。各层遵循主采集会话的指针策略。
        if (drawCursor) {
            if (auto cursor=session.try_as<IGraphicsCaptureSession2>())
                cursor.IsCursorCaptureEnabled(false);
        }
        session.StartCapture();
    }

    // 帧池中可能有两张图，取较新的那张。复制到自有纹理后立即归还系统帧。
    bool poll(const DxDevice& dx,ID3D11Device* dev,ID3D11DeviceContext* context,bool drawCursor) {
        if (!session) {
            if (now100ns()<retryAt) return false;
            start(dx,drawCursor);
        }
        auto frame=pool.TryGetNextFrame();
        if (!frame) return false;
        if (auto later=pool.TryGetNextFrame()) {
            frame.Close();
            frame=std::move(later);
        }
        auto current=frame.ContentSize();
        if (current.Width<=0 || current.Height<=0) { frame.Close(); return false; }
        if (current.Width!=size.Width || current.Height!=size.Height) {
            frame.Close();
            image.Reset();
            size=current;
            pool.Recreate(dx,popupFormat,2,size);
            return true;
        }
        ComPtr<ID3D11Texture2D> src;
        winrt::check_hresult(frame.Surface().as<SurfaceAccess>()->GetInterface(IID_PPV_ARGS(&src)));
        D3D11_TEXTURE2D_DESC desc{};
        src->GetDesc(&desc);
        if (desc.Width<UINT(size.Width) || desc.Height<UINT(size.Height)) { frame.Close(); return false; }
        if (!image) {
            desc.Width=size.Width;
            desc.Height=size.Height;
            desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags=0;
            winrt::check_hresult(dev->CreateTexture2D(&desc,nullptr,&image));
        }
        D3D11_BOX box{0,0,0,UINT(size.Width),UINT(size.Height),1};
        context->CopySubresourceRegion(image.Get(),0,0,0,0,src.Get(),0,&box);
        frame.Close();
        return true;
    }
};

PopupCapture::PopupCapture()=default;
PopupCapture::~PopupCapture()=default;

bool PopupCapture::refresh(const Source& source,const PopupLayout& layout,ID3D11Device* dev,
                           ID3D11DeviceContext* context,const DxDevice& dx,bool drawCursor) {
    auto previous=std::move(streams);
    size_t used=0;
    bool changed=false;
    // 窗口枚举从上至下，合成顺序相反，确保子菜单覆盖父菜单。
    for (size_t i=0;i<layout.count;++i) {
        const auto& entry=layout.items[layout.count-1-i];
        auto& stream=streams[i];
        for (auto& old:previous) {
            if (old && old->window==entry.window && !*old->ended) {
                stream=std::move(old);
                break;
            }
        }
        if (!stream) {
            stream=std::make_unique<Stream>();
            stream->window=entry.window;
        }
        try {
            changed|=stream->poll(dx,dev,context,drawCursor);
        } catch (const winrt::hresult_error&) {
            // 菜单可能在创建会话时已消失。该层失败不应中断主窗口录制。
            stream->close();
            stream->retryAt=now100ns()+2500000;
        }
        if (!stream->image || *stream->ended || !isAttachedPopup(source,entry.window)) continue;
        auto& layer=images[used++];
        changed|=layer.image!=stream->image.Get() || layer.left!=entry.left || layer.top!=entry.top;
        layer={stream->image.Get(),entry.left,entry.top};
    }
    changed|=used!=count;
    count=used;
    return changed;
}
}
