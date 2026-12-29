cbuffer Wave : register(b0) {
    float2 center;
    float radius;
    float thickness;
    float2 ink;
    float opacity;
    float stepSize;
};

Texture2D<float4> cursorImage : register(t0);

// 每次只覆盖指针或波纹的包围盒。亮度平面步长为 1，色度平面步长为 2。
float4 vs(uint id : SV_VertexID) : SV_Position {
    return float4(id==1 ? 3 : -1, id==2 ? -3 : 1, 0, 1);
}

float4 ps(float4 position : SV_Position) : SV_Target {
    if (stepSize<0) {
        int2 p=int2(position.xy)*int(-stepSize)-int2(center);
        if (stepSize==-1) {
            float4 value=cursorImage.Load(int3(p,0));
            return float4(value.r,0,0,value.a);
        }
        // 色度按四个像素的透明度加权。Load 越界时透明，奇数坐标也能对齐。
        float3 uvAlpha=0;
        [unroll] for (int y=0;y<2;y++) [unroll] for (int x=0;x<2;x++) {
            float4 value=cursorImage.Load(int3(p+int2(x,y),0));
            uvAlpha+=float3(value.gb,1)*value.a;
        }
        return float4(uvAlpha.xy/max(uvAlpha.z,0.0001),0,uvAlpha.z*0.25);
    }
    float d=length(position.xy*stepSize-center);
    float width=thickness + 0.5*stepSize;
    float delta=width-abs(d-radius);
    float edge=saturate(delta/stepSize);
    float echo=saturate((width*0.78-abs(d-radius*0.60))/stepSize);
    float alpha=max(edge,max(0.62*echo,0.10*saturate((radius-d)/stepSize)));
    float rim=0.38*saturate((delta+1.2)/stepSize)*(1-alpha);
    float paper=(stepSize==1 ? 235.0 : 128.0)/255.0;
    float2 color=(ink*alpha+paper*rim)/max(alpha+rim,0.0001);
    return float4(color,0,(alpha+rim)*opacity);
}
