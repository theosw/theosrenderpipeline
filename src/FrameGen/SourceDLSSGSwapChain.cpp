#if defined(TRP_DLSSG_PASCAL)
#include "DlssgPascal.h"
#include "DlssgPascalSwitch.h"
#include "SourceFrameGeneration.h"
#endif
#include "SourceDLSSGSwapChain.h"

#include "SourceDLSSGBackend.h"

#include <chrono>

namespace TheosRenderPipeline::SourceDLSSG {

SwapChain::SwapChain(
	IDXGISwapChain* a_inner,
	Backend& a_backend, DXGI_FORMAT a_gameFormat) :
	inner_(a_inner), backend_(a_backend), gameFormat_(a_gameFormat)
{
	if (inner_) {
		inner_.As(&inner1_);
		inner_.As(&inner2_);
		inner_.As(&inner3_);
		inner_.As(&inner4_);
		supportsSwapChain4_ = inner4_ != nullptr;
	}
}

SwapChain::~SwapChain()
{
	// Successful facade teardown must retire the SDK and the captured native
	// owner too: Backend itself intentionally lives until process exit.
	const bool retired = backend_.Quiesce();
	if (retired) { backend_.replacementNative_.Reset(); }
	if (!retired || !backend_.Check(backend_.ReleasePresenter(*this), "shutdown presenter release")) {
		// A timed-out reader may still own these resources. Retain until exit.
		for (auto& pair : buffers_) { pair.texture11.Detach(); pair.texture12.Detach(); }
		for (auto& resource : nativeBuffers_) { resource.Detach(); }
#if defined(TRP_DLSSG_PASCAL)
        nativePascalStaging_.Detach();
#endif
		inner4_.Detach(); inner3_.Detach(); inner2_.Detach(); inner1_.Detach(); inner_.Detach();
	}
}

HRESULT STDMETHODCALLTYPE SwapChain::QueryInterface(REFIID a_iid, void** a_object)
{
	if (!a_object) {
		return E_POINTER;
	}
	*a_object = nullptr;

	const bool base = a_iid == __uuidof(IUnknown) ||
		a_iid == __uuidof(IDXGIObject) ||
		a_iid == __uuidof(IDXGIDeviceSubObject) ||
		a_iid == __uuidof(IDXGISwapChain);
	const bool supportedSwapChain = base ||
		a_iid == __uuidof(IDXGISwapChain1) || a_iid == __uuidof(IDXGISwapChain2) ||
		a_iid == __uuidof(IDXGISwapChain3) || (a_iid == __uuidof(IDXGISwapChain4) && supportsSwapChain4_);
	if (supportedSwapChain) {
		*a_object = static_cast<IDXGISwapChain4*>(this);
		AddRef();
		return S_OK;
	}
	return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE SwapChain::AddRef()
{
	return references_.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE SwapChain::Release()
{
	const auto remaining = references_.fetch_sub(1, std::memory_order_acq_rel) - 1;
	if (!remaining) {
		delete this;
	}
	return remaining;
}

HRESULT STDMETHODCALLTYPE SwapChain::SetPrivateData(REFGUID a_name, UINT a_size, const void* a_data)
{
	return inner_ ? inner_->SetPrivateData(a_name, a_size, a_data) : E_UNEXPECTED;
}

HRESULT STDMETHODCALLTYPE SwapChain::SetPrivateDataInterface(REFGUID a_name, const IUnknown* a_unknown)
{
	return inner_ ? inner_->SetPrivateDataInterface(a_name, a_unknown) : E_UNEXPECTED;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetPrivateData(REFGUID a_name, UINT* a_size, void* a_data)
{
	return inner_ ? inner_->GetPrivateData(a_name, a_size, a_data) : E_UNEXPECTED;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetParent(REFIID a_iid, void** a_parent)
{
	return inner_ ? inner_->GetParent(a_iid, a_parent) : E_UNEXPECTED;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetDevice(REFIID a_iid, void** a_device)
{
	return backend_.Device11()->QueryInterface(a_iid, a_device);
}

// Times each host Present in three phases so a hitch names its stage.
template <class InnerPresent>
HRESULT SwapChain::PresentThrough(InnerPresent&& a_present, [[maybe_unused]] UINT sync, [[maybe_unused]] UINT flags,
                                  [[maybe_unused]] bool present1)
{
	using Clock = std::chrono::steady_clock;
	const auto ms = [](Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
	const auto start = Clock::now();
	if (backend_.PresenterRecoveryPending()) {
		if (!backend_.ApplyProviderSwitch(*this)) { return E_FAIL; }
		// Let the game produce another frame without exposing a missing inner
		// chain as INVALID_CALL. Each call advances at most one creation attempt.
		if (backend_.PresenterRecoveryPending()) { return S_OK; }
	}
#if defined(TRP_DLSSG_PASCAL)
    if (backend_.NativePascalPresenter()) {
        const auto count = DlssgPascal::NativeGeneratedCount(backend_.GenerationConfiguration().generatedFrames,gameFormat_);
        if (count != backend_.nativePascalCount_) {
            const auto retired = RetireNativeOutputs();
            if (FAILED(retired)) return retired;
            backend_.nativePascalCount_ = count;
        }
        const auto epoch=DlssgPascal::NativeSceneEpoch();
        backend_.nativePascalEpoch_ = epoch;
        const auto stale=[&] {return epoch!=DlssgPascal::NativeSceneEpoch() || backend_.TransitionBlocked();};
        // The worker touches only retained scene/UI snapshots. Submit the next
        // evaluation before collecting it, so pacing cannot idle the producer.
        const auto prepared=BeginPresent();
        const auto submitted=Clock::now();
        auto token=DlssgPascal::NativePairPending()?DlssgPascal::DetachNativeOutput():0;
        const auto prior=FAILED(prepared)||stale() ? backend_.nativePascalPresent_.Collect(true) : backend_.nativePascalPresent_.MakeRoom();
        if(!backend_.Check(prior,"Pascal asynchronous pair")) return prior;
        if(FAILED(prepared)) return prepared;
        if(prior!=S_OK || stale()) { if(token) DlssgPascal::CancelNativePair(token);token=0; }
        HRESULT result=S_OK;
        const auto application=backend_.FrameIndex();
        if(token) {
            const auto options=SelectVSync(sync,flags);
            const auto serialBase=backend_.nativePascalPresentSerial_+1;
            const unsigned outputs = count + 1;
            backend_.nativePascalPresentSerial_ += outputs;
            auto native=inner_;auto native1=inner1_;auto native3=inner3_;
            auto destinations=nativeBuffers_;
            auto queue=backend_.nativePascalPresentQueue_;auto fence=backend_.nativePascalPresentFence_;
            struct Feedback {UINT count{};LONGLONG observed{},sync{};HRESULT result{S_FALSE};bool used{};};
            struct Receipt {double gpuTimeUs{},releaseUs{};std::array<double,4> released{};std::uint64_t lastPresented{};std::array<Feedback,4> feedback{};};
            auto receipt=std::make_shared<Receipt>();
            DlssgPascal::PacedPresent::Job job;
            job.ready=[token,receipt] {return DlssgPascal::NativeReady(token,&receipt->gpuTimeUs);};
            job.valid=[epoch] {return epoch==DlssgPascal::NativeSceneEpoch();};
            job.sourceTime=[receipt] {return receipt->gpuTimeUs;};
            job.outputs = outputs;
            if (outputs > 2) job.releaseTime = [receipt] { return receipt->releaseUs; };
            const auto hz = SourceFrameGeneration::GetSingleton()->refreshRate;
            if (outputs > 2 && options.sync && hz > 0) job.refreshSlotUs = options.sync * 1000000.0 / hz;
            job.minimumOutputUs=backend_.frameOutputIntervalUs_;
            job.pairOutput=[native,native1,native3,destinations,queue,fence,serialBase,options,present1,token,epoch,application,receipt,outputs](unsigned output) {
                const auto index=native3->GetCurrentBackBufferIndex();
                if(index>=destinations.size()) return E_FAIL;
                const auto copied=DlssgPascal::CopyNativeOutput(destinations[index].Get(),index,static_cast<unsigned>(destinations.size()),token);
                if(FAILED(copied)) return copied;
                if(epoch!=DlssgPascal::NativeSceneEpoch()) return DlssgPascal::NativePresented(S_FALSE,token);
                receipt->released[output] = receipt->releaseUs = DlssgPascal::PacedPresent::NowUs();
                LARGE_INTEGER begin{},end{};QueryPerformanceCounter(&begin);
                const DXGI_PRESENT_PARAMETERS fullFrame{};
                auto presented=present1 ? (native1?native1->Present1(options.sync,options.flags,&fullFrame):E_NOINTERFACE) :
                    native->Present(options.sync,options.flags);
                QueryPerformanceCounter(&end);
                if(SUCCEEDED(presented)) {
                    const auto serial=serialBase+output;
                    const auto signalled=queue->Signal(fence.Get(),serial);
                    if(FAILED(signalled)) presented=signalled;else receipt->lastPresented=serial;
                }
                if (DlssgPascal::TraceEnabled()) logger::info("[DLSSG Pascal release] application={} pair=true nativeIndex={} beginQpc={} endQpc={} result={:08X} fraction={}/{}",
                    application,index,begin.QuadPart,end.QuadPart,static_cast<unsigned>(presented),output+1,outputs);
                auto& feedback=receipt->feedback[output];feedback.used=true;feedback.result=presented;feedback.observed=end.QuadPart;
                if(SUCCEEDED(presented)) {
                    native->GetLastPresentCount(&feedback.count);
                    DXGI_FRAME_STATISTICS stats{};
                    if(SUCCEEDED(native->GetFrameStatistics(&stats)) && stats.PresentCount==feedback.count) feedback.sync=stats.SyncQPCTime.QuadPart;
                }
                return DlssgPascal::NativePresented(presented,token);
            };
            job.complete=[this,application,token,options,receipt,outputs](const DlssgPascal::PacedPresent::Result& finished) {
                if (finished.hr == DXGI_STATUS_OCCLUDED) backend_.ObserveFocusPresent(finished.hr);
                if(receipt->lastPresented) backend_.nativePascalLastPresent_=receipt->lastPresented;
                for(const auto& feedback:receipt->feedback) if(feedback.used) {
                    backend_.ObserveVSync(options,feedback.result);
                    if(SUCCEEDED(feedback.result)) backend_.RecordPresentationFeedback(feedback.count,feedback.observed,feedback.sync);
                }
                if (DlssgPascal::TraceEnabled() && outputs > 2) {
                    for (unsigned i=0; i<outputs && receipt->released[i]; ++i) {
                        logger::info("[DLSSG Pascal fraction] application={} fraction={}/{} queueDepth={} targetUs={:.1f} releaseUs={:.1f}",
                            application,i+1,outputs,finished.queueDepth,finished.deadlines[i],receipt->released[i]);
                    }
                }
                if(finished.hr!=S_OK) DlssgPascal::CancelNativePair(token);
                backend_.Check(finished.hr,"Pascal paced pair completion");
                if (DlssgPascal::TraceEnabled()) logger::info("[DLSSG Pascal pacing] application={} predictedMs={:.3f} holdMs={:.3f} generatedHoldMs={:.3f} result={:08X} latency=unmeasured",
                    application,finished.targetUs/1000,finished.holdUs/1000,finished.generatedHoldUs/1000,static_cast<unsigned>(finished.hr));
            };
            result=backend_.nativePascalPresent_.Submit(std::move(job));
            if(FAILED(result)) {DlssgPascal::CancelNativePair(token);backend_.Check(result,"Pascal pair worker submission");}
        } else {
            backend_.nativePascalGenerated_=false;
            const auto retired=backend_.nativePascalPresent_.Collect(true);
            if(!backend_.Check(retired,"Pascal passthrough output retirement")) return retired;
            const auto index=inner3_->GetCurrentBackBufferIndex();
            if(index>=nativeBuffers_.size()) return E_FAIL;
            const auto serial=++backend_.nativePascalCopySerial_;
            if(!backend_.Check(backend_.queue_->Signal(backend_.nativePascalCopyFence_.Get(),serial),"Pascal staging publication") ||
                !backend_.Check(backend_.nativePascalPresentQueue_->Wait(backend_.nativePascalCopyFence_.Get(),serial),"Pascal staging wait")) return E_FAIL;
            auto& interop=backend_.nativePascalOutputInterop_;
            ID3D12GraphicsCommandList* list{};
            auto copied=interop.Begin(Work::SwapChain,&list);
            if(SUCCEEDED(copied)) copied=Interop::RecordCopy(list,nativePascalStaging_.Get(),nativeBuffers_[index].Get());
            if(SUCCEEDED(copied)) copied=interop.Submit(Work::SwapChain);
            if(!backend_.Check(copied,"Pascal staged passthrough")) return copied;
            backend_.PaceNativePascalOutput();
            LARGE_INTEGER begin{},end{};QueryPerformanceCounter(&begin);
            result=a_present();QueryPerformanceCounter(&end);
            if(SUCCEEDED(result)) {
                const auto presentSerial=++backend_.nativePascalPresentSerial_;
                const auto signalled=backend_.nativePascalPresentQueue_->Signal(backend_.nativePascalPresentFence_.Get(),presentSerial);
                if(FAILED(signalled)) result=signalled;
                else {
                    backend_.nativePascalLastPresent_=presentSerial;
                    const auto reused=backend_.queue_->Wait(backend_.nativePascalPresentFence_.Get(),presentSerial);
                    if(FAILED(reused)) result=reused;
                }
            }
            if (DlssgPascal::TraceEnabled()) logger::info("[DLSSG Pascal release] application={} pair=false nativeIndex={} beginQpc={} endQpc={} result={:08X}",
                application,index,begin.QuadPart,end.QuadPart,static_cast<unsigned>(result));
            ObservePresentationFeedback(result);
        }
        const auto returned=Clock::now();
        if(result==S_OK) gameIndex_=(gameIndex_+1)%static_cast<UINT>(buffers_.size());
        result=FinishPresent(result);
        backend_.ObservePresentTiming(ms(start,submitted),ms(submitted,returned),ms(returned,Clock::now()),
            std::chrono::duration<double,std::micro>(start.time_since_epoch()).count(),
            std::chrono::duration<double,std::micro>(submitted.time_since_epoch()).count());
        return result;
    }
#endif
	const auto prepared = BeginPresent();
	if (FAILED(prepared)) { return prepared; }
	const auto submitted = Clock::now();
	const auto presented = a_present();
	// The presenting thread owns the chain; it records its own feedback.
	if (!backend_.ANRAsync())
		ObservePresentationFeedback(presented);
	const auto returned = Clock::now();
	const auto result = FinishPresent(presented);
	backend_.ObservePresentTiming(ms(start, submitted), ms(submitted, returned), ms(returned, Clock::now()),
		std::chrono::duration<double, std::micro>(start.time_since_epoch()).count(),
		std::chrono::duration<double, std::micro>(submitted.time_since_epoch()).count());
	return result;
}

HRESULT STDMETHODCALLTYPE SwapChain::Present(UINT a_syncInterval, UINT a_flags)
{
	if (a_flags & DXGI_PRESENT_TEST) {
		if (backend_.ANRAsync()) { return backend_.TestANRAsyncPresent(); }
		return inner_ ? inner_->Present(a_syncInterval, a_flags) : backend_.PresenterRecoveryPending() ? S_OK : E_UNEXPECTED;
	}
	return PresentThrough([&] {
		const auto options = SelectVSync(a_syncInterval, a_flags);
		if (backend_.ANRAsync()) {
			const auto handed = backend_.PresentANRAsync(options.sync, options.flags);
			backend_.ObserveVSync(options, handed);
			if (SUCCEEDED(handed)) { ++asyncIndex_; }
			return handed;
		}
		const auto result = inner_->Present(options.sync, options.flags);
		backend_.ObserveVSync(options, result);
		return result;
	}, a_syncInterval, a_flags);
}

VSyncSubmission SwapChain::SelectVSync(UINT sync, UINT flags)
{
	const auto configuration = backend_.PresentationConfiguration();
	bool windowed = false;
	if (WantsImmediate(configuration) && configuration.allowTearing) {
		BOOL fullscreen = TRUE;
		const HRESULT queried = backend_.ANRAsync() ?
			backend_.GetANRFullscreenState(&fullscreen, nullptr) :
			inner_->GetFullscreenState(&fullscreen, nullptr);
		windowed = SUCCEEDED(queried) && !fullscreen;
	}
	return ResolveVSync(configuration, sync, flags, windowed);
}

HRESULT STDMETHODCALLTYPE SwapChain::GetBuffer(UINT a_buffer, REFIID a_iid, void** a_surface)
{
	if (!a_surface) { return E_POINTER; }
	*a_surface = nullptr;
	if (a_buffer >= buffers_.size() || !buffers_[a_buffer].texture11) { return DXGI_ERROR_INVALID_CALL; }
	return buffers_[a_buffer].texture11->QueryInterface(a_iid, a_surface);
}

HRESULT STDMETHODCALLTYPE SwapChain::SetFullscreenState(BOOL a_fullscreen, IDXGIOutput* a_target)
{
    if (const auto retired = RetireNativeOutputs(); FAILED(retired)) return retired;
	return inner_ ? inner_->SetFullscreenState(a_fullscreen, a_target) : E_UNEXPECTED;
}

HRESULT SwapChain::RetireNativeOutputs()
{
#if defined(TRP_DLSSG_PASCAL)
    if (backend_.NativePascalPresenter()) {
        // DXGI state must not change underneath a worker's captured Present
        // policy or its retained SDR images. Cancel, collect, then retire GPU
        // readers before changing the output. Failure retains the owner.
        DlssgPascal::NativeSceneChanged();
        const auto result = DlssgPascal::RetireForSwitch(
            [&] { return backend_.nativePascalPresent_.Collect(true); },
            [&] { return backend_.nativePascalLastPresent_ ?
                backend_.queue_->Wait(backend_.nativePascalPresentFence_.Get(), backend_.nativePascalLastPresent_) : S_OK; },
            [] { return DlssgPascal::RetireNative() ? S_OK : E_FAIL; });
        if (!backend_.Check(result, "Pascal output transition")) return result;
    }
#endif
    return S_OK;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetFullscreenState(BOOL* a_fullscreen, IDXGIOutput** a_target)
{
	if (backend_.ANRAsync()) { return backend_.GetANRFullscreenState(a_fullscreen, a_target); }
	return inner_ ? inner_->GetFullscreenState(a_fullscreen, a_target) : E_UNEXPECTED;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetDesc(DXGI_SWAP_CHAIN_DESC* a_desc)
{
	if (!a_desc) { return E_POINTER; }
	const auto result = inner_ ? inner_->GetDesc(a_desc) : backend_.PresenterRecoveryPending() ?
		(*a_desc = backend_.presenterDesc_, S_OK) : E_UNEXPECTED;
	if (SUCCEEDED(result)) {
		a_desc->BufferDesc.Format = gameFormat_;
		a_desc->BufferCount = static_cast<UINT>(buffers_.size());
	}
	return result;
}

UINT SwapChain::ResizeFlags(UINT requested) const
{
    if (!backend_.NativePascalPresenter()) return (requested & ~0x6000u) | DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    constexpr UINT preserved = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING | DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    return (requested & ~(0x6000u | preserved)) | (backend_.presenterDesc_.Flags & preserved);
}

HRESULT STDMETHODCALLTYPE SwapChain::ResizeBuffers(
	UINT /*a_bufferCount*/,
	UINT a_width,
	UINT a_height,
	DXGI_FORMAT a_format,
	UINT a_flags)
{
	if (!inner_) { return DXGI_ERROR_WAS_STILL_DRAWING; }
	if (!backend_.Quiesce()) { return E_FAIL; }
	buffers_ = {}; nativeBuffers_ = {};
	const auto gameFormat = a_format == DXGI_FORMAT_UNKNOWN ? gameFormat_ : a_format;
	const auto result = inner_->ResizeBuffers(backend_.NativeBufferCount(), a_width, a_height,
		backend_.NativeFormat(gameFormat),
		ResizeFlags(a_flags));
	// Old wrapper buffers are already gone. A failed native resize or partial
	// rebuild cannot leave the backend advertised as ready for rendering.
	if (!backend_.Check(result, "native ResizeBuffers")) { return result; }
	backend_.ApplyNativeColorSpace();
	gameFormat_ = gameFormat;
	asyncIndex_ = 0;
	const auto rebuilt = RebuildBuffers();
	if (!backend_.Check(rebuilt, "rebuild after ResizeBuffers")) { return rebuilt; }
	return backend_.ResumeAfterResize() ? S_OK : E_FAIL;
}

HRESULT STDMETHODCALLTYPE SwapChain::ResizeTarget(const DXGI_MODE_DESC* a_desc)
{
	if (!a_desc) { return E_INVALIDARG; }
    if (const auto retired = RetireNativeOutputs(); FAILED(retired)) return retired;
	auto desc = *a_desc; desc.Format = backend_.NativeFormat(desc.Format);
	return inner_ ? inner_->ResizeTarget(&desc) : E_UNEXPECTED;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetContainingOutput(IDXGIOutput** a_output)
{
	return inner_ ? inner_->GetContainingOutput(a_output) : E_UNEXPECTED;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetFrameStatistics(DXGI_FRAME_STATISTICS* a_stats)
{
	return inner_ ? inner_->GetFrameStatistics(a_stats) : E_UNEXPECTED;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetLastPresentCount(UINT* a_count)
{
	return inner_ ? inner_->GetLastPresentCount(a_count) : E_UNEXPECTED;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetDesc1(DXGI_SWAP_CHAIN_DESC1* a_desc)
{
	const auto result = inner1_ ? inner1_->GetDesc1(a_desc) : E_NOINTERFACE;
	if (SUCCEEDED(result)) {
		a_desc->Format = gameFormat_;
		a_desc->BufferCount = static_cast<UINT>(buffers_.size());
	}
	return result;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* a_desc)
{
	return inner1_ ? inner1_->GetFullscreenDesc(a_desc) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetHwnd(HWND* a_window)
{
	return inner1_ ? inner1_->GetHwnd(a_window) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetCoreWindow(REFIID a_iid, void** a_window)
{
	return inner1_ ? inner1_->GetCoreWindow(a_iid, a_window) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SwapChain::Present1(
	UINT a_syncInterval,
	UINT a_flags,
	const DXGI_PRESENT_PARAMETERS* a_parameters)
{
	if (a_flags & DXGI_PRESENT_TEST) {
		if (backend_.ANRAsync()) { return backend_.TestANRAsyncPresent(); }
		return inner1_ ? inner1_->Present1(a_syncInterval, a_flags, a_parameters) : backend_.PresenterRecoveryPending() ? S_OK : E_NOINTERFACE;
	}
	return PresentThrough([&] {
		if (!inner1_) { return E_NOINTERFACE; }
		const auto options = SelectVSync(a_syncInterval, a_flags);
		if (backend_.ANRAsync()) {
			const auto handed = backend_.PresentANRAsync(options.sync, options.flags);
			backend_.ObserveVSync(options, handed);
			if (SUCCEEDED(handed)) { ++asyncIndex_; }
			return handed;
		}
		const DXGI_PRESENT_PARAMETERS fullFrame{};
		const auto result = inner1_->Present1(options.sync, options.flags, backend_.NativePascalPresenter() ? &fullFrame : a_parameters);
		backend_.ObserveVSync(options, result);
		return result;
	}, a_syncInterval, a_flags, true);
}

BOOL STDMETHODCALLTYPE SwapChain::IsTemporaryMonoSupported()
{
	return inner1_ ? inner1_->IsTemporaryMonoSupported() : FALSE;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetRestrictToOutput(IDXGIOutput** a_output)
{
	return inner1_ ? inner1_->GetRestrictToOutput(a_output) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SwapChain::SetBackgroundColor(const DXGI_RGBA* a_color)
{
	return inner1_ ? inner1_->SetBackgroundColor(a_color) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetBackgroundColor(DXGI_RGBA* a_color)
{
	return inner1_ ? inner1_->GetBackgroundColor(a_color) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SwapChain::SetRotation(DXGI_MODE_ROTATION a_rotation)
{
	return inner1_ ? inner1_->SetRotation(a_rotation) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetRotation(DXGI_MODE_ROTATION* a_rotation)
{
	return inner1_ ? inner1_->GetRotation(a_rotation) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SwapChain::SetSourceSize(UINT a_width, UINT a_height)
{
	return inner2_ ? inner2_->SetSourceSize(a_width, a_height) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetSourceSize(UINT* a_width, UINT* a_height)
{
	return inner2_ ? inner2_->GetSourceSize(a_width, a_height) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SwapChain::SetMaximumFrameLatency(UINT a_latency)
{
	return inner2_ ? inner2_->SetMaximumFrameLatency(a_latency) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetMaximumFrameLatency(UINT* a_latency)
{
	return inner2_ ? inner2_->GetMaximumFrameLatency(a_latency) : E_NOINTERFACE;
}

HANDLE STDMETHODCALLTYPE SwapChain::GetFrameLatencyWaitableObject()
{
	return inner2_ ? inner2_->GetFrameLatencyWaitableObject() : nullptr;
}

HRESULT STDMETHODCALLTYPE SwapChain::SetMatrixTransform(const DXGI_MATRIX_3X2_F* a_matrix)
{
	return inner2_ ? inner2_->SetMatrixTransform(a_matrix) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SwapChain::GetMatrixTransform(DXGI_MATRIX_3X2_F* a_matrix)
{
	return inner2_ ? inner2_->GetMatrixTransform(a_matrix) : E_NOINTERFACE;
}

UINT STDMETHODCALLTYPE SwapChain::GetCurrentBackBufferIndex()
{
	if (backend_.ANRAsync()) { return asyncIndex_ % static_cast<UINT>(buffers_.size()); }
	return backend_.NativePascalPresenter() ? gameIndex_ : inner3_ ? inner3_->GetCurrentBackBufferIndex() : 0;
}

HRESULT STDMETHODCALLTYPE SwapChain::CheckColorSpaceSupport(
	DXGI_COLOR_SPACE_TYPE a_colorSpace,
	UINT* a_support)
{
	return inner3_ ? inner3_->CheckColorSpaceSupport(PresentationColorSpace(gameFormat_, a_colorSpace), a_support) : E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE SwapChain::SetColorSpace1(DXGI_COLOR_SPACE_TYPE a_colorSpace)
{
	// Renderer-owned HDR signals the native colour space from the display
	// state. The producer's buffer remains SDR whatever it requests.
	if (backend_.HDRNative()) { return S_OK; }
	const auto colorSpace = PresentationColorSpace(gameFormat_, a_colorSpace);
    if (colorSpace != colorSpace_.load(std::memory_order_relaxed)) {
        if (const auto retired = RetireNativeOutputs(); FAILED(retired)) return retired;
    }
	const HRESULT result = backend_.ANRAsync() ?
		backend_.SetANRColorSpace1(inner3_.Get(), colorSpace) :
		(inner3_ ? inner3_->SetColorSpace1(colorSpace) : E_NOINTERFACE);
	if (SUCCEEDED(result)) {
        colorSpace_.store(colorSpace, std::memory_order_relaxed);
        if (backend_.PascalSwitchSupport())
            backend_.pascalSDRColorSpace_ = colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }
	return result;
}

HRESULT STDMETHODCALLTYPE SwapChain::ResizeBuffers1(
	UINT /*a_bufferCount*/,
	UINT a_width,
	UINT a_height,
	DXGI_FORMAT a_format,
	UINT a_flags,
	const UINT* /*a_creationNodeMask*/,
	IUnknown* const* /*a_presentQueue*/)
{
	if (!inner3_) { return E_NOINTERFACE; }
	if (!backend_.Quiesce()) { return E_FAIL; }
	buffers_ = {}; nativeBuffers_ = {};
	const auto gameFormat = a_format == DXGI_FORMAT_UNKNOWN ? gameFormat_ : a_format;
	// This D3D11 facade owns one D3D12 device/queue, not AFR queue rotation.
	// Preserve that queue through ResizeBuffers. The pinned Streamline
	// ResizeBuffers1 path copies only the two application queue entries before
	// DLSS-G expands the native count to six, causing DXGI to overread that copy.
	// Supplying a larger caller array cannot repair its internal two-entry copy.
	const auto result = inner_->ResizeBuffers(backend_.NativeBufferCount(), a_width, a_height,
		backend_.NativeFormat(gameFormat),
		ResizeFlags(a_flags));
	if (!backend_.Check(result, "native ResizeBuffers1")) { return result; }
	backend_.ApplyNativeColorSpace();
	gameFormat_ = gameFormat;
	asyncIndex_ = 0;
	const auto rebuilt = RebuildBuffers();
	if (!backend_.Check(rebuilt, "rebuild after ResizeBuffers1")) { return rebuilt; }
	return backend_.ResumeAfterResize() ? S_OK : E_FAIL;
}

HRESULT STDMETHODCALLTYPE SwapChain::SetHDRMetaData(
	DXGI_HDR_METADATA_TYPE a_type,
	UINT a_size,
	void* a_metadata)
{
	return inner4_ ? inner4_->SetHDRMetaData(a_type, a_size, a_metadata) : E_NOINTERFACE;
}


HRESULT SwapChain::RebuildBuffers(bool a_gameFacing)
{
	if (!inner3_) { return E_NOINTERFACE; }
    gameIndex_=0;
	DXGI_SWAP_CHAIN_DESC desc{};
	auto result = inner_->GetDesc(&desc);
	if (FAILED(result)) { return result; }
	if (desc.BufferCount != backend_.NativeBufferCount()) { return DXGI_ERROR_INVALID_CALL; }
	backend_.presenterDesc_ = desc;
	for (UINT i = 0; i < buffers_.size(); ++i) {
		result = inner_->GetBuffer(i, IID_PPV_ARGS(nativeBuffers_[i].ReleaseAndGetAddressOf()));
		if (FAILED(result)) { return result; }
		if (!a_gameFacing) { continue; }
		D3D11_TEXTURE2D_DESC shared{};
		shared.Width = desc.BufferDesc.Width; shared.Height = desc.BufferDesc.Height;
		shared.MipLevels = 1; shared.ArraySize = 1; shared.Format = gameFormat_;
		shared.SampleDesc.Count = 1; shared.Usage = D3D11_USAGE_DEFAULT;
		shared.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		result = backend_.Transport().CreateSharedTexture(shared, buffers_[i]);
		if (FAILED(result)) { return result; }
	}
	return S_OK;
}

// One post-Present boundary: retire the frame, then either replace the
// presenter or start live HDR output. A provider switch replaces the presenter
// this frame, so a pending HDR start waits for the next Present.
HRESULT SwapChain::FinishPresent(HRESULT a_presented)
{
	const auto completed = backend_.AfterPresent(a_presented);
	if (FAILED(completed)) { return completed; }
	const bool switching = backend_.ProviderSwitchPending();
	if (!backend_.ApplyProviderSwitch(*this)) { return E_FAIL; }
	return switching ? completed : StartHDROutput(completed);
}

// Starts renderer-owned HDR between frames without a restart. Only the native
// buffers change format; game-facing buffers keep their format and identity, so
// the game takes no part. A refused reallocation restores the previous format.
HRESULT SwapChain::StartHDROutput(HRESULT a_presented)
{
	if (FAILED(a_presented) || !backend_.UpdateHDRRequest(gameFormat_)) { return a_presented; }
	DXGI_SWAP_CHAIN_DESC desc{};
	const auto described = inner_->GetDesc(&desc);
	if (!backend_.Check(described, "native description for HDR output")) { return described; }
	const bool generation = backend_.Enabled();
	if (!backend_.Quiesce()) { return E_FAIL; }
	nativeBuffers_ = {};
	const auto resize = [&] {
		return inner_->ResizeBuffers(backend_.NativeBufferCount(), desc.BufferDesc.Width, desc.BufferDesc.Height,
			backend_.NativeFormat(gameFormat_),
			ResizeFlags(desc.Flags));
	};
	backend_.SetHDRNative(true);
	const auto reallocated = resize();
	if (FAILED(reallocated)) {
		backend_.SetHDRNative(false);
		const auto restored = resize();
		if (!backend_.Check(restored, "restore native format after HDR reallocation")) { return restored; }
	}
	const auto rebuilt = RebuildBuffers(false);
	if (!backend_.Check(rebuilt, "rebuild after HDR reallocation")) { return rebuilt; }
	if (!backend_.ResumeAfterResize()) { return E_FAIL; }
	backend_.FinishHDRStart(reallocated, generation);
	return a_presented;
}

HRESULT SwapChain::BeginPresent()
{
    const auto index = GetCurrentBackBufferIndex(); // Snapshot the game source once.
#if defined(TRP_DLSSG_PASCAL)
    if (backend_.NativePascalPresenter()) {
        if(index>=buffers_.size() || !buffers_[index].texture12 || !nativeBuffers_[0]) return DXGI_ERROR_INVALID_CALL;
        const auto desc=nativeBuffers_[0]->GetDesc();
        if(nativePascalStaging_) {
            const auto old=nativePascalStaging_->GetDesc();
            if(old.Width!=desc.Width || old.Height!=desc.Height || old.Format!=desc.Format) nativePascalStaging_.Reset();
        }
        if(!nativePascalStaging_) {
            D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
            const auto created=backend_.device12_->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,
                D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(nativePascalStaging_.GetAddressOf()));
            if(!backend_.Check(created,"Pascal offscreen staging")) return created;
        }
        return backend_.BeforePresent(buffers_[index].texture12.Get(),nativePascalStaging_.Get(),colorSpace_.load(std::memory_order_relaxed));
    }
#endif
	if (index >= buffers_.size() || index >= nativeBuffers_.size() || !buffers_[index].texture12 || !nativeBuffers_[index]) {
		return DXGI_ERROR_INVALID_CALL;
	}
	auto* destination = nativeBuffers_[index].Get();
	if (backend_.ANRAsync()) {
		destination = backend_.ANRAsyncTarget(nativeBuffers_[index]->GetDesc());
		if (!destination) { return backend_.Check(E_FAIL, "ANR presenting slot"), E_FAIL; }
	}
	return backend_.BeforePresent(buffers_[index].texture12.Get(), destination,
		colorSpace_.load(std::memory_order_relaxed));
}

void SwapChain::ReleaseInnerAfterRetirement()
{
	nativeBuffers_ = {};
	inner4_.Reset(); inner3_.Reset(); inner2_.Reset(); inner1_.Reset(); inner_.Reset();
}
HRESULT SwapChain::AttachInner(IDXGISwapChain* inner)
{
	if (!inner || inner_) { return E_INVALIDARG; }
	inner_ = inner;
	inner_.As(&inner1_); inner_.As(&inner2_); inner_.As(&inner3_); inner_.As(&inner4_);
	if (!inner3_) { return E_NOINTERFACE; }
	DXGI_SWAP_CHAIN_DESC desc{};
	auto result = inner_->GetDesc(&desc);
	if (FAILED(result)) { return result; }
	if (desc.BufferCount != backend_.NativeBufferCount()) { return DXGI_ERROR_INVALID_CALL; }
	for (UINT i = 0; i < nativeBuffers_.size(); ++i) {
		if (!buffers_[i].texture11 || buffers_[i].desc.Width != desc.BufferDesc.Width ||
			buffers_[i].desc.Height != desc.BufferDesc.Height) { return DXGI_ERROR_INVALID_CALL; }
		result = inner_->GetBuffer(i, IID_PPV_ARGS(&nativeBuffers_[i]));
		if (FAILED(result)) { return result; }
	}
	asyncIndex_ = 0;
	return inner3_->SetColorSpace1(colorSpace_.load(std::memory_order_relaxed));
}

void SwapChain::ObservePresentationFeedback(HRESULT a_presentResult)
{
	if (FAILED(a_presentResult)) { return; }
	LARGE_INTEGER observed{};
	UINT count{};
	if (!QueryPerformanceCounter(&observed) || FAILED(inner_->GetLastPresentCount(&count))) {
		backend_.RecordPresentationFeedback(0, 0, 0);
		return;
	}

	std::int64_t syncQpc{};
	DXGI_FRAME_STATISTICS statistics{};
	if (SUCCEEDED(inner_->GetFrameStatistics(&statistics)) && statistics.PresentCount == count) {
		syncQpc = statistics.SyncQPCTime.QuadPart;
	}
	backend_.RecordPresentationFeedback(count, observed.QuadPart, syncQpc);
}
}
