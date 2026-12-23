#ifndef EXPOSURE_I
#define EXPOSURE_I 0
#endif
#define EXPOSURE (EXPOSURE_I * 0.01)
#ifndef SATURATION_I
#define SATURATION_I 100
#endif
#define SATURATION (SATURATION_I * 0.01)
#ifndef CONTRAST_I
#define CONTRAST_I 100
#endif
#define CONTRAST (CONTRAST_I * 0.01)
Texture2D<float4> t0:register(t0); Texture2D<float4> t1:register(t1);
RWTexture2D<float4> u0:register(u0); RWTexture2D<float4> u1:register(u1);
SamplerState s0:register(s0);
cbuffer Constants:register(b0){float4 a;float4 b;float3 c;uint mip;float2 unused;};
float enc(float x){return x>0.0078125?log2(x)*0.0570776239+0.5547945499:x*10.54023743+0.07290553302;}
float dec(float x){return x>0.1552511454?exp2(x*17.52000046-9.720000267):x*0.09487452358-0.006916877814;}
#ifndef VIGNETTE_I
#define VIGNETTE_I 22
#endif
#define VIGNETTE (VIGNETTE_I * 0.01)
#ifndef DEFOCUS_I
#define DEFOCUS_I 35
#endif
#define DEFOCUS (DEFOCUS_I * 0.01)
#ifndef CA_I
#define CA_I 35
#endif
#define CA (CA_I * 0.01)
#ifndef TONEMAP_I
#define TONEMAP_I 0
#endif
#define TONEMAP (TONEMAP_I * 0.01)
float3 encode(float3 x){return float3(enc(x.r),enc(x.g),enc(x.b));}
[numthreads(8,8,1)] void csSingleMip(uint3 id:SV_DispatchThreadID){
float2 uv=(float2(id.xy)+0.5)*b.xy;
float4 prev=t1.SampleLevel(s0,uv,0);float3 rgb=t0.SampleLevel(s0,uv,mip).rgb;
uint width,height; u0.GetDimensions(width,height);
if(id.x>=width||id.y>=height)return;
float2 screenUV=(float2(id.xy)+0.5)/float2(width,height);
float2 centered=screenUV-0.5;
float radius=length(centered*2.0);
float edge=smoothstep(0.35,1.15,radius);
float2 shift=centered*b.xy*CA*1.8*edge;
float3 visual=rgb;
if(CA>0 && edge>0){
[unroll]for(int k=1;k<=3;k++){
float2 off=shift*(k/3.0);
visual.rb+=(float2(t0.SampleLevel(s0,uv+off,mip).r,t0.SampleLevel(s0,uv-off,mip).b)-rgb.rb)/3.0;}}
if(DEFOCUS>0 && edge>0){
float3 blur=0;
[unroll]for(int j=0;j<12;j++){
float angle=j*2.39996323;
float2 off=float2(cos(angle),sin(angle))*sqrt((j+0.5)/12.0)*b.xy*2.2*sqrt(DEFOCUS)*edge;
blur+=t0.SampleLevel(s0,uv+off,mip).rgb;}
visual+=(blur/12-rgb)*saturate(DEFOCUS*edge*0.65);}
float3 l=float3(0.2126,0.7152,0.0722);float3 e=encode(rgb);
float3 y=float3(dot(encode(rgb*a.x),l),dot(e,l),dot(encode(rgb*a.z),l));
float cb=dot(e,float3(-0.114572,-0.385428,0.5));float cr=dot(e,float3(0.5,-0.454153,-0.0458471));
float3 delta=y-c.y;float3 w=saturate(exp2(delta*delta*c.z*(-0.7213475108)));w.xz*=c.x;w/=w.x+w.y+w.z+0.000001;
float yy=y.y+min(y.y*10,1.0)*(prev.a-y.y+dot(y-prev.rgb,w));
u1[id.xy]=float4(y,yy);
float3 q=float3(yy+1.5748*cr,yy-0.187324*cb-0.468124*cr,yy+1.8556*cb);
float3 outc=clamp(float3(dec(q.x),dec(q.y),dec(q.z)),0,65504);
// Only change u0; preserve the auxiliary u1 output.
// Spatial correction before grading; u1 retains the native values.
outc=max(0,outc+visual-rgb);
outc*=exp2(EXPOSURE);outc=lerp(dot(outc,l).xxx,outc,SATURATION);outc=max(0,(outc-0.18)*CONTRAST+0.18);
#if BLOOM_I > 0
float3 glow=0;
[unroll]for(int i=0;i<16;i++){
float angle=i*2.39996323;
float3 h=t0.SampleLevel(s0,uv+b.xy*float2(cos(angle),sin(angle))*(1+i*0.55),mip).rgb;
glow+=h*smoothstep(0.75,2.0,dot(h,l));}
outc+=glow*(BLOOM_I*0.000625);
#endif
#if MOUNTAIN_I > 0
float lum=dot(outc,l);
float3 grade=lerp(outc,lum.xxx,0.09)*lerp(float3(0.92,1.01,1.10),float3(1.06,1.01,0.93),smoothstep(0.03,0.8,lum));
outc=lerp(outc,grade/(1+0.07*grade)+float3(0.002,0.004,0.007),MOUNTAIN_I*0.01);
#endif
float3 filmic=outc*(2.51*outc+0.03)/(outc*(2.43*outc+0.59)+0.14);
outc=lerp(outc,filmic,saturate(TONEMAP));
outc*=1.0-saturate(VIGNETTE)*smoothstep(0.35,1.35,radius);
u0[id.xy]=float4(clamp(outc,0,65504),0);
}
