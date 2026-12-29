#pragma once
#include "recorder.h"
#include "popup_blend.h"
#include <array>
#include <memory>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

namespace rec {
// 旧版系统每个弹窗独立采集，仅保留当前仍属于目标窗口的画面。
class PopupCapture {
    struct Stream;
    std::array<std::unique_ptr<Stream>,PopupLayout::capacity> streams;
    std::array<PopupLayer,PopupLayout::capacity> images{};
    size_t count{};
public:
    PopupCapture();
    ~PopupCapture();
    bool refresh(const Source& source,const PopupLayout& layout,ID3D11Device* dev,
                 ID3D11DeviceContext* context,
                 const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice& dx,
                 bool drawCursor);
    std::span<const PopupLayer> layers() const { return {images.data(),count}; }
};
}
