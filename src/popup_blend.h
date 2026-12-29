#pragma once
#include <d3d11.h>
#include <wrl/client.h>
#include <span>

namespace rec {
// 偏移相对主窗口的采集原点，弹窗越过左上边界时可以为负数。
struct PopupLayer {
    ID3D11Texture2D* image;
    LONG left,top;
};

class PopupBlend {
    template<class T> using Ptr=Microsoft::WRL::ComPtr<T>;
    Ptr<ID3D11DeviceContext> commands;
    Ptr<ID3D11VertexShader> vertex;
    Ptr<ID3D11PixelShader> pixel;
    Ptr<ID3D11BlendState> blend;
    Ptr<ID3D11Buffer> constants;
    bool unsupported{};
    bool init(ID3D11Device* dev);
public:
    // 先还原主窗口底图，再将各层由下向上叠加到编码前的 BGRA 画面。
    void draw(ID3D11Device* dev,ID3D11DeviceContext* context,ID3D11Texture2D* base,
              ID3D11Texture2D* dest,std::span<const PopupLayer> layers);
};
}
