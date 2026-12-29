#pragma once
#include "recorder.h"
#include <array>
#include <span>
#include <wrl/client.h>
#include <d3d11.h>

namespace rec {
// 位置相对于录制内容，缩放、黑边、跨屏时统一在合成前转换为输出像素。
struct Click {
    float x{},y{};
    bool right{};
    int64_t start{};
    bool onRecorder{};
};
struct Ripple {
    float x,y,radius,halfWidth;
    float luma,u,v,opacity;
    RECT bounds;
};
std::optional<Click> locateClick(POINT point,RECT bounds,bool right);
Ripple rippleAt(const Click& click,RECT picture,int64_t now);
void blendRipples(BYTE* nv12,Resolution output,std::span<const Ripple> ripples);

// 按当前采集会话实际启用的范围判断鼠标位置，切换来源时与画面同步更新。
struct PointerTarget {
    const Source& source;
    bool secondaryWindows;
};

// 同一份真实系统指针供硬件和软件路径使用。只在指针形状或录制比例变化时重新取图。
struct CursorImage {
    struct Pixel { BYTE y,u,v,a; };
    std::vector<Pixel> pixels;
    HCURSOR handle{};
    int width{},height{},hotX{},hotY{},left{},top{};
    RECT clip{};
    uint64_t revision{};
    bool sample(PointerTarget target,RECT picture,DWORD hiddenPid);
    void blend(BYTE* nv12,Resolution output) const;
private:
    Resolution sourceSize{},targetSize{};
    bool load(HCURSOR cursor,Resolution from,Resolution to);
};

class Clicks {
    HWND receiver{};
    std::array<Click,24> events{};
    std::array<Ripple,24> waves{};
    size_t count{};
public:
    Clicks()=default;
    Clicks(const Clicks&)=delete;
    Clicks& operator=(const Clicks&)=delete;
    ~Clicks() {stop();}
    bool start();
    void stop();
    void clear() {count=0;}
    void receive(PointerTarget target,DWORD recorderPid,bool exclude);
    void add(Click click);
    std::span<const Ripple> frame(RECT picture,int64_t now,bool exclude=false);
};

class RippleRenderer {
    template<class T> using Ptr=Microsoft::WRL::ComPtr<T>;
    Ptr<ID3D11DeviceContext> commands;
    Ptr<ID3D11VertexShader> vertex;
    Ptr<ID3D11PixelShader> pixel;
    Ptr<ID3D11BlendState> blend;
    Ptr<ID3D11Buffer> constants;
    Ptr<ID3D11ShaderResourceView> sprite;
    uint64_t imageRevision{};
    bool unsupported{};
    bool init(ID3D11Device* dev);
    bool upload(ID3D11Device* dev,const CursorImage& cursor);
public:
    bool draw(ID3D11Device* dev,ID3D11DeviceContext* context,ID3D11Texture2D* base,ID3D11Texture2D* dest,
              std::span<const Ripple> waves,const CursorImage* cursor);
};
}
