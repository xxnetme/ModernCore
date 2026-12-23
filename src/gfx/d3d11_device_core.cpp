// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "d3d11_device9.h"
#include "d3d11_formats.h"
#include "front_buffer.h"
#include "swapchain_transition.h"
#include "d3d11_state_block.h"
#include "d3d9_bridge.h"
#include "../core/amazing_camera_extent.h"
#include "../core/config.h"
#include "../core/debug_diag.h"
#include "../core/log.h"
#include "../core/patch.h"
#include "../core/sentinel.h"
#include "../core/telemetry.h"
#include "../sim/postfx_raster.h"
#include "../sim/renderer_opt.h"

#include <algorithm>
#include <math.h>
#include <string.h>

namespace mc::gfx {

namespace {
std::atomic<bool> g_externalD3DCursorVisible{ false };
}

bool IsExternalD3DCursorVisible() noexcept
{
	return g_externalD3DCursorVisible.load(std::memory_order_acquire);
}

ProxyD3D11Device9::ProxyD3D11Device9(IDirect3D9 *parentD3D, HWND hwnd, const D3DPRESENT_PARAMETERS &pp,
                                     UINT adapter, D3DDEVTYPE devType, DWORD behaviorFlags)
	: m_parentD3D(parentD3D), m_hwnd(hwnd), m_pp(pp)
{
	InitializeCriticalSection(&m_apiLock.cs);
	m_apiLock.enabled = (behaviorFlags & D3DCREATE_MULTITHREADED) != 0;
	m_simThreadId     = GetCurrentThreadId();
	if (m_parentD3D) m_parentD3D->AddRef();
	m_createParams = { adapter, devType, hwnd, behaviorFlags };
	m_gamma        = MakeIdentityGammaRamp();
	InitDefaultState();
}

ProxyD3D11Device9::~ProxyD3D11Device9()
{
	g_externalD3DCursorVisible.store(false, std::memory_order_release);
	m_mapReserve.Stop();
	m_presenter.Drain();
	DiscardAsyncUploads();
	FlushPendingCpuTrims(0);
	if (m_recordingSb) { m_recordingSb->Release(); m_recordingSb = nullptr; }
	for (int i = 0; i < kSamplerCount; ++i) m_tex[i] = nullptr;
	for (int i = 0; i < 4; ++i) m_vb[i]  = nullptr;
	m_ib = nullptr;
	SyncHeldDeviceRefs();
	if (m_vdecl) { m_vdecl->ReleasePrivate(); m_vdecl = nullptr; }
	for (auto &kv : m_fvfDeclCache) {
		if (kv.second) kv.second->ReleasePrivate();
	}
	m_fvfDeclCache.clear();
	if (m_vs)    { m_vs->ReleasePrivate();    m_vs    = nullptr; }
	if (m_ps)    { m_ps->ReleasePrivate();    m_ps    = nullptr; }
	if (m_curRT) { m_curRT->ReleasePrivate(); m_curRT = nullptr; }
	if (m_curDS) { m_curDS->ReleasePrivate(); m_curDS = nullptr; }
	if (m_mainColor)  { m_mainColor->ReleasePrivate(); m_mainColor = nullptr; }
	if (m_mainDepth)  { m_mainDepth->ReleasePrivate(); m_mainDepth = nullptr; }
	if (m_swapChain9) { m_swapChain9->Detach(); m_swapChain9->Release(); m_swapChain9 = nullptr; }

	ClearScratchDsvPool(); ClearShadowTexPool(); if (m_blitTmpRtv) { m_blitTmpRtv->Release(); m_blitTmpRtv = nullptr; } if (m_blitTmpTex) { m_blitTmpTex->Release(); m_blitTmpTex = nullptr; }
	ClearTex2DPool();
	m_presenter.Shutdown();
	if (m_hostShutdownFn) {
		auto fn = m_hostShutdownFn;
		m_hostShutdownFn = nullptr;
		fn();
	}
	RestoreDisplayModeIfNeeded();
	m_deferQueue.FlushAll();
	ClearShadowTexPool();
	ClearTex2DPool();
	if (m_parentD3D) m_parentD3D->Release();
	DeleteCriticalSection(&m_apiLock.cs);
}

void ProxyD3D11Device9::RestoreDisplayModeIfNeeded()
{
	if (!m_displayModeChanged)
		return;
	const char *dev = m_dispDevice[0] ? m_dispDevice : nullptr;
	ChangeDisplaySettingsExA(dev, nullptr, nullptr, 0, nullptr);
	m_displayModeChanged = false;
}

bool ProxyD3D11Device9::Initialize(D3DPRESENT_PARAMETERS &startupParams)
{
	ApplyWindowModeForPP(m_pp);

	HMONITOR hMon = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
	MONITORINFO mi{ sizeof(mi) };
	RECT monRc{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
	if (hMon && GetMonitorInfoA(hMon, &mi)) monRc = mi.rcMonitor;
	const UINT monW  = static_cast<UINT>((std::max)(64L, monRc.right - monRc.left));
	const UINT monH  = static_cast<UINT>((std::max)(64L, monRc.bottom - monRc.top));
	const UINT baseW = (m_pp.BackBufferWidth  >= 64u) ? m_pp.BackBufferWidth  : monW;
	const UINT baseH = (m_pp.BackBufferHeight >= 64u) ? m_pp.BackBufferHeight : monH;
	const bool borderless = m_fullscreenEmulated || g_cfg.borderless;

	RECT cr{};
	UINT swapW = borderless ? monW : baseW;
	UINT swapH = borderless ? monH : baseH;
	if (m_hwnd && GetClientRect(m_hwnd, &cr) && (cr.right - cr.left) >= 64 && (cr.bottom - cr.top) >= 64) {
		swapW = static_cast<UINT>(cr.right - cr.left);
		swapH = static_cast<UINT>(cr.bottom - cr.top);
	}
	// Keep BackBufferWidth/Height consistent with requested resolution (never split-brain 1920x1080 in
	// Initialize vs 1280x720 in ResetInternal). When CDS_FULLSCREEN succeeded, swapW/H == baseW/H.
	m_pp.BackBufferWidth  = (m_pp.BackBufferWidth  >= 64u) ? baseW : swapW;
	m_pp.BackBufferHeight = (m_pp.BackBufferHeight >= 64u) ? baseH : swapH;

	if (!m_presenter.Init(m_hwnd, swapW, swapH))
		return false;
	UpdateTex2DPoolBudget(0u);
	// The display topology is unknown before Init; a hybrid panel still needs its mode switched at startup.
	if (g_cfg.exclusiveFullscreen && m_fullscreenEmulated && !m_presenter.FseOwnsDisplayMode() && (baseW != monW || baseH != monH)) {
		ApplyWindowModeForPP(m_pp);
		if (m_hwnd && GetClientRect(m_hwnd, &cr) && cr.right >= 64 && cr.bottom >= 64)
			m_presenter.ResizeSwapChain(static_cast<UINT>(cr.right), static_cast<UINT>(cr.bottom));
	}
	const AmazingStartupExtent requested{m_pp.BackBufferWidth, m_pp.BackBufferHeight};
	AmazingStartupExtent fitted{};
	if (SentinelEnv().hasAmazing && !m_pp.Windowed && m_hwnd && GetClientRect(m_hwnd, &cr) &&
	    cr.right - cr.left >= 64 && cr.bottom - cr.top >= 64) {
		fitted = FitAmazingStartupExtent(requested, {static_cast<UINT>(cr.right - cr.left),
		                                           static_cast<UINT>(cr.bottom - cr.top)});
	}
	if (fitted.width) {
		m_pp.BackBufferWidth = fitted.width;
		m_pp.BackBufferHeight = fitted.height;
	}
	if (!CreateMainTargets(m_pp.BackBufferWidth, m_pp.BackBufferHeight)) {
		m_ownFailStage = BringupStage::kMainTarget;
		if (fitted.width) UninstallAmazingCameraExtent();
		return false;
	}
	if (fitted.width) {
		startupParams.BackBufferWidth = fitted.width;
		startupParams.BackBufferHeight = fitted.height;
		PlanAmazingCameraExtent(requested, fitted);
	}
	if (SentinelEnv().hasArizona) {
		const bool started = StartMapTextureReserve();
		LogInfo("Arizona map texture reserve: active=%d", started);
	}
	m_swapChain9 = new D11SwapChain9(this);

	m_curCmd = &m_presenter.AcquireWriteSlot(m_curSlot);
	EmitTargets();
	ReplayAllStateToCmd();
	RecordLifecycle(LifecycleEvent::CreateDevice, m_pp.BackBufferWidth, m_pp.BackBufferHeight);
	return true;
}

bool ProxyD3D11Device9::StartMapTextureReserve()
{
	auto *dev = m_presenter.Device();
	// Reserve textures stay on the rendering adapter, including when another adapter presents them.
	return MapTextureReserve::Supported(dev, SentinelEnv().hasArizona, m_presenter.IsVirtualGpu(),
	                                    m_presenter.AdapterVramMb()) && m_mapReserve.Start(dev);
}

bool ProxyD3D11Device9::CreateMainTargets(UINT w, UINT h)
{
	ID3D11Device *dev = m_presenter.Device();
	if (!dev) return false;

	m_depthViewBlocked = false; // new device or new size: the driver gets one more chance
	const bool virtGpu   = m_presenter.IsVirtualGpu();
	const D3DFORMAT dsFmt = m_pp.AutoDepthStencilFormat;
	const bool noStencil = (m_pp.EnableAutoDepthStencil == FALSE) || dsFmt == D3DFMT_D24X8 || dsFmt == D3DFMT_D16 || dsFmt == D3DFMT_D32 || dsFmt == D3DFMT_D16_LOCKABLE || dsFmt == D3DFMT_D32F_LOCKABLE;
	m_mainHasStencil     = !virtGpu && !noStencil;
	const bool needDsSrv = !virtGpu || (g_cfg.ambientOcclusion > 0u);
	const DXGI_FORMAT dFmt = m_mainHasStencil ? DXGI_FORMAT_R32G8X24_TYPELESS : (needDsSrv ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_D32_FLOAT);

	const UINT msaaCount = ResolveMsaaSampleCount(m_pp.MultiSampleType, m_pp.MultiSampleQuality, DXGI_FORMAT_B8G8R8A8_UNORM, dFmt);
	const bool isMsaa = (msaaCount > 1u);

	D3D11_TEXTURE2D_DESC cd{ w, h, 1u, 1u, DXGI_FORMAT_B8G8R8A8_UNORM, { msaaCount, 0u }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0u, 0u };
	ID3D11Texture2D *cTex = nullptr; ID3D11RenderTargetView *cRtv = nullptr; ID3D11ShaderResourceView *cSrv = nullptr;
	if (FAILED(dev->CreateTexture2D(&cd, nullptr, &cTex)) || !cTex) return false;
	D3D11_RENDER_TARGET_VIEW_DESC crtvd{};
	crtvd.Format        = DXGI_FORMAT_B8G8R8A8_UNORM;
	crtvd.ViewDimension = isMsaa ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
	D3D11_SHADER_RESOURCE_VIEW_DESC csrvd{};
	csrvd.Format        = DXGI_FORMAT_B8G8R8A8_UNORM;
	csrvd.ViewDimension = isMsaa ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
	if (!isMsaa) csrvd.Texture2D.MipLevels = 1;
	if (FAILED(dev->CreateRenderTargetView(cTex, &crtvd, &cRtv)) || FAILED(dev->CreateShaderResourceView(cTex, &csrvd, &cSrv))) {
		if (cRtv) cRtv->Release(); if (cSrv) cSrv->Release(); cTex->Release(); return false;
	}

	D3D11_TEXTURE2D_DESC dd{ w, h, 1u, 1u, dFmt, { msaaCount, 0u }, D3D11_USAGE_DEFAULT,
	                         needDsSrv ? (D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE) : static_cast<UINT>(D3D11_BIND_DEPTH_STENCIL), 0u, 0u };
	ID3D11Texture2D *dTex = nullptr; ID3D11DepthStencilView *dDsv = nullptr; ID3D11ShaderResourceView *dSrv = nullptr;
	if (FAILED(dev->CreateTexture2D(&dd, nullptr, &dTex)) || !dTex) { cRtv->Release(); cSrv->Release(); cTex->Release(); return false; }
	D3D11_DEPTH_STENCIL_VIEW_DESC dsvd{};
	dsvd.Format        = m_mainHasStencil ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D32_FLOAT;
	dsvd.ViewDimension = isMsaa ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
	const HRESULT hrDsv = dev->CreateDepthStencilView(dTex, &dsvd, &dDsv);
	if (FAILED(hrDsv) || !dDsv) {
		LogWarn("CreateMainTargets: CreateDepthStencilView failed hr=0x%08X (%ux%u fmt=%u msaa=%u)",
		        static_cast<unsigned>(hrDsv), w, h, static_cast<unsigned>(dsvd.Format), msaaCount);
		if (dDsv) { dDsv->Release(); dDsv = nullptr; }
		cRtv->Release(); cSrv->Release(); cTex->Release(); dTex->Release();
		return false;
	}
	if (needDsSrv) {
		D3D11_SHADER_RESOURCE_VIEW_DESC dsrvd{};
		dsrvd.Format        = m_mainHasStencil ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R32_FLOAT;
		dsrvd.ViewDimension = isMsaa ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
		if (!isMsaa) dsrvd.Texture2D.MipLevels = 1;
		const HRESULT hrDsSrv = dev->CreateShaderResourceView(dTex, &dsrvd, &dSrv);
		if (FAILED(hrDsSrv) || !dSrv) {
			LogWarn("CreateMainTargets: depth SRV creation failed hr=0x%08X (%ux%u, disabling Hi-Z/AO)",
			        static_cast<unsigned>(hrDsSrv), w, h);
			if (dSrv) { dSrv->Release(); dSrv = nullptr; }
			m_depthViewBlocked = true; // prevent AO retarget from retrying the same failing view every frame
		}
	}
	if (isMsaa)
		LogInfo("MainTargets: %ux%u hardware MSAA %ux active (type=%u qual=%lu)", w, h, msaaCount, static_cast<unsigned>(m_pp.MultiSampleType), static_cast<unsigned long>(m_pp.MultiSampleQuality));
	m_presenter.SetGameResolution(w, h);

	if (!m_mainColor) {
		D3DSURFACE_DESC sd{ D3DFMT_A8R8G8B8, D3DRTYPE_SURFACE, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT, m_pp.MultiSampleType, m_pp.MultiSampleQuality, w, h };
		m_mainColor = new D11Surface9(this, nullptr, cTex, cRtv, nullptr, cSrv, 0, sd, false, true, false);
		m_mainColor->AddRefPrivate(); m_mainColor->Release();
	} else {
		m_mainColor->UpdateMainTargets(cTex, cRtv, nullptr, cSrv, w, h, m_pp.MultiSampleType, m_pp.MultiSampleQuality);
	}

	if (!m_mainDepth) {
		D3DSURFACE_DESC sd{ D3DFMT_D24S8, D3DRTYPE_SURFACE, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT, m_pp.MultiSampleType, m_pp.MultiSampleQuality, w, h };
		m_mainDepth = new D11Surface9(this, nullptr, dTex, nullptr, dDsv, dSrv, 0, sd, false, false, true);
		m_mainDepth->AddRefPrivate(); m_mainDepth->Release();
	} else {
		m_mainDepth->UpdateMainTargets(dTex, nullptr, dDsv, dSrv, w, h, m_pp.MultiSampleType, m_pp.MultiSampleQuality);
	}

	cRtv->Release(); cSrv->Release(); cTex->Release();
	if (dDsv) dDsv->Release();
	if (dSrv) dSrv->Release();
	dTex->Release();

	if (m_curRT) m_curRT->ReleasePrivate();
	if (m_curDS) m_curDS->ReleasePrivate();
	m_curRT = m_mainColor; if (m_curRT) m_curRT->AddRefPrivate();
	m_curDS = m_mainDepth; if (m_curDS) m_curDS->AddRefPrivate();
	m_effectiveDS = ResolveEffectiveDsv();

	m_vp      = { 0, 0, w, h, 0.0f, 1.0f };
	m_scissor = { 0, 0, static_cast<LONG>(w), static_cast<LONG>(h) };
	return true;
}

FrameCmdBuffer &ProxyD3D11Device9::AcquireCmdSlow()
{
	if (!m_curCmd)
		m_curCmd = &m_presenter.AcquireWriteSlot(m_curSlot);
	return *m_curCmd;
}

void ProxyD3D11Device9::EmitTargets()
{
	auto &cmd = Cmd();
	if (m_curRT) cmd.Retain(m_curRT);
	D11Surface9 *effDs = m_effectiveDS;
	if (effDs) cmd.Retain(effDs);
	CmdSetTargets st{};
	st.rtv   = m_curRT ? m_curRT->Rtv() : nullptr;
	st.dsv   = effDs ? effDs->Dsv() : nullptr;
	st.roDsv = effDs ? effDs->RoDsv() : nullptr;
	st.dsSrv = effDs ? effDs->Srv() : nullptr;
	st.rtW   = m_curRT ? m_curRT->Desc().Width  : m_pp.BackBufferWidth;
	st.rtH   = m_curRT ? m_curRT->Desc().Height : m_pp.BackBufferHeight;
	cmd.Emit(CmdOp::SetTargets, st);
}

void ProxyD3D11Device9::SetRetainedCallbacks(RetainedCallbackFn flushFn, RetainedCallbackFn resetFn,
                                             RetainedCallbackFn flushIfTransFn, RetainedCallbackFn flushIfLitFn)
{
	m_retainedFlushFn        = flushFn;
	m_retainedResetFn        = resetFn;
	m_retainedFlushIfTransFn = flushIfTransFn;
	m_retainedFlushIfLitFn   = flushIfLitFn;
}

void ProxyD3D11Device9::SetDecoupledCallbacks(D3D11Presenter::LiveViewFn liveViewFn, SimViewPublishFn publishFn,
                                              MenuActiveFn menuActiveFn)
{
	m_presenter.SetLiveViewProvider(liveViewFn);
	m_simViewPublishFn = publishFn;
	m_menuActiveFn     = menuActiveFn;
}

void ProxyD3D11Device9::FlushRetainedIfPending()
{
	if (m_retainedFlushFn)
		m_retainedFlushFn();
}

void ProxyD3D11Device9::FlushRetainedIfTransparent()
{
	if (m_retainedFlushIfTransFn) m_retainedFlushIfTransFn();
	else if (m_retainedFlushFn)   m_retainedFlushFn();
}

void ProxyD3D11Device9::FlushRetainedIfLit()
{
	if (m_retainedFlushIfLitFn) m_retainedFlushIfLitFn();
	else if (m_retainedFlushFn) m_retainedFlushFn();
}

void ProxyD3D11Device9::DeferRelease(IUnknown *obj)
{
	if (obj) m_deferQueue.Enqueue(obj, m_frameId.load(std::memory_order_relaxed) + 3u);
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::SetCursorProperties(UINT XHotSpot, UINT YHotSpot,
                                                                 IDirect3DSurface9 *pCursorBitmap)
{
	if (!pCursorBitmap) return D3DERR_INVALIDCALL;
	ApiLockGuard lock(&m_apiLock);
	auto *s = static_cast<D11Surface9 *>(pCursorBitmap);
	ID3D11Device *dev = m_presenter.Device();
	if (!dev || s->Desc().Width == 0 || s->Desc().Height == 0)
		return D3DERR_INVALIDCALL;

	const UINT w = s->Desc().Width;
	const UINT h = s->Desc().Height;
	D3DLOCKED_RECT lr{};
	if (FAILED(s->LockRect(&lr, nullptr, D3DLOCK_READONLY)) || !lr.pBits)
		return D3DERR_INVALIDCALL;

	std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4u);
	if (s->NeedsCpuConv()) {
		ConvertToBgra8(s->Desc().Format, static_cast<const uint8_t *>(lr.pBits), lr.Pitch,
		               bgra.data(), static_cast<int>(w * 4u), w, h);
	} else {
		const UINT rowBytes = (std::min)(w * 4u, static_cast<UINT>(lr.Pitch));
		for (UINT y = 0; y < h; ++y) {
			memcpy(bgra.data() + static_cast<size_t>(y) * w * 4u,
			       static_cast<const uint8_t *>(lr.pBits) + static_cast<size_t>(y) * lr.Pitch, rowBytes);
		}
	}
	s->UnlockRect();

	D3D11_TEXTURE2D_DESC td{};
	td.Width      = w;
	td.Height     = h;
	td.MipLevels  = 1;
	td.ArraySize  = 1;
	td.Format     = DXGI_FORMAT_B8G8R8A8_UNORM;
	td.SampleDesc = { 1, 0 };
	td.Usage      = D3D11_USAGE_IMMUTABLE;
	td.BindFlags  = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA init{ bgra.data(), w * 4u, 0 };
	ID3D11Texture2D *tex = nullptr;
	if (FAILED(dev->CreateTexture2D(&td, &init, &tex)) || !tex)
		return E_FAIL;
	ID3D11ShaderResourceView *srv = nullptr;
	dev->CreateShaderResourceView(tex, nullptr, &srv);
	tex->Release();
	if (srv) {
		m_presenter.SetCursorImage(srv, w, h, static_cast<int>(XHotSpot), static_cast<int>(YHotSpot));
		srv->Release();
	}
	return D3D_OK;
}

void STDMETHODCALLTYPE ProxyD3D11Device9::SetCursorPosition(int X, int Y, DWORD)
{
	// D3D9 SetCursorPosition receives screen coordinates (or client in fullscreen); convert to swapchain client space.
	POINT pt{ X, Y };
	if (m_hwnd && m_pp.Windowed != FALSE) {
		ScreenToClient(m_hwnd, &pt);
	} else {
		const UINT bbW = BackBufferWidth(), bbH = BackBufferHeight();
		const UINT swW = m_presenter.SwapWidth(), swH = m_presenter.SwapHeight();
		if (bbW >= 64u && bbH >= 64u && swW >= 64u && swH >= 64u && (swW != bbW || swH != bbH)) {
			pt.x = static_cast<LONG>((static_cast<int64_t>(pt.x) * static_cast<int64_t>(swW)) / static_cast<int64_t>(bbW));
			pt.y = static_cast<LONG>((static_cast<int64_t>(pt.y) * static_cast<int64_t>(swH)) / static_cast<int64_t>(bbH));
		}
	}
	m_presenter.SetCursorPos(pt.x, pt.y);
}

LPARAM ProxyD3D11Device9::ScaleClientMouseLParam(HWND hwnd, LPARAM lParam) const
{
	const uint32_t bbW = BackBufferWidth(), bbH = BackBufferHeight();
	RECT cr{};
	if (bbW < 64u || bbH < 64u || !hwnd || !GetClientRect(hwnd, &cr) || cr.right < 64 || cr.bottom < 64)
		return lParam;
	if (static_cast<uint32_t>(cr.right) == bbW && static_cast<uint32_t>(cr.bottom) == bbH)
		return lParam;
	const int mx = static_cast<int>(static_cast<short>(LOWORD(lParam)));
	const int my = static_cast<int>(static_cast<short>(HIWORD(lParam)));
	const int sx = static_cast<int>((static_cast<int64_t>(mx) * static_cast<int64_t>(bbW)) / static_cast<int64_t>(cr.right));
	const int sy = static_cast<int>((static_cast<int64_t>(my) * static_cast<int64_t>(bbH)) / static_cast<int64_t>(cr.bottom));
	return MAKELPARAM(static_cast<short>(sx), static_cast<short>(sy));
}

BOOL STDMETHODCALLTYPE ProxyD3D11Device9::ShowCursor(BOOL bShow)
{
	const BOOL prev = m_cursorVis;
	m_cursorVis = bShow;
	m_d3dCursorVis.store(bShow != FALSE, std::memory_order_release);
	g_externalD3DCursorVisible.store(bShow != FALSE, std::memory_order_release);
	m_presenter.SetCursorVisible(bShow != FALSE);
	if (!bShow && !UiIsMenuOpen() && m_hwnd && m_presenter.IsAppActive() && GetForegroundWindow() == m_hwnd)
		::SetCursor(nullptr);
	return prev;
}

ID3D11RenderTargetView *ProxyD3D11Device9::CreateLevelRtv(ID3D11Texture2D *tex, D3DFORMAT fmt, UINT mip)
{
	ID3D11Device *dev = m_presenter.Device();
	if (!dev || !tex) return nullptr;
	const FormatInfo fi = GetFormatInfo(fmt, true);
	D3D11_TEXTURE2D_DESC td{};
	tex->GetDesc(&td);
	D3D11_RENDER_TARGET_VIEW_DESC d{};
	d.Format = (td.Format == DXGI_FORMAT_B8G8R8A8_UNORM || td.Format == DXGI_FORMAT_B8G8R8X8_UNORM ||
	            td.Format == DXGI_FORMAT_R8G8B8A8_UNORM) ? td.Format : fi.rtvFmt;
	if (td.ArraySize > 1u) {
		const UINT mips = (std::max)(1u, td.MipLevels);
		d.ViewDimension                   = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
		d.Texture2DArray.MipSlice         = mip % mips;
		d.Texture2DArray.FirstArraySlice  = mip / mips;
		d.Texture2DArray.ArraySize        = 1u;
	} else {
		d.ViewDimension      = D3D11_RTV_DIMENSION_TEXTURE2D;
		d.Texture2D.MipSlice = mip;
	}
	ID3D11RenderTargetView *rtv = nullptr;
	dev->CreateRenderTargetView(tex, &d, &rtv);
	return rtv;
}

UINT ProxyD3D11Device9::ResolveMsaaSampleCount(D3DMULTISAMPLE_TYPE msType, DWORD msQual, DXGI_FORMAT fmt1, DXGI_FORMAT fmt2) const
{
	ID3D11Device *dev = m_presenter.Device();
	if (!dev || msType == D3DMULTISAMPLE_NONE) return 1u;
	UINT req = 1u;
	if (msType == D3DMULTISAMPLE_NONMASKABLE) req = (msQual >= 2u) ? 8u : ((msQual == 1u) ? 4u : 2u);
	else if (msType >= D3DMULTISAMPLE_2_SAMPLES) req = static_cast<UINT>(msType);
	const UINT startCand = (req >= 8u) ? 8u : ((req >= 4u) ? 4u : ((req >= 2u) ? 2u : 1u));
	for (UINT cand = startCand; cand >= 2u; cand >>= 1u) {
		UINT q1 = 0u, q2 = 1u;
		if (SUCCEEDED(dev->CheckMultisampleQualityLevels(fmt1, cand, &q1)) && q1 > 0u &&
		    (fmt2 == DXGI_FORMAT_UNKNOWN || (SUCCEEDED(dev->CheckMultisampleQualityLevels(fmt2, cand, &q2)) && q2 > 0u)))
			return cand;
	}
	return 1u;
}

ID3D11DepthStencilView *ProxyD3D11Device9::CreateLevelDsv(ID3D11Texture2D *tex, D3DFORMAT fmt, UINT mip, bool readOnly)
{
	ID3D11Device *dev = m_presenter.Device();
	if (!dev || !tex) return nullptr;
	const FormatInfo fi = GetFormatInfo(fmt, false);
	D3D11_TEXTURE2D_DESC td{}; tex->GetDesc(&td);
	D3D11_DEPTH_STENCIL_VIEW_DESC d{};
	d.Format = (td.Format == DXGI_FORMAT_R32_TYPELESS || td.Format == DXGI_FORMAT_D32_FLOAT) ? DXGI_FORMAT_D32_FLOAT
	         : (fi.isDepth ? fi.dsvFmt : DXGI_FORMAT_D32_FLOAT_S8X24_UINT);
	if (readOnly) {
		const bool hasSt = (d.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || d.Format == DXGI_FORMAT_D24_UNORM_S8_UINT);
		d.Flags = D3D11_DSV_READ_ONLY_DEPTH | (hasSt ? D3D11_DSV_READ_ONLY_STENCIL : 0u);
	}
	if (td.SampleDesc.Count > 1u) { d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS; }
	else { d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D; d.Texture2D.MipSlice = mip; }
	ID3D11DepthStencilView *dsv = nullptr;
	dev->CreateDepthStencilView(tex, &d, &dsv);
	return dsv;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::QueryInterface(REFIID riid, void **ppv)
{
	if (!ppv) return E_POINTER;
	if (riid == IID_IUnknown || riid == IID_IDirect3DDevice9) {
		*ppv = static_cast<IDirect3DDevice9 *>(this);
		AddRef();
		return S_OK;
	}
	*ppv = nullptr;
	return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE ProxyD3D11Device9::Release()
{
	const ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
	if (r == 0) DestroyReleasedDevice(this);
	return r;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::TestCooperativeLevel()
{
	const HRESULT hr = m_presenter.EvaluateCooperativeLevel();
	// The game calls Reset again only when told to, even if the GPU itself is fine.
	return (hr == D3D_OK && m_resetFailed.load(std::memory_order_relaxed)) ? D3DERR_DEVICENOTRESET : hr;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::GetDirect3D(IDirect3D9 **pp)
{
	if (!pp) return D3DERR_INVALIDCALL;
	*pp = m_parentD3D;
	if (m_parentD3D) m_parentD3D->AddRef();
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::GetDeviceCaps(D3DCAPS9 *pCaps)
{
	if (!pCaps) return D3DERR_INVALIDCALL;
	D3DRASTER_STATUS raster{};
	const DWORD scanCap = SUCCEEDED(GetRasterStatus(0u, &raster)) ? D3DCAPS_READ_SCANLINE : 0u;
	if (m_parentD3D && SUCCEEDED(m_parentD3D->GetDeviceCaps(m_createParams.AdapterOrdinal, m_createParams.DeviceType, pCaps))) {
		pCaps->Caps2                  |= D3DCAPS2_FULLSCREENGAMMA;
		pCaps->VertexShaderVersion     = D3DVS_VERSION(3, 0);
		pCaps->PixelShaderVersion      = D3DPS_VERSION(3, 0);
		pCaps->MaxSimultaneousTextures = 8;
		pCaps->MaxTextureBlendStages   = 4;
		pCaps->MaxActiveLights         = 8;
		pCaps->NumSimultaneousRTs = 1; pCaps->MaxStreams = 4;
		pCaps->Caps = (pCaps->Caps & ~D3DCAPS_READ_SCANLINE) | scanCap;
		return D3D_OK;
	}
	memset(pCaps, 0, sizeof(*pCaps));
	pCaps->DeviceType                 = D3DDEVTYPE_HAL;
	pCaps->Caps                       = scanCap;
	pCaps->Caps2                      = D3DCAPS2_CANAUTOGENMIPMAP | D3DCAPS2_DYNAMICTEXTURES | D3DCAPS2_FULLSCREENGAMMA;
	pCaps->DevCaps                    = D3DDEVCAPS_HWTRANSFORMANDLIGHT | D3DDEVCAPS_DRAWPRIMTLVERTEX |
	                                    D3DDEVCAPS_PUREDEVICE | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY;
	pCaps->PrimitiveMiscCaps          = D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW |
	                                    D3DPMISCCAPS_COLORWRITEENABLE | D3DPMISCCAPS_SEPARATEALPHABLEND;
	pCaps->RasterCaps                 = D3DPRASTERCAPS_FOGVERTEX | D3DPRASTERCAPS_FOGTABLE | D3DPRASTERCAPS_WFOG | D3DPRASTERCAPS_ZFOG |
	                                    D3DPRASTERCAPS_SCISSORTEST | D3DPRASTERCAPS_MIPMAPLODBIAS;
	pCaps->ZCmpCaps                   = 0xFFu;
	pCaps->AlphaCmpCaps               = 0xFFu;
	pCaps->SrcBlendCaps               = 0x3FFFu;
	pCaps->DestBlendCaps              = 0x3FFFu;
	pCaps->TextureCaps                = D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_MIPMAP | D3DPTEXTURECAPS_CUBEMAP;
	pCaps->TextureFilterCaps          = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR |
	                                    D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR |
	                                    D3DPTFILTERCAPS_MIPFPOINT | D3DPTFILTERCAPS_MIPFLINEAR;
	pCaps->TextureAddressCaps         = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR |
	                                    D3DPTADDRESSCAPS_CLAMP | D3DPTADDRESSCAPS_BORDER;
	pCaps->MaxTextureWidth            = 8192;
	pCaps->MaxTextureHeight           = 8192;
	pCaps->MaxTextureBlendStages      = 8;
	pCaps->MaxSimultaneousTextures    = 8;
	pCaps->MaxActiveLights            = 8;
	pCaps->MaxUserClipPlanes          = 0;
	pCaps->MaxVertexBlendMatrices     = 0;
	pCaps->MaxPrimitiveCount          = 1048575;
	pCaps->MaxVertexIndex             = 1048575;
	pCaps->MaxStreams                 = 4;
	pCaps->MaxStreamStride            = 256;
	pCaps->VertexShaderVersion        = D3DVS_VERSION(3, 0);
	pCaps->MaxVertexShaderConst       = 256;
	pCaps->PixelShaderVersion         = D3DPS_VERSION(3, 0);
	pCaps->NumSimultaneousRTs         = 1;
	pCaps->MaxAnisotropy              = 16;
	pCaps->MaxPointSize               = 1.0f; // Larger points are not drawn.
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::GetSwapChain(UINT iSwapChain, IDirect3DSwapChain9 **pp)
{
	if (!pp || iSwapChain != 0 || !m_swapChain9)
		return D3DERR_INVALIDCALL;
	*pp = m_swapChain9;
	m_swapChain9->AddRef();
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::GetDisplayMode(UINT swapChain, D3DDISPLAYMODE *pMode)
{
	return ReadDisplayMode(m_parentD3D, m_createParams.AdapterOrdinal, swapChain, pMode);
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS *pParams)
{
	if (!pParams) return D3DERR_INVALIDCALL;
	*pParams = m_createParams;
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::GetRasterStatus(UINT swapChain, D3DRASTER_STATUS *p)
{
	if (!p || swapChain != 0u) return D3DERR_INVALIDCALL;
	ApiLockGuard lock(&m_apiLock);
	return m_scanline.Read(m_hwnd, *p);
}

void ProxyD3D11Device9::SetDetourEntries(void *presentFn, void *resetFn, void *endSceneFn)
{
	m_detourPresent = presentFn; m_detourReset = resetFn; m_detourEndScene = endSceneFn;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::Reset(D3DPRESENT_PARAMETERS *pPP)
{
	static thread_local bool t_inReset = false;
	if (m_detourReset && !t_inReset) {
		void *target = nullptr;
		if (!IsExternalCaptureD3D9Detour(m_detourReset)) {
			target = m_detourReset;
			if (void *plug = ResolveExternalPluginDetour(m_detourReset)) m_lastPluginReset = plug;
		} else {
			if (!m_lastPluginReset) m_lastPluginReset = GetPreCapturePluginDetour(1);
			if (m_lastPluginReset && !IsExternalCaptureD3D9Detour(m_lastPluginReset))
				target = m_lastPluginReset;
		}
		if (target) {
			t_inReset = true;
			HRESULT hr = D3DERR_DEVICELOST; const uint32_t seq0 = m_resetDispatch.sequence;
			const bool ok = InvokeD3D9ResetDetourSafe(target, this, pPP, hr);
			t_inReset = false;
			if (!ok && target == m_lastPluginReset) m_lastPluginReset = nullptr;
			if (m_resetDispatch.Resolve(seq0, ok, hr)) return hr;
		}
	}
	return ResetInternal(pPP);
}

HRESULT ProxyD3D11Device9::ResetInternal(D3DPRESENT_PARAMETERS *pPP)
{
	m_resetDispatch.Begin();
	if (m_presenter.IsDeviceRemoved() && !m_presenter.CanRecoverFromDeviceLoss()) {
		if (m_curCmd) m_curCmd->Reset(static_cast<uint32_t>(m_frameId.fetch_add(1u, std::memory_order_relaxed) + 1u));
		return D3DERR_DEVICELOST;
	}
	if (m_retainedResetFn) m_retainedResetFn();
	m_resetFailed.store(true, std::memory_order_relaxed); // Stays set if ResetLocked faults.
	const HRESULT hr = m_resetDispatch.RunLocked(m_apiLock.enabled ? &m_apiLock.cs : nullptr, [&] { return ResetLocked(pPP); });
	m_resetFailed.store(FAILED(hr), std::memory_order_relaxed);
	return hr;
}

void ProxyD3D11Device9::ReleaseLiveGpuResourcesForDeviceLoss()
{
	// Called while RenderThread is stopped, BEFORE creating the replacement D3D11Device,
	// so the dead device's refcount drops to zero and releases 32-bit VA/driver memory first.
	RawByteBufTrim();
	ClearTex2DPool();
	std::vector<D11Texture9 *>      texs;
	std::vector<D11CubeTexture9 *>  cubes;
	std::vector<D11VertexBuffer9 *> vbs;
	std::vector<D11IndexBuffer9 *>  ibs;
	std::vector<D11VertexShader9 *> vss;
	std::vector<D11PixelShader9 *>  pss;
	std::vector<D11Surface9 *>      shadowSurfs;
	AcquireSRWLockExclusive(&m_liveResLock);
	texs.assign(m_liveTextures.begin(), m_liveTextures.end());
	for (auto *t : texs) if (t) t->AddRefPrivate();
	cubes.assign(m_liveCubes.begin(), m_liveCubes.end());
	for (auto *c : cubes) if (c) c->AddRefPrivate();
	vbs.assign(m_liveVbs.begin(), m_liveVbs.end());
	for (auto *b : vbs) if (b) b->AddRefPrivate();
	ibs.assign(m_liveIbs.begin(), m_liveIbs.end());
	for (auto *b : ibs) if (b) b->AddRefPrivate();
	vss.assign(m_liveVs.begin(), m_liveVs.end());
	for (auto *s : vss) if (s) s->AddRefPrivate();
	pss.assign(m_livePs.begin(), m_livePs.end());
	for (auto *s : pss) if (s) s->AddRefPrivate();
	shadowSurfs.assign(m_liveShadowSurfs.begin(), m_liveShadowSurfs.end());
	for (auto *s : shadowSurfs) if (s) s->AddRefPrivate();
	m_liveShadowSurfs.clear();
	ReleaseSRWLockExclusive(&m_liveResLock);

	for (auto *s : shadowSurfs) if (s) s->ResetDeviceViews(nullptr, nullptr, nullptr, nullptr);
	for (auto *t : texs)        if (t) t->RebuildForNewDevice(nullptr, nullptr);
	for (auto *c : cubes)       if (c) c->RebuildForNewDevice(nullptr, nullptr);
	for (auto *b : vbs)         if (b) b->RebuildForNewDevice(nullptr);
	for (auto *b : ibs)         if (b) b->RebuildForNewDevice(nullptr);
	for (auto *s : vss)         if (s) s->RebuildForNewDevice(nullptr);
	for (auto *s : pss)         if (s) s->RebuildForNewDevice(nullptr);

	for (auto *t : texs)        if (t) t->ReleasePrivate();
	for (auto *c : cubes)       if (c) c->ReleasePrivate();
	for (auto *b : vbs)         if (b) b->ReleasePrivate();
	for (auto *b : ibs)         if (b) b->ReleasePrivate();
	for (auto *s : vss)         if (s) s->ReleasePrivate();
	for (auto *s : pss)         if (s) s->ReleasePrivate();
	for (auto *s : shadowSurfs) if (s) s->ReleasePrivate();
}

void ProxyD3D11Device9::RebuildLiveResourcesAfterDeviceLoss()
{
	ID3D11Device *dev = m_presenter.Device();
	if (!dev) return;
	std::vector<D11Texture9 *>      texs;
	std::vector<D11CubeTexture9 *>  cubes;
	std::vector<D11VertexBuffer9 *> vbs;
	std::vector<D11IndexBuffer9 *>  ibs;
	std::vector<D11VertexShader9 *> vss;
	std::vector<D11PixelShader9 *>  pss;
	std::vector<D11Surface9 *>      shadowSurfs;
	AcquireSRWLockExclusive(&m_liveResLock);
	texs.assign(m_liveTextures.begin(), m_liveTextures.end());
	for (auto *t : texs) if (t) t->AddRefPrivate();
	cubes.assign(m_liveCubes.begin(), m_liveCubes.end());
	for (auto *c : cubes) if (c) c->AddRefPrivate();
	vbs.assign(m_liveVbs.begin(), m_liveVbs.end());
	for (auto *b : vbs) if (b) b->AddRefPrivate();
	ibs.assign(m_liveIbs.begin(), m_liveIbs.end());
	for (auto *b : ibs) if (b) b->AddRefPrivate();
	vss.assign(m_liveVs.begin(), m_liveVs.end());
	for (auto *s : vss) if (s) s->AddRefPrivate();
	pss.assign(m_livePs.begin(), m_livePs.end());
	for (auto *s : pss) if (s) s->AddRefPrivate();
	shadowSurfs.assign(m_liveShadowSurfs.begin(), m_liveShadowSurfs.end());
	for (auto *s : shadowSurfs) if (s) s->AddRefPrivate();
	m_liveShadowSurfs.clear();
	ReleaseSRWLockExclusive(&m_liveResLock);

	for (auto *s : shadowSurfs) {
		if (s) s->ResetDeviceViews(nullptr, nullptr, nullptr, nullptr);
	}
	uint32_t okTex = 0, okBuf = 0, okShd = 0;
	// Rebuild shaders and vertex/index buffers BEFORE textures so low-VRAM/low-VA iGPUs never
	// exhaust VA/VRAM on thousands of textures and leave geometry buffers null (buf=133/1325).
	for (auto *s : vss)   if (s && s->RebuildForNewDevice(dev)) ++okShd;
	for (auto *s : pss)   if (s && s->RebuildForNewDevice(dev)) ++okShd;
	for (auto *b : vbs)   if (b && b->RebuildForNewDevice(dev)) ++okBuf;
	for (auto *b : ibs)   if (b && b->RebuildForNewDevice(dev)) ++okBuf;
	// Execute ID3D11DeviceContext texture uploads/GenerateMips on RenderThread to avoid cross-thread context race.
	struct TexRebuildCtx {
		std::vector<D11Texture9 *> *texs;
		std::vector<D11CubeTexture9 *> *cubes;
		uint32_t ok;
	} texCtx{ &texs, &cubes, 0u };
	if (!texs.empty() || !cubes.empty()) {
		if (m_presenter.CanSubmitSync()) {
			m_presenter.RunSyncOnRenderThread([](void *u, ID3D11Device *rdev, ID3D11DeviceContext *rctx) {
				auto *tc = static_cast<TexRebuildCtx *>(u);
				for (auto *t : *tc->texs)
					if (t && t->RebuildForNewDevice(rdev, rctx)) ++tc->ok;
				for (auto *c : *tc->cubes)
					if (c && c->RebuildForNewDevice(rdev, rctx)) ++tc->ok;
			}, &texCtx, /*preserveReplay=*/false);
		} else {
			for (auto *t : texs)
				if (t && t->RebuildForNewDevice(dev, nullptr)) ++texCtx.ok;
			for (auto *c : cubes)
				if (c && c->RebuildForNewDevice(dev, nullptr)) ++texCtx.ok;
		}
	}
	okTex += texCtx.ok;
	LogInfo("DeviceLossRecovery: rebuilt live resources (tex=%u/%zu buf=%u/%zu shd=%u/%zu shadowCleared=%zu)",
	        okTex, texs.size() + cubes.size(), okBuf, vbs.size() + ibs.size(), okShd, vss.size() + pss.size(), shadowSurfs.size());

	for (auto *t : texs)        if (t) t->ReleasePrivate();
	for (auto *c : cubes)       if (c) c->ReleasePrivate();
	for (auto *b : vbs)         if (b) b->ReleasePrivate();
	for (auto *b : ibs)         if (b) b->ReleasePrivate();
	for (auto *s : vss)         if (s) s->ReleasePrivate();
	for (auto *s : pss)         if (s) s->ReleasePrivate();
	for (auto *s : shadowSurfs) if (s) s->ReleasePrivate();
}

HRESULT ProxyD3D11Device9::ResetLocked(D3DPRESENT_PARAMETERS *pPP)
{
	const UINT oldW = m_mainColor ? m_mainColor->Desc().Width : 0u;
	const UINT oldH = m_mainColor ? m_mainColor->Desc().Height : 0u;
	const bool recoveringFromLoss = m_presenter.IsDeviceRemoved();
	if (recoveringFromLoss) {
		DiscardAsyncUploads();
		m_savedMainCmd = nullptr;
		m_mainColorCopied = false;
		if (m_curCmd) { m_curCmd->ReleaseRetained(); m_curCmd->Reset(0u); m_curCmd = nullptr; m_curSlot = -1; }
		m_offscreenCmd.ReleaseRetained(); m_offscreenCmd.Reset(0u); m_offscreenDirty = false;
		m_skinnedArenaSlices.clear(); m_worldTextArenaSlices.clear();
		for (int i = 0; i < kSamplerCount; ++i) m_tex[i] = nullptr;
		for (int i = 0; i < 4; ++i) { m_vb[i] = nullptr; m_vbOff[i] = m_vbStride[i] = 0; }
		m_dynVbMask = 0; m_ib = nullptr; SyncHeldDeviceRefs();
		if (m_vdecl) { m_vdecl->ReleasePrivate(); m_vdecl = nullptr; }
		if (m_vs)    { m_vs->ReleasePrivate();    m_vs    = nullptr; }
		if (m_ps)    { m_ps->ReleasePrivate();    m_ps    = nullptr; }
		ClearScratchDsvPool(); ClearShadowTexPool(); ClearTex2DPool();
		if (m_blitTmpRtv) { m_blitTmpRtv->Release(); m_blitTmpRtv = nullptr; }
		if (m_blitTmpTex) { m_blitTmpTex->Release(); m_blitTmpTex = nullptr; }
		m_blitTmpW = m_blitTmpH = 0u; m_blitTmpFmt = DXGI_FORMAT_UNKNOWN;
		m_mapReserve.Stop();
		m_deferQueue.FlushAll();
		if (m_mainColor) m_mainColor->ResetDeviceViews(nullptr, nullptr, nullptr, nullptr);
		if (m_mainDepth) m_mainDepth->ResetDeviceViews(nullptr, nullptr, nullptr, nullptr);
		if (pPP) {
			if (pPP->BackBufferWidth  >= 64u) m_pp.BackBufferWidth  = pPP->BackBufferWidth;
			if (pPP->BackBufferHeight >= 64u) m_pp.BackBufferHeight = pPP->BackBufferHeight;
			m_pp.Windowed = pPP->Windowed; m_pp.EnableAutoDepthStencil = pPP->EnableAutoDepthStencil; m_pp.AutoDepthStencilFormat = pPP->AutoDepthStencilFormat;
			m_pp.MultiSampleType    = pPP->MultiSampleType;
			m_pp.MultiSampleQuality = pPP->MultiSampleQuality;
			ApplyWindowModeForPP(m_pp);
		}
		RECT cr{};
		UINT swapW = m_pp.BackBufferWidth, swapH = m_pp.BackBufferHeight;
		if (m_hwnd && GetClientRect(m_hwnd, &cr) && cr.right >= 64 && cr.bottom >= 64) {
			swapW = static_cast<UINT>(cr.right);
			swapH = static_cast<UINT>(cr.bottom);
		}
		if (!m_presenter.RecreateDeviceAfterLoss(
		        swapW, swapH,
		        [](void *u) { static_cast<ProxyD3D11Device9 *>(u)->ReleaseLiveGpuResourcesForDeviceLoss(); },
		        this))
			return D3DERR_DEVICELOST;
		UpdateTex2DPoolBudget(0u);
		m_deviceGen.fetch_add(1u, std::memory_order_acq_rel);
		RebuildLiveResourcesAfterDeviceLoss();
		RecordLifecycle(LifecycleEvent::TdrRecovered, 1, 0);
	} else {
		DrainAsyncUploads(); FlushOffscreenCmdIfDirty(); m_mainColorCopied = false;
		if (m_curCmd && m_curSlot >= 0) {
			// Flush pending resource uploads (e.g. fonts.txd / hud.txd loaded before boot Reset)
			// before resetting device state, because D3DPOOL_MANAGED textures survive IDirect3DDevice9::Reset!
			if (m_curCmd->CmdBytes() > 0) {
				LogInfo("ResetInternal: flushing %zu pending cmd bytes before Reset", m_curCmd->CmdBytes());
				m_skinnedArenaSlices.clear(); m_worldTextArenaSlices.clear();
				SyncHeldDeviceRefs(); m_presenter.SubmitSlot(m_curSlot, nullptr, m_mainColor ? m_mainColor->Rtv() : nullptr,
				                       true, &m_deferQueue, m_frameId.load(std::memory_order_relaxed), false);
				m_curCmd  = nullptr;
				m_curSlot = -1;
			} else {
				m_curCmd->Reset(m_curCmd->FrameSeq());
			}
		}
	}
	if (!recoveringFromLoss) {
		m_presenter.Drain();
		if (m_presenter.IsDeviceRemoved()) return D3DERR_DEVICELOST;
		ClearScratchDsvPool();
		if (m_blitTmpRtv) { DeferRelease(m_blitTmpRtv); m_blitTmpRtv = nullptr; }
		if (m_blitTmpTex) { DeferRelease(m_blitTmpTex); m_blitTmpTex = nullptr; }
		m_blitTmpW = m_blitTmpH = 0u; m_blitTmpFmt = DXGI_FORMAT_UNKNOWN;
		const ResetDisplayState prior{
			m_displayModeChanged, m_presenter.IsExclusiveFullscreen(), g_cfg.exclusiveFullscreen,
			pPP && (m_pp.Windowed != FALSE) != (pPP->Windowed != FALSE)
		};
		if (pPP) {
			if (m_presenter.IsExclusiveFullscreen()) m_presenter.SyncExclusiveFullscreenMain(true, true);
			if (pPP->BackBufferWidth  >= 64u) m_pp.BackBufferWidth  = pPP->BackBufferWidth;
			if (pPP->BackBufferHeight >= 64u) m_pp.BackBufferHeight = pPP->BackBufferHeight;
			m_pp.Windowed = pPP->Windowed; m_pp.EnableAutoDepthStencil = pPP->EnableAutoDepthStencil; m_pp.AutoDepthStencilFormat = pPP->AutoDepthStencilFormat;
			m_pp.MultiSampleType    = pPP->MultiSampleType;
			m_pp.MultiSampleQuality = pPP->MultiSampleQuality;
			ApplyWindowModeForPP(m_pp);
		}
		if (!CreateMainTargets(m_pp.BackBufferWidth, m_pp.BackBufferHeight))
			return D3DERR_DEVICELOST;
		const bool forceSwapResize = prior.ForceResize(CurrentFrameId(), m_displayModeChanged);
		RECT cr{};
		if (m_hwnd && GetClientRect(m_hwnd, &cr) && cr.right >= 64 && cr.bottom >= 64)
			m_presenter.ResizeSwapChain(static_cast<UINT>(cr.right), static_cast<UINT>(cr.bottom), forceSwapResize);
		else
			m_presenter.ResizeSwapChain(m_pp.BackBufferWidth, m_pp.BackBufferHeight, forceSwapResize);
		if (m_presenter.IsDeviceRemoved()) return D3DERR_DEVICELOST;
	} else {
		if (!CreateMainTargets(m_pp.BackBufferWidth, m_pp.BackBufferHeight))
			return D3DERR_DEVICELOST;
	}

	// D3D9 Reset resets all device state to spec defaults; sync both CPU shadow and RenderThread executor.
	for (int i = 0; i < kSamplerCount; ++i) m_tex[i] = nullptr;
	for (int i = 0; i < 4; ++i) { m_vb[i] = nullptr; m_vbOff[i] = m_vbStride[i] = 0; }
	m_dynVbMask = 0; m_ib = nullptr; SyncHeldDeviceRefs();
	if (m_vdecl) { m_vdecl->ReleasePrivate(); m_vdecl = nullptr; }
	if (m_vs)    { m_vs->ReleasePrivate();    m_vs    = nullptr; }
	if (m_ps)    { m_ps->ReleasePrivate();    m_ps    = nullptr; }
	m_fvf = 0;
	m_replayBlocks.current |= ReplayBlockTrace::ResetDevice;
	m_mainColorDirtyThisFrame  = false;
	m_emittedRetainedThisFrame = false;
	m_lastSyncedCmdSeq         = 0u;
	m_curPassthroughMotionId   = 0u;
	m_presenter.SetGammaRamp(m_gamma); m_scanline.Reset();
	InitDefaultState();

	if (!m_curCmd)
		m_curCmd = &m_presenter.AcquireWriteSlot(m_curSlot);
	m_curCmd->Emit(CmdOp::ResetState, CmdSetU32{ 0, 0 });
	EmitTargets();
	ReplayAllStateToCmd();
	RecordLifecycle(LifecycleEvent::Reset, m_pp.BackBufferWidth, m_pp.BackBufferHeight);
	if ((m_pp.BackBufferWidth != oldW || m_pp.BackBufferHeight != oldH) && IsGta10US())
		m_postFxRasterPending = true;
	if (pPP) m_pp.BackBufferCount = pPP->BackBufferCount; // Only now: a failed Reset keeps the old buffers.
	LogInfo("Device Reset completed (%ux%u)", m_pp.BackBufferWidth, m_pp.BackBufferHeight);
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::EndScene()
{
	static std::atomic<bool> s_started{false};
	const bool trace = !s_started.load(std::memory_order_relaxed) &&
	                   !s_started.exchange(true, std::memory_order_relaxed) && StartupDiagnosticsEnabled();
	if (trace) LogInfo("DIAG: first EndScene entered detour=%d", m_detourEndScene != nullptr);
	FlushRetainedIfPending(); FlushRwDirtyStatesIfPending();
	static thread_local bool t_inEndScene = false;
	if (m_detourEndScene && !t_inEndScene) {
		void *target = nullptr;
		if (!IsExternalCaptureD3D9Detour(m_detourEndScene)) {
			target = m_detourEndScene;
			if (void *plug = ResolveExternalPluginDetour(m_detourEndScene)) m_lastPluginEndScene = plug;
		} else {
			if (!m_lastPluginEndScene) m_lastPluginEndScene = GetPreCapturePluginDetour(2);
			if (m_lastPluginEndScene && !IsExternalCaptureD3D9Detour(m_lastPluginEndScene))
				target = m_lastPluginEndScene;
		}
		if (target) {
			t_inEndScene = true;
			HRESULT hr = D3D_OK; const uint32_t seq0 = m_endSceneInternalSeq;
			const bool ok = InvokeD3D9EndSceneDetourSafe(target, this, hr);
			if (trace) LogInfo("DIAG: first EndScene detour returned ok=%d hr=0x%08X internal=%d",
			                   ok, static_cast<unsigned>(hr), m_endSceneInternalSeq != seq0);
			t_inEndScene = false;
			if (!ok) { if (target == m_lastPluginEndScene) m_lastPluginEndScene = nullptr; else m_detourEndScene = nullptr; }
			if (ok || m_endSceneInternalSeq != seq0) return hr;
		}
	}
	const HRESULT hr = EndSceneInternal();
	if (trace) LogInfo("DIAG: first EndScene internal returned hr=0x%08X", static_cast<unsigned>(hr));
	return hr;
}

HRESULT ProxyD3D11Device9::EndSceneInternal()
{
	++m_endSceneInternalSeq; FlushRetainedIfPending();
	LARGE_INTEGER li{}; QueryPerformanceCounter(&li); m_dbgEndSceneQpc = li.QuadPart; SetSimCpuPhase(kSimPhaseEndToPres);
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::Present(CONST RECT *pSrc, CONST RECT *pDst, HWND hWnd, CONST RGNDATA *pDirty)
{
	static std::atomic<bool> s_started{false};
	const bool trace = !s_started.load(std::memory_order_relaxed) &&
	                   !s_started.exchange(true, std::memory_order_relaxed) && StartupDiagnosticsEnabled();
	if (trace) LogInfo("DIAG: first Present entered detour=%d", m_detourPresent != nullptr);
	static thread_local bool t_inPresent = false;
	if (m_detourPresent && !t_inPresent) {
		void *target = nullptr;
		if (!IsExternalCaptureD3D9Detour(m_detourPresent)) {
			target = m_detourPresent;
			if (void *plug = ResolveExternalPluginDetour(m_detourPresent)) m_lastPluginPresent = plug;
		} else {
			if (!m_lastPluginPresent) m_lastPluginPresent = GetPreCapturePluginDetour(0);
			if (m_lastPluginPresent && !IsExternalCaptureD3D9Detour(m_lastPluginPresent))
				target = m_lastPluginPresent;
		}
		if (target) {
			t_inPresent = true;
			HRESULT hr = D3DERR_DEVICELOST; const uint32_t seq0 = m_presentDispatch.sequence;
			const bool ok = InvokeD3D9PresentDetourSafe(target, this, pSrc, pDst, hWnd, pDirty, hr);
			if (trace) LogInfo("DIAG: first Present detour returned ok=%d hr=0x%08X internal=%d",
			                   ok, static_cast<unsigned>(hr), m_presentDispatch.sequence != seq0);
			t_inPresent = false;
			if (!ok) { if (target == m_lastPluginPresent) m_lastPluginPresent = nullptr; else m_detourPresent = nullptr; }
			if (m_presentDispatch.Resolve(seq0, ok, hr)) return hr;
		}
	}
	const HRESULT hr = PresentInternal();
	if (trace) LogInfo("DIAG: first Present internal returned hr=0x%08X", static_cast<unsigned>(hr));
	return hr;
}

HRESULT ProxyD3D11Device9::PresentInternal()
{
	m_presentDispatch.Begin();
	if (m_presentDispatch.sequence == 1u)
		LogInfo("Boot: entering first D3D9 Present");
	LARGE_INTEGER tp0{};
	QueryPerformanceCounter(&tp0); SetSimCpuPhase(kSimPhasePresent);
	mc::sim::SetRendererOptWidePhase(false);
	FlushRetainedIfPending(); FlushRwDirtyStatesIfPending();
	// Run FSE mode transitions outside m_apiLock so DXGI's synchronous SendMessage(WM_SIZE/WM_DISPLAYCHANGE)
	// cannot reenter WndProc while another thread blocks on m_apiLock.
	if (!m_presenter.IsDeviceRemoved())
		m_presenter.SyncExclusiveFullscreenMain(false);
	const HRESULT hr = m_presentDispatch.RunLocked(m_apiLock.enabled ? &m_apiLock.cs : nullptr, [&] { return PresentLocked(tp0); });
	if (SUCCEEDED(hr)) PrewarmSkinShaders();
	return hr;
}

HRESULT ProxyD3D11Device9::PresentLocked(LARGE_INTEGER tp0)
{
	LARGE_INTEGER tp1{};
	DrainAsyncUploads(); FlushOffscreenCmdIfDirty(); m_mainColorCopied = false;
	if (m_presenter.IsDeviceRemoved()) { if (m_curCmd) m_curCmd->Reset(static_cast<uint32_t>(m_frameId.fetch_add(1u, std::memory_order_relaxed) + 1u)); return D3DERR_DEVICELOST; }
	if (m_postFxRasterPending && GetCurrentThreadId() == m_simThreadId) {
		// Native raster creation can reenter the device and publish another reset.
		m_postFxRasterPending = false;
		if (!sim::SyncPostFxRaster(m_pp.BackBufferWidth, m_pp.BackBufferHeight))
			m_postFxRasterPending = true;
	}

	const bool minimized = (m_hwnd && IsIconic(m_hwnd) != FALSE);
	AcquireSRWLockExclusive(&m_statsLock);
	m_lastStats = m_curStats;
	ReleaseSRWLockExclusive(&m_statsLock);
	m_curStats  = {};
	const uint64_t curFrameId = m_frameId.load(std::memory_order_relaxed);
	if (m_simViewPublishFn)
		m_simViewPublishFn(m_last3DView, m_last3DProj, curFrameId, m_hasLast3DView, tp0.QuadPart);
	FlushPendingCpuTrims(2u);
	const bool menuActive = (m_menuActiveFn && m_menuActiveFn());
	const bool allowReplay = !m_replayBlocks.current && !menuActive && m_hasLast3DView;
	m_replayBlocks.Submitted(curFrameId, menuActive, m_hasLast3DView,
	                         m_curCmd && m_curSlot >= 0 && m_curCmd->CanReplay(), minimized);
	m_mainColorDirtyThisFrame = false; m_mainColorCopied = false;
	m_emittedRetainedThisFrame = false; m_last3DViewFromThisFrame = false; m_viewProjDirty = true; m_curPassthroughMotionId = 0u;
	FlushOffscreenCmdIfDirty();
	if (IsSimDumpActive())
		DebugDumpOnSimFrameEnd(curFrameId);
	if (m_curCmd && m_curSlot >= 0) {
		const uint32_t kb = static_cast<uint32_t>(m_curCmd->ArenaBytes() >> 10u);
		uint32_t prev = Diag().arenaPeakKB.load(std::memory_order_relaxed);
		while (kb > prev && !Diag().arenaPeakKB.compare_exchange_weak(prev, kb, std::memory_order_relaxed)) {}
		m_skinnedArenaSlices.clear(); m_worldTextArenaSlices.clear(); SyncHeldDeviceRefs();
		// A failed state command leaves the executor behind the D3D9 shadow until the next full snapshot.
		const bool complete = m_curCmd->CanReplay();
		if (!complete) m_needPodSync = true;
		if (curFrameId == 1u)
			LogInfo("Boot: submitting first frame (minimized=%d, async=%d)", minimized, g_cfg.asyncPresent);
		m_presenter.SubmitSlot(m_curSlot,
		                       m_mainColor ? m_mainColor->Srv() : nullptr,
		                       m_mainColor ? m_mainColor->Rtv() : nullptr,
		                       minimized, &m_deferQueue, curFrameId, allowReplay && complete);
		m_curCmd  = nullptr;
		m_curSlot = -1;
	}
	if (curFrameId == 300u || curFrameId == 600u || curFrameId == 1000u)
		LogInfo("SimFrame %llu reached (RenderFPS=%.1f)", static_cast<unsigned long long>(curFrameId), m_presenter.MeasuredRenderFps());

	const uint64_t nextFrameId = m_frameId.fetch_add(1u, std::memory_order_acq_rel) + 1u;
	SentinelOnHealthyFrame();

	bool wantTrimPools = false;
	uint32_t trimFreeVa = 0u;
	if ((nextFrameId & 0x7Fu) == 0u) {
		uint32_t freeVa = 0;
		const bool trim = SentinelTakeVaTrimRequest(freeVa);
		const size_t staging = UpdateRawPoolPressure(freeVa);
		UpdateTex2DPoolBudget(freeVa);
		if (trim) {
			RecordLifecycle(LifecycleEvent::VaTrim, freeVa, 0);
			AcquireSRWLockShared(&m_texPoolLock);
			const uint64_t pooled = m_texPoolBytes;
			ReleaseSRWLockShared(&m_texPoolLock);
			// The pools above are not the largest block under pressure: five 128 MB command arenas are.
			const size_t freedArena = m_presenter.TrimIdleArenaMemory(m_curSlot) +
			                          m_offscreenCmd.ReleaseIdleMemory(!m_savedMainCmd && !m_offscreenDirty);
			LogWarn("VA Guard: low 32-bit VA (%u MB free) -> trimming GPU/RT pools "
			        "(idleCPU=%zuKB pendingCPU=%lluKB pooledTexEst=%lluKB arenaFreed=%zuKB)",
			        freeVa, staging >> 10, m_pendingCpuTrimBytes >> 10, pooled >> 10, freedArena >> 10);
			FlushPendingCpuTrims(0u);
			RawByteBufTrim();
			m_recentUploads.Trim();
			m_presenter.RequestReadbackTrim();
			m_presenter.RequestDxgiTrim();
			if (freeVa > 0u && freeVa < kLowVaCritThresholdMB)
				ClearTex2DPool();
			m_trimTexThrough = nextFrameId;
			trimFreeVa = freeVa;
			wantTrimPools = true;
		}
		if ((nextFrameId & 0xFFu) == 0u && m_presenter.CheckHeartbeatStalled())
			LogWarn("RenderThread heartbeat stalled > 2500 ms");
	}

	if (m_trimTexThrough) TrimRetiredTextures();
	if (m_presenter.IsVirtualGpu() && m_mainDepth && m_mainColor && !m_depthViewBlocked &&
	    (m_mainDepth->Srv() != nullptr) != (g_cfg.ambientOcclusion > 0u)) {
		m_presenter.Drain();
		const UINT w = m_mainDepth->Desc().Width, h = m_mainDepth->Desc().Height;
		D3D11_TEXTURE2D_DESC cDesc{};
		if (m_mainColor->D3DTex()) m_mainColor->D3DTex()->GetDesc(&cDesc);
		const DXGI_SAMPLE_DESC sDesc = (cDesc.SampleDesc.Count > 1u) ? cDesc.SampleDesc : DXGI_SAMPLE_DESC{ 1u, 0u };
		const bool isMs = (sDesc.Count > 1u), needSrv = (g_cfg.ambientOcclusion > 0u);
		D3D11_TEXTURE2D_DESC dd{ w, h, 1u, 1u, needSrv ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_D32_FLOAT, sDesc,
		                         D3D11_USAGE_DEFAULT, needSrv ? (D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE) : static_cast<UINT>(D3D11_BIND_DEPTH_STENCIL), 0u, 0u };
		ID3D11Texture2D *dTex = nullptr; ID3D11DepthStencilView *dDsv = nullptr; ID3D11ShaderResourceView *dSrv = nullptr;
		if (ID3D11Device *dev = m_presenter.Device(); dev) {
			const HRESULT hrTex = dev->CreateTexture2D(&dd, nullptr, &dTex);
			if (FAILED(hrTex) || !dTex) {
				m_depthViewBlocked = true;
				LogWarn("AO retarget: depth texture failed hr=0x%08X (%ux%u), keeping old depth surface",
				        static_cast<unsigned>(hrTex), w, h);
			} else {
				D3D11_DEPTH_STENCIL_VIEW_DESC dsvd{ DXGI_FORMAT_D32_FLOAT, isMs ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D, 0u, {} };
				const HRESULT hrDsv = dev->CreateDepthStencilView(dTex, &dsvd, &dDsv);
				if (FAILED(hrDsv) || !dDsv) {
					// Swapping in a surface with a null view would drop depth testing mid-session.
					m_depthViewBlocked = true;
					LogWarn("AO retarget: depth view failed hr=0x%08X (%ux%u), keeping old depth surface",
					        static_cast<unsigned>(hrDsv), w, h);
					if (dDsv) { dDsv->Release(); dDsv = nullptr; }
					dTex->Release();
				} else {
					if (needSrv) {
						D3D11_SHADER_RESOURCE_VIEW_DESC dsrvd{ DXGI_FORMAT_R32_FLOAT, isMs ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D, {} };
						if (!isMs) dsrvd.Texture2D.MipLevels = 1u;
						const HRESULT hrSrv = dev->CreateShaderResourceView(dTex, &dsrvd, &dSrv);
						if (FAILED(hrSrv) || !dSrv) {
							m_depthViewBlocked = true; // otherwise this block retries every frame
							LogWarn("AO retarget: depth SRV failed hr=0x%08X (%ux%u), AO stays off",
							        static_cast<unsigned>(hrSrv), w, h);
							if (dSrv) { dSrv->Release(); dSrv = nullptr; }
						}
					}
					m_mainDepth->UpdateMainTargets(dTex, nullptr, dDsv, dSrv, w, h);
					if (dDsv) dDsv->Release(); if (dSrv) dSrv->Release(); dTex->Release();
				}
			}
		}
	}

	LARGE_INTEGER tw0{}, tw1{}, tf{}; QueryPerformanceCounter(&tw0);
	m_curCmd = &m_presenter.AcquireWriteSlot(m_curSlot);
	QueryPerformanceCounter(&tw1); QueryPerformanceFrequency(&tf);
	m_dbgLastWaitSlotMs = (tf.QuadPart > 0) ? static_cast<float>(static_cast<double>(tw1.QuadPart - tw0.QuadPart) * 1000.0 / static_cast<double>(tf.QuadPart)) : 0.0f;
	if (g_cfg.autoDumpFrame > 0u && nextFrameId == g_cfg.autoDumpFrame)
		RequestFrameDump();
	DebugDumpOnSimFrameStart(nextFrameId, m_curCmd->FrameSeq(), menuActive, m_presenter.LastFocused(),
	                         m_d3dCursorVis.load(std::memory_order_relaxed),
	                         m_pp.BackBufferWidth, m_pp.BackBufferHeight);
	m_mapReserve.EndFrame(wantTrimPools);
	if (wantTrimPools)
		m_curCmd->Emit(CmdOp::RetainedTrimPools, CmdSetU32{ 0, trimFreeVa });
	// Emit deferred texture evictions at frame START so newly freed Texture2DArray slices never
	// collide with draws recorded earlier in the same frame.
	{
		m_evictScratch.clear();
		AcquireSRWLockExclusive(&m_evictLock);
		if (!m_pendingEvicts.empty())
			m_evictScratch.swap(m_pendingEvicts);
		ReleaseSRWLockExclusive(&m_evictLock);
		for (uint64_t k : m_evictScratch)
			m_curCmd->Emit(CmdOp::RetainedEvictTex, CmdRetainedEvictTex{ k });
	}
	EmitTargets();
	ReplayAllStateToCmd();
	QueryPerformanceCounter(&tp1);
	Diag().simPresQpc += static_cast<uint64_t>(tp1.QuadPart - tp0.QuadPart);
	m_dbgPrevPresEndQpc = tp1.QuadPart; m_dbgBeginSceneQpc = 0; m_dbgEndSceneQpc = 0; SetSimCpuPhase(kSimPhaseGame);
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::GetBackBuffer(UINT swapChain, UINT idx, D3DBACKBUFFER_TYPE, IDirect3DSurface9 **pp)
{
	if (!pp) return D3DERR_INVALIDCALL;
	*pp = (swapChain == 0u && idx < (std::max)(1u, m_pp.BackBufferCount)) ? m_mainColor : nullptr; // Callers count buffers until this fails.
	if (*pp) (*pp)->AddRef();
	return *pp ? D3D_OK : D3DERR_INVALIDCALL;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::Clear(DWORD count, CONST D3DRECT *rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil)
{
	FlushRetainedIfPending(); FlushRwDirtyStatesIfPending();
	ApiLockGuard lock(&m_apiLock);
	auto &cmd = Cmd();
	if (m_curRT) { cmd.Retain(m_curRT); MarkRtWritten(m_curRT); }
	if (m_curDS) { cmd.Retain(m_curDS); }

	const LONG rtW = m_curRT ? static_cast<LONG>(m_curRT->Desc().Width)  : static_cast<LONG>(m_pp.BackBufferWidth);
	const LONG rtH = m_curRT ? static_cast<LONG>(m_curRT->Desc().Height) : static_cast<LONG>(m_pp.BackBufferHeight);
	RECT clip{
		static_cast<LONG>(m_vp.X), static_cast<LONG>(m_vp.Y),
		static_cast<LONG>(m_vp.X + m_vp.Width), static_cast<LONG>(m_vp.Y + m_vp.Height)
	};
	if (clip.left < 0) clip.left = 0;
	if (clip.top < 0)  clip.top  = 0;
	if (clip.right > rtW)  clip.right  = rtW;
	if (clip.bottom > rtH) clip.bottom = rtH;
	if (m_rs[D3DRS_SCISSORTESTENABLE] != 0) {
		clip.left   = (std::max)(clip.left,   m_scissor.left);
		clip.top    = (std::max)(clip.top,    m_scissor.top);
		clip.right  = (std::min)(clip.right,  m_scissor.right);
		clip.bottom = (std::min)(clip.bottom, m_scissor.bottom);
	}
	if (clip.right <= clip.left || clip.bottom <= clip.top)
		return D3D_OK;

	D11Surface9 *effClearDs = m_effectiveDS;
	if (effClearDs) { cmd.Retain(effClearDs); if (flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) MarkDsWritten(effClearDs); }
	auto emitClearRect = [&](const RECT &rc) {
		if (rc.right <= rc.left || rc.bottom <= rc.top) return;
		const bool fullRt = (rc.left == 0 && rc.top == 0 && rc.right == rtW && rc.bottom == rtH);
		// m_mainDepth always has an S8 stencil plane on non-virtual GPUs; if a mod (e.g. RefreshRateFix) leaves
		// _RwD3D9HasStencilBuffer==0 so Clear passes ZBUFFER only, still zero stencil to prevent CStencilShadows burn-in.
		const bool autoClearSt = (effClearDs == m_mainDepth) && fullRt && m_mainHasStencil &&
		                         ((flags & D3DCLEAR_ZBUFFER) != 0u) && ((flags & D3DCLEAR_STENCIL) == 0u);
		const DWORD effFlags = autoClearSt ? (flags | D3DCLEAR_STENCIL) : flags;
		const DWORD effSt    = autoClearSt ? 0u : stencil;
		CmdClear c{ m_curRT ? m_curRT->Rtv() : nullptr, effClearDs ? effClearDs->Dsv() : nullptr, effFlags, color, z, effSt, fullRt ? 0u : 1u, rc };
		cmd.Emit(CmdOp::Clear, c);
	};

	if (count > 0 && rects != nullptr) {
		for (DWORD i = 0; i < count; ++i) {
			RECT r{
				(std::max)(clip.left,   rects[i].x1),
				(std::max)(clip.top,    rects[i].y1),
				(std::min)(clip.right,  rects[i].x2),
				(std::min)(clip.bottom, rects[i].y2)
			};
			emitClearRect(r);
		}
	} else {
		emitClearRect(clip);
	}
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::StretchRect(IDirect3DSurface9 *src, CONST RECT *srcR,
                                                         IDirect3DSurface9 *dst, CONST RECT *dstR,
                                                         D3DTEXTUREFILTERTYPE filter)
{
	if (auto *plain = static_cast<D11Surface9 *>(src); plain && dst && !plain->D3DTex())
		return StretchPlainSurface(plain, srcR, static_cast<D11Surface9 *>(dst), dstR, filter);
	FlushRetainedIfPending(); FlushRwDirtyStatesIfPending();
	if (!DrainAsyncUploads()) return D3DERR_OUTOFVIDEOMEMORY;
	ApiLockGuard lock(&m_apiLock);
	auto *s = static_cast<D11Surface9 *>(src);
	auto *d = static_cast<D11Surface9 *>(dst);
	if (!s || !d || !s->D3DTex() || !d->D3DTex())
		return D3DERR_INVALIDCALL;
	FrameCmdBuffer *pCmd = nullptr;
	const bool inOffSr = CheckOffscreenStretchRect(s, d, pCmd);
	auto &cmd = *pCmd;
	if (!cmd.CanReplay()) return D3DERR_OUTOFVIDEOMEMORY;
	cmd.Retain(s); cmd.Retain(d);
	if (!inOffSr) MarkRtWritten(d);
	CmdStretchRect c{};
	c.srcTex     = s->D3DTex();
	c.srcSrv     = s->Srv() ? s->Srv() : (s->OwnerTex() ? s->OwnerTex()->Srv() : nullptr);
	c.srcSubres  = s->Subresource();
	c.srcW       = s->Desc().Width;
	c.srcH       = s->Desc().Height;
	c.hasSrcRect = srcR ? 1u : 0u;
	if (srcR) c.srcRect = *srcR;
	c.dstTex     = d->D3DTex();
	const LONG sw = srcR ? (srcR->right - srcR->left) : static_cast<LONG>(s->Desc().Width);
	const LONG sh = srcR ? (srcR->bottom - srcR->top) : static_cast<LONG>(s->Desc().Height);
	const LONG dw = dstR ? (dstR->right - dstR->left) : static_cast<LONG>(d->Desc().Width);
	const LONG dh = dstR ? (dstR->bottom - dstR->top) : static_cast<LONG>(d->Desc().Height);
	D3D11_TEXTURE2D_DESC sDesc{}, dDesc{};
	s->D3DTex()->GetDesc(&sDesc); d->D3DTex()->GetDesc(&dDesc);
	const bool msaaNeedBlit = (sDesc.SampleDesc.Count != dDesc.SampleDesc.Count) &&
	                          ((sDesc.SampleDesc.Count == 1u) ||
	                           sw != dw || sh != dh || srcR != nullptr || dstR != nullptr ||
	                           sDesc.Width != dDesc.Width || sDesc.Height != dDesc.Height || sDesc.Format != dDesc.Format);
	const bool needBlit = (sw != dw || sh != dh || sDesc.Format != dDesc.Format || msaaNeedBlit);
	c.dstRtv     = needBlit ? d->EnsureRtv() : d->Rtv();
	if (needBlit && !c.dstRtv) return D3DERR_INVALIDCALL;
	c.forceBlit  = needBlit ? 1u : 0u;
	c.dstSubres  = d->Subresource();
	c.dstW       = d->Desc().Width;
	c.dstH       = d->Desc().Height;
	c.hasDstRect = dstR ? 1u : 0u;
	if (dstR) c.dstRect = *dstR;
	c.linearFilter = (filter >= D3DTEXF_LINEAR) ? 1u : 0u;
	cmd.Emit(CmdOp::StretchRect, c);
	if (!cmd.CanReplay()) return D3DERR_OUTOFVIDEOMEMORY;
	if (d->HasReadShadow() && !srcR && !dstR && !needBlit && s != m_mainColor &&
	    sDesc.SampleDesc.Count == 1 && dDesc.SampleDesc.Count == 1 && (sDesc.BindFlags & D3D11_BIND_RENDER_TARGET))
		cmd.MarkShadowCopy();
	if (d->Subresource() == 0 && d->OwnerTex() && d->OwnerTex()->HasAutoGenMips() && d->OwnerTex()->FullSrv()) {
		cmd.Retain(d->OwnerTex());
		cmd.Emit(CmdOp::GenerateMips, CmdGenerateMips{ d->OwnerTex()->FullSrv() });
		d->OwnerTex()->MarkAllMipsUploaded();
	}
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::ColorFill(IDirect3DSurface9 *surf, CONST RECT *rc, D3DCOLOR col)
{
	if (auto *plain = static_cast<D11Surface9 *>(surf); plain && !plain->D3DTex()) return plain->ColorFillCpu(rc, col);
	FlushRetainedIfPending(); FlushRwDirtyStatesIfPending();
	ApiLockGuard lock(&m_apiLock);
	auto *s = static_cast<D11Surface9 *>(surf);
	if (!s) return D3DERR_INVALIDCALL;
	ID3D11RenderTargetView *rtv = s->EnsureRtv();
	if (!rtv) return D3DERR_INVALIDCALL;
	FrameCmdBuffer *pCmd = nullptr;
	const bool inOffCf = CheckOffscreenStretchRect(nullptr, s, pCmd);
	auto &cmd = *pCmd;
	cmd.Retain(s);
	if (!inOffCf) MarkRtWritten(s);
	const LONG w = static_cast<LONG>(s->Desc().Width);
	const LONG h = static_cast<LONG>(s->Desc().Height);
	RECT r = rc ? RECT{ (std::max)(0L, rc->left), (std::max)(0L, rc->top),
	                    (std::min)(w, rc->right), (std::min)(h, rc->bottom) }
	            : RECT{ 0, 0, w, h };
	if (r.right <= r.left || r.bottom <= r.top) return D3D_OK;
	const bool full = (r.left == 0 && r.top == 0 && r.right == w && r.bottom == h);
	CmdClear c{ rtv, nullptr, D3DCLEAR_TARGET, col, 1.0f, 0, full ? 0u : 1u, r };
	cmd.Emit(CmdOp::Clear, c);
	if (s->Subresource() == 0 && s->OwnerTex() && s->OwnerTex()->HasAutoGenMips() && s->OwnerTex()->FullSrv()) {
		cmd.Retain(s->OwnerTex());
		cmd.Emit(CmdOp::GenerateMips, CmdGenerateMips{ s->OwnerTex()->FullSrv() });
		s->OwnerTex()->MarkAllMipsUploaded();
	}
	return D3D_OK;
}

void ProxyD3D11Device9::FlushArenaIfNearFull(uint32_t incomingBytes)
{
	if (m_savedMainCmd) {
		if (m_offscreenCmd.CmdBytes() > 0u && m_offscreenCmd.ArenaBytes() + incomingBytes + 64u > (32u * 1024u * 1024u)) {
			LogInfo("FlushArenaIfNearFull: flushing %zu KB offscreen arena mid-load", m_offscreenCmd.ArenaBytes() / 1024u);
			m_presenter.ExecuteOffscreenCmdSync(m_offscreenCmd, m_mainColor ? m_mainColor->Rtv() : nullptr);
			m_offscreenCmd.Reset(0x80000000u | (++m_offscreenSeq));
			m_offscreenDirty = false;
			EmitTargets(); m_needPodSync = true; ReplayAllStateToCmd();
		}
		return;
	}
	if (!m_curCmd || m_curSlot < 0 || m_curCmd->CmdBytes() == 0 || m_curCmd->ArenaBytes() == 0)
		return;
	if (m_curCmd->ArenaBytes() + incomingBytes + 64u > (8u * 1024u * 1024u)) FlushRetainedIfPending();
	const bool canPreserve = !m_mainColorDirtyThisFrame && !m_emittedRetainedThisFrame;
	// Stream textures/buffers in 8 MB chunks during pre-render loads (or 32 MB mid-frame) so 32-bit VA never OOMs at 128 MB.
	const size_t watermark = canPreserve ? (8u * 1024u * 1024u) : kMidFrameUploadBytes;
	if (m_curCmd->ArenaBytes() + incomingBytes + 64u <= watermark)
		return;
	if (!canPreserve)
		LogInfo("FlushArenaIfNearFull: flushing %zu KB arena mid-load", m_curCmd->ArenaBytes() / 1024u);
	SyncHeldDeviceRefs(); m_presenter.SubmitSlot(m_curSlot, nullptr, m_mainColor ? m_mainColor->Rtv() : nullptr,
	                       true, &m_deferQueue, m_frameId.load(std::memory_order_relaxed), false, canPreserve);
	m_curCmd = &m_presenter.AcquireWriteSlot(m_curSlot);
	EmitTargets();
	ReplayAllStateToCmd();
	if (!canPreserve)
		m_replayBlocks.current |= ReplayBlockTrace::UploadSplit;
}

bool ProxyD3D11Device9::ReclaimSurfaceCpuWriteAccess(D11Surface9 *surf, bool needNewAlloc, bool wantZero)
{
	if (GetCurrentThreadId() == m_simThreadId)
		FlushRetainedIfPending();
	ApiLockGuard lock(&m_apiLock);
	return ReclaimSurfaceCpuWriteAccessLocked(surf, needNewAlloc, wantZero, true);
}

bool ProxyD3D11Device9::ReclaimSurfaceCpuWriteAccessLocked(D11Surface9 *surf, bool needNewAlloc, bool wantZero, bool allowFlushMainCmd)
{
	const bool onSim = (GetCurrentThreadId() == m_simThreadId);
	if (!onSim) {
		DrainStaticTexUploads();
		m_presenter.Drain();
		if (needNewAlloc) {
			RawByteBufTrim();
			return surf ? surf->EnsureCpuBuf(wantZero) : false;
		}
		return !surf || !surf->CpuBuf().isShared();
	}

	auto flushPendingCmds = [&]() {
		if (!allowFlushMainCmd) return;
		if (m_offscreenCmd.CmdBytes() > 0u) {
			m_presenter.ExecuteOffscreenCmdSync(m_offscreenCmd, m_mainColor ? m_mainColor->Rtv() : nullptr);
			m_offscreenCmd.Reset(0x80000000u | (++m_offscreenSeq));
			m_offscreenDirty = false;
			if (m_savedMainCmd) {
				EmitTargets();
				m_needPodSync = true;
				ReplayAllStateToCmd();
			}
		}
		if (!m_savedMainCmd && m_curCmd && m_curSlot >= 0 && m_curCmd->CmdBytes() > 0u) {
			const bool canPreserve = !m_mainColorDirtyThisFrame && !m_emittedRetainedThisFrame;
			SyncHeldDeviceRefs();
			m_presenter.SubmitSlot(m_curSlot, nullptr, m_mainColor ? m_mainColor->Rtv() : nullptr,
			                       true, &m_deferQueue, m_frameId.load(std::memory_order_relaxed), false, canPreserve);
			m_curCmd = &m_presenter.AcquireWriteSlot(m_curSlot);
			EmitTargets();
			ReplayAllStateToCmd();
			if (!canPreserve)
				m_replayBlocks.current |= ReplayBlockTrace::UploadSplit;
			m_presenter.Drain();
		}
	};

	if (!needNewAlloc) {
		DrainStaticTexUploads();
		if (!surf || !surf->CpuBuf().isShared()) return true;
		m_presenter.Drain();
		if (!surf->CpuBuf().isShared()) return true;
		flushPendingCmds();
		return !surf->CpuBuf().isShared();
	}

	// Stage 1: drain in-flight uploads and return pending surface trims to RawByteBufPool.
	DrainStaticTexUploads();
	m_presenter.Drain();
	FlushPendingCpuTrims(0u);
	m_recentUploads.Trim();
	if (surf && surf->EnsureCpuBuf(wantZero)) return true;

	// Stage 2: release idle pooled memory and oversized arenas back to 32-bit VA.
	RawByteBufTrim();
	m_presenter.TrimIdleArenaMemory(m_curSlot);
	m_offscreenCmd.ReleaseIdleMemory(!m_savedMainCmd && !m_offscreenDirty);
	ClearTex2DPool();
	m_presenter.RequestReadbackTrim();
	m_presenter.RequestDxgiTrim();
	if (surf && surf->EnsureCpuBuf(wantZero)) return true;

	// Stage 3: flush live command streams holding retained upload snapshots, then retry once more.
	flushPendingCmds();
	FlushPendingCpuTrims(0u);
	RawByteBufTrim();
	return surf ? surf->EnsureCpuBuf(wantZero) : false;
}

void ProxyD3D11Device9::OnWindowResized(UINT w, UINT h)
{
	if (w >= 64u && h >= 64u)
		m_presenter.ResizeSwapChain(w, h);
}

void STDMETHODCALLTYPE ProxyD3D11Device9::SetGammaRamp(UINT, DWORD, CONST D3DGAMMARAMP *p)
{
	if (!p) return;
	// PsBlitGamma shades only this swapchain (never the OS desktop LUT), so honor SetGammaRamp
	// across fullscreen, borderless (-window / Radmir clientside.dll / crashes.asi), and windowed modes.
	m_gamma = *p;
	m_presenter.SetGammaRamp(*p);
}

uint32_t ProxyD3D11Device9::OnWindowActivated()
{
	return m_presenter.NotifyActivated();
}

uint32_t ProxyD3D11Device9::OnWindowDeactivated()
{
	return m_presenter.NotifyDeactivated();
}

void ProxyD3D11Device9::OnFullscreenDeactivated()
{
	if (m_presenter.IsAppActive())
		m_presenter.NotifyDeactivated();
	if (m_presenter.IsExclusiveFullscreen()) m_presenter.SyncExclusiveFullscreenMain(true, true);
	if (m_displayModeChanged) {
		const char *dev = m_dispDevice[0] ? m_dispDevice : nullptr;
		ChangeDisplaySettingsExA(dev, nullptr, nullptr, 0, nullptr);
	}
}

void ProxyD3D11Device9::OnWindowRestored(uint32_t actSeq)
{
	if (!m_presenter.FocusState().ShouldExecuteDeferredRestore(actSeq))
		return;
	// A mode switched by the emulated path was released on Alt+Tab and must be re-applied below.
	const bool reapplyMode = m_displayModeChanged && !m_presenter.FseOwnsDisplayMode();
	if (g_cfg.exclusiveFullscreen && !g_cfg.borderless && !m_presenter.IsUserWindowed() && !reapplyMode) {
		if (m_hwnd && IsWindow(m_hwnd) && IsIconic(m_hwnd)) ShowWindow(m_hwnd, SW_RESTORE);
		m_presenter.NotifyRestored(); m_presenter.SyncExclusiveFullscreenMain(true);
		if (!m_presenter.IsExclusiveFullscreen() && m_presenter.SwapWidth() >= 64u && m_presenter.SwapHeight() >= 64u &&
		    m_presenter.IsHybridGpu())
			m_presenter.ResizeSwapChain(m_presenter.SwapWidth(), m_presenter.SwapHeight(), true);
	} else {
		if (m_displayModeChanged && m_dispW >= 64u && m_dispH >= 64u) {
			DEVMODEA dm{}; dm.dmSize = sizeof(dm); dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
			dm.dmPelsWidth = m_dispW; dm.dmPelsHeight = m_dispH; dm.dmBitsPerPel = 32;
			ChangeDisplaySettingsExA(m_dispDevice[0] ? m_dispDevice : nullptr, &dm, nullptr, CDS_FULLSCREEN, nullptr);
			if (m_hwnd && IsWindow(m_hwnd)) {
				if (IsIconic(m_hwnd)) ShowWindow(m_hwnd, SW_RESTORE);
				HMONITOR hMon = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
				MONITORINFO mi{ sizeof(mi) };
				RECT monRc{ 0, 0, static_cast<LONG>(m_dispW), static_cast<LONG>(m_dispH) };
				if (hMon && GetMonitorInfoA(hMon, &mi)) monRc = mi.rcMonitor;
				SetWindowPos(m_hwnd, HWND_NOTOPMOST, monRc.left, monRc.top,
				             static_cast<int>(m_dispW), static_cast<int>(m_dispH), SWP_FRAMECHANGED | SWP_SHOWWINDOW);
			}
		}
		m_presenter.NotifyRestored();
		if (!m_presenter.IsUserWindowed() && m_presenter.SwapWidth() >= 64u && m_presenter.SwapHeight() >= 64u &&
		    (m_presenter.IsHybridGpu() || m_displayModeChanged))
			m_presenter.ResizeSwapChain(m_presenter.SwapWidth(), m_presenter.SwapHeight(), true);
	}
	m_presenter.SetGammaRamp(m_gamma);
	if (!m_d3dCursorVis.load(std::memory_order_relaxed) && !UiIsMenuOpen() &&
	    m_hwnd && m_presenter.IsAppActive() && GetForegroundWindow() == m_hwnd) {
		::SetCursor(nullptr);
	}
}

} // namespace mc::gfx
