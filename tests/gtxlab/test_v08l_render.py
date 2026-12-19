"""CPU checks of the V0.8L fast path and callback binding. Requires Python 3.9+ and C++17."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2] / 'OptiScaler'
hlsl = (root / 'shaders/auto_exposure/precompile/AE_Wave.hlsl').read_text(encoding='utf-8-sig')
cpp = (root / 'upscalers/IFeature_Dx12.cpp').read_text(encoding='utf-8-sig')
ffx = (root / 'upscalers/ffx/FFXFeature_Dx12.cpp').read_text(encoding='utf-8-sig')
assert 'sourceDesc.Format == DXGI_FORMAT_R11G11B10_FLOAT' in ffx.split('const bool fuse =')[1].split(';')[0]
# Extract operations directly. Swizzles become vector accesses in the small CPU harness.
branch = hlsl[hlsl.index('float3 stored = color.rgb;'):hlsl.index('ClampedColor[pos] = float4(stored, 1.0f);')]
branch = branch.replace('[branch]', '').replace('[unroll]', '').replace('color.rgb', 'color')
bind = 'addPass({ std::cref(setupRcas), std::cref(dispatchRcas) });'
assert cpp.index('const auto setupRcas =') < cpp.index('const auto dispatchRcas =') < cpp.index(bind)
assert cpp.index(bind) < cpp.index('it->Setup(currentTarget)') < cpp.index('pass.Dispatch(pass.inputBuffer')
source = r"""
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <functional>
#include <limits>
#include <new>
using uint = unsigned;
using std::min;
using std::max;
using uint3 = struct Bits {
    uint r,g,b;
    uint operator[](uint i) const {return i==0?r:i==1?g:b;}
};
using float3 = struct F {
    float r,g,b;
    F(float x,float y,float z):r(x),g(y),b(z){}
    float& operator[](uint i){return i==0?r:i==1?g:b;}
};
uint asuint(float x){uint i;std::memcpy(&i,&x,sizeof i);return i;}
uint3 asuint(float3 x){return {asuint(x.r),asuint(x.g),asuint(x.b)};}
float3 min(float3 a,float3 b){return {min(a.r,b.r),min(a.g,b.g),min(a.b,b.b)};}
constexpr float Fp16Max=65504.f;
void check(float3 color, int PassIndex) {
    const float3 limits(65024.f,65024.f,64512.f);
    auto old=color;
    for(uint i=0;i<3;++i)
        old[i]=asuint(old[i])>0x7f800000u?0.f:min(old[i],Fp16Max);
    auto expected=PassIndex==3 ? min(old,limits) : old;
""" + branch + r"""
    for(uint i=0;i<3;++i){
        assert(asuint(color[i]) == asuint(old[i]));
        assert(asuint(stored[i]) == asuint(expected[i]));
    }
}
float decode(uint raw, uint mantissa){
    uint e=raw>>mantissa, m=raw&((1u<<mantissa)-1);
    if(e==31) return m ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
    return std::ldexp(float((e ? (1u<<mantissa) : 0)+m),int(e?e:1)-15-int(mantissa));
}
unsigned allocs=0;
void* operator new(std::size_t n){++allocs;if(void* p=std::malloc(n))return p;throw std::bad_alloc();}
void operator delete(void* p) noexcept {std::free(p);}
void operator delete(void* p,std::size_t) noexcept {std::free(p);}
int main(){
    // Every encoding per channel, paired with finite, infinity and NaN neighbours.
    for(int pass : {2,3})for(uint ch=0;ch<3;++ch){
        uint mantissa=ch==2?5:6;
        for(uint raw=0;raw<(1u<<(mantissa+5));++raw){
            for(float n : {1.f,INFINITY,NAN,-NAN}){
                float3 rgb(n,n,n);rgb[ch]=decode(raw,mantissa);check(rgb,pass);
            }
        }
    }
    struct Pass {
        std::function<int*(int*)> setup;
        std::function<bool(int*,int*)> dispatch;
    };
    for(int i=0;i<1000;++i){
        std::array<int,128> data{};
        const auto setupRcas=[data,&i](int* p){*p=data[0]+i;return p;};
        const auto dispatchRcas=[data,&i](int* a,int* b){*b=*a+data[1]+i;return true;};
        Pass pass{};
        auto addPass=[&](Pass p){pass=std::move(p);};
        auto before=allocs;
        """ + bind + r"""
        int a=0,b=0;
        assert(pass.setup(&a)==&a && a==i);
        assert(pass.dispatch(&a,&b) && b==2*i);
        assert(allocs==before);
    }
}
"""
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / 'render.cpp'
    src.write_text(source, encoding='utf-8')
    exe = src.with_suffix('.exe')
    subprocess.run([os.getenv('CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra', '-Werror', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print('V0.8L render CPU checks passed for all channel encodings, special neighbours and callback bindings.')
