#include "video.h"
#include "clicks.h"
#include "popup_capture.h"
#include "platform.h"
#include <d3d11_4.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

namespace rec {
using namespace winrt::Windows::Graphics;
using namespace winrt::Windows::Graphics::Capture;
using DxDevice = winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice;
using DxgiAccess = ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess;
constexpr auto format = winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized;
constexpr auto graphicsError = L"显卡无法处理画面，请更新显卡驱动或缩小录制窗口。";

// 输出视频的尺寸固定。窗口大小变化时按比例缩放并补黑边，避免拉伸或录到周围桌面。
static RECT fit(SizeInt32 src, SizeInt32 out) {
    double ratio = std::min(double(out.Width)/src.Width, double(out.Height)/src.Height);
    // NV12 的色度由 2×2 像素共享，尺寸取最近的偶数，起点也对齐到偶数。
    int w = std::clamp(2*int(src.Width*ratio/2+0.5), 2, out.Width);
    int h = std::clamp(2*int(src.Height*ratio/2+0.5), 2, out.Height);
    int x = ((out.Width - w)/2) & ~1, y = ((out.Height-h)/2) & ~1;
    return {x, y, x+w, y+h};
}

// 帧池满时 Windows 会暂缓投递新帧。及时释放旧帧，低帧率模式也能取得当前画面。
struct LatestFrame {
    std::mutex lock;
    Direct3D11CaptureFrame newest{nullptr};
    HRESULT error = S_OK;
    bool paused{};
    void pause(bool value) {
        std::scoped_lock guard(lock);
        paused=value;
        if (paused && newest) {
            newest.Close();
            newest=nullptr;
        }
    }
    void receive(const Direct3D11CaptureFramePool& frames) noexcept {
        std::scoped_lock guard(lock);
        if (paused) return;
        try {
            auto next = frames.TryGetNextFrame();
            if (next) {
                if (newest) newest.Close();
                newest = std::move(next);
            }
        } catch (const winrt::hresult_error& e) { error = e.code(); }
        catch (...) { error = E_FAIL; }
    }
    Direct3D11CaptureFrame take() {
        std::scoped_lock guard(lock);
        check(error, graphicsError);
        return std::exchange(newest, nullptr);
    }
};

struct Video::Impl {
    Source source;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VideoDevice> videoDevice;
    ComPtr<ID3D11VideoContext> videoContext;
    ComPtr<ID3D11VideoProcessorEnumerator> enumeration;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11Texture2D> nv12, staging;
    ComPtr<IMFMediaBuffer> pixels,gpuBuffer;
    // 保留不含波纹的底图，即便窗口没有推送新帧也能逐帧更新并完全清掉波纹。
    RippleRenderer renderer;
    CursorImage pointer;
    bool drawCursor{},hadRipples{},secondaryWindows{};
    uint64_t compositeRevision{};
    ComPtr<ID3D11Texture2D> decorated;
    ComPtr<IMFMediaBuffer> decoratedPixels,decoratedGpu;
    std::vector<int> columns;
    struct Thumbnail {
        ComPtr<ID3D11VideoProcessorEnumerator> enumeration;
        ComPtr<ID3D11VideoProcessor> processor;
        ComPtr<ID3D11VideoProcessorOutputView> view;
        ComPtr<ID3D11Texture2D> target,readback;
        SizeInt32 size{};
        std::vector<uint32_t> pixels;
        std::vector<int> columns;
        bool fallback{},pending{};
        uint64_t submitted{},published{};
        UINT sequence{};
    } thumb;
    DxDevice dx{nullptr};
    GraphicsCaptureItem item{nullptr};
    Direct3D11CaptureFramePool pool{nullptr};
    GraphicsCaptureSession session{nullptr};
    IGraphicsCaptureSession6 popupSession{nullptr};
    PopupCapture popupCapture;
    PopupBlend popupBlend;
    ComPtr<ID3D11Texture2D> cleanWindow,withPopups;
    bool trackingPopups{};
    int64_t nextPopupCheck{};
    std::shared_ptr<std::atomic_bool> ended = std::make_shared<std::atomic_bool>(false);
    winrt::event_token closedToken{}, frameToken{};
    std::shared_ptr<LatestFrame> newest = std::make_shared<LatestFrame>();
    SizeInt32 input{}, output{},captured{};
    int64_t capturedAt{};
    bool accelerated = true;
    int fps{};
    uint64_t revision{};
    UINT sequence{};

