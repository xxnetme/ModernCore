// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "d3d11_presenter.h"
#include "swapchain_transition.h"
#include "../core/debug_activity.h"
#include "d3d11_formats.h"
#include "../core/config.h"
#include "../core/delay_load_guard.h"
#include "../core/stall_progress.h"
#include "../core/debug_diag.h"
#include "../core/debug_cpu_profiler.h"
#include "../core/debug_session.h"
#include "../core/issue_reporter.h"
#include "../core/log.h"
#include "../core/local_live_pose_iface.h"
#include "../core/sentinel.h"
#include "../core/telemetry.h"
#include "../core/subtick_state.h"
#include <algorithm>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace mc::gfx {

namespace {

constexpr UINT kMaxFrameLatency   = 4u; // Supports adaptive 1-4 in-flight GPU pace with kSwapBufferCount=6.
constexpr uint64_t kStallLimitMs  = 2500ull;
using CreateWaitableTimerExWFn    = HANDLE(WINAPI *)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
constexpr DWORD kHiResTimerFlag   = 0x00000002u;

int64_t ReadbackQpc()
{
	LARGE_INTEGER now{};
	QueryPerformanceCounter(&now);
	return now.QuadPart;
}

} // namespace

bool D3D11Presenter::Init(HWND hwnd, UINT width, UINT height)
{
	m_failStage = BringupStage::kNone;
	m_hwnd         = hwnd;
	m_hwndThreadId = m_hwnd ? GetWindowThreadProcessId(m_hwnd, nullptr) : GetCurrentThreadId();
	m_swapW        = (std::max)(width, 64u);
	m_swapH        = (std::max)(height, 64u);

	DWORD dlErr = 0u;
	if (!EnsureDelayLoadDll(L"dxgi.dll", &dlErr)) {
		m_failStage = BringupStage::kFactory;
		LogError("D3D11Presenter: dxgi.dll unavailable (Win32 %lu)", static_cast<unsigned long>(dlErr));
		return false;
	}
	const HRESULT facHr = CreateDXGIFactory1(IID_PPV_ARGS(&m_factory));
	if (FAILED(facHr) || !m_factory) {
		m_failStage = BringupStage::kFactory;
		LogError("D3D11Presenter: CreateDXGIFactory1 failed (hr=0x%08X)", static_cast<unsigned>(facHr));
		return false;
	}

	IDXGIFactory5 *fac5 = nullptr;
	if (SUCCEEDED(m_factory->QueryInterface(IID_PPV_ARGS(&fac5))) && fac5) {
		BOOL tearing = FALSE;
		if (SUCCEEDED(fac5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))))
			m_tearingSupported = (tearing != FALSE);
		fac5->Release();
	}

	D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
	const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
	HRESULT hr = CreateHighPerfD3D11Device(m_factory, flags, &m_dev, &m_ctx, &fl);
	if (FAILED(hr) || !m_dev || !m_ctx) {
		m_failStage = BringupStage::kDevice;
		if (hr == DXGI_ERROR_UNSUPPORTED || hr == E_INVALIDARG || hr == E_NOINTERFACE) {
			m_unsupportedHw = true;
			LogInfo("D3D11Presenter: GPU lacks D3D11 FL 11.0 (hr=0x%08X)", static_cast<unsigned>(hr));
		} else {
			LogError("D3D11Presenter: D3D11CreateDevice failed (hr=0x%08X)", static_cast<unsigned>(hr));
		}
		return false;
	}

	auto checkHybrid = [](void *u, LUID rLuid, bool isVirt, uint32_t vramMb, bool hasOut, LUID *outDisp) -> bool {
		return QueryWindowDisplayCrossAdapter(static_cast<HWND>(u), rLuid, isVirt, vramMb, hasOut, outDisp);
	};
	if (!m_exec.Init(m_dev, m_ctx, checkHybrid, m_hwnd)) {
		// Shader/constant-buffer/adapter setup: this used to return without a word, so the only trace
		// of a failed boot was the generic "native D3D9 fallback" line from the bridge.
		m_failStage = BringupStage::kExecutor;
		LogError("D3D11Presenter: render executor init failed (shaders, constant buffers or adapter detection)");
		return false;
	}
	m_crossAdapterDisplay   = m_exec.IsHybridGpu();
	m_lastFseMonitor        = m_hwnd ? MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
	m_lastFseWantRaw        = false;
	m_lastCfgFse            = g_cfg.exclusiveFullscreen && !g_cfg.borderless;
	m_fseCrossAdapterLogged = false;

	m_ctx->QueryInterface(IID_PPV_ARGS(&m_ctx1));
	if (SUCCEEDED(m_dev->QueryInterface(IID_PPV_ARGS(&m_dxgiDev))) && m_dxgiDev) {
		m_curMaxLatency = SwapBufferCount();
		m_dxgiDev->SetMaximumFrameLatency(m_curMaxLatency);
		if (m_exec.IsDiscreteGpu() && (SentinelEnv().hasAmazing || SentinelEnv().hasArizona))
			m_dxgiDev->SetGPUThreadPriority(-1); // Let out-of-process Chromium CEF GPU process preempt cleanly under WDDM.
	}

	if (!CreateSwapChainAndBackbuffer(m_swapW, m_swapH)) {
		m_failStage = BringupStage::kSwapChain;
		return false;
	}

	if (!IsVirtualGpu() || IsAppleMetal()) {
		D3D11_QUERY_DESC qdDis{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
		D3D11_QUERY_DESC qdTs{ D3D11_QUERY_TIMESTAMP, 0 };
		D3D11_QUERY_DESC qdEv{ D3D11_QUERY_EVENT, 0 };
		for (int i = 0; i < kGpuQuerySlots; ++i) {
			m_dev->CreateQuery(&qdDis, &m_tsDisjoint[i]); m_dev->CreateQuery(&qdTs, &m_tsStart[i]); m_dev->CreateQuery(&qdTs, &m_tsEnd[i]);
			m_tsIssued[i] = false;
		}
		for (int i = 0; i < 2; ++i) {
			m_dev->CreateQuery(&qdDis, &m_repTsDisjoint[i]); m_dev->CreateQuery(&qdTs, &m_repTsStart[i]); m_dev->CreateQuery(&qdTs, &m_repTsEnd[i]);
			m_repTsIssued[i] = false;
		}
		for (int i = 0; i < kGpuPaceSlots; ++i) m_dev->CreateQuery(&qdEv, &m_gpuPaceEv[i]);
	}
	m_repTsWriteIdx = 0u; m_repDiagTick = 0u; m_localWaitQpcSum = 0LL; m_localWsdBatch = 0u;
	m_presentFps = {};
	m_frameTimes.Reset();
	m_prevSubmittedFocused = false;
	m_fpsWindowQpc = 0;
	m_gpuPaceIssuedSeq = 0; m_gpuPaceCompletedSeq = 0;

	m_evWake       = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	m_evSyncDone   = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	m_evMainPaused = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	m_evMainResume = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	if (HMODULE k32 = GetModuleHandleA("kernel32.dll")) {
		auto fn = reinterpret_cast<CreateWaitableTimerExWFn>(GetProcAddress(k32, "CreateWaitableTimerExW"));
		if (fn) m_paceTimer = fn(nullptr, nullptr, kHiResTimerFlag, TIMER_ALL_ACCESS);
	}
	if (!m_slotEvents.Init()) {
		m_failStage = BringupStage::kEvents;
		LogError("D3D11Presenter: failed to create slot events");
		return false;
	}
	for (auto &slot : m_slotFree) slot.store(true, std::memory_order_relaxed);

	m_heartbeatMs.store(GetTickCount64(), std::memory_order_release);
	m_stop.store(false, std::memory_order_release);
	// 512 KB stack reservation: NVIDIA/AMD D3D11 user-mode drivers (nvwgf2um.dll) exceed 64 KB on Present/Draw.
	m_thread = CreateThread(nullptr, 524288u, ThreadEntry, this, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
	if (!m_thread) {
		m_failStage = BringupStage::kEvents;
		LogError("D3D11Presenter: CreateThread failed");
		return false;
	}
	// Keep RenderThread at NORMAL (BELOW_NORMAL causes macOS Parallels E-core demotion & AcquireWriteSlot priority inversion);
	// boost SimThread to ABOVE_NORMAL on VirtGpu so 100 Hz simulation never starves under mouse/Replay load.
	if (IsVirtualGpu()) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
	HangWatchdogStart(m_hwnd, m_thread); SetRenderThreadId(GetThreadId(m_thread));

	m_failStage = BringupStage::kComplete;
	LogInfo("D3D11Presenter ready (%ux%u, FL=0x%X, tearing=%d, waitable=%d, buffers=%u, gpuPace=%d)",
	        m_swapW, m_swapH, static_cast<unsigned>(fl), m_tearingSupported ? 1 : 0,
	        m_hasWaitableLatency ? 1 : 0, SwapBufferCount(), m_gpuPaceEv[0] ? 1 : 0);
	return true;
}

void D3D11Presenter::Shutdown()
{
	HangWatchdogStop();
	if (m_thread) {
		Drain();
		m_stop.store(true, std::memory_order_release);
		SetEvent(m_evWake);
		if (m_evMainResume) SetEvent(m_evMainResume);
		const uint64_t tStart = GetTickCount64();
		uint64_t nextWarn = tStart + 3000ull;
		for (;;) {
			const DWORD wr = MsgWaitForMultipleObjects(1, &m_thread, FALSE, 50, QS_SENDMESSAGE);
			if (wr == WAIT_OBJECT_0 || wr == WAIT_FAILED) break;
			MSG msg{};
			PeekMessageA(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
			const uint64_t now = GetTickCount64();
			if (now >= nextWarn) {
				LogWarn("D3D11Presenter::Shutdown: waiting for RenderThread exit (%llums elapsed)",
				        static_cast<unsigned long long>(now - tStart));
				nextWarn = now + 3000ull;
			}
		}
		CloseHandle(m_thread);
		m_thread = nullptr;
	}
	DiscardStaticTexUploads();
	// Release any retained replay/queued COM refs and reset slot/queue state cleanly before destroying the device
	// so post-TDR RecreateDeviceAfterLoss -> Init starts with zero stale pointers or indices (#258390).
	if (m_replayColorSrv) { m_replayColorSrv->Release(); m_replayColorSrv = nullptr; }
	if (m_replayColorTex) { m_replayColorTex->Release(); m_replayColorTex = nullptr; }
	if (m_replayMainRtv)  { m_replayMainRtv->Release();  m_replayMainRtv  = nullptr; }
	m_replaySlot = -1; m_lastCanPinReplay = false; m_replayFrameId = 0; m_replayMatchSwap = false;
	m_replaySlotAtomic.store(-1, std::memory_order_release);
	while (m_qCount > 0) {
		WorkItem &wi = m_pendingWork[m_qHead];
		if (wi.colorSrv) wi.colorSrv->Release();
		if (wi.mainRtv)  wi.mainRtv->Release();
		wi = {};
		m_qHead = (m_qHead + 1) % kNumSlots;
		--m_qCount;
	}
	m_qHead = m_qTail = m_qCount = 0;
	m_syncFn = nullptr; m_syncUser = nullptr; m_syncPreserveReplay = false;
	m_hasPendingWork.store(false, std::memory_order_release);
	for (int i = 0; i < kNumSlots; ++i) {
		m_cmdBufs[i].ReleaseRetained();
		m_cmdBufs[i].Reset(0u);
		m_slotFree[i].store(true, std::memory_order_relaxed);
	}
	m_nextSlot = 0;
	if (auto shutFn = m_overlayShutFn.load(std::memory_order_acquire)) shutFn();
	for (int i = 0; i < kGpuQuerySlots; ++i) {
		if (m_tsDisjoint[i]) { m_tsDisjoint[i]->Release(); m_tsDisjoint[i] = nullptr; }
		if (m_tsStart[i])    { m_tsStart[i]->Release();    m_tsStart[i]    = nullptr; }
		if (m_tsEnd[i])      { m_tsEnd[i]->Release();      m_tsEnd[i]      = nullptr; }
	}
	for (int i = 0; i < 2; ++i) {
		if (m_repTsDisjoint[i]) { m_repTsDisjoint[i]->Release(); m_repTsDisjoint[i] = nullptr; }
		if (m_repTsStart[i])    { m_repTsStart[i]->Release();    m_repTsStart[i]    = nullptr; }
		if (m_repTsEnd[i])      { m_repTsEnd[i]->Release();      m_repTsEnd[i]      = nullptr; }
		m_repTsIssued[i] = false;
	}
	m_repTsWriteIdx = 0u; m_repDiagTick = 0u; m_localWaitQpcSum = 0LL; m_localWsdBatch = 0u;
	for (int i = 0; i < kGpuPaceSlots; ++i) if (m_gpuPaceEv[i]) { m_gpuPaceEv[i]->Release(); m_gpuPaceEv[i] = nullptr; }
	m_gpuPaceIssuedSeq = 0; m_gpuPaceCompletedSeq = 0; m_localPresentBatch = 0; m_localReplayBatch = 0;
	m_localEmaRepMs = 0.0f; m_localEmaRep1Ms = 0.0f; m_localEmaRepTotMs = 0.0f; m_replayExecForSim = 0u; m_localEmaPresMs = 0.0f; m_localEmaPaceWaitMs = 0.0f; m_framePaceWaitQpc = 0LL; m_gpuBoundState.Reset(); m_vsyncRecover.ResetOnFocusOrReset(); m_emaFlushCounter = 0; m_hbCounter = 0; m_lastFocusCheckQpc = 0;
	m_exec.Shutdown();
	AcquireSRWLockExclusive(&m_cursorLock);
	if (m_cursorSrv) { m_cursorSrv->Release(); m_cursorSrv = nullptr; }
	ReleaseSRWLockExclusive(&m_cursorLock);
	ReleaseBackbuffer();
	m_rbStaging.Clear();
	m_rbBufStaging.Clear();
	if (m_swapChain) {
		RestoreHwFseGamma();
		BOOL fs = FALSE;
		if (SUCCEEDED(m_swapChain->GetFullscreenState(&fs, nullptr)) && fs) m_swapChain->SetFullscreenState(FALSE, nullptr);
		m_swapChain->Release(); m_swapChain = nullptr;
	}
	if (m_ctx1)      { m_ctx1->Release();      m_ctx1      = nullptr; }
	if (m_dxgiDev)   { m_dxgiDev->Release();   m_dxgiDev   = nullptr; }
	m_curMaxLatency = 0u; m_gammaState.uploadedGen = 0u;
	if (m_ctx)       { m_ctx->Release();       m_ctx       = nullptr; }
	if (m_dev)       { m_dev->Release();       m_dev       = nullptr; }
	if (m_factory)   { m_factory->Release();   m_factory   = nullptr; }
	if (m_evWake)       { CloseHandle(m_evWake);       m_evWake       = nullptr; }
	if (m_paceTimer)    { CloseHandle(m_paceTimer);    m_paceTimer    = nullptr; }
	if (m_evSyncDone)   { CloseHandle(m_evSyncDone);   m_evSyncDone   = nullptr; }
	if (m_evMainPaused) { CloseHandle(m_evMainPaused); m_evMainPaused = nullptr; }
	if (m_evMainResume) { CloseHandle(m_evMainResume); m_evMainResume = nullptr; }
	m_slotEvents.Shutdown();
}

bool D3D11Presenter::CreateSwapChainAndBackbuffer(UINT w, UINT h, HRESULT *outHr)
{
	RefreshDisplayHz();
	m_legacySwapChain = false;
	UINT scFlags = 0u;
	HRESULT hr = E_FAIL;
	HRESULT hrFlipDisc = E_NOTIMPL, hrNoTear = E_NOTIMPL, hrFlipSeq = E_NOTIMPL, hrLegacy = E_NOTIMPL;
	IDXGIFactory2 *fac2 = nullptr;
	if (SUCCEEDED(m_factory->QueryInterface(IID_PPV_ARGS(&fac2))) && fac2) {
		DXGI_SWAP_CHAIN_DESC1 scd{};
		scd.Width = w; scd.Height = h; scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; scd.SampleDesc = { 1, 0 };
		scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; scd.BufferCount = SwapBufferCount();
		scd.Scaling = DXGI_SCALING_STRETCH; scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
		const UINT tearFlag = (m_tearingSupported && g_cfg.allowTearing) ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
		scd.Flags = tearFlag; // Zero-modeset FSE on native res; ALLOW_MODE_SWITCH is added only for non-native FSE.
		IDXGISwapChain1 *sc1 = nullptr;
		hr = hrFlipDisc = fac2->CreateSwapChainForHwnd(m_dev, m_hwnd, &scd, nullptr, nullptr, &sc1);
		if (FAILED(hr) && (scd.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)) { scd.Flags = 0u; m_tearingSupported = false; hr = hrNoTear = fac2->CreateSwapChainForHwnd(m_dev, m_hwnd, &scd, nullptr, nullptr, &sc1); }
		if (FAILED(hr)) { scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; scd.Flags = 0u; m_tearingSupported = false; hr = hrFlipSeq = fac2->CreateSwapChainForHwnd(m_dev, m_hwnd, &scd, nullptr, nullptr, &sc1); }
		if (SUCCEEDED(hr) && sc1) { m_swapChain = sc1; scFlags = scd.Flags; }
		fac2->Release();
	}
	if (!m_swapChain) {
		DXGI_SWAP_CHAIN_DESC sd0{};
		sd0.BufferCount = 2u; sd0.BufferDesc.Width = w; sd0.BufferDesc.Height = h; sd0.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		sd0.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd0.OutputWindow = m_hwnd; sd0.SampleDesc = { 1, 0 };
		sd0.Windowed = TRUE; sd0.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
		m_tearingSupported = false;
		hr = hrLegacy = m_factory->CreateSwapChain(m_dev, &sd0, &m_swapChain);
		if (SUCCEEDED(hr) && m_swapChain) m_legacySwapChain = true;
	}
	m_swapChainFlags = scFlags;
	if (outHr) *outHr = hr;
	if (FAILED(hr) || !m_swapChain) {
		LogError("D3D11Presenter: CreateSwapChain failed (hr=0x%08X flipDisc=0x%08X noTear=0x%08X flipSeq=0x%08X legacy=0x%08X)",
		         static_cast<unsigned>(hr), static_cast<unsigned>(hrFlipDisc), static_cast<unsigned>(hrNoTear),
		         static_cast<unsigned>(hrFlipSeq), static_cast<unsigned>(hrLegacy));
		return false;
	}
	m_swapChainHasTearing = (scFlags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
	m_hasWaitableLatency  = false;

	// Must be called AFTER CreateSwapChainForHwnd on both factories to block DXGI Alt+Enter hijack.
	m_factory->MakeWindowAssociation(m_hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
	IDXGIFactory *parentFac = nullptr;
	if (SUCCEEDED(m_swapChain->GetParent(IID_PPV_ARGS(&parentFac))) && parentFac) {
		parentFac->MakeWindowAssociation(m_hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
		parentFac->Release();
	}

	ArmNoTearWindow();

	hr = m_swapChain->GetBuffer(0, IID_PPV_ARGS(&m_bbTex));
	if (outHr) *outHr = hr;
	if (FAILED(hr) || !m_bbTex) {
		LogError("D3D11Presenter: swap chain GetBuffer(0) failed (hr=0x%08X)", static_cast<unsigned>(hr));
		return false;
	}
	hr = m_dev->CreateRenderTargetView(m_bbTex, nullptr, &m_bbRtv);
	if (outHr) *outHr = hr;
	{
		IDXGIDevice *dxgiDev = nullptr;
		if (SUCCEEDED(m_dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void **>(&dxgiDev))) && dxgiDev) {
			IDXGIAdapter *adp = nullptr;
			if (SUCCEEDED(dxgiDev->GetAdapter(&adp)) && adp) {
				DXGI_ADAPTER_DESC desc{};
				if (SUCCEEDED(adp->GetDesc(&desc))) {
					char gpuName[128]{};
					WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, gpuName, sizeof(gpuName), nullptr, nullptr);
					const uint32_t vramMB = static_cast<uint32_t>(desc.DedicatedVideoMemory / (1024ull * 1024ull));
					IssueReportRecordGpuInfo(gpuName, desc.VendorId, desc.DeviceId, vramMB);
				}
				adp->Release();
			}
			dxgiDev->Release();
		}
	}
	DebugSessionSetHwnd(m_hwnd);
	DebugSessionRecordSwapMeta(w, h, SwapBufferCount(), m_curMaxLatency, m_swapChainHasTearing,
	                           m_isExclusiveFs.load(std::memory_order_relaxed), m_hasWaitableLatency, IsVirtualGpu(), !IsVirtualGpu());
	DebugSessionRecordResetEvent(w, h, !m_isExclusiveFs.load(std::memory_order_relaxed),
	                             m_isExclusiveFs.load(std::memory_order_relaxed), static_cast<uint32_t>(hr), "SwapInit");
	if (FAILED(hr) || !m_bbRtv) {
		LogError("D3D11Presenter: backbuffer RTV creation failed (%ux%u, hr=0x%08X)", w, h, static_cast<unsigned>(hr));
		return false;
	}
	return true;
}

void D3D11Presenter::ReleaseBackbuffer()
{
	m_exec.InvalidateReplayCl();
	m_exec.ClearBoundTargets();
	if (m_msaaResolveSrv) { m_msaaResolveSrv->Release(); m_msaaResolveSrv = nullptr; }
	if (m_msaaResolveTex) { m_msaaResolveTex->Release(); m_msaaResolveTex = nullptr; }
	if (m_msaaResolveRtv) { m_msaaResolveRtv->Release(); m_msaaResolveRtv = nullptr; }
	m_msaaResolveW = m_msaaResolveH = 0;
	if (auto ovFn = m_overlayFn.load(std::memory_order_acquire)) ovFn(m_dev, m_ctx, nullptr, 0u, 0u);
	if (m_ctx) m_ctx->OMSetRenderTargets(0, nullptr, nullptr);
	if (m_bbRtv) { m_bbRtv->Release(); m_bbRtv = nullptr; }
	if (m_bbTex) { m_bbTex->Release(); m_bbTex = nullptr; }
	if (m_ctx) {
		m_ctx->ClearState();
		m_exec.MarkBindCacheDirty();
		// Drain in-flight GPU work before FSE/ResizeBuffers transitions so AMD Polaris never TDRs on SetFullscreenState(FALSE).
		if (m_dev && !IsDeviceRemoved()) {
			D3D11_QUERY_DESC qd{ D3D11_QUERY_EVENT, 0u };
			ID3D11Query *idleQ = nullptr;
			if (SUCCEEDED(m_dev->CreateQuery(&qd, &idleQ)) && idleQ) {
				m_ctx->End(idleQ);
				m_ctx->Flush();
				const uint64_t t0 = GetTickCount64();
				BOOL done = FALSE;
				for (;;) {
					const HRESULT hr = m_ctx->GetData(idleQ, &done, sizeof(done), 0);
					if (hr == S_OK && done) break;
					if (FAILED(hr)) {
						if (IsTextureDeviceLoss(hr)) HandleDeviceLoss("ReleaseBackbuffer", hr, m_dev->GetDeviceRemovedReason());
						break;
					}
					RenderHeartbeat();
					if (IsDeviceRemoved() || m_stop.load(std::memory_order_acquire) || (GetTickCount64() - t0) >= 250ull)
						break;
					Sleep(1);
				}
				idleQ->Release();
			} else {
				m_ctx->Flush();
			}
		} else {
			m_ctx->Flush();
		}
	}
}

void D3D11Presenter::WaitWithMsgPump(HANDLE ev)
{
	if (!ev) return;
	const DebugTimer wait{ev == m_evSyncDone ? TickActivity::Sync :
	                      ev == m_evMainPaused ? TickActivity::MainPause : TickActivity::Submit};
	const uint64_t t0 = GetTickCount64();
	bool warned = false;
	for (;;) {
		// Pump QS_SENDMESSAGE so DWM/DXGI cross-thread SendMessage during Present never deadlocks.
		const DWORD r = MsgWaitForMultipleObjects(1, &ev, FALSE, 50, QS_SENDMESSAGE);
		if (r == WAIT_OBJECT_0)
			return;
		if (!warned && (GetTickCount64() - t0) > 1500ull) {
			warned = true;
			const uint64_t hbAge = GetTickCount64() - m_heartbeatMs.load(std::memory_order_acquire);
			LogWarn("WaitWithMsgPump stalled >1.5s (isSync=%d nextSlot=%d qCount=%d replaySlot=%d inPresent=%d hasSync=%d hbAge=%llu)",
			        (ev == m_evSyncDone) ? 1 : 0, m_nextSlot, m_qCount, m_replaySlot,
			        m_inPresent.load(std::memory_order_acquire) ? 1 : 0,
			        m_syncFn ? 1 : 0, static_cast<unsigned long long>(hbAge));
		}
		// PeekMessage with PM_NOREMOVE dispatches cross-thread sent messages without dequeuing WM_QUIT/posted input.
		MSG msg{};
		PeekMessageA(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
		if (m_stop.load(std::memory_order_acquire))
			return;
	}
}

FrameCmdBuffer &D3D11Presenter::AcquireWriteSlot(int &outSlot)
{
	// Scan for an already-free slot first so SimThread never stalls on a pinned m_replaySlot during offscreen flushes.
	int slot = -1;
	for (int i = 0; i < kNumSlots; ++i) {
		const int cand = (m_nextSlot + i) % kNumSlots;
		if (m_slotFree[cand].load(std::memory_order_acquire)) {
			slot = cand;
			break;
		}
	}
	if (slot < 0 && m_stop.load(std::memory_order_acquire))
		slot = m_nextSlot;
	if (slot < 0) {
		// Wait on ALL kNumSlots free-events simultaneously (bWaitAll=FALSE): even if RenderThread pins
		// any slot as m_replaySlot concurrently, the other 3 slots still complete and wake us immediately
		// (mathematically eliminates ABBA deadlock on a newly-pinned replaySlot).
		const uint64_t t0 = GetTickCount64();
		bool warned = false;
		for (;;) {
			const DWORD r = MsgWaitForMultipleObjects(kNumSlots, m_slotEvents.free, FALSE, 50, QS_SENDMESSAGE);
			if (r >= WAIT_OBJECT_0 && r < WAIT_OBJECT_0 + static_cast<DWORD>(kNumSlots)) {
				slot = static_cast<int>(r - WAIT_OBJECT_0);
				break;
			}
			if (!warned && (GetTickCount64() - t0) > 1500ull) {
				warned = true;
				const uint64_t hbAge = GetTickCount64() - m_heartbeatMs.load(std::memory_order_acquire);
				LogWarn("AcquireWriteSlot stalled >1.5s (nextSlot=%d qCount=%d replaySlot=%d inPresent=%d hasSync=%d hbAge=%llu)",
				        m_nextSlot, m_qCount, m_replaySlot,
				        m_inPresent.load(std::memory_order_acquire) ? 1 : 0,
				        m_syncFn ? 1 : 0, static_cast<unsigned long long>(hbAge));
			}
			MSG msg{};
			PeekMessageA(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
			if (m_stop.load(std::memory_order_acquire)) {
				slot = m_nextSlot;
				break;
			}
		}
	}
	const auto index = static_cast<unsigned>(slot) % kNumSlots;
	m_nextSlot = (index + 1u) % kNumSlots;
	FrameCmdBuffer &buf = m_cmdBufs[index];
	buf.Reset(++m_seq);
	outSlot = static_cast<int>(index);
	return buf;
}

size_t D3D11Presenter::TrimIdleArenaMemory(int activeWriteSlot)
{
	// Only slots the presenter already handed back (and not currently recorded by SimThread) qualify:
	// a queued or pinned-replay slot still owns the memory RenderThread walks through its command stream.
	// ReleaseCommandSlot() leaves old m_cmdBytes/m_arenaBytes intact until AcquireWriteSlot(), so reset
	// each idle slot before releasing its excess arena/cmd storage.
	size_t released = 0u;
	for (int i = 0; i < kNumSlots; ++i) {
		if (i == activeWriteSlot || !m_slotFree[i].load(std::memory_order_acquire))
			continue;
		const size_t beforeCap = m_cmdBufs[i].ArenaCap();
		m_cmdBufs[i].Reset(0u);
		if (beforeCap > m_cmdBufs[i].ArenaCap())
			released += beforeCap - m_cmdBufs[i].ArenaCap();
		released += m_cmdBufs[i].ReleaseIdleMemory(true);
	}
	return released;
}

void D3D11Presenter::SubmitSlot(int slot, ID3D11ShaderResourceView *colorSrv, ID3D11RenderTargetView *mainRtv,
                                bool isMinimized, DeferredReleaseQueue *releaseQueue, uint64_t frameId,
                                bool allowReplay, bool preserveReplay)
{
	if (slot < 0 || slot >= kNumSlots)
		return;
	if (colorSrv) colorSrv->AddRef();
	if (mainRtv)  mainRtv->AddRef();
	AcquireSRWLockExclusive(&m_queueLock);
	m_slotFree[slot].store(false, std::memory_order_release);
	const HANDLE executed = m_slotEvents.Begin(slot, g_cfg.asyncPresent);

	m_pendingWork[m_qTail] = { slot, colorSrv, mainRtv, releaseQueue, frameId, isMinimized, allowReplay, preserveReplay, executed };
	m_qTail = (m_qTail + 1) % kNumSlots;
	++m_qCount;
	m_hasPendingWork.store(true, std::memory_order_release);
	ReleaseSRWLockExclusive(&m_queueLock);
	SetEvent(m_evWake);

	if (executed) WaitWithMsgPump(executed);
}

void D3D11Presenter::DrainStaticUploadsSync()
{
	if (!m_thread || !m_hasStaticUploads.load(std::memory_order_acquire))
		return;
	RunSyncOnRenderThread([](void *, ID3D11Device *, ID3D11DeviceContext *) {}, nullptr, /*preserveReplay=*/true);
}

void D3D11Presenter::RunSyncOnRenderThread(SyncTaskFn fn, void *user, bool preserveReplay)
{
	if (!fn || !m_thread || m_inSyncWait || m_stop.load(std::memory_order_acquire))
		return;
	m_inSyncWait = true;
	ResetEvent(m_evSyncDone);
	AcquireSRWLockExclusive(&m_queueLock);
	m_syncFn             = fn;
	m_syncUser           = user;
	m_syncPreserveReplay = preserveReplay;
	m_hasPendingWork.store(true, std::memory_order_release);
	ReleaseSRWLockExclusive(&m_queueLock);
	SetEvent(m_evWake);
	WaitWithMsgPump(m_evSyncDone);
	m_inSyncWait = false;
}

void D3D11Presenter::BeginSubmitSlotWithSync(int slot, ID3D11RenderTargetView *mainRtv,
                                             DeferredReleaseQueue *releaseQueue, uint64_t frameId,
                                             bool preserveReplay, SyncTaskFn fn, void *user, bool traceReadback)
{
	if (!fn || !CanSubmitSync())
		return;
	if (slot >= 0 && slot < kNumSlots && mainRtv) mainRtv->AddRef();
	m_inSyncWait = true;
	ResetEvent(m_evSyncDone);
	// Enqueue flush WorkItem AND sync readback atomically under one lock so RenderThread never sneaks a
	// 1080p Replay + Present frame between the offscreen flush and CopySubresourceRegion/Map(READ).
	AcquireSRWLockExclusive(&m_queueLock);
	if (slot >= 0 && slot < kNumSlots) {
		m_slotFree[slot].store(false, std::memory_order_release);
		m_slotEvents.Begin(slot, true);
		m_pendingWork[m_qTail] = { slot, nullptr, mainRtv, releaseQueue, frameId, true, false, preserveReplay };
		if (traceReadback) m_pendingWork[m_qTail].readbackQueued = ReadbackQpc();
		m_qTail = (m_qTail + 1) % kNumSlots;
		++m_qCount;
	}
	m_syncFn             = fn;
	m_syncUser           = user;
	m_syncPreserveReplay = preserveReplay;
	m_hasPendingWork.store(true, std::memory_order_release);
	ReleaseSRWLockExclusive(&m_queueLock);
	SetEvent(m_evWake);
}

void D3D11Presenter::WaitSyncDone()
{
	if (!m_inSyncWait)
		return;
	WaitWithMsgPump(m_evSyncDone);
	m_inSyncWait = false;
}

void D3D11Presenter::AcquireBackbuffer()
{
	if (m_bbRtv) { m_bbRtv->Release(); m_bbRtv = nullptr; }
	if (m_bbTex) { m_bbTex->Release(); m_bbTex = nullptr; }
	if (!m_swapChain || !m_dev || IsDeviceRemoved() || m_needSwapRecreate.load(std::memory_order_acquire)) return;
	if (SUCCEEDED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(&m_bbTex))) && m_bbTex)
		m_dev->CreateRenderTargetView(m_bbTex, nullptr, &m_bbRtv);
	m_replayMatchSwap     = false;
	m_presPaceDelayMs     = 0.0f;
	m_localEmaPresMs      = 0.0f;
	m_localEmaPaceWaitMs  = 0.0f;
	m_framePaceWaitQpc    = 0LL;
	m_gpuBoundState.Reset();
	m_repGpuMs.store(0.0f, std::memory_order_relaxed);
	m_repTsFrameId[0] = m_repTsFrameId[1] = UINT64_MAX;
	m_gpuPaceCompletedSeq = m_gpuPaceIssuedSeq;
}

void D3D11Presenter::Drain()
{
	if (!m_thread)
		return;
	RunSyncOnRenderThread([](void *, ID3D11Device *, ID3D11DeviceContext *ctx) {
		if (ctx) ctx->Flush();
	}, nullptr);
}

bool D3D11Presenter::ExecuteReadbackNow(ID3D11Device *dev, ID3D11DeviceContext *dctx,
                                        ID3D11Texture2D *tex, uint32_t subres, uint32_t w, uint32_t h,
                                        uint8_t *dst, uint32_t dstPitch, ReadbackTimes *times,
                                        bool allowInterleave)
{
	if (!dev || !dctx || !tex || !dst || w == 0 || h == 0 || IsDeviceRemoved())
		return false;
	D3D11_TEXTURE2D_DESC td{};
	tex->GetDesc(&td);
	if (td.MipLevels == 0u || subres / td.MipLevels >= td.ArraySize)
		return false;
	const UINT level = subres % td.MipLevels;
	if (w != (std::max)(1u, td.Width >> level) || h != (std::max)(1u, td.Height >> level))
		return false;
	const auto mip = GetReadbackFootprint(td.Format, w, h);
	if (!m_rbStaging.Ensure(dev, td.Format, mip)) return false;
	auto *staging = m_rbStaging.Get();
	LARGE_INTEGER stamp{};
	if (times && QueryPerformanceCounter(&stamp)) times->beforeCopy = stamp.QuadPart;
	if (td.SampleDesc.Count > 1u) {
		auto *resolved = m_rbStaging.AcquireResolveTarget(dev, td.Format, td.Width, td.Height);
		if (!resolved) return false;
		dctx->ResolveSubresource(resolved, 0, tex, subres, td.Format);
		tex = resolved;
		subres = 0u;
	}
	if (times && m_readbackSubmit.execEnd) {
		times->submit = m_readbackSubmit;
		times->submit.copyStart = ReadbackQpc();
	}
	dctx->CopySubresourceRegion(staging, 0, 0, 0, 0, tex, subres, nullptr);
	LARGE_INTEGER rbT0{};
	QueryPerformanceCounter(&rbT0);
	const bool inReadbackBurst = (m_lastReadbackDoneQpc > 0) &&
	                             ((rbT0.QuadPart - m_lastReadbackDoneQpc) < (m_qpcFreq * 5LL) / 1000LL) &&
	                             ((rbT0.QuadPart - m_lastPresentQpc) < (m_qpcFreq * 16LL) / 1000LL);
	const bool canInterleave = allowInterleave && !inReadbackBurst && (m_lastGpuMs <= 12.0f) &&
	                           (m_replaySlot >= 0) && m_cachedFocused && g_cfg.decoupledTick &&
	                           g_cfg.cameraInterp && (GetMaxFps() == 0u || GetMaxFps() > g_cfg.simHz) &&
	                           SentinelLevel() >= DegradeLevel::kL4UniversalUltra &&
	                           !m_deviceRemoved.load(std::memory_order_acquire);
	D3D11_MAPPED_SUBRESOURCE ms{};
	HRESULT hr = E_FAIL;
	// Wall time to mapped pixels includes any replay interleaved while the GPU is busy.
	if (times && QueryPerformanceCounter(&stamp)) times->mapBegin = stamp.QuadPart;
	if (canInterleave) {
		dctx->Flush();
		LARGE_INTEGER rbNow{};
		const int64_t fastPollLimit = (m_qpcFreq * 2LL) / 1000LL; // 2.0 ms fast-poll before interleaving a live Replay frame
		int64_t nextReplayQpc = rbT0.QuadPart + fastPollLimit;
		uint32_t interleaved = 0u;
		for (;;) {
			if (IsDeviceRemoved()) return false;
			hr = dctx->Map(staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &ms);
			if (hr != DXGI_ERROR_WAS_STILL_DRAWING) break;
			QueryPerformanceCounter(&rbNow);
			if (rbNow.QuadPart < nextReplayQpc) {
				YieldProcessor();
				continue;
			}
			RenderHeartbeat();
			// Cap to at most 1 interleaved Replay per readback so busy GPUs never starve SimHz.
			if (interleaved >= 1u || m_stop.load(std::memory_order_acquire) || !ExecuteDecoupledReplay(false)) {
				if (IsDeviceRemoved()) return false;
				hr = dctx->Map(staging, 0, D3D11_MAP_READ, 0, &ms);
				break;
			}
			++interleaved;
			QueryPerformanceCounter(&rbNow);
			nextReplayQpc = rbNow.QuadPart + fastPollLimit;
		}
	} else {
		hr = dctx->Map(staging, 0, D3D11_MAP_READ, 0, &ms);
	}
	if (times && QueryPerformanceCounter(&stamp)) times->mapEnd = stamp.QuadPart;
	if (FAILED(hr))
		return false;
	const uint32_t copyRow = (std::min)(dstPitch, static_cast<uint32_t>(ms.RowPitch));
	for (uint32_t y = 0; y < mip.rows; ++y) {
		memcpy(dst + static_cast<size_t>(y) * dstPitch,
		       static_cast<const uint8_t *>(ms.pData) + static_cast<size_t>(y) * ms.RowPitch,
		       copyRow);
	}
	dctx->Unmap(staging, 0);
	LARGE_INTEGER rbDone{};
	QueryPerformanceCounter(&rbDone);
	m_lastReadbackDoneQpc = rbDone.QuadPart;
	return true;
}

bool D3D11Presenter::ExecuteBufReadbackNow(ID3D11Device *dev, ID3D11DeviceContext *dctx,
                                           ID3D11Buffer *buf, uint32_t size, uint8_t *dst,
                                           ReadbackTimes *times)
{
	if (!dev || !dctx || !buf || !dst || size == 0u || IsDeviceRemoved())
		return false;
	D3D11_BUFFER_DESC srcDesc{};
	buf->GetDesc(&srcDesc);
	const uint32_t copyBytes = (std::min)(size, srcDesc.ByteWidth);
	if (copyBytes == 0u || !m_rbBufStaging.Ensure(dev, copyBytes))
		return false;
	ID3D11Buffer *stg = m_rbBufStaging.Get();
	D3D11_BOX srcBox{ 0u, 0u, 0u, copyBytes, 1u, 1u };
	LARGE_INTEGER t{};
	if (times && QueryPerformanceCounter(&t)) times->beforeCopy = t.QuadPart;
	dctx->CopySubresourceRegion(stg, 0u, 0u, 0u, 0u, buf, 0u, &srcBox);
	D3D11_MAPPED_SUBRESOURCE ms{};
	if (times && QueryPerformanceCounter(&t)) times->mapBegin = t.QuadPart;
	const HRESULT mapped = dctx->Map(stg, 0, D3D11_MAP_READ, 0, &ms);
	if (times && QueryPerformanceCounter(&t)) times->mapEnd = t.QuadPart;
	if (FAILED(mapped) || !ms.pData)
		return false;
	memcpy(dst, ms.pData, copyBytes);
	dctx->Unmap(stg, 0);
	LARGE_INTEGER rbDone{};
	QueryPerformanceCounter(&rbDone);
	m_lastReadbackDoneQpc = rbDone.QuadPart;
	return true;
}

bool D3D11Presenter::ReadbackTexToCpu(ID3D11Texture2D *tex, uint32_t subres, uint32_t w, uint32_t h,
                                      uint8_t *dst, uint32_t dstPitch, bool preserveReplay, bool resolveMain, ReadbackTimes *times)
{
	if (!tex || !dst || w == 0 || h == 0 || IsDeviceRemoved())
		return false;
	struct RbCtx {
		D3D11Presenter  *self;
		ID3D11Texture2D *tex;
		uint32_t         subres, w, h, dstPitch;
		uint8_t         *dst;
		ReadbackTimes   *times;
		bool             resolveMain, ok;
	} ctx{ this, tex, subres, w, h, dstPitch, dst, times, resolveMain, false };
	RunSyncOnRenderThread([](void *u, ID3D11Device *dev, ID3D11DeviceContext *dctx) {
		auto *c = static_cast<RbCtx *>(u);
		ID3D11Texture2D *src = c->resolveMain ? c->self->ResolveMainReadbackTex(c->tex, c->w, c->h) : c->tex;
		c->ok = c->self->ExecuteReadbackNow(dev, dctx, src, (src != c->tex) ? 0u : c->subres, c->w, c->h, c->dst, c->dstPitch, c->times);
	}, &ctx, preserveReplay);
	return ctx.ok;
}

bool D3D11Presenter::CheckHeartbeatStalled() const
{
	if (!m_inPresent.load(std::memory_order_acquire))
		return false;
	const uint64_t hb = m_heartbeatMs.load(std::memory_order_acquire);
	return (GetTickCount64() - hb) > kStallLimitMs;
}

void D3D11Presenter::OnRenderThreadCrash(DWORD exCode)
{
	LogError("D3D11Presenter: RenderThread exception 0x%08lX -> marking device lost and unblocking SimThread",
	         static_cast<unsigned long>(exCode));
	m_stop.store(true, std::memory_order_release);
	m_deviceRemoved.store(true, std::memory_order_release);
	m_hasPendingWork.store(false, std::memory_order_release);
	AcquireSRWLockExclusive(&m_queueLock);
	for (int i = 0; i < kNumSlots; ++i) {
		m_slotFree[i].store(true, std::memory_order_release);
		if (m_slotEvents.free[i]) SetEvent(m_slotEvents.free[i]);
		if (m_slotEvents.executed[i]) SetEvent(m_slotEvents.executed[i]);
	}
	while (m_qCount > 0) {
		m_slotEvents.Complete(m_pendingWork[m_qHead].executed);
		m_qHead = (m_qHead + 1) % kNumSlots;
		--m_qCount;
	}
	m_syncFn = nullptr;
	m_syncUser = nullptr;
	ReleaseSRWLockExclusive(&m_queueLock);
	if (m_evSyncDone)   SetEvent(m_evSyncDone);
	if (m_evMainPaused) SetEvent(m_evMainPaused);
	SentinelOnTdr();
}

DWORD WINAPI D3D11Presenter::ThreadEntry(LPVOID param)
{
	auto *self = static_cast<D3D11Presenter *>(param);
	__try {
		self->ThreadLoop();
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		self->OnRenderThreadCrash(GetExceptionCode());
	}
	return 0;
}

void D3D11Presenter::SetCursorImage(ID3D11ShaderResourceView *srv, UINT w, UINT h, int hotX, int hotY)
{
	if (srv) srv->AddRef();
	ID3D11ShaderResourceView *old = nullptr;
	AcquireSRWLockExclusive(&m_cursorLock);
	old = m_cursorSrv; m_cursorSrv = srv; m_cursorW = w; m_cursorH = h; m_cursorHotX = hotX; m_cursorHotY = hotY;
	ReleaseSRWLockExclusive(&m_cursorLock);
	if (old) old->Release();
}
void D3D11Presenter::SetCursorPos(int x, int y) { m_cursorX.store(x, std::memory_order_relaxed); m_cursorY.store(y, std::memory_order_relaxed); }
void D3D11Presenter::SetCursorVisible(bool vis)
{
	const bool prev = m_cursorVis.exchange(vis, std::memory_order_acq_rel);
	if (vis && !prev)
		m_cursorCheckDue.store(true, std::memory_order_release);
}

void D3D11Presenter::HandleDeviceLoss(const char *source, HRESULT hr, HRESULT reason)
{
	if (m_deviceRemoved.exchange(true, std::memory_order_acq_rel)) return;
	Diag().dxgiErr.fetch_add(1u, std::memory_order_relaxed);
	m_gpuPaceCompletedSeq = m_gpuPaceIssuedSeq;
	bool canRecover = false;
	AcquireSRWLockExclusive(&m_lossLock);
	canRecover = m_lossState.RecordDeviceLossOnce(GetTickCount64());
	ReleaseSRWLockExclusive(&m_lossLock);
	if (FAILED(hr))
		LogError("D3D11Presenter: %s device lost (hr=0x%08X, reason=0x%08X, recovery=%d)",
		         source, static_cast<unsigned>(hr), static_cast<unsigned>(reason), canRecover ? 1 : 0);
	else
		LogError("D3D11Presenter: %s device lost (reason=0x%08X, recovery=%d)",
		         source, static_cast<unsigned>(reason), canRecover ? 1 : 0);
	EnableTextureBackupAfterLoss();
	SentinelOnTdr();
}

HRESULT D3D11Presenter::EvaluateCooperativeLevel()
{
	if (!IsDeviceRemoved())
		return D3D_OK;
	const uint64_t now = GetTickCount64();
	AcquireSRWLockExclusive(&m_lossLock);
	if (m_lossState.phase == DeviceLossPhase::kHealthy)
		m_lossState.OnDeviceLost(now);
	const HRESULT hr = m_lossState.EvaluateCooperativeLevel(now);
	ReleaseSRWLockExclusive(&m_lossLock);
	return hr;
}

bool D3D11Presenter::CanRecoverFromDeviceLoss()
{
	if (!IsDeviceRemoved())
		return false;
	const uint64_t now = GetTickCount64();
	AcquireSRWLockExclusive(&m_lossLock);
	if (m_lossState.phase == DeviceLossPhase::kHealthy)
		m_lossState.OnDeviceLost(now);
	const bool ok = m_lossState.CanAttemptReset(now);
	ReleaseSRWLockExclusive(&m_lossLock);
	return ok;
}

bool D3D11Presenter::RecreateDeviceAfterLoss(UINT width, UINT height,
                                             void (*beforeInit)(void *), void *beforeInitUser)
{
	HWND hwnd = m_hwnd;
	const UINT w = (width >= 64u) ? width : ((m_swapW >= 64u) ? m_swapW : 640u);
	const UINT h = (height >= 64u) ? height : ((m_swapH >= 64u) ? m_swapH : 480u);
	LogWarn("D3D11Presenter: recreating D3D11 device & swapchain after TDR (%ux%u)", w, h);
	Shutdown();
	if (beforeInit) beforeInit(beforeInitUser);
	m_textureLoss.Reset();
	m_deviceRemoved.store(false, std::memory_order_release);
	m_needSwapRecreate.store(false, std::memory_order_release);
	m_fseSyncDue.store(false, std::memory_order_release);
	m_isExclusiveFs.store(false, std::memory_order_release);
	if (Init(hwnd, w, h)) {
		AcquireSRWLockExclusive(&m_lossLock);
		m_lossState.OnResetSucceeded();
		ReleaseSRWLockExclusive(&m_lossLock);
		LogInfo("D3D11Presenter: D3D11 device recovery succeeded (%ux%u)", w, h);
		return true;
	}
	m_deviceRemoved.store(true, std::memory_order_release);
	AcquireSRWLockExclusive(&m_lossLock);
	const bool retry = m_lossState.OnResetFailed(GetTickCount64());
	const uint32_t attempts = m_lossState.failedResets;
	ReleaseSRWLockExclusive(&m_lossLock);
	LogError("D3D11Presenter: D3D11 device recovery failed (%ux%u, attempt %u%s)", w, h, attempts, retry ? "" : ", giving up");
	return false;
}

void D3D11Presenter::NoteSwapChainLoss(const char *source, HRESULT hr)
{
	RestoreHwFseGamma();
	const HRESULT reason = m_dev ? m_dev->GetDeviceRemovedReason() : hr;
	if (FAILED(reason)) {
		HandleDeviceLoss(source, hr, reason);
		return;
	}
	// A display/MUX switch can invalidate just the swap chain. Never clear a concurrent device loss.
	if (!IsDeviceRemoved() && !m_needSwapRecreate.exchange(true, std::memory_order_acq_rel)) {
		m_fseSyncDue.store(true, std::memory_order_release);
		LogWarn("D3D11Presenter: %s invalidated swapchain (hr=0x%08X, reason=0x%08X) -> auto-recreating",
		        source, static_cast<unsigned>(hr), static_cast<unsigned>(reason));
	}
}

void D3D11Presenter::PresentBackbuffer(ID3D11ShaderResourceView *colorSrv, bool fromReplay, bool endRepTs, int releaseSlot)
{
	if (!m_swapChain || !m_bbRtv || IsDeviceRemoved()) {
		if (endRepTs && m_ctx && m_repTsEnd[m_repTsWriteIdx] && m_repTsDisjoint[m_repTsWriteIdx]) {
			m_ctx->End(m_repTsEnd[m_repTsWriteIdx]);
			m_ctx->End(m_repTsDisjoint[m_repTsWriteIdx]);
			m_repTsIssued[m_repTsWriteIdx] = true;
			m_repTsWriteIdx ^= 1u;
		}
		if (releaseSlot >= 0) ReleaseCommandSlot(releaseSlot);
		return;
	}

	m_lastPresentDirectBb = (colorSrv == nullptr);
	// When colorSrv == nullptr, Execute() already rendered directly into m_bbRtv (zero 1080p CopyResource!).
	if (colorSrv) {
		if (ID3D11ShaderResourceView *resSrv = m_exec.LastResolvedMainSrv()) colorSrv = resSrv;
		const bool gammaActive = NeedsShaderGamma();
		if (gammaActive) SyncGammaLutOnRenderThread();
		bool copied = false;
		bool sourceMsaa = false;
		if (m_bbTex && colorSrv == m_replayColorSrv && m_replayColorTex && m_replayMatchSwap) {
			if (gammaActive) m_exec.BlitToBackbuffer(m_bbRtv, m_swapW, m_swapH, colorSrv, true, true);
			else             m_ctx->CopyResource(m_bbTex, m_replayColorTex);
			copied = true;
		} else if (m_bbTex) {
			ID3D11Resource *srcRes = nullptr;
			colorSrv->GetResource(&srcRes);
			if (srcRes) {
				ID3D11Texture2D *srcTex = nullptr;
				if (SUCCEEDED(srcRes->QueryInterface(IID_PPV_ARGS(&srcTex))) && srcTex) {
					D3D11_TEXTURE2D_DESC td{};
					srcTex->GetDesc(&td);
					sourceMsaa = td.SampleDesc.Count > 1u;
					const bool exact1to1 = (td.Width == m_swapW && td.Height == m_swapH && td.Format == DXGI_FORMAT_B8G8R8A8_UNORM && td.MipLevels == 1u && td.ArraySize == 1u);
					if (!gammaActive && exact1to1) {
						if (sourceMsaa) m_exec.ResolveColour(srcTex, 0u, m_bbTex, 0u, m_bbRtv);
						else                          m_ctx->CopyResource(m_bbTex, srcTex);
						copied = true;
					} else if (td.SampleDesc.Count > 1u && td.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
						if (!m_msaaResolveTex || m_msaaResolveW != td.Width || m_msaaResolveH != td.Height) {
							if (m_msaaResolveSrv) { m_msaaResolveSrv->Release(); m_msaaResolveSrv = nullptr; }
							if (m_msaaResolveTex) { m_msaaResolveTex->Release(); m_msaaResolveTex = nullptr; }
							D3D11_TEXTURE2D_DESC rtd{ td.Width, td.Height, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0 };
							if (m_msaaResolveRtv) { m_msaaResolveRtv->Release(); m_msaaResolveRtv = nullptr; }
							if (SUCCEEDED(m_dev->CreateTexture2D(&rtd, nullptr, &m_msaaResolveTex)) && m_msaaResolveTex) {
								if (m_exec.CanResolveByLight()) m_dev->CreateRenderTargetView(m_msaaResolveTex, nullptr, &m_msaaResolveRtv);
								m_dev->CreateShaderResourceView(m_msaaResolveTex, nullptr, &m_msaaResolveSrv);
								m_msaaResolveW = td.Width; m_msaaResolveH = td.Height;
							}
						}
						if (m_msaaResolveTex && m_msaaResolveSrv) {
							m_exec.ResolveColour(srcTex, 0u, m_msaaResolveTex, 0u, m_msaaResolveRtv);
							m_exec.BlitToBackbuffer(m_bbRtv, m_swapW, m_swapH, m_msaaResolveSrv, gammaActive, td.Width == m_swapW && td.Height == m_swapH);
							copied = true;
						} else if (exact1to1) {
							m_ctx->ResolveSubresource(m_bbTex, 0u, srcTex, 0u, td.Format);
							copied = true;
						}
					} else if (gammaActive && exact1to1 && td.SampleDesc.Count == 1u) {
						m_exec.BlitToBackbuffer(m_bbRtv, m_swapW, m_swapH, colorSrv, true, true);
						copied = true;
					}
					srcTex->Release();
				}
				srcRes->Release();
			}
		}
		// The ordinary blit shader requires a single-sample SRV, even when intermediate allocation failed.
		if (!copied && !sourceMsaa)
			m_exec.BlitToBackbuffer(m_bbRtv, m_swapW, m_swapH, colorSrv, gammaActive, false);
	}
	if (auto ovFn = m_overlayFn.load(std::memory_order_acquire); ovFn && (UiIsHudVisible() || UiIsMenuOpen())) {
		ovFn(m_dev, m_ctx, m_bbRtv, m_swapW, m_swapH);
		m_exec.MarkBindCacheDirty();
	}
	if (m_cursorVis.load(std::memory_order_acquire)) {
		// In windowed/borderless Flip-Model, Windows already draws the native hardware OS cursor when
		// CURSOR_SHOWING is set; debounce rapid chat/UI hover cursor swaps to avoid software blit flicker (#15).
		const uint64_t nowMs = GetTickCount64();
		const bool forcePoll = m_cursorCheckDue.exchange(false, std::memory_order_acq_rel);
		if (forcePoll || !m_osCursorState.initialized || (nowMs - m_lastCursorCheckMs >= m_osCursorState.PollIntervalMs())) {
			m_lastCursorCheckMs = nowMs;
			CURSORINFO ci{};
			ci.cbSize = sizeof(ci);
			const bool ok = (GetCursorInfo(&ci) != FALSE);
			const bool showing = ok && ((ci.flags & CURSOR_SHOWING) != 0);
			const uintptr_t handle = ok ? reinterpret_cast<uintptr_t>(ci.hCursor) : 0u;
			m_shouldBlitCursor = m_osCursorState.Update(ok, showing, handle);
		}
		if (m_shouldBlitCursor) {
			ID3D11ShaderResourceView *cSrv = nullptr;
			UINT cw = 0, ch = 0;
			int hx = 0, hy = 0;
			AcquireSRWLockShared(&m_cursorLock);
			cSrv = m_cursorSrv;
			if (cSrv) cSrv->AddRef();
			cw = m_cursorW; ch = m_cursorH;
			hx = m_cursorHotX; hy = m_cursorHotY;
			ReleaseSRWLockShared(&m_cursorLock);
			if (cSrv && cw > 0 && ch > 0) {
				int cx = m_cursorX.load(std::memory_order_relaxed);
				int cy = m_cursorY.load(std::memory_order_relaxed);
				POINT pt{};
				if (m_hwnd && GetCursorPos(&pt) && ScreenToClient(m_hwnd, &pt)) {
					cx = pt.x;
					cy = pt.y;
				}
				m_exec.BlitCursorOverlay(m_bbRtv, m_swapW, m_swapH, cSrv, cx - hx, cy - hy, cw, ch);
			}
			if (cSrv) cSrv->Release();
		}
	} else if (m_osCursorState.initialized) {
		m_osCursorState.OnCursorHidden();
		m_shouldBlitCursor = false;
	}
	if (endRepTs && m_ctx && m_repTsEnd[m_repTsWriteIdx] && m_repTsDisjoint[m_repTsWriteIdx]) {
		m_ctx->End(m_repTsEnd[m_repTsWriteIdx]);
		m_ctx->End(m_repTsDisjoint[m_repTsWriteIdx]);
		m_repTsIssued[m_repTsWriteIdx] = true;
		m_repTsWriteIdx ^= 1u;
	}
	UINT flags = 0;
	const int noTear = m_noTearFrames.load(std::memory_order_acquire);
	const uint32_t curCap = GetMaxFps();
	const bool needTear = (curCap == 0u || curCap > m_displayRefreshHz);
	if (noTear > 0)
		m_noTearFrames.store(noTear - 1, std::memory_order_release);
	else if (!m_isExclusiveFs.load(std::memory_order_acquire) && m_swapChainHasTearing && g_cfg.allowTearing &&
	         m_cachedFocused && !m_focusInvalidated.load(std::memory_order_acquire) && needTear)
		flags = DXGI_PRESENT_ALLOW_TEARING;

	float presMs = 0.0f;
	int64_t endQpc = 0;
	// Only compositing can still use the command slot. DXGI reads the finished backbuffer.
	if (releaseSlot >= 0) ReleaseCommandSlot(releaseSlot);
	if (m_needSwapRecreate.load(std::memory_order_acquire)) { UpdateRenderFps(fromReplay ? m_lastRepExecMs : m_lastRenderMs, 0.0f, endQpc, fromReplay, E_FAIL); return; }
	const HRESULT hr = PresentSwapChain(flags, fromReplay && (noTear == 0), true, presMs, endQpc);
	g_stallProgress.Present(static_cast<uint32_t>(GetTickCount64()), static_cast<uint32_t>(m_lastFrameId),
	                        fromReplay, IsSubmittedPresent(hr));
	if (curCap != 0u || !IsHybridGpu() || m_isExclusiveFs.load(std::memory_order_relaxed)) {
		m_presPaceDelayMs = 0.0f;
	} else if (fromReplay && noTear == 0) {
		m_presPaceDelayMs = UpdateHybridPresentPaceDelayMs(m_presPaceDelayMs, presMs);
	}
	m_localEmaPresMs = (m_localEmaPresMs <= 0.0f) ? presMs : (m_localEmaPresMs * 0.9f + presMs * 0.1f);
	if (IsSubmittedPresent(hr)) ++m_localPresentBatch;
	if (!fromReplay || m_localPresentBatch >= 64u) {
		m_presentCount.fetch_add(m_localPresentBatch, std::memory_order_relaxed);
		m_localPresentBatch = 0u;
		m_emaPresentMs.store(m_localEmaPresMs, std::memory_order_relaxed);
	}

	if (IsSwapChainDeviceLoss(hr))
		NoteSwapChainLoss("Present", hr);
	UpdateRenderFps(fromReplay ? m_lastRepExecMs : m_lastRenderMs, presMs, endQpc, fromReplay, hr);
}

void D3D11Presenter::ReleaseCommandSlot(int slot)
{
	m_cmdBufs[slot].ReleaseRetained();
	// A producer that sees the atomic flag must not reset the free event before this signal.
	AcquireSRWLockExclusive(&m_queueLock);
	m_slotFree[slot].store(true, std::memory_order_release);
	SetEvent(m_slotEvents.free[slot]);
	ReleaseSRWLockExclusive(&m_queueLock);
}

void D3D11Presenter::ReleaseReplaySlot()
{
	if (m_replaySlot < 0) return;
	// Clear cached replay SRV/buffer pointers BEFORE releasing retained COM refs (zero UAF).
	m_exec.InvalidateReplayCache();
	if (m_replayColorSrv) { m_replayColorSrv->Release(); m_replayColorSrv = nullptr; }
	if (m_replayColorTex) { m_replayColorTex->Release(); m_replayColorTex = nullptr; }
	if (m_replayMainRtv)  { m_replayMainRtv->Release();  m_replayMainRtv  = nullptr; }
	ReleaseCommandSlot(m_replaySlot);
	m_replaySlot = -1; m_lastCanPinReplay = false; m_replayFrameId = 0; m_replayMatchSwap = false;
	m_replaySlotAtomic.store(-1, std::memory_order_release);
}

void D3D11Presenter::ExecutePresent(const WorkItem &wi)
{
	// Replay can lose the device while the next simulation slot is already queued.
	// Retire the slot normally so both synchronous submissions and slot waiters can finish.
	bool slotReleased = false;
	auto retire = [&] {
		if (wi.colorSrv) wi.colorSrv->Release();
		if (wi.mainRtv)  wi.mainRtv->Release();
		if (!slotReleased) ReleaseCommandSlot(wi.slot);
	};
	auto cancel = [&] {
		if (!wi.preserveReplay && wi.releaseQueue && wi.frameId >= 3u)
			wi.releaseQueue->FlushUpTo(wi.frameId - 3u);
		retire();
	};
	if (IsDeviceRemoved()) return cancel();
	if (wi.preserveReplay) {
		if (wi.readbackQueued) m_readbackSubmit.execStart = ReadbackQpc();
		m_exec.Execute(m_cmdBufs[wi.slot], false, nullptr, wi.mainRtv, nullptr, nullptr, 1.0f, true);
		if (wi.readbackQueued) m_readbackSubmit.execEnd = ReadbackQpc();
		retire();
		return;
	}

	// Keep m_lastFocused accurate in both SimHz=0 (no replay) and SimHz>0 modes (16 ms throttle).
	{
		const uint64_t nowMs = GetTickCount64();
		if (m_focusInvalidated.exchange(false, std::memory_order_acq_rel) || nowMs - m_lastFocusCheckMs >= 16ull) {
			m_lastFocusCheckMs = nowMs;
			m_cachedFocused = m_hwnd && m_focusState.IsEffectiveFocused(
				IsWindowVisible(m_hwnd) != FALSE, IsIconic(m_hwnd) != FALSE, GetForegroundWindow() == m_hwnd);
			m_lastFocused.store(m_cachedFocused, std::memory_order_relaxed);
			m_exec.SetWindowFocused(m_cachedFocused);
		}
	}
	// Release previous pinned replay slot before executing the fresh Sim frame.
	ReleaseReplaySlot();

	m_lastFrameId = wi.frameId;
	const float replayMs = m_repGpuMs.load(std::memory_order_relaxed);
	if (replayMs > 0.0f && GpuPaceDepthPolicy::RecentReplayMs(wi.frameId, m_repGpuFrameId, replayMs) == 0.0f) {
		m_repGpuMs.store(0.0f, std::memory_order_relaxed);
		m_repDiagTick = GpuPaceDepthPolicy::kReplaySampleInterval - 1u;
	}
	if (m_repTsIssued[0] || m_repTsIssued[1]) PollReplayGpuTimer();

	const uint32_t cap = GetMaxFps();
	const bool subtickDownsample = mc::IsSubtickDownsampleActiveFlag();
	const uint32_t effCfgSimHz = (g_cfg.cameraInterp || (cap > 0u && g_cfg.simHz > cap)) ? g_cfg.simHz : 0u;
	uint32_t effSimHz = 0u, presentStride = 0u;
	ComputeSimPacing(effCfgSimHz, cap, effSimHz, presentStride);
	const bool lockStepDownsample = !subtickDownsample && (presentStride > 1u);

	if (m_presentSchedule.SetCap(cap)) m_downsampleCounter = 0;

	if (m_paceStateResetReq.exchange(false, std::memory_order_acq_rel)) {
		m_gpuBoundState.Reset();
		m_localEmaPresMs   = 0.0f;
		m_cefPreemptStreak = 0u;
	}
	// Enable sub-tick interpolation only when True-3D Replay has headroom (skip when GPU-bound below SimHz to avoid alpha=1.35 snapbacks).
	const float curFps = m_measuredRenderFps.load(std::memory_order_relaxed);
	const bool wantInterp = g_cfg.cameraInterp && !subtickDownsample && !lockStepDownsample &&
	                        (effCfgSimHz > 0u) && (cap == 0u || cap > effCfgSimHz) && !UpdateGpuBoundNoReplay(effCfgSimHz, cap, curFps);
	const auto work = ClassifyPresentWork(wi.isMinimized, wi.colorSrv != nullptr);
	const bool visible = work == PresentWork::Visible;
	const bool paceWithCap = visible &&
	                         wantInterp && wi.allowReplay && (cap > 0u) && (effCfgSimHz == 0u || cap != effCfgSimHz);
	if (!visible) {
		WaitForGpuPaceSlot(1u, false);
		if (work == PresentWork::Minimized) Sleep(16);
	} else if ((wantInterp ? (wi.allowReplay || m_gpuPaceIssuedSeq > m_gpuPaceCompletedSeq) : m_gpuBoundState.active) &&
	         g_cfg.decoupledTick && !ShouldBypassGpuPaceQuery(cap, curFps))
		WaitForGpuPaceSlot(wantInterp ? (wi.allowReplay ? ComputeGpuPaceDepth(cap, curFps) : 1u) : 2u, false);
	if (IsDeviceRemoved()) return cancel();
	LARGE_INTEGER t0{}, t1{}; QueryPerformanceCounter(&t0);
	const float simLeadMs = ComputeSimLeadMs(m_localEmaSimLeadMs, cap, paceWithCap);
	const int64_t simLeadQpc = static_cast<int64_t>(static_cast<double>(simLeadMs) * static_cast<double>(m_qpcFreq) / 1000.0);
	// Sim frame takes simEmaMs (1-4 ms) to execute before Present, unlike Replay (0.02 ms):
	// always lead Sim evalQpc by simLeadQpc so Sim Present lands smoothly in time with Replay #1 (zero 60 Hz sawtooth jump!).
	int64_t evalQpc = t0.QuadPart + simLeadQpc;
	const int64_t nextPresentQpc = m_presentSchedule.nextQpc;
	if (paceWithCap && nextPresentQpc > 0) {
		const int64_t wakeAt = nextPresentQpc - simLeadQpc;
		if (wakeAt > t0.QuadPart) {
			const int64_t spinMargin = m_qpcFreq / 2000LL;
			for (;;) {
				QueryPerformanceCounter(&t0);
				const int64_t rem = wakeAt - t0.QuadPart;
				if (rem <= 0) break;
				if (rem > spinMargin && m_paceTimer) {
					const int64_t wait100ns = ((rem - spinMargin) * 10000000LL) / m_qpcFreq;
					if (wait100ns > 1000LL) {
						LARGE_INTEGER due{};
						due.QuadPart = -wait100ns;
						SetWaitableTimer(m_paceTimer, &due, 0, nullptr, nullptr, FALSE);
						WaitForSingleObject(m_paceTimer, 16);
						continue;
					}
				}
				YieldProcessor();
			}
		}
		evalQpc = (nextPresentQpc > t0.QuadPart + simLeadQpc) ? nextPresentQpc : (t0.QuadPart + simLeadQpc);
	}
	evalQpc = m_presentSchedule.ClampEvalQpc(evalQpc, m_qpcFreq);
	const bool hudActive = UiIsHudVisible() || UiIsMenuOpen();
	static uint32_t s_hiddenGpuQ = 0u;
	const bool sampleGpuQ = GpuBoundNoReplayState::ShouldSampleSimGpuTimer(
		hudActive, m_gpuBoundState.active, m_lastGpuMs, effCfgSimHz, s_hiddenGpuQ);
	const bool doGpuQ = !m_exec.WantsGpuProfNextSim() &&
	                    sampleGpuQ &&
	                    m_tsDisjoint[m_tsWriteIdx] && m_tsStart[m_tsWriteIdx] && m_tsEnd[m_tsWriteIdx];
	if (doGpuQ) { PollGpuTimer(); m_ctx->Begin(m_tsDisjoint[m_tsWriteIdx]); m_ctx->End(m_tsStart[m_tsWriteIdx]); }

	const bool canPinReplay = wantInterp && wi.allowReplay && g_cfg.decoupledTick && (g_cfg.simHz > 0u) && (cap == 0u || cap > g_cfg.simHz) &&
	                          (m_lastGpuMs <= 0.0f || m_lastGpuMs < (1000.0f / static_cast<float>(g_cfg.simHz)) + 1.5f) && SentinelLevel() >= DegradeLevel::kL4UniversalUltra && visible && wi.mainRtv != nullptr;
	m_lastCanPinReplay = canPinReplay;
	ID3D11Texture2D *simColorTex = nullptr;
	bool simMatchSwap = false;
	if (visible && m_bbTex && m_bbRtv) {
		ID3D11Resource *srcRes = nullptr;
		wi.colorSrv->GetResource(&srcRes);
		if (srcRes) {
			if (SUCCEEDED(srcRes->QueryInterface(IID_PPV_ARGS(&simColorTex))) && simColorTex) {
				D3D11_TEXTURE2D_DESC td{};
				simColorTex->GetDesc(&td);
				simMatchSwap = (td.Width == m_swapW && td.Height == m_swapH && td.Format == DXGI_FORMAT_B8G8R8A8_UNORM &&
				                td.SampleDesc.Count == 1u && td.MipLevels == 1u && td.ArraySize == 1u);
			}
			srcRes->Release();
		}
	}
	const bool simCanDirectBb = visible && !lockStepDownsample && !NeedsShaderGamma() && simMatchSwap && m_bbRtv && m_bbTex;
	m_lastCmdBytes = static_cast<uint32_t>(m_cmdBufs[wi.slot].CmdBytes());
	const auto liveFn = m_liveViewFn.load(std::memory_order_acquire);
	const bool willRefreshSim = canPinReplay && wantInterp && liveFn && !m_exec.IsVirtualGpu() && (m_lastGpuMs < 6.0f) &&
	                            simCanDirectBb && m_exec.LastSimDirectBb() && (m_lastCmdBytes >= 65536u || m_localEmaSimLeadMs >= 1.2f);
	if (!willRefreshSim) m_presentSchedule.lastEvalQpc = evalQpc;
	D3DMATRIX liveView{};
	float subTickAlpha = 1.0f, projScale = 1.0f, radarDYaw = 0.0f;
	if (!willRefreshSim && wantInterp && wi.allowReplay && g_cfg.decoupledTick && liveFn)
		mc::retained::BeginRtLocalLivePoseFrame(evalQpc, m_cmdBufs[wi.slot].FrameSeq());
	const bool hasLive = !willRefreshSim && wantInterp && wi.allowReplay && g_cfg.decoupledTick && liveFn &&
	                     liveFn(liveView, subTickAlpha, projScale, radarDYaw, evalQpc, wi.frameId);
	// Texture creation runs concurrently with camera preparation on the render thread.
	if (IsDeviceRemoved()) {
		if (simColorTex) simColorTex->Release();
		m_lastCanPinReplay = false;
		return cancel();
	}
	if (wi.readbackQueued) m_readbackSubmit.execStart = ReadbackQpc();
	const bool simDirectBb = m_exec.Execute(m_cmdBufs[wi.slot], false, hasLive ? &liveView : nullptr, wi.mainRtv,
	               simCanDirectBb ? m_bbRtv : nullptr, simCanDirectBb ? m_bbTex : nullptr,
	               hasLive ? subTickAlpha : 1.0f, false,
	               hasLive ? projScale : 1.0f, hasLive ? radarDYaw : 0.0f, willRefreshSim, canPinReplay);
	if (wi.readbackQueued) m_readbackSubmit.execEnd = ReadbackQpc();
	const bool prepSkipped = m_exec.LastPrepSkippedDraw();
	if (doGpuQ && !prepSkipped) {
		m_ctx->End(m_tsEnd[m_tsWriteIdx]); m_ctx->End(m_tsDisjoint[m_tsWriteIdx]);
		m_tsIssued[m_tsWriteIdx] = true; m_tsWriteIdx = (m_tsWriteIdx + 1u) % kGpuQuerySlots;
	}
	QueryPerformanceCounter(&t1);
	m_lastRenderMs = static_cast<float>(static_cast<double>(t1.QuadPart - t0.QuadPart) * m_qpcToMs);
	const float prevS = m_emaSimExecMs.load(std::memory_order_relaxed);
	m_emaSimExecMs.store((prevS <= 0.0f) ? m_lastRenderMs : (prevS * 0.9f + m_lastRenderMs * 0.1f), std::memory_order_relaxed);
	const float leadSample = (std::clamp)(m_lastRenderMs, 0.2f, 5.0f);
	m_localEmaSimLeadMs = (leadSample < m_localEmaSimLeadMs) ? (m_localEmaSimLeadMs * 0.75f + leadSample * 0.25f) : (m_localEmaSimLeadMs * 0.9f + leadSample * 0.1f);
	if (wi.releaseQueue && wi.frameId >= 3u)
		wi.releaseQueue->FlushUpTo(wi.frameId - 3u);
	bool gpuQEnded = !(doGpuQ && prepSkipped);
	if (visible) {
		bool allowPresent = true;
		if (subtickDownsample || presentStride == 1u) allowPresent = true;
		else if (lockStepDownsample) { allowPresent = (++m_downsampleCounter >= presentStride); if (allowPresent) m_downsampleCounter = 0; }
		else if (cap > 0 && (effCfgSimHz == 0u || cap != effCfgSimHz)) allowPresent = WaitForPresentSlot(m_presentSchedule, false);
		if (allowPresent) {
			const bool wantRef = prepSkipped || ((m_lastGpuMs < 6.0f) && ((willRefreshSim && simDirectBb) || (canPinReplay && hasLive && simDirectBb && !m_exec.IsVirtualGpu() && m_lastRenderMs >= 1.2f)));
			if (wantRef && RefreshStaleSimPresent(wi, simCanDirectBb, !gpuQEnded)) {
				gpuQEnded = true;
			} else {
				bool fbDirect = simDirectBb;
				if (prepSkipped)
					fbDirect = m_exec.Execute(m_cmdBufs[wi.slot], true, nullptr, wi.mainRtv, simCanDirectBb ? m_bbRtv : nullptr, simCanDirectBb ? m_bbTex : nullptr, 1.0f, false, 1.0f, 0.0f);
				if (!gpuQEnded) {
					m_ctx->End(m_tsEnd[m_tsWriteIdx]); m_ctx->End(m_tsDisjoint[m_tsWriteIdx]);
					m_tsIssued[m_tsWriteIdx] = true; m_tsWriteIdx = (m_tsWriteIdx + 1u) % kGpuQuerySlots; gpuQEnded = true;
				}
				// A synchronous caller still owns the slot's completion event while it waits.
				slotReleased = !canPinReplay && !wi.executed;
				PresentBackbuffer(fbDirect ? nullptr : wi.colorSrv, false, false, slotReleased ? wi.slot : -1);
			}
		}
	}
	if (!gpuQEnded) {
		m_ctx->End(m_tsEnd[m_tsWriteIdx]); m_ctx->End(m_tsDisjoint[m_tsWriteIdx]);
		m_tsIssued[m_tsWriteIdx] = true; m_tsWriteIdx = (m_tsWriteIdx + 1u) % kGpuQuerySlots;
	}
	if (canPinReplay && !IsDeviceRemoved()) {
		m_replaySlot = wi.slot; m_replaySlotAtomic.store(wi.slot, std::memory_order_release);
		m_replayFrameId = wi.frameId; m_replayExecForSim = 0u; m_replayColorSrv = wi.colorSrv; m_replayMainRtv = wi.mainRtv;
		m_replayMatchSwap = simMatchSwap; m_replayColorTex = simColorTex;
	} else {
		if (simColorTex) simColorTex->Release();
		retire();
	}
}

void D3D11Presenter::RenderHeartbeat()
{
	const uint64_t now = GetTickCount64();
	m_heartbeatMs.store(now, std::memory_order_release);
	g_stallProgress.RenderBeat(static_cast<uint32_t>(now));
}

void D3D11Presenter::ThreadLoop()
{
	m_readbackSubmit = {};
	LARGE_INTEGER freq{};
	QueryPerformanceFrequency(&freq);
	if (freq.QuadPart > 0) m_qpcFreq = freq.QuadPart;
	m_qpcToMs = 1000.0 / static_cast<double>(m_qpcFreq);

	for (;;) {
		if ((++m_hbCounter & 63u) == 0u) RenderHeartbeat();

		// Resource creation can observe removal before the next Present, or prevent that Present entirely.
		const HRESULT textureLoss = m_textureLoss.Reason();
		if (FAILED(textureLoss) && !m_deviceRemoved.load(std::memory_order_acquire))
			HandleDeviceLoss("CreateTexture", S_OK, textureLoss);
		// Nothing can replay this slot again. Keep draining the queue and signalling synchronous waiters.
		if (m_replaySlot >= 0 && m_deviceRemoved.load(std::memory_order_acquire)) ReleaseReplaySlot();
		if (m_trimReadback.load(std::memory_order_acquire) && m_trimReadback.exchange(false, std::memory_order_acq_rel)) {
			m_rbStaging.Clear();
			m_rbBufStaging.Clear();
		}

		WorkItem wi{};
		bool hasWork = false, sPreserveReplay = false, syncWaiting = false;
		SyncTaskFn sFn = nullptr;
		void *sUser = nullptr;

		if (m_hasPendingWork.load(std::memory_order_acquire)) {
			AcquireSRWLockExclusive(&m_queueLock);
			if (m_qCount > 0) {
				wi = m_pendingWork[m_qHead];
				m_qHead = (m_qHead + 1) % kNumSlots;
				--m_qCount;
				hasWork = true;
				syncWaiting = (m_syncFn != nullptr);
			} else if (m_syncFn) {
				sFn = m_syncFn; sUser = m_syncUser; sPreserveReplay = m_syncPreserveReplay;
				m_syncFn = nullptr; m_syncUser = nullptr; m_syncPreserveReplay = false;
			}
			if (m_qCount == 0 && !m_syncFn)
				m_hasPendingWork.store(false, std::memory_order_release);
			ReleaseSRWLockExclusive(&m_queueLock);
		}

		if (hasWork && wi.slot >= 0 && wi.slot < kNumSlots) {
			if (wi.readbackQueued) m_readbackSubmit = {wi.readbackQueued, ReadbackQpc()};
			RenderHeartbeat();
			// Keep the complete previous world live until this submission can bind its real VS.
			auto &cmd = m_cmdBufs[wi.slot];
			while (cmd.HasPendingVs() && wi.allowReplay && wi.colorSrv && !wi.isMinimized && !syncWaiting &&
			       m_replaySlot >= 0 && m_cachedFocused && g_cfg.decoupledTick &&
			       SentinelLevel() >= DegradeLevel::kL4UniversalUltra &&
			       !m_stop.load(std::memory_order_acquire) && !m_deviceRemoved.load(std::memory_order_acquire)) {
				if (!ExecuteDecoupledReplay(true, true)) break;
				RenderHeartbeat();
			}
			DrainStaticTexUploads(0, !syncWaiting);
			ExecutePresent(wi);
			m_slotEvents.Complete(wi.executed);
			// During heavy streaming bursts (preserveReplay), interleave a live Replay frame
			// whenever >=2 ms elapsed since last Present (unless SimThread is waiting on a sync readback).
			if (wi.preserveReplay && !syncWaiting && m_replaySlot >= 0 && m_cachedFocused && g_cfg.decoupledTick &&
			    SentinelLevel() >= DegradeLevel::kL4UniversalUltra &&
			    !m_deviceRemoved.load(std::memory_order_acquire) && m_lastPresentQpc > 0) {
				LARGE_INTEGER nowQ{};
				QueryPerformanceCounter(&nowQ);
				if (nowQ.QuadPart - m_lastPresentQpc >= (m_qpcFreq * 2LL) / 1000LL)
					ExecuteDecoupledReplay(false);
			}
			continue;
		}
		if (sFn) {
			DrainStaticTexUploads(0);
			if (!sPreserveReplay) ReleaseReplaySlot();
			sFn(sUser, m_dev, m_ctx);
			if (m_readbackSubmit.queued) m_readbackSubmit = {};
			SetEvent(m_evSyncDone);
			continue;
		}
		if (m_trimRequested.exchange(false, std::memory_order_acq_rel) && m_dxgiDev && !m_deviceRemoved.load(std::memory_order_relaxed)) {
			IDXGIDevice3 *d3 = nullptr;
			if (SUCCEEDED(m_dxgiDev->QueryInterface(IID_PPV_ARGS(&d3))) && d3) { d3->Trim(); d3->Release(); }
		}
		if (m_stop.load(std::memory_order_acquire)) { ReleaseReplaySlot(); break; }

		if (m_replaySlot >= 0 && g_cfg.decoupledTick &&
		    SentinelLevel() >= DegradeLevel::kL4UniversalUltra && !m_deviceRemoved.load(std::memory_order_acquire)) {
			if (m_focusInvalidated.exchange(false, std::memory_order_acq_rel) || !m_cachedFocused || m_lastPresentQpc == 0 ||
			    (m_lastPresentQpc - m_lastFocusCheckQpc) >= (m_qpcFreq >> 6)) {
				m_lastFocusCheckQpc = m_lastPresentQpc;
				m_cachedFocused = m_hwnd && m_focusState.IsEffectiveFocused(
					IsWindowVisible(m_hwnd) != FALSE, IsIconic(m_hwnd) != FALSE, GetForegroundWindow() == m_hwnd);
				m_lastFocused.store(m_cachedFocused, std::memory_order_relaxed);
				m_exec.SetWindowFocused(m_cachedFocused);
			}
			if (m_cachedFocused) {
				// Drain first-time streaming texture uploads in <=1.5 ms slices between live Replay frames
				// so even 64 MB mid-frame texture loads stay butter-smooth without killing m_replaySlot!
				if (m_hasStaticUploads.load(std::memory_order_acquire))
					DrainStaticTexUploads((m_qpcFreq * 3LL) / 2000LL);
				// Coalesce back-to-back Readback bursts (e.g. Arizona 6x 512x512 RwRasterLock): hold off starting
				// a heavy 1080p Replay for up to 1.5 ms after a readback so subsequent readbacks hit an empty GPU
				// queue (~0.2 ms instead of 4-5 ms), while guaranteeing >=250 FPS on screen (<4 ms since Present).
				if (m_lastReadbackDoneQpc > 0 && m_lastPresentQpc > 0) {
					LARGE_INTEGER nowQ{};
					QueryPerformanceCounter(&nowQ);
					const int64_t sinceRb   = nowQ.QuadPart - m_lastReadbackDoneQpc;
					const int64_t sincePres = nowQ.QuadPart - m_lastPresentQpc;
					if (sinceRb < (m_qpcFreq * 3LL) / 2000LL && sincePres < (m_qpcFreq * 4LL) / 1000LL) {
						if (IsVirtualGpu()) SwitchToThread();
						else                YieldProcessor();
						continue;
					}
					m_lastReadbackDoneQpc = 0;
				}
				ExecuteDecoupledReplay();
				continue;
			}
			if (m_hasStaticUploads.load(std::memory_order_acquire)) {
				DrainStaticTexUploads(0);
				continue;
			}
			if (m_hasPendingWork.load(std::memory_order_acquire) || m_stop.load(std::memory_order_acquire))
				continue;
			RenderHeartbeat();
			WaitForSingleObject(m_evWake, 33);
			continue;
		}
		if (m_hasStaticUploads.load(std::memory_order_acquire)) {
			DrainStaticTexUploads(0);
			continue;
		}
		if (m_hasPendingWork.load(std::memory_order_acquire) || m_stop.load(std::memory_order_acquire))
			continue;
		RenderHeartbeat();
		WaitForSingleObject(m_evWake, 16);
	}
}

} // namespace mc::gfx
