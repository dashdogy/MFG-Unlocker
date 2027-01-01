#include "ui_dynamic_mfg.h"
#include "dynamic_max_policy.h"
#include "dynamic_max_live.h"
#include <memory>
#include <string>
#include <cstdio>
#include <cstring>
using namespace ui_dynamic_mfg;

int main()
{
    unsigned checks=0, failures=0;
    auto check=[&](const MfgUnlockReShadeSnapshot& state, Availability expected, const char* reason) {
        ++checks;
        const bool passed=Classify(state)==expected;
        std::printf("%s %s\n",passed?"PASS":"FAIL",reason);
        if(!passed) ++failures;
    };
    MfgUnlockReShadeSnapshot state{};
    state.gpuFamily=1; state.safeMaximumMultiplier=4; state.numFramesToGenerateMax=3;
    state.activeWrapperObserved=TRUE; state.activeWrapperVersionMajor=2;
    state.activeWrapperVersionMinor=8; state.bridgeReady=TRUE;
    check(state,Availability::Unavailable,"Avatar 2.8/4x does not wait for an absent Dynamic field");
    state.bridgeReady=FALSE;
    check(state,Availability::Unavailable,"legacy runtime remains unavailable during bridge transitions");
    state.activeWrapperVersionMinor=10;
    check(state,Availability::Unavailable,"observed Streamline 2.10 predates Dynamic mode");
    state.activeWrapperObserved=FALSE;
    check(state,Availability::Checking,"unobserved module version cannot veto active runtime");
    state.activeWrapperObserved=TRUE; state.activeWrapperVersionMajor=0;
    check(state,Availability::Checking,"missing wrapper version remains unresolved");
    state.activeWrapperVersionMajor=2; state.activeWrapperVersionMinor=14;
    check(state,Availability::Checking,"newer 4x runtime still needs a capability answer");
    state.dynamicMfgSupportKnown=TRUE;
    check(state,Availability::Unavailable,"explicit unsupported answer survives an unavailable bridge");
    state.bridgeReady=TRUE; state.dynamicMfgSupported=TRUE;
    check(state,Availability::Supported,"reported Dynamic range that fits 4x remains supported");
    state.numFramesToGenerateMax=5;
    check(state,Availability::Unavailable,"6x Dynamic range cannot fit a 4x cap");
    state.dynamicMfgSupportKnown=FALSE;
    check(state,Availability::Unavailable,"known range restriction wins before capability discovery");
    state.safeMaximumMultiplier=6;
    check(state,Availability::Checking,"a lifted cap still requires positive Dynamic discovery");
    state.dynamicMfgSupportKnown=TRUE;
    check(state,Availability::Supported,"supported 6x Dynamic remains available");
    state.numFramesToGenerateMax=0;
    check(state,Availability::Checking,"missing range cannot enable Dynamic");
    state.numFramesToGenerateMax=0xffffffffu;
    check(state,Availability::Unavailable,"invalid range cannot overflow into availability");
    state.gpuFamily=2; state.numFramesToGenerateMax=3; state.safeMaximumMultiplier=4;
    check(state,Availability::Unavailable,"Ampere retains its full-capacity Dynamic restriction");
    state.numFramesToGenerateMax=5; state.safeMaximumMultiplier=6;
    check(state,Availability::Supported,"Ampere supported full-capacity Dynamic is retained");
    state.gpuFamily=4; state.numFramesToGenerateMax=3; state.safeMaximumMultiplier=4;
    check(state,Availability::Unavailable,"Turing retains the translated backend's full-capacity Dynamic restriction");
    state.numFramesToGenerateMax=5; state.safeMaximumMultiplier=6;
    check(state,Availability::Supported,"Turing full-capacity Dynamic requires the same positive proof");
    const bool labels=std::strcmp(Label(Availability::Unavailable),"Dynamic (unavailable)")==0
        && std::strcmp(Label(Availability::Checking),"Dynamic (checking...)")==0
        && std::strcmp(Label(Availability::Supported),"Dynamic")==0;
    ++checks; if(!labels) ++failures;
    std::printf("%s shared menu labels match all three availability states\n",labels?"PASS":"FAIL");

    // dynstatus.1: the count Dynamic presents, from the FPS window, never the applied ceiling.
    auto running=[&](const MfgUnlockReShadeSnapshot& sample, uint32_t expected, const char* reason) {
        ++checks;
        const uint32_t got=RunningMultiplier(sample);
        const bool passed=got==expected;
        std::printf("%s %s (got %u)\n",passed?"PASS":"FAIL",reason,got);
        if(!passed) ++failures;
    };
    MfgUnlockReShadeSnapshot view{};
    view.appliedDynamicMode=TRUE; view.appliedFrameGenerationOn=TRUE; view.appliedRevision=7;
    view.appliedMultiplier=6; view.realFpsMilli=54'700; view.dlssFpsMilli=110'500; view.fpsSampleAgeMs=300;
    running(view,2,"Dynamic at 6x stepped down to 2x reads 2x (XCOM 2: 54.7 real, 110.5 DLSS)");
    view.realFpsMilli=19'800; view.dlssFpsMilli=118'900;
    running(view,6,"Dynamic at its 6x ceiling reads 6x");
    view.realFpsMilli=40'000; view.dlssFpsMilli=96'000;
    running(view,2,"a window spanning 2x and 3x reads the nearer count (2.4)");
    view.dlssFpsMilli=104'000;
    running(view,3,"a window spanning 2x and 3x reads the nearer count (2.6)");
    view.dlssFpsMilli=40'500;
    running(view,1,"one frame presented per real frame reads 1x");
    view.dlssFpsMilli=264'000;
    running(view,0,"a ratio past the ceiling (6.6 at 6x) is no reading");
    view.dlssFpsMilli=15'000;
    running(view,0,"a ratio under 1x is no reading");
    view.dlssFpsMilli=96'000; view.fpsSampleAgeMs=2'500;
    running(view,0,"a stale FPS window is no reading");
    view.fpsSampleAgeMs=300; view.dlssFpsMilli=0;
    running(view,0,"no DLSS FPS is no reading");
    view.dlssFpsMilli=96'000; view.realFpsMilli=0;
    running(view,0,"no real FPS is no reading");
    view.realFpsMilli=40'000; view.appliedFrameGenerationOn=FALSE;
    running(view,0,"frame generation off is no reading");
    view.appliedFrameGenerationOn=TRUE; view.appliedDynamicMode=FALSE;
    running(view,0,"a fixed multiplier is not a Dynamic reading");
    view.appliedDynamicMode=TRUE; view.appliedRevision=0;
    running(view,0,"nothing applied yet is no reading");
    view.appliedRevision=7;
    running(view,2,"the same window reads again once applied");

    auto verify=[&](bool passed, const char* reason) {
        ++checks;
        std::printf("%s %s\n",passed?"PASS":"FAIL",reason);
        if(!passed) ++failures;
    };
    TargetEdit target;
    target.Begin(75,1);
    verify(target.value==75,"start with the saved Dynamic target");
    target.value=90;
    target.End(1,true);
    target.Begin(75,2);
    verify(target.value==90,"a fresh snapshot does not interrupt the drag");
    target.value=96;
    target.End(2,true);
    target.Begin(75,3);
    target.End(3,false);
    verify(target.value==96,"the release frame still has the edited target");
    target.Begin(75,4);
    verify(target.value==75,"a refused target change returns to the saved request");
    target.End(4,false);
    target.Begin(120,5);
    verify(target.value==120,"an external target change reaches the idle control");
    target.value=144;
    target.End(5,true);
    target.Begin(120,8);
    verify(target.value==120,"hiding the row discards an unfinished edit");

    // dmfgmax.1/.2: NVIDIA Dynamic MFG's limit, answered to sl.dlss_g's startup read of DRS 0x10562D0F (always: the
    // choice, else the driver's value, else 5 = none) and then changed live in the plug-in's copy.
    namespace dmax=dynamic_max_policy;
    verify(dmax::kSettingId==0x10562D0Fu,"the limit key is sl.dlss_g's Dynamic multi-frame count max");
    verify(dmax::Normalize(0)==0 && dmax::Normalize(1)==0 && dmax::Normalize(7)==0 && dmax::Normalize(2)==2
        && dmax::Normalize(6)==6,"a saved limit is no limit or a multiplier 2..6");
    verify(dmax::DrsValue(4)==3 && dmax::DrsValue(2)==1 && dmax::DrsValue(0)==0 && dmax::DrsValue(9)==0,
        "the key holds generated frames: 4x is 3");
    verify(dmax::Answer(4,true,1)==3 && dmax::Answer(0,true,2)==2 && dmax::Answer(0,false,0)==5
        && dmax::Answer(0,true,0)==5 && dmax::Answer(0,true,9)==5 && dmax::Answer(1,false,0)==5,
        "the answer is the choice, else the NVIDIA app's value, else 5 (no limit)");
    auto setting=std::make_unique<dlssg_preset::Setting>();
    setting->version=dlssg_preset::kSettingVersion;
    verify(dmax::OverrideRead(dmax::kSettingId,dlssg_preset::kSettingNotFound,*setting,3)
        && setting->id==dmax::kSettingId && setting->type==0 && setting->current.dword==3
        && setting->version==dlssg_preset::kSettingVersion,"a 4x limit fills a not-found key with 3 generated frames");
    verify(!dmax::OverrideRead(dmax::kSettingId,dlssg_preset::kSettingNotFound,*setting,0)
        && !dmax::OverrideRead(dmax::kSettingId,dlssg_preset::kSettingNotFound,*setting,6),
        "an answer outside 1..5 is never written");
    *setting=dlssg_preset::Setting{};
    setting->version=dlssg_preset::kSettingVersion; setting->id=dmax::kSettingId; setting->current.dword=2;
    uint32_t driver=0;
    verify(dmax::DriverValue(dmax::kSettingId,dlssg_preset::kOk,*setting,driver) && driver==2,
        "the NVIDIA app's 3x limit reads as 2 generated frames");
    verify(dmax::OverrideRead(dmax::kSettingId,dlssg_preset::kOk,*setting,5) && setting->current.dword==5,
        "a chosen 6x limit replaces the NVIDIA app's 3x");
    setting->type=1;
    verify(!dmax::OverrideRead(dmax::kSettingId,dlssg_preset::kOk,*setting,3) && setting->current.dword==5,
        "a non-DWORD answer is left alone");
    setting->type=0; setting->version=1;
    verify(!dmax::OverrideRead(dmax::kSettingId,dlssg_preset::kSettingNotFound,*setting,3),
        "an unknown structure version is left alone");
    setting->version=dlssg_preset::kSettingVersion;
    verify(!dmax::OverrideRead(0x10E41DF1u,dlssg_preset::kSettingNotFound,*setting,3),
        "another key (the DLSS-G preset) is left alone");
    verify(!dmax::OverrideRead(dmax::kSettingId,-1,*setting,3),"a driver error is left alone");
    verify(dmax::Received(true,3,true,1)==3 && dmax::Received(false,5,true,1)==1
        && dmax::Received(false,5,false,7)==0,"the plug-in receives our answer, else the driver's, else nothing");
    verify(dmax::Ceiling(5,0)==6 && dmax::Ceiling(5,3)==4 && dmax::Ceiling(3,5)==4 && dmax::Ceiling(0,3)==0
        && dmax::Ceiling(9,3)==0,"Dynamic's ceiling is min(received, maximum) + 1, unknown without a maximum");
    verify(!dmax::RestartRequired(false,0,4,false,0,5),"no read yet: the next start reads the choice");
    verify(dmax::RestartRequired(true,5,4,false,0,5),"the plug-in still at no limit after 4x is chosen differs");
    verify(!dmax::RestartRequired(true,3,4,false,0,5),"the limit the plug-in holds needs nothing");
    verify(!dmax::RestartRequired(true,0,6,false,0,5),"6x over a plug-in with no limit is the same limit");
    verify(dmax::RestartRequired(true,3,0,false,0,5),"no limit while the plug-in holds 4x differs");
    verify(!dmax::RestartRequired(true,2,0,true,2,5),"no limit over the NVIDIA app's 3x it holds is the same");
    verify(dmax::RestartRequired(true,2,5,false,0,0),"without a known maximum, values are compared as held");

    // dmfgmax.2: the live copy, decoded from the pinned SDK's own plug-ins (2.14.1 production = the build in
    // Cyberpunk, Witcher 3 and RTXMFG-Streamline; and its development build), mapped without running them.
    namespace live=dynamic_max_live;
    struct Expected { const char* file; uint32_t slot, block; };
    const Expected plugins[]{{"/bin/x64/sl.dlss_g.dll",0x94540,0x44d8},
        {"/bin/x64/development/sl.dlss_g.dll",0xc4718,0x55c8}};
    for(const auto& plugin : plugins)
    {
        const std::string path=std::string(MFG_TEST_STREAMLINE_ROOT)+plugin.file;
        HMODULE image=LoadLibraryExA(path.c_str(),nullptr,DONT_RESOLVE_DLL_REFERENCES);
        verify(image!=nullptr,"the SDK plug-in maps (a missing fixture fails)");
        if(!image) { std::printf("  missing %s (error %lu)\n",path.c_str(),GetLastError()); continue; }
        const live::Layout layout=live::Decode(image);
        std::printf("  %s: %s slot=+0x%X block=+0x%X value=+0x%X latch=+0x%X\n",plugin.file,
            live::FailureName(layout.failure),layout.slotRva,layout.block,layout.value,layout.latch);
        verify(static_cast<bool>(layout) && layout.slotRva==plugin.slot && layout.block==plugin.block
            && layout.value==0x2c && layout.latch==0x40,"the limit's copy decodes to the traced global and offsets");
        if(!layout) { FreeLibrary(image); continue; }
        // A stand-in context behind the plug-in's own global: keys read, limit set, 5 (our no-limit answer).
        const size_t bytes=layout.block+0x100;
        auto* context=static_cast<uint8_t*>(VirtualAlloc(nullptr,bytes,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE));
        auto* slot=reinterpret_cast<uintptr_t*>(reinterpret_cast<uint8_t*>(image)+layout.slotRva);
        DWORD protection=0;
        const bool slotWritable=context && (VirtualProtect(slot,sizeof(*slot),PAGE_READWRITE,&protection)
            || VirtualProtect(slot,sizeof(*slot),PAGE_WRITECOPY,&protection));
        verify(slotWritable,"the stand-in context is placed behind the plug-in's global");
        if(!slotWritable) { FreeLibrary(image); continue; }
        uint8_t* block=context+layout.block;
        auto value=[&]() { uint32_t v=0; std::memcpy(&v,block+layout.value,sizeof(v)); return v; };
        auto put=[&](uint32_t v) { std::memcpy(block+layout.value,&v,sizeof(v)); };
        block[layout.latch]=1; block[layout.value+4]=1; put(5);
        *slot=reinterpret_cast<uintptr_t>(context);
        auto r=live::Write(image,layout,1u<<5,3);
        verify(r.failure==live::Failure::eNone && r.before==5 && r.after==3 && value()==3,
            "5 (no limit) we answered becomes 3 (4x) live");
        r=live::Write(image,layout,1u<<5,1);
        verify(r.failure==live::Failure::eUnexpected && value()==3,"a value we neither answered nor wrote is left");
        r=live::Write(image,layout,(1u<<5)|(1u<<3),1);
        verify(r.failure==live::Failure::eNone && value()==1,"our own last write (3) is accepted: 2x live");
        r=live::Write(image,layout,1u<<1,1);
        verify(r.failure==live::Failure::eNone && r.before==1 && value()==1,"the value already held is a no-op");
        block[layout.value+4]=0;
        r=live::Write(image,layout,1u<<1,4);
        verify(r.failure==live::Failure::eNotSet && value()==1,"an unset limit (startup read not ours) is left");
        block[layout.value+4]=1; block[layout.latch]=0;
        r=live::Write(image,layout,1u<<1,4);
        verify(r.failure==live::Failure::eNotRead && value()==1,"keys not read yet: left");
        block[layout.latch]=1;
        r=live::Write(image,layout,1u<<1,0);
        verify(r.failure!=live::Failure::eNone && value()==1,"0 is never written");
        *slot=0;
        r=live::Write(image,layout,1u<<1,4);
        verify(r.failure==live::Failure::eNoContext && value()==1,"no context yet (plug-in not started): left");
        VirtualProtect(slot,sizeof(*slot),protection,&protection);
        VirtualFree(context,0,MEM_RELEASE);
        FreeLibrary(image);
    }
    verify(live::Decode(GetModuleHandleW(L"kernel32.dll")).failure==live::Failure::eNoKey,
        "a module without the key is not a plug-in to change");
    std::printf("COMPLETE Dynamic availability checks=%u failures=%u\n",checks,failures);
    return failures?1:0;
}
