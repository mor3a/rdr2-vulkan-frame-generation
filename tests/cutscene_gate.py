"""Compile and run the actual native EvalGate/RequestGeneration with a fake SDK.

The function bodies are extracted from src/vkhooks.cpp on every run. No game,
Vulkan driver, injected module, or live settings are used.
"""
from pathlib import Path
import argparse
import subprocess


def extract(source, signature):
    start = source.index(signature)
    body = source.index('{', start)
    depth = 0
    for end in range(body, len(source)):
        if source[end] == '{':
            depth += 1
        elif source[end] == '}':
            depth -= 1
            if depth == 0:
                return source[start:end + 1]
    raise ValueError(f'Unclosed production function: {signature}')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--zig', type=Path, required=True)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    source = (root / 'src/vkhooks.cpp').read_text(encoding='utf-8-sig')
    gate = extract(source, 'static void EvalGate(')
    request = extract(source, 'static bool RequestGeneration(')
    prefix = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
using ULONGLONG = uint64_t;
struct Runtime { std::atomic<bool> fgUserOff{false}; std::atomic<uint32_t> fpsCap{0}; uint32_t frames=1; };
struct Config { uint32_t noDLSSGraceMs=100,onAfterEvalFrames=3,offAfterIdleFrames=3; };
struct OptionCall {bool on,retain,accepted;};
static Runtime runtime;
static Config config;
static uint64_t now=1000,inputAge=0;
static bool sdkOn=false;
static unsigned rejectOff=0;
static std::vector<OptionCall> calls;
static std::atomic<bool> g_genOn{false};
static uint32_t g_evalStreak=0,g_idleStreak=0;
static ULONGLONG g_lastEvalTime=0,g_postRestartEnableAt=0;
static Runtime& Rt(){return runtime;}
static Config& Cfg(){return config;}
static uint64_t GetTickCount64(){return now;}
static uint64_t DLSSInputAgeMs(){return inputAge;}
static bool PollHotkeys(){return false;}
static bool PerformanceProbeBegin(bool){return false;}
static bool NativeRestartPending(){return false;}
static bool NativeRestartFailed(){return false;}
static void Log(const char*,...){}
static bool SetDLSSGeneration(bool on,bool retain=true){
  const bool accepted=on || rejectOff==0;
  if(!accepted)--rejectOff;
  calls.push_back({on,retain,accepted});
  if(accepted)sdkOn=on;
  return accepted;
}
#define kOnAfterEvalFrames (Cfg().onAfterEvalFrames)
#define kOffAfterIdleFrames (Cfg().offAfterIdleFrames)
'''
    suffix = r'''
static void Step(bool ready,uint64_t elapsed=16){
  now+=elapsed;EvalGate(ready);
}
static void WarmStartup(){
  for(unsigned i=0;i<10;++i)Step(true);
  assert(g_genOn.load() && sdkOn);
  calls.clear();
}
static void CheckRetainedCalls(){
  for(const auto& call:calls)assert(call.retain); // ordinary cutscenes never release NGX
}
int main(int argc,char** argv){
  assert(argc==2);WarmStartup();
  if(!std::strcmp(argv[1],"gap")){
    // Age is deliberately fresh: even a single missing exact snapshot matters.
    inputAge=0;Step(false);
    assert(!g_genOn.load() && !sdkOn && calls.size()==1 && !calls.back().on);
    Step(true);assert(!sdkOn);Step(true);assert(sdkOn);
    assert(calls.size()==2 && calls.back().on);CheckRetainedCalls();
  }else if(!std::strcmp(argv[1],"cutscene")){
    inputAge=1000;
    for(unsigned i=0;i<300;++i)Step(false);
    assert(!sdkOn && calls.size()==1 && !calls[0].on);
    inputAge=0;Step(true);assert(!sdkOn);Step(true);assert(sdkOn);
    assert(calls.size()==2);CheckRetainedCalls();
  }else if(!std::strcmp(argv[1],"repeated")){
    for(unsigned cycle=0;cycle<1000;++cycle){
      const auto before=calls.size();
      for(unsigned i=0;i<10;++i){Step(false);assert(!sdkOn);}
      assert(calls.size()==before+1);
      Step(true);assert(!sdkOn);Step(true);assert(sdkOn);
      assert(calls.size()==before+2);
      for(unsigned i=0;i<10;++i)Step(true);
    }
    CheckRetainedCalls();
  }else if(!std::strcmp(argv[1],"off-failure")){
    rejectOff=1;Step(false);
    assert(g_genOn.load() && sdkOn); // no false acknowledgement on SDK rejection
    assert(calls.size()==1 && !calls[0].on && !calls[0].accepted);
    // A rejected Off is retried on the next missing-input present. The caller
    // preserves the proxy/Reflex path and reports the real SDK error.
    Step(false);
    assert(!g_genOn.load() && !sdkOn && calls.size()==2 && calls.back().accepted);
    for(unsigned i=0;i<10;++i)Step(false);
    assert(calls.size()==2);CheckRetainedCalls();
  }else return 2;
  std::printf("Production EvalGate %s: PASS\n",argv[1]);
}
'''
    directory = args.output or root / 'work/cutscene-gate-fixture'
    directory.mkdir(parents=True, exist_ok=True)
    cpp = directory / 'cutscene_gate.cpp'
    exe = directory / 'cutscene_gate.exe'
    cpp.write_text(prefix + '\n' + request + '\n' + gate + '\n' + suffix, encoding='utf-8')
    subprocess.run([str(args.zig), 'c++', '-std=c++17', '-O0', '-I' + str(root/'src'), str(cpp), '-o', str(exe)], check=True)
    for scenario in ['gap','cutscene','repeated','off-failure']:
        subprocess.run([str(exe), scenario], check=True)

if __name__ == '__main__':
    main()
