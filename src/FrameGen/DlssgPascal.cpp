#include "DlssgPascal.h"
#include "DlssgPascalContract.h"
#include "DlssgPascalCandidate.h"
#include "DlssgPascalCapture.h"
#include "DlssgPascalSchedule.h"
#include "DlssgPascalRuntimeState.h"
#include "DlssgPascalSwitch.h"
#include "DlssgPascalCompose.h"
#include "../../extern/dlssg-turing/extern/RTX40MFG/midpoint_fix.h"
#include "../../extern/dlssg-turing/src/SourceDLSSGMFGPatch.h"
#include <nvsdk_ngx.h>
#include "ResearchNgxParameters.h"
#include "NgxModulePathHook.h"
#include "NeuralAdmission.h"
#include "NeuralRenderingRuntimeIdentity.h"
#include "SourceDLSSGInterop.h"
#include "../PluginPaths.h"
#include <PCH.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <fstream>
#include <map>
#include <mutex>

namespace TheosRenderPipeline::DlssgPascal
{
    namespace
    {
        using Microsoft::WRL::ComPtr;
        using namespace SourceDLSSG;
        struct Configuration
        {
            std::filesystem::path provider, pack, capture, switchRequests;
            bool verbose{}, refuseSlotAllocation{};
        };
        Configuration ReadConfiguration()
        {
            Configuration config;
            const auto directory = PluginPaths::Directory();
            const auto nvidia = directory / L"TheosRenderPipeline" / L"NVIDIA";
            config.provider = nvidia / L"Streamline-RTX20-30" / L"nvngx_dlssg.dll";
            config.pack = nvidia / L"nvngx_dlssg_310.9.1_pascal_c15.trpk";
#if defined(TRP_DLSSG_PASCAL_PROBE)
            wchar_t value[32768]{};
            auto argument = [&](const wchar_t* key) -> std::filesystem::path {
                const auto size = GetEnvironmentVariableW(key, value, 32768);
                return size && size < 32768 ? value : L"";
            };
            config.provider = argument(L"TRP_DLSSG_PASCAL_PROVIDER");
            config.pack = argument(L"TRP_DLSSG_PASCAL_PACK");
            config.verbose = true;
#else
            const auto ini = directory / L"TheosRenderPipeline.Diagnostics.ini";
            constexpr auto section = L"DlssgPascal";
            config.verbose = GetPrivateProfileIntW(section, L"Trace", 0, ini.c_str()) == 1;
            if (config.verbose) {
                wchar_t value[32768]{};
                GetPrivateProfileStringW(section, L"CaptureDirectory", L"", value, 32768, ini.c_str());
                config.capture = value;
                GetPrivateProfileStringW(section, L"SwitchRequests", L"", value, 32768, ini.c_str());
                config.switchRequests = value;
                config.refuseSlotAllocation = GetPrivateProfileIntW(section, L"RefuseSlotAllocation", 0, ini.c_str()) == 1;
            }
#endif
            return config;
        }
        using Query=void* (__cdecl*)(unsigned);
        using Module=int (__cdecl*)(ID3D12Device*,const void*,unsigned,void**);
        using Function=int (__cdecl*)(ID3D12Device*,void*,const char*,void**);
        struct Dim { unsigned x,y,z; };
        struct Launch { void* function; Dim grid,block; unsigned shared; const void* params; unsigned bytes; };
        struct LaunchEx : Launch { void** kernelParams; };
        static_assert(sizeof(Launch)==56 && sizeof(LaunchEx)==64);
        using Chain=int (__cdecl*)(ID3D12GraphicsCommandList*,const Launch*,unsigned);
        using ChainEx=int (__cdecl*)(ID3D12GraphicsCommandList*,const LaunchEx*,unsigned);
#if defined(TRP_DLSSG_PASCAL_PROBE)
        constexpr unsigned timestampCapacity = 8; // Group endpoints plus three index pairs.
#else
        constexpr unsigned timestampCapacity = 2;
#endif
        struct Slot
        {
            SlotLease lease;
            NativeSchedule schedule;
            NativeSchedule::Ticket ticket{};
            std::optional<NativeSchedule::Output> issued;
            Interop interop, presentInterop;
            SharedTexture color,depth,motion;
            D3D11FrameCopy::Depth depthCopy;
            std::array<ComPtr<ID3D11Texture2D>,3> borrowed11;
            std::array<ComPtr<ID3D12Resource>,4> borrowed12;
            ComPtr<ID3D12Resource> generated,real,ui,timestamps;
            ExtraGroupOutputs extra;
            ID3D12Resource* Output(unsigned index) const
            { return index == 1 ? generated.Get() : extra.Get(index); }
            ComPtr<ID3D12QueryHeap> queries;
            ComposePass compose;
            sl::Constants camera{};
            std::uint64_t frame{},appFrame{};
            unsigned launches{};
#if defined(TRP_DLSSG_PASCAL_PROBE)
            unsigned timestampCount{2};
#else
            static constexpr unsigned timestampCount=2;
#endif
            bool reset{},native{};
        };
        struct Owner
        {
            std::recursive_mutex mutex;
            Configuration config=ReadConfiguration();
            const char* refusal{};
            bool bootAttempted{},bootstrapped{},attempted{},failed{},initialized{},demoted{},gap{true};
            HMODULE provider{},core{},nvapi{};
            HANDLE providerFile{INVALID_HANDLE_VALUE},packFile{INVALID_HANDLE_VALUE};
            ID3D12Device* device{};
            Query query{}; Module module{}; Function function{}; Chain chain{}; ChainEx chainEx{};
            NgxHost::ModulePathHook pathHook;
            std::vector<unsigned char> pack;
            Replacements replacements{};
            std::optional<Candidate> candidate;
            std::array<std::vector<unsigned char>,71> candidateModules;
            midpoint_fix::AmpereTemporalClone temporal{};
            const void* temporalModule{};
            // The provider caches one scatter function from the published descriptor.
            // Keep both pack implementations resident across live count changes.
            void* midpointModule{};
            std::map<void*,void*> midpointFunctions;
            unsigned requestedCount{1}, previousCount{};
            std::map<void*,unsigned> modules,functions;
            std::map<void*,std::string> names;
            TheosRenderPipeline::ResearchParameters parameters;
            NVSDK_NGX_Handle* feature{};
            Interop interop;
            ComPtr<ID3D11DeviceContext> context;
            ComPtr<ID3D12CommandQueue> queue;
            ComPtr<ID3D12Fence> fence;
            ComPtr<ID3D12CommandQueue> presentQueue;
            ComPtr<ID3D12Fence> compositionFence;
            OwnerTimeline compositionTimeline;
            OwnerTimeline timeline;
            std::atomic<std::uint64_t> sceneEpoch{1};
            // Two queued groups, the next producer, and one GPU-retiring lease.
            std::array<Slot,4> slots;
            Slot* active{};
            Slot* recording{};
            DXGI_FORMAT colorFormat{},motionFormat{};
            unsigned width{},height{},renderWidth{},renderHeight{},launches{};
            std::uint64_t frame{},frequency{};
            NVSDK_NGX_Result (*evaluate)(ID3D12GraphicsCommandList*,const NVSDK_NGX_Handle*,const NVSDK_NGX_Parameter*,PFN_NVSDK_NGX_ProgressCallback){};
            void Fail(std::string_view reason)
            {
                if (!failed) { logger::error("[DLSSG Pascal] {}. Evaluator retained; restart to retry.",reason); }
                failed=true; timeline.Fail(); compositionTimeline.Fail();
                for(auto& slot:slots) if(slot.lease.held) { slot.lease.Fail(); slot.schedule.Fail(); }
            }
        };
        // Vendor-cached callbacks, module/pack storage, submitted resources and
        // partial feature state remain valid for the rest of this process.
        Owner& State() { static auto* owner=new Owner; return *owner; }
        int __cdecl CreateModule(ID3D12Device* device,const void* bytes,unsigned count,void** output)
        {
            auto& s=State();
            if (!device || !bytes || !count || !output) { return s.module(device,bytes,count,output); }
            if (s.failed || device!=s.device) { s.Fail("unexpected CUDA module device"); return -1; }
            if (s.temporalModule && bytes == s.temporalModule && count == s.temporal.outputBytes) {
                const auto& blob = s.candidateModules[70];
                const auto result = s.module(device,blob.data(),static_cast<unsigned>(blob.size()),output);
                if (result || !*output) s.Fail("temporal-final CUDA module refused");
                else {
                    s.modules[*output] = 70;
                    const auto& midpoint = s.candidateModules[46];
                    if (!s.midpointModule && (s.module(device,midpoint.data(),static_cast<unsigned>(midpoint.size()),
                            &s.midpointModule) || !s.midpointModule)) {
                        s.Fail("midpoint CUDA module refused");
                        return -1;
                    }
                }
                return result;
            }
            for (unsigned i=0;i<std::size(kPrograms);++i) {
                const auto& p=kPrograms[i];
                if (bytes!=reinterpret_cast<unsigned char*>(s.provider)+p.rva || count!=p.bytes) { continue; }
                if (Fingerprint({static_cast<const unsigned char*>(bytes),count})!=p.hash) { break; }
                const auto r=s.replacements[i];
                const auto& blob=s.candidateModules[i];
                const auto result=s.module(device,s.candidate?blob.data():s.pack.data()+r.offset,static_cast<unsigned>(s.candidate?blob.size():r.bytes),output);
                logger::info("[DLSSG Pascal] module={} status={} bytes={}",i,result,r.bytes);
                if (!result && *output) { s.modules[*output]=i; } else { s.Fail("CUDA replacement module refused"); }
                return result;
            }
            s.Fail("unqualified CUDA module request blocked"); return -1;
        }
        int __cdecl CreateFunction(ID3D12Device* device,void* module,const char* name,void** output)
        {
            auto& s=State();
            if (s.failed || !s.modules.contains(module) || !name || !output || (s.candidate && !s.candidate->entries[s.modules.at(module)].contains(name))) { s.Fail("unknown CUDA function module"); return -1; }
            const auto result=s.function(device,module,name,output);
            if (!result && *output) { s.functions[*output]=s.modules.at(module); s.names[*output]=name; }
            else { s.Fail("CUDA replacement entry refused"); }
            if (!s.failed && s.modules.at(module)==70) {
                void* midpoint{};
                if (!s.candidate->entries[46].contains(name) ||
                    s.function(device,s.midpointModule,name,&midpoint) || !midpoint) {
                    s.Fail("midpoint CUDA entry refused");
                    return -1;
                }
                s.midpointFunctions[*output]=midpoint;
                s.functions[midpoint]=46;
                s.names[midpoint]=name;
            }
            return result;
        }
        template<class T,class F> int Record(ID3D12GraphicsCommandList* list,const T* kernels,unsigned count,F forward)
        {
            auto& s=State();
            std::vector<T> translated; if(kernels && count) translated.assign(kernels,kernels+count);
            if (!s.failed && count && !kernels) { s.Fail("null CUDA launch chain"); }
            for (unsigned i=0; !s.failed && i<count; ++i) {
                const auto& k=kernels[i];
                if (!s.functions.contains(k.function) || !k.grid.x || !k.grid.y || !k.grid.z ||
                    !k.block.x || !k.block.y || !k.block.z || std::uint64_t(k.block.x)*k.block.y*k.block.z>1024) {
                    s.Fail("unknown CUDA function or invalid launch geometry"); break;
                }
                auto& next=translated[i];
                if (s.requestedCount==1 && s.midpointFunctions.contains(k.function))
                    next.function=s.midpointFunctions.at(k.function);
                const unsigned program=s.functions.at(next.function);
                if(s.candidate) {
                    const auto* match=MatchRule(*s.candidate,program,s.width,s.height,{k.grid.x,k.grid.y,k.grid.z},{k.block.x,k.block.y,k.block.z},k.shared,k.bytes);
                    if(!match) {s.Fail("candidate original geometry/arguments mismatch");break;}
                    const auto& e=s.candidate->entries[program].at(s.names.at(next.function));
                    try {Bounds(e,match->block,match->shared);} catch(...) {s.Fail("candidate compiled bounds mismatch");break;}
                    next.grid={match->grid[0],match->grid[1],match->grid[2]};next.block={match->block[0],match->block[1],match->block[2]};next.shared=match->shared;
                }
                if (s.frame<2) { logger::info("[DLSSG Pascal launch] frame={} program={} entry={} grid={}x{}x{} block={}x{}x{} chain={}",
                    s.frame,program,s.names.at(next.function),k.grid.x,k.grid.y,k.grid.z,k.block.x,k.block.y,k.block.z,count); }
            }
            // Benign recording result lets Evaluate unwind. The entire list is
            // discarded below, including any earlier successful launch prefix.
            if (s.failed) { return 0; }
            const auto result=forward(list,translated.data(),count);
            if (result && count) { s.Fail("NVAPI CUDA chain refused; recording discarded"); return 0; }
            s.launches+=count; return result;
        }
        int __cdecl LaunchChain(ID3D12GraphicsCommandList* l,const Launch* k,unsigned n) { return Record(l,k,n,State().chain); }
        int __cdecl LaunchChainEx(ID3D12GraphicsCommandList* l,const LaunchEx* k,unsigned n) { return Record(l,k,n,State().chainEx); }

