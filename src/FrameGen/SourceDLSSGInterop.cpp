#include "NeuralLaunchSubmission.h"
#include "SourceDLSSGInterop.h"

#include <dxgi1_4.h>
#include <chrono>
#include <limits>
#include <utility>

namespace TheosRenderPipeline::SourceDLSSG
{
	namespace
	{
		D3D12Stage ListStage(Work a_work)
		{
			switch (a_work) {
			case Work::Upscaling: return D3D12Stage::kEarlyNeuralList;
			case Work::FrameGeneration: return D3D12Stage::kFrameGenTagList;
			default: return D3D12Stage::kOutputList;
			}
		}
	}

	Interop::~Interop()
	{
		if (FAILED(Drain())) {
			// A timeout is not retirement. Keep GPU-owned objects alive until the
			// process ends rather than freeing an allocator that is still in use.
			AbandonInFlightObjects();
			timer_.Abandon();
		}
		for (auto& work : work_) {
			if (work.event) {
				::CloseHandle(work.event);
			}
		}
	}

	HRESULT Interop::Check(HRESULT a_result)
	{
		if (FAILED(a_result) && SUCCEEDED(fault_)) {
			fault_ = a_result;
			failure_ = observation_;
			failure_.waitPolicy = waitPolicy_;
			failure_.result = a_result;
			failure_.valid = true;
		}
		return a_result;
	}

	Interop::WorkContext* Interop::Get(Work a_work)
	{
		const auto index = static_cast<std::size_t>(a_work);
		return index < work_.size() ? &work_[index] : nullptr;
	}

	void Interop::Observe(const char* a_stage, Work a_work)
	{
		observation_ = {};
		observation_.stage = a_stage;
		observation_.work = a_work;
		if (auto* context = Get(a_work)) {
			observation_.slot = context->slot;
			observation_.fenceValue = context->value;
			observation_.submitted = context->submitted[context->slot];
		}
	}

