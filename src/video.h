#pragma once
#include "recorder.h"
#include <memory>
#include <wrl/client.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>

namespace rec {
class Clicks;
struct PointerTarget;
using Microsoft::WRL::ComPtr;
class Video {
    struct Impl;
    std::unique_ptr<Impl> state;
public:
    // 不传 request 表示切换画面时保持原输出，显式传入 Resolution{} 表示跟随新采集源。
    explicit Video(const Source& src, const Video* previous = nullptr,
                   std::optional<Resolution> request = std::nullopt,int fps=60);
    ~Video();
    Resolution inputSize() const;
    int width() const;
    int height() const;
    bool closed() const;
    PointerTarget pointerTarget() const;
    bool update();
    bool compose(Clicks& clicks,const Progress& progress) noexcept;
    ID3D11Device* device() const;
    bool gpuFrames() const;
    // 返回 false 表示缩略图正在由显卡生成，稍后重试即可。
    bool preview(PreviewSink& frame) noexcept;
    void pausePreview() noexcept;
    ComPtr<IMFMediaBuffer> buffer(bool useGpu);
};
}
