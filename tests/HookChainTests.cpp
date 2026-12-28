#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>
#include "DxgiEntryHook.h"
#include "HookDetour.h"
#include "NeuralObjectHookContract.h"
#include <dxgi1_2.h>
#include <atomic>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace TheosRenderPipeline::HookSafety;
namespace
{
    void Require(bool value, const char* text) { if (!value) { throw std::runtime_error(text); } }
    struct Page
    {
        void* memory = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        Page() { Require(memory != nullptr, "allocate test page"); }
        ~Page() { VirtualFree(memory, 0, MEM_RELEASE); }
        std::uintptr_t At(std::size_t offset = 0) const { return reinterpret_cast<std::uintptr_t>(memory) + offset; }
        void Put(std::size_t offset, const void* bytes, std::size_t size) { std::memcpy(reinterpret_cast<void*>(At(offset)), bytes, size); }
    };
    using Function = std::uint64_t (*)(std::uint64_t, std::uint64_t);
    Function original{}, engine{};
    unsigned priorCalls{}, hookCalls{};
    std::uint64_t Prior(std::uint64_t a, std::uint64_t b) { ++priorCalls; return engine(a, b) + 7; }
    std::uint64_t Hook(std::uint64_t a, std::uint64_t b) { ++hookCalls; return original(a, b) + 100; }
    void EntryCase(int kind)
    {
        Page page;
        // mov rax,rcx; add rax,rdx; ret. No PC-relative instructions.
        constexpr std::array<std::uint8_t, 7> body{0x48,0x89,0xC8,0x48,0x01,0xD0,0xC3};
        page.Put(0, body.data(), body.size()); page.Put(128, body.data(), body.size());
        engine = reinterpret_cast<Function>(page.At(128));
        // Earlier hook lives outside the modeled engine image and preserves
        // full-width arguments through a normal C++ function.
        const std::uint8_t jump[]{0x48,0xB8,0,0,0,0,0,0,0,0,0xFF,0xE0};
        page.Put(1024, jump, sizeof(jump));
        const auto prior = reinterpret_cast<std::uintptr_t>(&Prior);
        page.Put(1026, &prior, sizeof(prior));
        const auto destination = page.At(1024);
        if (kind == 1) {
            const std::uint8_t opcode = 0xE9;
            const auto relative = static_cast<std::int32_t>(destination - page.At() - 5);
            page.Put(0, &opcode, 1); page.Put(1, &relative, 4);
        } else if (kind == 2) {
            const std::uint8_t indirect[]{0xFF,0x25,0,0,0,0};
            page.Put(0, indirect, sizeof(indirect)); page.Put(6, &destination, sizeof(destination));
        }
        Require(Entry(page.At(), std::span(body).first(6), page.At(), 512), "entry accepted before installation");
        original = reinterpret_cast<Function>(InstallEntryDetour(page.At(), reinterpret_cast<std::uintptr_t>(&Hook)));
        Require(original != nullptr, "install entry detour");
        constexpr std::uint64_t a = 0x123456789ABC0000, b = 0x987654321;
        priorCalls = hookCalls = 0;
        const auto result = reinterpret_cast<Function>(page.At())(a, b);
        Require(result == a + b + 100 + (kind ? 7 : 0), "forward complete arguments and return value");
        Require(hookCalls == 1 && priorCalls == (kind ? 1u : 0u), "each hook executes once");
    }
    // SSE Engine Fixes' shape: its entry patch is E9 rel32 plus a nop over the
    // first two instructions, and its original path runs those instructions
    // elsewhere and resumes at entry+6. Our 5-byte detour must leave that intact.
    Function resume{};
    std::uint64_t Resuming(std::uint64_t a, std::uint64_t b) { ++priorCalls; return resume(a, b) + 7; }
    void ResumeCase()
    {
        Page page;
        // mov rax,rcx; add rax,rdx; ret
        constexpr std::array<std::uint8_t, 7> body{0x48,0x89,0xC8,0x48,0x01,0xD0,0xC3};
        page.Put(0, body.data(), body.size());
        // The predecessor's original: both relocated instructions, then jmp entry+6.
        page.Put(256, body.data(), 6);
        const std::uint8_t back = 0xE9;
        const auto backRelative = static_cast<std::int32_t>(page.At(6) - page.At(262) - 5);
        page.Put(262, &back, 1); page.Put(263, &backRelative, 4);
        resume = reinterpret_cast<Function>(page.At(256));
        const std::uint8_t stub[]{0x48,0xB8,0,0,0,0,0,0,0,0,0xFF,0xE0};
        page.Put(1024, stub, sizeof(stub));
        const auto handler = reinterpret_cast<std::uintptr_t>(&Resuming);
        page.Put(1026, &handler, sizeof(handler));
        const std::uint8_t entry[]{0xE9,0,0,0,0,0x90};
        const auto relative = static_cast<std::int32_t>(page.At(1024) - page.At() - 5);
        page.Put(0, entry, sizeof(entry)); page.Put(1, &relative, 4);
        Require(Entry(page.At(), std::span(body).first(6), page.At(), 512), "Engine Fixes-style entry accepted");
        original = reinterpret_cast<Function>(InstallEntryDetour(page.At(), reinterpret_cast<std::uintptr_t>(&Hook)));
        Require(original != nullptr, "chain after an E9+nop entry patch");
        std::array<std::uint8_t, 2> tail{};
        std::memcpy(tail.data(), reinterpret_cast<const void*>(page.At(5)), tail.size());
        Require(tail[0] == 0x90 && tail[1] == 0xC3, "detour leaves the predecessor's resume point intact");
        constexpr std::uint64_t a = 0x123456789ABC0000, b = 0x987654321;
        priorCalls = hookCalls = 0;
        Require(reinterpret_cast<Function>(page.At())(a, b) == a + b + 7 + 100, "hook, predecessor and resumed engine body all run");
        Require(hookCalls == 1 && priorCalls == 1, "each layer runs once");
    }
    using DrawPass = void (*)(RE::BSRenderPass*, std::uint32_t, bool, std::uint32_t);
    DrawPass drawOriginal{}, drawEngine{};
    RE::BSRenderPass* observedPass{};
    std::uint32_t observedTechnique{}, observedFlags{};
    bool observedAlpha{};
    void DrawEngine(RE::BSRenderPass* pass, std::uint32_t technique, bool alpha, std::uint32_t flags)
    {
        observedPass = pass; observedTechnique = technique; observedAlpha = alpha; observedFlags = flags;
    }
    void DrawPrior(RE::BSRenderPass* pass, std::uint32_t technique, bool alpha, std::uint32_t flags)
    {
        ++priorCalls; drawEngine(pass, technique, alpha, flags);
    }
    void DrawHook(RE::BSRenderPass* pass, std::uint32_t technique, bool alpha, std::uint32_t flags)
    {
        ++hookCalls; drawOriginal(pass, technique, alpha, flags);
    }
    void ObjectDrawCase(REL::Version version, int kind)
    {
        namespace Contract = TheosRenderPipeline::NeuralObjects::DrawHook;
        const auto* contract = Contract::ForVersion(version);
        Require(contract != nullptr, "verified object-draw version admitted");
        Page page;
        // Execute the exact production prefix, then restore its stack/registers
        // and tail-call a recorder. This exercises Detours' displaced prologue.
        const std::uint8_t seRestore[]{0x48,0x83,0xc4,0x20,0x41,0x5f,0x41,0x5e,0x5e,
            0x48,0x8b,0x6c,0x24,0x18,0x48,0x8b,0x5c,0x24,0x10};
        const std::uint8_t aeRestore[]{0x48,0x81,0xc4,0x80,0,0,0,0x41,0x5f,0x41,0x5e,
            0x41,0x5d,0x41,0x5c,0x5f};
        const auto restore = version == REL::Version{1,5,97,0}
            ? std::span<const std::uint8_t>(seRestore) : std::span<const std::uint8_t>(aeRestore);
        const std::uint8_t jump[]{0x48,0xb8,0,0,0,0,0,0,0,0,0xff,0xe0};
        const auto recorder = reinterpret_cast<std::uintptr_t>(&DrawEngine);
        for (const auto offset : {0u, 128u}) {
            page.Put(offset, contract->prefix.data(), contract->prefix.size());
            auto tail = offset + contract->prefix.size();
            page.Put(tail, restore.data(), restore.size()); tail += restore.size();
            page.Put(tail, jump, sizeof(jump)); page.Put(tail+2, &recorder, sizeof(recorder));
        }
        const auto site = page.At();
        Require(Entry(site, contract->prefix, site, 512), "exact version-specific draw prefix accepted");
        const auto damaged = static_cast<std::uint8_t>(contract->prefix.back() ^ 1);
        page.Put(contract->prefix.size()-1, &damaged, 1);
        Require(!Entry(site, contract->prefix, site, 512), "changed final draw-prefix byte rejected");
        page.Put(0, contract->prefix.data(), contract->prefix.size());
        drawEngine = reinterpret_cast<DrawPass>(page.At(128));
        const auto prior = reinterpret_cast<std::uintptr_t>(&DrawPrior);
        page.Put(1024, jump, sizeof(jump)); page.Put(1026, &prior, sizeof(prior));
        const auto predecessor = page.At(1024);
        if (kind == 1) {
            const std::uint8_t entry[]{0xe9,0,0,0,0};
            const auto relative = static_cast<std::int32_t>(predecessor-site-5);
            page.Put(0, entry, sizeof(entry)); page.Put(1, &relative, sizeof(relative));
        } else if (kind == 2) {
            const std::uint8_t entry[]{0xff,0x25,0,0,0,0};
            page.Put(0, entry, sizeof(entry)); page.Put(6, &predecessor, sizeof(predecessor));
        }
        Require(Entry(site, contract->prefix, site, 512), "draw entry accepts original or executable predecessor");
        drawOriginal = reinterpret_cast<DrawPass>(InstallEntryDetour(site, reinterpret_cast<std::uintptr_t>(&DrawHook)));
        Require(drawOriginal != nullptr, "install guarded four-argument draw hook");
        const auto pass = reinterpret_cast<RE::BSRenderPass*>(0x123456789abc0000ull);
        for (const bool alpha : {false, true}) {
            hookCalls = priorCalls = 0;
            reinterpret_cast<DrawPass>(site)(pass, 0xfedcba98u, alpha, 0x87654321u);
            Require(observedPass == pass && observedTechnique == 0xfedcba98u && observedAlpha == alpha &&
                observedFlags == 0x87654321u, "draw hook preserves pointer and all three scalar arguments");
            Require(hookCalls == 1 && priorCalls == (kind ? 1u : 0u), "draw chain calls each hook once");
        }
    }
    using RectFunction = decltype(&GetClientRect);
    RectFunction rectOriginal{};
    unsigned rectCalls{};
    BOOL WINAPI EarlierRect(HWND window, LPRECT rect)
    {
        ++rectCalls;
        if (reinterpret_cast<std::uintptr_t>(window) != 0x1234567887654321ull || !rect) { return FALSE; }
        rect->right = 73; return TRUE;
    }
    BOOL WINAPI OurRect(HWND window, LPRECT rect) { return rectOriginal(window, rect); }
    void ImportCase()
    {
        Page page;
        // A real FF15 call with shadow space, matching the renderer call form.
        const std::uint8_t wrapper[]{0x48,0x83,0xEC,0x28,0xFF,0x15,0,0,0,0,0x48,0x83,0xC4,0x28,0xC3};
        page.Put(0, wrapper, sizeof(wrapper));
        const auto site = page.At(4), named = page.At(512), alternate = page.At(600);
        auto previous = reinterpret_cast<std::uintptr_t>(&EarlierRect);
        page.Put(512, &previous, sizeof(previous));
        page.Put(600, &previous, sizeof(previous));
        const auto displacement = static_cast<std::int32_t>(alternate - site - 6);
        page.Put(6, &displacement, 4);
        Require(ImportCall(site, named, page.At(), 512), "accept Display Tweaks-style replacement slot");
        Require(!ImportCall(site, 0, page.At(), 512), "named engine import still required");
        const std::uintptr_t invalid = 1;
        page.Put(512, &invalid, sizeof(invalid));
        Require(!ImportCall(site, named, page.At(), 512), "replacement call cannot hide a damaged named import");
        page.Put(512, &previous, sizeof(previous));
        SKSE::Trampoline trampoline;
        trampoline.set_trampoline(reinterpret_cast<void*>(page.At(2048)), 1024);
        // This is the production write_thunk_call<..., 6> forwarding contract.
        rectOriginal = *reinterpret_cast<RectFunction*>(trampoline.write_call<6>(site, reinterpret_cast<std::uintptr_t>(&OurRect)));
        RECT rect{}; rectCalls = 0;
        Require(reinterpret_cast<RectFunction>(page.At())(reinterpret_cast<HWND>(0x1234567887654321ull), &rect) &&
            rect.right == 73 && rectCalls == 1, "replacement import call preserves prior hook and arguments");
        previous = page.At(128); page.Put(600, &previous, sizeof(previous));
        // Restore the original alternate slot call for rejection probes.
        page.Put(0, wrapper, sizeof(wrapper)); page.Put(6, &displacement, 4);
        Require(!ImportCall(site, named, page.At(), 512), "reject unexpected engine-internal callee");
        previous = 1; page.Put(600, &previous, sizeof(previous));
        Require(!ImportCall(site, named, page.At(), 512), "reject nonexecutable target");
        const auto unreadable = static_cast<std::int32_t>(1 - site - 6);
        page.Put(6, &unreadable, 4);
        Require(!ImportCall(site, named, page.At(), 512), "unreadable slot fails closed");
        Require(!InstallEntryDetour(1, reinterpret_cast<std::uintptr_t>(&Hook)), "unreadable entry rejected");
        const std::uint8_t badJump[]{0xFF,0x25,0,0,0,0};
        page.Put(128, badJump, sizeof(badJump)); previous = 1; page.Put(134, &previous, sizeof(previous));
        Require(!InstallEntryDetour(page.At(128), reinterpret_cast<std::uintptr_t>(&Hook)), "malformed entry chain rejected before mutation");
    }