    void init(const Source& target, const Impl* previous, std::optional<Resolution> request,int rate) {
        source = target;
        fps=previous?previous->fps:std::clamp(rate,1,240);
        if (!windowsFeatures().capture())
            throw Failure{L"录制画面需要 Windows 10 1903 或更新版本。",S_OK};
        if (!GraphicsCaptureSession::IsSupported())
            throw Failure{L"当前系统未启用屏幕捕获，请检查系统组件和录屏权限。", S_OK};
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        if (previous) {
            // 切换期间两条采集管线短暂并存。共享设备和受保护的上下文，各自持有帧池、处理器和纹理。
            dev = previous->dev;
            context = previous->context;
            accelerated = previous->accelerated;
        }
        HRESULT hr = dev ? S_OK : D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                    nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &context);
        if (FAILED(hr)) {
            // 部分旧驱动可以硬件捕获，但拒绝 VIDEO_SUPPORT；保留硬件设备，单独回退颜色转换。
            hr=D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                nullptr,0,D3D11_SDK_VERSION,&dev,nullptr,&context);
        }
        if (FAILED(hr)) {
            check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                    nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &context), graphicsError);
            accelerated = false;
        }
        ComPtr<ID3D11Multithread> threads;
        if (SUCCEEDED(context.As(&threads))) threads->SetMultithreadProtected(TRUE);
        ComPtr<IDXGIDevice> device;
        check(dev.As(&device), graphicsError);
        winrt::com_ptr<IInspectable> inspect;
        check(CreateDirect3D11DeviceFromDXGIDevice(device.Get(), inspect.put()), graphicsError);
        dx = inspect.as<DxDevice>();
        auto interop = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        auto iid = winrt::guid_of<GraphicsCaptureItem>();
        if (target.window) {
            DWORD pid{};
            GetWindowThreadProcessId(target.window, &pid);
            if (!pid || pid != target.pid) throw Failure{L"录制窗口已关闭，请重新选择。", S_OK};
            if (IsIconic(target.window)) throw Failure{L"请先还原要录制的窗口。", S_OK};
            check(interop->CreateForWindow(target.window, iid, winrt::put_abi(item)),
                  L"无法捕获这个窗口，请检查窗口状态和权限。");
        } else {
            if (!target.monitor) throw Failure{L"请先选择录制画面。", S_OK};
            check(interop->CreateForMonitor(target.monitor, iid, winrt::put_abi(item)),
                  L"无法捕获显示器，请重新选择。");
        }
        input = item.Size();
        if (input.Width < 2 || input.Height < 2) throw Failure{L"窗口过小，请先还原窗口。", S_OK};
        if (previous && !request) {
            // 只换画面时不能更改当前 MP4 的编码尺寸，包括切换到分辨率较低的显示器。
            output = previous->output;
        } else {
            // 用系统报告的实际采集尺寸计算输出，不能依赖打开选择器时的旧窗口尺寸。
            auto size = resolveOutput(request.value_or(Resolution{}),
                {input.Width,input.Height}, displayLimit(target));
            output = {size.width,size.height};
        }
        closedToken = item.Closed([flag=ended](auto&&,auto&&){ *flag = true; });
        pool = Direct3D11CaptureFramePool::CreateFreeThreaded(dx, format, 3, input);
        frameToken = pool.FrameArrived([frames=newest](auto const& sender, auto const&) {
            frames->receive(sender);
        });
        session = pool.CreateCaptureSession(item);
        // 优先由系统合成。兼容测试构建可在新系统上强制走分窗口采集。
