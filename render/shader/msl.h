#pragma once
namespace pgr4::gfx::xenos {
// Keep arithmetic separate from expression selection so paired instructions
// can evaluate both operands against the original register state.
inline constexpr char common[] = R"MSL(#include <metal_stdlib>
#ifdef __METAL_VERSION__
#pragma METAL fp contract(off)
#endif
using namespace metal;
struct Sys {
 float4 scale, offset;
 uint flags;
 float ref;
 float2 point;
 float4 color;
 float2 textureScale;
 float2 pointNDC;
 float4 plane[6];
};
inline float product(float a,float b){
 return fabs(a)<1.1754943508222875e-38f || fabs(b)<1.1754943508222875e-38f ? 0.f : a*b;
}
inline float4 product(float4 a,float4 b){
 return select(a*b,float4(0.f),(fabs(a)<1.1754943508222875e-38f)|(fabs(b)<1.1754943508222875e-38f));
}
inline float limitInf(float x,float cap){return isinf(x)?copysign(cap,x):x;}
inline float sat(float x){return x>0.f?(x<1.f?x:1.f):0.f;}
inline float4 sat(float4 v){
 return select(float4(0.f),select(float4(1.f),v,v<1.f),v>0.f);
}
inline float4 cubeALU(float3 v){
 float x=v.x,y=v.y,z=v.z;
 if(fabs(z)>=fabs(x)&&fabs(z)>=fabs(y))
  return float4{-y,z<0.f?-x:x,2.f*z,z<0.f?5.f:4.f};
 if(fabs(y)>=fabs(x))return float4{y<0.f?-z:z,x,2.f*y,y<0.f?3.f:2.f};
 return float4{-y,x<0.f?z:-z,2.f*x,x<0.f?1.f:0.f};
}
inline float3 direction(float3 q){
 float x=q.x*2.f-3.f,y=q.y*2.f-3.f;
 switch(int(clamp(q.z,0.f,5.f))){
 case 0:return float3{1.f,-y,-x};
 case 1:return float3{-1.f,-y,x};
 case 2:return float3{x,1.f,y};
 case 3:return float3{x,-1.f,-y};
 case 4:return float3{x,-y,1.f};
 default:return float3{-x,-y,-1.f};
 }
}
inline float gammaLinear(float v){
 float x=clamp(v*255.f,0.f,255.f);
 return (x<64.f?x:x<96.f?2.f*x-64.f:x<192.f?4.f*x-256.f:8.f*x-1024.f)/1023.f;
}
)MSL";
inline constexpr char pulling[] = R"MSL(
struct Stream {
 uint addr, count;
 bool bytes, halves;
};
inline Stream streamInfo(uint base,uint desc){
 uint e=desc&3u;
 return Stream{base>>2,(base&3u)==3u?((desc>>2)&0xffffffu):0u,
               e==1u||e==2u,e>=2u};
}
inline uint wordAt(const device uint* mem,Stream s,int i){
 if(uint(i)>=s.count)return 0u;
 uint x=mem[s.addr+uint(i)];
 if(s.bytes)x=((x&0xff00ffu)<<8)|((x>>8)&0xff00ffu);
 return s.halves?(x>>16)|(x<<16):x;
}
inline float unpackField(uint v,int width,bool signBit,bool integer,bool noZero){
 uint mask=0xffffffffu>>(32-width);
 if(!signBit)return integer?float(v&mask):float(v&mask)/float(mask);
 float x=float(as_type<int>(v<<(32-width))>>(32-width));
 if(integer)return x;
 if(noZero)return (2.f*x+1.f)/float(mask);
 return max(-1.f,x/float(mask>>1));
}
)MSL";
}  // namespace pgr4::gfx::xenos
