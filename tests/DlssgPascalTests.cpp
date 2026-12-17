#include "FrameGen/DlssgPascalSwitch.h"
#include "FrameGen/DlssgPascalCapture.h"
#include "FrameGen/DlssgPascalSchedule.h"
#include "FrameGen/DlssgPascalRuntimeState.h"
#include "FrameGen/DlssgPascalPresent.h"
#include <memory>
#include <sstream>
#include "FrameGen/DlssgPascalContract.h"
#include "FrameGen/ResearchNgxParameters.h"
#include "FrameGen/NgxModulePathHook.h"
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace TheosRenderPipeline;
static void Require(bool ok,const char* message) { if (!ok) { std::fprintf(stderr,"FAIL: %s\n",message);std::exit(1); } }
template<class T> void Put(std::vector<unsigned char>& bytes,std::size_t at,T value) { std::memcpy(bytes.data()+at,&value,sizeof(value)); }
static std::vector<unsigned char> Fixture()
{
    using namespace DlssgPascal;
    const std::string padded="--abcd____efgh";
    std::ostringstream packed;
    Require(WriteCaptureRows(packed,padded,2,8,1,2) && packed.str()=="abcdefgh","readback strips offset and row padding");
    for(auto [offset,pitch,width,height]:{std::array<std::size_t,4>{2,8,1,3},{2,3,1,1},{14,8,1,1},{0,8,0,1},{0,8,1,0}}) {
        std::ostringstream rejected;Require(!WriteCaptureRows(rejected,padded,offset,pitch,width,height) && rejected.str().empty(),"invalid readback footprint writes nothing");
    }

    std::vector<unsigned char> bytes(kPackBytes);std::memcpy(bytes.data(),"TRPNRK1\0",8);Put(bytes,8,1u);Put(bytes,12,70u);
    const auto nibble=[](char c) { return c<='9'?c-'0':c-'A'+10; };
    for(unsigned i=0;i<32;++i) { bytes[16+i]=static_cast<unsigned char>(nibble(kProviderSha[2*i])*16+nibble(kProviderSha[2*i+1])); }
    std::size_t end=48+70*24;
    for(unsigned i=0;i<70;++i) {
        const auto offset=(end+255)&~std::size_t(255);const auto size=i==69?bytes.size()-offset:std::size_t(88);
        Put(bytes,48+i*24,kPrograms[i].rva);Put(bytes,52+i*24,kPrograms[i].bytes);Put(bytes,56+i*24,static_cast<unsigned long long>(offset));Put(bytes,64+i*24,static_cast<unsigned long long>(size));
        Put(bytes,offset,0xBA55ED50u);Put(bytes,offset+4,0x00100001u);Put(bytes,offset+8,static_cast<unsigned long long>(size-16));
        Put(bytes,offset+16,static_cast<unsigned short>(2));Put(bytes,offset+20,64u);Put(bytes,offset+24,static_cast<unsigned long long>(size-80));Put(bytes,offset+44,61u);
        end=offset+size;
    }
    return bytes;
}
int wmain(int argc,wchar_t** argv)
{
    using namespace DlssgPascal;
    {
        using P = TheosRenderPipeline::FrameGenerationProvider;
        for (auto provider : {P::NVIDIA, P::XeFG, P::ANR}) {
            Require(!ReuseWithXeFG(provider, P::ANR, true) && !ReuseWithXeFG(P::ANR, provider, true),
                "ANR owns a separate three-buffer chain in either direction");
        }
        for (auto from : {P::NVIDIA,P::XeFG}) {
            const auto to=from==P::NVIDIA?P::XeFG:P::NVIDIA;
            Require(ReuseWithXeFG(from, to, true) && !ReuseWithXeFG(from, to, false),
                "Pascal and XeFG reuse requires compatible immutable tearing flags");
            Require(PlanSwitch(from,to,true,true,false,true,false)==SwitchAction::Wait,"loading defers either direction");
            Require(PlanSwitch(from,to,false,false,false,true,false)==SwitchAction::Wait,"no camera defers either direction");
            Require(PlanSwitch(from,to,false,true,true,true,false)==SwitchAction::Refuse,"latched failure never replaces either owner");
            Require(PlanSwitch(from,to,false,true,false,false,false)==SwitchAction::Refuse,"unsupported target retains current presenter");
            Require(PlanSwitch(from,to,false,true,false,true,true)==SwitchAction::Keep,"pending replacement holds its target through retries");
            auto current=from;
            unsigned replacements=0;
            for(unsigned n=0;n<20;++n) {
                const auto request=current==P::NVIDIA?P::XeFG:P::NVIDIA;
                // Multiple UI changes while loading collapse to the last request.
                Require(PlanSwitch(current,request,true,true,false,true,false)==SwitchAction::Wait,"rapid loading requests do not tear down");
                Require(PlanSwitch(current,current,false,true,false,true,false)==SwitchAction::Keep,"cancelled request creates no presenter");
                Require(PlanSwitch(current,request,false,true,false,true,false)==SwitchAction::Replace,"latest completed-world request switches");
                current=request;++replacements;
                Require(PlanSwitch(current,current,true,false,false,true,false)==SwitchAction::Keep,"reload after switch preserves selected owner");
            }
            Require(current==from && replacements==20,"both directions remain usable across repeated switches and reloads");
        }
        for(unsigned failure=0;failure<4;++failure) {
            unsigned calls=0;
            const auto result=RetireForSwitch(
                [&] {Require(++calls==1,"worker collected first");return failure==1?E_FAIL:S_FALSE;},
                [&] {Require(++calls==2,"presentation queue joined before retirement");return failure==2?E_FAIL:S_OK;},
                [&] {Require(++calls==3,"owner timelines retire last");return failure==3?E_FAIL:S_OK;});
            Require(failure ? FAILED(result) && calls==failure : result==S_OK && calls==3,"failure never advances past uncertain ownership; cancellation may retire");
        }
        Require(SupportedOutput(1920,1080,28) && SupportedOutput(2560,1440,87),"qualified pack extents admitted");
        Require(!SupportedOutput(1280,720,28) && !SupportedOutput(1920,1080,24),"unsupported geometry/HDR greyed before replacement");
        Require(!LayersUnavailable(false,true,0),"dedicated UI layer admits generation");
        Require(LayersUnavailable(true,true,0) && LayersUnavailable(false,true,1) && LayersUnavailable(false,false,0),
            "routes without a separate UI layer are refused with a reason instead of idling at x1");
    }
    {
        NativeSchedule s;
        Require(!s.Begin(1,false,false,true) && !s.Begin(1,true,true,true) && !s.Begin(1,true,false,false),"loading/reset/missing UI passthrough");
        const auto t=s.Begin(1,true,false,true);Require(t.has_value(),"world pair accepted");
        Require(!s.Begin(2,true,false,true) && s.Retained(),"in-flight inputs cannot be overwritten");
        Require(!s.Submitted(*t,0) && !s.Submitted(*t,NativeSchedule::Removed) && s.Submitted(*t,10),"whole output requires nonzero fence");
        Require(!s.Next(*t,9,0,2) && !s.Next(*t,NativeSchedule::Removed,0,2),"partial output/device removal cannot be presented");
        Require(!s.Next(*t,10,2,2) && !s.Next(*t,10,0,0),"native index validated");
        const auto g=s.Next(*t,10,1,2);Require(g && g->image==NativeSchedule::Image::Generated && g->nativeIndex==1,"generated first at queried index");
        Require(!s.Next(*t,10,0,2) && !s.Retire(100),"one output in flight; no early release");
        Require(!s.Presented(*g,0,true) && s.Presented(*g,11,true),"copy retirement requires a published reader fence");
        const auto r=s.Next(*t,10,1,2);Require(r && r->image==NativeSchedule::Image::Real && r->nativeIndex==1,"real uses fresh native query even if index repeats");
        Require(!s.Presented(*g,12,true) && s.Presented(*r,12,true),"stale generated completion rejected");
        Require(!s.Next(*t,12,0,2) && !s.Retire(11) && s.Retire(12),"pair consumed once, retained through final copy");
        Require(!s.Begin(1,true,false,true),"duplicate application frame rejected");
        const auto newer=s.Begin(2,true,false,true);Require(newer && !s.Next(*t,100,0,2),"stale ticket rejected");
    }
    for (unsigned boundary=0;boundary<3;++boundary) {
        NativeSchedule s;const auto t=*s.Begin(1,true,false,true);Require(s.Submitted(t,1),"reset fixture submitted");
        if(boundary) { const auto g=*s.Next(t,1,0,2);Require(s.Presented(g,2,true),"generated submitted before transition"); }
        if(boundary==2) { const auto r=*s.Next(t,1,1,2);s.Invalidate();Require(!s.Retire(100),"reset retains issued real output");Require(s.Presented(r,3,true),"issued real copy accounted after reset"); }
        else s.Invalidate();
        Require(!s.Next(t,100,0,2) && !s.Retire(0) && s.Retire(3),"transition suppresses stale pair but waits for all submitted work");
        const auto n=*s.Begin(2,true,false,true);Require(n.epoch!=t.epoch,"new epoch after transition");
    }
    {
        NativeSchedule s;const auto t=*s.Begin(1,true,false,true);Require(s.Submitted(t,1),"issued generated reset fixture");
        const auto g=*s.Next(t,1,0,2);s.Invalidate();
        Require(!s.Retire(100) && s.Presented(g,2,true) && s.Retire(2),"transition during generated submission retires without scheduling stale real");
    }
    {
        NativeSchedule s;const auto t=*s.Begin(1,true,false,true);Require(s.Submitted(t,1),"failure fixture");
        const auto g=*s.Next(t,1,0,2);Require(s.Presented(g,2,false),"occlusion/failure aborts pair");
        Require(!s.Next(t,100,1,2) && s.Retire(2),"no extra real Present after unsuccessful generated Present");
        const auto n=*s.Begin(2,true,false,true);Require(s.Submitted(n,3),"second pair");s.Fail();
        Require(s.Failed() && s.Retained() && !s.Retire(100) && !s.Next(n,100,0,2) && !s.Begin(3,true,false,true),"failure retains resources and refuses restart");
    }
    {
        const ImageShape c{1920,1080,RGBA8},d{1280,720,FloatDepth},m{1280,720,FloatMotion};
        Require(CompatibleScene(c,d,m,c),"finished SDR scene/UI and matching active guides accepted");
        for(unsigned change=0;change<7;++change) {
            auto u=c;
            switch(change) {case 0:u.width=1280;break;case 1:u.height=720;break;case 2:u.format=24;break;
                case 3:u.samples=4;break;case 4:u.layers=2;break;case 5:u.readable=false;break;case 6:u.mips=2;break;}
            Require(!CompatibleScene(c,d,m,u),"UI/format/allocation change passes through without stale scene");
        }
        auto wrong=d;wrong.width=1024;Require(!CompatibleScene(c,wrong,m,c),"mismatched guides are not a current finished scene");
        auto hdr=c;hdr.format=24;Require(!CompatibleScene(hdr,d,m,hdr),"HDR safely bypasses SDR-only research evaluation");
    }
    for(unsigned mask=0;mask<16;++mask) {
        Require(SelectNativePresenter(mask&1,mask&2,mask&4,mask&8)==(mask==15),
            "native requires compiled Universal, research enable, separate opt-in, physical Pascal");
    }
    {
        SlotLease beforeRecording;
        Require(beforeRecording.Acquire() && beforeRecording.RefuseUnsubmitted() && !beforeRecording.held,
            "pre-submit allocation refusal can demote without stranding a GPU lease");
        SlotLease submitted;
        Require(submitted.Acquire() && submitted.Submitted(1) && !submitted.RefuseUnsubmitted() && submitted.held,
            "submitted reader cannot use allocation-refusal recovery");
        SlotLease uncertain;
        Require(uncertain.Acquire(),"uncertain allocation fixture");uncertain.Fail();
        Require(!uncertain.RefuseUnsubmitted() && uncertain.held,"failed submission keeps process-resident retention");
    }
    for(bool pair:{false,true}) for(unsigned repeat:{0u,1u}) {
        unsigned preparations{},finishes{},queries{},presents{},gameIndex=1;
        std::vector<unsigned> used;
        const auto hr=PresentApplication([&] {++preparations;return S_OK;},[&] {return pair;},
            [&] {return queries++==0?1u:repeat;},[&](unsigned native,bool generated,unsigned output) {
                Require(gameIndex==1 && generated==pair && output==presents,"game source fixed throughout application frame");
                used.push_back(native);++presents;return S_OK;
            },[&](HRESULT result) {++finishes;gameIndex=0;return result;});
        Require(hr==S_OK && preparations==1 && finishes==1 && queries==presents && presents==(pair?2u:1u),
            "one preparation/NR and finish; fresh native query for every output");
        Require(used[0]==1 && (!pair || used[1]==repeat),"fresh repeated or rotated native index honored");
    }
    for(auto failure:{E_FAIL,DXGI_STATUS_OCCLUDED}) {
        unsigned outputs{},finishes{};
        const auto result=PresentApplication([] {return S_OK;},[] {return true;},[] {return 0u;},
            [&](unsigned,bool,unsigned) {++outputs;return failure;},[&](HRESULT hr) {++finishes;return hr;});
        Require(result==failure && outputs==1 && finishes==1,"failed/occluded generated Present stops pair and finishes once");
    }
    {
        OwnerTimeline timeline;
        SlotLease slot;NativeSchedule schedule;
        auto resource=std::make_shared<int>(42);std::weak_ptr<int> weak=resource;
        std::shared_ptr<int> retained;
        Require(slot.Acquire(),"acquire before recording owns all resources");retained=resource;resource.reset();
        const auto ticket=*schedule.Begin(1,true,false,true);
        const auto ready=timeline.Reserve();Require(timeline.Publish(ready,true) && slot.Submitted(ready) && schedule.Submitted(ticket,ready),"whole evaluation publishes owner fence");
        Require(!slot.Release(timeline,ready) && !weak.expired(),"ready output retained until BOTH readers close");
        Require(!schedule.NextQueued(ticket,ready+1,0,2),"unrelated work/future fence cannot publish output");
        for(unsigned i=0;i<2;++i) {
            const auto output=*schedule.NextQueued(ticket,ready,i,2);
            const auto copy=timeline.Reserve();Require(timeline.Publish(copy,true) && slot.Submitted(copy),"composition shares strictly monotonic owner timeline");
            Require(schedule.Presented(output,copy,true),"ordered copy accounted");
        }
        slot.Close();
        Require(!slot.Release(timeline,slot.last-1) && !slot.Release(timeline,OwnerTimeline::Removed) && !weak.expired(),"partial/removed completion cannot release actual reference");
        Require(schedule.Retire(slot.last) && slot.Release(timeline,slot.last),"last reader retires complete resource set");retained.reset();
        Require(weak.expired() && slot.Acquire(),"retired resource releases, slot can be reused");
    }
    {
        // The observed late-NR state: producer completion is 3, presentation
        // completed readers 1..4, but old return signals 6/8 sit after later NR.
        OwnerTimeline producer;
        for(unsigned value=1;value<=9;++value) Require(producer.Publish(producer.Reserve(),true),"producer queue submits ahead");
        std::array<SlotLease,4> oldSlots, slots;
        for(unsigned i=0;i<4;++i) {
            Require(oldSlots[i].Acquire() && slots[i].Acquire(),"four slots, no ring expansion");
            const auto whole=i<3?i+2:9;
            Require(oldSlots[i].Submitted(whole) && slots[i].Submitted(whole),"whole work recorded");
            if(i<2) {
                Require(oldSlots[i].Submitted(6+2*i),"old return publication behind later producer work");
                Require(slots[i].ReaderSubmitted(2+2*i),"reader publication on presentation queue");
                oldSlots[i].Close();slots[i].Close();
            }
        }
        unsigned oldReleased{},released{};
        for(unsigned i=0;i<4;++i) {oldReleased+=oldSlots[i].Release(producer,3);released+=slots[i].Release(producer,3,4);}
        Require(oldReleased==0 && released==2,"old timeline exhausts ring despite finished readers; independent fences release only finished slots");
        Require(!slots[2].Release(producer,9,100) && !slots[3].Release(producer,9,100),"outstanding pairs stay retained");
        NativeSchedule schedule; SlotLease slot;
        Require(slot.Acquire() && slot.Submitted(9),"independent-domain fixture");
        const auto ticket=*schedule.Begin(1,true,false,true);
        Require(schedule.Submitted(ticket,9),"whole readiness on producer domain");
        for(unsigned i=0;i<2;++i) {
            const auto output=*schedule.NextQueued(ticket,9,i,2);
            Require(slot.ReaderSubmitted(i+1) && schedule.Presented(output,i+1,true),"reader fence may be numerically smaller than producer fence");
        }
        slot.Close();
        Require(!slot.Release(producer,8,2) && !slot.Release(producer,9,1) && !slot.Release(producer,9,OwnerTimeline::Removed),"both independent completions required; removed reader never releases");
        Require(!schedule.Retire(8,2) && !schedule.Retire(9,1) && schedule.Retire(9,2) && slot.Release(producer,9,2),"schedule and resource lease retire the same two domains");
        Require(slot.Acquire() && slot.Submitted(9) && slot.ReaderSubmitted(3),"failed reader fixture");
        slot.Fail();slot.Close();Require(!slot.Release(producer,9,100),"uncertain composition signal retains resources permanently");
    }
    for(unsigned failedStage=0;failedStage<3;++failedStage) {
        OwnerTimeline timeline;SlotLease slot;Require(slot.Acquire(),"failure slot acquired");
        for(unsigned i=0;i<=failedStage;++i) {
            auto value=timeline.Reserve();const bool signal=i!=failedStage;
            const bool published=timeline.Publish(value,signal);
            if(signal) Require(published && slot.Submitted(value),"prior successful submission");
            else Require(!published,"failed signal after submit never publishes completion");
        }
        slot.Fail();slot.Close();
        Require(timeline.Failed() && !timeline.Reserve() && !slot.Release(timeline,1000) && !slot.Acquire(),
            "failure during Evaluate/generated/real signal permanently retains slot");
    }
    {
        OwnerTimeline timeline;std::array<SlotLease,3> slots;
        for(auto& slot:slots) {Require(slot.Acquire(),"ring slot acquired");auto v=timeline.Reserve();Require(timeline.Publish(v,true)&&slot.Submitted(v),"ring queued");slot.Close();}
        for(auto& slot:slots) Require(!slot.Acquire()&&!slot.Release(timeline,0),"full ring passes through without overwriting outstanding input/timestamps");
        Require(slots[0].Release(timeline,1) && slots[0].Acquire() && !slots[1].Release(timeline,1),"only retired slot may collect timestamps and be reused");
    }
    Require(EnabledValue(L"1") && !EnabledValue(L"true") && !EnabledValue(L"11") && !EnabledValue(L""),"strict startup opt-in");
    auto bytes=Fixture();Replacements records{};Require(ReadPack(bytes,records),"complete synthetic manifest accepted");
    const auto expectReject=[&](std::size_t offset) { auto changed=bytes;changed[offset]^=1;Require(!ReadPack(changed,records),"mutated manifest rejected");for(auto r:records)Require(!r.bytes,"no partial table escapes rejection"); };
    expectReject(0);expectReject(8);expectReject(12);expectReject(16);expectReject(48);expectReject(52);expectReject(56);expectReject(64);expectReject(1792);expectReject(1792+44);
    for(auto length:{std::size_t(0),std::size_t(47),bytes.size()-1})Require(!ReadPack(std::span(bytes).first(length),records),"truncated pack rejected");
    auto trailing=bytes;trailing.push_back(0);Require(!ReadPack(trailing,records),"trailing bytes rejected");
    TheosRenderPipeline::ResearchParameters p;unsigned u=999;float f{};void* ptr{};int token{};
    Require(NVSDK_NGX_FAILED(p.Get("absent",&u)) && u==999,"missing key preserves destination");
    p.Set("number",12u);Require(NVSDK_NGX_SUCCEED(p.Get("number",&f)) && f==12.f,"numeric conversion");
    p.Set("pointer",static_cast<void*>(&token));Require(NVSDK_NGX_SUCCEED(p.Get("pointer",&ptr)) && ptr==&token,"pointer roundtrip");
    Require(NVSDK_NGX_FAILED(p.Get("pointer",&u)) && NVSDK_NGX_FAILED(p.Get("number",&ptr)),"pointer/numeric types remain separate");
    p.Reset();Require(!p.Count() && NVSDK_NGX_FAILED(p.Get("number",&u)),"independent reset");
    Require(argc==3,"two hook fixture DLL paths supplied");
    const auto first=LoadLibraryW(argv[1]),second=LoadLibraryW(argv[2]);Require(first && second && first!=second,"distinct provider modules loaded");
    using Read=DWORD(*)(HMODULE,wchar_t*,DWORD);
    const auto read1=reinterpret_cast<Read>(GetProcAddress(first,"ReadCallerPath")),read2=reinterpret_cast<Read>(GetProcAddress(second,"ReadCallerPath"));Require(read1 && read2,"fixture exports");
    NgxHost::ModulePathHook h1,h2,shared,conflict;
    Require(h1.Install(first,L"C:\\core-one\\_nvngx.dll") && h2.Install(second,L"C:\\core-two\\_nvngx.dll"),"simultaneous per-module hooks");
    Require(shared.Install(first,L"C:\\core-one\\_nvngx.dll") && !conflict.Install(first,L"C:\\wrong\\_nvngx.dll"),"reference ownership and conflicting identity");
    wchar_t text[1024]{};read1(GetModuleHandleW(nullptr),text,1024);Require(std::wstring(text)==L"C:\\core-one\\_nvngx.dll","first provider path");
    read2(GetModuleHandleW(nullptr),text,1024);Require(std::wstring(text)==L"C:\\core-two\\_nvngx.dll","second provider path");
    read1(first,text,1024);Require(std::wstring(text).find(L"NgxHookOne.dll")!=std::wstring::npos,"self-module identity preserved");
    Require(h1.Restore(),"release shared ownership");read1(GetModuleHandleW(nullptr),text,1024);Require(std::wstring(text)==L"C:\\core-one\\_nvngx.dll","remaining owner retains hook");
    Require(shared.Restore(),"restore first provider");read2(GetModuleHandleW(nullptr),text,1024);Require(std::wstring(text)==L"C:\\core-two\\_nvngx.dll","second provider unaffected");
    Require(h2.Restore(),"restore second provider");
    FreeLibrary(first);FreeLibrary(second);std::puts("PASS: pack rejection, parameters, simultaneous module hooks");return 0;
}
