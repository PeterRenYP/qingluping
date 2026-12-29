#include "popup_blend.h"
#include <algorithm>
#ifdef RECORDER_CLICK_SHADER
#include "click_vs.h"
#include "popup_ps.h"
#endif

namespace rec {
bool PopupBlend::init(ID3D11Device* dev) {
#ifdef RECORDER_CLICK_SHADER
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth=16;
    buffer.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    // 窗口纹理已预乘 alpha，再乘一次会导致菜单圆角和阴影变黑。
    D3D11_BLEND_DESC alpha{};
    auto& rt=alpha.RenderTarget[0];
    rt.BlendEnable=TRUE;
    rt.SrcBlend=rt.SrcBlendAlpha=D3D11_BLEND_ONE;
    rt.DestBlend=rt.DestBlendAlpha=D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOp=rt.BlendOpAlpha=D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask=D3D11_COLOR_WRITE_ENABLE_ALL;
    return SUCCEEDED(dev->CreateVertexShader(click_vs,sizeof click_vs,nullptr,&vertex)) &&
           SUCCEEDED(dev->CreatePixelShader(popup_ps,sizeof popup_ps,nullptr,&pixel)) &&
           SUCCEEDED(dev->CreateBuffer(&buffer,nullptr,&constants)) &&
           SUCCEEDED(dev->CreateBlendState(&alpha,&blend)) &&
           SUCCEEDED(dev->CreateDeferredContext(0,&commands));
#else
    (void)dev;
    return false;
#endif
}

void PopupBlend::draw(ID3D11Device* dev,ID3D11DeviceContext* context,ID3D11Texture2D* base,
                      ID3D11Texture2D* dest,std::span<const PopupLayer> layers) {
    D3D11_TEXTURE2D_DESC canvas{};
    dest->GetDesc(&canvas);
    D3D11_BOX area{0,0,0,canvas.Width,canvas.Height,1};
    context->CopySubresourceRegion(dest,0,0,0,0,base,0,&area);
    if (layers.empty()) return;
    if (!unsupported && !commands) unsupported=!init(dev);
    Ptr<ID3D11RenderTargetView> target;
    if (!unsupported && SUCCEEDED(dev->CreateRenderTargetView(dest,nullptr,&target))) {
        commands->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        commands->VSSetShader(vertex.Get(),nullptr,0);
        commands->PSSetShader(pixel.Get(),nullptr,0);
        commands->PSSetConstantBuffers(0,1,constants.GetAddressOf());
        commands->OMSetBlendState(blend.Get(),nullptr,UINT_MAX);
        commands->OMSetRenderTargets(1,target.GetAddressOf(),nullptr);
    }

    // 两条路径共用同一份裁剪坐标；无着色器的旧设备直接在显卡内拷贝可见区域。
    auto render=[&](bool shader) {
        for (const auto& layer:layers) {
            D3D11_TEXTURE2D_DESC src{};
            layer.image->GetDesc(&src);
            const LONG x=layer.left,y=layer.top;
            if (x>=LONG(canvas.Width) || y>=LONG(canvas.Height) ||
                x<=-LONG(src.Width) || y<=-LONG(src.Height)) continue;
            const LONG left=std::max(0L,x),top=std::max(0L,y);
            const LONG right=std::min(LONG(canvas.Width),x+LONG(src.Width));
            const LONG bottom=std::min(LONG(canvas.Height),y+LONG(src.Height));
            if (shader) {
                Ptr<ID3D11ShaderResourceView> view;
                if (FAILED(dev->CreateShaderResourceView(layer.image,nullptr,&view))) return false;
                D3D11_VIEWPORT box{float(left),float(top),float(right-left),float(bottom-top),0,1};
                LONG origin[4]{x,y};
                commands->RSSetViewports(1,&box);
                commands->UpdateSubresource(constants.Get(),0,nullptr,origin,0,0);
                commands->PSSetShaderResources(0,1,view.GetAddressOf());
                commands->Draw(3,0);
            } else {
                D3D11_BOX box{UINT(left-x),UINT(top-y),0,UINT(right-x),UINT(bottom-y),1};
                context->CopySubresourceRegion(dest,0,UINT(left),UINT(top),0,layer.image,0,&box);
            }
        }
        return true;
    };
    Ptr<ID3D11CommandList> list;
    if (target && render(true) && SUCCEEDED(commands->FinishCommandList(FALSE,&list))) {
        context->ExecuteCommandList(list.Get(),TRUE);
    } else {
        // 放弃未提交的整批命令，避免下一帧重放已经关闭的菜单。
        commands.Reset();
        unsupported=true;
        render(false);
    }
}
}
