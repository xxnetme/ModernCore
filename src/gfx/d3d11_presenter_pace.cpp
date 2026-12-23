// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "d3d11_presenter.h"
#include "d3d11_formats.h"
#include "swapchain_transition.h"
#include "../core/config.h"
#include "../core/delay_load_guard.h"
#include "../core/debug_diag.h"
#include "../core/debug_session.h"
#include "../core/debug_session_cam_deep.h"
#include "../core/frame_spikes.h"
#include "../core/issue_reporter.h"
#include "../core/log.h"
#include "../core/local_live_pose_iface.h"
#include "../core/sentinel.h"
#include "../core/telemetry.h"

#include <algorithm>
#include <string.h>

namespace mc::gfx {

bool D3D11Presenter::ShouldBypassGpuPaceQuery(uint32_t cap, float fps) const
{
	(void)cap; (void)fps;
	// Never bypass GPU pacing on hardware GPUs: DXGI_PRESENT_DO_NOT_WAIT drops Presents AFTER the full
	// Replay frame is submitted, flooding NVIDIA's driver queue with thousands of ghost WSD frames and
	// stalling NEW_SIM for 13-19 ms (50 FPS 0.1% lows + camera jumps) on >=2000 FPS GPUs (#1487/#1520).
	return IsVirtualGpu() && !IsAppleMetal();
}

uint32_t D3D11Presenter::ComputeGpuPaceDepth(uint32_t cap, float fps) const
{
	// Pace Replay off Replay GPU time (rGpu), not max(rGpu, SimGpu): a 1.6 ms Sim frame (Hi-Z + CS pack)
	// runs 10x less often than 0.7 ms Replay frames and must NOT crush Replay into 1-in-flight lockstep!
	const float rGpu = m_gpuBoundState.active ? 0.0f : m_repGpuMs.load(std::memory_order_relaxed);
	const float effGpu = (rGpu > 0.0f) ? rGpu : m_lastGpuMs;
	const bool hasCef = SentinelEnv().hasAmazing || SentinelEnv().hasArizona;
	const bool effDirectBb = m_exec.LastSimDirectBb() || NeedsShaderGamma();
	return GpuPaceDepthPolicy::Step(cap, fps, effGpu, hasCef, effDirectBb, IsVirtualGpu(),
	                                m_paceDepthState, m_paceHoldFrames, m_wsdCooldownFrames);
}

void D3D11Presenter::UpdateDynamicMaxFrameLatency(uint32_t cap, float fps)
{
	if (!m_dxgiDev) return;
	const float rGpu = m_gpuBoundState.active ? 0.0f : m_repGpuMs.load(std::memory_order_relaxed);
	const float effGpu = (rGpu > 0.0f) ? rGpu : m_lastGpuMs;
	const bool hasCef = SentinelEnv().hasAmazing || SentinelEnv().hasArizona;
	const bool directBb = m_exec.LastSimDirectBb();
	UINT want = 2u;
	if ((m_replaySlot < 0 && !m_lastCanPinReplay) || IsAppleMetal()) want = 2u;
	else if (IsVirtualGpu()) want = (cap == 0u || cap > 240u) ? 6u : 2u;
	else if (directBb && (cap == 0u || cap >= 500u) && effGpu < 1.6f && fps >= 450.0f) want = 8u;
	else if ((cap == 0u || cap > 240u) && effGpu < (hasCef ? GpuPaceDepthPolicy::CefMaxLat4Ms() : 10.0f)) want = 4u;
	if (hasCef && want > (directBb ? 4u : 3u)) want = directBb ? 4u : 3u;
	const UINT maxSwap = SwapBufferCount();
	if (want > maxSwap) want = maxSwap;
	if (want != m_curMaxLatency) {
		if (SUCCEEDED(m_dxgiDev->SetMaximumFrameLatency(want))) {
			m_curMaxLatency = want;
			DebugSessionRecordSwapMeta(m_swapW, m_swapH, SwapBufferCount(), m_curMaxLatency, m_swapChainHasTearing, m_isExclusiveFs.load(std::memory_order_relaxed), m_hasWaitableLatency, IsVirtualGpu(), !IsVirtualGpu());
		}
	}
}

bool D3D11Presenter::WaitForGpuPaceSlot(uint32_t maxInFlight, bool yieldOnWork)
{
	if (maxInFlight < 1u) maxInFlight = 1u;
	if (maxInFlight > static_cast<uint32_t>(kGpuPaceSlots)) maxInFlight = static_cast<uint32_t>(kGpuPaceSlots);
	if (!m_ctx || m_gpuPaceIssuedSeq <= m_gpuPaceCompletedSeq)
		return true;
	if ((m_gpuPaceIssuedSeq - m_gpuPaceCompletedSeq) < static_cast<uint64_t>(maxInFlight))
		return true;

	const uint64_t waitSeq = m_gpuPaceIssuedSeq - static_cast<uint64_t>(maxInFlight);
	const uint32_t idx = static_cast<uint32_t>(waitSeq % static_cast<uint64_t>(kGpuPaceSlots));
	ID3D11Query *ev = m_gpuPaceEv[idx];
	if (!ev) {
		m_gpuPaceCompletedSeq = waitSeq + 1ull;
		return true;
	}

	// Fast-path: check ONCE before calling QPC (0 QPC on immediate hit!).
	BOOL done = FALSE;
	HRESULT hr = m_ctx->GetData(ev, &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
	if ((hr == S_OK && done) || (hr != S_OK && hr != S_FALSE)) {
		m_gpuPaceCompletedSeq = waitSeq + 1ull;
		return true;
	}
	if (m_stop.load(std::memory_order_acquire) || (yieldOnWork && m_hasPendingWork.load(std::memory_order_acquire)))
		return false;

	LARGE_INTEGER t0{}, now{};
	QueryPerformanceCounter(&t0);
	const float rGpu        = m_gpuBoundState.active ? 0.0f : m_repGpuMs.load(std::memory_order_relaxed);
	const float effGpu      = (rGpu > 0.0f) ? rGpu : m_lastGpuMs;
	const bool hasCefGpu    = SentinelEnv().hasAmazing || SentinelEnv().hasArizona;
	const int64_t safetyLimit = GpuPaceDepthPolicy::WaitBudgetQpc(
		yieldOnWork, effGpu, SwapBufferCount(), m_qpcFreq, m_framePaceWaitQpc);
	if (safetyLimit == 0) return false;
	auto recordSpinWait = [&](bool haveNow) {
		if (!haveNow) QueryPerformanceCounter(&now);
		if (now.QuadPart > t0.QuadPart) {
			const int64_t dq = now.QuadPart - t0.QuadPart;
			m_framePaceWaitQpc += dq;
		}
	};
	const bool gpuBound     = hasCefGpu || (effGpu <= 0.0f || effGpu >= 1.2f);
	const int64_t parkAfter = (std::max)(1LL, hasCefGpu ? (m_qpcFreq / 4000LL) : ((m_qpcFreq * 4LL) / 10000LL));
	const uint32_t maxParks = (maxInFlight <= 1u && effGpu > 0.0f && effGpu < 1.5f) ? 1u : (hasCefGpu ? 8u : 2u);
	uint32_t parkCount = 0u, staleWakeTries = 0u, spins = 0u;
	bool kickedFlush = false;
	for (;;) {
		// Back off between GetData calls so RenderThread doesn't hammer d3d11/nvwgf2um every 10ns.
		const uint32_t pauses = (spins < 8u) ? 8u : ((spins < 32u) ? 32u : 64u);
		for (uint32_t p = 0; p < pauses; ++p) YieldProcessor();
		done = FALSE;
		hr = m_ctx->GetData(ev, &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
		if (hr == S_OK) { if (done) { recordSpinWait(false); m_gpuPaceCompletedSeq = waitSeq + 1ull; return true; } }
		else if (hr != S_FALSE)     { recordSpinWait(false); m_gpuPaceCompletedSeq = waitSeq + 1ull; return true; }
		if (m_stop.load(std::memory_order_acquire) || (yieldOnWork && m_hasPendingWork.load(std::memory_order_acquire))) {
			recordSpinWait(false); return false;
		}
		++spins;
		if (hasCefGpu ? (spins >= 8u && (spins & 7u) == 0u) : (spins >= 32u && (spins & 15u) == 0u)) SwitchToThread();
		if ((spins & 31u) == 0u) {
			QueryPerformanceCounter(&now);
			const int64_t elapsed = now.QuadPart - t0.QuadPart;
			if (elapsed >= safetyLimit) { recordSpinWait(true); return false; }
			const int64_t elapsedUs = (elapsed * 1000000LL) / (std::max)(1LL, m_qpcFreq);
			const int64_t remUs     = (effGpu > 0.0f) ? (static_cast<int64_t>(effGpu * 1000.0f) - elapsedUs) : 1000LL;
			if (gpuBound && parkCount < maxParks && elapsed >= parkAfter && (hasCefGpu || effGpu <= 0.0f || remUs > 450LL)) {
				DWORD wr = WAIT_TIMEOUT;
				if (m_paceTimer) {
					const int64_t capUs = (maxInFlight >= 2u && effGpu > 0.0f && effGpu < 5.0f) ? 250LL : 500LL;
					const int64_t pkUs  = (effGpu <= 0.0f) ? 500LL : (std::min)(capUs, (std::max)(150LL, (remUs > 450LL) ? (remUs - 300LL) : 150LL));
					LARGE_INTEGER due{}; due.QuadPart = -pkUs * 10LL;
					SetWaitableTimer(m_paceTimer, &due, 0, nullptr, nullptr, FALSE);
					if (yieldOnWork && m_evWake) { HANDLE hs[2] = { m_evWake, m_paceTimer }; wr = WaitForMultipleObjects(2, hs, FALSE, 2); }
					else                           { WaitForSingleObject(m_paceTimer, 2); }
				} else if (m_evWake) { wr = WaitForSingleObject(m_evWake, 1); }
				if (wr == WAIT_OBJECT_0) {
					if (m_stop.load(std::memory_order_acquire) || (yieldOnWork && m_hasPendingWork.load(std::memory_order_acquire))) {
						recordSpinWait(false); return false;
					}
					if (++staleWakeTries >= 2u) ++parkCount;
				} else { ++parkCount; }
			} else if (elapsed >= (m_qpcFreq * 2LL) / 1000LL) {
				if (!kickedFlush) { kickedFlush = true; m_ctx->Flush(); }
				// Never busy-spin 100% CPU for 30+ ms when GPU/CEF is stalled: yield cleanly in 1 ms slices.
				if (yieldOnWork && m_evWake) {
					if (WaitForSingleObject(m_evWake, 1) == WAIT_OBJECT_0 &&
					    (m_stop.load(std::memory_order_acquire) || m_hasPendingWork.load(std::memory_order_acquire))) {
						recordSpinWait(false); return false;
					}
				} else {
					Sleep(1);
				}
			}
		}
	}
}

bool D3D11Presenter::ExecuteDecoupledReplay(bool sleepIfIdle, bool awaitingShader)
{
	if (m_replaySlot < 0 || !m_replayColorSrv || !m_replayMainRtv) {
		DebugSessionRecordReplaySkip(0u);
		return false;
	}

	const uint32_t cap = GetMaxFps();
	// The queue can change during an upload slice and even a successful GPU pace poll.
	auto shouldYield = [&] {
		if (m_stop.load(std::memory_order_acquire) || IsDeviceRemoved()) return true;
		if (awaitingShader || !m_hasPendingWork.load(std::memory_order_acquire)) return false;
		// Idle replay yields to any work. During streaming, keep displaying frames
		// unless a synchronous request has arrived since we dequeued the current batch.
		if (sleepIfIdle || !TryAcquireSRWLockShared(&m_queueLock)) return true;
		const bool sync = m_syncFn != nullptr;
		ReleaseSRWLockShared(&m_queueLock);
		return sync;
	};
	if (shouldYield()) {
		DebugSessionRecordReplaySkip(7u);
		return false;
	}
	const bool isFirstRep = (m_replayExecForSim == 0u);
	const float steadyTotMs = (m_localEmaRepTotMs > 0.1f) ? m_localEmaRepTotMs : (m_localEmaRepMs + ((m_localEmaPresMs > 0.1f) ? m_localEmaPresMs : 0.80f));
	const float repEmaMs = (isFirstRep && m_localEmaRep1Ms > steadyTotMs)
		? (m_localEmaRepMs + (m_localEmaRep1Ms - steadyTotMs)) : m_localEmaRepMs;
	const int64_t repLeadQpc = (repEmaMs > 0.02f)
		? static_cast<int64_t>(static_cast<double>((std::min)(repEmaMs, 4.0f)) * static_cast<double>(m_qpcFreq) / 1000.0) : 0LL;

	// A cancelled Replay must not consume the slot or advance the camera clock.
	PresentSchedule replaySchedule = m_presentSchedule;
	replaySchedule.SetCap(cap);
	if (cap > 0u) {
		m_presPaceDelayMs = 0.0f;
		// Wake repLeadQpc before nextPresentQpc so Replay finishes and Presents on the exact same
		// phase grid as NEW_SIM (eliminating alternating 3.9/7.2 ms NEW_SIM vs REP#1 judder).
		if (!WaitForPresentSlot(replaySchedule, !awaitingShader, sleepIfIdle, repLeadQpc)) {
			DebugSessionRecordReplaySkip(1u);
			return false;
		}
		if (sleepIfIdle) {
			const float fps = m_measuredRenderFps.load(std::memory_order_relaxed);
			if (!ShouldBypassGpuPaceQuery(cap, fps) && !WaitForGpuPaceSlot(ComputeGpuPaceDepth(cap, fps), !awaitingShader)) {
				DebugSessionRecordReplaySkip(3u);
				return false;
			}
		}
	} else {
		// Adaptive GPU pipeline depth BEFORE pre-Present delay so GPU fence wait time is credited
		// against m_presPaceDelayMs (eliminates 80 FPS double-pacing on Optimus/CEF laptops, #155).
		if (sleepIfIdle) {
			const float fps = m_measuredRenderFps.load(std::memory_order_relaxed);
			if (!ShouldBypassGpuPaceQuery(cap, fps) && !WaitForGpuPaceSlot(ComputeGpuPaceDepth(cap, fps), !awaitingShader)) {
				DebugSessionRecordReplaySkip(3u);
				return false;
			}
		}
		if (sleepIfIdle && !awaitingShader && m_presPaceDelayMs >= 0.30f && m_lastPresentQpc > 0 && m_paceTimer) {
			// Pre-render Present-cadence sleep on Optimus/Present-bound GPUs: wakes immediately on NEW_SIM,
			// keeps RawInput camera fresh (<0.5ms before Present), and avoids blocking inside Present().
			LARGE_INTEGER nowP{};
			QueryPerformanceCounter(&nowP);
			const int64_t targetQpc = m_lastPresentQpc + static_cast<int64_t>(static_cast<double>(m_presPaceDelayMs) * static_cast<double>(m_qpcFreq) / 1000.0);
			const int64_t remQpc = targetQpc - nowP.QuadPart;
			if (remQpc > (m_qpcFreq * 3LL) / 10000LL) {
				const int64_t wait100ns = (remQpc * 10000000LL) / m_qpcFreq;
				LARGE_INTEGER due{}; due.QuadPart = -wait100ns;
				SetWaitableTimer(m_paceTimer, &due, 0, nullptr, nullptr, FALSE);
				HANDLE hs[2] = { m_evWake, m_paceTimer };
				if (WaitForMultipleObjects(2, hs, FALSE, 8) == WAIT_OBJECT_0 ||
				    m_hasPendingWork.load(std::memory_order_acquire) || m_stop.load(std::memory_order_acquire)) {
					m_presPaceDelayMs *= 0.5f;
					DebugSessionRecordReplaySkip(2u);
					return false;
				}
			}
		}
	}
	LARGE_INTEGER now{};
	QueryPerformanceCounter(&now);
	replaySchedule.lastEvalQpc = replaySchedule.ClampEvalQpc(now.QuadPart + repLeadQpc, m_qpcFreq);

	D3DMATRIX liveView{};
	float subTickAlpha = 1.0f, projScale = 1.0f, radarDYaw = 0.0f;
	if (sleepIfIdle && shouldYield()) {
		DebugSessionRecordReplaySkip(7u);
		return false;
	}
	const auto liveFn = m_liveViewFn.load(std::memory_order_acquire);
	if (g_cfg.cameraInterp && liveFn && m_replaySlot >= 0)
		mc::retained::BeginRtLocalLivePoseFrame(replaySchedule.lastEvalQpc, m_cmdBufs[m_replaySlot].FrameSeq());
	const bool hasLive = g_cfg.cameraInterp && liveFn &&
	                     liveFn(liveView, subTickAlpha, projScale, radarDYaw, replaySchedule.lastEvalQpc, m_replayFrameId);
	if (!hasLive) {
		DebugSessionRecordReplaySkip(4u);
		if (sleepIfIdle) WaitForSingleObject(m_evWake, 8);
		return false;
	}
	// A blocking readback or device loss can arrive while sampling the camera.
	if (shouldYield()) {
		DebugSessionRecordReplaySkip(7u);
		return false;
	}
	m_presentSchedule = replaySchedule;
	DebugSessionRecordReplaySkip(6u);
	const bool doRepDiag = (++m_repDiagTick % GpuPaceDepthPolicy::kReplaySampleInterval) == 0u;
	bool doRepTs = false;
	if (doRepDiag) {
		PollReplayGpuTimer();
		if (m_ctx && m_swapChain && m_bbRtv && !m_repTsIssued[m_repTsWriteIdx] &&
		    m_repTsDisjoint[m_repTsWriteIdx] && m_repTsStart[m_repTsWriteIdx] && m_repTsEnd[m_repTsWriteIdx]) {
			m_repTsFrameId[m_repTsWriteIdx] = m_lastFrameId;
			m_ctx->Begin(m_repTsDisjoint[m_repTsWriteIdx]);
			m_ctx->End(m_repTsStart[m_repTsWriteIdx]);
			doRepTs = true;
		}
	}
	const bool tryDirectBb = !NeedsShaderGamma() && m_replayMatchSwap && m_bbRtv && m_bbTex;
	if (tryDirectBb && IsVirtualGpu() && m_ctx1)
		m_ctx1->DiscardView(m_bbRtv);
	const bool onBb = m_exec.Execute(m_cmdBufs[m_replaySlot], true, &liveView,
	                                 m_replayMainRtv, tryDirectBb ? m_bbRtv : nullptr,
	                                 tryDirectBb ? m_bbTex : nullptr, subTickAlpha, false, projScale, radarDYaw);
	LARGE_INTEGER tr1{};
	QueryPerformanceCounter(&tr1);
	const float repMs = static_cast<float>(static_cast<double>(tr1.QuadPart - now.QuadPart) * m_qpcToMs);
	m_lastRepExecMs = repMs;
	if (!isFirstRep)
		m_localEmaRepMs  = (m_localEmaRepMs <= 0.0f)  ? repMs : (m_localEmaRepMs  * 0.9f + repMs * 0.1f);
	++m_replayExecForSim;
	++m_localReplayBatch;
	if ((++m_emaFlushCounter & 63u) == 0u) {
		m_replayCount.fetch_add(m_localReplayBatch, std::memory_order_relaxed);
		m_localReplayBatch = 0u;
		m_emaRepExecMs.store(m_localEmaRepMs, std::memory_order_relaxed);
		if (m_localWsdBatch > 0u) {
			m_wsdCount.fetch_add(m_localWsdBatch, std::memory_order_relaxed);
			m_localWsdBatch = 0u;
		}
	}
	const int64_t prevPresQpc = m_lastPresentQpc;
	PresentBackbuffer(onBb ? nullptr : m_replayColorSrv, true, doRepTs);
	if (m_lastPresentQpc != prevPresQpc && m_lastPresentQpc > now.QuadPart) {
		const float totMs = (std::min)(static_cast<float>(static_cast<double>(m_lastPresentQpc - now.QuadPart) * m_qpcToMs), 12.0f);
		if (isFirstRep) m_localEmaRep1Ms   = (m_localEmaRep1Ms   <= 0.0f) ? totMs : (m_localEmaRep1Ms   * 0.8f + totMs * 0.2f);
		else            m_localEmaRepTotMs = (m_localEmaRepTotMs <= 0.0f) ? totMs : (m_localEmaRepTotMs * 0.9f + totMs * 0.1f);
	}
	return true;
}

HRESULT D3D11Presenter::PresentSwapChain(UINT flags, bool fromReplay, bool recordPace, float &outPresMs, int64_t &outEndQpc)
{
	outPresMs = 0.0f;
	outEndQpc = 0;
	if (!m_swapChain)
		return E_FAIL;

	const bool bypassPace = fromReplay &&
	                        ShouldBypassGpuPaceQuery(GetMaxFps(), m_measuredRenderFps.load(std::memory_order_relaxed));
	bool paceRecorded = false;
	if (recordPace && !bypassPace && m_ctx) {
		const uint32_t paceSlot = static_cast<uint32_t>(m_gpuPaceIssuedSeq % static_cast<uint64_t>(kGpuPaceSlots));
		if (m_gpuPaceEv[paceSlot]) {
			// End(EVENT) right before Present() so Present() flushes the fence with zero extra Flush() calls.
			m_ctx->End(m_gpuPaceEv[paceSlot]);
			++m_gpuPaceIssuedSeq;
			paceRecorded = true;
		}
	}

	const bool isFsPres = m_isExclusiveFs.load(std::memory_order_acquire);
	UINT syncInt = (isFsPres && !g_cfg.allowTearing) ? 1u : 0u;
	bool retried = false;
	LARGE_INTEGER tp0{}, tp1{};
	QueryPerformanceCounter(&tp0);
	m_inPresent.store(true, std::memory_order_release);
	HRESULT hr = m_swapChain->Present(syncInt, flags);
	if (hr == DXGI_ERROR_INVALID_CALL) {
		const bool isFs = m_isExclusiveFs.load(std::memory_order_acquire);
		if (isFs || flags == 0u) m_fseSyncDue.store(true, std::memory_order_release);
		if (flags & DXGI_PRESENT_ALLOW_TEARING) ArmNoTearWindow();
		Diag().dxgiErr.fetch_add(1u, std::memory_order_relaxed);
		static uint32_t s_presWarn = 0u;
		if (s_presWarn < 8u) {
			++s_presWarn;
			LogWarn("D3D11Presenter: Present(flags=0x%X) INVALID_CALL%s",
			        flags, (flags != 0u) ? " -> fallback Present(0,0)" : " -> sync FSE");
		}
		if (flags != 0u) {
			// The rejected flags must not be attributed to the fallback frame.
			flags = syncInt = 0u;
			retried = true;
			hr = m_swapChain->Present(syncInt, flags);
			if (hr == DXGI_ERROR_INVALID_CALL)
				m_fseSyncDue.store(true, std::memory_order_release);
		}
	}
	if (m_isExclusiveFs.load(std::memory_order_acquire)) {
		if (hr == DXGI_STATUS_OCCLUDED) {
			BOOL actualFs = FALSE;
			if (m_cachedFocused && SUCCEEDED(m_swapChain->GetFullscreenState(&actualFs, nullptr)) && !actualFs) {
				m_isExclusiveFs.store(false, std::memory_order_release);
				ArmNoTearWindow();
				m_fseExternalDrop.store(true, std::memory_order_release);
				m_fseOverlayActive.store(true, std::memory_order_release);
			}
			m_fseSyncDue.store(true, std::memory_order_release);
		} else if (!m_fseSyncDue.load(std::memory_order_relaxed)) {
			const uint64_t nowMs = GetTickCount64();
			if (nowMs - m_rtFsePollMs >= 500ull) {
				m_rtFsePollMs = nowMs;
				BOOL actualFs = FALSE;
				if (SUCCEEDED(m_swapChain->GetFullscreenState(&actualFs, nullptr)) && !actualFs) {
					if (m_cachedFocused) {
						m_isExclusiveFs.store(false, std::memory_order_release);
						ArmNoTearWindow();
						m_fseExternalDrop.store(true, std::memory_order_release);
						m_fseOverlayActive.store(true, std::memory_order_release);
					}
					m_fseSyncDue.store(true, std::memory_order_release);
				}
			}
		}
	}
	m_inPresent.store(false, std::memory_order_release);
	QueryPerformanceCounter(&tp1);
	outEndQpc = tp1.QuadPart;
	outPresMs = static_cast<float>(static_cast<double>(tp1.QuadPart - tp0.QuadPart) * m_qpcToMs);
	m_presentFps.RecordMode(hr, syncInt, (flags & DXGI_PRESENT_ALLOW_TEARING) != 0, retried);
	if (IsDebugSessionActive()) {
		const bool gAct = m_gammaState.IsActive();
		DebugSessionRecordPresentDetail(syncInt, flags, outPresMs, m_paceDepthState, gAct,
		                                m_gammaState.MidRed8Relaxed(), isFsPres, m_displayRefreshHz);
	}
	const bool hasCefPres = SentinelEnv().hasAmazing || SentinelEnv().hasArizona;
	const float rGpuPres = m_gpuBoundState.active ? 0.0f : m_repGpuMs.load(std::memory_order_relaxed);
	const float effGpuPres = (rGpuPres > 0.0f) ? rGpuPres : m_lastGpuMs;
	if (hasCefPres && fromReplay) {
		const float cefThresh    = GpuPaceDepthPolicy::CefPreemptPresThresholdMs(effGpuPres);
		const float severeThresh = (std::max)(8.0f, effGpuPres * 2.0f);
		if (outPresMs >= severeThresh) {
			m_cefPreemptStreak = 0u;
			m_paceDepthState = 1u; m_paceHoldFrames = 0u; m_wsdCooldownFrames = 128u;
		} else if (outPresMs >= cefThresh) {
			if (++m_cefPreemptStreak >= 3u) {
				m_cefPreemptStreak = 0u;
				m_paceDepthState = 1u; m_paceHoldFrames = 0u; m_wsdCooldownFrames = 128u;
			}
		} else {
			m_cefPreemptStreak = 0u;
		}
	}
	(void)paceRecorded;
	return hr;
}

void D3D11Presenter::PollGpuTimer()
{
	const uint32_t r = (m_tsWriteIdx + 1u) % kGpuQuerySlots;
	if (!m_tsIssued[r] || !m_tsDisjoint[r] || !m_tsStart[r] || !m_tsEnd[r]) return;
	D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disj{};
	if (m_ctx->GetData(m_tsDisjoint[r], &disj, sizeof(disj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
		return;
	uint64_t t0 = 0, t1 = 0;
	if (m_ctx->GetData(m_tsStart[r], &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
	    m_ctx->GetData(m_tsEnd[r],   &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
		if (!disj.Disjoint && disj.Frequency > 0 && t1 >= t0) {
			const float ms = static_cast<float>(static_cast<double>(t1 - t0) * 1000.0 /
			                                    static_cast<double>(disj.Frequency));
			m_lastGpuMs = (m_lastGpuMs <= 0.0f) ? ms : (m_lastGpuMs * 0.85f + ms * 0.15f);
			m_exec.UpdateAdaptiveAniso(m_lastGpuMs);
		}
		m_tsIssued[r] = false;
	}
}

void D3D11Presenter::PollReplayGpuTimer()
{
	const uint32_t r = GpuPaceDepthPolicy::ReplayReadSlot(m_repTsWriteIdx, m_repTsIssued);
	if (!m_repTsIssued[r] || !m_repTsDisjoint[r] || !m_repTsStart[r] || !m_repTsEnd[r])
		return;
	D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disj{};
	if (m_ctx->GetData(m_repTsDisjoint[r], &disj, sizeof(disj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
		return;
	uint64_t t0 = 0, t1 = 0;
	if (m_ctx->GetData(m_repTsStart[r], &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
	    m_ctx->GetData(m_repTsEnd[r],   &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
		if (!disj.Disjoint && disj.Frequency > 0 && t1 >= t0) {
			const float ms = static_cast<float>(static_cast<double>(t1 - t0) * 1000.0 /
			                                    static_cast<double>(disj.Frequency));
			if (GpuPaceDepthPolicy::RecentReplayMs(m_lastFrameId, m_repTsFrameId[r], ms) > 0.0f) {
				const float prev = m_repGpuMs.load(std::memory_order_relaxed);
				m_repGpuFrameId = m_repTsFrameId[r];
				m_repGpuMs.store((prev <= 0.0f) ? ms : (prev * 0.85f + ms * 0.15f),
				                 std::memory_order_relaxed);
			}
		}
		m_repTsIssued[r] = false;
	}
}

void D3D11Presenter::GetReplayDiagStats(ReplayDiagStats &out)
{
	out = ReplayDiagStats{};
	m_exec.GetLastReplayExecDiag(out);
	out.repGpuMs  = m_repGpuMs.load(std::memory_order_relaxed);
	out.avgWaitMs = m_avgWaitMs.load(std::memory_order_relaxed);
	out.wsdCount  = m_wsdCount.exchange(0u, std::memory_order_relaxed);
}

void D3D11Presenter::UpdateRenderFps(float frameExecMs, float presMs, int64_t nowQpc, bool fromReplay, HRESULT result)
{
	if (nowQpc <= 0) {
		LARGE_INTEGER li{};
		QueryPerformanceCounter(&li);
		nowQpc = li.QuadPart;
	}
	const bool windowElapsed = (m_fpsWindowQpc > 0) && ((nowQpc - m_fpsWindowQpc) >= (m_qpcFreq / 2LL));
	if (m_presentFps.IsFirstSubmission(result)) {
		RecordLifecycle(LifecycleEvent::PresentFirst, m_swapW, m_swapH);
		LogInfo("First frame presented (%ux%u, DXGI accepted, frame=%llu, replay=%d)",
		        m_swapW, m_swapH, static_cast<unsigned long long>(m_lastFrameId), fromReplay);
	}
	const int64_t submittedInterval = m_presentFps.Record(result, nowQpc);
	// Both ends must be visible. Alt-Tab time can span a short pause with no submitted frames.
	const uint32_t focusSeq = m_focusState.transitionSeq.load(std::memory_order_acquire);
	if (focusSeq != m_lowFocusSeq) {
		m_lowFocusSeq = focusSeq;
		m_prevSubmittedFocused = false;
		m_frameTimes.Reset();
	}
	const bool wasFocused = m_prevSubmittedFocused;
	if (!m_cachedFocused || result == DXGI_STATUS_OCCLUDED || (windowElapsed && !m_presentFps.submitted)) {
		m_frameTimes.Reset();
		m_prevSubmittedFocused = false;
	} else if (IsSubmittedPresent(result)) {
		m_prevSubmittedFocused = true;
	}
	if (submittedInterval > 0) {
		const float dtMs = static_cast<float>(static_cast<double>(submittedInterval) * m_qpcToMs);
		m_frameTimes.Record(dtMs, wasFocused && m_cachedFocused);
		if (dtMs > 0.01f && dtMs < 500.0f) {
			if (m_cachedFocused) {
				const uint32_t t = static_cast<uint32_t>(dtMs * 10.0f);
				uint32_t prev = m_maxDtTenthMs.load(std::memory_order_relaxed);
				while (t > prev && !m_maxDtTenthMs.compare_exchange_weak(prev, t, std::memory_order_relaxed)) {}
			}
		}
		if (IsDebugSessionActive()) {
			const float gMs = fromReplay ? m_repGpuMs.load(std::memory_order_relaxed) : m_lastGpuMs;
			DebugSessionRecordRenderFrame(fromReplay, dtMs, frameExecMs, presMs, gMs, false, m_lastCmdBytes,
			                              {m_lastFrameId, static_cast<float>(m_framePaceWaitQpc * m_qpcToMs),
			                               wasFocused && m_cachedFocused});
			DebugDeepRecordPresent({ !fromReplay, m_presentSchedule.lastEvalQpc, nowQpc, frameExecMs, presMs, gMs });
		}
		if (!fromReplay || dtMs >= 4.0f || windowElapsed) {
			const auto &dg = Diag();
			const uint32_t curRb   = dg.readbackCnt.load(std::memory_order_relaxed);
			const uint32_t curFull = dg.dynFullUploads.load(std::memory_order_relaxed);
			const uint32_t curNoow = dg.dynNoOverwrite.load(std::memory_order_relaxed);
			const uint32_t curFnt  = dg.fontReal.load(std::memory_order_relaxed);
			const float simMs = TelemetryGetSimMs();
			HitchFrameSample hs{};
			hs.frameId  = m_lastFrameId;
			hs.dtMs     = dtMs;
			hs.execMs   = frameExecMs;
			hs.presMs   = presMs;
			hs.simMs    = simMs;
			hs.cmdBytes = m_lastCmdBytes;
			hs.dRb      = curRb   - m_prevHitchRb;
			hs.dFull    = curFull - m_prevHitchFull;
			hs.dNoow    = curNoow - m_prevHitchNoow;
			hs.dFnt     = curFnt  - m_prevHitchFnt;
			m_prevHitchRb   = curRb;
			m_prevHitchFull = curFull;
			m_prevHitchNoow = curNoow;
			m_prevHitchFnt  = curFnt;
			if (m_cachedFocused && IsRenderSpike(dtMs, GetMaxFps())) {
				const uint64_t nowMs = GetTickCount64();
				if (nowMs - m_lastRtSpikeLogMs >= 250ull) {
					m_lastRtSpikeLogMs = nowMs;
					LogInfo("RT_SPIKE: dt=%.1fms exec=%.1fms pres=%.1fms sim=%.1fms dRB=%u dFull=%u cmd=%uKB paceWait=%.2fms",
					        dtMs, frameExecMs, presMs, simMs, hs.dRb, hs.dFull, hs.cmdBytes / 1024u,
					        static_cast<double>(m_framePaceWaitQpc) * m_qpcToMs);
				}
			}
			IssueReportRecordFrameTiming(hs, m_cachedFocused);
		}
	}
	const float framePaceMs = static_cast<float>(static_cast<double>(m_framePaceWaitQpc) * m_qpcToMs);
	m_localWaitQpcSum += m_framePaceWaitQpc;
	m_framePaceWaitQpc = 0LL;
	m_localEmaPaceWaitMs = (m_localEmaPaceWaitMs <= 0.0f) ? framePaceMs : (m_localEmaPaceWaitMs * 0.9f + framePaceMs * 0.1f);
	m_lastPresentQpc = nowQpc;
	if (m_fpsWindowQpc == 0) {
		m_fpsWindowQpc = nowQpc;
		return;
	}
	if (windowElapsed) {
		const int64_t elapsed = nowQpc - m_fpsWindowQpc;
		const float fps = static_cast<float>(static_cast<double>(m_presentFps.submitted) * static_cast<double>(m_qpcFreq) /
		                                     static_cast<double>(elapsed));
		m_measuredRenderFps.store(fps, std::memory_order_relaxed);
		// Sim and Replay both wait on the fence. A window can contain zero Replay frames.
		m_avgWaitMs.store(GpuPaceDepthPolicy::AverageWaitMs(m_localWaitQpcSum, m_qpcToMs, m_presentFps.attempts),
		                  std::memory_order_relaxed);
		m_localWaitQpcSum = 0LL;
		if (m_localPresentBatch > 0u) {
			m_presentCount.fetch_add(m_localPresentBatch, std::memory_order_relaxed);
			m_localPresentBatch = 0u;
		}
		if (m_localReplayBatch > 0u) {
			m_replayCount.fetch_add(m_localReplayBatch, std::memory_order_relaxed);
			m_localReplayBatch = 0u;
		}
		if (m_localWsdBatch > 0u) {
			m_wsdCount.fetch_add(m_localWsdBatch, std::memory_order_relaxed);
			m_localWsdBatch = 0u;
		}
		m_emaPresentMs.store(m_localEmaPresMs, std::memory_order_relaxed);
		m_emaRepExecMs.store(m_localEmaRepMs, std::memory_order_relaxed);
		m_frameTimes.Read(m_fps1PctLow, m_fps01PctLow);
		const uint32_t curCap = GetMaxFps();
		TelemetrySetRenderMetrics(fps, m_fps1PctLow, m_fps01PctLow, frameExecMs, m_lastGpuMs);
		UpdateDynamicMaxFrameLatency(curCap, fps);
		if (m_vsyncResetReq.exchange(false, std::memory_order_acq_rel))
			m_vsyncRecover.ResetOnFocusOrReset();
		VsyncLockSample vs{};
		vs.nowMs          = GetTickCount64();
		vs.monHz          = m_displayRefreshHz;
		vs.capFps         = curCap;
		vs.effCfgSimHz    = (g_cfg.cameraInterp || (curCap > 0u && g_cfg.simHz > curCap)) ? g_cfg.simHz : 0u;
		vs.renderFps      = fps;
		vs.emaPresMs      = m_localEmaPresMs;
		vs.emaPaceWaitMs  = m_localEmaPaceWaitMs;
		vs.lastGpuMs      = m_lastGpuMs;
		vs.focused        = m_cachedFocused;
		vs.allowTearing   = g_cfg.allowTearing;
		vs.swapHasTearing = m_swapChainHasTearing;
		vs.isUserWindowed = m_userWindowed.load(std::memory_order_relaxed);
		vs.isVirtualGpu          = IsVirtualGpu() || m_legacySwapChain || SentinelLevel() <= DegradeLevel::kL2Passthrough;
		vs.cameraInterp          = g_cfg.cameraInterp;
		vs.externalOverlayActive = m_fseOverlayActive.load(std::memory_order_acquire) || m_fseExternalDrop.load(std::memory_order_acquire);
		const VsyncRecoverAction vAct = m_vsyncRecover.Evaluate(vs);
		if (vAct != VsyncRecoverAction::kNone) {
			LogInfo("D3D11Presenter: last FPS window cap=%u accepted=%u sync1=%u tearOn=%u fallback=%u depth=%u",
			        curCap, m_presentFps.submitted, m_presentFps.synced, m_presentFps.tearing,
			        m_presentFps.retried, static_cast<unsigned>(m_paceDepthState));
		}
		if (vAct == VsyncRecoverAction::kRefreshSwapChain) {
			m_vsyncRecoverReq.store(1u, std::memory_order_release);
			m_fseSyncDue.store(true, std::memory_order_release);
			LogWarn("D3D11Presenter: sustained %u Hz VSync lock detected (FPS=%.1f Pres=%.1fms PaceWait=%.1fms Gpu=%.1fms fse=%d) -> refreshing swapchain (stage 1)",
			        m_displayRefreshHz, fps, m_localEmaPresMs, m_localEmaPaceWaitMs, m_lastGpuMs, m_isExclusiveFs.load(std::memory_order_relaxed) ? 1 : 0);
		} else if (vAct == VsyncRecoverAction::kRecreateSwapChain) {
			m_vsyncRecoverReq.store(2u, std::memory_order_release);
			m_fseSyncDue.store(true, std::memory_order_release);
			LogWarn("D3D11Presenter: sustained %u Hz VSync lock persisted (FPS=%.1f Pres=%.1fms PaceWait=%.1fms Gpu=%.1fms) -> recreating swapchain (stage 2)",
			        m_displayRefreshHz, fps, m_localEmaPresMs, m_localEmaPaceWaitMs, m_lastGpuMs);
		} else if (vAct == VsyncRecoverAction::kExhausted) {
			LogWarn("D3D11Presenter: %u Hz VSync lock persisted after swapchain recovery -> halting retries", m_displayRefreshHz);
		}
		m_fpsWindowQpc = nowQpc;
		m_presentFps.ResetWindow();
	}
}

bool D3D11Presenter::WaitForPresentSlot(PresentSchedule &schedule, bool yieldOnWake, bool allowWait, int64_t leadQpc)
{
	if (schedule.capFps == 0u) return true;
	const int64_t minPeriod   = m_qpcFreq / static_cast<int64_t>(schedule.capFps);
	const int64_t clampedLead = ClampPresentLeadQpc(leadQpc, minPeriod);
	const int64_t spinMargin  = m_qpcFreq / 2000LL; // 0.5 ms spin tail for microsecond pacing

	for (;;) {
		LARGE_INTEGER now{};
		QueryPerformanceCounter(&now);
		const int64_t effNow = now.QuadPart + clampedLead;
		if (schedule.TryAdvance(effNow, minPeriod)) return true;
		// Work interleaved with texture uploads or a synchronous Map must never wait for a frame cap.
		if (!allowWait) return false;
		const int64_t rem = schedule.nextQpc - effNow;
		if (rem > spinMargin && m_paceTimer) {
			const int64_t wait100ns = ((rem - spinMargin) * 10000000LL) / m_qpcFreq;
			if (wait100ns > 1000LL) {
				LARGE_INTEGER due{};
				due.QuadPart = -wait100ns;
				SetWaitableTimer(m_paceTimer, &due, 0, nullptr, nullptr, FALSE);
				if (yieldOnWake) {
					HANDLE hs[2] = { m_evWake, m_paceTimer };
					if (WaitForMultipleObjects(2, hs, FALSE, 20) == WAIT_OBJECT_0)
						return false; // New Sim frame arrived -> yield Replay slot immediately.
				} else {
					WaitForSingleObject(m_paceTimer, 20);
				}
				continue;
			}
		} else if (rem > spinMargin) {
			const int64_t remMs = (rem * 1000LL) / m_qpcFreq;
			if (remMs >= 2LL) {
				if (yieldOnWake) {
					if (WaitForSingleObject(m_evWake, static_cast<DWORD>(remMs - 1LL)) == WAIT_OBJECT_0)
						return false;
				} else {
					Sleep(static_cast<DWORD>(remMs - 1LL));
				}
				continue;
			}
		}
		if (yieldOnWake && (m_hasPendingWork.load(std::memory_order_acquire) || m_stop.load(std::memory_order_acquire)))
			return false;
		YieldProcessor();
	}
}

bool D3D11Presenter::EnqueueStaticTexUpload(D11Surface9 *owner, ID3D11Texture2D *tex, uint32_t subres,
                                            uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                            const void *data, uint32_t rowPitch, uint32_t bytes, bool isBC)
{
	constexpr size_t kMaxStaticUpQueueBytes = 48u * 1024u * 1024u;
	if (!m_thread || !owner || !tex || !data || bytes == 0 || bytes > 16u * 1024u * 1024u)
		return false;
	if (m_staticUpBytes.load(std::memory_order_relaxed) + bytes > kMaxStaticUpQueueBytes)
		return false;
	const auto *srcBytes = static_cast<const uint8_t *>(data);
	const auto &cb = owner->CpuBuf();
	uint8_t *bufPtr = nullptr; RawByteBuf::SharedBlock *sharedBlk = nullptr; bool ownsData = true;
	if (!cb.empty() && srcBytes >= cb.data() && srcBytes + bytes <= cb.data() + cb.size()) {
		if ((sharedBlk = owner->CpuBuf().retainShare()) != nullptr) {
			bufPtr = const_cast<uint8_t *>(srcBytes); ownsData = false; owner->AddInflightUpload();
		}
	}
	if (!sharedBlk) {
		bufPtr = new (std::nothrow) uint8_t[bytes];
		if (!bufPtr) return false;
		memcpy(bufPtr, data, bytes);
	}
	owner->AddRefPrivate();
	StaticTexUpload op{ owner, tex, bufPtr, sharedBlk, subres, x, y, w, h, rowPitch, bytes, isBC, ownsData };
	AcquireSRWLockExclusive(&m_staticUpLock);
	PushStaticUploadLocked(op);
	m_staticUpBytes.fetch_add(bytes, std::memory_order_relaxed);
	m_hasStaticUploads.store(true, std::memory_order_release);
	ReleaseSRWLockExclusive(&m_staticUpLock);
	SetEvent(m_evWake);
	return true;
}

bool D3D11Presenter::EnqueueStaticTexUploadConverted(D11Surface9 *owner, ID3D11Texture2D *tex, uint32_t subres,
                                                     D3DFORMAT srcFmt, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                                     const uint8_t *src, int srcPitch)
{
	constexpr size_t kMaxStaticUpQueueBytes = 48u * 1024u * 1024u;
	const uint32_t rowPitch = w * UploadTexelBytes(srcFmt);
	const uint32_t bytes    = rowPitch * h;
	if (!m_thread || !owner || !tex || !src || bytes == 0 || bytes > 16u * 1024u * 1024u)
		return false;
	if (m_staticUpBytes.load(std::memory_order_relaxed) + bytes > kMaxStaticUpQueueBytes)
		return false;
	auto *copy = new (std::nothrow) uint8_t[bytes];
	if (!copy)
		return false;
	ConvertForUpload(srcFmt, src, srcPitch, copy, static_cast<int>(rowPitch), w, h);
	owner->AddRefPrivate();
	StaticTexUpload op{ owner, tex, copy, nullptr, subres, x, y, w, h, rowPitch, bytes, false, true };
	AcquireSRWLockExclusive(&m_staticUpLock);
	PushStaticUploadLocked(op);
	m_staticUpBytes.fetch_add(bytes, std::memory_order_relaxed);
	m_hasStaticUploads.store(true, std::memory_order_release);
	ReleaseSRWLockExclusive(&m_staticUpLock);
	SetEvent(m_evWake);
	return true;
}

void D3D11Presenter::DrainStaticTexUploads(int64_t budgetQpc, bool interleaveReplay)
{
	if (!m_hasStaticUploads.load(std::memory_order_acquire))
		return;
	LARGE_INTEGER t0{}, now{};
	if (budgetQpc > 0)
		QueryPerformanceCounter(&t0);

	for (;;) {
		StaticTexUpload op{};
		AcquireSRWLockExclusive(&m_staticUpLock);
		if (!PopStaticUploadLocked(op)) {
			m_hasStaticUploads.store(false, std::memory_order_release);
			ReleaseSRWLockExclusive(&m_staticUpLock);
			return;
		}
		if (m_staticUpCount == 0u)
			m_hasStaticUploads.store(false, std::memory_order_release);
		ReleaseSRWLockExclusive(&m_staticUpLock);

		if (m_ctx && op.tex && op.data && op.w && op.h && !IsDeviceRemoved()) {
			if (op.isBC) {
				m_ctx->UpdateSubresource(op.tex, op.subres, nullptr, op.data, op.rowPitch, 0);
			} else {
				D3D11_BOX box{ op.x, op.y, 0, op.x + op.w, op.y + op.h, 1 };
				m_ctx->UpdateSubresource(op.tex, op.subres, &box, op.data, op.rowPitch, 0);
			}
		}
		if (op.ownsData) delete[] op.data;
		else { if (op.sharedBlk) op.sharedBlk->Release(); if (op.owner) op.owner->ReleaseInflightUpload(); }
		m_staticUpBytes.fetch_sub(op.bytes, std::memory_order_relaxed);
		if (op.owner) op.owner->ReleasePrivate();

		if (budgetQpc > 0) {
			if (m_stop.load(std::memory_order_acquire) || m_hasPendingWork.load(std::memory_order_acquire))
				return;
			QueryPerformanceCounter(&now);
			if (now.QuadPart - t0.QuadPart >= budgetQpc)
				return;
		} else if (interleaveReplay && m_replaySlot >= 0 && m_cachedFocused && g_cfg.decoupledTick &&
		           SentinelLevel() >= DegradeLevel::kL4UniversalUltra &&
		           !m_deviceRemoved.load(std::memory_order_acquire) && m_lastPresentQpc > 0) {
			// Even during full pre-frame drain of a large texture burst, keep presenting live Replay frames
			// every ~3 ms so the display never sees a 12-19 ms upload hitch.
			QueryPerformanceCounter(&now);
			if (now.QuadPart - m_lastPresentQpc >= (m_qpcFreq * 3LL) / 1000LL)
				ExecuteDecoupledReplay(false);
		}
	}
}

void D3D11Presenter::DiscardStaticTexUploads()
{
	std::vector<StaticTexUpload> local;
	size_t head = 0, count = 0;
	AcquireSRWLockExclusive(&m_staticUpLock);
	local.swap(m_staticUpBuf);
	head  = m_staticUpHead;
	count = m_staticUpCount;
	m_staticUpHead  = 0;
	m_staticUpCount = 0;
	m_hasStaticUploads.store(false, std::memory_order_release);
	m_staticUpBytes.store(0, std::memory_order_relaxed);
	ReleaseSRWLockExclusive(&m_staticUpLock);
	const size_t cap = local.size();
	for (size_t i = 0; i < count && cap > 0u; ++i) {
		auto &op = local[(head + i) % cap];
		if (op.ownsData) delete[] op.data;
		else { if (op.sharedBlk) op.sharedBlk->Release(); if (op.owner) op.owner->ReleaseInflightUpload(); }
		if (op.owner) op.owner->ReleasePrivate();
	}
}

void D3D11Presenter::PauseRenderTask(void *user, ID3D11Device *, ID3D11DeviceContext *)
{
	auto *s = static_cast<D3D11Presenter *>(user);
	s->ReleaseBackbuffer();
	SetEvent(s->m_evMainPaused);
	while (WaitForSingleObject(s->m_evMainResume, 250) == WAIT_TIMEOUT) {
		s->RenderHeartbeat();
		if (s->m_stop.load(std::memory_order_acquire))
			break;
	}
	// Recreation already supplies a fresh view. A failed flip transition must stay idle until replaced.
	if (!s->m_bbRtv && !s->m_needSwapRecreate.load(std::memory_order_acquire))
		s->AcquireBackbuffer();
}

bool D3D11Presenter::PauseForMainThreadSwapOp()
{
	if (!m_thread || !m_evMainPaused || !m_evMainResume || m_inSyncWait || m_inMainSwapOp.load(std::memory_order_acquire))
		return false;
	m_inSyncWait = true; m_inMainSwapOp.store(true, std::memory_order_release);
	ResetEvent(m_evMainPaused); ResetEvent(m_evMainResume); ResetEvent(m_evSyncDone);
	AcquireSRWLockExclusive(&m_queueLock);
	m_syncFn = &D3D11Presenter::PauseRenderTask; m_syncUser = this; m_syncPreserveReplay = false;
	m_hasPendingWork.store(true, std::memory_order_release);
	ReleaseSRWLockExclusive(&m_queueLock);
	SetEvent(m_evWake);
	WaitWithMsgPump(m_evMainPaused);
	if (m_stop.load(std::memory_order_acquire)) {
		SetEvent(m_evMainResume); m_inMainSwapOp.store(false, std::memory_order_release); m_inSyncWait = false;
		return false;
	}
	return true;
}

void D3D11Presenter::ResumeFromMainThreadSwapOp()
{
	SetEvent(m_evMainResume); WaitWithMsgPump(m_evSyncDone);
	m_inMainSwapOp.store(false, std::memory_order_release); m_inSyncWait = false;
}

void D3D11Presenter::FinishSwapResize(HRESULT hr, UINT width, UINT height)
{
	// Resize runs on RenderThread or while it is parked. The loss must be visible before it tries GetBuffer.
	if (SUCCEEDED(hr)) {
		m_swapW = width;
		m_swapH = height;
		ArmNoTearWindow();
		RecordLifecycle(LifecycleEvent::Resize, width, height);
		return;
	}
	if (IsTextureDeviceLoss(hr)) {
		NoteSwapChainLoss("ResizeBuffers", hr);
		return;
	}
	Diag().dxgiErr.fetch_add(1u, std::memory_order_relaxed);
	LogWarn("D3D11Presenter: ResizeBuffers(%ux%u) failed (hr=0x%08X)",
	        width, height, static_cast<unsigned>(hr));
}

void D3D11Presenter::ResizeSwapChain(UINT width, UINT height, bool force)
{
	if (IsDeviceRemoved() || m_inMainSwapOp.load(std::memory_order_acquire)) return;
	const UINT w = (std::max)(width, 64u), h = (std::max)(height, 64u);
	if (!force && m_isExclusiveFs.load(std::memory_order_acquire)) {
		const UINT gw = m_gameW.load(std::memory_order_relaxed), gh = m_gameH.load(std::memory_order_relaxed);
		if (gw >= 64u && gh >= 64u && (w != gw || h != gh)) return;
	}
	// WM_SIZE can arrive again before the next Present services a pending recreation.
	auto deferResize = [&]() {
		if (!m_needSwapRecreate.load(std::memory_order_acquire)) return false;
		m_recreateW = w;
		m_recreateH = h;
		return true;
	};
	if (deferResize() || !m_swapChain || !NeedsSwapResize(force, w, h, m_swapW, m_swapH)) return;
	IssueReportNotifyDeviceReset();
	if (GetCurrentThreadId() == m_hwndThreadId && PauseForMainThreadSwapOp()) {
		if (!IsDeviceRemoved() && !m_needSwapRecreate.load(std::memory_order_acquire)) {
			const HRESULT hr = m_swapChain->ResizeBuffers(SwapBufferCount(), w, h, DXGI_FORMAT_B8G8R8A8_UNORM, m_swapChainFlags);
			DebugSessionRecordResetEvent(w, h, !m_isExclusiveFs.load(std::memory_order_relaxed), m_isExclusiveFs.load(std::memory_order_relaxed), static_cast<uint32_t>(hr), "ResizeMain");
			FinishSwapResize(hr, w, h);
		}
		ResumeFromMainThreadSwapOp();
		deferResize();
		return;
	}
	struct ResizeCtx { D3D11Presenter *self; UINT w, h; bool force; };
	ResizeCtx rc{ this, w, h, force };
	RunSyncOnRenderThread([](void *u, ID3D11Device *, ID3D11DeviceContext *) {
		auto *c = static_cast<ResizeCtx *>(u); auto *s = c->self;
		if (!s->m_swapChain || s->IsDeviceRemoved() || s->m_needSwapRecreate.load(std::memory_order_acquire) ||
		    (!c->force && c->w == s->m_swapW && c->h == s->m_swapH)) return;
		s->ReleaseBackbuffer();
		const HRESULT hr = s->m_swapChain->ResizeBuffers(s->SwapBufferCount(), c->w, c->h, DXGI_FORMAT_B8G8R8A8_UNORM, s->m_swapChainFlags);
		DebugSessionRecordResetEvent(c->w, c->h, !s->m_isExclusiveFs.load(std::memory_order_relaxed), s->m_isExclusiveFs.load(std::memory_order_relaxed), static_cast<uint32_t>(hr), "ResizeSync");
		s->FinishSwapResize(hr, c->w, c->h);
		s->AcquireBackbuffer();
	}, &rc);
	deferResize();
}

bool D3D11Presenter::RecreateSwapChainMain()
{
	if (!m_dev || !m_hwnd || IsDeviceRemoved() || !PauseForMainThreadSwapOp()) return false;
	if (IsDeviceRemoved()) {
		ResumeFromMainThreadSwapOp();
		return false;
	}
	// Keep Present blocked until the render thread has actually parked.
	m_needSwapRecreate.store(false, std::memory_order_release);
	RestoreHwFseGamma();
	if (m_swapChain) {
		BOOL fs = FALSE;
		if (SUCCEEDED(m_swapChain->GetFullscreenState(&fs, nullptr)) && fs) m_swapChain->SetFullscreenState(FALSE, nullptr);
		m_swapChain->Release(); m_swapChain = nullptr;
	}
	m_isExclusiveFs.store(false, std::memory_order_release);
	IDXGIFactory1 *newFac = nullptr;
	if (EnsureDelayLoadDll(L"dxgi.dll") && SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&newFac))) && newFac) { if (m_factory) m_factory->Release(); m_factory = newFac; }
	const UINT rw = m_recreateW ? m_recreateW : (std::max)(m_swapW, 64u);
	const UINT rh = m_recreateH ? m_recreateH : (std::max)(m_swapH, 64u);
	HRESULT scHr = S_OK;
	const bool ok = CreateSwapChainAndBackbuffer(rw, rh, &scHr);
	const HRESULT devReason = (!ok && m_dev) ? m_dev->GetDeviceRemovedReason() : S_OK;
	const bool devLost = !ok && (IsSwapChainDeviceLoss(scHr) || FAILED(devReason));
	if (ok) {
		m_swapW = rw;
		m_swapH = rh;
		m_recreateW = m_recreateH = 0;
	} else if (!devLost) {
		m_needSwapRecreate.store(true, std::memory_order_release);
	}
	ResumeFromMainThreadSwapOp();
	if (ok) { m_swapRecreateFailCnt = 0u; LogInfo("D3D11Presenter: swapchain recreated after display/MUX switch (%ux%u)", rw, rh); }
	else if (devLost) {
		HandleDeviceLoss("RecreateSwapChain", scHr, FAILED(devReason) ? devReason : scHr);
	} else {
		const uint64_t nowMs = GetTickCount64();
		if (nowMs - m_swapRecreateLastFailMs > 10000ull) m_swapRecreateFailCnt = 0u;
		m_swapRecreateLastFailMs = nowMs;
		if (++m_swapRecreateFailCnt >= 3u) {
			LogError("D3D11Presenter: swapchain recreate failed %u times (hr=0x%08X)", m_swapRecreateFailCnt, static_cast<unsigned>(scHr));
			HandleDeviceLoss("RecreateSwapChain", scHr, FAILED(devReason) ? devReason : scHr);
		} else {
			m_fseSyncDue.store(true, std::memory_order_release);
		}
	}
	return ok;
}

bool D3D11Presenter::FseOwnsDisplayMode() const
{
	return ExclusiveFullscreenOwnsDisplayMode(g_cfg.exclusiveFullscreen && !g_cfg.borderless, m_crossAdapterDisplay,
	                                          m_swapChainHasTearing, g_cfg.allowTearing, m_crossAdapterTearingBroken);
}

void D3D11Presenter::SyncExclusiveFullscreenMain(bool forceCheck, bool forceExit)
{
	if (!m_dev || !m_hwnd || IsDeviceRemoved() || GetCurrentThreadId() != m_hwndThreadId) return;
	if (m_inSyncWait || m_inMainSwapOp.load(std::memory_order_acquire)) { m_fseSyncDue.store(true, std::memory_order_release); return; }
	if (m_needSwapRecreate.load(std::memory_order_acquire)) {
		if (!RecreateSwapChainMain()) return;
		// Recheck the new output without overriding the cooldown for a failed FSE entry.
		m_fseSyncDue.store(true, std::memory_order_release);
	}
	if (!m_swapChain) return;
	const bool focused = m_focusState.IsEffectiveFocused(
		IsWindowVisible(m_hwnd) != FALSE, IsIconic(m_hwnd) != FALSE, GetForegroundWindow() == m_hwnd);
	if (const uint8_t vReq = m_vsyncRecoverReq.exchange(0u, std::memory_order_acq_rel);
	    vReq != 0u && focused && g_cfg.allowTearing && !m_userWindowed.load(std::memory_order_acquire) &&
	    !m_fseOverlayActive.load(std::memory_order_acquire) && !m_fseExternalDrop.load(std::memory_order_acquire)) {
		if (vReq >= 2u) {
			if (m_crossAdapterDisplay && !m_isExclusiveFs.load(std::memory_order_acquire) &&
			    g_cfg.exclusiveFullscreen && !g_cfg.borderless && !m_crossAdapterTearingBroken) {
				m_crossAdapterTearingBroken = true;
				LogWarn("D3D11Presenter: cross-adapter Borderless Flip tearing remained VSync-locked -> escalating to FSE");
			}
			if (RecreateSwapChainMain()) {
				m_paceStateResetReq.store(true, std::memory_order_release);
				forceCheck = true;
			}
		} else if (m_isExclusiveFs.load(std::memory_order_acquire)) {
			// Stage 1 in FSE: exit & re-enter exclusive fullscreen + ResizeBuffers to reclaim hardware flip tearing.
			if (PauseForMainThreadSwapOp()) {
				UINT tw = m_swapW, th = m_swapH;
				const auto ex = ExitExclusive(*m_swapChain, true, SwapBufferCount(), tw, th, m_swapChainFlags, m_swapChainFlags,
				                              [](UINT &, UINT &) {});
				if (ex.DeviceLost()) {
					NoteSwapChainLoss("VsyncExitFSE", ex.LossHr());
				} else if (ex.ModeInProgress()) {
					m_fseSyncDue.store(true, std::memory_order_release);
				} else if (ex.NeedsRecreate()) {
					m_isExclusiveFs.store(false, std::memory_order_release);
					m_needSwapRecreate.store(true, std::memory_order_release);
					m_fseSyncDue.store(true, std::memory_order_release);
				} else {
					m_isExclusiveFs.store(false, std::memory_order_release);
					forceCheck = true;
				}
				ResumeFromMainThreadSwapOp();
			}
		} else {
			// Stage 1 in Borderless Flip: re-assert exact full-monitor borderless rect + force ResizeBuffers to re-promote DWM Independent Flip.
			HMONITOR hMon = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
			MONITORINFO mi{ sizeof(mi) };
			WINDOWINFO wiStg1{}; wiStg1.cbSize = sizeof(wiStg1);
			if (hMon && GetMonitorInfoA(hMon, &mi) && GetWindowInfo(m_hwnd, &wiStg1) && (wiStg1.dwStyle & WS_CAPTION) == 0u) {
				const int monW = static_cast<int>((std::max)(64L, mi.rcMonitor.right - mi.rcMonitor.left));
				const int monH = static_cast<int>((std::max)(64L, mi.rcMonitor.bottom - mi.rcMonitor.top));
				RECT wr{};
				if (!GetWindowRect(m_hwnd, &wr) || wr.left != mi.rcMonitor.left || wr.top != mi.rcMonitor.top ||
				    (wr.right - wr.left) != monW || (wr.bottom - wr.top) != monH) {
					SetWindowPos(m_hwnd, HWND_NOTOPMOST, mi.rcMonitor.left, mi.rcMonitor.top, monW, monH,
					             SWP_FRAMECHANGED | SWP_NOACTIVATE);
				}
			}
			ResizeSwapChain(m_swapW, m_swapH, true);
			m_paceStateResetReq.store(true, std::memory_order_release);
			if (!g_cfg.exclusiveFullscreen || g_cfg.borderless) {
				m_fseSyncDue.store(false, std::memory_order_release);
				return;
			}
		}
	}
	if (!m_swapChain) return;
	const bool userWin      = m_userWindowed.load(std::memory_order_acquire);
	const bool cfgFse       = g_cfg.exclusiveFullscreen && !g_cfg.borderless;
	const bool cfgToggledOn = cfgFse && !m_lastCfgFse;
	m_lastCfgFse            = cfgFse;
	if (cfgToggledOn) {
		m_fseRetryAfterMs = 0ull;
		m_fseDropState.Reset();
		m_fseOverlayActive.store(false, std::memory_order_release);
		m_crossAdapterTearingBroken = false;
	}
	const bool wantRaw = !forceExit && cfgFse && focused && !userWin;
	const bool curFs0  = m_isExclusiveFs.load(std::memory_order_acquire);
	const bool due     = m_fseSyncDue.load(std::memory_order_acquire);
	const uint64_t nowMs = GetTickCount64();
	const bool monPollDue = (wantRaw || curFs0) && (nowMs - m_fseLastCheckMs >= 1000ull);
	if (forceCheck || due || wantRaw != m_lastFseWantRaw || monPollDue) {
		const HMONITOR hMonNow = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
		if (forceCheck || due || wantRaw != m_lastFseWantRaw || hMonNow != m_lastFseMonitor) {
			if (hMonNow != m_lastFseMonitor)
				m_crossAdapterTearingBroken = false;
			m_crossAdapterDisplay = QueryWindowDisplayCrossAdapter(
				m_hwnd, m_exec.AdapterLuid(), IsVirtualGpu(), m_exec.AdapterVramMb(),
				m_exec.AdapterHasOutputs(), &m_crossAdapterDispLuid);
			m_exec.SetHybridGpu(m_crossAdapterDisplay);
			m_lastFseMonitor = hMonNow;
		}
		m_lastFseWantRaw = wantRaw;
		if (monPollDue) m_fseLastCheckMs = nowMs;
	}
	const FseModeAction fseMode = EvaluateExclusiveFullscreenPolicy({
		wantRaw, focused, userWin, m_crossAdapterDisplay, m_swapChainHasTearing, g_cfg.allowTearing,
		m_crossAdapterTearingBroken
	});
	const bool want = (fseMode == FseModeAction::kEnterExclusiveFullscreen);
	if (fseMode == FseModeAction::kKeepBorderlessFlipTearing) {
		if (!m_fseCrossAdapterLogged) {
			const LUID rl = m_exec.AdapterLuid();
			LogInfo("D3D11Presenter: cross-adapter hybrid display (renderLUID=%08lX:%08lX dispLUID=%08lX:%08lX) -> keeping Borderless Flip + ALLOW_TEARING instead of emulated FSE",
			        static_cast<unsigned long>(rl.HighPart), static_cast<unsigned long>(rl.LowPart),
			        static_cast<unsigned long>(m_crossAdapterDispLuid.HighPart), static_cast<unsigned long>(m_crossAdapterDispLuid.LowPart));
			m_fseCrossAdapterLogged = true;
		}
		if (!curFs0) {
			m_fseSyncDue.store(false, std::memory_order_release);
			return;
		}
	} else {
		m_fseCrossAdapterLogged = false;
	}
	const bool extDrop = m_fseExternalDrop.exchange(false, std::memory_order_acq_rel);
	if (!focused || forceExit || !wantRaw) {
		m_fseDropState.Reset();
		m_fseOverlayActive.store(false, std::memory_order_release);
	} else if (curFs0 && !extDrop) {
		m_fseDropState.OnStableTick(nowMs, true);
		m_fseOverlayActive.store(false, std::memory_order_release);
	}
	if (!forceCheck && !due && !extDrop && want == curFs0)
		return;
	if (!extDrop && ShouldThrottleFseEnter(want, curFs0, forceCheck, cfgToggledOn, nowMs, m_fseRetryAfterMs)) {
		m_fseOverlayActive.store(m_fseDropState.IsCoolingDown(nowMs), std::memory_order_release);
		return;
	}
	m_fseLastCheckMs = nowMs;
	m_fseSyncDue.store(false, std::memory_order_release);

	// Repair Amazing Online stripped GWL_STYLE (0x14000000 without WS_POPUP/WS_MINIMIZEBOX) before FSE entry.
	if (want && !curFs0 && !extDrop && !userWin && !IsIconic(m_hwnd)) {
		WINDOWINFO wiPre{}; wiPre.cbSize = sizeof(wiPre);
		if (GetWindowInfo(m_hwnd, &wiPre)) {
			const uint32_t curSt = static_cast<uint32_t>(wiPre.dwStyle);
			const uint32_t fixSt = SanitizeBorderlessWindowStyle(curSt, false, false);
			if (fixSt != curSt) {
				SetWindowLongA(m_hwnd, GWL_STYLE, static_cast<LONG>(fixSt));
				HMONITOR hMonPre = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
				MONITORINFO miPre{ sizeof(miPre) };
				if (hMonPre && GetMonitorInfoA(hMonPre, &miPre)) {
					const int monW = static_cast<int>((std::max)(64L, miPre.rcMonitor.right - miPre.rcMonitor.left));
					const int monH = static_cast<int>((std::max)(64L, miPre.rcMonitor.bottom - miPre.rcMonitor.top));
					SetWindowPos(m_hwnd, HWND_NOTOPMOST, miPre.rcMonitor.left, miPre.rcMonitor.top, monW, monH,
					             SWP_FRAMECHANGED | SWP_NOACTIVATE);
				}
			}
		}
	}

	// Never touch IDXGISwapChain from MainThread while RenderThread may be inside Present() (DXGI/RTSS/AMD race).
	if (!PauseForMainThreadSwapOp()) {
		if (extDrop) m_fseExternalDrop.store(true, std::memory_order_release);
		m_fseSyncDue.store(true, std::memory_order_release);
		return;
	}

	BOOL curFs = FALSE;
	if (SUCCEEDED(m_swapChain->GetFullscreenState(&curFs, nullptr)))
		m_isExclusiveFs.store(curFs != FALSE, std::memory_order_release);

	bool exitedFse = false, enteredNonNativeFse = false;
	int fseMonX = 0, fseMonY = 0; UINT fseTargetW = 0u, fseTargetH = 0u;
	const bool effWasFse = curFs0 || extDrop;
	const FseSyncAction fseAct = WindowFocusState::DecideFseAction(want, effWasFse, curFs != FALSE);
	if (fseAct != FseSyncAction::kNone) {
		if (fseAct == FseSyncAction::kYieldExternalOverlay) {
			RestoreHwFseGamma();
			// DXGI requires ResizeBuffers() after an external overlay/app drops FSE; skipping it causes 6 s of Present INVALID_CALL (#170).
			const UINT noModeFlags = m_swapChainFlags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
			UINT exitW = m_swapW, exitH = m_swapH;
			const auto ex = ExitExclusive(
				*m_swapChain, false, SwapBufferCount(), exitW, exitH,
				m_swapChainFlags, noModeFlags, [&](UINT &rw, UINT &rh) {
					RECT cr{};
					if (m_hwnd && !IsIconic(m_hwnd) && GetClientRect(m_hwnd, &cr)) {
						const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
						if (cw >= 64 && ch >= 64) { rw = static_cast<UINT>(cw); rh = static_cast<UINT>(ch); }
					}
				});
			if (ex.DeviceLost()) {
				NoteSwapChainLoss("YieldFSE", ex.LossHr());
			} else if (ex.ModeInProgress()) {
				m_fseExternalDrop.store(true, std::memory_order_release);
				m_fseSyncDue.store(true, std::memory_order_release);
				LogWarn("D3D11Presenter: YieldFSE deferred (DXGI_STATUS_MODE_CHANGE_IN_PROGRESS)");
			} else {
				if (ex.Succeeded()) {
					m_swapW = exitW; m_swapH = exitH; m_swapChainFlags = ex.flags;
				} else {
					m_needSwapRecreate.store(true, std::memory_order_release);
					m_fseSyncDue.store(true, std::memory_order_release);
				}
				const uint64_t backoffMs = m_fseDropState.OnExternalDrop(nowMs);
				m_isExclusiveFs.store(false, std::memory_order_release);
				ArmNoTearWindow();
				m_fseRetryAfterMs = nowMs + backoffMs;
				m_fseOverlayActive.store(true, std::memory_order_release);
				DebugSessionRecordSwapMeta(m_swapW, m_swapH, SwapBufferCount(), m_curMaxLatency, m_swapChainHasTearing, false, m_hasWaitableLatency, IsVirtualGpu(), !IsVirtualGpu());
				DebugSessionRecordResetEvent(m_swapW, m_swapH, true, false, static_cast<uint32_t>(ex.resize), "YieldFSE");
				LogInfo("D3D11Presenter: external overlay dropped FSE while focused -> yielding to Borderless Flip for %llu ms (rb=0x%08X)",
				        static_cast<unsigned long long>(backoffMs), static_cast<unsigned>(ex.resize));
			}
		} else if (fseAct == FseSyncAction::kEnterFse) {
			RefreshDisplayHz();
			HMONITOR hMon = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
			MONITORINFO mi{ sizeof(mi) };
			UINT monW = m_swapW, monH = m_swapH;
			if (hMon && GetMonitorInfoA(hMon, &mi)) { fseMonX = mi.rcMonitor.left; fseMonY = mi.rcMonitor.top; monW = static_cast<UINT>((std::max)(64L, mi.rcMonitor.right - mi.rcMonitor.left)); monH = static_cast<UINT>((std::max)(64L, mi.rcMonitor.bottom - mi.rcMonitor.top)); }
			IDXGIOutput *out = nullptr;
			if (hMon && m_dxgiDev) {
				IDXGIAdapter *ad = nullptr;
				if (SUCCEEDED(m_dxgiDev->GetAdapter(&ad)) && ad) {
					for (UINT i = 0; !out; ++i) {
						IDXGIOutput *cand = nullptr;
						if (FAILED(ad->EnumOutputs(i, &cand)) || !cand) break;
						DXGI_OUTPUT_DESC od{};
						if (SUCCEEDED(cand->GetDesc(&od)) && od.Monitor == hMon) out = cand; else cand->Release();
					}
					ad->Release();
				}
			}
			if (!out) m_swapChain->GetContainingOutput(&out);
			const UINT gw = m_gameW.load(std::memory_order_relaxed), gh = m_gameH.load(std::memory_order_relaxed);
			const UINT wantW = (gw >= 64u && gh >= 64u) ? gw : m_swapW, wantH = (gw >= 64u && gh >= 64u) ? gh : m_swapH;
			const bool isNativeRes = (wantW == monW && wantH == monH);
			UINT targetW = wantW, targetH = wantH;
			if (isNativeRes) {
				// Zero-modeset native FSE: no ALLOW_MODE_SWITCH and no ResizeTarget -> prevents VidPN/DSC blackout on 2nd monitor.
				if ((m_swapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) != 0u) {
					const UINT nf = m_swapChainFlags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
					if (SUCCEEDED(m_swapChain->ResizeBuffers(SwapBufferCount(), m_swapW, m_swapH, DXGI_FORMAT_B8G8R8A8_UNORM, nf))) m_swapChainFlags = nf;
				}
			} else {
				DXGI_MODE_DESC wantMd{ wantW, wantH, { m_displayRefreshHz, 1u }, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_MODE_SCANLINE_ORDER_UNSPECIFIED, DXGI_MODE_SCALING_UNSPECIFIED };
				DXGI_MODE_DESC matchedMd = wantMd;
				if (!out || FAILED(out->FindClosestMatchingMode(&wantMd, &matchedMd, m_dev))) matchedMd = wantMd;
				if ((m_swapChainFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) == 0u) {
					const UINT tf = m_swapChainFlags | DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
					if (SUCCEEDED(m_swapChain->ResizeBuffers(SwapBufferCount(), m_swapW, m_swapH, DXGI_FORMAT_B8G8R8A8_UNORM, tf))) m_swapChainFlags = tf;
				}
				m_swapChain->ResizeTarget(&matchedMd);
				targetW = matchedMd.Width; targetH = matchedMd.Height;
				if (matchedMd.RefreshRate.Denominator > 0u && matchedMd.RefreshRate.Numerator > 0u)
					m_displayRefreshHz = (matchedMd.RefreshRate.Numerator + matchedMd.RefreshRate.Denominator / 2u) / matchedMd.RefreshRate.Denominator;
			}
			const auto entry = EnterExclusive(*m_swapChain, out, SwapBufferCount(), targetW, targetH, m_swapChainFlags);
			if (entry.Active()) {
				m_swapW = targetW; m_swapH = targetH;
				if (!isNativeRes) { enteredNonNativeFse = true; fseTargetW = m_swapW; fseTargetH = m_swapH; }
				m_isExclusiveFs.store(true, std::memory_order_release); m_noTearFrames.store(0, std::memory_order_release);
				SyncHwFseGamma(out);
				m_fseDropState.OnFseEntered(nowMs); m_fseOverlayActive.store(false, std::memory_order_release);
				DebugSessionRecordSwapMeta(m_swapW, m_swapH, SwapBufferCount(), m_curMaxLatency, m_swapChainHasTearing, true, m_hasWaitableLatency, IsVirtualGpu(), !IsVirtualGpu());
				DebugSessionRecordResetEvent(m_swapW, m_swapH, false, true, static_cast<uint32_t>(entry.resize), "EnterFSE");
				WINDOWINFO wiLog{}; wiLog.cbSize = sizeof(wiLog);
				const bool hasWiLog = (GetWindowInfo(m_hwnd, &wiLog) != FALSE);
				LogInfo("D3D11Presenter: True Exclusive Fullscreen ACTIVE (%ux%u@%uHz, native=%d, rb=0x%08X, flags=0x%X, st=0x%08lX, ex=0x%08lX)",
				        m_swapW, m_swapH, m_displayRefreshHz, isNativeRes ? 1 : 0, static_cast<unsigned>(entry.resize), m_swapChainFlags,
				        static_cast<unsigned long>(hasWiLog ? wiLog.dwStyle : 0u),
				        static_cast<unsigned long>(hasWiLog ? wiLog.dwExStyle : 0u));
			} else {
				const uint64_t backoffMs = m_fseDropState.OnReentryFailed(nowMs);
				m_isExclusiveFs.store(false, std::memory_order_release); m_fseRetryAfterMs = nowMs + backoffMs;
				m_fseOverlayActive.store(true, std::memory_order_release);
				if (entry.DeviceLost()) {
					NoteSwapChainLoss("EnterFSE", entry.LossHr());
				} else if (entry.NeedsRecreate()) {
					m_needSwapRecreate.store(true, std::memory_order_release);
					m_fseSyncDue.store(true, std::memory_order_release);
				}
				LogWarn("D3D11Presenter: FSE entry incomplete (mode=0x%08X resize=0x%08X recreate=%d backoff=%llums)",
				        static_cast<unsigned>(entry.mode), static_cast<unsigned>(entry.resize),
				        entry.NeedsRecreate() ? 1 : 0, static_cast<unsigned long long>(backoffMs));
			}
			if (out) out->Release();
		} else {
			RestoreHwFseGamma();
			m_fseDropState.Reset(); m_fseOverlayActive.store(false, std::memory_order_release);
			const UINT noModeFlags = m_swapChainFlags & ~DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
			UINT exitW = m_swapW, exitH = m_swapH;
			const auto ex = ExitExclusive(
				*m_swapChain, fseAct == FseSyncAction::kExitFse, SwapBufferCount(), exitW, exitH,
				m_swapChainFlags, noModeFlags, [&](UINT &rw, UINT &rh) {
					RECT cr{};
					if (m_hwnd && !IsIconic(m_hwnd) && GetClientRect(m_hwnd, &cr)) {
						const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
						if (cw >= 64 && ch >= 64) { rw = static_cast<UINT>(cw); rh = static_cast<UINT>(ch); }
					}
				});
			if (ex.DeviceLost()) {
				NoteSwapChainLoss("ExitFSE", ex.LossHr());
			} else if (ex.ModeInProgress()) {
				m_fseSyncDue.store(true, std::memory_order_release);
				LogWarn("D3D11Presenter: ExitFSE deferred (DXGI_STATUS_MODE_CHANGE_IN_PROGRESS)");
			} else {
				if (ex.Succeeded()) {
					m_swapW = exitW; m_swapH = exitH; m_swapChainFlags = ex.flags;
				} else {
					m_needSwapRecreate.store(true, std::memory_order_release);
					m_fseSyncDue.store(true, std::memory_order_release);
					LogWarn("D3D11Presenter: ExitFSE resize failed (mode=0x%08X resize=0x%08X) -> scheduling swapchain recreate",
					        static_cast<unsigned>(ex.mode), static_cast<unsigned>(ex.resize));
				}
				RefreshDisplayHz();
				m_isExclusiveFs.store(false, std::memory_order_release); ArmNoTearWindow();
				DebugSessionRecordSwapMeta(m_swapW, m_swapH, SwapBufferCount(), m_curMaxLatency, m_swapChainHasTearing, false, m_hasWaitableLatency, IsVirtualGpu(), !IsVirtualGpu());
				DebugSessionRecordResetEvent(m_swapW, m_swapH, true, false, static_cast<uint32_t>(ex.resize), "ExitFSE");
				m_fseRetryAfterMs = ComputeFseExitCooldownMs(forceExit, cfgFse, nowMs); exitedFse = true;
				LogInfo("D3D11Presenter: exited True Exclusive Fullscreen -> Borderless Flip (MainThread, %ux%u, rb=0x%08X)",
				        m_swapW, m_swapH, static_cast<unsigned>(ex.resize));
			}
		}
	}

	ResumeFromMainThreadSwapOp();
	if (enteredNonNativeFse && fseTargetW >= 64u && fseTargetH >= 64u)
		SetWindowPos(m_hwnd, HWND_TOPMOST, fseMonX, fseMonY, static_cast<int>(fseTargetW), static_cast<int>(fseTargetH), SWP_NOACTIVATE | SWP_FRAMECHANGED);
	if (exitedFse && !IsIconic(m_hwnd)) {
		WINDOWINFO wiEx{}; wiEx.cbSize = sizeof(wiEx);
		if (GetWindowInfo(m_hwnd, &wiEx)) {
			DWORD curSt = wiEx.dwStyle;
			if (!userWin) {
				const uint32_t fixSt = SanitizeBorderlessWindowStyle(static_cast<uint32_t>(curSt), false, false);
				if (fixSt != curSt) {
					SetWindowLongA(m_hwnd, GWL_STYLE, static_cast<LONG>(fixSt));
					curSt = fixSt;
				}
			}
			const LONG exSt = static_cast<LONG>(wiEx.dwExStyle);
			if ((exSt & WS_EX_APPWINDOW) == 0 || (exSt & WS_EX_TOOLWINDOW) != 0)
				SetWindowLongA(m_hwnd, GWL_EXSTYLE, (exSt & ~WS_EX_TOOLWINDOW) | WS_EX_APPWINDOW);
			if ((exSt & WS_EX_TOPMOST) != 0)
				SetWindowPos(m_hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
			if (!focused && (curSt & WS_CAPTION) == 0u)
				ShowWindow(m_hwnd, SW_MINIMIZE);
		}
	}
}

void D3D11Presenter::RefreshDisplayHz()
{
	uint32_t hz = 60u;
	MONITORINFOEXA mi{}; mi.cbSize = sizeof(mi);
	HMONITOR hm = m_hwnd ? MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
	if (hm && GetMonitorInfoA(hm, &mi)) {
		DEVMODEA dm{}; dm.dmSize = sizeof(dm);
		if (EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 30u && dm.dmDisplayFrequency <= 1000u) hz = dm.dmDisplayFrequency;
	}
	m_displayRefreshHz = hz; SetDisplayRefreshHz(hz);
}

void D3D11Presenter::ExecuteOffscreenCmdSync(FrameCmdBuffer &buf, ID3D11RenderTargetView *mainRtv, SyncTaskFn afterFn, void *afterUser)
{
	if (!m_thread) return;
	struct OffCtx { D3D11Presenter *self; FrameCmdBuffer *buf; ID3D11RenderTargetView *mainRtv; SyncTaskFn afterFn; void *afterUser; } ctx{ this, &buf, mainRtv, afterFn, afterUser };
	RunSyncOnRenderThread([](void *u, ID3D11Device *dev, ID3D11DeviceContext *dctx) {
		auto *c = static_cast<OffCtx *>(u);
		if (c->buf && c->buf->CmdBytes() > 0u) {
			if (!c->self->IsDeviceRemoved())
				c->self->m_exec.ExecuteIsolatedOffscreen(*c->buf, c->mainRtv);
			c->buf->ReleaseRetained();
		}
		if (c->afterFn)
			c->afterFn(c->afterUser, dev, dctx);
	}, &ctx, /*preserveReplay=*/true);
}

bool D3D11Presenter::RefreshStaleSimPresent(const WorkItem &wi, bool simCanDirectBb, bool endGpuQ)
{
	const auto liveFn = m_liveViewFn.load(std::memory_order_acquire);
	if (!liveFn || !wi.mainRtv || !wi.colorSrv)
		return false;
	LARGE_INTEGER tFresh{};
	QueryPerformanceCounter(&tFresh);
	const float repEmaMs = m_localEmaRepMs;
	const int64_t repLeadQpc = (repEmaMs > 0.02f)
		? static_cast<int64_t>(static_cast<double>((std::min)(repEmaMs, 4.0f)) * static_cast<double>(m_qpcFreq) / 1000.0) : 0LL;
	const int64_t evalQpc = m_presentSchedule.ClampEvalQpc(tFresh.QuadPart + repLeadQpc, m_qpcFreq);
	m_presentSchedule.lastEvalQpc = evalQpc;
	D3DMATRIX freshView{};
	float freshAlpha = 1.0f, freshProj = 1.0f, freshRadar = 0.0f;
	mc::retained::BeginRtLocalLivePoseFrame(evalQpc, m_cmdBufs[wi.slot].FrameSeq());
	if (!liveFn(freshView, freshAlpha, freshProj, freshRadar, evalQpc, wi.frameId))
		return false;
	const bool repDirect = m_exec.Execute(m_cmdBufs[wi.slot], true, &freshView, wi.mainRtv,
	                                      simCanDirectBb ? m_bbRtv : nullptr, simCanDirectBb ? m_bbTex : nullptr,
	                                      freshAlpha, false, freshProj, freshRadar);
	if (endGpuQ) {
		m_ctx->End(m_tsEnd[m_tsWriteIdx]);
		m_ctx->End(m_tsDisjoint[m_tsWriteIdx]);
		m_tsIssued[m_tsWriteIdx] = true;
		m_tsWriteIdx = (m_tsWriteIdx + 1u) % kGpuQuerySlots;
	}
	PresentBackbuffer(repDirect ? nullptr : wi.colorSrv);
	return true;
}

namespace {
std::atomic<D3D11Presenter *> g_activeHwGammaPres{ nullptr };
void RestoreGlobalHwGammaAtExit()
{
	if (auto *p = g_activeHwGammaPres.exchange(nullptr, std::memory_order_acq_rel))
		p->RestoreHwFseGamma();
}
} // namespace

void D3D11Presenter::SyncHwFseGamma(IDXGIOutput *explicitOut)
{
	if (!m_isExclusiveFs.load(std::memory_order_acquire) || m_crossAdapterDisplay || IsVirtualGpu() || !m_swapChain) {
		RestoreHwFseGamma();
		return;
	}
	if (!m_gammaState.IsActive()) {
		RestoreHwFseGamma();
		return;
	}
	IDXGIOutput *out = explicitOut;
	if (out) out->AddRef();
	else if (FAILED(m_swapChain->GetContainingOutput(&out)) || !out) return;

	DXGI_GAMMA_CONTROL_CAPABILITIES caps{};
	D3DGAMMARAMP ramp{};
	m_gammaState.CopyRamp(ramp);
	auto *ctrl = new (std::nothrow) DXGI_GAMMA_CONTROL{};
	bool applied = false;
	if (ctrl && SUCCEEDED(out->GetGammaControlCapabilities(&caps)) && BuildDxgiGammaControl(ramp, caps, *ctrl)) {
		AcquireSRWLockExclusive(&m_hwGammaLock);
		if (!m_hwGammaHasSaved || m_hwGammaOut != out) {
			if (m_hwGammaHasSaved && m_hwGammaOut) {
				m_hwGammaOut->SetGammaControl(&m_hwGammaSaved);
				m_hwGammaOut->Release();
				m_hwGammaOut = nullptr;
				m_hwGammaHasSaved = false;
			}
			if (SUCCEEDED(out->GetGammaControl(&m_hwGammaSaved))) {
				m_hwGammaOut = out;
				m_hwGammaOut->AddRef();
				m_hwGammaHasSaved = true;
			}
		}
		if (m_hwGammaHasSaved && SUCCEEDED(out->SetGammaControl(ctrl))) {
			applied = true;
			static std::atomic<bool> s_atexitReg{ false };
			if (!s_atexitReg.exchange(true, std::memory_order_acq_rel))
				atexit(RestoreGlobalHwGammaAtExit);
			g_activeHwGammaPres.store(this, std::memory_order_release);
		}
		ReleaseSRWLockExclusive(&m_hwGammaLock);
	}
	delete ctrl;
	out->Release();
	m_hwFseGammaActive.store(applied, std::memory_order_release);
}

void D3D11Presenter::RestoreHwFseGamma()
{
	m_hwFseGammaActive.store(false, std::memory_order_release);
	AcquireSRWLockExclusive(&m_hwGammaLock);
	if (m_hwGammaHasSaved && m_hwGammaOut) {
		m_hwGammaOut->SetGammaControl(&m_hwGammaSaved);
		m_hwGammaOut->Release();
		m_hwGammaOut = nullptr;
		m_hwGammaHasSaved = false;
	}
	D3D11Presenter *expected = this;
	g_activeHwGammaPres.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
	ReleaseSRWLockExclusive(&m_hwGammaLock);
}

void D3D11Presenter::SetGammaRamp(const D3DGAMMARAMP &ramp)
{
	m_gammaState.SetRamp(ramp);
	if (m_isExclusiveFs.load(std::memory_order_acquire))
		SyncHwFseGamma();
}

void D3D11Presenter::SyncGammaLutOnRenderThread()
{
	D3DGAMMARAMP tmp{};
	if (m_gammaState.ConsumePendingUpload(tmp))
		m_exec.UpdateGammaLut(tmp);
}

} // namespace mc::gfx