        // Legacy API capability probes are null calls in this exact provider.
        // Preserve those calls and reject every real legacy program load.
        struct LegacyV2 { size_t inSize,outSize; ID3D12Device* device; const void* bytes; unsigned count; };
        using L2=int(*)(LegacyV2*); L2 legacy2{};
        using L0=int(*)(ID3D12Device*,const void*,unsigned,unsigned,unsigned,unsigned,void**); L0 legacy0{};
        using LE=int(*)(ID3D12Device*,const void*,unsigned,unsigned,unsigned,unsigned,unsigned,const char*,void**); LE legacyEx{};
        using LN=int(*)(ID3D12Device*,const void*,unsigned,unsigned,unsigned,unsigned,const char*,void**); LN legacyName{};
        bool LegacyReal(ID3D12Device* d,const void* b,unsigned n) { if (d && b && n) { State().Fail("legacy CUDA module load blocked"); return true; } return false; }
        int L2Hook(LegacyV2* p) { return p && LegacyReal(p->device,p->bytes,p->count)?-1:legacy2(p); }
        int L0Hook(ID3D12Device*d,const void*b,unsigned n,unsigned x,unsigned y,unsigned z,void**h) { return LegacyReal(d,b,n)?-1:legacy0(d,b,n,x,y,z,h); }
        int LEHook(ID3D12Device*d,const void*b,unsigned n,unsigned x,unsigned y,unsigned z,unsigned sh,const char*name,void**h) { return LegacyReal(d,b,n)?-1:legacyEx(d,b,n,x,y,z,sh,name,h); }
        int LNHook(ID3D12Device*d,const void*b,unsigned n,unsigned x,unsigned y,unsigned z,const char*name,void**h) { return LegacyReal(d,b,n)?-1:legacyName(d,b,n,x,y,z,name,h); }
        void* __cdecl Resolve(unsigned id)
        {
            auto& s=State(); auto* fn=s.query(id); if (!fn) { return nullptr; }
            switch (id) {
            case 0xad1a677d: return reinterpret_cast<void*>(&CreateModule);
            case 0xe2436e22: return reinterpret_cast<void*>(&CreateFunction);
            case 0x24973538: return reinterpret_cast<void*>(&LaunchChain);
            case 0x846a9bf0: return reinterpret_cast<void*>(&LaunchChainEx);
            case 0x299f5fdc: legacy2=reinterpret_cast<L2>(fn); return reinterpret_cast<void*>(&L2Hook);
            case 0x2a2c79e8: legacy0=reinterpret_cast<L0>(fn); return reinterpret_cast<void*>(&L0Hook);
            case 0x3151211b: legacyEx=reinterpret_cast<LE>(fn); return reinterpret_cast<void*>(&LEHook);
            case 0x1dc7261f: legacyName=reinterpret_cast<LN>(fn); return reinterpret_cast<void*>(&LNHook);
            default: return fn;
            }
        }
        FARPROC WINAPI GetProc(HMODULE module,LPCSTR name)
        {
            const auto fn=::GetProcAddress(module,name);
            if (reinterpret_cast<std::uintptr_t>(name)>65535 && !std::strcmp(name,"nvapi_QueryInterface")) {
                if (module!=State().nvapi) { State().Fail("unexpected NVAPI module"); return nullptr; }
                return reinterpret_cast<FARPROC>(&Resolve);
            }
            return fn;
        }
        bool Write(void* address,const void* bytes,std::size_t count)
        {
            DWORD old{},ignored{};
            if (!VirtualProtect(address,count,PAGE_EXECUTE_READWRITE,&old)) { return false; }
            std::memcpy(address,bytes,count);
            const bool flushed=FlushInstructionCache(GetCurrentProcess(),address,count)!=FALSE;
            return VirtualProtect(address,count,old,&ignored)!=FALSE && flushed && !std::memcmp(address,bytes,count);
        }
        unsigned PhysicalSm(void* object)
        {
            const auto* p=static_cast<const unsigned char*>(object);
            if (p[0x370]) { unsigned v{}; std::memcpy(&v,p+0x36c,4); return v; }
            unsigned arch{}; std::memcpy(&arch,p+0x368,4);
            switch (arch) { case 0x130:return 61; case 0x160:return 75; case 0x170:return 86;
            case 0x180:return 90; case 0x190:return 89; case 0x1b0:return 120; default:return 10000; }
        }
        bool Prepare(Owner& s)
        {
            auto* base=reinterpret_cast<unsigned char*>(s.provider);
            struct Code { unsigned rva,bytes; unsigned long long hash; };
            constexpr Code code[]={{0x4d9f0,0x381,0x87f956430958b6adull},{0x46410,0x14e0,0x1673fa7bd3d78b8eull},
                {0x4b730,0x1f1f,0x6110aa99dd5aee70ull},{0x5d1e0,0xc1a,0xe4486da426b72aafull},
                {0x601a0,0x11c6,0x095d22d6fb2bd5dd7ull},{0x1b6c0,0x76,0x9ff9056703bfdf13ull}};
            for (auto c:code) {
                DWORD64 image{}; const auto* entry=RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(base+c.rva),&image,nullptr);
                if (!entry || image!=reinterpret_cast<DWORD64>(base) || entry->BeginAddress!=c.rva || entry->EndAddress!=c.rva+c.bytes ||
                    Fingerprint({base+c.rva,c.bytes})!=c.hash) { return false; }
            }
            if (std::memcmp(base+0x4da50,"\x7e\x23",2) || std::memcmp(base+0x4db91,"\x7e\x20",2)) { return false; }
            auto* nt=reinterpret_cast<IMAGE_NT_HEADERS64*>(base+reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
            const auto& directory=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
            void** slot{};
            for (auto* desc=reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base+directory.VirtualAddress);desc->Name;++desc) {
                if (!desc->OriginalFirstThunk) { continue; }
                auto* names=reinterpret_cast<IMAGE_THUNK_DATA64*>(base+desc->OriginalFirstThunk);
                auto* iat=reinterpret_cast<IMAGE_THUNK_DATA64*>(base+desc->FirstThunk);
                for (;names->u1.AddressOfData;++names,++iat) {
                    if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) { continue; }
                    const auto* name=reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base+names->u1.AddressOfData);
                    if (!std::strcmp(reinterpret_cast<const char*>(name->Name),"GetProcAddress")) {
                        if (slot) { return false; } slot=reinterpret_cast<void**>(&iat->u1.Function);
                    }
                }
            }
            if (!slot || *slot!=reinterpret_cast<void*>(&::GetProcAddress)) { return false; }
            unsigned char jump[12]={0x48,0xb8}; auto target=&PhysicalSm; std::memcpy(jump+2,&target,8); jump[10]=0xff; jump[11]=0xe0;
            // Exclusive cold provider, all contracts qualified before mutation.
            // On any failure the whole owner is retained and no Init/Create runs.
            const auto resolver=&GetProc;
            return Write(slot,&resolver,sizeof(resolver)) && Write(base+0x1b6c0,jump,sizeof(jump)) &&
                Write(base+0x4da50,"\x90\x90",2) && Write(base+0x4db91,"\x90\x90",2);
        }
        bool PrepareCountPolicy(HMODULE provider)
        {
            // Qualify both independent architecture decisions on the pinned provider
            // before Init. The hardware query still reports the physical architecture.
            constexpr std::array<unsigned char,8> prefix{0x81,0xfd,0xb0,1,0,0,0x0f,0x8c};
            constexpr std::array<unsigned char,5> capacity{0xbf,5,0,0,0};
            constexpr std::array<unsigned char,11> flag{0x3d,0xb0,1,0,0,0x0f,0x93,0xc0,0x88,0x47,0x28};
            auto first = MFGPatch::FindExecutable(provider,17,[&](auto bytes) {
                return std::equal(prefix.begin(),prefix.end(),bytes.begin()) &&
                    std::equal(capacity.begin(),capacity.end(),bytes.begin()+12);
            });
            auto second = MFGPatch::FindExecutable(provider,flag.size(),[&](auto bytes) {
                return std::equal(flag.begin(),flag.end(),bytes.begin());
            });
            constexpr unsigned char pascalArchitecture = 0x30;
            return first && second && Write(first+2,&pascalArchitecture,1) && Write(second+1,&pascalArchitecture,1);
        }
        bool PublishTemporal(Owner& s)
        {
            if (!midpoint_fix::BuildAmpereTemporalClone(s.provider,s.temporal)) return false;
            const auto& clone = s.temporal;
            auto* slot = reinterpret_cast<uintptr_t*>(clone.slot);
            if (*slot != clone.originalDescriptor) return false;
            std::memcpy(&s.temporalModule,reinterpret_cast<void*>(clone.replacementDescriptor+8),sizeof(void*));
            return s.temporalModule && Write(slot,&clone.replacementDescriptor,sizeof(*slot));
        }
        bool Hags(const LUID& luid)
        {
            D3DKMT_OPENADAPTERFROMLUID open{}; open.AdapterLuid=luid;
            if (D3DKMTOpenAdapterFromLuid(&open)!=0) { return false; }
            D3DKMT_WDDM_2_7_CAPS caps{}; D3DKMT_QUERYADAPTERINFO info{}; info.hAdapter=open.hAdapter;
            info.Type=KMTQAITYPE_WDDM_2_7_CAPS; info.pPrivateDriverData=&caps; info.PrivateDriverDataSize=sizeof(caps);
            const auto result=D3DKMTQueryAdapterInfo(&info); D3DKMT_CLOSEADAPTER close{open.hAdapter}; D3DKMTCloseAdapter(&close);
            return result==0 && caps.HwSchSupported && caps.HwSchEnabled;
        }
        const char* CheckInputs(const Configuration& config, const LUID& luid)
        {
            const auto hw = NeuralRendering::QueryNeuralHardware(luid, true);
            if (!hw.cudaReady) return "CUDA is unavailable on the rendering adapter.";
            if (!hw.adapterMatched || hw.architecture != 61) return "DLSS-G requires a physical sm_61 rendering adapter.";
            if (!hw.nvapiReady) return "The NVIDIA driver is missing required NVAPI functions.";
            if (hw.driverVersion < 58278 || hw.driverVersion >= 59000)
                return "GTX 10 DLSS-G requires NVIDIA R580 driver 582.78 or newer.";
            if (hw.cudaDriver < 12090) return "GTX 10 DLSS-G requires CUDA driver API 12.9 or newer.";
            if (!Hags(luid)) return "Enable hardware-accelerated GPU scheduling (HAGS) and restart Windows.";
            using NeuralRenderingRuntimeIdentity::VerifyExpected;
            const auto provider = VerifyExpected(config.provider, kProviderBytes, kProviderSha, true);
            if (!provider.present) return "The packaged nvngx_dlssg.dll is missing or unreadable.";
            if (!provider.matched) return "The packaged nvngx_dlssg.dll does not match NVIDIA 310.9.1.";
            const auto pack = VerifyExpected(config.pack, kC15PackBytes, kC15PackSha, true);
            if (!pack.present) return "The Universal GTX 10 DLSS-G pack is missing or unreadable.";
            if (!pack.matched) return "The Universal GTX 10 DLSS-G pack does not match c15.";
            return nullptr;
        }
        template<class T> T Export(HMODULE module,const char* name) { return reinterpret_cast<T>(GetProcAddress(module,name)); }
        bool Bootstrap(Owner& s,ID3D11Device* device11,ID3D12Device* device12,ID3D12CommandQueue* queue)
        {
            s.device=device12;
            if (!s.device || !queue || !device11) { return false; }
            const auto luid=s.device->GetAdapterLuid(); const auto hw=NeuralRendering::QueryNeuralHardware(luid,true);
            logger::info("[DLSSG Pascal] LUID={}:{} device={:04X} SM={} driver={} CUDA={} HAGS={}",
                luid.HighPart,luid.LowPart,hw.deviceId,hw.architecture,hw.driverVersion,hw.cudaDriver,Hags(luid));
            device11->GetImmediateContext(&s.context);
            s.queue=queue;
            // Retain read-only file locks across verification and loading so a
            // changed disk identity cannot race the admitted image/pack bytes.
            s.providerFile=CreateFileW(s.config.provider.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
            s.packFile=CreateFileW(s.config.pack.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
            if (s.providerFile==INVALID_HANDLE_VALUE || s.packFile==INVALID_HANDLE_VALUE) { return false; }
            if (const auto* reason = CheckInputs(s.config, luid)) {
                s.refusal = reason;
                return false;
            }
            // ANR can own a different DLL with the same name. Only touch our
            // verified package path while it has no owner.
            if (PluginPaths::HasConflictingLoadedModule(s.config.provider, true)) {
                s.refusal = "Another component already loaded the packaged DLSS-G runtime.";
                return false;
            }
            std::ifstream input(s.config.pack, std::ios::binary);
            s.pack = {std::istreambuf_iterator<char>(input), {}};
            try {
                s.candidate = ReadCandidate(s.pack);
                for (unsigned i = 0; i < s.candidateModules.size(); ++i)
                    s.candidateModules[i] = WrapCandidate(s.candidate->blobs[i]);
            } catch (const std::exception& e) {
                logger::error("[DLSSG Pascal] candidate rejected: {}", e.what());
                return false;
            }
            s.nvapi=LoadLibraryExW(L"nvapi64.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
            s.query=Export<Query>(s.nvapi,"nvapi_QueryInterface"); if (!s.query) { return false; }
            s.module=reinterpret_cast<Module>(s.query(0xad1a677d));s.function=reinterpret_cast<Function>(s.query(0xe2436e22));
            s.chain=reinterpret_cast<Chain>(s.query(0x24973538));s.chainEx=reinterpret_cast<ChainEx>(s.query(0x846a9bf0));
            if (!s.module || !s.function || !s.chain || !s.chainEx) { return false; }
            wchar_t folder[32768]{};DWORD bytes=sizeof(folder);
            if (RegGetValueW(HKEY_LOCAL_MACHINE,L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore",L"FullPath",RRF_RT_REG_SZ,nullptr,folder,&bytes)!=ERROR_SUCCESS) { return false; }
            const auto core=std::filesystem::path(folder)/L"_nvngx.dll";
            s.core=LoadLibraryExW(core.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            s.provider=LoadLibraryExW(s.config.provider.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (!s.core || !s.provider || !PluginPaths::EqualPath(PluginPaths::ModulePath(s.provider),s.config.provider) ||
                !s.pathHook.Install(s.provider,core) || !Prepare(s)) { return false; }
            if (!AdmitsCount(s.requestedCount, true) || !PrepareCountPolicy(s.provider)) return false;
            using Init=NVSDK_NGX_Result(*)(unsigned long long,const wchar_t*,ID3D12Device*,NVSDK_NGX_Version,const NVSDK_NGX_Parameter*);
            using Populate=NVSDK_NGX_Result(*)(NVSDK_NGX_Parameter*);
            using PopulateDevice=NVSDK_NGX_Result(*)(ID3D12Device*,NVSDK_NGX_Parameter*);
            const auto init=Export<Init>(s.provider,"NVSDK_NGX_D3D12_Init_Ext");
            const auto populate=Export<Populate>(s.provider,"NVSDK_NGX_D3D12_PopulateParameters_Impl");
            const auto populateDevice=Export<PopulateDevice>(s.provider,"NVSDK_NGX_D3D12_PopulateDeviceParameters_Impl");
            const auto create=Export<decltype(&NVSDK_NGX_D3D12_CreateFeature)>(s.provider,"NVSDK_NGX_D3D12_CreateFeature");
            s.evaluate=Export<decltype(s.evaluate)>(s.provider,"NVSDK_NGX_D3D12_EvaluateFeature");
            if (!init || !populate || !populateDevice || !create || !s.evaluate) { return false; }
            const auto data=std::filesystem::temp_directory_path()/L"TRP-DLSSG-Pascal";std::filesystem::create_directories(data);
            auto result=init(0x0876232c,data.c_str(),s.device,static_cast<NVSDK_NGX_Version>(0x13),nullptr);
            logger::info("[DLSSG Pascal] Init_Ext={:08X}",static_cast<unsigned>(result));if (NVSDK_NGX_FAILED(result)) { return false; }
            const auto populated=populate(&s.parameters), populatedDevice=populateDevice(s.device,&s.parameters);
            logger::info("[DLSSG Pascal] Populate={:08X} PopulateDevice={:08X}",static_cast<unsigned>(populated),static_cast<unsigned>(populatedDevice));
            if (NVSDK_NGX_FAILED(populated) || NVSDK_NGX_FAILED(populatedDevice)) { return false; }
            if (!PublishTemporal(s)) return false;
            const auto transport=s.interop.Initialize(device11,s.device,queue);
            logger::info("[DLSSG Pascal] Interop={:08X}",static_cast<unsigned>(transport));
            if (FAILED(transport)) { return false; }
            if(FAILED(s.device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&s.fence))) ||
                FAILED(queue->GetTimestampFrequency(&s.frequency)) || !s.frequency) return false;
            s.bootstrapped=true;return true;
        }
        bool Initialize(Owner& s,ID3D11Device* device11,ID3D12Device* device12,ID3D12CommandQueue* queue,D3D11_TEXTURE2D_DESC c,D3D11_TEXTURE2D_DESC d,D3D11_TEXTURE2D_DESC m,unsigned renderWidth,unsigned renderHeight)
        {
            if(!s.bootstrapped) {
                if(s.bootAttempted) return false;
                s.bootAttempted=true;
                if(!Bootstrap(s,device11,device12,queue)) return false;
            }
            if ((c.Format!=DXGI_FORMAT_R8G8B8A8_UNORM && c.Format!=DXGI_FORMAT_B8G8R8A8_UNORM) || m.Format!=DXGI_FORMAT_R16G16_FLOAT ||
                (d.Format!=DXGI_FORMAT_R32_FLOAT && d.Format!=DXGI_FORMAT_R32_TYPELESS && d.Format!=DXGI_FORMAT_R24G8_TYPELESS && d.Format!=DXGI_FORMAT_R32G8X24_TYPELESS) ||
                !FrameExtent{renderWidth,renderHeight}.Fits(d) || !FrameExtent{renderWidth,renderHeight}.Fits(m) ||
                !c.Width || !c.Height || c.Width>2560 || c.Height>1440) { return false; }
            s.width=c.Width;s.height=c.Height;s.renderWidth=renderWidth;s.renderHeight=renderHeight;
            d.Width=m.Width=renderWidth;d.Height=m.Height=renderHeight;
            device11->GetImmediateContext(&s.context);
            s.queue=queue;s.colorFormat=c.Format;s.motionFormat=m.Format;
            const auto create=Export<decltype(&NVSDK_NGX_D3D12_CreateFeature)>(s.provider,"NVSDK_NGX_D3D12_CreateFeature");
            s.parameters.Set("DLSSG.Width",s.width);s.parameters.Set("DLSSG.Height",s.height);s.parameters.Set("DLSSG.InternalWidth",s.renderWidth);s.parameters.Set("DLSSG.InternalHeight",s.renderHeight);
            s.parameters.Set("DLSSG.BackbufferFormat",static_cast<unsigned>(c.Format));s.parameters.Set("DLSSG.MultiFrameCount",s.requestedCount);
            ID3D12GraphicsCommandList* list{};if (FAILED(s.interop.Begin(Work::FrameGeneration,&list))) { return false; }
            const auto result=create(list,NVSDK_NGX_Feature_FrameGeneration,&s.parameters,&s.feature);
            logger::info("[DLSSG Pascal] CreateFeature={:08X} handle={}",static_cast<unsigned>(result),static_cast<void*>(s.feature));
            if (NVSDK_NGX_FAILED(result) || !s.feature || s.failed) { s.interop.Discard(Work::FrameGeneration);return false; }
            if (FAILED(s.interop.Submit(Work::FrameGeneration)) || FAILED(s.interop.Drain())) { return false; }
            s.initialized=true;return true;
        }
    }

    // Bounded diagnostic readbacks run after Evaluate retirement and outside its
    // timestamps. Capture runs must be measured separately from timing controls.
    static void CapturePair(Owner& s,Slot& t,ID3D12Resource* presented=nullptr,const char* presentedLabel=nullptr)
    {
        if (s.config.capture.empty()) return;
        if(presented ? (t.frame<120 || t.frame>122) : (t.native || (t.frame!=120 && t.frame!=240 && t.frame!=360))) return;
        std::filesystem::create_directories(s.config.capture);
        auto& captureInterop=presented?t.presentInterop:t.interop;
        const auto desc=(presented?presented:t.generated.Get())->GetDesc();
        const bool rgba=desc.Format==DXGI_FORMAT_R8G8B8A8_UNORM;
        const bool bgra=desc.Format==DXGI_FORMAT_B8G8R8A8_UNORM;
        if (!rgba && !bgra) { logger::warn("[DLSSG Pascal capture] unsupported format={}",unsigned(desc.Format));return; }
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};UINT64 bytes{};
        s.device->GetCopyableFootprints(&desc,0,1,0,&fp,nullptr,nullptr,&bytes);
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC buffer{};buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;buffer.Width=bytes;
        buffer.Height=1;buffer.DepthOrArraySize=1;buffer.MipLevels=1;buffer.SampleDesc.Count=1;buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        // Owner retention covers even a failed submission or retirement.
        static auto* retained=new std::vector<ComPtr<ID3D12Resource>>;
        std::vector<std::pair<ID3D12Resource*,const char*>> targets;
        if(presented) {
            targets.emplace_back(presented,presentedLabel);
            if(t.issued && t.issued->image==NativeSchedule::Image::Generated) {
                targets.emplace_back(t.color.texture12.Get(),"finished-scene");
                targets.emplace_back(t.ui.Get(),"current-ui");
                targets.emplace_back(t.Output(t.issued->ordinal+1),"generated-scene");
            }
        }
        else targets={{t.generated.Get(),"generated"},{t.color.texture12.Get(),"real-current"}};
        for (auto [texture,label]:targets) {
            ComPtr<ID3D12Resource> readback;
            if (FAILED(s.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback)))) throw std::runtime_error("capture allocation failed");
            retained->push_back(readback);
            ID3D12GraphicsCommandList* list{};
            if (FAILED(captureInterop.Begin(Work::FrameGeneration,&list))) throw std::runtime_error("capture begin failed");
            D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.pResource=texture;
            b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;b.Transition.StateBefore=D3D12_RESOURCE_STATE_COMMON;b.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;
            list->ResourceBarrier(1,&b);
            D3D12_TEXTURE_COPY_LOCATION dst{},src{};dst.pResource=readback.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;dst.PlacedFootprint=fp;
            src.pResource=texture;src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
            std::swap(b.Transition.StateBefore,b.Transition.StateAfter);list->ResourceBarrier(1,&b);
            if (FAILED(captureInterop.Submit(Work::FrameGeneration)) || FAILED(captureInterop.Drain(!presented))) throw std::runtime_error("capture retirement failed");
            void* mapped{};D3D12_RANGE range{0,static_cast<SIZE_T>(bytes)};
            if (FAILED(readback->Map(0,&range,&mapped))) throw std::runtime_error("capture map failed");
            const auto file=s.config.capture/(std::to_string(t.frame)+(presented && t.ticket.generatedCount>1 ? "-"+std::to_string(t.issued->ordinal+1) : "")+"-"+label+"-"+std::to_string(s.width)+"x"+std::to_string(s.height)+(rgba?".rgba":".bgra"));
            std::ofstream out(file,std::ios::binary);
            const bool written=WriteCaptureRows(out,{static_cast<const char*>(mapped),static_cast<std::size_t>(bytes)},fp.Offset,fp.Footprint.RowPitch,s.width,s.height);
            D3D12_RANGE none{};readback->Unmap(0,&none);retained->pop_back();
            if (!written) throw std::runtime_error("capture write failed");
            logger::info("[DLSSG Pascal capture] frame={} label={} path={}",t.frame,label,file.string());
        }
    }

    static bool Signal(Owner& s,Slot& t)
    {
        const auto value=s.timeline.Reserve();
        if(!value || !s.timeline.Publish(value,SUCCEEDED(s.queue->Signal(s.fence.Get(),value))) || !t.lease.Submitted(value)) {
            s.Fail("owner fence signal failed after submission");return false;
        }
        return true;
    }
    static bool Harvest(Owner& s)
    {
        if(s.failed || !s.fence) return !s.failed;
        const auto completed=s.fence->GetCompletedValue();
        const auto readersCompleted=s.compositionFence?s.compositionFence->GetCompletedValue():0;
        if(completed==OwnerTimeline::Removed || readersCompleted==OwnerTimeline::Removed) {s.Fail("owner fence reports device removal");return false;}
        for(auto& t:s.slots) {
            if(!t.lease.Releasable(s.timeline,completed,readersCompleted)) continue;
            std::uint64_t* ticks{};D3D12_RANGE read{0,t.timestampCount*sizeof(std::uint64_t)};
            if(FAILED(t.timestamps->Map(0,&read,reinterpret_cast<void**>(&ticks)))) {s.Fail("timestamp readback failed");return false;}
            const auto ms=1000.0*static_cast<double>(ticks[1]-ticks[0])/s.frequency;
#if defined(TRP_DLSSG_PASCAL_PROBE)
            for (unsigned at=2; at<t.timestampCount; at+=2) {
                const auto indexMs=1000.0*static_cast<double>(ticks[at+1]-ticks[at])/s.frequency;
                logger::info("[DLSSG Pascal index cost] frame={} index={} gpuMs={:.6f}",t.frame,at/2,indexMs);
            }
#endif
            D3D12_RANGE none{};t.timestamps->Unmap(0,&none);
            if (s.config.verbose) logger::info("[DLSSG Pascal cost] frame={} application={} output={}x{} render={}x{} launches={} gpuMs={:.6f} reset={} offscreen={}",
                t.frame,t.appFrame,s.width,s.height,s.renderWidth,s.renderHeight,t.launches,ms,t.reset,!t.native);
            CapturePair(s,t);
            if(t.schedule.Retained() && !t.schedule.Retire(completed,readersCompleted)) {s.Fail("schedule retirement disagrees with slot");return false;}
            t.compose.ReleaseAfterRetirement();t.borrowed11={};t.borrowed12={};
            t.lease.Release(s.timeline,completed,readersCompleted);
        }
        return true;
    }
    static bool AllocateSlot(Owner& s,Slot& t,ID3D11Device* device11,HRESULT& failure)
    {
        if(t.generated) return true;
        const auto allocated=[&](HRESULT result) {failure=result;return SUCCEEDED(result);};
        if(s.config.refuseSlotAllocation) {failure=E_OUTOFMEMORY;return false;}
        if(!allocated(t.interop.Initialize(device11,s.device,s.queue.Get()))) return false;
        if(s.presentQueue && !allocated(t.presentInterop.Initialize(device11,s.device,s.presentQueue.Get()))) return false;
        D3D11_TEXTURE2D_DESC c{};c.Width=s.width;c.Height=s.height;c.MipLevels=1;c.ArraySize=1;
        c.Format=s.colorFormat;c.SampleDesc.Count=1;c.Usage=D3D11_USAGE_DEFAULT;
        c.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET|D3D11_BIND_UNORDERED_ACCESS;
        auto d=c,m=c;d.Width=m.Width=s.renderWidth;d.Height=m.Height=s.renderHeight;
        d.Format=DXGI_FORMAT_R32_FLOAT;m.Format=s.motionFormat;
        for(auto [desc,target]:{std::pair{&c,&t.color},std::pair{&d,&t.depth},std::pair{&m,&t.motion}})
            if(!allocated(t.interop.CreateSharedTexture(*desc,*target))) return false;
        auto desc=t.color.texture12->GetDesc();desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        for(auto* output:{std::addressof(t.real),std::addressof(t.ui),std::addressof(t.generated)})
            if(!allocated(s.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(output->ReleaseAndGetAddressOf())))) return false;
        D3D12_QUERY_HEAP_DESC q{};q.Type=D3D12_QUERY_HEAP_TYPE_TIMESTAMP;q.Count=timestampCapacity;
        if(!allocated(s.device->CreateQueryHeap(&q,IID_PPV_ARGS(&t.queries)))) return false;
        heap.Type=D3D12_HEAP_TYPE_READBACK;desc={};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width=timestampCapacity*sizeof(std::uint64_t);desc.Height=1;desc.DepthOrArraySize=1;desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return allocated(s.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&t.timestamps)));
    }
    static HRESULT AllocateGroupOutputs(Owner& s, Slot& t)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        const auto desc = t.generated->GetDesc();
        return t.extra.Ensure(s.requestedCount, [&](ID3D12Resource** output) {
            return s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
                &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(output));
        });
    }
    static Slot* Acquire(Owner& s,ID3D11Device* device11)
    {
        if(!Harvest(s)) return nullptr;
        for(auto& t:s.slots) if(t.lease.Acquire()) {
            HRESULT failure=E_FAIL;
            if(!AllocateSlot(s,t,device11,failure) || FAILED(failure = AllocateGroupOutputs(s,t))) {
                if(failure==E_OUTOFMEMORY && t.lease.RefuseUnsubmitted()) {
                    // No commands or borrowed inputs exist in this slot yet.
                    // Keep partial allocations/provider state resident, allow
                    // existing readers to retire, and use current passthrough.
                    s.demoted=s.gap=true;
                    logger::warn("[DLSSG Pascal] demotion=1 retained slot allocation refused before submission; current-frame passthrough until restart injected={}",s.config.refuseSlotAllocation);
                } else s.Fail("retained slot allocation failed");
                return nullptr;
            }
            t.frame=s.frame;t.issued.reset();return &t;
        }
        for (std::size_t i=0;i<s.slots.size();++i) {
            const auto& t=s.slots[i];
            logger::info("[DLSSG Pascal slots] index={} application={} held={} closed={} failed={} whole={} last={} completed={} compositionCompleted={} reader={}",
                i,t.appFrame,t.lease.held,t.lease.closed,t.lease.failed,t.lease.whole,t.lease.last,
                s.fence->GetCompletedValue(),s.compositionFence?s.compositionFence->GetCompletedValue():0,t.lease.reader);
        }
        s.gap=true; // Bounded backpressure: no blocking wait, no old output.
        return nullptr;
    }
    static bool InitializeFor(Owner& s,ID3D11Device* device11,ID3D12Device* device12,ID3D12CommandQueue* queue,
        D3D11_TEXTURE2D_DESC c,D3D11_TEXTURE2D_DESC d,D3D11_TEXTURE2D_DESC m,unsigned rw,unsigned rh)
    {
        if(!s.attempted) {
            s.attempted=true;
            if(!Initialize(s,device11,device12,queue,c,d,m,rw,rh)) {s.Fail("startup admission/bootstrap refused");return false;}
        }
        if(device12!=s.device || queue!=s.queue.Get()) {s.Fail("research device/queue changed");return false;}
        // This research feature is fixed-size. A changed size/encoding safely
        // passes through; returning to the admitted geometry primes history.
        if(c.Width!=s.width || c.Height!=s.height || rw!=s.renderWidth || rh!=s.renderHeight ||
            !FrameExtent{rw,rh}.Fits(d) || !FrameExtent{rw,rh}.Fits(m) || c.Format!=s.colorFormat || m.Format!=s.motionFormat) {
            s.gap=true;return false;
        }
        return true;
    }
    static bool EvaluateSlot(Owner& s,Slot& t,ID3D12GraphicsCommandList* list,const sl::Constants& camera)
    {
            auto& p=s.parameters;
            p.Set("DLSSG.MultiFrameCount",s.requestedCount);p.Set("DLSSG.BackbufferFrameID",static_cast<unsigned long long>(s.frame));
            p.Set("DLSSG.ClipToPrevClip",const_cast<sl::float4x4*>(&camera.clipToPrevClip));p.Set("DLSSG.PrevClipToClip",const_cast<sl::float4x4*>(&camera.prevClipToClip));
            p.Set("DLSSG.CameraViewToClip",const_cast<sl::float4x4*>(&camera.cameraViewToClip));p.Set("DLSSG.ClipToCameraView",const_cast<sl::float4x4*>(&camera.clipToCameraView));
            p.Set("DLSSG.MvecScaleX",camera.mvecScale.x);p.Set("DLSSG.MvecScaleY",camera.mvecScale.y);
            p.Set("DLSSG.CameraNear",camera.cameraNear);p.Set("DLSSG.CameraFar",camera.cameraFar);p.Set("DLSSG.CameraFOV",camera.cameraFOV);p.Set("DLSSG.CameraAspectRatio",camera.cameraAspectRatio);
            p.Set("DLSSG.JitterOffsetX",camera.jitterOffset.x);p.Set("DLSSG.JitterOffsetY",camera.jitterOffset.y);p.Set("DLSSG.DepthInverted",camera.depthInverted==sl::eTrue?1u:0u);
            p.Set("DLSSG.CameraMotionIncluded",camera.cameraMotionIncluded==sl::eTrue?1u:0u);p.Set("DLSSG.MvecDilated",camera.motionVectorsDilated==sl::eTrue?1u:0u);p.Set("DLSSG.MvecJittered",camera.motionVectorsJittered==sl::eTrue?1u:0u);
            p.Set("DLSSG.CameraPosX",camera.cameraPos.x);p.Set("DLSSG.CameraPosY",camera.cameraPos.y);p.Set("DLSSG.CameraPosZ",camera.cameraPos.z);
            p.Set("DLSSG.CameraUpX",camera.cameraUp.x);p.Set("DLSSG.CameraUpY",camera.cameraUp.y);p.Set("DLSSG.CameraUpZ",camera.cameraUp.z);
            p.Set("DLSSG.CameraRightX",camera.cameraRight.x);p.Set("DLSSG.CameraRightY",camera.cameraRight.y);p.Set("DLSSG.CameraRightZ",camera.cameraRight.z);
            p.Set("DLSSG.CameraFwdX",camera.cameraFwd.x);p.Set("DLSSG.CameraFwdY",camera.cameraFwd.y);p.Set("DLSSG.CameraFwdZ",camera.cameraFwd.z);
            p.Set("DLSSG.Backbuffer",t.color.texture12.Get());p.Set("DLSSG.HUDLess",t.color.texture12.Get());p.Set("DLSSG.Depth",t.depth.texture12.Get());p.Set("DLSSG.MVecs",t.motion.texture12.Get());p.Set("DLSSG.OutputReal",t.real.Get());
        s.launches=0;list->EndQuery(t.queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0);
        for (unsigned index = 1; index <= s.requestedCount; ++index) {
            p.Set("DLSSG.Reset",t.reset && index == 1 ? 1u : 0u);
            p.Set("DLSSG.MultiFrameIndex",index);
            p.Set("DLSSG.OutputInterpolated",t.Output(index));
#if defined(TRP_DLSSG_PASCAL_PROBE)
            list->EndQuery(t.queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,2*index);
#endif
            const auto result = s.evaluate(list,s.feature,&p,nullptr);
#if defined(TRP_DLSSG_PASCAL_PROBE)
            list->EndQuery(t.queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,2*index+1);
#endif
            if (s.failed || NVSDK_NGX_FAILED(result)) {
                logger::error("[DLSSG Pascal] Evaluate index={} count={} result={:08X}",index,s.requestedCount,unsigned(result));
                t.interop.Discard(Work::FrameGeneration);s.recording=nullptr;
                s.Fail("evaluation failed; complete recording discarded");return false;
            }
        }
        list->EndQuery(t.queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,1);
#if defined(TRP_DLSSG_PASCAL_PROBE)
        t.timestampCount=2+2*s.requestedCount;
#endif
        list->ResolveQueryData(t.queries.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0,t.timestampCount,t.timestamps.Get(),0);
        t.launches=s.launches;s.recording=nullptr;
        if(FAILED(t.interop.Submit(Work::FrameGeneration)) || !Signal(s,t)) {s.Fail("evaluation submission failed");return false;}
        ++s.frame;s.previousCount=s.requestedCount;s.gap=false;return true;
    }
    static void DiscardException(Owner& s,const std::exception& e)
    {
        if(s.recording) {s.recording->interop.Discard(Work::FrameGeneration);s.recording=nullptr;}
        s.Fail(e.what());
    }
    unsigned MaximumOffscreenGeneratedFrames()
    {
        auto& s=State();
        std::lock_guard lock(s.mutex);
        if (!s.initialized || s.failed || s.demoted) return 0;
        return s.temporalModule && !s.presentQueue && s.colorFormat==DXGI_FORMAT_R8G8B8A8_UNORM ? 3 : 1;
    }
    bool EvaluateOffscreen(ID3D11Device* device11,ID3D12Device* device12,ID3D12CommandQueue* queue,
        ID3D11Texture2D* color,ID3D11Texture2D* depth,ID3D11Texture2D* motion,const sl::Constants& camera,bool reset,unsigned rw,unsigned rh,
        unsigned generatedCount,const OffscreenReader& reader)
    {
        auto& s=State();std::lock_guard lock(s.mutex);if(s.failed || s.demoted) return false;
        try {
            if (!AdmitsCount(generatedCount,true) || s.active ||
                (s.presentQueue && generatedCount != 1)) {s.gap=true;return false;}
            s.requestedCount = generatedCount;
            if(!Harvest(s)) return false;
            if(!color || !depth || !motion) {s.gap=true;return false;}
            D3D11_TEXTURE2D_DESC c{},d{},m{};color->GetDesc(&c);depth->GetDesc(&d);motion->GetDesc(&m);
            if (!SupportedOutput(c.Width,c.Height,c.Format) ||
                (generatedCount>1 && c.Format!=DXGI_FORMAT_R8G8B8A8_UNORM)) {s.gap=true;return false;}
            if(!InitializeFor(s,device11,device12,queue,c,d,m,rw,rh)) return false;
            auto* slot=Acquire(s,device11);if(!slot) return false;auto& t=*slot;
            t.native=false;t.appFrame=s.frame;t.reset=PrimeGroup(reset || s.gap || camera.reset==sl::eTrue,s.previousCount,generatedCount);
            t.camera=camera;t.borrowed11={color,depth,motion};
            if(FAILED(t.interop.CopyInput(color,t.color)) ||
                FAILED(t.depthCopy.Copy(s.context.Get(),depth,t.depth.texture11.Get(),{rw,rh})) ||
                FAILED(t.interop.CopyInputRegion(motion,t.motion,{rw,rh})) ||
                FAILED(t.interop.SignalD3D11(Work::FrameGeneration))) {s.Fail("input copy/fence failed");return false;}
            ID3D12GraphicsCommandList* list{};
            if(FAILED(t.interop.Begin(Work::FrameGeneration,&list))) {s.Fail("begin evaluation failed");return false;}
            s.recording=&t;
            if(!EvaluateSlot(s,t,list,t.camera)) return false;
            if (reader && !t.reset) {
                for (unsigned index=1; index<=generatedCount; ++index) reader(index,t.Output(index));
                if (!Signal(s,t)) return false;
            }
            t.lease.Close();
            // GPU dependency only; the producer cannot overwrite borrowed input
            // textures while their D3D11 copies are still outstanding.
            if(FAILED(t.interop.WaitD3D11(Work::FrameGeneration))) s.Fail("input reuse GPU wait failed");
            return !s.failed;
        } catch(const std::exception& e) {DiscardException(s,e);return false;}
    }
    const char* AdmissionReason(const LUID& luid)
    {
        return CheckInputs(State().config, luid);
    }
    bool TraceEnabled() { return State().config.verbose; }
    int PollProviderRequest(unsigned& multiplier)
    {
        auto& s=State();
        if(s.config.switchRequests.empty()) return -1;
        static auto last=std::chrono::steady_clock::time_point{};
        static std::uint64_t consumed{};
        const auto now=std::chrono::steady_clock::now();
        if(now-last<std::chrono::milliseconds(100)) return -1;
        last=now;
        std::ifstream in(s.config.switchRequests);
        std::uint64_t sequence{};int provider{-1};
        if(!(in>>sequence>>provider) || sequence<=consumed || !ValidProvider(provider)) return -1;
        unsigned requested{};
        if (in >> requested) {
            if (requested < 2 || requested > 4) return -1;
            multiplier = requested;
        }
        consumed=sequence;
        logger::info("[DLSSG Pascal switch request] sequence={} provider={}; same RequestProvider path as menu Apply",sequence,provider);
        return provider;
    }
    bool StartResident(ID3D11Device* device11,ID3D12Device* device12,ID3D12CommandQueue* queue)
    {
        auto& s=State();std::lock_guard lock(s.mutex);
        if(s.failed) return false;
        if(s.bootAttempted) return s.bootstrapped;
        s.bootAttempted=true;
        try {
            if(!Bootstrap(s,device11,device12,queue)) {s.Fail("GTX 10 evaluator initialization failed");return false;}
            logger::info("[DLSSG Pascal] GTX 10 evaluator ready; direct NGX/patches/pinned pack retained across provider switches");
            return true;
        } catch(const std::exception& e) {s.Fail(e.what());return false;}
    }
    const char* NativeUnavailable(unsigned width,unsigned height,unsigned format,unsigned rw,unsigned rh)
    {
        auto& s=State();std::lock_guard lock(s.mutex);
        if(s.refusal) return s.refusal;
        if(s.failed) return "GTX 10 DLSS-G initialization or evaluation failed. Restart to retry.";
        if(s.demoted) return "GTX 10 DLSS-G could not allocate retained frame surfaces; restart to retry.";
        if(format != 28 && format != 87) return "GTX 10 DLSS-G requires 8-bit SDR output.";
        if(!SupportedOutput(width,height,format)) return "GTX 10 DLSS-G requires 1920x1080 or 2560x1440 SDR output.";
        if (s.initialized &&
            (width != s.width || height != s.height || format != static_cast<unsigned>(s.colorFormat) ||
             (rw && rw != s.renderWidth) || (rh && rh != s.renderHeight)))
            return "GTX 10 DLSS-G requires its initial output and render resolution; restore them or restart.";
        return nullptr;
    }
    unsigned NativeGeneratedCount(unsigned requested, unsigned format, const char** reason)
    {
        auto& s = State();
        std::lock_guard lock(s.mutex);
        const char* unavailable = nullptr;
        if (format != DXGI_FORMAT_R8G8B8A8_UNORM)
            unavailable = "Pascal x3 and x4 require 8-bit RGBA SDR output.";
        if (reason) *reason = unavailable;
        return unavailable ? 1u : std::clamp(requested, 1u, 3u);
    }

    static D3D11_TEXTURE2D_DESC Desc11(ID3D12Resource* resource)
    {
        const auto d=resource->GetDesc();D3D11_TEXTURE2D_DESC r{};
        r.Width=static_cast<UINT>(d.Width);r.Height=d.Height;r.Format=d.Format;
        r.MipLevels=d.MipLevels;r.ArraySize=d.DepthOrArraySize;r.SampleDesc=d.SampleDesc;return r;
    }
    static ImageShape Shape(ID3D12Resource* resource)
    {
        const auto d=resource->GetDesc();
        return {d.Width,d.Height,static_cast<unsigned>(d.Format),d.MipLevels,d.DepthOrArraySize,d.SampleDesc.Count,
            d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D,(d.Flags&D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)==0};
    }
    HRESULT SubmitNative(ID3D11Device* device11,ID3D12Device* device12,ID3D12CommandQueue* queue,ID3D12CommandQueue* presentationQueue,
        ID3D12Resource* color,ID3D12Resource* depth,ID3D12Resource* motion,ID3D12Resource* ui,
        const sl::Constants& camera,std::uint64_t applicationFrame,bool eligible,unsigned generatedCount,std::uint64_t sceneEpoch)
    {
        auto& s=State();std::lock_guard lock(s.mutex);if(s.failed) return E_FAIL;
        if(s.demoted) return S_FALSE;
        try {
            if (!AdmitsCount(generatedCount,s.temporalModule != nullptr)) return E_INVALIDARG;
            s.requestedCount = generatedCount;
            if(s.active) {s.Fail("application frame overlapped an unconsumed pair");return E_FAIL;}
            if(!Harvest(s)) return E_FAIL;
            if(!eligible || !color || !depth || !motion || !ui) {if (s.config.verbose) logger::info("[DLSSG Pascal admission] application={} reason=ineligible eligible={} inputs={}",applicationFrame,eligible,bool(color&&depth&&motion&&ui));s.gap=true;return S_FALSE;}
            const auto c=Desc11(color),d=Desc11(depth),m=Desc11(motion);
            if(!CompatibleScene(Shape(color),Shape(depth),Shape(motion),Shape(ui))) {s.gap=true;return S_FALSE;}
            if(!SupportedOutput(c.Width,c.Height,c.Format)) {s.gap=true;return S_FALSE;}
            if(!InitializeFor(s,device11,device12,queue,c,d,m,m.Width,m.Height)) return s.failed?E_FAIL:S_FALSE;
            if(!s.presentQueue) {
                if(!presentationQueue || FAILED(device12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&s.compositionFence)))) {
                    s.Fail("native composition timeline creation failed");return E_FAIL;
                }
                s.presentQueue=presentationQueue;
            }
            if(s.presentQueue.Get()!=presentationQueue) {s.Fail("native presentation queue changed");return E_FAIL;}
            auto* slot=Acquire(s,device11);if(!slot) {if (s.config.verbose) logger::info("[DLSSG Pascal admission] application={} reason=slots failed={} demoted={}",applicationFrame,s.failed,s.demoted);return s.failed?E_FAIL:S_FALSE;}auto& t=*slot;
            t.native=true;t.appFrame=applicationFrame;t.reset=PrimeGroup(s.gap || camera.reset==sl::eTrue,s.previousCount,generatedCount);t.camera=camera;
            t.borrowed12={color,depth,motion,ui};
            ID3D12GraphicsCommandList* list{};
            if(FAILED(t.interop.Begin(Work::FrameGeneration,&list))) {s.Fail("begin native evaluation failed");return E_FAIL;}
            s.recording=&t;
            for(auto [source,target]:{std::pair{color,t.color.texture12.Get()},std::pair{depth,t.depth.texture12.Get()},
                std::pair{motion,t.motion.texture12.Get()},std::pair{ui,t.ui.Get()}}) {
                if(FAILED(Interop::RecordCopy(list,source,target))) {t.interop.Discard(Work::FrameGeneration);s.recording=nullptr;s.Fail("finished scene snapshot failed");return E_FAIL;}
            }
            if(!EvaluateSlot(s,t,list,t.camera)) return E_FAIL;
            if(t.reset) {if (s.config.verbose) logger::info("[DLSSG Pascal admission] application={} reason=history-prime cameraReset={}",applicationFrame,camera.reset==sl::eTrue);t.lease.Close();return S_FALSE;} // Prime history but never display reset interpolation.
            const auto ticket=t.schedule.Begin(t.frame+1,true,false,true,generatedCount,sceneEpoch);
            if(!ticket || !t.schedule.Submitted(*ticket,t.lease.whole)) {s.Fail("native schedule rejected whole output");return E_FAIL;}
            t.ticket=*ticket;s.active=&t;return S_OK;
        } catch(const std::exception& e) {DiscardException(s,e);return E_FAIL;}
    }
    void NativeSceneChanged() {State().sceneEpoch.fetch_add(1,std::memory_order_release);}
    std::uint64_t NativeSceneEpoch() {return State().sceneEpoch.load(std::memory_order_acquire);}
    static Slot* FindSlot(Owner& s,std::uint64_t detached)
    {
        if(!detached) return s.active;
        for(auto& candidate:s.slots) if(candidate.lease.held && candidate.frame+1==detached) return &candidate;
        return nullptr;
    }
    void CancelNativePair(std::uint64_t detached)
    {
        auto& s=State();std::lock_guard lock(s.mutex);s.gap=true;
        auto* slot=FindSlot(s,detached);
        if(!slot || s.failed) return;
        auto& t=*slot;
        if (s.config.verbose) logger::info("[DLSSG Pascal cancel] application={} token={} closed={} whole={} last={}",t.appFrame,detached,t.lease.closed,t.lease.whole,t.lease.last);
        if(t.issued) {s.Fail("cancellation with unacknowledged composition");return;}
        t.schedule.Invalidate();t.lease.Close();if(s.active==slot) s.active=nullptr;
    }
    bool NativePairPending() {auto& s=State();std::lock_guard lock(s.mutex);return s.active && !s.failed;}
    HRESULT CopyNativeOutput(ID3D12Resource* destination,unsigned nativeIndex,unsigned count,std::uint64_t detached)
    {
        auto& s=State();std::lock_guard lock(s.mutex);auto* slot=FindSlot(s,detached);
        if(s.failed || !slot || !destination) return E_UNEXPECTED;
        auto& t=*slot;
        // Bridge WHOLE Evaluate to presentation. Retire retained readers on
        // their own queue, without waiting behind subsequent producer/NR work.
        // Interop Work values are not either resource-owner timeline.
        if(FAILED(s.presentQueue->Wait(s.fence.Get(),t.lease.whole))) {s.Fail("whole output GPU wait failed");return E_FAIL;}
        t.issued=t.schedule.NextQueued(t.ticket,t.lease.whole,nativeIndex,count);
        if(!t.issued) {s.Fail("native output order/index rejected");return E_FAIL;}
        const auto image=t.issued->image;
        const auto reader=s.compositionTimeline.Reserve();
        ID3D12GraphicsCommandList* list{};
        if(!reader || FAILED(t.presentInterop.Begin(Work::SwapChain,&list)) ||
            FAILED(t.compose.Record(s.device,list,t.issued->ordinal,
                image==NativeSchedule::Image::Generated?t.Output(t.issued->ordinal+1):t.color.texture12.Get(),t.ui.Get(),destination)) ||
            FAILED(t.presentInterop.Submit(Work::SwapChain)) ||
            !s.compositionTimeline.Publish(reader,SUCCEEDED(s.presentQueue->Signal(s.compositionFence.Get(),reader))) ||
            !t.lease.ReaderSubmitted(reader)) {
            s.Fail("native composition submission failed; resources retained");return E_FAIL;
        }
        // Diagnostic-only native-buffer readback after composition and before
        // Present. Drain is intentional here; timing runs leave capture unset.
        try { CapturePair(s,t,destination,image==NativeSchedule::Image::Generated?"presented-generated":"presented-real"); }
        catch(const std::exception& e) {s.Fail(e.what());return E_FAIL;}
        return S_OK;
    }
    std::uint64_t DetachNativeOutput()
    {
        auto& s=State();std::lock_guard lock(s.mutex);
        if(s.failed || !s.active || s.active->issued) return 0;
        const auto token=s.active->frame+1;
        s.active=nullptr;
        return token;
    }
    HRESULT NativeReady(std::uint64_t detached,double* gpuTimeUs)
    {
        auto& s=State();std::lock_guard lock(s.mutex);auto* slot=FindSlot(s,detached);
        if(s.failed || !slot || !gpuTimeUs) return E_UNEXPECTED;
        const auto completed=s.fence->GetCompletedValue();
        if(completed==OwnerTimeline::Removed) {s.Fail("device removed before native group release");return DXGI_ERROR_DEVICE_REMOVED;}
        if(completed<slot->lease.whole) return S_FALSE;
        std::uint64_t* ticks{};D3D12_RANGE range{0,16};
        const auto mapped=slot->timestamps->Map(0,&range,reinterpret_cast<void**>(&ticks));
        if(FAILED(mapped)) return mapped;
        *gpuTimeUs=double(ticks[1])*1000000.0/double(s.frequency);
        D3D12_RANGE none{};slot->timestamps->Unmap(0,&none);
        return S_OK;
    }
    HRESULT NativePresented(HRESULT result, std::uint64_t detached)
    {
        auto& s=State();std::lock_guard lock(s.mutex);if(s.failed) return E_UNEXPECTED;
        auto* slot=FindSlot(s,detached);
        if(!slot) return E_UNEXPECTED;
        auto& t=*slot;
        if(!t.issued) {s.Fail("unissued native Present");return E_FAIL;}
        LARGE_INTEGER qpc{};QueryPerformanceCounter(&qpc);
        const bool real=t.issued->image==NativeSchedule::Image::Real;
        if (s.config.verbose) logger::info("[DLSSG Pascal present] application={} image={} nativeIndex={} qpc={} ownerFence={} result={:08X} readerFence={} latency=unmeasured",
            t.appFrame,real?"real":"generated",t.issued->nativeIndex,qpc.QuadPart,t.lease.last,static_cast<unsigned>(result),t.lease.reader);
        if(!t.schedule.Presented(*t.issued,t.lease.reader,result==S_OK)) {s.Fail("native Present acknowledgement rejected");return E_FAIL;}
        t.issued.reset();
        if(FAILED(result)) {s.Fail("native Present failed");return result;}
        if(real || result!=S_OK) {t.lease.Close();if(s.active==slot) s.active=nullptr;}
        if(result!=S_OK) s.gap=true;
        return result;
    }
    bool RetireNative()
    {
        auto& s=State();std::lock_guard lock(s.mutex);if(s.failed) return false;
        NativeSceneChanged();CancelNativePair();s.gap=true;
        if(s.failed) return false;
        // Resize/teardown only. A queue bridge ensures external composition and
        // every owner signal are covered before releasing borrowed resources.
        if(!s.initialized) return true;
        if(s.compositionTimeline.Last() && FAILED(s.queue->Wait(s.compositionFence.Get(),s.compositionTimeline.Last()))) {
            s.Fail("research composition lifecycle bridge failed");return false;
        }
        if(FAILED(s.interop.WaitForInputReaders(nullptr,0)) || FAILED(s.interop.Drain())) {s.Fail("research lifecycle retirement failed");return false;}
        try {return Harvest(s);} catch(const std::exception& e) {s.Fail(e.what());return false;}
    }
    bool Failed() {auto& s=State();std::lock_guard lock(s.mutex);return s.failed;}
}