    struct FakeComObject
    {
        std::uintptr_t* vtable{};
    };
    using DxgiCreateFn = TheosRenderPipeline::DxgiEntryHook::CreateSwapChainFn;
    using DxgiPresentFn = TheosRenderPipeline::DxgiEntryHook::PresentFn;

    std::atomic<DxgiCreateFn> dxgiCleanOriginal{};
    std::atomic<DxgiCreateFn> dxgiE9Original{};
    std::atomic<DxgiCreateFn> dxgiReShadeOriginal{};
    std::atomic<DxgiCreateFn> dxgiFF25Original{};
    std::atomic<DxgiPresentFn> dxgiPresentOriginal{};

    std::uintptr_t predecessorExpectedCreateSlot{};
    std::uintptr_t predecessorExpectedHwndSlot{};
    DxgiCreateFn predecessorCreateTrampoline{};
    std::uintptr_t predecessorExpectedPresentSlot{};
    DxgiPresentFn predecessorPresentTrampoline{};

    std::atomic<unsigned> dxgiHook1Calls{}, dxgiHook2Calls{}, dxgiPredecessorCalls{};
    std::atomic<bool> syntheticHandoffActive{false};
    std::atomic<unsigned> ff25TargetCallsA{}, ff25TargetCallsB{};
    std::atomic<unsigned> presentHookCalls{}, presentPredecessorCalls{};

