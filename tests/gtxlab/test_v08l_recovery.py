"""Extract actual recovery state transitions and exercise with a simulated clock.
Usage: python3 test_v08l_recovery.py [path to OptiScaler/framegen/xefg]."""
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
root = Path(sys.argv[1]) if len(sys.argv)>1 else Path(__file__).resolve().parents[2]/'OptiScaler/framegen/xefg'
src=(root/'XeFG_Dx12.cpp').read_text(encoding='utf-8-sig')
hdr=(root/'XeFG_Dx12.h').read_text(encoding='utf-8-sig')
fields=hdr[hdr.index('    uint64_t _recoveryEpoch'):hdr.index('    // Explicit XeFG copies')]
methods=src[src.index('void XeFG_Dx12::ClearRecoveryHistory'):src.index('bool XeFG_Dx12::TryPerformanceRecovery')]
source=r"""
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <string>
using ULONGLONG=unsigned long long;
using UINT64=unsigned long long;
using DWORD=unsigned;
ULONGLONG tick=100000;
auto GetTickCount64(){return tick;}
auto GetCurrentProcessId(){return 123u;}
void* GetForegroundWindow(){return &tick;}
void GetWindowThreadProcessId(void*, DWORD* pid){*pid=GetCurrentProcessId();}
template<typename... Ts> void Log(Ts...){}
#define LOG_INFO(...) Log(__VA_ARGS__)
enum class FGInput {DLSSG};
struct State {
   std::string gameName="Starfield";
   FGInput activeFgInput=FGInput::DLSSG;
   bool isShuttingDown=false;
   std::atomic<ULONGLONG> gtxUpscalerReleaseEpoch{0},gtxFsrSlowBlockMs{0};
   bool GtxUpscalerTransitionPending() const {return false;}
   static State& Instance(){static State s;return s;}
};
struct Config {
    struct {bool value_or_default() const{return true;}} GTXLabXeFGPerformanceRecovery, GTXLabXeFGGapRecovery;
    static Config* Instance(){static Config c;return &c;}
    bool IsFGEnabled() const{return true;}
};
struct FrameLimit{static float targetFps(){return 0.f;}};
struct XeFG_Dx12 {
   int _framesToInterpolate=3;
   unsigned _timingSamples=50;
   bool _generationOff=false;
   ULONGLONG _lastTimingReportMs=0;
   double _optiTimeSum=0;
   bool IsGenerating() const{return true;}
""" + fields + r"""
   void sample(double ms=40,UINT64 over=0,double opti=0, bool valid=true,UINT64 used=3000){
       _lastTimingReportMs=tick;
       tick+=5000;
       _recoveryMemoryMs=tick;
       _recoveryLastPresentMs=tick-50;
       _recoveryOverBytes=over<<20;
       _recoveryUsageBytes=used<<20;
       _optiTimeSum=(opti>0?opti:ms)*_timingSamples;
       ObserveRecoveryTransition();
       ObserveRecoveryWindow(ms,valid,ms*1.2,true);
       _recoveryInterrupted=false;
   }
};
""" + methods + r"""
int main(){
   XeFG_Dx12 x;
   for(int i=0;i<6;++i)x.sample();
   assert(x._recoveryBaselineSamples==6 && x._recoveryBaselineMs==40);
   const auto base=x;
   x.sample(55,64);
   assert(x._recoveryHoldMs==tick && !x._recoveryRequested && x._recoveryBaselineMs==40);
   const auto hold=x;
   x.sample(55,64);
   assert(x._recoveryHoldMs==tick-5000 && !x._recoveryStartedMs);
   x.sample(40);
   assert(!x._recoveryHoldMs && x._recoveryBaselineSamples==7 && x._recoveryBaselineMs==40);
   x=hold; tick=hold._recoveryHoldMs;
   for(int i=1;i<=3;++i)x.sample(55,80);
   assert(!x._recoveryStartedMs && !x._recoveryHoldMs && !x._recoveryRequested &&
           x._recoveryBaselineSamples==1 && x._recoveryBaselineMs==55);
   x=hold; tick=hold._recoveryHoldMs;
   x.sample(60,200);
   assert(!x._recoveryHoldMs && x._recoveryStartedMs==tick && !x._recoveryRequested);
   x.sample(60,200); x.sample(60,200);
   assert(!x._recoveryRequested && x._recoverySlowWindows==1);
   x.sample(60,63);
   assert(!x._recoveryRequested && !x._recoverySlowWindows);
   x.sample(60,200); x.sample(60,200);
   assert(x._recoveryRequested && x._recoveryBeforeMs==60);
   x=base; x.sample(55,63); assert(!x._recoveryHoldMs && x._recoveryBaselineMs>40);
   x=base; x.sample(55,80,42); assert(!x._recoveryHoldMs && x._recoveryBaselineMs>40);
   x=base; x.sample(55,80,55,false); assert(!x._recoveryHoldMs && x._recoveryBaselineMs==40);
   x=base; x._recoveryBaselineSamples=5; x.sample(55,80); assert(!x._recoveryHoldMs);
   x=hold; tick=hold._recoveryHoldMs; x.sample(55,80,0,true,3384); assert(!x._recoveryHoldMs && !x._recoveryBaselineSamples);
   x=hold; tick=hold._recoveryHoldMs; x._framesToInterpolate=2; x.sample(55,80); assert(!x._recoveryHoldMs && !x._recoveryBaselineSamples);
   x=hold; tick=hold._recoveryHoldMs; x._recoveryLastAttemptMs=tick; x.sample(60,200); assert(!x._recoveryStartedMs && !x._recoveryRequested);
   State::Instance().gameName="Other";
   x=base; x.sample(55,100); assert(!x._recoveryHoldMs && x._recoveryBaselineMs>40);
}
"""
with TemporaryDirectory() as d:
    p=Path(d)/"recovery.cpp"
    p.write_text(source,encoding="utf-8")
    exe=p.with_suffix(".exe")
    subprocess.run([os.environ.get("CXX","c++"),"-std=c++17","-Wall","-Wextra","-Werror",str(p),"-o",str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
print("V0.8L baseline, pressure, expiry, cooldown, interruption, multiplier and game guards passed.")
