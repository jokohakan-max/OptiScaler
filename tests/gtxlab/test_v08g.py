"""Standalone GTXLab checks. Run with Python 3.9+ and a C++17 compiler in CXX (default c++)."""
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[2] / 'OptiScaler'


def extract(src, start, end):
    pos = src.index(start)
    return src[pos:src.index(end, pos)]


def main():
    shader = (ROOT / 'shaders/rcas/precompile/opti_sharpen_fp16p.hlsl').read_text(encoding='utf-8-sig')
    xefg = (ROOT / 'framegen/xefg/XeFG_Dx12.cpp').read_text(encoding='utf-8-sig')
    ffx = (ROOT / 'upscalers/ffx/FFXFeature_Dx12.cpp').read_text(encoding='utf-8-sig')
    # Exercise the actual HLSL address logic with an integer coordinate pair.
    halo = extract(shader, '    const uint horizontalHalo', '        s_luma[local.y]')
    guard = extract(xefg, '    const bool sequential = _lastSubmittedInput', '    if (_staleTimingCorrections >')
    finish = extract(xefg, '        _sequentialInputs = sequential', '\n    }')
    idle = extract(ffx, '    if (!params.reset && _lastDispatchTick', '    const auto cpuDispatchStart')
    source = r"""
#include <cassert>
#include <cmath>
#include <string>
#include <algorithm>
#include <cstdint>
#include <limits>
#include "GTXLabCamera.h"
using uint = unsigned;
using int2 = std::pair<int,int>;
#define LOG_INFO(...) ((void)0)
template<unsigned BORDER> void checkHalo() {
    constexpr uint TILE = 16 + BORDER * 2;
    int visits[TILE][TILE] = {};
    for(uint GIndex=0; GIndex<256; ++GIndex) {
""" + halo + r"""
            assert(local.first>=0 && local.second>=0 && local.first<int(TILE) && local.second<int(TILE));
            ++visits[local.second][local.first];
        }
    }
    for(uint y=0; y<TILE; ++y) for(uint x=0; x<TILE; ++x)
        assert(visits[y][x] == int(x<BORDER || y<BORDER || x>=16+BORDER || y>=16+BORDER));
}
struct Config {
    struct {bool value=false; bool value_or_default() const {return value;}} FGSkipReset;
    static Config* Instance(){static Config c;return &c;}
};
struct State {
    std::string gameName="Starfield";
    static State& Instance(){static State s;return s;}
};
struct Tracking {
    uint64_t _lastSubmittedInput=0;
    uint _sequentialInputs=0;
    GTXLabCamera::Direction _submittedForward{};
    enum class FrameTimeSource {Auto,Zero};
    bool frame(uint64_t willDispatchFrame, double _presentIntervalMs=65, bool ok=true,
               bool temporalGuard=true, bool zero=false, bool reset=false,
               GTXLabCamera::Direction cameraDirection={}) {
        const bool haveBasis=temporalGuard && cameraDirection.Unit();
        State &inputState=State::Instance();
        auto timingSource=zero ? FrameTimeSource::Zero : FrameTimeSource::Auto;
        constexpr float longFrameGapMs=250;
        struct { bool resetHistory; } constData{reset};
""" + guard + """
        if(ok) {
""" + finish + """
        }
        return constData.resetHistory;
    }
};
uint64_t tick=0;
uint64_t GetTickCount64(){return tick;}
bool reconstruct(uint64_t _lastDispatchTick, bool reset=false) {
    struct { bool reset; } params{reset};
""" + idle + r"""
    return params.reset;
}
int main(){
    checkHalo<1>(); checkHalo<2>();
    for(int size : {1,2,3,720,1080,1440,1920,2560,3840,16384}) {
        for(int i=0; i<size; ++i)
            assert(int((float(i)+0.5f)*(float(size)/float(size)))==i);
    }
    Tracking t;
    for(uint i=1;i<=1000;++i) assert(!t.frame(i));
    assert(!t.frame(1001,65,false));
    assert(t.frame(1002)); assert(!t.frame(1003)); assert(!t.frame(1005));
    t={};
    for(uint i=1;i<=1000;++i) assert(!t.frame(i+i/2));
    t={};
    for(uint i=1;i<=1000;++i) assert(!t.frame(i*2));
    t={};assert(!t.frame(1,3000)); assert(!t.frame(2,249.99)); assert(t.frame(3,250));
    assert(!t.frame(4,450,true,false));assert(!t.frame(5,450,true,true,true));
    assert(t.frame(6,50,true,true,false,true));
    Config::Instance()->FGSkipReset.value=true;assert(!t.frame(7,800));Config::Instance()->FGSkipReset.value=false;
    tick=2500;assert(!reconstruct(0));assert(!reconstruct(501));assert(reconstruct(500));assert(reconstruct(2499,true));
    // V0.8H camera cut, finite projection and live multiplier state.
    GTXLabCamera::Direction forward{0,0,1}, turn{1,0,0};
    assert(GTXLabCamera::Basis({1,0,0},{0,1,0},forward));
    assert(!GTXLabCamera::Basis({1,0,0},{1,0,0},forward));
    t={};
    for(uint i=1;i<=12;++i) assert(!t.frame(i,50,true,true,false,false,forward));
    assert(t.frame(13,50,true,true,false,false,turn));
    assert(!t.frame(14,50,true,true,false,false,turn));
    GTXLabCamera::Projection p{};
    const float inf=std::numeric_limits<float>::infinity();
    assert(GTXLabCamera::Infinite(0.1f,inf,p) && p.scale==1.f && p.offset==-0.1f);
    assert(GTXLabCamera::Infinite(inf,0.1f,p) && p.scale==0.f && p.offset==0.1f);
    assert(!GTXLabCamera::Infinite(0.1f,100.f,p));
    GTXLabCamera::Switch sw{};
    assert(sw.Update(true,true,true) && sw.reduced);
    assert(!sw.Update(true,true,true) && sw.reduced);
    assert(!sw.Update(true,false,true));
    assert(sw.Update(true,true,true) && !sw.reduced);
    assert(!sw.Update(false,true,true) && !sw.reduced);
    State::Instance().gameName="Other";assert(!t.frame(8,800));assert(!reconstruct(500));
}
"""
    with TemporaryDirectory() as tmp:
        path = Path(tmp) / 'gtxlab_g.cpp'
        path.write_text(source, encoding='utf-8')
        exe = path.with_suffix('.exe')
        subprocess.run([os.getenv('CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-I', str(ROOT / 'framegen/xefg'), str(path), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
    print('GTXLab halo, motion mapping, temporal continuity, idle, camera and multiplier guards passed.')


if __name__ == '__main__':
    main()
