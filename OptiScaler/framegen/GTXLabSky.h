#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>

namespace GTXLabSky
{
// Streamline supplies an unjittered, row-major perspective matrix.
// XeFG's existing camera basis is left-handed. Convert only a validated
// symmetric D3D perspective matrix, and preserve all four coefficients.
struct Frame
{
    bool valid = false, exact = false, infinite = false;
    float projection[16] {};
    float rawX = 0, rawY = 0;
};

inline bool Projection(const float (&m)[16], bool reversed, float (&out)[16])
{
    for (unsigned i=0;i<16;++i)
    {
        if (!std::isfinite(m[i])) return false;
        if (i!=0 && i!=5 && i!=10 && i!=11 && i!=14 && m[i]!=0.f) return false;
    }
    if (!(m[0]>0.f && m[5]>0.f) || (m[11]!=1.f && m[11]!=-1.f)) return false;
    const float c=m[10]*m[11], d=m[14];
    if (reversed ? !(c<=0.f && d>0.f) : !(c>=1.f && d<0.f)) return false;
    std::memcpy(out,m,sizeof(m));
    out[10]=c;
    out[11]=1.f;
    return true;
}

inline bool Scale(float x,float y,uint64_t w,uint32_t h,float& sx,float& sy)
{
    if (!w || !h || w>65536 || h>65536 || !std::isfinite(x) || !std::isfinite(y)) return false;
    const float a=x*static_cast<float>(w), b=y*static_cast<float>(h);
    if (!std::isfinite(a) || !std::isfinite(b)) return false;
    sx=a;sy=b;
    return true;
}
}