	HRESULT Interop::Initialize(ID3D11Device* a_device11, ID3D12Device* a_device12,
		ID3D12CommandQueue* a_queue)
	{
		Observe("Initialize");
		if (device11_ || !a_device11 || !a_device12 || !a_queue) {
			return E_INVALIDARG;
		}
		Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
		Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
		DXGI_ADAPTER_DESC adapterDesc{};
		HRESULT hr = a_device11->QueryInterface(IID_PPV_ARGS(&dxgiDevice));
		if (FAILED(hr)) { return Check(hr); }
		if (FAILED(hr = dxgiDevice->GetAdapter(&adapter))) { return Check(hr); }
		if (FAILED(hr = adapter->GetDesc(&adapterDesc))) { return Check(hr); }
		const auto luid = a_device12->GetAdapterLuid();
		if (luid.HighPart != adapterDesc.AdapterLuid.HighPart ||
			luid.LowPart != adapterDesc.AdapterLuid.LowPart ||
			a_queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
			return E_INVALIDARG;
		}
		Microsoft::WRL::ComPtr<ID3D12Device> queueDevice;
		Microsoft::WRL::ComPtr<IUnknown> suppliedIdentity, queueIdentity;
		if (FAILED(hr = a_queue->GetDevice(IID_PPV_ARGS(&queueDevice))) ||
			FAILED(hr = a_device12->QueryInterface(IID_PPV_ARGS(&suppliedIdentity))) ||
			FAILED(hr = queueDevice.As(&queueIdentity))) { return Check(hr); }
		if (suppliedIdentity.Get() != queueIdentity.Get()) { return E_INVALIDARG; }
		if (FAILED(hr = a_device11->QueryInterface(IID_PPV_ARGS(&device11_)))) { return Check(hr); }
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> immediate;
		a_device11->GetImmediateContext(&immediate);
		if (FAILED(hr = immediate.As(&context11_))) { return Check(hr); }
		device12_ = a_device12;
		queue_ = a_queue;
		(void)queue_->SetName(L"TRP presenting queue");
		for (auto& work : work_) {
			if (FAILED(hr = device12_->CreateFence(0, D3D12_FENCE_FLAG_SHARED,
				IID_PPV_ARGS(&work.fence12)))) { return Check(hr); }
			wchar_t name[96]{};
			const auto workIndex = static_cast<unsigned>(&work - work_.data());
			swprintf_s(name, L"TRP work %u shared fence", workIndex);
			(void)work.fence12->SetName(name);
			HANDLE handle = nullptr;
			hr = device12_->CreateSharedHandle(work.fence12.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
			if (FAILED(hr)) { return Check(hr); }
			hr = device11_->OpenSharedFence(handle, IID_PPV_ARGS(&work.fence11));
			::CloseHandle(handle);
			if (FAILED(hr)) { return Check(hr); }
			work.event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
			if (!work.event) { return Check(HRESULT_FROM_WIN32(::GetLastError())); }
			for (std::size_t slot = 0; slot < kCommandSlots; ++slot) {
				if (FAILED(hr = device12_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
					IID_PPV_ARGS(&work.allocators[slot])))) { return Check(hr); }
				if (FAILED(hr = device12_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
					work.allocators[slot].Get(), nullptr, IID_PPV_ARGS(&work.lists[slot])))) { return Check(hr); }
				swprintf_s(name, L"TRP work %u slot %u allocator", workIndex, static_cast<unsigned>(slot));
				(void)work.allocators[slot]->SetName(name);
				swprintf_s(name, L"TRP work %u slot %u command list", workIndex, static_cast<unsigned>(slot));
				(void)work.lists[slot]->SetName(name);
				if (FAILED(hr = work.lists[slot]->Close())) { return Check(hr); }
			}
		}
		// ReShade exposes a proxy device/queue but forwards fence creation to the
		// underlying device. Anchor that second identity to a fence we created,
		// not to an adapter LUID or an identity supplied by the incoming fence.
		Microsoft::WRL::ComPtr<ID3D12Device> fenceDevice;
		if (FAILED(hr = Get(Work::FrameGeneration)->fence12->GetDevice(IID_PPV_ARGS(&fenceDevice))) ||
			FAILED(hr = fenceDevice.As(&fenceDeviceIdentity_))) { return Check(hr); }
		ready_ = true;
		return S_OK;
	}

	HRESULT Interop::CreateSharedTexture(const D3D11_TEXTURE2D_DESC& a_desc, SharedTexture& a_output, bool a_optional)
	{
		Observe("CreateSharedTexture");
		if (!Ready()) { return FAILED(fault_) ? fault_ : E_UNEXPECTED; }
		if (a_output.texture11 || a_output.texture12 ||
			a_desc.Usage != D3D11_USAGE_DEFAULT || a_desc.CPUAccessFlags ||
			(a_desc.BindFlags & D3D11_BIND_DEPTH_STENCIL) ||
			!a_desc.Width || !a_desc.Height || a_desc.MipLevels != 1 || a_desc.ArraySize != 1 ||
			a_desc.SampleDesc.Count != 1 || a_desc.SampleDesc.Quality != 0 ||
			a_desc.Format == DXGI_FORMAT_UNKNOWN) { return E_INVALIDARG; }
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = a_desc.Width;
		desc.Height = a_desc.Height;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = a_desc.Format;
		desc.SampleDesc.Count = 1;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
		if (a_desc.BindFlags & D3D11_BIND_RENDER_TARGET) { desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET; }
		if (a_desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) { desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; }
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		SharedTexture result;
		auto hr = device12_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED,
			&desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&result.texture12));
		if (FAILED(hr)) { return a_optional ? hr : Check(hr); }
		HANDLE handle = nullptr;
		hr = device12_->CreateSharedHandle(result.texture12.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
		if (FAILED(hr)) { return a_optional ? hr : Check(hr); }
		hr = device11_->OpenSharedResource1(handle, IID_PPV_ARGS(&result.texture11));
		::CloseHandle(handle);
		if (FAILED(hr)) { return a_optional ? hr : Check(hr); }
		result.texture11->GetDesc(&result.desc);
		a_output = std::move(result);
		return S_OK;
	}

	HRESULT Interop::CopyInput(ID3D11Texture2D* a_input, const SharedTexture& a_destination)
	{
		if (const auto wait = BeforeSharedWrites(); FAILED(wait)) { return wait; }
		Observe("CopyInput");
		if (!Ready()) { return FAILED(fault_) ? fault_ : E_UNEXPECTED; }
		if (!a_input || !a_destination.texture11 || a_input == a_destination.texture11.Get()) { return E_INVALIDARG; }
		Microsoft::WRL::ComPtr<ID3D11Device> sourceDevice, destinationDevice;
		a_input->GetDevice(&sourceDevice);
		a_destination.texture11->GetDevice(&destinationDevice);
		if (sourceDevice.Get() != static_cast<ID3D11Device*>(device11_.Get()) ||
			destinationDevice.Get() != sourceDevice.Get()) { return E_INVALIDARG; }
		D3D11_TEXTURE2D_DESC desc{};
		a_input->GetDesc(&desc);
		if (desc.Width != a_destination.desc.Width || desc.Height != a_destination.desc.Height ||
			desc.Format != a_destination.desc.Format || desc.ArraySize != 1 || desc.MipLevels != 1 ||
			desc.SampleDesc.Count != 1 || desc.SampleDesc.Quality != 0) { return E_INVALIDARG; }
		context11_->CopyResource(a_destination.texture11.Get(), a_input);
		return S_OK;
	}

	HRESULT Interop::CopyInputRegion(ID3D11Texture2D* a_input, const SharedTexture& a_destination, FrameExtent a_extent)
	{
		if (const auto wait = BeforeSharedWrites(); FAILED(wait)) { return wait; }
		Observe("CopyInputRegion");
		if (!Ready()) { return FAILED(fault_) ? fault_ : E_UNEXPECTED; }
		if (a_destination.desc.Width != a_extent.width || a_destination.desc.Height != a_extent.height) { return E_INVALIDARG; }
		return D3D11FrameCopy::Color(context11_.Get(), a_input, a_destination.texture11.Get(), a_extent);
	}

	HRESULT Interop::SignalD3D11(Work a_work)
	{
		// Everything D3D11 wrote before this handoff follows the deferred wait.
		if (const auto wait = BeforeSharedWrites(); FAILED(wait)) { return wait; }
		Observe("D3D11 Wait before Signal", a_work);
		auto* work = Get(a_work);
		if (!Ready() || !work || work->recording) { return E_UNEXPECTED; }
		if (work->value) {
			const auto wait = context11_->Wait(work->fence11.Get(), work->value);
			if (FAILED(wait)) { return Check(wait); }
		}
		observation_.stage = "D3D11 Signal";
		observation_.fenceValue = work->value + 1;
		const auto hr = context11_->Signal(work->fence11.Get(), ++work->value);
		context11_->Flush();
		return Check(hr);
	}

	HRESULT Interop::WaitD3D12(Work a_work)
	{
		Observe("D3D12 queue Wait", a_work);
		auto* work = Get(a_work);
		if (!Ready() || !work) { return E_UNEXPECTED; }
		return work->value ? Check(queue_->Wait(work->fence12.Get(), work->value)) : S_OK;
	}

	HRESULT Interop::WaitD3D11(Work a_work)
	{
		Observe("D3D11 context Wait", a_work);
		auto* work = Get(a_work);
		if (!Ready() || !work) { return E_UNEXPECTED; }
		return work->value ? Check(context11_->Wait(work->fence11.Get(), work->value)) : S_OK;
	}

	HRESULT Interop::WaitForInputReaders(ID3D12Fence* a_fence, std::uint64_t a_value, bool a_timeHold, bool a_deferD3D11)
	{
		Observe("input reader validation", Work::FrameGeneration);
		inputWait_ = {};
		inputWait_.stage = "preconditions";
		auto* work = Get(Work::FrameGeneration);
		if (!Ready() || work->recording || (!a_fence && a_value)) { return E_UNEXPECTED; }
		if (a_fence) {
			Microsoft::WRL::ComPtr<ID3D12Device> owner;
			Microsoft::WRL::ComPtr<IUnknown> ownerIdentity, deviceIdentity;
			inputWait_.stage = "fence GetDevice";
			auto hr = a_fence->GetDevice(IID_PPV_ARGS(&owner));
			if (FAILED(hr)) { return Check(hr); }
			inputWait_.stage = "fence owner IUnknown";
			if (FAILED(hr = owner.As(&ownerIdentity))) { return Check(hr); }
			inputWait_.stage = "host IUnknown";
			if (FAILED(hr = device12_.As(&deviceIdentity))) { return Check(hr); }
			inputWait_.hostIdentity = deviceIdentity.Get();
			inputWait_.referenceFenceOwner = fenceDeviceIdentity_.Get();
			inputWait_.inputFenceOwner = ownerIdentity.Get();
			inputWait_.stage = "device identity";
			if (ownerIdentity != deviceIdentity && ownerIdentity != fenceDeviceIdentity_) { return E_INVALIDARG; }
		}
		inputWait_.stage = "prior frame queue Wait";
		auto hr = WaitD3D12(Work::FrameGeneration);
		if (FAILED(hr)) { return hr; }
		// Only these two calls are direct; WaitD3D12/WaitD3D11 observe their own.
		inputWait_.stage = observation_.stage = "input fence queue Wait";
		// Already released before the queue waits: a hold measured now is only
		// an upper bound, set by when this thread got here.
		const bool timeHold = a_timeHold && a_fence && a_value && timer_.Enabled();
		const bool released = timeHold && a_fence->GetCompletedValue() >= a_value;
		if (a_fence && a_value && FAILED(hr = queue_->Wait(a_fence, a_value))) { return Check(hr); }
		if (timeHold) { timer_.SubmitHold(queue_.Get(), released, work->fence12.Get(), work->value + 1); }
		// This queue signal also follows the most recent native Present. It
		// covers the default DLSS-G presenting-queue block when no fence is given.
		inputWait_.stage = observation_.stage = "bridge queue Signal";
		observation_.fenceValue = work->value + 1;
		hr = queue_->Signal(work->fence12.Get(), ++work->value);
		if (FAILED(hr)) { return Check(hr); }
		const auto previous = std::exchange(bridgedInputWait_, work->value);
		deferredInputWait_ = 0;
		if (a_deferD3D11) {
			// The previous bridge still orders everything older, including the
			// other presentation buffer the next frame may draw into.
			inputWait_.stage = observation_.stage = "D3D11 previous bridge Wait";
			if (previous && FAILED(hr = context11_->Wait(work->fence11.Get(), previous))) { return Check(hr); }
			deferredInputWait_ = work->value;
			inputWait_.stage = "complete; D3D11 wait deferred";
			return S_OK;
		}
		inputWait_.stage = "D3D11 bridge Wait";
		hr = WaitD3D11(Work::FrameGeneration);
		if (SUCCEEDED(hr)) { inputWait_.stage = "complete"; }
		return hr;
	}

	HRESULT Interop::BeforeSharedWrites()
	{
		if (!deferredInputWait_) { return S_OK; }
		Observe("deferred D3D11 bridge Wait", Work::FrameGeneration);
		if (!Ready()) { return FAILED(fault_) ? fault_ : E_UNEXPECTED; }
		const auto value = std::exchange(deferredInputWait_, 0);
		observation_.fenceValue = value;
		return Check(context11_->Wait(Get(Work::FrameGeneration)->fence11.Get(), value));
	}

	HRESULT Interop::WaitCPU(WorkContext& a_work, std::uint64_t a_value, AllocatorWaitTiming* a_timing)
	{
		constexpr auto removed = (std::numeric_limits<std::uint64_t>::max)();
		if (!a_value) { return S_OK; }
		// The failure snapshot owns this record, so a fault retains exactly what
		// the wait measured. Diagnostics add no timer or fence query.
		auto& wait = observation_.wait;
		observation_.stage = "fence GetCompletedValue before wait";
		const auto completed = a_work.fence12->GetCompletedValue();
		wait = { static_cast<Work>(&a_work - work_.data()), a_value, completed, completed };
		observation_.completedAvailable = true;
		if (completed == removed) {
			return Check(DXGI_ERROR_DEVICE_REMOVED);
		}
		if (completed >= a_value) { return S_OK; }
		const auto begin = std::chrono::steady_clock::now();
		observation_.stage = "fence SetEventOnCompletion";
		auto hr = a_work.fence12->SetEventOnCompletion(a_value, a_work.event);
		if (FAILED(hr)) { return Check(hr); }
		// A slow GPU after a cell load can take seconds per frame; that is not a
		// fault. Keep waiting while the shared fence (D3D11 producer and D3D12
		// queue) advances. Nothing is reset until the target actually retires.
		auto progress = completed;
		DWORD stalledMs = 0;
		for (;;) {
			observation_.stage = "fence retirement wait";
			const auto result = ::WaitForSingleObject(a_work.event, waitPolicy_.sliceMs);
			observation_.waitPerformed = true;
			observation_.waitResult = result;
			wait.completedAtEnd = a_work.fence12->GetCompletedValue();
			if (result == WAIT_OBJECT_0) {
				if (wait.completedAtEnd >= a_value) { break; }
				// An earlier wait can return after its target retired but before
				// that registration set the auto-reset event. This one stays armed.
				continue;
			}
			++wait.slices;
			if (result != WAIT_TIMEOUT) { hr = HRESULT_FROM_WIN32(::GetLastError()); break; }
			if (wait.completedAtEnd == removed) { hr = DXGI_ERROR_DEVICE_REMOVED; break; }
			observation_.stage = "device removal check after wait slice";
			if (FAILED(hr = device12_->GetDeviceRemovedReason())) { break; }
			if (wait.completedAtEnd >= a_value) { break; }
			if (wait.completedAtEnd > progress) {
				progress = wait.completedAtEnd;
				stalledMs = 0;
			} else if ((stalledMs += waitPolicy_.sliceMs) >= waitPolicy_.stallLimitMs) {
				observation_.stage = "fence stalled retirement";
				hr = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
				break;
			}
		}
		const auto elapsed = std::chrono::steady_clock::now() - begin;
		if (a_timing) {
			a_timing->waited = true;
			a_timing->nanoseconds = static_cast<std::uint64_t>(
				std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
		}
		if (SUCCEEDED(hr)) {
			if (wait.completedAtEnd == removed) { hr = DXGI_ERROR_DEVICE_REMOVED; }
			else if (wait.completedAtEnd < a_value) { hr = E_FAIL; }
		}
		wait.elapsedMs = static_cast<std::uint64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
		wait.result = hr;
		if (wait.slices) {
			extendedWait_ = wait;
			extendedWaitPending_ = true;
		}
		return FAILED(hr) ? Check(hr) : S_OK;
	}

	bool Interop::TakeExtendedWait(RetirementWaitDiagnostics& a_wait)
	{
		if (!extendedWaitPending_) { return false; }
		a_wait = extendedWait_;
		extendedWaitPending_ = false;
		return true;
	}

	HRESULT Interop::Begin(Work a_work, ID3D12GraphicsCommandList** a_list, AllocatorWaitTiming* a_wait, bool a_splitNonblocking)
	{
		if (a_wait) { *a_wait = {}; }
		if (!a_list) { return E_POINTER; }
		*a_list = nullptr;
		auto* work = Get(a_work);
		if (!Ready() || !work || work->recording) { return E_UNEXPECTED; }
		auto hr = WaitD3D12(a_work);
		if (FAILED(hr)) { return hr; }
		if (a_splitNonblocking) {
            const auto completed=work->fence12->GetCompletedValue();
            if (completed==UINT64_MAX) { return Check(DXGI_ERROR_DEVICE_REMOVED); }
            if (completed<work->submitted[work->slot]) { return S_FALSE; }
        } else if (FAILED(hr = WaitCPU(*work, work->submitted[work->slot], a_wait))) { return hr; }
		observation_.stage = "command allocator Reset";
		if (FAILED(hr = work->allocators[work->slot]->Reset())) { return Check(hr); }
		observation_.stage = "command list Reset";
		if (FAILED(hr = work->lists[work->slot]->Reset(work->allocators[work->slot].Get(), nullptr))) { return Check(hr); }
		NeuralRendering::RejectedNeuralLists::Get().Discard(work->lists[work->slot].Get());
		work->splitEnabled = a_splitNonblocking;
        work->continued = false;
        if (a_splitNonblocking) {
            // Allocate continuation lists lazily: only Vulkan NR uses split submission.
            if (!work->continuationAllocators[work->slot]) {
                if (FAILED(hr = device12_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                        IID_PPV_ARGS(&work->continuationAllocators[work->slot]))) ||
                    FAILED(hr = device12_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                        work->continuationAllocators[work->slot].Get(), nullptr, IID_PPV_ARGS(&work->continuations[work->slot]))) ||
                    FAILED(hr = work->continuations[work->slot]->Close())) {
                    work->lists[work->slot]->Close();
                    return Check(hr);
                }
                wchar_t name[64]{};
                swprintf_s(name, L"TRP work %u slot %u continuation allocator",
                    static_cast<unsigned>(a_work), static_cast<unsigned>(work->slot));
                (void)work->continuationAllocators[work->slot]->SetName(name);
                swprintf_s(name, L"TRP work %u slot %u continuation list",
                    static_cast<unsigned>(a_work), static_cast<unsigned>(work->slot));
                (void)work->continuations[work->slot]->SetName(name);
            }
            if (FAILED(hr = work->continuationAllocators[work->slot]->Reset()) ||
                FAILED(hr = work->continuations[work->slot]->Reset(work->continuationAllocators[work->slot].Get(), nullptr))) {
                work->lists[work->slot]->Close();
                return Check(hr);
            }
            NeuralRendering::RejectedNeuralLists::Get().Discard(work->continuations[work->slot].Get());
        }
        work->recording = true;
        *a_list = work->lists[work->slot].Get();
		// This slot just retired; others may have too.
		timer_.Harvest();
		timerRecords_[static_cast<std::size_t>(a_work)] = a_splitNonblocking ? D3D12StageTimer::kNoRecord : timer_.Open(device12_.Get(), queue_.Get(), *a_list, ListStage(a_work));
		return S_OK;
	}

	D3D12StageMarks Interop::Marks(Work a_work)
	{
		const auto index = static_cast<std::size_t>(a_work);
		auto* work = Get(a_work);
		return work && work->recording ? D3D12StageMarks{ &timer_, timerRecords_[index] } : D3D12StageMarks{};
	}

    ID3D12GraphicsCommandList* Interop::CurrentList(Work workType)
    {
        auto* work=Get(workType);
        return !work || !work->recording ? nullptr :
            work->continued ? work->continuations[work->slot].Get() : work->lists[work->slot].Get();
    }
    HRESULT Interop::TrackExternal(Work workType)
    {
        auto* work=Get(workType);
        if(!Ready() || !work || !work->recording || !work->continued) { return E_UNEXPECTED; }
        Observe("external Vulkan wait retirement signal",workType);
        const auto hr=queue_->Signal(work->fence12.Get(),++work->value);
        if(FAILED(hr)) { return Check(hr); }
        work->submitted[work->slot]=work->value;
        return S_OK;
    }
    HRESULT Interop::Split(Work workType, ID3D12GraphicsCommandList** list)
    {
        auto* work=Get(workType);
        if(!list || !Ready() || !work || !work->recording || !work->splitEnabled || work->continued) { return E_UNEXPECTED; }
        Observe("Vulkan NR producer submission",workType);
        auto* producer=work->lists[work->slot].Get();
        auto hr=producer->Close();
        if(FAILED(hr)) { return Check(hr); }
        work->continued=true; // Discard now owns only the unsubmitted continuation.
        ID3D12CommandList* lists[]{producer};
        if(!NeuralRendering::ExecuteHealthyNeuralList(producer,[&]{queue_->ExecuteCommandLists(1,lists);})) { return Check(E_FAIL); }
        hr=queue_->Signal(work->fence12.Get(),++work->value);
        if(FAILED(hr)) { return Check(hr); }
        work->submitted[work->slot]=work->value;
        *list=work->continuations[work->slot].Get();
        return S_OK;
    }

	HRESULT Interop::Submit(Work a_work)
	{
		Observe("command list Close", a_work);
		auto* work = Get(a_work);
		if (!Ready() || !work || !work->recording) { return E_UNEXPECTED; }
		auto& record = timerRecords_[static_cast<std::size_t>(a_work)];
		timer_.Close(record);
		if (work->splitEnabled && !work->continued) { work->continuations[work->slot]->Close(); }
        auto* current = CurrentList(a_work);
        auto hr = current->Close();
		work->recording = false;
		if (FAILED(hr)) { timer_.Discard(std::exchange(record, D3D12StageTimer::kNoRecord)); return Check(hr); }
		ID3D12CommandList* lists[]{ current };
        if (!NeuralRendering::ExecuteHealthyNeuralList(lists[0], [&] { queue_->ExecuteCommandLists(1, lists); })) {
            timer_.Discard(std::exchange(record, D3D12StageTimer::kNoRecord));
            NeuralRendering::RejectedNeuralLists::Get().Discard(lists[0]);
            return Check(E_FAIL); // No signal, submitted value or slot advance.
        }
		observation_.stage = "D3D12 queue Signal after ExecuteCommandLists";
		observation_.fenceValue = work->value + 1;
		hr = queue_->Signal(work->fence12.Get(), ++work->value);
		if (FAILED(hr)) { timer_.Discard(std::exchange(record, D3D12StageTimer::kNoRecord)); return Check(hr); }
		timer_.Submitted(std::exchange(record, D3D12StageTimer::kNoRecord), work->fence12.Get(), work->value);
		work->submitted[work->slot] = work->value;
		work->slot = (work->slot + 1) % kCommandSlots;
		return S_OK;
	}

    HRESULT Interop::Discard(Work a_work)
    {
        auto* work = Get(a_work);
        if (!work) { return E_INVALIDARG; }
        if (!work->recording) { return S_OK; }
        if (work->splitEnabled && !work->continued) { work->continuations[work->slot]->Close(); }
        auto* current = CurrentList(a_work);
        auto hr = current->Close();
        work->recording = false;
        auto& record = timerRecords_[static_cast<std::size_t>(a_work)];
        timer_.Discard(std::exchange(record, D3D12StageTimer::kNoRecord));
        NeuralRendering::RejectedNeuralLists::Get().Discard(current);
        return FAILED(hr) ? Check(hr) : S_OK;
    }

	HRESULT Interop::Drain(bool a_flushD3D11)
	{
		if (a_flushD3D11 && context11_) { context11_->Flush(); }
		for (auto& work : work_) {
			if (work.fence12 && work.value) {
				Observe("Drain", static_cast<Work>(&work - work_.data()));
				const auto hr = WaitCPU(work, work.value);
				if (FAILED(hr)) { return hr; }
			}
		}
		return S_OK;
	}

	HRESULT Interop::WaitRetired(Work a_work, std::uint64_t a_value)
	{
		auto* work = Get(a_work);
		if (!work || !work->fence12) { return E_UNEXPECTED; }
		return a_value ? WaitCPU(*work, (std::min)(a_value, work->value)) : S_OK;
	}

	std::uint64_t Interop::LastValue(Work a_work) const
	{
		const auto index = static_cast<std::size_t>(a_work);
		return index < work_.size() ? work_[index].value : 0;
	}

	std::size_t Interop::CurrentSlot(Work a_work) const
	{
		const auto index = static_cast<std::size_t>(a_work);
		return index < work_.size() ? work_[index].slot : kCommandSlots;
	}

	LaneFenceSnapshot Interop::SnapshotLane(Work a_work) const
	{
		LaneFenceSnapshot snapshot;
		snapshot.work = a_work;
		const auto index = static_cast<std::size_t>(a_work);
		if (index >= work_.size()) { return snapshot; }
		const auto& work = work_[index];
		snapshot.slot = work.slot;
		snapshot.value = work.value;
		snapshot.submitted = work.submitted;
		snapshot.recording = work.recording;
		if (work.fence12) {
			snapshot.completed = work.fence12->GetCompletedValue();
			snapshot.available = true;
		}
		return snapshot;
	}

	HRESULT Interop::RecordCopy(ID3D12GraphicsCommandList* a_list,
		ID3D12Resource* a_source, ID3D12Resource* a_destination)
	{
		if (!a_list || !a_source || !a_destination || a_source == a_destination) { return E_INVALIDARG; }
		const auto source = a_source->GetDesc();
		const auto destination = a_destination->GetDesc();
		if (source.Dimension != destination.Dimension || source.Width != destination.Width ||
			source.Height != destination.Height || source.Format != destination.Format ||
			source.DepthOrArraySize != destination.DepthOrArraySize || source.MipLevels != destination.MipLevels ||
			source.SampleDesc.Count != destination.SampleDesc.Count || source.SampleDesc.Quality != destination.SampleDesc.Quality) {
			return E_INVALIDARG;
		}
		D3D12_RESOURCE_BARRIER barriers[2]{};
		for (auto& barrier : barriers) {
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
			barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		}
		barriers[0].Transition.pResource = a_source;
		barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		barriers[1].Transition.pResource = a_destination;
		barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
		a_list->ResourceBarrier(2, barriers);
		a_list->CopyResource(a_destination, a_source);
		for (auto& barrier : barriers) { std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter); }
		a_list->ResourceBarrier(2, barriers);
		return S_OK;
	}

	void Interop::AbandonInFlightObjects()
	{
		for (auto& work : work_) {
			for (auto& list : work.lists) { (void)list.Detach(); }
            for (auto& list : work.continuations) { (void)list.Detach(); }
            for (auto& allocator : work.continuationAllocators) { (void)allocator.Detach(); }
			for (auto& allocator : work.allocators) { (void)allocator.Detach(); }
			(void)work.fence11.Detach();
			(void)work.fence12.Detach();
			// SetEventOnCompletion may still reference this event after timeout.
			work.event = nullptr;
		}
		(void)queue_.Detach();
		(void)context11_.Detach();
		(void)device11_.Detach();
		(void)device12_.Detach();
		(void)fenceDeviceIdentity_.Detach();
	}
}
