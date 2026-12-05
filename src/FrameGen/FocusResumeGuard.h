#pragma once
#include <cstdint>

namespace TheosRenderPipeline
{
	// Suspends frame generation while the game window lacks focus, while the
	// swapchain is occluded, or after a long Present gap (alt-tab, sleep, or a
	// stall). On focus return, occlusion exit, or a long gap it requests one
	// host queue drain and holds generation off for kWarmupPresents real S_OK
	// Presents so flip-metering presenters drop out of multi-frame generation
	// before Windows bounces fullscreen iFlip and drains the WDDM flip queue.
	class FocusResumeGuard
	{
	public:
		static constexpr double kPresentGapMs = 1000.0;
		static constexpr std::uint32_t kWarmupPresents = 6;

		struct Decision
		{
			bool allowGeneration{ true };
			bool drainRequested{ false };
			bool logGapDiagnostics{ false };
			bool stateChanged{ false };
			bool suspendedForFocus{ false };
			bool suspendedForGap{ false };
			bool suspendedForOcclusion{ false };
			bool resumedFromFocus{ false };
			bool resumedFromOcclusion{ false };
		};

		Decision Observe(bool focused, double frameIntervalMs)
		{
			Decision decision;
			const bool longGap = observed_ && frameIntervalMs >= kPresentGapMs;
			observed_ = true;
			decision.logGapDiagnostics = longGap;

			if (!focused) {
				const bool wasAllowed = focused_ && !occluded_;
				focused_ = false;
				resumeDrainPending_ = false;
				warmupRemaining_ = 0;
				decision.allowGeneration = false;
				decision.suspendedForFocus = true;
				decision.stateChanged = wasAllowed;
				return decision;
			}

			if (occluded_) {
				decision.allowGeneration = false;
				decision.suspendedForOcclusion = true;
				return decision;
			}

			if (!focused_) {
				focused_ = true;
				resumeDrainPending_ = false;
				warmupRemaining_ = kWarmupPresents;
				decision.allowGeneration = false;
				decision.drainRequested = true;
				decision.resumedFromFocus = true;
				decision.stateChanged = true;
				return decision;
			}

			if (resumeDrainPending_) {
				resumeDrainPending_ = false;
				warmupRemaining_ = kWarmupPresents;
				decision.allowGeneration = false;
				decision.drainRequested = true;
				decision.resumedFromOcclusion = true;
				decision.stateChanged = true;
				return decision;
			}

			if (longGap) {
				warmupRemaining_ = kWarmupPresents;
				decision.allowGeneration = false;
				decision.drainRequested = true;
				decision.suspendedForGap = true;
				decision.stateChanged = true;
				return decision;
			}

			decision.allowGeneration = warmupRemaining_ == 0;
			return decision;
		}

		// Called after Present returns DXGI_STATUS_OCCLUDED. Returns true on the
		// first occluded frame after an active state so the caller logs once.
		bool OnOccluded()
		{
			const bool wasAllowed = focused_ && !occluded_;
			occluded_ = true;
			resumeDrainPending_ = false;
			warmupRemaining_ = 0;
			return wasAllowed;
		}

		// Called after Present returns S_OK. Returns true on the Present that
		// completes warm-up so generation may resume on the next frame.
		bool CountRealPresent()
		{
			if (occluded_) {
				occluded_ = false;
				if (focused_) {
					warmupRemaining_ = kWarmupPresents;
					resumeDrainPending_ = true;
				}
				return false;
			}
			if (!focused_ || warmupRemaining_ == 0) { return false; }
			--warmupRemaining_;
			return warmupRemaining_ == 0;
		}

		void Reset()
		{
			observed_ = false;
			focused_ = true;
			occluded_ = false;
			resumeDrainPending_ = false;
			warmupRemaining_ = 0;
		}

		bool Focused() const { return focused_; }
		bool Occluded() const { return occluded_; }
		std::uint32_t WarmupRemaining() const { return warmupRemaining_; }

	private:
		bool observed_{ false };
		bool focused_{ true };
		bool occluded_{ false };
		bool resumeDrainPending_{ false };
		std::uint32_t warmupRemaining_{ 0 };
	};
}