    HRESULT STDMETHODCALLTYPE DxgiCleanHook(IDXGIFactory* self, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out)
    {
        dxgiHook1Calls.fetch_add(1, std::memory_order_relaxed);
        const auto orig = dxgiCleanOriginal.load(std::memory_order_acquire);
        Require(orig != nullptr, "original published before concurrent clean hook entry");
        return orig(self, dev, desc, out) + 100;
    }
    HRESULT STDMETHODCALLTYPE DxgiVTableKeyedPredecessor(IDXGIFactory* self, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out)
    {
        dxgiPredecessorCalls.fetch_add(1, std::memory_order_relaxed);
        const auto* obj = reinterpret_cast<const FakeComObject*>(self);
        if (!obj || !obj->vtable || obj->vtable[10] != predecessorExpectedCreateSlot) {
            return static_cast<HRESULT>(0x887A0001u); // DXGI_ERROR_INVALID_CALL (CSVideoFix miss)
        }
        return predecessorCreateTrampoline(self, dev, desc, out) + 10;
    }
    // Only the IUnknown prefix of the queue is used by the observer.
    struct TestQueue final : IUnknown
    {
        ULONG references{1};
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
        {
            *out = nullptr;
            if (iid != __uuidof(ID3D12CommandQueue) && iid != __uuidof(IUnknown)) { return E_NOINTERFACE; }
            *out = this;
            AddRef();
            return S_OK;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
        ULONG STDMETHODCALLTYPE Release() override { return --references; }
    };

