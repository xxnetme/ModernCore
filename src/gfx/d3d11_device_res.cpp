// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "d3d11_device9.h"
#include "d3d11_formats.h"
#include "d3d11_shaders.h"
#include "front_buffer.h"
#include "../core/debug_activity.h"
#include "../core/debug_diag.h"
#include "../core/raster_read.h"
#include "../core/debug_session.h"
#include "../core/log.h"

#include <algorithm>
#include <intrin.h>
#include <stdio.h>
#include <string.h>
#include <utility>

namespace mc::gfx {

namespace {

UINT ComputeMipLevels(UINT w, UINT h, UINT req)
{
	UINT maxM = 1;
	UINT tw = w, th = h;
	while (tw > 1u || th > 1u) {
		tw = (std::max)(1u, tw >> 1);
		th = (std::max)(1u, th >> 1);
		++maxM;
	}
	if (req == 0 || req > maxM) return maxM;
	return req;
}

unsigned ReserveStartupShaderTrace(std::atomic<unsigned> &count)
{
	constexpr unsigned kMaxStartupTraces = 12u;
	if (!StartupDiagnosticsEnabled() || count.load(std::memory_order_relaxed) >= kMaxStartupTraces)
		return 0u;
	const unsigned id = count.fetch_add(1, std::memory_order_relaxed) + 1u;
	return id <= kMaxStartupTraces ? id : 0u;
}

size_t CountShaderDwords(const DWORD *func)
{
	if (!func) return 0;
	const DWORD ver = func[0];
	const uint32_t maj = (ver >> 8) & 0xFFu;
	size_t i = 1;
	while (i < 65536u) {
		const DWORD tok = func[i++];
		const uint32_t op = tok & 0xFFFFu;
		if (op == 0xFFFFu) return i;
		if (op == 0xFFFEu) {
			i += (tok >> 16) & 0x7FFFu;
			continue;
		}
		if (maj >= 2u) {
			i += (tok >> 24) & 0xFu;
		} else if (op == D3DSIO_DEF) {
			i += 5u;
		} else {
			while (i < 65536u && (func[i] & 0x80000000u) != 0u) ++i;
		}
	}
	return 0;
}

} // namespace

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::CreateTexture(UINT w, UINT h, UINT levels, DWORD usage,
                                                           D3DFORMAT fmt, D3DPOOL pool,
                                                           IDirect3DTexture9 **pp, HANDLE *pShared)
{
	if (!pp) return D3DERR_INVALIDCALL;
	*pp = nullptr;
	ID3D11Device *dev = m_presenter.Device();
	if (!dev) {
		if (ShouldLogAnomaly(Diag().texCreateFail, 8u)) LogWarn("CreateTexture failed: no D3D11 device (%ux%u fmt=0x%X)", w, h, static_cast<unsigned>(fmt));
		return D3DERR_DEVICELOST;
	}
	if (m_presenter.IsDeviceRemoved()) return D3DERR_DEVICELOST;
	auto &loss = m_presenter.TextureLoss();
	if (w == 0) w = 1;
	if (h == 0) h = 1;

	// Arizona RP CEF publishes browser HUD via D3D9Ex legacy KMT shared handles.
	// Per D3D9 non-Ex spec, creating a new shared resource (pShared && !*pShared) is invalid:
	// returning D3DERR_INVALIDCALL prevents OBS d3d9_shtex_init from activating a null handle (#173).
	if (pShared) {
		if (!*pShared) return D3DERR_INVALIDCALL;
		ID3D11Texture2D *sharedTex = nullptr;
		const HRESULT openHr = dev->OpenSharedResource(*pShared, IID_PPV_ARGS(&sharedTex));
		if (loss.Observe(dev, openHr)) return D3DERR_DEVICELOST;
		if (FAILED(openHr) || !sharedTex) {
			// A private texture here would look opened while nothing ever draws into it.
			if (ShouldLogAnomaly(Diag().texCreateFail, 16u))
				LogWarn("CreateTexture: shared handle not opened (%ux%u fmt=0x%X hr=0x%08X)", w, h,
				        static_cast<unsigned>(fmt), static_cast<unsigned>(openHr));
			return D3DERR_INVALIDCALL;
		}
		D3D11_TEXTURE2D_DESC td{};
		sharedTex->GetDesc(&td);
		ID3D11ShaderResourceView *srv = nullptr;
		const HRESULT srvHr = dev->CreateShaderResourceView(sharedTex, nullptr, &srv);
		if (loss.Observe(dev, srvHr)) {
			sharedTex->Release();
			return D3DERR_DEVICELOST;
		}
		if (FAILED(srvHr) || !srv) {
			if (ShouldLogAnomaly(Diag().texCreateFail, 16u))
				LogWarn("CreateTexture: no shader view for a shared texture (%ux%u dxgi=%u hr=0x%08X)", td.Width, td.Height,
				        static_cast<unsigned>(td.Format), static_cast<unsigned>(srvHr));
			sharedTex->Release();
			return TextureCreateError(srvHr);
		}
		*pp = new D11Texture9(this, sharedTex, srv, td.Width, td.Height, td.MipLevels,
		                      usage, fmt, pool, false);
		srv->Release();
		sharedTex->Release();
		return D3D_OK;
	}

	const bool isRT  = (usage & D3DUSAGE_RENDERTARGET) != 0, isDS = (usage & D3DUSAGE_DEPTHSTENCIL) != 0;
	const FormatInfo fi = GetFormatInfo(fmt, isRT, w, h);
	if (!fi.isKnown && fmt != D3DFMT_UNKNOWN) {
		const bool refuse = !pShared && !(usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) &&
		                    RequiresUnsupportedSampledTextureDecoding(fmt);
		LogUnmappedFormat("CreateTexture", fmt, refuse ? UnmappedFormatAction::RefuseSampledTexture
		                                      : UnmappedFormatAction::UseCompatibilityStorage);
		if (refuse) return D3DERR_INVALIDCALL;
	}
	bool isGen = ((usage & D3DUSAGE_AUTOGENMIPMAP) != 0) && !fi.isBlockCompressed && !fi.isDepth && !isDS && (fi.rtvFmt != DXGI_FORMAT_UNKNOWN);
	const bool virtGpu = m_presenter.IsVirtualGpu(), lowEndIgpu = m_presenter.IsLowEndIgpu(), isDyn = (usage & D3DUSAGE_DYNAMIC) != 0;
	const bool isGpuMippable = !virtGpu && !lowEndIgpu && !isDyn && !fi.isBlockCompressed && !fi.isDepth && !isDS &&
	                           (fi.texFmt == DXGI_FORMAT_B8G8R8A8_UNORM || fi.texFmt == DXGI_FORMAT_B8G8R8X8_UNORM || fi.texFmt == DXGI_FORMAT_R8G8B8A8_UNORM);
	UINT mips = isGen ? ComputeMipLevels(w, h, 0)
		: ((fi.isBlockCompressed && (usage & D3DUSAGE_AUTOGENMIPMAP) != 0 && levels == 0u) ? 1u : ComputeMipLevels(w, h, levels));
	bool canGenMips = isGen || (isGpuMippable && mips > 1u);

	D3D11_TEXTURE2D_DESC td{};
	td.Width = w; td.Height = h; td.MipLevels = mips; td.ArraySize = 1; td.Format = fi.texFmt;
	td.SampleDesc = { 1, 0 }; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (isDS || fi.isDepth) td.BindFlags |= D3D11_BIND_DEPTH_STENCIL;
	else if (isRT || canGenMips || (isGpuMippable && w <= 512u && h <= 512u)) td.BindFlags |= D3D11_BIND_RENDER_TARGET;
	if (canGenMips) td.MiscFlags |= D3D11_RESOURCE_MISC_GENERATE_MIPS;

	const bool poolable = !virtGpu && !isRT && !isDS && !fi.isDepth && !isGen;
	bool wantMip0 = (mips > 1u && !isGen && !isRT && !isDS);
	const Tex2DPoolKey pkey{ w, h, mips, fi.texFmt, fi.srvFmt, td.BindFlags, td.MiscFlags, wantMip0 };
	ID3D11Texture2D *tex = nullptr; ID3D11ShaderResourceView *srv = nullptr, *srvMip0 = nullptr;
	const bool fromPool = poolable && AcquirePooledTex(pkey, tex, srv, srvMip0);
	const bool candidate = !fromPool && poolable && fmt == D3DFMT_DXT1 && !(usage & ~D3DUSAGE_AUTOGENMIPMAP) &&
	                       !pShared && __readfsdword(0x24u) == m_simThreadId;
	const auto reserve = candidate ? m_mapReserve.Take(td, tex, srv, srvMip0) : MapReserveResult::Unavailable;
	const bool prepared = reserve == MapReserveResult::Ready;
	if (candidate && IsDebugSessionActive()) DebugSessionRecordMapTexture(reserve);
	if (!fromPool && !prepared) {
		LARGE_INTEGER tc0{}, tc1{};
		const bool trackSim = (__readfsdword(0x24u) == m_simThreadId);
		if (trackSim) QueryPerformanceCounter(&tc0);
		const bool canRetry = !isRT && !isDS && !fi.isDepth &&
			((td.MiscFlags & D3D11_RESOURCE_MISC_GENERATE_MIPS) != 0u || (td.BindFlags & D3D11_BIND_RENDER_TARGET) != 0u);
		const HRESULT hr = loss.Create(dev, td, tex, canRetry, [&]() {
			if (isGen && levels == 0u) { mips = 1u; td.MipLevels = 1u; wantMip0 = false; }
			td.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS; td.BindFlags = D3D11_BIND_SHADER_RESOURCE; isGen = false; canGenMips = false;
		});
		if (trackSim) {
			QueryPerformanceCounter(&tc1); const uint64_t dq = static_cast<uint64_t>(tc1.QuadPart - tc0.QuadPart);
			Diag().RecordTextureCreation(dq, w, h, static_cast<uint32_t>(fmt), mips);
			if (IsDebugSessionActive()) { static LARGE_INTEGER fq{}; if (!fq.QuadPart) QueryPerformanceFrequency(&fq); DebugSessionRecordTexCreate(w, h, static_cast<uint32_t>(fmt), mips, fq.QuadPart ? static_cast<float>(static_cast<double>(dq) * 1000.0 / static_cast<double>(fq.QuadPart)) : 0.0f); }
		}
		if (FAILED(hr) || !tex) {
			if (ShouldLogAnomaly(Diag().texCreateFail, 16u)) {
				LogWarn("CreateTexture failed (%ux%u mips=%u usage=0x%X fmt=0x%X dxgi=%u hr=0x%08X)",
				        w, h, mips, static_cast<unsigned>(usage), static_cast<unsigned>(fmt),
				        static_cast<unsigned>(td.Format), static_cast<unsigned>(hr));
			}
			return TextureCreateError(hr);
		}
		D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
		sd.Format = fi.srvFmt; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = mips;
		const HRESULT hrSrv = dev->CreateShaderResourceView(tex, &sd, &srv);
		if (loss.Observe(dev, hrSrv)) {
			tex->Release();
			return D3DERR_DEVICELOST;
		}
		if (FAILED(hrSrv) || !srv) {
			if (ShouldLogAnomaly(Diag().texCreateFail, 16u))
				LogWarn("CreateTexture: CreateShaderResourceView failed (%ux%u fmt=0x%X hr=0x%08X)",
				        w, h, static_cast<unsigned>(fmt), static_cast<unsigned>(hrSrv));
			tex->Release();
			return TextureCreateError(hrSrv);
		}
		if (wantMip0) {
			sd.Texture2D.MipLevels = 1u;
			if (loss.Observe(dev, dev->CreateShaderResourceView(tex, &sd, &srvMip0))) {
				if (srv) srv->Release();
				tex->Release();
				return D3DERR_DEVICELOST;
			}
		}
	}
	auto *outTex = new D11Texture9(this, tex, srv, w, h, mips, usage, fmt, pool, fi.needsCpuConv, srvMip0, isGen, canGenMips);
	if (poolable && (td.MiscFlags == pkey.miscFlags && td.BindFlags == pkey.bindFlags)) outTex->MarkPoolable(fi.texFmt, fi.srvFmt, td.BindFlags, td.MiscFlags, fromPool);
	*pp = outTex;
	if (srvMip0) srvMip0->Release();
	if (srv) srv->Release();
	tex->Release();
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::CreateCubeTexture(UINT edge, UINT levels, DWORD usage,
                                                               D3DFORMAT fmt, D3DPOOL pool,
                                                               IDirect3DCubeTexture9 **pp, HANDLE *pShared)
{
	if (!pp) return D3DERR_INVALIDCALL;
	*pp = nullptr;
	if (pShared && !*pShared) return D3DERR_INVALIDCALL;
	ID3D11Device *dev = m_presenter.Device();
	if (!dev || m_presenter.IsDeviceRemoved()) return D3DERR_DEVICELOST;
	auto &loss = m_presenter.TextureLoss();

	if (edge == 0) edge = 1;
	const bool isRT = (usage & D3DUSAGE_RENDERTARGET) != 0;
	const FormatInfo fi = GetFormatInfo(fmt, isRT, edge, edge);
	if (!fi.isKnown && fmt != D3DFMT_UNKNOWN) {
		const bool refuse = !pShared && !(usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) &&
		                    RequiresUnsupportedSampledTextureDecoding(fmt);
		LogUnmappedFormat("CreateCubeTexture", fmt, refuse ? UnmappedFormatAction::RefuseSampledTexture
		                                      : UnmappedFormatAction::UseCompatibilityStorage);
		if (refuse) return D3DERR_INVALIDCALL;
	}
	bool isGen = ((usage & D3DUSAGE_AUTOGENMIPMAP) != 0) && !fi.isBlockCompressed && !fi.isDepth && (fi.rtvFmt != DXGI_FORMAT_UNKNOWN);
	const UINT mips = isGen ? ComputeMipLevels(edge, edge, 0) : ComputeMipLevels(edge, edge, levels);

	D3D11_TEXTURE2D_DESC td{};
	td.Width      = edge;
	td.Height     = edge;
	td.MipLevels  = mips;
	td.ArraySize  = 6;
	td.Format     = fi.texFmt;
	td.SampleDesc = { 1, 0 };
	td.Usage      = D3D11_USAGE_DEFAULT;
	td.BindFlags  = D3D11_BIND_SHADER_RESOURCE | ((isRT || isGen) ? D3D11_BIND_RENDER_TARGET : 0u);
	td.MiscFlags  = D3D11_RESOURCE_MISC_TEXTURECUBE | (isGen ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0u);

	ID3D11Texture2D *tex = nullptr;
	const HRESULT hrTex = dev->CreateTexture2D(&td, nullptr, &tex);
	if (loss.Observe(dev, hrTex)) return D3DERR_DEVICELOST;
	if (FAILED(hrTex) || !tex) return TextureCreateError(hrTex);

	ID3D11ShaderResourceView *srv = nullptr;
	D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
	sd.Format                      = fi.srvFmt;
	sd.ViewDimension               = D3D11_SRV_DIMENSION_TEXTURECUBE;
	sd.TextureCube.MostDetailedMip = 0;
	sd.TextureCube.MipLevels       = mips;
	const HRESULT hrSrv = dev->CreateShaderResourceView(tex, &sd, &srv);
	if (loss.Observe(dev, hrSrv)) { tex->Release(); return D3DERR_DEVICELOST; }
	if (FAILED(hrSrv) || !srv) {
		LogWarn("CreateCubeTexture: CreateShaderResourceView failed hr=0x%08X", static_cast<unsigned>(hrSrv));
		tex->Release();
		return TextureCreateError(hrSrv);
	}

	*pp = new D11CubeTexture9(this, tex, srv, edge, mips, usage, fmt, pool, fi.needsCpuConv, isGen);
	srv->Release();
	tex->Release();
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::CreateVertexBuffer(UINT len, DWORD usage, DWORD fvf,
                                                                D3DPOOL pool, IDirect3DVertexBuffer9 **pp, HANDLE *pShared)
{
	if (!pp) return D3DERR_INVALIDCALL;
	*pp = nullptr;
	if (pShared && !*pShared) return D3DERR_INVALIDCALL;
	ID3D11Device *dev = m_presenter.Device();
	if (!dev) return D3DERR_DEVICELOST;

	if (len == 0) len = 64u;
	const bool isDyn = (usage & D3DUSAGE_DYNAMIC) != 0;
	D3D11_BUFFER_DESC bd{};
	bd.ByteWidth      = (len + 15u) & ~15u;
	bd.Usage          = isDyn ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
	bd.BindFlags      = D3D11_BIND_VERTEX_BUFFER;
	bd.CPUAccessFlags = isDyn ? D3D11_CPU_ACCESS_WRITE : 0u;

	auto &loss = m_presenter.TextureLoss();
	ID3D11Buffer *buf = nullptr;
	if (!m_presenter.IsDeviceRemoved()) {
		const HRESULT hr = dev->CreateBuffer(&bd, nullptr, &buf);
		if (FAILED(hr) || !buf) {
			if (!loss.Observe(dev, hr))
				return D3DERR_OUTOFVIDEOMEMORY;
			buf = nullptr;
		}
	}
	if (!buf) {
		// Real D3D9 permits creating/locking buffers while lost (e.g. RenderWare __rpD3D9SkinGeometryReinstance
		// dereferences the locked VB without null checks). Keep a CPU-backed buffer and materialize it on Reset().
		*pp = new D11VertexBuffer9(this, nullptr, len, usage, fvf, pool);
		return D3D_OK;
	}

	*pp = new D11VertexBuffer9(this, buf, len, usage, fvf, pool);
	buf->Release();
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::CreateIndexBuffer(UINT len, DWORD usage, D3DFORMAT fmt,
                                                               D3DPOOL pool, IDirect3DIndexBuffer9 **pp, HANDLE *pShared)
{
	if (!pp) return D3DERR_INVALIDCALL;
	*pp = nullptr;
	if (pShared && !*pShared) return D3DERR_INVALIDCALL;
	ID3D11Device *dev = m_presenter.Device();
	if (!dev) return D3DERR_DEVICELOST;

	if (len == 0) len = 64u;
	const bool isDyn = (usage & D3DUSAGE_DYNAMIC) != 0;
	D3D11_BUFFER_DESC bd{};
	bd.ByteWidth      = (len + 15u) & ~15u;
	bd.Usage          = isDyn ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
	bd.BindFlags      = D3D11_BIND_INDEX_BUFFER;
	bd.CPUAccessFlags = isDyn ? D3D11_CPU_ACCESS_WRITE : 0u;

	auto &loss = m_presenter.TextureLoss();
	ID3D11Buffer *buf = nullptr;
	if (!m_presenter.IsDeviceRemoved()) {
		const HRESULT hr = dev->CreateBuffer(&bd, nullptr, &buf);
		if (FAILED(hr) || !buf) {
			if (!loss.Observe(dev, hr))
				return D3DERR_OUTOFVIDEOMEMORY;
			buf = nullptr;
		}
	}
	if (!buf) {
		*pp = new D11IndexBuffer9(this, nullptr, len, usage, fmt, pool);
		return D3D_OK;
	}

	*pp = new D11IndexBuffer9(this, buf, len, usage, fmt, pool);
	buf->Release();
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::CreateRenderTarget(UINT w, UINT h, D3DFORMAT fmt,
                                                                D3DMULTISAMPLE_TYPE msType, DWORD msQual, BOOL,
                                                                IDirect3DSurface9 **pp, HANDLE *pShared)
{
	if (!pp) return D3DERR_INVALIDCALL;
	*pp = nullptr;
	if (pShared && !*pShared) return D3DERR_INVALIDCALL;
	ID3D11Device *dev = m_presenter.Device();
	if (!dev || m_presenter.IsDeviceRemoved()) return D3DERR_DEVICELOST;
	auto &loss = m_presenter.TextureLoss();

	const FormatInfo fi = GetFormatInfo(fmt, true, w, h);
	if (!fi.isKnown && fmt != D3DFMT_UNKNOWN)
		LogUnmappedFormat("CreateRenderTarget", fmt, UnmappedFormatAction::UseCompatibilityStorage);
	const UINT msaaCount = ResolveMsaaSampleCount(msType, msQual, fi.texFmt);
	const bool isMsaa = (msaaCount > 1u);
	D3D11_TEXTURE2D_DESC td{ (std::max)(1u, w), (std::max)(1u, h), 1u, 1u, fi.texFmt, { msaaCount, 0u },
	                         D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0u, 0u };
	ID3D11Texture2D *tex = nullptr;
	const HRESULT hrTex = dev->CreateTexture2D(&td, nullptr, &tex);
	if (loss.Observe(dev, hrTex)) return D3DERR_DEVICELOST;
	if (FAILED(hrTex) || !tex) return TextureCreateError(hrTex);
	ID3D11RenderTargetView *rtv = nullptr; ID3D11ShaderResourceView *srv = nullptr;
	D3D11_RENDER_TARGET_VIEW_DESC rtvd{}; rtvd.Format = fi.rtvFmt != DXGI_FORMAT_UNKNOWN ? fi.rtvFmt : fi.texFmt;
	rtvd.ViewDimension = isMsaa ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
	D3D11_SHADER_RESOURCE_VIEW_DESC srvd{}; srvd.Format = fi.srvFmt;
	srvd.ViewDimension = isMsaa ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
	if (!isMsaa) srvd.Texture2D.MipLevels = 1;
	const HRESULT hrRtv = dev->CreateRenderTargetView(tex, &rtvd, &rtv);
	if (loss.Observe(dev, hrRtv)) { tex->Release(); return D3DERR_DEVICELOST; }
	if (FAILED(hrRtv) || !rtv) {
		LogWarn("CreateRenderTarget: CreateRenderTargetView failed hr=0x%08X", static_cast<unsigned>(hrRtv));
		tex->Release(); return TextureCreateError(hrRtv);
	}
	const HRESULT hrSrv = dev->CreateShaderResourceView(tex, &srvd, &srv);
	if (loss.Observe(dev, hrSrv)) { rtv->Release(); tex->Release(); return D3DERR_DEVICELOST; }
	if (FAILED(hrSrv) || !srv) {
		LogWarn("CreateRenderTarget: CreateShaderResourceView failed hr=0x%08X", static_cast<unsigned>(hrSrv));
		rtv->Release(); tex->Release(); return TextureCreateError(hrSrv);
	}
	D3DSURFACE_DESC sd{ fmt, D3DRTYPE_SURFACE, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT, isMsaa ? msType : D3DMULTISAMPLE_NONE, isMsaa ? msQual : 0u, td.Width, td.Height };
	*pp = new D11Surface9(this, nullptr, tex, rtv, nullptr, srv, 0, sd, fi.needsCpuConv);
	rtv->Release(); srv->Release(); tex->Release();
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::CreateDepthStencilSurface(UINT w, UINT h, D3DFORMAT fmt,
                                                                       D3DMULTISAMPLE_TYPE msType, DWORD msQual, BOOL,
                                                                       IDirect3DSurface9 **pp, HANDLE *pShared)
{
	if (!pp) return D3DERR_INVALIDCALL;
	*pp = nullptr;
	if (pShared && !*pShared) return D3DERR_INVALIDCALL;
	ID3D11Device *dev = m_presenter.Device();
	if (!dev || m_presenter.IsDeviceRemoved()) return D3DERR_DEVICELOST;
	auto &loss = m_presenter.TextureLoss();

	const FormatInfo fi = GetFormatInfo(fmt, false, w, h);
	if (!fi.isKnown && fmt != D3DFMT_UNKNOWN)
		LogUnmappedFormat("CreateDepthStencilSurface", fmt, UnmappedFormatAction::UseCompatibilityStorage);
	const DXGI_FORMAT dFmt = fi.isDepth ? fi.texFmt : DXGI_FORMAT_R32G8X24_TYPELESS;
	const UINT msaaCount = ResolveMsaaSampleCount(msType, msQual, dFmt);
	const bool isMsaa = (msaaCount > 1u);
	D3D11_TEXTURE2D_DESC td{ (std::max)(1u, w), (std::max)(1u, h), 1u, 1u, dFmt, { msaaCount, 0u },
	                         D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0u, 0u };
	ID3D11Texture2D *tex = nullptr;
	const HRESULT hrTex = dev->CreateTexture2D(&td, nullptr, &tex);
	if (loss.Observe(dev, hrTex)) return D3DERR_DEVICELOST;
	if (FAILED(hrTex) || !tex) return TextureCreateError(hrTex);
	D3D11_DEPTH_STENCIL_VIEW_DESC dsvd{};
	dsvd.Format        = fi.isDepth ? fi.dsvFmt : DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
	dsvd.ViewDimension = isMsaa ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
	ID3D11DepthStencilView *dsv = nullptr;
	const HRESULT hrDsv = dev->CreateDepthStencilView(tex, &dsvd, &dsv);
	if (loss.Observe(dev, hrDsv)) { tex->Release(); return D3DERR_DEVICELOST; }
	if (FAILED(hrDsv) || !dsv) {
		LogWarn("CreateDepthStencilSurface: CreateDepthStencilView failed hr=0x%08X", static_cast<unsigned>(hrDsv));
		tex->Release(); return TextureCreateError(hrDsv);
	}
	D3DSURFACE_DESC sd{ fmt, D3DRTYPE_SURFACE, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT, isMsaa ? msType : D3DMULTISAMPLE_NONE, isMsaa ? msQual : 0u, td.Width, td.Height };
	*pp = new D11Surface9(this, nullptr, tex, nullptr, dsv, nullptr, 0, sd, false);
	dsv->Release(); tex->Release();
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::CreateOffscreenPlainSurface(UINT w, UINT h, D3DFORMAT fmt,
                                                                         D3DPOOL pool, IDirect3DSurface9 **pp, HANDLE *pShared)
{
	if (!pp) return D3DERR_INVALIDCALL;
	*pp = nullptr;
	if (pShared && !*pShared) return D3DERR_INVALIDCALL;
	D3DSURFACE_DESC sd{ fmt, D3DRTYPE_SURFACE, 0, pool, D3DMULTISAMPLE_NONE, 0, (std::max)(1u, w), (std::max)(1u, h) };
	const FormatInfo fi = GetFormatInfo(fmt, false, sd.Width, sd.Height);
	if (!fi.isKnown && fmt != D3DFMT_UNKNOWN)
		LogUnmappedFormat("CreateOffscreenPlainSurface", fmt, UnmappedFormatAction::UseCompatibilityStorage);
	*pp = new D11Surface9(this, nullptr, nullptr, nullptr, nullptr, nullptr, 0, sd, fi.needsCpuConv);
	return D3D_OK;
}

HRESULT ProxyD3D11Device9::StretchPlainSurface(D11Surface9 *src, const RECT *srcR, D11Surface9 *dst, const RECT *dstR,
                                               D3DTEXTUREFILTERTYPE filter)
{
	const D3DSURFACE_DESC &s = src->Desc(), &d = dst->Desc();
	if (s.Pool != D3DPOOL_DEFAULT || d.Pool != D3DPOOL_DEFAULT || src == dst) return D3DERR_INVALIDCALL;
	const RECT sr = srcR ? *srcR : RECT{ 0, 0, static_cast<LONG>(s.Width), static_cast<LONG>(s.Height) };
	const RECT dr = dstR ? *dstR : RECT{ 0, 0, static_cast<LONG>(d.Width), static_cast<LONG>(d.Height) };
	const auto valid = [](const RECT &r, const D3DSURFACE_DESC &desc) {
		return r.left >= 0 && r.top >= 0 && r.right > r.left && r.bottom > r.top &&
		       static_cast<UINT>(r.right) <= desc.Width && static_cast<UINT>(r.bottom) <= desc.Height;
	};
	if (!valid(sr, s) || !valid(dr, d)) return D3DERR_INVALIDCALL;
	if (!dst->D3DTex()) {
		// Scaling and format conversion need a GPU target.
		if (sr.right - sr.left != dr.right - dr.left || sr.bottom - sr.top != dr.bottom - dr.top) return D3DERR_INVALIDCALL;
		const POINT at{ dr.left, dr.top };
		return UpdateSurface(src, &sr, dst, &at);
	}
	IDirect3DTexture9 *tex = nullptr;
	HRESULT hr = CreateTexture(s.Width, s.Height, 1u, 0u, s.Format, D3DPOOL_DEFAULT, &tex, nullptr);
	if (FAILED(hr)) return hr;
	IDirect3DSurface9 *top = nullptr;
	hr = tex->GetSurfaceLevel(0u, &top);
	if (SUCCEEDED(hr)) hr = UpdateSurface(src, nullptr, top, nullptr);
	if (SUCCEEDED(hr)) hr = StretchRect(top, srcR, dst, dstR, filter);
	if (top) top->Release();
	tex->Release();
	return hr;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::UpdateSurface(IDirect3DSurface9 *src, CONST RECT *srcR,
                                                           IDirect3DSurface9 *dst, CONST POINT *dstP)
{
	auto *s = static_cast<D11Surface9 *>(src);
	auto *d = static_cast<D11Surface9 *>(dst);
	if (!s || !d || s == d || s->Desc().Format != d->Desc().Format) return D3DERR_INVALIDCALL;
	const RECT sr = srcR ? *srcR : RECT{ 0, 0, static_cast<LONG>(s->Desc().Width), static_cast<LONG>(s->Desc().Height) };
	const POINT at = dstP ? *dstP : POINT{};
	if (sr.left < 0 || sr.top < 0 || sr.right <= sr.left || sr.bottom <= sr.top || at.x < 0 || at.y < 0 ||
	    static_cast<UINT>(sr.right) > s->Desc().Width || static_cast<UINT>(sr.bottom) > s->Desc().Height)
		return D3DERR_INVALIDCALL;
	const UINT w = sr.right - sr.left, h = sr.bottom - sr.top;
	if (w > d->Desc().Width || h > d->Desc().Height || static_cast<UINT>(at.x) > d->Desc().Width - w ||
	    static_cast<UINT>(at.y) > d->Desc().Height - h) return D3DERR_INVALIDCALL;
	const RECT dr{ at.x, at.y, at.x + static_cast<LONG>(w), at.y + static_cast<LONG>(h) };
	if (IsBlockCompressedD3D9Format(s->Desc().Format) &&
	    (((sr.left | sr.top | dr.left | dr.top) & 3) ||
	     ((w & 3u) && (static_cast<UINT>(sr.right) != s->Desc().Width || static_cast<UINT>(dr.right) != d->Desc().Width)) ||
	     ((h & 3u) && (static_cast<UINT>(sr.bottom) != s->Desc().Height || static_cast<UINT>(dr.bottom) != d->Desc().Height))))
		return D3DERR_INVALIDCALL;
	if (s->D3DTex() && d->D3DTex()) {
		D3D11_TEXTURE2D_DESC sTd{}, dTd{};
		s->D3DTex()->GetDesc(&sTd); d->D3DTex()->GetDesc(&dTd);
		if (sTd.Format == dTd.Format) return StretchRect(src, srcR, dst, &dr, D3DTEXF_NONE);
		if (TryGpuLoadSurfaceFromSurface(dst, &dr, src, srcR, D3DTEXF_NONE, 0)) return D3D_OK;
	}
	D3DLOCKED_RECT slr{}, dlr{};
	HRESULT hr = s->LockRect(&slr, srcR, D3DLOCK_READONLY);
	if (FAILED(hr)) return hr;
	hr = d->LockRect(&dlr, &dr, 0);
	if (SUCCEEDED(hr)) {
		const UINT rows = IsBlockCompressedD3D9Format(s->Desc().Format) ? (h + 3u) / 4u : h;
		// Pitch includes DWORD padding. A subrect must never overwrite the adjacent pixels.
		const UINT rowBytes = IsBlockCompressedD3D9Format(s->Desc().Format)
			? CalcMipRowPitch(s->Desc().Format, w) : w * GetFormatInfo(s->Desc().Format, false).bytesPerPixel;
		if (!slr.pBits || !dlr.pBits || !rowBytes || slr.Pitch < static_cast<INT>(rowBytes) || dlr.Pitch < static_cast<INT>(rowBytes)) {
			hr = D3DERR_INVALIDCALL;
		} else {
			for (UINT y = 0; y < rows; ++y) {
				memcpy(static_cast<uint8_t *>(dlr.pBits) + static_cast<size_t>(y) * dlr.Pitch,
				       static_cast<const uint8_t *>(slr.pBits) + static_cast<size_t>(y) * slr.Pitch, rowBytes);
			}
		}
		const HRESULT unlock = d->UnlockRect();
		if (SUCCEEDED(hr)) hr = unlock;
	}
	const HRESULT unlock = s->UnlockRect();
	return FAILED(hr) ? hr : unlock;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::UpdateTexture(IDirect3DBaseTexture9 *src, IDirect3DBaseTexture9 *dst)
{
	if (!src || !dst) return D3DERR_INVALIDCALL;
	const D3DRESOURCETYPE stType = src->GetType();
	if (stType != dst->GetType()) return D3DERR_INVALIDCALL;
	if (stType == D3DRTYPE_CUBETEXTURE) {
		auto *sc = static_cast<D11CubeTexture9 *>(src);
		auto *dc = static_cast<D11CubeTexture9 *>(dst);
		if (sc == dc || sc->Format() != dc->Format() || sc->Pool() != D3DPOOL_SYSTEMMEM ||
		    dc->Pool() != D3DPOOL_DEFAULT || (sc->HasAutoGenMips() && !dc->HasAutoGenMips()))
			return D3DERR_INVALIDCALL;
		const UINT srcLevels = sc->Levels();
		const UINT count = dc->HasAutoGenMips() ? 1u : dc->Levels();
		if (!count || count > srcLevels) return D3DERR_INVALIDCALL;
		UINT first = srcLevels - count;
		if (dc->HasAutoGenMips()) {
			for (first = 0; first < srcLevels; ++first) {
				const auto *sf = sc->Surface(0u, first);
				if (sf && sf->Desc().Width == dc->Edge() && sf->Desc().Height == dc->Edge()) break;
			}
			if (first == srcLevels) return D3DERR_INVALIDCALL;
		}
		for (UINT face = 0; face < 6u; ++face) {
			for (UINT level = 0; level < count; ++level) {
				const auto *s = sc->Surface(face, first + level);
				const auto *d = dc->Surface(face, level);
				if (!s || !d || !s->D3DTex() || !d->D3DTex() ||
				    s->Desc().Width != d->Desc().Width || s->Desc().Height != d->Desc().Height)
					return D3DERR_INVALIDCALL;
			}
		}
		for (UINT face = 0; face < 6u; ++face) {
			for (UINT level = 0; level < count; ++level) {
				const HRESULT hr = StretchRect(sc->Surface(face, first + level), nullptr, dc->Surface(face, level), nullptr, D3DTEXF_NONE);
				if (FAILED(hr)) return hr;
			}
		}
		if (dc->HasAutoGenMips()) dc->GenerateMipSubLevels();
		return D3D_OK;
	}
	if (stType != D3DRTYPE_TEXTURE) return D3DERR_INVALIDCALL;
	auto *st = static_cast<D11Texture9 *>(src);
	auto *dt = static_cast<D11Texture9 *>(dst);
	if (st == dt || st->Format() != dt->Format() || st->Pool() != D3DPOOL_SYSTEMMEM ||
	    dt->Pool() != D3DPOOL_DEFAULT || (st->HasAutoGenMips() && !dt->HasAutoGenMips()))
		return D3DERR_INVALIDCALL;
	const UINT srcLevels = st->Levels();
	const UINT count = dt->HasAutoGenMips() ? 1u : dt->Levels();
	if (!count || count > srcLevels) return D3DERR_INVALIDCALL;

	// Ordinary chains align at the smallest mip. Autogen copies only the source level matching destination level zero.
	UINT first = srcLevels - count;
	if (dt->HasAutoGenMips()) {
		for (first = 0; first < srcLevels; ++first) {
			const auto *surface = st->Surface(first);
			if (surface && surface->Desc().Width == dt->Width() && surface->Desc().Height == dt->Height()) break;
		}
		if (first == srcLevels) return D3DERR_INVALIDCALL;
	}
	for (UINT level = 0; level < count; ++level) {
		const auto *s = st->Surface(first + level);
		const auto *d = dt->Surface(level);
		if (!s || !d || !s->D3DTex() || !d->D3DTex() ||
		    s->Desc().Width != d->Desc().Width || s->Desc().Height != d->Desc().Height)
			return D3DERR_INVALIDCALL;
	}
	for (UINT level = 0; level < count; ++level) {
		const HRESULT hr = StretchRect(st->Surface(first + level), nullptr, dt->Surface(level), nullptr, D3DTEXF_NONE);
		if (FAILED(hr)) return hr;
	}
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::GetRenderTargetData(IDirect3DSurface9 *rt, IDirect3DSurface9 *dst)
{
	auto *s = static_cast<D11Surface9 *>(rt);
	auto *d = static_cast<D11Surface9 *>(dst);
	uintptr_t origin = 0;
	if (s && d && !d->D3DTex() && d->Desc().Pool == D3DPOOL_SYSTEMMEM &&
	    d->Desc().Width == 512 && d->Desc().Height == 512 && d->Desc().Format == D3DFMT_A8R8G8B8) {
		origin = RasterReadOrigin(reinterpret_cast<uintptr_t>(_ReturnAddress()),
		                          reinterpret_cast<uintptr_t>(_AddressOfReturnAddress()),
		                          reinterpret_cast<uintptr_t>(rt), reinterpret_cast<uintptr_t>(dst));
	}
	return CopyRenderTargetData(s, d, origin);
}

HRESULT ProxyD3D11Device9::CopyRenderTargetData(D11Surface9 *s, D11Surface9 *d, uintptr_t cpuCaller)
{
	if (!s || !d || s == d || !s->D3DTex()) return D3DERR_INVALIDCALL;
	// The rows are copied as they are. D3D9 refuses even A8R8G8B8 with X8R8G8B8, whose alpha is undefined.
	if (s->Desc().Format != d->Desc().Format) return D3DERR_INVALIDCALL;

	// Lazy GPU-backed GetRenderTargetData for offscreen RTs (e.g. SA-MP/Arizona 512x512 SetObjectMaterialText,
	// plates, previews): copy RT -> shadow GPU texture on GPU with ZERO synchronous Readback/Drain stalls!
	// If the caller later invokes UpdateSurface/D3DXLoadSurfaceFromSurface it stays 100% GPU-resident;
	// if it actually calls dst->LockRect()/GetDC() on CPU, LockRect performs the lazy readback on demand.
	const bool dstLazyOk = !NeedsReadbackConversion(d->Desc().Format, d->NeedsCpuConv());
	if (s != m_mainColor && !s->NeedsCpuConv() && dstLazyOk &&
	    s->Desc().Format == d->Desc().Format && s->Desc().Width == d->Desc().Width && s->Desc().Height == d->Desc().Height) {
		D3D11_TEXTURE2D_DESC sd{}, dd{};
		s->D3DTex()->GetDesc(&sd);
		if (sd.SampleDesc.Count == 1u) {
			// An immediate CPU lock cannot reuse a lazy GPU shadow. Read the original target once.
			if (cpuCaller && !d->D3DTex() && !d->OwnerTex() && !d->CpuBuf().data() &&
			    d->Desc().Pool == D3DPOOL_SYSTEMMEM && d->Desc().Format == D3DFMT_A8R8G8B8 &&
			    d->Desc().Width == 512 && d->Desc().Height == 512 &&
			    (!m_savedMainCmd || s->m_offCmdWriteFrame == CurrentFrameId())) {
				const TextureReadScope read{StartDebugTimer(), cpuCaller, CurrentFrameId(), 512, 512,
				                            D3DPOOL_SYSTEMMEM, s->IsGpuWritten(), false};
				if (!ReadbackSurfaceToCpu(s, "GetRTData(Lock)", false, d)) return E_FAIL;
				d->ClearGpuWritten();
				return D3D_OK;
			}
			if (d->D3DTex()) d->D3DTex()->GetDesc(&dd);
			if (!d->D3DTex() || dd.Format != sd.Format || dd.Width != sd.Width || dd.Height != sd.Height) {
				ID3D11Texture2D *shadowTex = nullptr; ID3D11ShaderResourceView *shadowSrv = nullptr;
				if (AcquireShadowTex(sd.Width, sd.Height, sd.Format, shadowTex, shadowSrv)) {
					d->AttachGpuShadowTex(shadowTex, shadowSrv, true, sd.Format);
					if (shadowSrv) shadowSrv->Release();
					shadowTex->Release();
					dd.Format = sd.Format;
				}
			}
			if (d->D3DTex() && dd.Format == sd.Format) return StretchRect(s, nullptr, d, nullptr, D3DTEXF_NONE);
		}
	}

	ApiLockGuard lock(&m_apiLock);
	if (!ReadbackSurfaceToCpu(s, "GetRTData")) return E_FAIL;
	if (!d->EnsureCpuBuf() || !d->CpuBuf().ensureWritable()) return D3DERR_OUTOFVIDEOMEMORY;
	const uint32_t h = (std::min)(s->Desc().Height, d->Desc().Height);
	const uint32_t row = (std::min)(static_cast<uint32_t>(s->CpuPitch()), static_cast<uint32_t>(d->CpuPitch()));
	for (uint32_t y = 0; y < h; ++y) {
		memcpy(d->CpuBuf().data() + static_cast<size_t>(y) * d->CpuPitch(),
		       s->CpuBuf().data() + static_cast<size_t>(y) * s->CpuPitch(), row);
	}
	d->ClearGpuWritten();
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::CreateVertexDeclaration(CONST D3DVERTEXELEMENT9 *elems,
                                                                     IDirect3DVertexDeclaration9 **pp)
{
	if (!pp || !elems) return D3DERR_INVALIDCALL;
	*pp = new D11VertexDecl9(this, elems);
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::CreateVertexShader(CONST DWORD *func, IDirect3DVertexShader9 **pp)
{
	if (!pp || !func) return D3DERR_INVALIDCALL;
	static std::atomic<unsigned> s_traces{0};
	const unsigned trace = ReserveStartupShaderTrace(s_traces);
	if (trace) LogInfo("DIAG: VS%u reading D3D9 bytecode", trace);
	const size_t n = CountShaderDwords(func);
	TranspiledShader ts{};
	if (trace) LogInfo("DIAG: VS%u transpile begin dwords=%zu", trace, n);
	if (__readfsdword(0x24u) == m_simThreadId && m_skinPrewarmJob) {
		auto *job = std::exchange(m_skinPrewarmJob, nullptr);
		++m_vsReceived;
		job->Submit(func, n);
		*pp = new D11VertexShader9(this, func, n, std::move(ts), job);
		return D3D_OK;
	}
	// Don't start compiler workers in launcher bootstrap or on the hot cache-hit path.
	if (m_presenter.MeasuredRenderFps() > 0.0f && !m_presenter.IsDeviceRemoved() &&
	    IsColdIndexedVertexShader(func, n)) {
		if (auto *job = VertexCompileJob::Start(m_presenter.Device(), func, n)) {
			*pp = new D11VertexShader9(this, func, n, std::move(ts), job);
			return D3D_OK;
		}
	}
	const bool transpiled = TranspileD3D9Shader(m_presenter.Device(), func, n, ts);
	if (!transpiled && ShouldLogAnomaly(Diag().shaderFail, 16u))
		LogWarn("CreateVertexShader: D3D9 shader transpile failed (dwords=%zu, hash=0x%016llX) -> FFP fallback", n, static_cast<unsigned long long>(ts.hash));
	if (trace) LogInfo("DIAG: VS%u transpile returned ok=%d", trace, transpiled);
	*pp = new D11VertexShader9(this, func, n, std::move(ts));
	if (trace) LogInfo("DIAG: VS%u CreateVertexShader returned", trace);
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::CreatePixelShader(CONST DWORD *func, IDirect3DPixelShader9 **pp)
{
	if (!pp || !func) return D3DERR_INVALIDCALL;
	static std::atomic<unsigned> s_traces{0};
	const unsigned trace = ReserveStartupShaderTrace(s_traces);
	if (trace) LogInfo("DIAG: PS%u reading D3D9 bytecode", trace);
	const size_t n = CountShaderDwords(func);
	TranspiledShader ts{};
	if (trace) LogInfo("DIAG: PS%u transpile begin dwords=%zu", trace, n);
	// Keep workers out of shader creation during device bootstrap under a launcher.
	const bool canOverlap = m_presenter.MeasuredRenderFps() > 0.0f && !m_presenter.IsDeviceRemoved();
	const bool transpiled = TranspileD3D9Shader(m_presenter.Device(), func, n, ts, canOverlap);
	if (!transpiled && ShouldLogAnomaly(Diag().shaderFail, 16u))
		LogWarn("CreatePixelShader: D3D9 shader transpile failed (dwords=%zu, hash=0x%016llX) -> FFP fallback", n, static_cast<unsigned long long>(ts.hash));
	if (trace) LogInfo("DIAG: PS%u transpile returned ok=%d", trace, transpiled);
	*pp = new D11PixelShader9(this, func, n, std::move(ts));
	if (trace) LogInfo("DIAG: PS%u CreatePixelShader returned", trace);
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE ProxyD3D11Device9::CreateQuery(D3DQUERYTYPE type, IDirect3DQuery9 **pp)
{
	if (type != D3DQUERYTYPE_EVENT) return D3DERR_NOTAVAILABLE;
	if (!pp) return D3D_OK; // D3D9 queries support capability probes with pp == NULL.
	*pp = new D11Query9(this, type);
	return D3D_OK;
}

bool ProxyD3D11Device9::RecordUploadBuffer(D11VertexBuffer9 *owner, ID3D11Buffer *buf, uint32_t off,
                                           const void *data, uint32_t size)
{
	return RecordOrQueueBuffer(AsyncUploadKind::Vb, owner, buf, off, data, size);
}

bool ProxyD3D11Device9::RecordUploadBuffer(D11IndexBuffer9 *owner, ID3D11Buffer *buf, uint32_t off,
                                           const void *data, uint32_t size)
{
	return RecordOrQueueBuffer(AsyncUploadKind::Ib, owner, buf, off, data, size);
}

template<class Buffer>
bool ProxyD3D11Device9::RecordOrQueueBuffer(AsyncUploadKind kind, Buffer *owner, ID3D11Buffer *buf, uint32_t off,
                                            const void *data, uint32_t size)
{
	if (!owner || !buf || !data || size == 0) return false;
	// Writes queued earlier go first, so a newer one cannot overtake them.
	if (__readfsdword(0x24u) == m_simThreadId && DrainAsyncUploads() && SubmitBufferUpload(owner, buf, off, data, size))
		return true;
	AsyncUploadOp op{};
	op.kind = kind; op.owner = owner; op.buf = buf; op.a = off;
	if (!op.bytes.allocate(size, false)) { LogWarn("Async buffer allocation failed (%u bytes)", size); return false; }
	memcpy(op.bytes.data(), data, size);
	return m_asyncUploads.PushRetainingOwner(std::move(op), *owner, size);
}

template<class Buffer>
bool ProxyD3D11Device9::SubmitBufferUpload(Buffer *owner, ID3D11Buffer *buf, uint32_t off, const void *data, uint32_t size)
{
	ApiLockGuard lock(&m_apiLock);
	FlushArenaIfNearFull(size);
	auto &cmd = Cmd();
	const uint32_t aOff = cmd.AllocArena(data, size);
	if (aOff == FrameCmdBuffer::kInvalidArenaOff) return false;
	const size_t before = cmd.CmdBytes();
	cmd.Retain(owner);
	cmd.Emit(CmdOp::UploadBuffer, CmdUploadBuffer{ buf, off, aOff, size, 0u, 0u });
	if (cmd.CmdBytes() == before) return false;
	if (!m_savedMainCmd) owner->m_mainCmdWriteFrame = m_frameId.load(std::memory_order_relaxed);
	return true;
}

bool ProxyD3D11Device9::RecordUploadTex2D(D11Surface9 *owner, ID3D11Texture2D *tex, uint32_t subres,
                                          uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                          const void *data, uint32_t rowPitch, bool isBC)
{
	if (owner) owner->DropBackup();
	const uint8_t texFl = (isBC ? 1u : 0u) |
	                      ((owner && x == 0u && y == 0u && w == owner->Desc().Width && h == owner->Desc().Height) ? 2u : 0u) |
	                      ((!isBC && owner && owner->Desc().Format == D3DFMT_A8R8G8B8) ? 4u : 0u);
	const uint32_t bytes = rowPitch * (isBC ? ((h + 3u) / 4u) : h);
	if (__readfsdword(0x24u) != m_simThreadId) {
		if (!owner || !tex || !data || bytes == 0) return false;
		AsyncUploadOp op{};
		op.kind = AsyncUploadKind::Tex2D; op.owner = owner; op.tex = tex;
		op.a = subres; op.b = x; op.c = y; op.d = (w & 0xFFFFu) | (h << 16u); op.e = rowPitch;
		op.f0 = texFl;
		if (!op.bytes.allocate(bytes, false)) { LogWarn("Async texture allocation failed (%u bytes)", bytes); return false; }
		memcpy(op.bytes.data(), data, bytes);
		return m_asyncUploads.PushRetainingOwner(std::move(op), *owner, bytes);
	}
	if (!DrainAsyncUploads()) return false;
	return SubmitTextureUpload(owner, tex, subres, x, y, w, h, data, rowPitch, bytes, texFl, nullptr);
}

bool ProxyD3D11Device9::SubmitTextureUpload(D11Surface9 *owner, ID3D11Texture2D *tex, uint32_t subres,
                                            uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *data,
                                            uint32_t rowPitch, uint32_t bytes, uint8_t texFl, RawByteBuf *queued)
{
	const bool isBC = (texFl & 1u) != 0;
	if (owner && owner->OwnerTex() && m_curCmd && owner->OwnerTex()->m_lastRetainFrame == m_curCmd->FrameSeq() &&
	    !TryRenameTexForMidFrameOverwrite(owner, tex, subres, x, y, w, h)) {
		FlushRetainedIfPending();
		m_replayBlocks.current |= ReplayBlockTrace::Texture;
	}
	ApiLockGuard lock(&m_apiLock);
	const bool firstStatic = owner && !owner->WasUploadedOnce() && !owner->IsGpuWritten() &&
	                         !owner->IsMainBackBuffer() && ((owner->Desc().Usage & (D3DUSAGE_DYNAMIC | D3DUSAGE_RENDERTARGET)) == 0);
	if (firstStatic && m_presenter.EnqueueStaticTexUpload(owner, tex, subres, x, y, w, h, data, rowPitch, bytes, isBC)) {
		if (!m_savedMainCmd && owner) {
			const uint64_t fid = m_frameId.load(std::memory_order_relaxed);
			owner->m_mainCmdWriteFrame = fid;
			owner->m_cmdWriteSeq = 0u;
			if (owner->OwnerTex()) owner->OwnerTex()->m_mainCmdWriteFrame = fid;
		}
		mc::DebugSessionRecordTexUploadPath(0u);
		return true;
	}
	auto markUploadWrite = [&](const FrameCmdBuffer &cmd) {
		if (!m_savedMainCmd && owner) {
			const uint64_t fid = m_frameId.load(std::memory_order_relaxed);
			owner->m_mainCmdWriteFrame = fid;
			owner->m_cmdWriteSeq = cmd.FrameSeq();
			if (owner->OwnerTex()) owner->OwnerTex()->m_mainCmdWriteFrame = fid;
		}
	};
	const auto *srcU8 = static_cast<const uint8_t *>(data);
	// Retain the queue's private copy until execution. Only consult mutable surface storage on direct uploads.
	RawByteBuf *backing = queued;
	if (!backing && owner && bytes >= 65536u && !owner->IsMainBackBuffer() && !owner->IsGpuWritten() && !owner->HasInflightUploads()) {
		auto &cpu = owner->CpuBuf();
		const uintptr_t off = reinterpret_cast<uintptr_t>(data) - reinterpret_cast<uintptr_t>(cpu.data());
		if (off <= cpu.size() && bytes <= cpu.size() - off) backing = &cpu;
	}
	if (backing && bytes >= 65536u) {
		if (auto *blk = backing->retainShare()) {
			auto &cmd = Cmd(); cmd.Retain(owner); markUploadWrite(cmd);
			const uint32_t rIdx = cmd.RetainCustom(blk, [](void *p) { static_cast<RawByteBuf::SharedBlock *>(p)->Release(); });
			const size_t before = cmd.CmdBytes();
			cmd.Emit(CmdOp::UploadTex2D, CmdUploadTex2D{ tex, subres, x, y, w, h, FrameCmdBuffer::kInvalidArenaOff, rowPitch, texFl, const_cast<uint8_t *>(srcU8), rIdx });
			mc::DebugSessionRecordTexUploadPath(1u); return cmd.CmdBytes() != before;
		}
	}
	if (bytes >= 256u * 1024u && bytes <= 40u * 1024u * 1024u) {
		if (uint8_t *extPtr = RawByteBufAlloc(bytes)) {
			memcpy(extPtr, data, bytes);
			auto &cmd = Cmd(); markUploadWrite(cmd);
			if (!EmitPooledTex2D(cmd, owner, tex, subres, x, y, w, h, rowPitch, texFl, extPtr, bytes)) return false;
			mc::DebugSessionRecordTexUploadPath(1u);
			return true;
		}
	}
	FlushArenaIfNearFull(bytes); auto &cmd = Cmd(); markUploadWrite(cmd);
	const uint32_t aOff = cmd.AllocArena(data, bytes);
	if (aOff == FrameCmdBuffer::kInvalidArenaOff) return false;
	const size_t before = cmd.CmdBytes();
	cmd.Retain(owner); cmd.Emit(CmdOp::UploadTex2D, CmdUploadTex2D{ tex, subres, x, y, w, h, aOff, rowPitch, texFl, nullptr, UINT32_MAX });
	mc::DebugSessionRecordTexUploadPath(2u);
	return cmd.CmdBytes() != before;
}

bool ProxyD3D11Device9::RecordUploadTex2DConverted(D11Surface9 *owner, ID3D11Texture2D *tex, uint32_t subres,
                                                   D3DFORMAT srcFmt, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                                   const uint8_t *src, int srcPitch)
{
	// V8U8 converts to a signed format and L16 to 16 bits per channel, which cannot be copied from the BGRA8 staging ring.
	const uint32_t rowPitch = w * UploadTexelBytes(srcFmt), bytes = rowPitch * h; const uint8_t texFl = static_cast<uint8_t>(((srcFmt != D3DFMT_X8B8G8R8 && srcFmt != D3DFMT_A8B8G8R8 && srcFmt != D3DFMT_V8U8 && srcFmt != D3DFMT_L16) ? 4u : 0u) | ((owner && x == 0u && y == 0u && w == owner->Desc().Width && h == owner->Desc().Height) ? 2u : 0u));
	if (__readfsdword(0x24u) != m_simThreadId) {
		if (!owner || !tex || !src || bytes == 0) return false;
		owner->DropBackup();
		AsyncUploadOp op{};
		op.kind = AsyncUploadKind::Tex2D; op.owner = owner; op.tex = tex;
		op.a = subres; op.b = x; op.c = y; op.d = (w & 0xFFFFu) | (h << 16u); op.e = rowPitch; op.f0 = texFl;
		if (!op.bytes.allocate(bytes, false)) { LogWarn("Async conversion allocation failed (%u bytes)", bytes); return false; }
		ConvertForUpload(srcFmt, src, srcPitch, op.bytes.data(), static_cast<int>(rowPitch), w, h);
		return m_asyncUploads.PushRetainingOwner(std::move(op), *owner, bytes);
	}
	if (!DrainAsyncUploads()) return false;
	if (owner) owner->DropBackup();
	if (owner && owner->OwnerTex() && m_curCmd && owner->OwnerTex()->m_lastRetainFrame == m_curCmd->FrameSeq() &&
	    !TryRenameTexForMidFrameOverwrite(owner, tex, subres, x, y, w, h)) {
		FlushRetainedIfPending();
		m_replayBlocks.current |= ReplayBlockTrace::Texture;
	}
	ApiLockGuard lock(&m_apiLock);
	const bool firstStatic = owner && !owner->WasUploadedOnce() && !owner->IsGpuWritten() &&
	                         !owner->IsMainBackBuffer() && ((owner->Desc().Usage & (D3DUSAGE_DYNAMIC | D3DUSAGE_RENDERTARGET)) == 0);
	if (firstStatic && m_presenter.EnqueueStaticTexUploadConverted(owner, tex, subres, srcFmt, x, y, w, h, src, srcPitch)) {
		if (!m_savedMainCmd && owner) {
			const uint64_t fid = m_frameId.load(std::memory_order_relaxed);
			owner->m_mainCmdWriteFrame = fid;
			owner->m_cmdWriteSeq = 0u;
			if (owner->OwnerTex()) owner->OwnerTex()->m_mainCmdWriteFrame = fid;
		}
		return true;
	}
	auto markUploadWrite = [&](const FrameCmdBuffer &cmd) {
		if (!m_savedMainCmd && owner) {
			const uint64_t fid = m_frameId.load(std::memory_order_relaxed);
			owner->m_mainCmdWriteFrame = fid;
			owner->m_cmdWriteSeq = cmd.FrameSeq();
			if (owner->OwnerTex()) owner->OwnerTex()->m_mainCmdWriteFrame = fid;
		}
	};
	if (bytes >= 256u * 1024u && bytes <= 40u * 1024u * 1024u) {
		if (uint8_t *ext = RawByteBufAlloc(bytes)) { ConvertForUpload(srcFmt, src, srcPitch, ext, static_cast<int>(rowPitch), w, h); auto &cmd = Cmd(); markUploadWrite(cmd); return EmitPooledTex2D(cmd, owner, tex, subres, x, y, w, h, rowPitch, texFl, ext, bytes); }
	}
	FlushArenaIfNearFull(bytes); auto &cmd = Cmd(); markUploadWrite(cmd);
	const uint32_t aOff = cmd.AllocArena(nullptr, bytes);
	uint8_t *dst = (aOff != FrameCmdBuffer::kInvalidArenaOff) ? cmd.ArenaPtrMut(aOff) : nullptr;
	if (!dst) return false;
	ConvertForUpload(srcFmt, src, srcPitch, dst, static_cast<int>(rowPitch), w, h);
	const size_t before = cmd.CmdBytes();
	cmd.Retain(owner); cmd.Emit(CmdOp::UploadTex2D, CmdUploadTex2D{ tex, subres, x, y, w, h, aOff, rowPitch, texFl, nullptr });
	return cmd.CmdBytes() != before;
}

bool ProxyD3D11Device9::RecordUploadTex2DRows(D11Surface9 *owner, ID3D11Texture2D *tex, uint32_t subres,
                                              uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                              const uint8_t *src, int srcPitch, uint32_t rowBytes)
{
	if (owner) owner->DropBackup();
	const uint32_t bytes = rowBytes * h; const uint8_t texFl = static_cast<uint8_t>(((owner && x == 0u && y == 0u && w == owner->Desc().Width && h == owner->Desc().Height) ? 2u : 0u) | ((owner && owner->Desc().Format == D3DFMT_A8R8G8B8) ? 4u : 0u));
	if (__readfsdword(0x24u) != m_simThreadId) {
		if (!owner || !tex || !src || bytes == 0) return false;
		AsyncUploadOp op{};
		op.kind = AsyncUploadKind::Tex2D; op.owner = owner; op.tex = tex;
		op.a = subres; op.b = x; op.c = y; op.d = (w & 0xFFFFu) | (h << 16u); op.e = rowBytes; op.f0 = texFl;
		if (!op.bytes.allocate(bytes, false)) { LogWarn("Async row allocation failed (%u bytes)", bytes); return false; }
		for (uint32_t row = 0; row < h; ++row) memcpy(op.bytes.data() + static_cast<size_t>(row) * rowBytes, src + static_cast<size_t>(row) * static_cast<size_t>(srcPitch), rowBytes);
		return m_asyncUploads.PushRetainingOwner(std::move(op), *owner, bytes);
	}
	if (!DrainAsyncUploads()) return false;
	if (owner && owner->OwnerTex() && m_curCmd && owner->OwnerTex()->m_lastRetainFrame == m_curCmd->FrameSeq() &&
	    !TryRenameTexForMidFrameOverwrite(owner, tex, subres, x, y, w, h)) {
		FlushRetainedIfPending();
		m_replayBlocks.current |= ReplayBlockTrace::Texture;
	}
	ApiLockGuard lock(&m_apiLock);
	auto markUploadWrite = [&](const FrameCmdBuffer &cmd) {
		if (!m_savedMainCmd && owner) {
			const uint64_t fid = m_frameId.load(std::memory_order_relaxed);
			owner->m_mainCmdWriteFrame = fid;
			owner->m_cmdWriteSeq = cmd.FrameSeq();
			if (owner->OwnerTex()) owner->OwnerTex()->m_mainCmdWriteFrame = fid;
		}
	};
	if (bytes >= 256u * 1024u && bytes <= 40u * 1024u * 1024u) {
		if (uint8_t *ext = RawByteBufAlloc(bytes)) { for (uint32_t row = 0; row < h; ++row) memcpy(ext + static_cast<size_t>(row) * rowBytes, src + static_cast<size_t>(row) * static_cast<size_t>(srcPitch), rowBytes); auto &cmd = Cmd(); markUploadWrite(cmd); return EmitPooledTex2D(cmd, owner, tex, subres, x, y, w, h, rowBytes, texFl, ext, bytes); }
	}
	FlushArenaIfNearFull(bytes); auto &cmd = Cmd(); markUploadWrite(cmd);
	const uint32_t aOff = cmd.AllocArena(nullptr, bytes);
	uint8_t *dst = (aOff != FrameCmdBuffer::kInvalidArenaOff) ? cmd.ArenaPtrMut(aOff) : nullptr;
	if (!dst) return false;
	for (uint32_t row = 0; row < h; ++row) memcpy(dst + static_cast<size_t>(row) * rowBytes, src + static_cast<size_t>(row) * static_cast<size_t>(srcPitch), rowBytes);
	const size_t before = cmd.CmdBytes();
	cmd.Retain(owner); cmd.Emit(CmdOp::UploadTex2D, CmdUploadTex2D{ tex, subres, x, y, w, h, aOff, rowBytes, texFl, nullptr });
	return cmd.CmdBytes() != before;
}

void ProxyD3D11Device9::RecordGenerateMips(D11Texture9 *owner, ID3D11ShaderResourceView *srv)
{
	if (__readfsdword(0x24u) != m_simThreadId) {
		if (!owner || !srv) return;
		AsyncUploadOp op{};
		op.kind = AsyncUploadKind::GenMips; op.owner = owner; op.srv = srv;
		m_asyncUploads.PushRetainingOwner(std::move(op), *owner);
		return;
	}
	ApiLockGuard lock(&m_apiLock);
	auto &cmd = Cmd();
	cmd.Retain(owner);
	CmdGenerateMips c{ srv };
	cmd.Emit(CmdOp::GenerateMips, c);
}

void ProxyD3D11Device9::RecordGenerateMips(D11CubeTexture9 *owner, ID3D11ShaderResourceView *srv)
{
	if (!owner || !srv) return;
	ApiLockGuard lock(&m_apiLock);
	auto &cmd = Cmd();
	cmd.Retain(owner);
	CmdGenerateMips c{ srv };
	cmd.Emit(CmdOp::GenerateMips, c);
}

bool ProxyD3D11Device9::DrainAsyncUploads()
{
	if (!m_asyncUploads.HasPending())
		return true;
	bool retried;
	do {
		auto ops = m_asyncUploads.Take(&retried, !m_curCmd || m_curCmd->CanReplay());
		if (ops.empty()) return !retried;
		for (auto &op : ops) {
			if (!op.owner) continue;
			switch (op.kind) {
			case AsyncUploadKind::Vb: {
				auto *vb = static_cast<D11VertexBuffer9 *>(op.owner);
				if (!SubmitBufferUpload(vb, op.buf, op.a, op.bytes.data(), static_cast<uint32_t>(op.bytes.size()))) {
					m_asyncUploads.Retry(ops);
					return false;
				}
				vb->ReleasePrivate();
				break;
			}
			case AsyncUploadKind::Ib: {
				auto *ib = static_cast<D11IndexBuffer9 *>(op.owner);
				if (!SubmitBufferUpload(ib, op.buf, op.a, op.bytes.data(), static_cast<uint32_t>(op.bytes.size()))) {
					m_asyncUploads.Retry(ops);
					return false;
				}
				ib->ReleasePrivate();
				break;
			}
			case AsyncUploadKind::Tex2D: {
				auto *s = static_cast<D11Surface9 *>(op.owner);
				const bool bc = (op.f0 & 1u) != 0;
				const uint32_t h = op.d >> 16u;
				const uint32_t rows = bc ? (h + 3u) / 4u : h;
				if (static_cast<uint64_t>(rows) * op.e == op.bytes.size()) {
					if (!SubmitTextureUpload(s, op.tex, op.a, op.b, op.c, op.d & 0xFFFFu, h, op.bytes.data(),
					                    op.e, static_cast<uint32_t>(op.bytes.size()), op.f0, &op.bytes)) {
						m_asyncUploads.Retry(ops);
						return false;
					}
				} else
					LogWarn("Async texture upload size mismatch (%u rows, pitch %u, %zu bytes)", rows, op.e, op.bytes.size());
				s->ReleasePrivate();
				break;
			}
			case AsyncUploadKind::GenMips: {
				auto *t = static_cast<D11Texture9 *>(op.owner);
				RecordGenerateMips(t, op.srv);
				t->ReleasePrivate();
				break;
			}
			case AsyncUploadKind::TrimCpu: {
				auto *s = static_cast<D11Surface9 *>(op.owner);
				DeferTrimCpuBuf(s, op.e);
				s->ReleasePrivate();
				break;
			}
			}
			op.owner = nullptr;
		}
		m_asyncUploads.Recycle(ops, retried);
	} while (retried);
	return true;
}

void ProxyD3D11Device9::DiscardAsyncUploads()
{
	bool retried;
	do {
		auto ops = m_asyncUploads.Take(&retried);
		for (auto &op : ops) {
			if (!op.owner) continue;
			switch (op.kind) {
			case AsyncUploadKind::Vb:      static_cast<D11VertexBuffer9 *>(op.owner)->ReleasePrivate(); break;
			case AsyncUploadKind::Ib:      static_cast<D11IndexBuffer9 *>(op.owner)->ReleasePrivate(); break;
			case AsyncUploadKind::Tex2D:
			case AsyncUploadKind::TrimCpu: static_cast<D11Surface9 *>(op.owner)->ReleasePrivate(); break;
			case AsyncUploadKind::GenMips: static_cast<D11Texture9 *>(op.owner)->ReleasePrivate(); break;
			}
		}
		m_asyncUploads.Recycle(ops, retried);
	} while (retried);
}

HRESULT STDMETHODCALLTYPE D11SwapChain9::QueryInterface(REFIID riid, void **ppv)
{
	if (!ppv) return E_POINTER;
	if (riid == IID_IUnknown || riid == IID_IDirect3DSwapChain9) {
		*ppv = static_cast<IDirect3DSwapChain9 *>(this);
		AddRef();
		return S_OK;
	}
	*ppv = nullptr;
	return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D11SwapChain9::Release()
{
	const ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_ref));
	if (r == 0) delete this;
	return r;
}

HRESULT STDMETHODCALLTYPE D11SwapChain9::Present(CONST RECT *pSrc, CONST RECT *pDst, HWND hWnd, CONST RGNDATA *pDirty, DWORD)
{
	return m_dev ? m_dev->Present(pSrc, pDst, hWnd, pDirty) : D3DERR_DEVICELOST;
}

HRESULT STDMETHODCALLTYPE D11SwapChain9::GetFrontBufferData(IDirect3DSurface9 *pDestSurface)
{
	return m_dev ? m_dev->GetFrontBufferData(0, pDestSurface) : D3DERR_DEVICELOST;
}

HRESULT STDMETHODCALLTYPE D11SwapChain9::GetBackBuffer(UINT iBackBuffer, D3DBACKBUFFER_TYPE Type, IDirect3DSurface9 **ppBackBuffer)
{
	return m_dev ? m_dev->GetBackBuffer(0, iBackBuffer, Type, ppBackBuffer) : D3DERR_DEVICELOST;
}

HRESULT STDMETHODCALLTYPE D11SwapChain9::GetRasterStatus(D3DRASTER_STATUS *pRasterStatus)
{
	return m_dev ? m_dev->GetRasterStatus(0, pRasterStatus) : D3DERR_DEVICELOST;
}

HRESULT STDMETHODCALLTYPE D11SwapChain9::GetDisplayMode(D3DDISPLAYMODE *pMode)
{
	return m_dev ? m_dev->GetDisplayMode(0, pMode) : D3DERR_DEVICELOST;
}

HRESULT STDMETHODCALLTYPE D11SwapChain9::GetDevice(IDirect3DDevice9 **ppDevice)
{
	if (!ppDevice || !m_dev) return D3DERR_INVALIDCALL;
	*ppDevice = m_dev;
	m_dev->AddRef();
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE D11SwapChain9::GetPresentParameters(D3DPRESENT_PARAMETERS *pPP)
{
	if (!pPP || !m_dev) return D3DERR_INVALIDCALL;
	*pPP = m_dev->PresentParams();
	return D3D_OK;
}

void ProxyD3D11Device9::DeferTrimCpuBuf(D11Surface9 *surf, uint32_t bytes)
{
	if (!surf) return;
	if (__readfsdword(0x24u) != m_simThreadId) {
		AsyncUploadOp op{};
		op.kind = AsyncUploadKind::TrimCpu; op.owner = surf; op.e = bytes;
		m_asyncUploads.PushRetainingOwner(std::move(op), *surf);
		return;
	}
	ApiLockGuard lock(&m_apiLock);
	// Keep transient CPU staging buffers alive across streaming bursts (so CPU mipmap generation /
	// Arizona LockRect(RO) checks never stall via ReadbackSurfaceToCpu), while capping total queued
	// transient RAM at 96 MB (evicting only the oldest FIFO entries needed to fit).
	constexpr uint64_t kMaxTransientBytes = 96ull * 1024ull * 1024ull;
	if (m_pendingCpuTrimBytes + bytes > kMaxTransientBytes && !m_pendingCpuTrims.empty()) {
		size_t write = 0;
		for (size_t i = 0; i < m_pendingCpuTrims.size(); ++i) {
			const PendingCpuTrim e = m_pendingCpuTrims[i];
			const bool wantDrop = (m_pendingCpuTrimBytes + bytes > kMaxTransientBytes);
			if (wantDrop && (!e.surf || e.surf->TryTrimCpuBufIfTransient(false))) {
				if (e.surf) e.surf->ReleasePrivate();
				m_pendingCpuTrimBytes = (m_pendingCpuTrimBytes >= e.bytes) ? (m_pendingCpuTrimBytes - e.bytes) : 0;
			} else {
				if (write != i) m_pendingCpuTrims[write] = e;
				++write;
			}
		}
		m_pendingCpuTrims.resize(write);
	}
	surf->AddRefPrivate();
	m_pendingCpuTrims.push_back({ surf, m_frameId.load(std::memory_order_relaxed), bytes });
	m_pendingCpuTrimBytes += bytes;
}

void ProxyD3D11Device9::FlushPendingCpuTrims(uint64_t minAgeFrames)
{
	if (m_pendingCpuTrims.empty()) return;
	const uint64_t now = m_frameId.load(std::memory_order_relaxed);
	// Budget per-frame deallocations during normal play so leaving a dense area never spikes heap/VirtualFree.
	const bool budgeted = (minAgeFrames > 0u);
	constexpr uint32_t kMaxFreesPerFrame = 16u;
	constexpr uint64_t kMaxFreeBytesPerFrame = 8ull * 1024ull * 1024ull;
	uint32_t freedCount = 0u;
	uint64_t freedBytes = 0u;
	size_t write = 0;
	for (size_t i = 0; i < m_pendingCpuTrims.size(); ++i) {
		const PendingCpuTrim e = m_pendingCpuTrims[i];
		const bool canFree = !budgeted || (now >= e.frame + minAgeFrames &&
		                                   freedCount < kMaxFreesPerFrame &&
		                                   freedBytes < kMaxFreeBytesPerFrame);
		if (canFree && (!e.surf || e.surf->TryTrimCpuBufIfTransient(!budgeted))) {
			if (e.surf) e.surf->ReleasePrivate();
			m_pendingCpuTrimBytes = (m_pendingCpuTrimBytes >= e.bytes) ? (m_pendingCpuTrimBytes - e.bytes) : 0;
			++freedCount;
			freedBytes += e.bytes;
		} else {
			if (write != i) m_pendingCpuTrims[write] = e;
			++write;
		}
	}
	m_pendingCpuTrims.resize(write);
	if (m_pendingCpuTrims.empty()) m_pendingCpuTrimBytes = 0;
}

namespace {

bool IsPrecededByX86Call(uintptr_t cand, uintptr_t regionBase)
{
	if (cand < regionBase + 7u) return false;
	const auto *p = reinterpret_cast<const uint8_t *>(cand);
	if (p[-5] == 0xE8u) {
		int32_t rel = 0;
		memcpy(&rel, p - 4, sizeof(rel));
		const uintptr_t tgt = cand + static_cast<uintptr_t>(rel);
		if (tgt >= 0x10000u && tgt < 0x7FFF0000u) return true;
	}
	if (p[-2] == 0xFFu && ((p[-1] & 0xF8u) == 0xD0u || ((p[-1] & 0xF8u) == 0x10u && (p[-1] & 7u) != 4u && (p[-1] & 7u) != 5u)))
		return true;
	if (p[-3] == 0xFFu && (p[-2] == 0x14u || ((p[-2] & 0xF8u) == 0x50u && (p[-2] & 7u) != 4u)))
		return true;
	if (p[-4] == 0xFFu && p[-3] == 0x54u) return true;
	if (p[-6] == 0xFFu && (p[-5] == 0x15u || ((p[-5] & 0xF8u) == 0x90u && (p[-5] & 7u) != 4u)))
		return true;
	return (p[-7] == 0xFFu && p[-6] == 0x94u);
}

void FormatExternalCaller(char *out, size_t cap)
{
	if (!out || cap == 0) return;
	out[0] = '\0';
	HMODULE selfMod = nullptr;
	GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                   reinterpret_cast<LPCSTR>(&FormatExternalCaller), &selfMod);
	const auto *sp = reinterpret_cast<const uintptr_t *>(_AddressOfReturnAddress());
	const uintptr_t stackBase = __readfsdword(0x04u);
	uintptr_t cachedBase = 0, cachedEnd = 0; DWORD cachedProt = 0;
	size_t pos = 0; int found = 0;
	for (size_t i = 0; i < 64u && found < 4; ++i) {
		const uintptr_t slotAddr = reinterpret_cast<uintptr_t>(sp + i);
		if (stackBase != 0 && slotAddr + sizeof(uintptr_t) > stackBase) break;
		const uintptr_t cand = sp[i];
		if (cand < 0x10000u) continue;
		HMODULE hm = nullptr;
		if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		                        reinterpret_cast<LPCSTR>(cand), &hm) || !hm || hm == selfMod) continue;
		if (cand < cachedBase || cand >= cachedEnd) {
			MEMORY_BASIC_INFORMATION mbi{};
			if (!VirtualQuery(reinterpret_cast<LPCVOID>(cand), &mbi, sizeof(mbi))) continue;
			cachedBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
			cachedEnd  = cachedBase + mbi.RegionSize;
			cachedProt = mbi.Protect & 0xFFu;
		}
		if (cachedProt != PAGE_EXECUTE_READ && cachedProt != PAGE_EXECUTE_READWRITE && cachedProt != PAGE_EXECUTE_WRITECOPY) continue;
		if (!IsPrecededByX86Call(cand, cachedBase)) continue;
		char modPath[MAX_PATH] = {}; GetModuleFileNameA(hm, modPath, MAX_PATH);
		const char *base = strrchr(modPath, '\\'); base = base ? (base + 1) : modPath;
		if (_stricmp(base, "ntdll.dll") == 0 || _stricmp(base, "kernel32.dll") == 0 ||
		    _stricmp(base, "kernelbase.dll") == 0 || _stricmp(base, "user32.dll") == 0 ||
		    _stricmp(base, "win32u.dll") == 0 || _stricmp(base, "gdi32.dll") == 0 ||
		    _stricmp(base, "gdi32full.dll") == 0 || _stricmp(base, "ucrtbase.dll") == 0) continue;
		const int n = _snprintf_s(out + pos, cap - pos, _TRUNCATE, "%s%s+0x%X", found ? " <- " : "", base, static_cast<unsigned>(cand - reinterpret_cast<uintptr_t>(hm)));
		if (n > 0) pos += static_cast<size_t>(n);
		++found;
	}
	if (found == 0) _snprintf_s(out, cap, _TRUNCATE, "unknown");
}

} // namespace

bool ProxyD3D11Device9::ReadbackSurfaceToCpu(D11Surface9 *surf, const char *reason, bool frontBuffer,
                                            D11Surface9 *cpuDestination, bool readShadow)
{
	if (!frontBuffer) FlushRetainedIfPending();
	ApiLockGuard lock(&m_apiLock);
	DrainAsyncUploads();
	if (!surf || !surf->D3DTex()) return false;
	// Decoded BGRA8 has four times the rows of its block storage and would run past the CPU buffer.
	// L16 is stored with 8 bytes per texel. Both formats keep their CPU pixels.
	if (surf->NeedsCpuConv() && (IsBlockCompressedD3D9Format(surf->Desc().Format) || surf->Desc().Format == D3DFMT_L16)) return false;
	const bool dbgAct = IsDebugSessionActive();
	if (dbgAct)
		DebugSessionRecordReadback(reason, surf->Desc().Width, surf->Desc().Height,
		                           static_cast<uint32_t>(surf->Desc().Format), static_cast<uint32_t>(surf->Desc().Pool));
	if (ShouldLogAnomaly(Diag().readbackCnt, 12u)) {
		const uint32_t rbCnt = Diag().readbackCnt.load(std::memory_order_relaxed);
		char caller[256] = "-";
		if (dbgAct && rbCnt <= 4u) FormatExternalCaller(caller, sizeof(caller));
		const UINT lvls = surf->OwnerTex() ? surf->OwnerTex()->Levels() : 1u;
		LogInfo("ReadbackSurfaceToCpu #%u [%s]: %ux%u fmt=0x%X usage=0x%X pool=%u sub=%u/%u gpuW=%d mainBB=%d dirtyM=%d caller=%s",
		        rbCnt, reason ? reason : "?",
		        surf->Desc().Width, surf->Desc().Height,
		        static_cast<unsigned>(surf->Desc().Format),
		        static_cast<unsigned>(surf->Desc().Usage),
		        static_cast<unsigned>(surf->Desc().Pool),
		        surf->Subresource(), lvls,
		        surf->IsGpuWritten() ? 1 : 0,
		        (surf == m_mainColor) ? 1 : 0,
		        m_mainColorDirtyThisFrame ? 1 : 0, caller);
	}
	if (IsSimDumpActive()) {
		DebugDumpLine("  SIM ReadbackSurface %ux%u fmt=0x%X mainBB=%d",
		              surf->Desc().Width, surf->Desc().Height,
		              static_cast<unsigned>(surf->Desc().Format),
		              (surf == m_mainColor) ? 1 : 0);
	}
	RecordLifecycle((surf == m_mainColor) ? LifecycleEvent::F8Readback : LifecycleEvent::CpuReadback,
	                surf->Desc().Width, surf->Desc().Height);

	auto &out = cpuDestination ? *cpuDestination : *surf;
	if (!out.EnsureCpuBuf() && !ReclaimSurfaceCpuWriteAccessLocked(&out, true, false, !frontBuffer))
		return false;
	// The GPU supplies the full image. Keep any queued CPU snapshot untouched, also on failure.
	RawByteBuf replacement;
	bool detach = out.CpuBuf().isShared();
	if (detach && !replacement.allocate(out.CpuBuf().size(), false)) {
		// Under 32-bit VA pressure, drain the queued upload snapshot so readback can write in-place (#170).
		ReclaimSurfaceCpuWriteAccessLocked(&out, false, false, !frontBuffer);
		detach = out.CpuBuf().isShared();
		if (detach && !replacement.allocate(out.CpuBuf().size(), false)) return false;
	}
	auto *pixels = detach ? replacement.data() : out.CpuBuf().data();
	const uint32_t w = surf->Desc().Width;
	const uint32_t h = surf->Desc().Height;
	const bool convertReadback = NeedsReadbackConversion(surf->Desc().Format, surf->NeedsCpuConv());
	std::vector<uint8_t> convTmp;
	uint8_t *rbDst = pixels;
	uint32_t rbPitch = static_cast<uint32_t>(out.CpuPitch());
	if (convertReadback) {
		convTmp.resize(static_cast<size_t>(w) * h * 4u);
		rbDst   = convTmp.data();
		rbPitch = w * 4u;
	}

	const bool isMain = (surf == m_mainColor);
	const bool curFrameWritten = (surf->m_mainCmdWriteFrame == m_frameId.load(std::memory_order_relaxed));
	// A previous synchronous readback already executed this surface's slot; later state-only commands need no flush.
	const bool writePending = (surf->IsGpuWritten() || curFrameWritten) &&
	                          (surf->m_cmdWriteSeq == 0u || surf->m_cmdWriteSeq > m_lastSyncedCmdSeq);
	const bool needFlush = !frontBuffer && (isMain || writePending) && m_curCmd && m_curCmd->CmdBytes() > 0 && m_curSlot >= 0;
	const bool canPreserve = !isMain && !m_mainColorDirtyThisFrame && !m_emittedRetainedThisFrame;
	LARGE_INTEGER start{};
	ReadbackTimes stamps{};
	auto *times = GetCurrentThreadId() == m_simThreadId && QueryPerformanceCounter(&start) ? &stamps : nullptr;
	const uint32_t rageId = times && dbgAct ? g_rageReadbackCaptureId.load(std::memory_order_acquire) : 0u;
	uint32_t submittedSeq = 0;
	bool ok = false;
	SurfaceReadPath path = SurfaceReadPath::Direct;
	if (UsePresentedColor(frontBuffer, isMain, curFrameWritten || m_mainColorDirtyThisFrame || m_emittedRetainedThisFrame,
	                      m_replayBlocks.current != 0)) {
		path = SurfaceReadPath::Front;
		ok = m_presenter.ReadbackFrontBufferToCpu(surf->D3DTex(), surf->Subresource(), w, h, rbDst, rbPitch, times);
	} else if (TryReadbackFromOffscreenIso(surf, w, h, rbPitch, rbDst, ok, times)) {
		path = SurfaceReadPath::Isolated;
	} else if (needFlush) {
		path = SurfaceReadPath::Submit;
		struct SyncRbCtx {
			D3D11Presenter  *pres;
			ID3D11Texture2D *tex;
			uint32_t         subres, w, h, dstPitch;
			uint8_t         *dst;
			ReadbackTimes   *times;
			bool             isMain, ok;
			ID3D11Texture2D *shadow;
		} rctx{ &m_presenter, surf->D3DTex(), surf->Subresource(), w, h, rbPitch, rbDst, times, isMain, false, nullptr };

		// Avoid silently losing m_curSlot if reentrant WaitWithMsgPump enters ReadbackSurfaceToCpu while sync is busy.
		if (!m_presenter.CanSubmitSync()) {
			ok = false;
		} else {
			// An immediate CPU lock can read the original RT straight into staging. Any intervening
			// command keeps the snapshot copy, as the source may already have changed.
			if (readShadow && !m_savedMainCmd) {
				if (auto *source = m_curCmd->TakeShadowSource(rctx.tex, rctx.subres)) {
					rctx.shadow = rctx.tex;
					rctx.tex = source;
				}
			}
			submittedSeq = m_curCmd->FrameSeq();
			SyncHeldDeviceRefs();
			m_presenter.BeginSubmitSlotWithSync(
				m_curSlot, m_mainColor ? m_mainColor->Rtv() : nullptr, &m_deferQueue,
				m_frameId.load(std::memory_order_relaxed), canPreserve,
				[](void *u, ID3D11Device *dev, ID3D11DeviceContext *dctx) {
					auto *c = static_cast<SyncRbCtx *>(u);
					ID3D11Texture2D *src = c->isMain ? c->pres->ResolveMainReadbackTex(c->tex, c->w, c->h) : c->tex;
					c->ok = c->pres->ExecuteReadbackNow(dev, dctx, src, (src != c->tex) ? 0u : c->subres, c->w, c->h, c->dst, c->dstPitch, c->times);
					// If staging failed, preserve GetRenderTargetData for a later lock or GPU consumer.
					if (c->shadow && !c->ok && dctx && !c->pres->IsDeviceRemoved())
						dctx->CopySubresourceRegion(c->shadow, 0, 0, 0, 0, c->tex, c->subres, nullptr);
				}, &rctx, rageId != 0u);
			m_curCmd = &m_presenter.AcquireWriteSlot(m_curSlot);
			EmitTargets();
			ReplayAllStateToCmd();
			if (!canPreserve)
				m_replayBlocks.current |= ReplayBlockTrace::Surface;
			m_presenter.WaitSyncDone();
			if (submittedSeq > m_lastSyncedCmdSeq) m_lastSyncedCmdSeq = submittedSeq;
			if (!canPreserve && !isMain) {
				// The synchronous submit presented the current frame, so later locks must not Present it again.
				m_mainColorDirtyThisFrame = false;
				m_emittedRetainedThisFrame = false;
			}
			ok = rctx.ok;
			if (rctx.shadow) {
				rctx.tex->Release();
				if (ok) surf->RetireReadShadow();
			}
		}
	} else {
		ok = m_presenter.ReadbackTexToCpu(surf->D3DTex(), surf->Subresource(), w, h, rbDst, rbPitch, canPreserve, isMain, times);
	}

	LARGE_INTEGER finish{};
	if (times && QueryPerformanceCounter(&finish)) {
		const auto frame = CurrentFrameId();
		const auto phases = rageId ? stamps.SplitSubmit(start.QuadPart, finish.QuadPart) : ReadbackPhaseTicks{};
		m_dbgReads.Record(frame, start.QuadPart, finish.QuadPart, stamps, ReadbackKind::Surface, ok, path, w, h, phases);
		if (phases.valid) DebugSessionRecordReadbackPhases(rageId, frame, submittedSeq, w, h, ok, phases);
	}
	if (ok && convertReadback) {
		ConvertFromBgra8(surf->Desc().Format, convTmp.data(), static_cast<int>(w * 4u),
		                 pixels, out.CpuPitch(), w, h);
	}
	if (ok && detach) out.CpuBuf().swap(replacement);
	return ok;
}

} // namespace mc::gfx
