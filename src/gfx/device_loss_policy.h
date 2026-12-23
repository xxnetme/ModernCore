// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#pragma once

#include <d3d9.h>
#include <stdint.h>

namespace mc::gfx {

enum class DeviceLossPhase : uint8_t {
	kHealthy = 0,
	kLostCooldown,   // WDDM TDR cooldown: TestCooperativeLevel returns D3DERR_DEVICELOST
	kNotReset,       // Cooldown elapsed: TestCooperativeLevel returns D3DERR_DEVICENOTRESET so RW calls Reset()
	kPermanentFail,  // Repeated TDRs within window, or Reset keeps failing: stay D3DERR_DEVICELOST
};

// Pure D3D9 device-loss recovery state machine (Layer-1 policy, zero D3D11 dependency):
// Healthy -> LostCooldown (250 ms) -> NotReset -> Reset() -> Healthy (or PermanentFail after >2 losses in 60s).
// Failed Resets have their own budget: a driver may need seconds to come back, but not half a minute of attempts.
struct DeviceLossRecoveryState {
	static constexpr uint64_t kCooldownMs       = 250ull;
	static constexpr uint64_t kFailureWindowMs  = 60000ull;
	static constexpr uint32_t kMaxRecoveries    = 2u;
	static constexpr uint32_t kMaxFailedResets  = 20u;
	static constexpr uint64_t kFailedResetMs    = 30000ull;

	DeviceLossPhase phase           = DeviceLossPhase::kHealthy;
	uint64_t        lostAtMs        = 0ull;
	uint64_t        windowStartMs   = 0ull;
	uint32_t        lossesInWindow  = 0u;
	uint32_t        recoveryGen     = 0u;
	uint32_t        failedResets    = 0u;
	uint64_t        firstFailedMs   = 0ull;

	// Records a confirmed GPU TDR / device removal. Returns true if recovery is still permitted.
	bool OnDeviceLost(uint64_t nowMs) noexcept
	{
		if (phase == DeviceLossPhase::kPermanentFail)
			return false;
		if (windowStartMs == 0ull || nowMs < windowStartMs || (nowMs - windowStartMs) >= kFailureWindowMs) {
			windowStartMs  = nowMs;
			lossesInWindow = 0u;
		}
		++lossesInWindow;
		lostAtMs = nowMs;
		if (lossesInWindow > kMaxRecoveries) {
			phase = DeviceLossPhase::kPermanentFail;
			return false;
		}
		phase = DeviceLossPhase::kLostCooldown;
		return true;
	}

	// Idempotent single-episode loss recording: prevents SimThread's EvaluateCooperativeLevel()
	// and RenderThread's HandleDeviceLoss("CreateTexture") from double-counting the same TDR
	// into kPermanentFail (recovery=0) when m_textureLoss flips before RenderThread drains.
	bool RecordDeviceLossOnce(uint64_t nowMs) noexcept
	{
		if (phase == DeviceLossPhase::kHealthy)
			return OnDeviceLost(nowMs);
		return phase != DeviceLossPhase::kPermanentFail;
	}

	HRESULT EvaluateCooperativeLevel(uint64_t nowMs) noexcept
	{
		switch (phase) {
		case DeviceLossPhase::kHealthy:
			return D3D_OK;
		case DeviceLossPhase::kLostCooldown:
			if (nowMs >= lostAtMs && (nowMs - lostAtMs) >= kCooldownMs) {
				phase = DeviceLossPhase::kNotReset;
				return D3DERR_DEVICENOTRESET;
			}
			return D3DERR_DEVICELOST;
		case DeviceLossPhase::kNotReset:
			return D3DERR_DEVICENOTRESET;
		case DeviceLossPhase::kPermanentFail:
		default:
			return D3DERR_DEVICELOST;
		}
	}

	bool CanAttemptReset(uint64_t nowMs) const noexcept
	{
		if (phase == DeviceLossPhase::kNotReset)
			return true;
		if (phase == DeviceLossPhase::kLostCooldown)
			return nowMs >= lostAtMs && (nowMs - lostAtMs) >= kCooldownMs;
		return false;
	}

	void OnResetSucceeded() noexcept
	{
		phase = DeviceLossPhase::kHealthy;
		failedResets = 0u;
		++recoveryGen;
	}

	// A failed Reset belongs to the loss already counted: wait out another cooldown and let the game retry.
	// Giving up needs both many attempts and a long time, so neither a slow driver nor a minimized game ends it early.
	bool OnResetFailed(uint64_t nowMs) noexcept
	{
		if (phase == DeviceLossPhase::kPermanentFail)
			return false;
		if (phase == DeviceLossPhase::kHealthy)
			return OnDeviceLost(nowMs);
		if (failedResets++ == 0u || nowMs < firstFailedMs) firstFailedMs = nowMs;
		if (failedResets >= kMaxFailedResets && nowMs - firstFailedMs >= kFailedResetMs) {
			phase = DeviceLossPhase::kPermanentFail;
			return false;
		}
		lostAtMs = nowMs;
		phase    = DeviceLossPhase::kLostCooldown;
		return true;
	}
};

// Dynamic retired-texture pool byte budget (Layer-1 policy, zero D3D11 dependency).
// Prevents low-VRAM iGPUs (e.g. Intel UHD 128 MB) and low 32-bit VA sessions from caching 128 MB
// of dead textures in Tex2DPool while approaching OOM / WDDM TDR.
inline constexpr uint64_t ComputeTex2DPoolMaxBytes(uint32_t adapterVramMb, uint32_t freeVaMb,
                                                   uint32_t critVaMb = 260u,
                                                   uint32_t softVaMb = 600u) noexcept
{
	if (freeVaMb > 0u && freeVaMb < critVaMb)
		return 0ull;
	if ((adapterVramMb > 0u && adapterVramMb <= 512u) || (freeVaMb > 0u && freeVaMb < softVaMb))
		return 16ull * 1024ull * 1024ull;
	return 128ull * 1024ull * 1024ull;
}

// Dynamic CPU staging RawByteBuf pool byte budget under 32-bit VA pressure.
// Keeps full 64 MB reuse on healthy desktops while preventing 63.5 MB of idle staging buffers
// from lingering below the soft VA guard threshold (550 MB) and triggering CEF OOM crashes.
inline constexpr size_t ComputeRawPoolMaxBytes(uint32_t freeVaMb,
                                               uint32_t critVaMb = 260u,
                                               uint32_t softVaMb = 550u) noexcept
{
	if (freeVaMb > 0u && freeVaMb < critVaMb)
		return 0u;
	if (freeVaMb > 0u && freeVaMb < softVaMb)
		return 8u * 1024u * 1024u;
	return 64u * 1024u * 1024u;
}

// Target degrade level after >=2 GPU TDRs within 60s.
// Stepping L5 -> L4 only disables WorldTextGpu (leaving Replay + RetainedGpu at 100% load),
// so skip directly to L3 (Coupled Retained, no GPU Replay) from L4/L5.
inline constexpr uint32_t ComputeTdrDemoteLevel(uint32_t currentLevel) noexcept
{
	if (currentLevel >= 4u)
		return 3u;
	return (currentLevel > 1u) ? (currentLevel - 1u) : 1u;
}

} // namespace mc::gfx