    HRESULT STDMETHODCALLTYPE HwndPredecessor(IDXGIFactory2* self, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1* desc,
        const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1** out)
    {
        if (reinterpret_cast<FakeComObject*>(self)->vtable[15] != predecessorExpectedHwndSlot) {
            return DXGI_ERROR_INVALID_CALL;
        }
        if (!desc) { return E_INVALIDARG; }
        *out = reinterpret_cast<IDXGISwapChain1*>(self); // identity token, never dereferenced
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DxgiE9Hook(IDXGIFactory* self, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out)
    {
        dxgiHook1Calls.fetch_add(1, std::memory_order_relaxed);
        return dxgiE9Original.load(std::memory_order_acquire)(self, dev, desc, out) + 100;
    }
    HRESULT STDMETHODCALLTYPE DxgiReShadeChainHook(IDXGIFactory* self, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out)
    {
        dxgiHook2Calls.fetch_add(1, std::memory_order_relaxed);
        if (syntheticHandoffActive.load(std::memory_order_acquire)) {
            return static_cast<HRESULT>(777);
        }
        return dxgiReShadeOriginal.load(std::memory_order_acquire)(self, dev, desc, out) + 1000;
    }
    HRESULT STDMETHODCALLTYPE DxgiFF25TargetA(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**)
    {
        ff25TargetCallsA.fetch_add(1, std::memory_order_relaxed);
        return static_cast<HRESULT>(11);
    }
    HRESULT STDMETHODCALLTYPE DxgiFF25TargetB(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**)
    {
        ff25TargetCallsB.fetch_add(1, std::memory_order_relaxed);
        return static_cast<HRESULT>(22);
    }
    HRESULT STDMETHODCALLTYPE DxgiFF25Hook(IDXGIFactory* self, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out)
    {
        return dxgiFF25Original.load(std::memory_order_acquire)(self, dev, desc, out) + 100;
    }
    HRESULT STDMETHODCALLTYPE PresentVTableKeyedPredecessor(IDXGISwapChain* self, UINT sync, UINT flags)
    {
        presentPredecessorCalls.fetch_add(1, std::memory_order_relaxed);
        const auto* obj = reinterpret_cast<const FakeComObject*>(self);
        if (!obj || !obj->vtable || obj->vtable[8] != predecessorExpectedPresentSlot) {
            return static_cast<HRESULT>(0x887A0001u);
        }
        return predecessorPresentTrampoline(self, sync, flags) + 20;
    }
    HRESULT STDMETHODCALLTYPE PresentOurHook(IDXGISwapChain* self, UINT sync, UINT flags)
    {
        presentHookCalls.fetch_add(1, std::memory_order_relaxed);
        return dxgiPresentOriginal.load(std::memory_order_acquire)(self, sync, flags) + 200;
    }

    void VTableEntryDetourCase()
    {
        using namespace TheosRenderPipeline::DxgiEntryHook;
        // Real dxgi.dll!CDXGIFactory::CreateSwapChain 5-byte prologue (40 55 53 56 57)
        // followed by a tiny epilogue returning eax = static_cast<HRESULT>(edx) (2nd arg).
        constexpr std::array<std::uint8_t, 12> body{
            0x40, 0x55, 0x53, 0x56, 0x57,
            0x89, 0xD0, 0x5F, 0x5E, 0x5B, 0x5D, 0xC3
        };
        const std::uint8_t absJump[]{0x48,0xB8,0,0,0,0,0,0,0,0,0xFF,0xE0};

        // 1. Clean DXGI prologue with a concurrent caller thread active during installation.
        Page cleanPage;
        cleanPage.Put(0, body.data(), body.size());
        std::array<std::uintptr_t, 16> cleanVTable{};
        cleanVTable[10] = cleanPage.At(0);
        FakeComObject cleanObj{cleanVTable.data()};
        auto* cleanFactory = reinterpret_cast<IDXGIFactory*>(&cleanObj);
        std::atomic<bool> stopCaller{false}, callerBadResult{false};
        std::atomic<unsigned> preInstallHits{0}, postInstallHits{0};
        std::thread concurrentCaller([&] {
            while (!stopCaller.load(std::memory_order_acquire)) {
                const auto fn = reinterpret_cast<DxgiCreateFn>(cleanVTable[10]);
                const HRESULT hr = fn(cleanFactory, reinterpret_cast<IUnknown*>(5ull), nullptr, nullptr);
                if (hr == static_cast<HRESULT>(5)) {
                    preInstallHits.fetch_add(1, std::memory_order_release);
                } else if (hr == static_cast<HRESULT>(105)) {
                    postInstallHits.fetch_add(1, std::memory_order_release);
                } else {
                    callerBadResult.store(true, std::memory_order_release);
                    break;
                }
            }
        });
        struct WorkerJoinGuard
        {
            std::atomic<bool>& stop;
            std::thread& worker;
            ~WorkerJoinGuard()
            {
                stop.store(true, std::memory_order_release);
                if (worker.joinable()) { worker.join(); }
            }
        } workerGuard{stopCaller, concurrentCaller};
        const auto waitUntil = [](auto predicate, unsigned timeoutMs) {
            const auto start = GetTickCount64();
            while (!predicate() && (GetTickCount64() - start) < timeoutMs) { SwitchToThread(); }
            return predicate();
        };
        Require(waitUntil([&] { return preInstallHits.load(std::memory_order_acquire) > 0; }, 1000),
            "concurrent worker observed pre-install calls before hook enable");
        Require(InstallCreateSwapChain(cleanFactory, &DxgiCleanHook, dxgiCleanOriginal),
            "MinHook installs cleanly over DXGI prologue with concurrent caller");
        Require(waitUntil([&] { return postInstallHits.load(std::memory_order_acquire) > 0; }, 1000),
            "concurrent worker observed post-install hooked calls");
        stopCaller.store(true, std::memory_order_release);
        concurrentCaller.join();
        Require(!callerBadResult.load(std::memory_order_acquire), "concurrent caller observed only valid pre/post hook results");
        Require(cleanVTable[10] == cleanPage.At(0), "clean install leaves vtable[10] untouched");
        Require(reinterpret_cast<DxgiCreateFn>(cleanVTable[10])(cleanFactory, reinterpret_cast<IUnknown*>(5ull), nullptr, nullptr) ==
            static_cast<HRESULT>(105), "clean inline hook forwards COM args after concurrent install");

        // 2. CSVideoFix-style E9 vtable-keyed predecessor + second TRP registrant (ReShadeGameDevice) chaining
        //    + synthetic handoff followed by ordinary call + duplicate-registration rejection.
        Page e9Page;
        e9Page.Put(0, body.data(), body.size());
        e9Page.Put(256, body.data(), 5);
        const std::uint8_t backOp = 0xE9;
        const auto backRel = static_cast<std::int32_t>(e9Page.At(5) - e9Page.At(261) - 5);
        e9Page.Put(261, &backOp, 1); e9Page.Put(262, &backRel, 4);
        predecessorExpectedCreateSlot = e9Page.At(0);
        predecessorCreateTrampoline = reinterpret_cast<DxgiCreateFn>(e9Page.At(256));
        const auto predHandler = reinterpret_cast<std::uintptr_t>(&DxgiVTableKeyedPredecessor);
        e9Page.Put(1024, absJump, sizeof(absJump));
        e9Page.Put(1026, &predHandler, sizeof(predHandler));
        const auto e9Rel = static_cast<std::int32_t>(e9Page.At(1024) - e9Page.At(0) - 5);
        e9Page.Put(0, &backOp, 1); e9Page.Put(1, &e9Rel, 4);

        std::array<std::uintptr_t, 16> e9VTable{};
        // Slot 15 starts with CS Video Fix's E9 and no other TRP registrant.
        const auto hwndHandler = reinterpret_cast<std::uintptr_t>(&HwndPredecessor);
        e9Page.Put(1536, absJump, sizeof(absJump));
        e9Page.Put(1538, &hwndHandler, sizeof(hwndHandler));
        const auto hwndRel = static_cast<std::int32_t>(e9Page.At(1536) - e9Page.At(1280) - 5);
        e9Page.Put(1280, &backOp, 1); e9Page.Put(1281, &hwndRel, 4);
        predecessorExpectedHwndSlot = e9Page.At(1280);
        const auto factoryQuery = +[](IDXGIFactory* self, REFIID iid, void** result) -> HRESULT {
            *result = iid == __uuidof(IDXGIFactory2) ? self : nullptr;
            return *result ? S_OK : E_NOINTERFACE;
        };
        const auto factoryRelease = +[](IDXGIFactory*) -> ULONG { return 1; };
        e9VTable[0] = reinterpret_cast<std::uintptr_t>(factoryQuery);
        e9VTable[2] = reinterpret_cast<std::uintptr_t>(factoryRelease);
        e9VTable[10] = e9Page.At(0);
        e9VTable[15] = predecessorExpectedHwndSlot;
        FakeComObject e9Obj{e9VTable.data()};
        auto* e9Factory = reinterpret_cast<IDXGIFactory*>(&e9Obj);

        Require(InstallCreateSwapChain(e9Factory, &DxgiE9Hook, dxgiE9Original),
            "install first TRP hook over E9 vtable-keyed predecessor");
        Require(e9VTable[10] == e9Page.At(0), "vtable[10] stays unchanged for CSVideoFix");
        // Duplicate hook with a fresh null atomic must be rejected (no self-recursion).
        std::atomic<DxgiCreateFn> duplicateOriginal{};
        Require(!InstallCreateSwapChain(e9Factory, &DxgiE9Hook, duplicateOriginal) && duplicateOriginal.load() == nullptr,
            "duplicate registration of same hook on same target rejected");
        // Second internal registrant (ReShadeGameDevice) chains cleanly on the same target without touching vtable[10].
        Require(InstallCreateSwapChain(e9Factory, &DxgiReShadeChainHook, dxgiReShadeOriginal),
            "second internal registrant chains on same DXGI target without vtable mutation");
        Require(e9VTable[10] == e9Page.At(0), "vtable[10] still unchanged after ReShadeGameDevice chain");

        // Synthetic handoff succeeds without calling downstream.
        dxgiHook1Calls = dxgiHook2Calls = dxgiPredecessorCalls = 0;
        syntheticHandoffActive.store(true, std::memory_order_release);
        Require(reinterpret_cast<DxgiCreateFn>(e9VTable[10])(e9Factory, reinterpret_cast<IUnknown*>(5ull), nullptr, nullptr) ==
            static_cast<HRESULT>(777), "ReShade synthetic handoff intercepted");
        Require(dxgiHook2Calls == 1 && dxgiHook1Calls == 0 && dxgiPredecessorCalls == 0, "handoff short-circuits cleanly");

        // Ordinary factory call after synthetic handoff traverses ReShade hook -> TRP hook -> CSVideoFix -> body!
        syntheticHandoffActive.store(false, std::memory_order_release);
        const auto ordinaryCall = [&] {
            dxgiHook1Calls = dxgiHook2Calls = dxgiPredecessorCalls = 0;
            const HRESULT ordinaryHr = reinterpret_cast<DxgiCreateFn>(e9VTable[10])(
                e9Factory, reinterpret_cast<IUnknown*>(5ull), nullptr, nullptr);
            Require(ordinaryHr == static_cast<HRESULT>(5 + 10 + 100 + 1000),
                "ordinary call after ReShade handoff reaches CSVideoFix with intact vtable[10] (not 0x887A0001)");
            Require(dxgiHook2Calls == 1 && dxgiHook1Calls == 1 && dxgiPredecessorCalls == 1, "all three layers execute once");
        };
        TestQueue queue;
        const auto window = reinterpret_cast<HWND>(1ull);
        auto* factory2 = reinterpret_cast<IDXGIFactory2*>(&e9Obj);
        DXGI_SWAP_CHAIN_DESC1 desc{};
        for (int i = 0; i < 2; ++i) {
            NativeSwapChainCaptureScope capture(e9Factory, window);
            Require(capture.observingCreate && capture.observingCreateForHwnd, "both entries observed");
            Require(e9VTable[10] == predecessorExpectedCreateSlot && e9VTable[15] == predecessorExpectedHwndSlot,
                "startup and replacement preserve both CSVideoFix slots");
            ordinaryCall();
            IDXGISwapChain1* chain{};
            auto create = [&](const DXGI_SWAP_CHAIN_DESC1* description) {
                return factory2->CreateSwapChainForHwnd(&queue, window, description, nullptr, nullptr, &chain);
            };
            HRESULT other{};
            std::thread worker([&] { other = create(&desc); });
            worker.join();
            Require(other == S_OK && chain && !capture.chain && !capture.queue, "other thread passes through");
            Require(create(nullptr) == E_INVALIDARG && !capture.chain && !capture.queue, "failed call ignores stale output");
            Require(create(&desc) == S_OK && capture.chain == chain &&
                capture.queue.Get() == reinterpret_cast<ID3D12CommandQueue*>(&queue), "slot 15 captures exact pair");
        }
        Require(queue.references == 1, "both scopes released their queue");
        ordinaryCall();

        // 3. External FF 25 [rip+disp] dispatch cell whose target changes live after installation.
        Page ff25Page;
        const auto cellAddr = ff25Page.At(512);
        auto targetPtr = reinterpret_cast<std::uintptr_t>(&DxgiFF25TargetA);
        ff25Page.Put(512, &targetPtr, sizeof(targetPtr));
        const std::uint8_t indJump[]{0xFF, 0x25, 0, 0, 0, 0};
        const auto cellDisp = static_cast<std::int32_t>(cellAddr - (ff25Page.At(0) + 6));
        ff25Page.Put(0, indJump, sizeof(indJump));
        ff25Page.Put(2, &cellDisp, 4);
        std::array<std::uintptr_t, 16> ff25VTable{};
        ff25VTable[10] = ff25Page.At(0);
        FakeComObject ff25Obj{ff25VTable.data()};
        auto* ff25Factory = reinterpret_cast<IDXGIFactory*>(&ff25Obj);

        Require(InstallCreateSwapChain(ff25Factory, &DxgiFF25Hook, dxgiFF25Original),
            "MinHook installs over external FF 25 dispatch thunk");
        Require(reinterpret_cast<DxgiCreateFn>(ff25VTable[10])(ff25Factory, nullptr, nullptr, nullptr) ==
            static_cast<HRESULT>(111) && ff25TargetCallsA == 1, "initial FF 25 target runs");
        // Live-update the external dispatch cell after hook installation.
        targetPtr = reinterpret_cast<std::uintptr_t>(&DxgiFF25TargetB);
        ff25Page.Put(512, &targetPtr, sizeof(targetPtr));
        Require(reinterpret_cast<DxgiCreateFn>(ff25VTable[10])(ff25Factory, nullptr, nullptr, nullptr) ==
            static_cast<HRESULT>(122) && ff25TargetCallsB == 1, "relocated FF 25 preserves live external dispatch cell");

        // 4. Stepped-aside Present (onlyIfPriorJump=true): declines clean entry, hooks E9 predecessor.
        Page cleanPresentPage;
        cleanPresentPage.Put(0, body.data(), body.size());
        std::array<std::uintptr_t, 16> cleanPresentVTable{};
        cleanPresentVTable[8] = cleanPresentPage.At(0);
        FakeComObject cleanPresentObj{cleanPresentVTable.data()};
        std::atomic<DxgiPresentFn> declinedPresentOriginal{};
        Require(!PresentHasPriorJump(reinterpret_cast<IDXGISwapChain*>(&cleanPresentObj)),
            "clean Present entry is not flagged as having a prior jump");
        Require(!InstallPresent(reinterpret_cast<IDXGISwapChain*>(&cleanPresentObj), &PresentOurHook, declinedPresentOriginal, true),
            "stepped-aside Present with onlyIfPriorJump declines clean entry");
        Require(declinedPresentOriginal.load() == nullptr && cleanPresentVTable[8] == cleanPresentPage.At(0) &&
            std::memcmp(reinterpret_cast<const void*>(cleanPresentPage.At(0)), body.data(), body.size()) == 0,
            "declined Present install leaves code, vtable and original untouched");

        // MinHook EB F9 short hotpatch form (E9 at entry-5, EB F9 at entry) must be recognized.
        Page hotpatchPresentPage;
        const std::uint8_t hotpatchAbove[]{0xE9, 0x00, 0x00, 0x00, 0x00};
        const std::uint8_t hotpatchEntry[]{0xEB, 0xF9, 0x90, 0x90, 0x90, 0xC3};
        hotpatchPresentPage.Put(16 - 5, hotpatchAbove, sizeof(hotpatchAbove));
        hotpatchPresentPage.Put(16, hotpatchEntry, sizeof(hotpatchEntry));
        std::array<std::uintptr_t, 16> hotpatchVTable{};
        hotpatchVTable[8] = hotpatchPresentPage.At(16);
        FakeComObject hotpatchObj{hotpatchVTable.data()};
        Require(PresentHasPriorJump(reinterpret_cast<IDXGISwapChain*>(&hotpatchObj)),
            "MinHook EB F9 hotpatch form recognized as prior Present jump");

        Page e9PresentPage;
        e9PresentPage.Put(0, body.data(), body.size());
        e9PresentPage.Put(256, body.data(), 5);
        const auto presentBackRel = static_cast<std::int32_t>(e9PresentPage.At(5) - e9PresentPage.At(261) - 5);
        e9PresentPage.Put(261, &backOp, 1); e9PresentPage.Put(262, &presentBackRel, 4);
        predecessorExpectedPresentSlot = e9PresentPage.At(0);
        predecessorPresentTrampoline = reinterpret_cast<DxgiPresentFn>(e9PresentPage.At(256));
        const auto presentPred = reinterpret_cast<std::uintptr_t>(&PresentVTableKeyedPredecessor);
        e9PresentPage.Put(1024, absJump, sizeof(absJump));
        e9PresentPage.Put(1026, &presentPred, sizeof(presentPred));
        const auto presentE9Rel = static_cast<std::int32_t>(e9PresentPage.At(1024) - e9PresentPage.At(0) - 5);
        e9PresentPage.Put(0, &backOp, 1); e9PresentPage.Put(1, &presentE9Rel, 4);
        std::array<std::uintptr_t, 16> e9PresentVTable{};
        e9PresentVTable[8] = e9PresentPage.At(0);
        FakeComObject e9PresentObj{e9PresentVTable.data()};

        Require(InstallPresent(reinterpret_cast<IDXGISwapChain*>(&e9PresentObj), &PresentOurHook, dxgiPresentOriginal, true),
            "stepped-aside Present hooks E9 predecessor inline");
        Require(e9PresentVTable[8] == e9PresentPage.At(0), "Present vtable[8] stays untouched");
        presentHookCalls = presentPredecessorCalls = 0;
        Require(reinterpret_cast<DxgiPresentFn>(e9PresentVTable[8])(reinterpret_cast<IDXGISwapChain*>(&e9PresentObj), 7, 0) ==
            static_cast<HRESULT>(7 + 20 + 200), "Present chain forwards SyncInterval through predecessor");
        Require(presentHookCalls == 1 && presentPredecessorCalls == 1, "each Present layer runs once");
    }
}
int main()
{
    try {
        for (int kind = 0; kind < 3; ++kind) { EntryCase(kind); }
        ResumeCase();
        VTableEntryDetourCase();
        namespace Contract = TheosRenderPipeline::NeuralObjects::DrawHook;
        Require(Contract::ForVersion({1,5,97,0})->relocationID == 100854 &&
            Contract::ForVersion({1,6,1170,0})->relocationID == 107644 &&
            Contract::ForVersion({1,6,1179,0}) == Contract::ForVersion({1,6,1170,0}), "draw hooks select the exact-version address ID");
        for (const auto version : {REL::Version{1,6,640,0}, REL::Version{1,7,104,0}, REL::Version{1,5,97,1}, REL::Version{1,6,1179,1}}) {
            Require(!Contract::ForVersion(version), "unverified draw-hook versions remain unavailable");
        }
        for (int kind = 0; kind < 3; ++kind) {
            ObjectDrawCase({1,5,97,0}, kind); ObjectDrawCase({1,6,1170,0}, kind); ObjectDrawCase({1,6,1179,0}, kind);
        }
        ImportCase();
        std::cout << "PASS: executable original/E9/FF25 detours, an Engine Fixes-style resuming predecessor, and replacement GetClientRect call chain\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
