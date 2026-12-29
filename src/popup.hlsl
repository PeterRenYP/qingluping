cbuffer Popup : register(b0) {
    int2 origin;
};
Texture2D<float4> image : register(t0);

// 视口已经裁剪；读取时仍按弹窗未裁剪的原点定位，保留原始预乘透明度。
float4 ps(float4 position : SV_Position) : SV_Target {
    return image.Load(int3(int2(position.xy)-origin,0));
}
