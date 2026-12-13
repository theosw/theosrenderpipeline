#include "FrameGen/DlssgPascalPacing.h"
#include "FrameGen/DlssgPascalSchedule.h"
#include "FrameGen/DlssgPascalRuntimeState.h"
#include "FrameGen/PresentationVSync.h"
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

using namespace TheosRenderPipeline::DlssgPascal;
static void Require(bool ok, const char* what)
{
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); std::exit(1); }
}
static bool Near(double a, double b, double tolerance = 1) { return std::abs(a - b) <= tolerance; }
int main()
{
    MidpointPacing pacing;
    double now = 1000000;
    MidpointPacing::Plan plan;
    for (int i=0;i<40;++i) plan=pacing.Observe(now+=50000,true);
    Require(Near(plan.intervalUs,50000) && Near(plan.holdUs,25000),"20 Hz base gets a 25 ms second-output offset");
    plan=pacing.Observe(now+=180000,true);
    Require(Near(plan.intervalUs,50000),"one streaming hitch does not become the base prediction");
    for (int i=0;i<12;++i) plan=pacing.Observe(now+=20000,true);
    Require(Near(plan.intervalUs,20000),"rate increase converges promptly without a lasting old cap");
    for (int i=0;i<12;++i) plan=pacing.Observe(now+=80000,true);
    Require(Near(plan.holdUs,40000),"rate decrease converges to the midpoint");
    for (int i=0;i<40;++i) plan=pacing.Observe(now+=(i%2?75000:25000),true);
    Require(Near(plan.intervalUs,50000),"alternating NR costs predict the pair mean, not either phase");
    for (int i=0;i<40;++i) plan=pacing.Observe(now+=(i%4==0?53000:i%4==1?47000:50000),true);
    Require(Near(plan.intervalUs,50000,1500),"jitter does not chase each individual interval");
    plan=pacing.Observe(now+=50000,true,33000);
    Require(Near(plan.holdUs,33000),"existing explicit output cap remains the lower bound");
    Require(pacing.Observe(now,false).intervalUs==0,"loading/reset/missing UI passthrough forgets old history");
    Require(pacing.Observe(now+=50000,true).holdUs==0,"resumption primes without a stale hold");
    Require(pacing.Observe(std::numeric_limits<double>::quiet_NaN(),true).holdUs==0,"invalid clock resets");
    for(int i=0;i<12;++i) pacing.Observe(now+=50000,true);
    Require(pacing.Observe(now+=400000,true).holdUs==0,"long loading gap resets");
    Require(pacing.Observe(now-1,true).holdUs==0,"clock reversal resets");

    // The next evaluation can be submitted while the preceding real output is
    // held, but that old slot must stay pinned through its own acknowledgement.
    OwnerTimeline timeline;
    SlotLease oldSlot,newSlot;
    NativeSchedule oldSchedule,newSchedule;
    Require(oldSlot.Acquire() && newSlot.Acquire(),"independent retained slots");
    const auto oldTicket=*oldSchedule.Begin(1,true,false,true);
    const auto newTicket=*newSchedule.Begin(2,true,false,true);
    auto publish=[&](SlotLease& slot) {const auto f=timeline.Reserve();Require(timeline.Publish(f,true)&&slot.Submitted(f),"one producer fence timeline");return f;};
    auto f=publish(oldSlot);Require(oldSchedule.Submitted(oldTicket,f),"old whole evaluation");
    const auto gen=*oldSchedule.NextQueued(oldTicket,f,0,2);
    Require(oldSchedule.Presented(gen,publish(oldSlot),true),"old generated released");
    const auto real=*oldSchedule.NextQueued(oldTicket,oldSlot.whole,1,2);
    publish(oldSlot);
    f=publish(newSlot);Require(newSchedule.Submitted(newTicket,f),"next GPU evaluation submitted before old real release");
    Require(!oldSlot.Releasable(timeline,f)&&!oldSchedule.Retire(f),"GPU-ready does not release a held native output");
    Require(oldSchedule.Presented(real,oldSlot.last,true),"held real receipt acknowledges only its own slot");
    oldSlot.Close();
    Require(oldSchedule.Retire(f)&&oldSlot.Release(timeline,f)&&newSlot.held,"old acknowledgement preserves newer active slot");
    Require(!oldSchedule.Presented(real,oldSlot.last,true),"duplicate deferred receipt rejected");

    // Real worker with synthetic readiness: no graphics device, no GPU work.
    // Events establish ordering; elapsed-time tolerances aren't the assertion.
    PacedPresent worker;
    HANDLE entered=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    std::atomic_bool ready{}, valid{true}; std::atomic_int presents{};
    PacedPresent::Result receipt;
    const auto owner=GetCurrentThreadId(); DWORD completedOn{};
    const auto job=[&](HRESULT output=S_OK) {
        PacedPresent::Job value;
        value.ready=[&] {SetEvent(entered);return ready.load()?S_OK:S_FALSE;};
        value.valid=[&] {return valid.load();};
        value.pairOutput=[&,output](unsigned) {++presents;Require(GetCurrentThreadId()!=owner,"native release runs off the render thread");return output;};
        value.complete=[&](const auto& r) {receipt=r;completedOn=GetCurrentThreadId();};
        value.minimumOutputUs=2000;
        return value;
    };
    Require(worker.Submit(job())==S_OK,"worker accepts one job");
    Require(WaitForSingleObject(entered,3000)==WAIT_OBJECT_0,"worker reached GPU readiness");
    Require(presents==0,"render thread continues while GPU readiness is pending");
    Require(worker.MakeRoom()==S_OK && presents==0,"one held pair does not block another GPU submission");
    Require(worker.Submit(job())==S_OK,"one queued pair preserves production across a short NR phase");
    Require(worker.Submit(job())==E_UNEXPECTED,"bounded queue refuses a third pending pair");
    ready=true;
    Require(worker.MakeRoom()==S_OK && worker.Collect()==S_OK && presents==4,"both retained pairs complete in order");
    Require(completedOn==owner,"backend completion stays on collecting thread");
    ready=false; // Keep cancellation deterministic even if this thread is descheduled.
    Require(worker.Submit(job())==S_OK,"submit next frame");
    Require(worker.Collect(true)==S_FALSE && presents==4,"resize/loading cancel cannot release stale real output");
    valid=false;
    Require(worker.Submit(job())==S_OK && worker.Collect()==S_FALSE && presents==4,"scene epoch invalidation cancels");
    valid=true; ready=true;
    Require(worker.Submit(job(E_FAIL))==S_OK && worker.Collect()==E_FAIL && presents==5,"native Present failure propagates");
    auto failure=job(); failure.ready=[] {return E_FAIL;};
    Require(worker.Submit(std::move(failure))==S_OK && worker.Collect()==E_FAIL && presents==5,"GPU readiness failure never presents");
    auto exception=job(); exception.pairOutput=[](unsigned)->HRESULT {throw 1;};
    Require(worker.Submit(std::move(exception))==S_OK && worker.Collect()==E_FAIL,"worker exception completes, never strands collector");
    Require(worker.Submit(job())==S_OK && worker.Collect()==S_OK,"worker remains joinable after failure receipt");
    Require(worker.Collect()==S_OK,"receipt consumed exactly once");
    auto timed=job(); timed.minimumOutputUs=2000;
    std::array<double,2> releases{};
    timed.pairOutput=[&](unsigned output) {releases[output]=PacedPresent::NowUs();return S_OK;};
    Require(worker.Submit(std::move(timed))==S_OK && worker.Collect()==S_OK && releases[1]-releases[0]>=1990,
        "high-resolution timer preserves the output deadline when the next CPU frame is merely queued");
    worker.Reset();
    std::vector<double> cappedReleases;
    for (unsigned frame=0; frame<2; ++frame) {
        auto capped=job(); capped.minimumOutputUs=3000;
        capped.pairOutput=[&](unsigned) {cappedReleases.push_back(PacedPresent::NowUs());return S_OK;};
        Require(worker.Submit(std::move(capped))==S_OK && worker.Collect()==S_OK,"explicit cap completes");
    }
    for (unsigned i=1; i<cappedReleases.size(); ++i)
        Require(cappedReleases[i]-cappedReleases[i-1]>=2990,"explicit cap applies within AND between pairs");
    worker.Reset();
    // A cap at a base rate is still an OUTPUT cap: x2 produces half as many
    // application frames. VSync and tearing never change the timer's units.
    using namespace TheosRenderPipeline::SourceDLSSG;
    for (const auto mode : {VSyncMode::On, VSyncMode::Off})
    for (bool tearing : {false, true}) {
        const auto policy = ResolveVSync({mode, false, tearing}, 1, 0, true);
        Require(policy.sync == (mode == VSyncMode::On ? 1u : 0u), "native VSync policy");
        Require(bool(policy.flags & DXGI_PRESENT_ALLOW_TEARING) == (mode == VSyncMode::Off && tearing), "native legal tearing");
        std::array<double, 4> times{};
        unsigned index{};
        for (int frame=0; frame<2; ++frame) {
            auto capped=job(); capped.minimumOutputUs=1000000.0/60.0;
            capped.pairOutput=[&](unsigned) {times[index++]=PacedPresent::NowUs();return S_OK;};
            Require(worker.Submit(std::move(capped))==S_OK && worker.Collect()==S_OK,"60 output FPS pair completes");
        }
        for (unsigned i=1;i<times.size();++i) Require(times[i]-times[i-1]>=16650,"cap remains across pair boundaries for every present policy");
        worker.Reset();
    }
    auto slowCap=job(); slowCap.minimumOutputUs=1000000;
    Require(worker.Submit(std::move(slowCap))==S_OK && worker.Collect()==S_OK,"one FPS cap must not race the wait watchdog");
    worker.Reset();
    std::vector<unsigned> order;
    double gpuTime=1000000;
    for(unsigned frame=0;frame<10;++frame) {
        auto pair=job(); pair.minimumOutputUs=0;
        pair.sourceTime=[&] {return gpuTime;};
        pair.pairOutput=[&](unsigned output) {order.push_back(output);return S_OK;};
        gpuTime+=20000;
        Require(worker.Submit(std::move(pair))==S_OK && worker.Collect()==S_OK,"whole pair worker completes");
    }
    Require(Near(receipt.targetUs,20000),"GPU production clock excludes output holds from prediction");
    for(unsigned i=0;i<order.size();++i) Require(order[i]==i%2,"generated/real order remains exact across asynchronous pairs");
    ResetEvent(entered);order.clear();
    auto cancelledPair=job();cancelledPair.minimumOutputUs=100000;
    cancelledPair.ready=[] {return S_OK;};
    cancelledPair.pairOutput=[&](unsigned output) {order.push_back(output);SetEvent(entered);return S_OK;};
    Require(worker.Submit(std::move(cancelledPair))==S_OK && WaitForSingleObject(entered,3000)==WAIT_OBJECT_0,"pair starts");
    Require(worker.Collect(true)==S_FALSE && order==std::vector<unsigned>{0},"loading between outputs cancels the real release");
    ready=false;
    const auto beforeFailure=presents.load();
    Require(worker.Submit(job(E_FAIL))==S_OK && worker.Submit(job())==S_OK,"queue a successor behind a failing pair");
    ready=true;
    Require(worker.Collect()==E_FAIL && presents==beforeFailure+1,"failed pair cancels its queued successor before collection");
    for (unsigned outputs : {3u, 4u, 2u}) {
        worker.Reset();
        order.clear();
        for (unsigned group = 0; group < 7; ++group) {
            auto item = job();
            item.outputs = outputs;
            item.minimumOutputUs = 0;
            gpuTime += group % 2 ? 15000 : 9000;
            item.sourceTime = [&] { return gpuTime; };
            item.pairOutput = [&](unsigned i) { order.push_back(i); return S_OK; };
            Require(worker.Submit(std::move(item)) == S_OK && worker.Collect() == S_OK,"changed multiplier completes");
            if (!group) Require(receipt.targetUs == 0,"changed multiplier starts fresh prediction");
        }
        Require(order.size() == 7 * outputs && Near(receipt.targetUs,12000),"every fraction and NR pair mean");
        for (unsigned i = 0; i < order.size(); ++i) Require(order[i] == i % outputs,"ordered cursor through real");
        worker.Reset();
        for (unsigned boundary = 0; boundary < outputs - 1; ++boundary) {
            auto item = job();
            item.outputs = outputs;
            order.clear();
            valid = true;
            item.pairOutput = [&](unsigned i) {
                order.push_back(i);
                if (i == boundary) valid = false;
                return S_OK;
            };
            Require(worker.Submit(std::move(item)) == S_OK && worker.Collect() == S_FALSE,"mid-group cancellation");
            Require(order.size() == boundary+1 && order.back() == boundary,"no stale remainder");
        }
        valid = true;
    }
    // A late VSync Present consumes its slot. A queued successor must not
    // spend that time as credit for a burst of stale fractions.
    worker.Reset();
    std::vector<double> displayReleases;
    for (unsigned group=0; group<2; ++group) {
        auto item=job();
        item.outputs=4;
        item.minimumOutputUs=4000;
        item.refreshSlotUs=1000000.0/144;
        item.pairOutput=[&](unsigned index) {
            displayReleases.push_back(PacedPresent::NowUs());
            if (index==1) Sleep(28);
            return S_OK;
        };
        Require(worker.Submit(std::move(item))==S_OK && worker.Collect()==S_OK,"missed refresh fixture");
    }
    for (unsigned i=1;i<displayReleases.size();++i)
        Require(displayReleases[i]-displayReleases[i-1]>=1000000.0/144-15,"never bank missed refresh slots");
    CloseHandle(entered);
    std::puts("DLSSG Pascal pacing: PASS (stable, jitter, alternating, steps, reset, asynchronous ownership, cancellation and failures)");
}