#ifndef RECORDER_FORCE_LEGACY_POPUPS
        if (target.window) popupSession=session.try_as<IGraphicsCaptureSession6>();
#endif
        // 部分系统即使开启原生指针，窗口录制也拿不到箭头。
        // 确认系统指针图层已关闭后再自行合成，旧版保留原生行为，避免双指针。
        if (auto cursor=session.try_as<IGraphicsCaptureSession2>()) {
            try {
                cursor.IsCursorCaptureEnabled(false);
                drawCursor=!cursor.IsCursorCaptureEnabled();
            }
            catch (const winrt::hresult_error&) {}
        }
        if (auto fast = session.try_as<IGraphicsCaptureSession5>()) {
            // 给显示器刷新和调度留余量，避免低帧率录制时仍以最高频率投递帧。
            try { fast.MinUpdateInterval(std::chrono::microseconds(std::min(100000,800000/fps))); }
            catch (const winrt::hresult_error&) {}
        }
        session.StartCapture();
    }

    ~Impl() {
        if (pool && frameToken.value) pool.FrameArrived(frameToken);
        if (item && closedToken.value) item.Closed(closedToken);
        try { newest->pause(true); } catch (...) {}
        try { if (session) session.Close(); } catch (...) {}
        try { if (pool) pool.Close(); } catch (...) {}
    }

    ComPtr<ID3D11Texture2D> texture(SizeInt32 size, DXGI_FORMAT type, bool cpu) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = size.Width;
        desc.Height = size.Height;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = type;
        desc.Usage = cpu ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT;
        desc.BindFlags = cpu ? 0 : D3D11_BIND_RENDER_TARGET;
        desc.CPUAccessFlags = cpu ? D3D11_CPU_ACCESS_READ : 0;
        ComPtr<ID3D11Texture2D> res;
        check(dev->CreateTexture2D(&desc, nullptr, &res), graphicsError);
        return res;
    }

    void setupProcessor() {
        check(dev.As(&videoDevice), graphicsError);
        check(context.As(&videoContext), graphicsError);
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC spec{};
        spec.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        spec.InputFrameRate = spec.OutputFrameRate = {60,1};
        spec.InputWidth = input.Width;
        spec.InputHeight = input.Height;
        spec.OutputWidth = output.Width;
        spec.OutputHeight = output.Height;
        spec.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        check(videoDevice->CreateVideoProcessorEnumerator(&spec, &enumeration), graphicsError);
        check(videoDevice->CreateVideoProcessor(enumeration.Get(), 0, &processor), graphicsError);
        auto p = processor.Get();
        videoContext->VideoProcessorSetStreamFrameFormat(p, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        videoContext->VideoProcessorSetStreamAutoProcessingMode(p, 0, FALSE);
        RECT src{0,0,input.Width,input.Height}, dest = fit(input,output);
        RECT canvas{0,0,output.Width,output.Height};
        // 整个编码画布都要写入，内容矩形以外由处理器明确填黑。
        videoContext->VideoProcessorSetOutputTargetRect(p, TRUE, &canvas);
        videoContext->VideoProcessorSetStreamSourceRect(p, 0, TRUE, &src);
        videoContext->VideoProcessorSetStreamDestRect(p, 0, TRUE, &dest);
        D3D11_VIDEO_COLOR bg{};
        bg.RGBA.A = 1.0f;
        videoContext->VideoProcessorSetOutputBackgroundColor(p, FALSE, &bg);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE color{};
        color.YCbCr_Matrix = 1; // BT.709
        color.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        videoContext->VideoProcessorSetStreamColorSpace(p, 0, &color);
        color.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        videoContext->VideoProcessorSetOutputColorSpace(p, &color);
    }

    void convertGpu(ID3D11Texture2D* src) {
        if (!processor) setupProcessor();
        // 从未交给编码器的纹理（软件编码回读）可安全复用；送入异步编码器的帧保持独立。
        auto dest = nv12 && !gpuBuffer ? nv12 : texture(output, DXGI_FORMAT_NV12, false);
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc{};
        inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc{};
        outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorInputView> srcView;
        ComPtr<ID3D11VideoProcessorOutputView> destView;
        check(videoDevice->CreateVideoProcessorInputView(src, enumeration.Get(), &inputDesc, &srcView), graphicsError);
        check(videoDevice->CreateVideoProcessorOutputView(dest.Get(), enumeration.Get(), &outputDesc, &destView), graphicsError);
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = srcView.Get();
        check(videoContext->VideoProcessorBlt(processor.Get(), destView.Get(), sequence++, 1, &stream), graphicsError);
        gpuBuffer.Reset();
        nv12 = std::move(dest);
    }

    // 不支持视频处理器的显卡使用软件路径。按 2×2 像素计算共享的色度分量。
    void convertCpu(const D3D11_MAPPED_SUBRESOURCE& map, BYTE* dst) {
        if (!map.pData || !dst || map.RowPitch<UINT(input.Width)*4) throw Failure{graphicsError,E_POINTER};
        auto rect = fit(input,output);
        int w = output.Width;
        BYTE* uv = dst + w*output.Height;
        if (rect.left || rect.top || rect.right!=w || rect.bottom!=output.Height) {
            std::memset(dst, 16, w*output.Height);
            std::memset(uv, 128, w*output.Height/2);
        }
        if (columns.empty()) {
            columns.resize(rect.right);
            for (int x=rect.left; x<rect.right; ++x)
                columns[x] = 4*((x-rect.left)*input.Width/(rect.right-rect.left));
        }
        for (int y=rect.top; y<rect.bottom; y+=2) {
            const int top=(y-rect.top)*input.Height/(rect.bottom-rect.top);
            const int bottom=(y+1-rect.top)*input.Height/(rect.bottom-rect.top);
            auto base=static_cast<const BYTE*>(map.pData);
            const BYTE* row[]{base+map.RowPitch*top,base+map.RowPitch*bottom};
            for (int x=rect.left; x<rect.right; x+=2) {
                int r=0,g=0,b=0;
                for (int i=0;i<2;++i) for (int j=0;j<2;++j) {
                    auto px = row[i] + columns[x+j];
                    dst[(y+i)*w+x+j] = BYTE(16+((47*px[2]+157*px[1]+16*px[0]+128)>>8));
                    r+=px[2]; g+=px[1]; b+=px[0];
                }
                uv[y/2*w+x] = BYTE(128+((-26*r-87*g+113*b+512)>>10));
                uv[y/2*w+x+1] = BYTE(128+((112*r-102*g-10*b+512)>>10));
            }
        }
    }

    ComPtr<IMFMediaBuffer> download(ID3D11Texture2D* image, bool converted) {
        if (!staging) staging = texture(converted ? output : input,
            converted ? DXGI_FORMAT_NV12 : DXGI_FORMAT_B8G8R8A8_UNORM, true);
        if (converted) context->CopyResource(staging.Get(), image);
        else {
            // 某些驱动返回的纹理带有额外对齐区域，软件路径只复制实际画面。
            D3D11_BOX box{0,0,0,UINT(input.Width),UINT(input.Height),1};
            context->CopySubresourceRegion(staging.Get(),0,0,0,0,image,0,&box);
        }
        DWORD length = output.Width*output.Height*3/2;
        ComPtr<IMFMediaBuffer> temp;
        check(MFCreateMemoryBuffer(length, &temp), graphicsError);
        BYTE* bytes{};
        check(temp->Lock(&bytes, nullptr, nullptr), graphicsError);
        D3D11_MAPPED_SUBRESOURCE map{};
        auto hr=context->Map(staging.Get(),0,D3D11_MAP_READ,0,&map);
        if (FAILED(hr)) { temp->Unlock(); check(hr,graphicsError); }
        try {
            if (converted) {
                if (!map.pData || !bytes || map.RowPitch<UINT(output.Width)) throw Failure{graphicsError,E_POINTER};
                if (map.RowPitch==UINT(output.Width)) std::memcpy(bytes,map.pData,length);
                else for (int y=0;y<output.Height*3/2;++y)
                    std::memcpy(bytes+y*output.Width, static_cast<BYTE*>(map.pData)+y*map.RowPitch,output.Width);
            } else convertCpu(map,bytes);
        } catch (...) { context->Unmap(staging.Get(),0); temp->Unlock(); throw; }
        context->Unmap(staging.Get(),0);
        check(temp->Unlock(),graphicsError);
        check(temp->SetCurrentLength(length),graphicsError);
        return temp;
    }

    ID3D11Texture2D* currentTexture() const {
        return decorated?decorated.Get():nv12.Get();
    }

    void compose(Clicks& clicks,DWORD hiddenPid) {
        if (!captured.Width) return;
        auto picture=fit(captured,output);
        auto waves=clicks.frame(picture,now100ns(),hiddenPid!=0);
        const auto before=pointer.revision;
        const int x=pointer.left,y=pointer.top;
        const auto cursor=drawCursor && pointer.sample({source,secondaryWindows},picture,hiddenPid)?&pointer:nullptr;
        const bool overlay=decorated || decoratedPixels;
        // 静态窗口既没有新帧、波纹，指针也未移动时，继续复用上一张合成结果。
        if (cursor && overlay && waves.empty() && !hadRipples && compositeRevision==revision &&
            x==pointer.left && y==pointer.top && before==pointer.revision) return;
        hadRipples=!waves.empty();
        decorated.Reset();
        decoratedPixels.Reset();
        decoratedGpu.Reset();
        if (overlay || cursor || hadRipples) ++revision;
        if (!cursor && !hadRipples) return;
        compositeRevision=revision;
        ComPtr<ID3D11Texture2D> target;
        if (accelerated) {
            target=texture(output,DXGI_FORMAT_NV12,false);
            if (renderer.draw(dev.Get(),context.Get(),nv12.Get(),target.Get(),waves,cursor)) {
                decorated=std::move(target);
                return;
            }
        }
        // 避免改写已送给异步编码器的缓冲。旧显卡用软件合成后仍可交回硬件编码。
        ComPtr<IMFMediaBuffer> copy;
        const DWORD length=output.Width*output.Height*3/2;
        if (accelerated) copy=download(nv12.Get(),true);
        else {
            check(MFCreateMemoryBuffer(length,&copy),graphicsError);
            check(copy->SetCurrentLength(length),graphicsError);
        }
        BYTE* data{};
        check(copy->Lock(&data,nullptr,nullptr),graphicsError);
        if (!accelerated) {
            BYTE* clean{};
            auto hr=pixels->Lock(&clean,nullptr,nullptr);
            if (FAILED(hr)) {copy->Unlock();check(hr,graphicsError);}
            std::memcpy(data,clean,length);
            pixels->Unlock();
        }
        blendRipples(data,{output.Width,output.Height},waves);
        if (cursor) cursor->blend(data,{output.Width,output.Height});
        if (target) context->UpdateSubresource(target.Get(),0,nullptr,data,output.Width,length);
        check(copy->Unlock(),graphicsError);
        decorated=std::move(target);
        decoratedPixels=std::move(copy);
    }

    // 在显卡上先缩小 NV12 再回读 BGRA，避免每次预览下载整张高清画布。
    void queuePreview() {
        auto& t=thumb;
        if (!t.processor) {
            D3D11_VIDEO_PROCESSOR_CONTENT_DESC spec{};
            spec.InputFrameFormat=D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
            spec.InputFrameRate=spec.OutputFrameRate={12,1};
            spec.InputWidth=output.Width; spec.InputHeight=output.Height;
            spec.OutputWidth=t.size.Width; spec.OutputHeight=t.size.Height;
            spec.Usage=D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
            check(videoDevice->CreateVideoProcessorEnumerator(&spec,&t.enumeration),graphicsError);
            check(videoDevice->CreateVideoProcessor(t.enumeration.Get(),0,&t.processor),graphicsError);
            auto p=t.processor.Get();
            videoContext->VideoProcessorSetStreamFrameFormat(p,0,D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
            videoContext->VideoProcessorSetStreamAutoProcessingMode(p,0,FALSE);
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE color{};
            color.YCbCr_Matrix=1;
            color.Nominal_Range=D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            videoContext->VideoProcessorSetStreamColorSpace(p,0,&color);
            color.Nominal_Range=D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            videoContext->VideoProcessorSetOutputColorSpace(p,&color);
            t.target=texture(t.size,DXGI_FORMAT_B8G8R8A8_UNORM,false);
            t.readback=texture(t.size,DXGI_FORMAT_B8G8R8A8_UNORM,true);
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC desc{};
            desc.ViewDimension=D3D11_VPOV_DIMENSION_TEXTURE2D;
            check(videoDevice->CreateVideoProcessorOutputView(t.target.Get(),t.enumeration.Get(),&desc,&t.view),graphicsError);
        }
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
        desc.ViewDimension=D3D11_VPIV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorInputView> view;
        check(videoDevice->CreateVideoProcessorInputView(currentTexture(),t.enumeration.Get(),&desc,&view),graphicsError);
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable=TRUE;
        stream.pInputSurface=view.Get();
        check(videoContext->VideoProcessorBlt(t.processor.Get(),t.view.Get(),t.sequence++,1,&stream),graphicsError);
        context->CopyResource(t.readback.Get(),t.target.Get());
    }

    bool preview(PreviewSink& frame) {
        auto& t=thumb;
        if (!frame.wanted() || !revision || (t.published==revision && !t.pending)) return true;
        if (!t.size.Width) {
            const double ratio=std::min({1.,640./output.Width,360./output.Height});
            t.size={std::max(2,int(output.Width*ratio)&~1),std::max(2,int(output.Height*ratio)&~1)};
            t.columns.resize(t.size.Width);
            for (int x=0;x<t.size.Width;++x) t.columns[x]=x*output.Width/t.size.Width;
        }
        const int w=t.size.Width,h=t.size.Height;
        t.pixels.resize(w*h);
        auto cpu=(decorated || decoratedPixels)?decoratedPixels.Get():pixels.Get();
        if (!t.pending && !cpu) {
            if (!t.fallback) {
                try { queuePreview(); }
                catch (const Failure&) {
                    t.fallback=true;
                    t.processor.Reset(); t.target.Reset(); t.view.Reset(); t.readback.Reset();
                }
            }
            if (t.fallback) {
                if (!t.readback) t.readback=texture(output,DXGI_FORMAT_NV12,true);
                context->CopyResource(t.readback.Get(),currentTexture());
            }
            t.pending=true;
            t.submitted=revision;
            return false;
        }

        D3D11_MAPPED_SUBRESOURCE map{};
        if (t.pending) {
            HRESULT hr=context->Map(t.readback.Get(),0,D3D11_MAP_READ,D3D11_MAP_FLAG_DO_NOT_WAIT,&map);
            if (hr==DXGI_ERROR_WAS_STILL_DRAWING) return false;
            if (FAILED(hr)) { t.pending=false; return true; }
        } else {
            BYTE* bytes{};
            if (!cpu || FAILED(cpu->Lock(&bytes,nullptr,nullptr))) return true;
            map.pData=bytes;
            map.RowPitch=output.Width;
            t.submitted=revision;
        }
        auto bytes=static_cast<const BYTE*>(map.pData);
        if (t.pending && !t.fallback) {
            for (int y=0;y<h;++y)
                std::memcpy(t.pixels.data()+y*w,bytes+y*map.RowPitch,w*4);
        } else {
            // 缺少视频处理器的老显卡沿用 CPU 缩略图转换，横坐标按固定画布缓存。
            auto channel=[](int v){return uint32_t(std::clamp((v+128)>>8,0,255));};
            for (int y=0;y<h;++y) {
                int sy=y*output.Height/h;
                auto luma=bytes+sy*map.RowPitch;
                auto uv=bytes+(output.Height+sy/2)*map.RowPitch;
                for (int x=0;x<w;++x) {
                    int sx=t.columns[x];
                    int c=298*(int(luma[sx])-16);
                    int u=int(uv[sx&~1])-128,v=int(uv[sx|1])-128;
                    t.pixels[y*w+x]=0xff000000u | (channel(c+459*v)<<16) |
                        (channel(c-55*u-136*v)<<8) | channel(c+541*u);
                }
            }
        }
        if (t.pending) context->Unmap(t.readback.Get(),0);
        else cpu->Unlock();
        t.pending=false;
        // 界面忙时跳过这一帧预览，不能让绘制线程拖慢编码。
        if (frame.publish(w,h,t.pixels)) t.published=t.submitted;
        return true;
    }

    // 尺寸或采集模式变化时丢弃队列中的旧帧，再让系统投递新的主窗口底图。
    void resetPool() {
        newest->pause(true);
        pool.Recreate(dx,format,3,input);
        newest->pause(false);
    }

    // 静态窗口打开菜单时，主窗口未必有新帧，弹窗要单独检查。
    bool updatePopups() {
        if (!source.window) return false;
        const auto now=now100ns();
        if (!trackingPopups && now<nextPopupCheck) return false;
        nextPopupCheck=now+150000; // 未显示弹窗时最多约每 15 毫秒检查一次。
        auto layout=capturePopups(source);
        trackingPopups=layout.count!=0;
        if (popupSession) {
            const bool wanted=trackingPopups && !layout.conflict;
            if (wanted==secondaryWindows) return false;
            try {
                popupSession.IncludeSecondaryWindows(wanted);
                secondaryWindows=wanted;
                if (!wanted) {
                    if (auto old=newest->take()) old.Close();
                }
                return false;
            } catch (const winrt::hresult_error&) {
                if (!wanted) throw Failure{L"无法停止附属窗口采集，已停止录制。",S_OK};
                popupSession=nullptr;
                resetPool();
            }
        }
        auto changed=popupCapture.refresh(source,layout,dev.Get(),context.Get(),dx,drawCursor);
        secondaryWindows=!popupCapture.layers().empty();
        return changed;
    }

    bool readWindow(Direct3D11CaptureFrame& frame,ComPtr<ID3D11Texture2D>& src) {
        auto size = frame.ContentSize();
        if (size.Width < 2 || size.Height < 2) { frame.Close(); return false; }
        if (size.Width != input.Width || size.Height != input.Height) {
            frame.Close();
            // 缩放时丢弃并发到达的旧尺寸帧，不能把旧纹理按新尺寸映射。
            input = size;
            columns.clear();
            processor.Reset();
            enumeration.Reset();
            staging.Reset();
            cleanWindow.Reset();
            withPopups.Reset();
            resetPool();
            return false;
        }
        auto surface = frame.Surface().as<DxgiAccess>();
        check(surface->GetInterface(IID_PPV_ARGS(&src)), graphicsError);
        D3D11_TEXTURE2D_DESC desc{};
        src->GetDesc(&desc);
        if (desc.Width<UINT(input.Width) || desc.Height<UINT(input.Height)) {
            frame.Close();
            return false;
        }
        capturedAt=frame.SystemRelativeTime().count();
        if (capturedAt<=0) capturedAt=now100ns();
        return true;
    }

    bool update() {
        const bool popupChanged=updatePopups();
        auto frame=newest->take();
        ComPtr<ID3D11Texture2D> src;
        if (frame) {
            if (!readWindow(frame,src)) return false;
        } else if (!popupChanged || !cleanWindow) return false;

        // 静止的主窗口不一定送出新帧。始终从干净底图开始，弹窗关闭后不留残影。
        if (source.window && !popupSession) {
            if (frame) {
                if (!cleanWindow) cleanWindow=texture(input,DXGI_FORMAT_B8G8R8A8_UNORM,false);
                D3D11_BOX box{0,0,0,UINT(input.Width),UINT(input.Height),1};
                context->CopySubresourceRegion(cleanWindow.Get(),0,0,0,0,src.Get(),0,&box);
            }
            src=cleanWindow;
            // 静态画面关闭最后一层时也刷新合成纹理，避免视频处理器复用上一层的输出。
            if (secondaryWindows || (popupChanged && withPopups)) {
                if (!withPopups) withPopups=texture(input,DXGI_FORMAT_B8G8R8A8_UNORM,false);
                popupBlend.draw(dev.Get(),context.Get(),src.Get(),withPopups.Get(),popupCapture.layers());
                src=withPopups;
            }
        }
        pixels.Reset();
        if (accelerated) {
            try { convertGpu(src.Get()); }
            catch (const Failure&) { accelerated = false; staging.Reset(); nv12.Reset(); gpuBuffer.Reset(); }
        }
        if (!accelerated) pixels=download(src.Get(),false);
        if (frame) frame.Close();
        captured=input;
        ++revision;
        return true;
    }
};

Video::Video(const Source& src, const Video* previous, std::optional<Resolution> request,int fps)
    : state(std::make_unique<Impl>()) {
    state->init(src, previous ? previous->state.get() : nullptr, request,fps);
}
Video::~Video() = default;
Resolution Video::inputSize() const { return {state->input.Width,state->input.Height}; }
int Video::width() const { return state->output.Width; }
int Video::height() const { return state->output.Height; }
PointerTarget Video::pointerTarget() const { return {state->source,state->secondaryWindows}; }
bool Video::closed() const {
    if (*state->ended) return true;
    if (state->source.window) {
        DWORD pid{};
        GetWindowThreadProcessId(state->source.window,&pid);
        return !pid || pid != state->source.pid;
    }
    MONITORINFO info{sizeof info};
    return !GetMonitorInfoW(state->source.monitor,&info);
}
bool Video::update() { return state->update(); }
bool Video::compose(Clicks& clicks,const Progress& progress) noexcept {
    // 指针、波纹和底图使用同一个可见性边界，避免恢复时在旧帧上短暂露出光标。
    const auto hiddenPid=state->capturedAt<progress.controlsVisibleFrom?progress.recorderPid:0;
    try { state->compose(clicks,hiddenPid); return true; }
    catch (...) {
        state->decorated.Reset();
        state->decoratedPixels.Reset();
        state->decoratedGpu.Reset();
        return false;
    }
}
ID3D11Device* Video::device() const { return state->dev.Get(); }
bool Video::gpuFrames() const { return state->accelerated; }
void Video::pausePreview() noexcept {
    // 暂停时丢弃尚未完成的读回。恢复后即使录制源完全静止，也重新发布一张当前底图。
    state->thumb.pending=false;
    state->thumb.published=0;
}
bool Video::preview(PreviewSink& frame) noexcept {
    // 预览分配或驱动失败不应中断正在写入的录像。
    try { return state->preview(frame); }
    catch (...) { return true; }
}

ComPtr<IMFMediaBuffer> Video::buffer(bool useGpu) {
    if (useGpu && state->accelerated) {
        auto& cache=state->decorated?state->decoratedGpu:state->gpuBuffer;
        if (cache) return cache;
        ComPtr<IMFMediaBuffer> result;
        check(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), state->currentTexture(), 0, FALSE, &result),
            graphicsError);
        check(result->SetCurrentLength(width()*height()*3/2), graphicsError);
        cache=result;
        return result;
    }
    if (state->decorated && !state->decoratedPixels)
        state->decoratedPixels=state->download(state->decorated.Get(),true);
    if (state->decoratedPixels) return state->decoratedPixels;
    if (!state->pixels) state->pixels=state->download(state->nv12.Get(), true);
    return state->pixels;
}
}
