// Native post-sharpen replacement: remove the luma convolution only.
// Retain the variant-specific transport decoding, inverse curve and output dither.
Texture2D<float4> Scene : register(t0);
cbuffer ShaderConstants : register(b0) {
    float2 inverseSize; uint pad0; uint pad1;
    uint ditherMode; float ditherSeed; uint pad2; uint pad3;
    int2 maxCoord; float originalStrength;
};
float3 expandCurve(float3 x) {
    x = saturate(x);
    return float3(x.r > 0.5 ? 1.0-sqrt(1.0-x.r)*0.707106769 : sqrt(x.r*0.5),
                  x.g > 0.5 ? 1.0-sqrt(1.0-x.g)*0.707106769 : sqrt(x.g*0.5),
                  x.b > 0.5 ? 1.0-sqrt(1.0-x.b)*0.707106769 : sqrt(x.b*0.5));
}
float3 compressCurve(float3 x) {
    x = saturate(x);
    return float3(x.r > 0.5 ? 4*x.r-1-2*x.r*x.r : 2*x.r*x.r,
                  x.g > 0.5 ? 4*x.g-1-2*x.g*x.g : 2*x.g*x.g,
                  x.b > 0.5 ? 4*x.b-1-2*x.b*x.b : 2*x.b*x.b);
}
float3 fromYuv(float y, float cb, float cr) {
    return float3(y+1.5748*cr,y-0.187324*cb-0.468124*cr,y+1.8556*cb);
}
float3 finish(float3 rgb, float2 pos) {
    rgb = expandCurve(rgb);
    uint3 bits16 = (uint3)(saturate(rgb)*31743.0);
    float3 result = float3(f16tof32(bits16.x),f16tof32(bits16.y),f16tof32(bits16.z));
    if (ditherMode != 0) {
        float seed=dot(pos,float2(0.06711056,0.00583715))+ditherSeed;
        float3 noise=frac(frac(seed+float3(0.2519411,0,0.1688538))*52.9829189)-0.5;
        float3 scale=(ditherMode & 2) != 0 ? float3(131072,131072,262144) : float3(8192,8192,8192);
        int3 bits=asint(result)+(int3)(noise*scale);
        result=min(asfloat(abs(bits)),65504.0);
    }
    return result;
}
float4 Packed(float4 pos : SV_Position) : SV_Target {
    float3 src=Scene.Load(int3(int2(pos.xy),0)).rgb;
    float2 chroma=src.gb*2.00195694-1.0;
    return float4(finish(fromYuv(saturate(src.r),chroma.x,chroma.y),pos.xy),0);
}
float4 Rgb(float4 pos : SV_Position) : SV_Target {
    float3 s=max(Scene.Load(int3(int2(pos.xy),0)).rgb,0.0);
    float3 c=compressCurve(float3(f32tof16(s.r),f32tof16(s.g),f32tof16(s.b))/31743.0);
    float y=dot(c,float3(0.2126,0.7152,0.0722));
    float cb=dot(c,float3(-0.114572,-0.385428,0.5));
    float cr=dot(c,float3(0.5,-0.454153,-0.0458471));
    return float4(finish(fromYuv(saturate(y),cb,cr),pos.xy),0);
}
