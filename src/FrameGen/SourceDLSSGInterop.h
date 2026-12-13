#pragma once

#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>
#include "D3D11FrameCopy.h"
#include "D3D12StageTimer.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace TheosRenderPipeline::SourceDLSSG
{
	// Three allocator slots per work type, independent of the two presentation
	// buffers. A slot may only reset after its recorded GPU submission retires.
	inline constexpr std::size_t kCommandSlots = 3;
	inline constexpr std::size_t kPresentationSlots = 2;
	enum class Work : std::size_t { Upscaling, FrameGeneration, SwapChain, Count };
	inline constexpr const char* WorkName(Work a_work)
	{
		switch (a_work) {
		case Work::Upscaling: return "upscaling";
		case Work::FrameGeneration: return "frame-generation";
		case Work::SwapChain: return "swapchain";
		default: return "unavailable";
		}
	}
	struct AllocatorWaitTiming
	{
		std::uint64_t nanoseconds{};
		bool waited{};
	};

	struct SharedTexture
	{
		Microsoft::WRL::ComPtr<ID3D11Texture2D> texture11;
		Microsoft::WRL::ComPtr<ID3D12Resource> texture12;
		D3D11_TEXTURE2D_DESC desc{};
	};

	// A CPU retirement wait continues while its fence advances. Only a stall of
	// stallLimitMs without progress, or device removal, is a failure.
	struct RetirementWaitPolicy
	{
		DWORD sliceMs{ 2000 };
		DWORD stallLimitMs{ 20000 };
	};

	// Recorded when a retirement wait outlasts one slice, for failure logging.
	struct RetirementWaitDiagnostics
	{
		Work work{ Work::Count };
		std::uint64_t target{};
		std::uint64_t completedAtStart{};
		std::uint64_t completedAtEnd{};
		std::uint64_t elapsedMs{};
		std::uint32_t slices{};
		HRESULT result{ S_OK };
	};

	struct InputWaitDiagnostics
	{
		const char* stage{ "not called" };
		// Address snapshots for failure logging only; these do not own COM objects.
		const void* hostIdentity{};
		const void* referenceFenceOwner{};
		const void* inputFenceOwner{};
	};

	struct LaneFenceSnapshot
	{
		Work work{ Work::Count };
		std::size_t slot{};
		std::uint64_t value{};
		std::uint64_t completed{};
		std::array<std::uint64_t, kCommandSlots> submitted{};
		bool available{};
		bool recording{};
	};

	// Snapshot of the interop operation that produced the first fault. The wait
	// is the retirement wait's own record, not a second measurement of it.
	struct InteropFailureDiagnostics
	{
		const char* stage{ "unavailable" };
		Work work{ Work::Count };
		std::size_t slot{};
		std::uint64_t fenceValue{};
		std::uint64_t submitted{};
		RetirementWaitDiagnostics wait;
		RetirementWaitPolicy waitPolicy;
		DWORD waitResult{ WAIT_FAILED };
		HRESULT result{ S_OK };
		bool completedAvailable{};
		bool waitPerformed{};
		bool valid{};
	};

	class Interop final
	{
	public:
		// Each instance has one CPU owner at a time. D3D11 methods stay on the
		// host render thread; D3D12-only use may be handed to a worker. Keep
		// shared textures alive through successful retirement before release.
		Interop() = default;
		~Interop();
		Interop(const Interop&) = delete;
		Interop& operator=(const Interop&) = delete;

		// Devices must refer to the same physical adapter. The queue is the
		// presenting queue, not an unrelated worker queue.
		HRESULT Initialize(ID3D11Device* a_device11, ID3D12Device* a_device12,
			ID3D12CommandQueue* a_queue);
		// An optional texture's failure is returned without faulting the interop:
		// nothing was created, so the caller can carry on without that feature.
		HRESULT CreateSharedTexture(const D3D11_TEXTURE2D_DESC& a_desc, SharedTexture& a_output, bool a_optional = false);
		HRESULT CopyInput(ID3D11Texture2D* a_input, const SharedTexture& a_destination);
		HRESULT CopyInputRegion(ID3D11Texture2D* a_input, const SharedTexture& a_destination, FrameExtent a_extent);
		HRESULT SignalD3D11(Work a_work);
		HRESULT WaitD3D12(Work a_work);
		HRESULT WaitD3D11(Work a_work);
		// Called on the Present thread before any next-frame D3D11 input write.
		// Bridges Streamline's completion fence through our shared fence. With no
		// internal fence, the presenting-queue barrier is valid only with DLSS-G's
		// default eBlockPresentingClientQueue mode. a_timeHold: the presented
		// frame generated frames, so the timer measures DLSS-G's input hold.
		// a_deferD3D11 (Lab): the next frame's D3D11 work waits only for the
		// previous bridge; this one waits at BeforeSharedWrites, so the game can
		// render while frame generation still reads this frame's inputs.
		HRESULT WaitForInputReaders(ID3D12Fence* a_fence, std::uint64_t a_value, bool a_timeHold = false,
			bool a_deferD3D11 = false);
		// Queues the deferred D3D11 wait, if any. Call before any D3D11 write to a
		// texture the presenting queue or frame generation reads.
		HRESULT BeforeSharedWrites();
		const InputWaitDiagnostics& LastInputWait() const { return inputWait_; }
		HRESULT Begin(Work a_work, ID3D12GraphicsCommandList** a_list, AllocatorWaitTiming* a_wait = nullptr, bool a_splitNonblocking = false);
		// A split transaction keeps the same retired slot and uses a second allocator/list.
        // S_FALSE from nonblocking Begin means busy: no list has been opened.
        HRESULT Split(Work a_work, ID3D12GraphicsCommandList** a_list);
        HRESULT TrackExternal(Work a_work); // after an external GPU wait, even if consumer is discarded
        ID3D12GraphicsCommandList* CurrentList(Work a_work);
        HRESULT Submit(Work a_work);
		HRESULT Discard(Work a_work); // Close an unsubmitted list; fence/slot values remain unchanged.
		// Worker-owned D3D12-only instances must not flush the producer context.
		HRESULT Drain(bool a_flushD3D11 = true);
		// Waits on the CPU until a_work's fence reaches a_value (0 returns at once).
		HRESULT WaitRetired(Work a_work, std::uint64_t a_value);
		void SetRetirementWaitPolicy(RetirementWaitPolicy a_policy) { waitPolicy_ = a_policy; }
		// Returns and clears the most recent wait that outlasted one slice.
		bool TakeExtendedWait(RetirementWaitDiagnostics& a_wait);
		HRESULT Fault() const { return fault_; }
		const InteropFailureDiagnostics& LastFailure() const { return failure_; }
		bool Ready() const { return ready_ && SUCCEEDED(fault_); }
		std::uint64_t LastValue(Work a_work) const;
		// The fence Submit signals with LastValue, for another queue to wait on.
		ID3D12Fence* Fence(Work a_work) const
		{
			const auto index = static_cast<std::size_t>(a_work);
			return index < work_.size() ? work_[index].fence12.Get() : nullptr;
		}
		std::size_t CurrentSlot(Work a_work) const;
		// Read-only fence snapshot for gap diagnostics; never mutates fault state.
		LaneFenceSnapshot SnapshotLane(Work a_work) const;
		// Every list from Begin to Submit is timed when the timer is enabled.
		D3D12StageTimer& Timer() { return timer_; }
		// Pass marks for the list a_work is recording; inert when not timed.
		D3D12StageMarks Marks(Work a_work);

		// Both resources enter and leave COMMON.
		static HRESULT RecordCopy(ID3D12GraphicsCommandList* a_list,
			ID3D12Resource* a_source, ID3D12Resource* a_destination);

	private:
		struct WorkContext
		{
			Microsoft::WRL::ComPtr<ID3D12Fence> fence12;
			Microsoft::WRL::ComPtr<ID3D11Fence> fence11;
			std::array<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>, kCommandSlots> allocators;
			std::array<Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>, kCommandSlots> lists;
			std::array<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>, kCommandSlots> continuationAllocators;
            std::array<Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>, kCommandSlots> continuations;
            bool splitEnabled{}, continued{};
            std::array<std::uint64_t, kCommandSlots> submitted{};
			std::uint64_t value{ 0 };
			std::size_t slot{ 0 };
			HANDLE event{ nullptr };
			bool recording{ false };
		};
		WorkContext* Get(Work a_work);
		void Observe(const char* a_stage, Work a_work = Work::Count);
		HRESULT Check(HRESULT a_result);
		HRESULT WaitCPU(WorkContext& a_work, std::uint64_t a_value, AllocatorWaitTiming* a_timing = nullptr);
		void AbandonInFlightObjects();

		Microsoft::WRL::ComPtr<ID3D11Device5> device11_;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext4> context11_;
		Microsoft::WRL::ComPtr<ID3D12Device> device12_;
		Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
		Microsoft::WRL::ComPtr<IUnknown> fenceDeviceIdentity_;
		std::array<WorkContext, static_cast<std::size_t>(Work::Count)> work_;
		D3D12StageTimer timer_;
		std::array<int, static_cast<std::size_t>(Work::Count)> timerRecords_{
			D3D12StageTimer::kNoRecord, D3D12StageTimer::kNoRecord, D3D12StageTimer::kNoRecord };
		InputWaitDiagnostics inputWait_;
		// FrameGeneration fence values: the latest bridge, and one D3D11 has not waited for yet.
		std::uint64_t bridgedInputWait_{}, deferredInputWait_{};
		InteropFailureDiagnostics observation_, failure_;
		RetirementWaitPolicy waitPolicy_;
		RetirementWaitDiagnostics extendedWait_;
		bool extendedWaitPending_{ false };
		HRESULT fault_{ S_OK };
		bool ready_{ false };
	};
}
