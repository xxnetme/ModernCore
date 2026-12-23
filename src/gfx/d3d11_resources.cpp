// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "d3d11_resources.h"
#include "d3d11_device9.h"
#include "d3d11_formats.h"
#include "device_loss_policy.h"
#include "xrgb_pixels.h"
#include "surface_dc.h"
#include "../core/debug_diag.h"
#include "../core/debug_activity.h"
#include "../core/debug_session.h"
#include "../core/sentinel.h"
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <string.h>

namespace mc::gfx {

namespace {
struct RawPoolSlot { uint8_t *ptr = nullptr; size_t sz = 0; };
constexpr size_t kRawPoolCap           = 24u;
constexpr size_t kRawPoolMinBytes      = 65536u;
constexpr size_t kRawPoolMaxEntryBytes = 40u * 1024u * 1024u; // covers up to 3840x2160 4K BGRA8 CEF HUD textures
constexpr size_t kRawPoolMaxBytes      = 64u * 1024u * 1024u;
SRWLOCK     g_rawPoolLock = SRWLOCK_INIT;
RawPoolSlot g_rawPool[kRawPoolCap]{};
size_t      g_rawPoolCnt        = 0;
size_t      g_rawPoolBytes      = 0;
size_t      g_rawPoolLimitBytes = kRawPoolMaxBytes; // [g_rawPoolLock] Shared by upload producers and slot retirement.
RawPoolSlot TakeRawSlot(size_t i)
{
	const RawPoolSlot slot = g_rawPool[i];
	g_rawPoolBytes -= slot.sz;
	for (size_t j = i + 1; j < g_rawPoolCnt; ++j) g_rawPool[j - 1] = g_rawPool[j];
	--g_rawPoolCnt;
	return slot;
}
} // namespace

uint8_t *RawByteBufAlloc(size_t n, size_t *capacity) noexcept
{
	if (capacity) *capacity = n;
	if (n < kRawPoolMinBytes || n > kRawPoolMaxEntryBytes)
		return new (std::nothrow) uint8_t[n];

	AcquireSRWLockExclusive(&g_rawPoolLock);
	for (size_t i = 0; i < g_rawPoolCnt; ++i) {
		if (g_rawPool[i].sz == n) {
			const auto slot = TakeRawSlot(i);
			ReleaseSRWLockExclusive(&g_rawPoolLock);
			return slot.ptr;
		}
	}
	ReleaseSRWLockExclusive(&g_rawPoolLock);
	auto *p = new (std::nothrow) uint8_t[n];
	if (p || !capacity) return p;

	// Under VA pressure only owners tracking capacity can recycle an oversized block correctly.
	AcquireSRWLockExclusive(&g_rawPoolLock);
	size_t best = g_rawPoolCnt;
	for (size_t i = 0; i < g_rawPoolCnt; ++i) {
		if (g_rawPool[i].sz >= n && (best == g_rawPoolCnt || g_rawPool[i].sz < g_rawPool[best].sz))
			best = i;
	}
	if (best < g_rawPoolCnt) {
		const auto slot = TakeRawSlot(best);
		*capacity = slot.sz;
		p = slot.ptr;
	}
	ReleaseSRWLockExclusive(&g_rawPoolLock);
	return p;
}

void RawByteBufRecycle(uint8_t *p, size_t n) noexcept
{
	if (!p) return;
	if (n >= kRawPoolMinBytes && n <= kRawPoolMaxEntryBytes) {
		uint8_t *evict[kRawPoolCap]{};
		size_t   evictCnt = 0;
		AcquireSRWLockExclusive(&g_rawPoolLock);
		// Respect dynamic VA-pressure limit; under critical VA (limit == 0), never hoard staging buffers.
		const size_t limit = g_rawPoolLimitBytes;
		while (g_rawPoolCnt > 0u && (g_rawPoolCnt >= kRawPoolCap || g_rawPoolBytes + n > limit)) {
			evict[evictCnt++] = g_rawPool[0].ptr;
			g_rawPoolBytes -= g_rawPool[0].sz;
			for (size_t j = 1; j < g_rawPoolCnt; ++j) g_rawPool[j - 1] = g_rawPool[j];
			--g_rawPoolCnt;
		}
		if (limit > 0u && g_rawPoolCnt < kRawPoolCap && g_rawPoolBytes + n <= limit) {
			g_rawPool[g_rawPoolCnt++] = { p, n };
			g_rawPoolBytes += n;
			p = nullptr;
		}
		ReleaseSRWLockExclusive(&g_rawPoolLock);
		for (size_t i = 0; i < evictCnt; ++i) delete[] evict[i];
		if (!p) return;
	}
	delete[] p;
}

size_t UpdateRawPoolPressure(uint32_t freeVaMB) noexcept
{
	uint8_t *evict[kRawPoolCap]{};
	size_t count = 0;
	const size_t nextLimit = ComputeRawPoolMaxBytes(freeVaMB, kLowVaCritThresholdMB, kLowVaSoftThresholdMB);
	AcquireSRWLockExclusive(&g_rawPoolLock);
	const size_t before = g_rawPoolBytes;
	g_rawPoolLimitBytes = nextLimit;
	while (g_rawPoolCnt > 0u && g_rawPoolBytes > g_rawPoolLimitBytes)
		evict[count++] = TakeRawSlot(0).ptr;
	ReleaseSRWLockExclusive(&g_rawPoolLock);
	for (size_t i = 0; i < count; ++i) delete[] evict[i];
	return before;
}

void RawByteBufTrim() noexcept
{
	uint8_t *evict[kRawPoolCap]{};
	size_t   evictCnt = 0;
	AcquireSRWLockExclusive(&g_rawPoolLock);
	for (size_t i = 0; i < g_rawPoolCnt; ++i) evict[evictCnt++] = g_rawPool[i].ptr;
	g_rawPoolCnt   = 0;
	g_rawPoolBytes = 0;
	ReleaseSRWLockExclusive(&g_rawPoolLock);
	for (size_t i = 0; i < evictCnt; ++i) delete[] evict[i];
}

namespace {
std::atomic<uint64_t> g_nextTexUniqueId{ 1ull };
} // namespace

// -----------------------------------------------------------------------------
// DeferredReleaseQueue
// -----------------------------------------------------------------------------

void DeferredReleaseQueue::Enqueue(IUnknown *obj, uint64_t retireFrame)
{
	if (!obj)
		return;
	AcquireSRWLockExclusive(&m_lock);
	m_entries.push_back({ obj, retireFrame });
	ReleaseSRWLockExclusive(&m_lock);
}

void DeferredReleaseQueue::FlushUpTo(uint64_t completedFrame, size_t maxRelease)
{
	size_t released = 0;
	for (;;) {
		IUnknown *ready[64];
		size_t batchCount = 0;
		const size_t limit = (maxRelease > 0u && maxRelease - released < _countof(ready))
			? (maxRelease - released) : _countof(ready);
		if (limit == 0u) break;
		bool moreReady = false;
		AcquireSRWLockExclusive(&m_lock);
		size_t write = 0;
		for (size_t i = 0; i < m_entries.size(); ++i) {
			if (m_entries[i].retireFrame <= completedFrame) {
				if (batchCount < limit) {
					ready[batchCount++] = m_entries[i].obj;
				} else {
					moreReady = true;
					m_entries[write++] = m_entries[i];
				}
			} else {
				m_entries[write++] = m_entries[i];
			}
		}
		m_entries.resize(write);
		ReleaseSRWLockExclusive(&m_lock);
		for (size_t i = 0; i < batchCount; ++i)
			ready[i]->Release();
		released += batchCount;
		if (!moreReady || batchCount == 0u || (maxRelease > 0u && released >= maxRelease))
			break;
	}
}

void DeferredReleaseQueue::FlushAll()
{
	std::vector<IUnknown *> all;
	AcquireSRWLockExclusive(&m_lock);
	all.reserve(m_entries.size());
	for (const auto &e : m_entries)
		all.push_back(e.obj);
	m_entries.clear();
	ReleaseSRWLockExclusive(&m_lock);

	for (IUnknown *o : all)
		o->Release();
}

// -----------------------------------------------------------------------------
// D11Surface9
// -----------------------------------------------------------------------------

D11Surface9::D11Surface9(ProxyD3D11Device9 *dev, IUnknown *ownerContainer, ID3D11Texture2D *tex,
                         ID3D11RenderTargetView *rtv, ID3D11DepthStencilView *dsv, ID3D11ShaderResourceView *srv,
                         UINT subresource, const D3DSURFACE_DESC &desc, bool needsCpuConv,
                         bool isMainBB, bool isMainDS, bool internalOwned)
	: m_dev(dev), m_owner(ownerContainer), m_tex(tex), m_rtv(rtv), m_dsv(dsv), m_srv(srv),
	  m_subresource(subresource), m_desc(desc), m_needsCpuConv(needsCpuConv),
	  m_isMainBB(isMainBB), m_isMainDS(isMainDS), m_internalOwned(internalOwned)
{
	if (m_tex) {
		m_tex->AddRef();
		D3D11_TEXTURE2D_DESC td{}; m_tex->GetDesc(&td);
		m_sampleCount = (td.SampleDesc.Count > 1u) ? td.SampleDesc.Count : 1u;
	}
	if (m_rtv) m_rtv->AddRef();
	if (m_dsv) m_dsv->AddRef();
	if (m_srv) m_srv->AddRef();
	// The GPU holds decoded BGRA8 here, the original blocks or 16-bit levels cannot be read back.
	m_keepCpuBuf = m_needsCpuConv && (IsBlockCompressedD3D9Format(m_desc.Format) || m_desc.Format == D3DFMT_L16);
	if (m_dsv && m_srv && m_tex && m_dev)
		m_roDsv = m_dev->CreateLevelDsv(m_tex, m_desc.Format, m_subresource, true);
	if (!m_owner && !m_isMainBB && !m_isMainDS && !m_internalOwned && m_dev)
		m_dev->AddRef();
}

D11Surface9::~D11Surface9()
{
	DropBackup();
	delete m_privData;
	m_privData = nullptr;
	if (m_dc) {
		DeleteDC(m_dc);
		m_dc = nullptr;
	}
	if (m_dcBmp) {
		DeleteObject(m_dcBmp);
		m_dcBmp = nullptr;
	}
	if (m_dev) {
		if (m_shadowDeviceGen != 0u) m_dev->UnregisterLiveShadowSurf(this);
		if (m_pooledShadow && m_tex && !m_rtv && !m_dsv && m_shadowDeviceGen == m_dev->DeviceGen()) {
			m_dev->RecycleShadowTex(m_tex, m_srv, m_desc.Width, m_desc.Height, m_shadowFmt);
			m_tex = nullptr;
			m_srv = nullptr;
		} else {
			m_dev->DeferRelease(m_srv);
			m_dev->DeferRelease(m_tex);
		}
		m_dev->DeferRelease(m_roDsv);
		m_dev->DeferRelease(m_dsv);
		m_dev->DeferRelease(m_rtv);
	} else {
		if (m_srv) m_srv->Release();
		if (m_roDsv) m_roDsv->Release();
		if (m_dsv) m_dsv->Release();
		if (m_rtv) m_rtv->Release();
		if (m_tex) m_tex->Release();
	}
	if (!m_owner && !m_isMainBB && !m_isMainDS && !m_internalOwned && m_dev)
		m_dev->Release();
}

HRESULT STDMETHODCALLTYPE D11Surface9::QueryInterface(REFIID riid, void **ppv)
{
	if (!ppv) return E_POINTER;
	if (riid == IID_IUnknown || riid == IID_IDirect3DResource9 || riid == IID_IDirect3DSurface9) {
		*ppv = static_cast<IDirect3DSurface9 *>(this);
		AddRef();
		return S_OK;
	}
	*ppv = nullptr;
	return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D11Surface9::AddRef()
{
	if (m_owner) return m_owner->AddRef();
	return m_refs.AddRefPublic();
}

ULONG STDMETHODCALLTYPE D11Surface9::Release()
{
	if (m_owner) return m_owner->Release();
	bool del = false;
	const ULONG r = m_refs.ReleasePublic(del);
	if (del) delete this;
	return r;
}

void D11Surface9::AddRefPrivate()
{
	if (m_ownerTex)       { m_ownerTex->AddRefPrivate(); return; }
	if (m_ownerCube)      { m_ownerCube->AddRefPrivate(); return; }
	m_refs.AddRefPrivate();
}

void D11Surface9::ReleasePrivate()
{
	if (m_ownerTex)       { m_ownerTex->ReleasePrivate(); return; }
	if (m_ownerCube)      { m_ownerCube->ReleasePrivate(); return; }
	if (m_refs.ReleasePrivate()) delete this;
}

HRESULT STDMETHODCALLTYPE D11Surface9::GetDevice(IDirect3DDevice9 **pp)
{
	if (!pp) return D3DERR_INVALIDCALL;
	*pp = m_dev;
	if (m_dev) m_dev->AddRef();
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE D11Surface9::GetContainer(REFIID riid, void **pp)
{
	if (!pp) return D3DERR_INVALIDCALL;
	if (m_owner) return m_owner->QueryInterface(riid, pp);
	if (m_dev)   return m_dev->QueryInterface(riid, pp);
	*pp = nullptr;
	return E_NOINTERFACE;
}

HRESULT STDMETHODCALLTYPE D11Surface9::GetDesc(D3DSURFACE_DESC *pDesc)
{
	if (!pDesc) return D3DERR_INVALIDCALL;
	*pDesc = m_desc;
	return D3D_OK;
}

void D11Surface9::UpdateMainTargets(ID3D11Texture2D *tex, ID3D11RenderTargetView *rtv,
                                    ID3D11DepthStencilView *dsv, ID3D11ShaderResourceView *srv,
                                    UINT w, UINT h, D3DMULTISAMPLE_TYPE msaaType, DWORD msaaQual)
{
	if (tex) tex->AddRef();
	if (rtv) rtv->AddRef();
	if (dsv) dsv->AddRef();
	if (srv) srv->AddRef();

	if (m_dev) {
		m_dev->DeferRelease(m_srv);
		m_dev->DeferRelease(m_roDsv);
		m_dev->DeferRelease(m_dsv);
		m_dev->DeferRelease(m_rtv);
		m_dev->DeferRelease(m_tex);
	}
	m_tex = tex;
	m_rtv = rtv;
	m_dsv = dsv;
	m_roDsv = nullptr;
	m_srv = srv;
	m_sampleCount = 1u;
	if (m_tex) { D3D11_TEXTURE2D_DESC td{}; m_tex->GetDesc(&td); if (td.SampleDesc.Count > 1u) m_sampleCount = td.SampleDesc.Count; }
	if (m_dsv && m_srv && m_tex && m_dev) m_roDsv = m_dev->CreateLevelDsv(m_tex, m_desc.Format, m_subresource, true);
	m_desc.Width              = w;
	m_desc.Height             = h;
	m_desc.MultiSampleType    = msaaType;
	m_desc.MultiSampleQuality = msaaQual;
	if (HasInflightUploads() && m_dev) m_dev->DrainStaticTexUploads();
	m_cpuBuf.clear();
}

void D11Surface9::MarkGpuWritten()
{
	m_gpuWritten    = true;
	m_needsFullInit = false;
	DropBackup();
	if (m_ownerTex)
		m_ownerTex->MarkMipUploaded(m_subresource);
}

void D11Surface9::RetireReadShadow()
{
	if (m_dev) {
		if (m_shadowDeviceGen != 0u) m_dev->UnregisterLiveShadowSurf(this);
		if (m_shadowDeviceGen == m_dev->DeviceGen()) {
			m_dev->RecycleShadowTex(m_tex, m_srv, m_desc.Width, m_desc.Height, m_shadowFmt);
		} else {
			m_dev->DeferRelease(m_srv);
			m_dev->DeferRelease(m_tex);
		}
	} else {
		if (m_srv) m_srv->Release();
		if (m_tex) m_tex->Release();
	}
	m_tex = nullptr;
	m_srv = nullptr;
	m_pooledShadow = false;
	m_shadowDeviceGen = 0u;
	m_keepCpuBuf = true;
}

void D11Surface9::AttachGpuShadowTex(ID3D11Texture2D *tex, ID3D11ShaderResourceView *srv,
                                     bool pooled, DXGI_FORMAT fmt)
{
	if (tex) tex->AddRef();
	if (srv) srv->AddRef();
	if (m_dev) {
		if (m_pooledShadow && m_tex && !m_rtv && !m_dsv && m_shadowDeviceGen == m_dev->DeviceGen()) {
			m_dev->RecycleShadowTex(m_tex, m_srv, m_desc.Width, m_desc.Height, m_shadowFmt);
		} else {
			m_dev->DeferRelease(m_srv);
			m_dev->DeferRelease(m_tex);
		}
	} else {
		if (m_srv) m_srv->Release();
		if (m_tex) m_tex->Release();
	}
	m_tex          = tex;
	m_srv          = srv;
	m_pooledShadow = pooled;
	m_shadowFmt    = fmt;
	if (m_dev) {
		if (tex) {
			m_shadowDeviceGen = m_dev->DeviceGen();
			m_dev->RegisterLiveShadowSurf(this);
		} else if (m_shadowDeviceGen != 0u) {
			m_shadowDeviceGen = 0u;
			m_dev->UnregisterLiveShadowSurf(this);
		}
	} else {
		m_shadowDeviceGen = 0u;
	}
	if (HasInflightUploads() && m_dev) m_dev->DrainStaticTexUploads();
	m_cpuBuf.clear();
}

bool ProxyD3D11Device9::AcquireShadowTex(UINT w, UINT h, DXGI_FORMAT fmt,
                                         ID3D11Texture2D *&outTex, ID3D11ShaderResourceView *&outSrv)
{
	outTex = nullptr;
	outSrv = nullptr;
	AcquireSRWLockExclusive(&m_shadowPoolLock);
	for (size_t i = 0; i < m_shadowPoolCount; ++i) {
		const auto &e = m_shadowPool[i];
		if (e.w == w && e.h == h && e.fmt == fmt && e.tex) {
			outTex = e.tex;
			outSrv = e.srv;
			m_shadowPool[i] = m_shadowPool[--m_shadowPoolCount];
			m_shadowPool[m_shadowPoolCount] = {};
			ReleaseSRWLockExclusive(&m_shadowPoolLock);
			return true;
		}
	}
	ReleaseSRWLockExclusive(&m_shadowPoolLock);

	ID3D11Device *dev = m_presenter.Device();
	if (!dev) return false;
	D3D11_TEXTURE2D_DESC td{};
	td.Width      = w;
	td.Height     = h;
	td.MipLevels  = 1;
	td.ArraySize  = 1;
	td.Format     = fmt;
	td.SampleDesc = { 1, 0 };
	td.Usage      = D3D11_USAGE_DEFAULT;
	td.BindFlags  = D3D11_BIND_SHADER_RESOURCE;
	if (FAILED(dev->CreateTexture2D(&td, nullptr, &outTex)) || !outTex)
		return false;
	dev->CreateShaderResourceView(outTex, nullptr, &outSrv);
	return true;
}

void ProxyD3D11Device9::RecycleShadowTex(ID3D11Texture2D *tex, ID3D11ShaderResourceView *srv,
                                         UINT w, UINT h, DXGI_FORMAT fmt)
{
	if (!tex) {
		if (srv) DeferRelease(srv);
		return;
	}
	AcquireSRWLockExclusive(&m_shadowPoolLock);
	if (m_shadowPoolCount < kShadowTexPoolMax) {
		m_shadowPool[m_shadowPoolCount++] = { tex, srv, w, h, fmt };
		ReleaseSRWLockExclusive(&m_shadowPoolLock);
		return;
	}
	ReleaseSRWLockExclusive(&m_shadowPoolLock);
	DeferRelease(srv);
	DeferRelease(tex);
}

void ProxyD3D11Device9::ClearShadowTexPool()
{
	ShadowTexEntry local[kShadowTexPoolMax]{};
	size_t n = 0;
	AcquireSRWLockExclusive(&m_shadowPoolLock);
	n = m_shadowPoolCount;
	for (size_t i = 0; i < n; ++i) {
		local[i] = m_shadowPool[i];
		m_shadowPool[i] = {};
	}
	m_shadowPoolCount = 0;
	ReleaseSRWLockExclusive(&m_shadowPoolLock);
	for (size_t i = 0; i < n; ++i) {
		if (local[i].srv) local[i].srv->Release();
		if (local[i].tex) local[i].tex->Release();
	}
}

namespace {

uint32_t EstimateTex2DBytes(UINT w, UINT h, UINT mips, DXGI_FORMAT fmt)
{
	uint64_t base = 0;
	if (fmt == DXGI_FORMAT_BC1_UNORM || fmt == DXGI_FORMAT_BC1_UNORM_SRGB) {
		base = static_cast<uint64_t>((std::max)(1u, (w + 3u) / 4u)) * ((std::max)(1u, (h + 3u) / 4u)) * 8ull;
	} else if (fmt == DXGI_FORMAT_BC2_UNORM || fmt == DXGI_FORMAT_BC3_UNORM ||
	           fmt == DXGI_FORMAT_BC2_UNORM_SRGB || fmt == DXGI_FORMAT_BC3_UNORM_SRGB) {
		base = static_cast<uint64_t>((std::max)(1u, (w + 3u) / 4u)) * ((std::max)(1u, (h + 3u) / 4u)) * 16ull;
	} else if (fmt == DXGI_FORMAT_B5G6R5_UNORM || fmt == DXGI_FORMAT_B5G5R5A1_UNORM || fmt == DXGI_FORMAT_B4G4R4A4_UNORM ||
	           fmt == DXGI_FORMAT_R8G8_UNORM || fmt == DXGI_FORMAT_R16_FLOAT || fmt == DXGI_FORMAT_R16_UNORM) {
		base = static_cast<uint64_t>(w) * h * 2ull;
	} else if (fmt == DXGI_FORMAT_R8_UNORM || fmt == DXGI_FORMAT_A8_UNORM) {
		base = static_cast<uint64_t>(w) * h;
	} else {
		base = static_cast<uint64_t>(w) * h * 4ull;
	}
	if (mips > 1u) base += base / 3ull;
	return (base > 0x7FFFFFFFull) ? 0x7FFFFFFFu : static_cast<uint32_t>((std::max)(base, 64ull));
}

bool SameTex2DKey(const ProxyD3D11Device9::Tex2DPoolKey &a, const ProxyD3D11Device9::Tex2DPoolKey &b)
{
	return a.w == b.w && a.h == b.h && a.mips == b.mips && a.texFmt == b.texFmt &&
	       a.srvFmt == b.srvFmt && a.bindFlags == b.bindFlags && a.miscFlags == b.miscFlags &&
	       a.hasMip0 == b.hasMip0;
}

} // namespace

bool ProxyD3D11Device9::AcquirePooledTex(const Tex2DPoolKey &key, ID3D11Texture2D *&outTex,
                                         ID3D11ShaderResourceView *&outSrv, ID3D11ShaderResourceView *&outSrvMip0)
{
	outTex = nullptr; outSrv = nullptr; outSrvMip0 = nullptr;
	const uint64_t curFrame = m_frameId.load(std::memory_order_relaxed);
	AcquireSRWLockExclusive(&m_texPoolLock);
	for (size_t i = 0; i < m_tex2dPool.size(); ++i) {
		const auto &e = m_tex2dPool[i];
		if (e.retireFrame <= curFrame && SameTex2DKey(e.key, key)) {
			outTex     = e.tex;
			outSrv     = e.srv;
			outSrvMip0 = e.srvMip0;
			m_texPoolBytes = (m_texPoolBytes >= e.estBytes) ? (m_texPoolBytes - e.estBytes) : 0;
			m_tex2dPool[i] = m_tex2dPool.back();
			m_tex2dPool.pop_back();
			ReleaseSRWLockExclusive(&m_texPoolLock);
			return true;
		}
	}
	ReleaseSRWLockExclusive(&m_texPoolLock);
	return false;
}

void ProxyD3D11Device9::UpdateTex2DPoolBudget(uint32_t freeVaMb)
{
	const uint64_t budget = ComputeTex2DPoolMaxBytes(m_presenter.AdapterVramMb(), freeVaMb,
	                                                 kLowVaCritThresholdMB, kLowVaSoftThresholdMB);
	m_texPoolBudgetBytes.store(budget, std::memory_order_relaxed);
	if (budget == 0ull) {
		ClearTex2DPool();
		return;
	}
	for (;;) {
		Tex2DPoolEntry evicted[16];
		size_t evictCount = 0;
		AcquireSRWLockExclusive(&m_texPoolLock);
		while (!m_tex2dPool.empty() && evictCount < _countof(evicted) && m_texPoolBytes > budget) {
			size_t best = 0;
			for (size_t i = 1; i < m_tex2dPool.size(); ++i)
				if (m_tex2dPool[i].retireFrame < m_tex2dPool[best].retireFrame) best = i;
			evicted[evictCount++] = m_tex2dPool[best];
			m_texPoolBytes = (m_texPoolBytes >= m_tex2dPool[best].estBytes) ? (m_texPoolBytes - m_tex2dPool[best].estBytes) : 0;
			m_tex2dPool[best] = m_tex2dPool.back();
			m_tex2dPool.pop_back();
		}
		const bool done = m_tex2dPool.empty() || m_texPoolBytes <= budget;
		ReleaseSRWLockExclusive(&m_texPoolLock);
		for (size_t i = 0; i < evictCount; ++i) {
			DeferRelease(evicted[i].srvMip0);
			DeferRelease(evicted[i].srv);
			DeferRelease(evicted[i].tex);
		}
		if (done || evictCount == 0) break;
	}
}

void ProxyD3D11Device9::RecyclePooledTex(const Tex2DPoolKey &key, ID3D11Texture2D *tex,
                                         ID3D11ShaderResourceView *srv, ID3D11ShaderResourceView *srvMip0)
{
	const uint32_t est = EstimateTex2DBytes(key.w, key.h, key.mips, key.texFmt);
	const uint64_t maxBytes = m_texPoolBudgetBytes.load(std::memory_order_relaxed);
	if (!tex || !srv || !m_presenter.Device() || maxBytes == 0ull || est > maxBytes || est > 4u * 1024u * 1024u) {
		DeferRelease(srvMip0);
		DeferRelease(srv);
		DeferRelease(tex);
		return;
	}
	const uint64_t retire = m_frameId.load(std::memory_order_relaxed) + 5ull;
	Tex2DPoolEntry evicted[16];
	size_t evictCount = 0;
	for (;;) {
		evictCount = 0;
		bool inserted = false;
		AcquireSRWLockExclusive(&m_texPoolLock);
		while (!m_tex2dPool.empty() && evictCount < _countof(evicted) &&
		       (m_tex2dPool.size() >= kTex2DPoolMaxEntries || m_texPoolBytes + est > maxBytes)) {
			// Evict oldest-retire entry (lowest retireFrame).
			size_t best = 0;
			for (size_t i = 1; i < m_tex2dPool.size(); ++i) {
				if (m_tex2dPool[i].retireFrame < m_tex2dPool[best].retireFrame) best = i;
			}
			evicted[evictCount++] = m_tex2dPool[best];
			m_texPoolBytes = (m_texPoolBytes >= m_tex2dPool[best].estBytes) ? (m_texPoolBytes - m_tex2dPool[best].estBytes) : 0;
			m_tex2dPool[best] = m_tex2dPool.back();
			m_tex2dPool.pop_back();
		}
		if (m_tex2dPool.empty() ||
		    (m_tex2dPool.size() < kTex2DPoolMaxEntries && m_texPoolBytes + est <= maxBytes)) {
			m_tex2dPool.push_back({ key, tex, srv, srvMip0, retire, est });
			m_texPoolBytes += est;
			inserted = true;
		}
		ReleaseSRWLockExclusive(&m_texPoolLock);
		for (size_t i = 0; i < evictCount; ++i) {
			DeferRelease(evicted[i].srvMip0);
			DeferRelease(evicted[i].srv);
			DeferRelease(evicted[i].tex);
		}
		if (inserted) break;
	}
}

void ProxyD3D11Device9::TrimRetiredTextures()
{
	// Each entry owns up to three references. Leave room in the 64-release budget for normal traffic.
	Tex2DPoolEntry retired[16];
	size_t count = 0;
	AcquireSRWLockExclusive(&m_texPoolLock);
	size_t i = 0;
	while (i < m_tex2dPool.size() && count < _countof(retired)) {
		if (m_tex2dPool[i].retireFrame > m_trimTexThrough) {
			++i;
			continue;
		}
		retired[count++] = m_tex2dPool[i];
		m_texPoolBytes -= m_tex2dPool[i].estBytes;
		m_tex2dPool[i] = m_tex2dPool.back();
		m_tex2dPool.pop_back();
	}
	if (i == m_tex2dPool.size()) m_trimTexThrough = 0;
	ReleaseSRWLockExclusive(&m_texPoolLock);
	for (size_t j = 0; j < count; ++j) {
		DeferRelease(retired[j].srvMip0);
		DeferRelease(retired[j].srv);
		DeferRelease(retired[j].tex);
	}
}

void ProxyD3D11Device9::ClearTex2DPool()
{
	std::vector<Tex2DPoolEntry> local;
	AcquireSRWLockExclusive(&m_texPoolLock);
	local.swap(m_tex2dPool);
	m_texPoolBytes = 0;
	ReleaseSRWLockExclusive(&m_texPoolLock);
	for (const auto &e : local) {
		if (e.srvMip0) e.srvMip0->Release();
		if (e.srv)     e.srv->Release();
		if (e.tex)     e.tex->Release();
	}
	RawByteBufTrim();
}

ID3D11RenderTargetView *D11Surface9::EnsureRtv()
{
	if (!m_rtv && m_dev && m_tex)
		m_rtv = m_dev->CreateLevelRtv(m_tex, m_desc.Format, m_subresource);
	return m_rtv;
}

bool D11Surface9::EnsureCpuBuf(bool zeroInit)
{
	const uint32_t pitch = CalcMipRowPitch(m_desc.Format, m_desc.Width);
	const uint32_t size  = CalcMipSliceSize(m_desc.Format, m_desc.Width, m_desc.Height);
	if (m_cpuBuf.size() != size && !m_cpuBuf.allocate(size, zeroInit)) return false;
	m_cpuPitch = static_cast<int>(pitch);
	return !m_cpuBuf.empty();
}

bool D11Surface9::TryTrimCpuBufIfTransient(bool forceDrop)
{
	// Never free m_cpuBuf while LockRect has handed out pBits to a caller (prevents UAF on Amazing/mod readbacks).
	if (IsLocked() || (!forceDrop && HasInflightUploads())) {
		m_trimQueued = true;
		return false;
	}
	m_trimQueued = false;
	if ((m_desc.Usage & D3DUSAGE_DYNAMIC) == 0 && !m_isMainBB && !m_keepCpuBuf) {
		if (m_uploadedOnce && !m_gpuWritten && !m_cpuBuf.empty() && (m_ownerTex || m_ownerCube) && TextureBackupEnabled())
			StoreTextureBackup(m_backup, m_cpuBuf.data(), m_cpuBuf.size());
		m_cpuBuf.clear();
	}
	return true;
}

HRESULT STDMETHODCALLTYPE D11Surface9::LockRect(D3DLOCKED_RECT *pLockedRect, CONST RECT *pRect, DWORD Flags)
{
	if (!pLockedRect) return D3DERR_INVALIDCALL;
	// pBits must stay inside the buffer. Empty and oversized rects still pass: Windows XP took them and old mods rely on it.
	if (pRect && (pRect->left < 0 || pRect->top < 0 || static_cast<uint32_t>(pRect->left) >= m_desc.Width ||
	              static_cast<uint32_t>(pRect->top) >= m_desc.Height)) {
		*pLockedRect = {};
		return D3DERR_INVALIDCALL;
	}
	const bool isReadOnly         = (Flags & D3DLOCK_READONLY) != 0;
	const bool isFullRect         = !pRect || (pRect->left == 0 && pRect->top == 0 &&
	                                           static_cast<uint32_t>(pRect->right) == m_desc.Width &&
	                                           static_cast<uint32_t>(pRect->bottom) == m_desc.Height);
	const bool isDiscard          = ((Flags & D3DLOCK_DISCARD) != 0) && isFullRect;
	const bool wasEmpty           = m_cpuBuf.empty();
	const bool isBcFmt            = IsBlockCompressedD3D9Format(m_desc.Format);
	const bool singleLvlRgba      = !isBcFmt && m_desc.Pool == D3DPOOL_MANAGED &&
	                                m_desc.Format == D3DFMT_A8R8G8B8 && (!m_ownerTex || m_ownerTex->Levels() <= 1u);
	const bool needEvictedRestore = wasEmpty && m_uploadedOnce && !isDiscard &&
	                                (!isFullRect || isReadOnly || singleLvlRgba);
	const bool replace = isDiscard && !isReadOnly && !m_isMainBB && (m_desc.Usage & D3DUSAGE_DYNAMIC);
	const bool willReadback = !replace && (m_isMainBB || m_gpuWritten || needEvictedRestore) && m_dev && m_tex;
	const int64_t readStart = willReadback && isReadOnly ? StartDebugTimer() : 0;
	const TextureReadScope read{readStart, reinterpret_cast<uintptr_t>(_ReturnAddress()),
	                            readStart ? m_dev->CurrentFrameId() : 0, m_desc.Width, m_desc.Height,
	                            static_cast<uint32_t>(m_desc.Pool), m_gpuWritten, m_pooledShadow};
	if (willReadback && HasInflightUploads())
		m_dev->DrainStaticTexUploads();
	// Skip pointless 1-8 MB memset(0) when ReadbackSurfaceToCpu or a full-rect write is about to overwrite the entire CPU buffer.
	const bool wantZero = !willReadback && (!isFullRect || isReadOnly);
	bool ready = EnsureCpuBuf(wantZero);
	if (!ready && m_dev)
		ready = m_dev->ReclaimSurfaceCpuWriteAccess(this, /*needNewAlloc=*/true, wantZero);
	// Read-only GPU copies detach at successful completion. Full dynamic discards need no old pixels.
	if (ready && !isReadOnly && !m_cpuBuf.ensureWritable(!replace)) {
		// The upload owns its snapshot. Only wait on a CPU write when detaching it failed.
		ready = false;
		if (m_dev) {
			if (!willReadback && HasInflightUploads()) {
				m_dev->DrainStaticTexUploads();
				ready = m_cpuBuf.ensureWritable(!replace);
			}
			// SubmitTextureUpload retains SharedBlock in m_curCmd/m_offscreenCmd without HasInflightUploads();
			// draining the presenter and flushing pending command uploads drops refs to 1 with zero allocation (#170).
			if (!ready) {
				m_dev->ReclaimSurfaceCpuWriteAccess(this, /*needNewAlloc=*/false, false);
				ready = m_cpuBuf.ensureWritable(!replace);
			}
		}
	}
	if (!ready) {
		*pLockedRect = {};
		return D3DERR_OUTOFVIDEOMEMORY;
	}

	if (willReadback) {
		const char *rbTag = isReadOnly ? "LockRect(RO)" : ((m_gpuWritten || m_isMainBB) ? "LockRect(RW)" : "LockRect(Restore)");
		// Only fold copies whose CPU snapshot would already be kept after unlocking.
		const bool readShadow = isReadOnly && HasReadShadow() && m_cpuBuf.size() <= 4u * 1024u * 1024u;
		if (!m_dev->ReadbackSurfaceToCpu(this, rbTag, false, nullptr, readShadow)) {
			// A failed restore must still look evicted so the next lock retries the GPU copy.
			if (wasEmpty) m_cpuBuf.clear();
			*pLockedRect = {};
			return E_FAIL;
		}
		if (!m_isMainBB) {
			m_gpuWritten = false;
			if ((isReadOnly || needEvictedRestore) && m_cpuBuf.size() <= 4u * 1024u * 1024u)
				m_keepCpuBuf = true;
		}
	}

	m_lockReadOnly = isReadOnly;
	m_lockDiscard  = isDiscard;
	if (m_lockDiscard) m_hasPartialLock = false;
	m_hasLockRect  = !isFullRect;
	if (pRect) m_lockRect = *pRect;
	if (!isFullRect) m_hasPartialLock = true;
	// Large single-level A8R8G8B8 MANAGED surfaces (e.g. Amazing/CEF 2560x1440 UI) are updated repeatedly;
	// keeping the CPU backing avoids evicting after lock #1 and triggering 14 MB LockRect(Restore) churn (#170).
	if (!isFullRect || m_uploadedOnce || (singleLvlRgba && m_cpuBuf.size() >= 256u * 1024u))
		m_keepCpuBuf = true; // Sub-rect / repeated updaters (CEF, ID3DXFont, AmazingPainter) retain CPU backing without GPU readback.

	pLockedRect->Pitch = m_cpuPitch;
	if (!pRect) {
		pLockedRect->pBits = m_cpuBuf.data();
		m_locked.fetch_add(1u, std::memory_order_acq_rel);
		return D3D_OK;
	}
	const uint32_t baseW = m_ownerTex ? m_ownerTex->Width() : m_desc.Width;
	const uint32_t baseH = m_ownerTex ? m_ownerTex->Height() : m_desc.Height;
	const FormatInfo fi = GetFormatInfo(m_desc.Format, false, baseW, baseH);
	if (fi.isBlockCompressed || IsBlockCompressedD3D9Format(m_desc.Format)) {
		const uint32_t bx = static_cast<uint32_t>(pRect->left) / 4u;
		const uint32_t by = static_cast<uint32_t>(pRect->top) / 4u;
		pLockedRect->pBits = m_cpuBuf.data() + static_cast<size_t>(by) * m_cpuPitch + bx * fi.bytesPerPixel;
	} else {
		pLockedRect->pBits = m_cpuBuf.data() + static_cast<size_t>(pRect->top) * m_cpuPitch +
		                     static_cast<size_t>(pRect->left) * fi.bytesPerPixel;
	}
	m_locked.fetch_add(1u, std::memory_order_acq_rel);
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE D11Surface9::UnlockRect()
{
	if (m_locked.load(std::memory_order_acquire) > 0u)
		m_locked.fetch_sub(1u, std::memory_order_acq_rel);
	// D3DPOOL_SYSTEMMEM read-shadows have no real D3D9 GPU backing: retire the pooled shadow instead of
	// uploading CPU pixels back to GPU when a caller locks with Flags == 0 (e.g. Amazing 496x94 plates).
	if (HasReadShadow() && !m_lockReadOnly)
		RetireReadShadow();
	if (m_lockReadOnly || !m_dev || !m_tex) {
		m_lockReadOnly = false;
		if (m_tex && (m_desc.Usage & D3DUSAGE_DYNAMIC) == 0 && !m_isMainBB && !m_keepCpuBuf) {
			if (!HasInflightUploads()) m_cpuBuf.clear();
			else if (!m_trimQueued && m_dev) { m_trimQueued = true; m_dev->DeferTrimCpuBuf(this, static_cast<uint32_t>(m_cpuBuf.size())); }
		}
		return D3D_OK;
	}
	const uint32_t baseW = m_ownerTex ? m_ownerTex->Width() : m_desc.Width;
	const uint32_t baseH = m_ownerTex ? m_ownerTex->Height() : m_desc.Height;
	const FormatInfo fi = GetFormatInfo(m_desc.Format, false, baseW, baseH);
	const bool isBcFmt  = fi.isBlockCompressed || IsBlockCompressedD3D9Format(m_desc.Format);
	uint32_t x = 0, y = 0, w = m_desc.Width, h = m_desc.Height;
	if (!m_uploadedOnce && m_needsFullInit && m_hasLockRect && !isBcFmt)
		m_hasLockRect = false; // First upload to recycled VRAM texture must overwrite stale pixels outside pRect.
	if (m_hasLockRect && !isBcFmt) {
		x = static_cast<uint32_t>((std::max)(0L, m_lockRect.left));
		y = static_cast<uint32_t>((std::max)(0L, m_lockRect.top));
		const uint32_t rx = static_cast<uint32_t>((std::min)(static_cast<LONG>(m_desc.Width), m_lockRect.right));
		const uint32_t ry = static_cast<uint32_t>((std::min)(static_cast<LONG>(m_desc.Height), m_lockRect.bottom));
		if (rx <= x || ry <= y) {
			m_hasLockRect = false;
			return D3D_OK;
		}
		w = rx - x;
		h = ry - y;
	}

	LARGE_INTEGER tu0{}, tu1{};
	QueryPerformanceCounter(&tu0);
	bool recorded = false;
	if (m_needsCpuConv) {
		const uint8_t *src = m_cpuBuf.data() + static_cast<size_t>(y) * m_cpuPitch +
		                     static_cast<size_t>(x) * fi.bytesPerPixel;
		recorded = m_dev->RecordUploadTex2DConverted(this, m_tex, m_subresource, m_desc.Format, x, y, w, h, src, m_cpuPitch);
	} else if (m_hasLockRect && !fi.isBlockCompressed && (x != 0 || w != m_desc.Width)) {
		const uint32_t rowBytes = w * fi.bytesPerPixel;
		const uint8_t *src = m_cpuBuf.data() + static_cast<size_t>(y) * m_cpuPitch +
		                     static_cast<size_t>(x) * fi.bytesPerPixel;
		recorded = m_dev->RecordUploadTex2DRows(this, m_tex, m_subresource, x, y, w, h, src, m_cpuPitch, rowBytes);
	} else {
		const uint8_t *src = fi.isBlockCompressed
			? m_cpuBuf.data()
			: (m_cpuBuf.data() + static_cast<size_t>(y) * m_cpuPitch);
		recorded = m_dev->RecordUploadTex2D(this, m_tex, m_subresource, x, y, w, h, src,
		                         static_cast<uint32_t>(m_cpuPitch), fi.isBlockCompressed);
	}
	QueryPerformanceCounter(&tu1);
	Diag().simTexUpQpc += static_cast<uint64_t>(tu1.QuadPart - tu0.QuadPart);
	if (!recorded) return E_OUTOFMEMORY;
	m_gpuWritten    = false;
	m_uploadedOnce  = true;
	m_needsFullInit = false;
	if (m_ownerTex) {
		m_ownerTex->MarkMipUploaded(m_subresource);
		if (m_subresource == 0 && m_ownerTex->HasAutoGenMips() && m_ownerTex->FullSrv()) {
			m_dev->RecordGenerateMips(m_ownerTex, m_ownerTex->FullSrv());
			m_ownerTex->MarkAllMipsUploaded();
		}
	}
	// Release persistent CPU staging buffer on large/compressed one-shot textures to save 32-bit VA;
	// keep <= 256 KB uncompressed top-level managed textures (e.g. 256x256 ID3DXFont glyph atlases)
	// so sub-rect glyph uploads never trigger mid-frame GPU readback stalls.
	const bool keepManagedSmall = !fi.isBlockCompressed &&
		((m_cpuBuf.size() <= 64u * 1024u) ||
		 (m_desc.Pool == D3DPOOL_MANAGED && m_subresource == 0 && m_cpuBuf.size() <= 256u * 1024u));
	if ((m_desc.Usage & D3DUSAGE_DYNAMIC) == 0 && !m_isMainBB && !m_keepCpuBuf && !keepManagedSmall) {
		if (!m_trimQueued && m_dev) {
			m_trimQueued = true;
			m_dev->DeferTrimCpuBuf(this, static_cast<uint32_t>(m_cpuBuf.size()));
		}
	}
	m_hasLockRect = false;
	return D3D_OK;
}

static bool IsGdiFormat(D3DFORMAT fmt)
{
	switch (fmt) {
	case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8: case D3DFMT_X8B8G8R8: case D3DFMT_R8G8B8:
	case D3DFMT_R5G6B5: case D3DFMT_X1R5G5B5: case D3DFMT_A1R5G5B5:
		return true;
	default:
		return false;
	}
}

HRESULT D11Surface9::ColorFillCpu(const RECT *rect, D3DCOLOR color)
{
	if (m_tex || m_desc.Pool != D3DPOOL_DEFAULT) return D3DERR_INVALIDCALL;
	const D3DFORMAT fmt = m_desc.Format;
	uint8_t pixel[4]{};
	if (fmt == D3DFMT_X8B8G8R8 || fmt == D3DFMT_A8B8G8R8) {
		const D3DCOLOR swapped = (color & 0xff00ff00u) | ((color >> 16u) & 0xffu) | ((color & 0xffu) << 16u);
		memcpy(pixel, &swapped, sizeof(swapped));
	} else if (IsGdiFormat(fmt) || fmt == D3DFMT_A4R4G4B4 || fmt == D3DFMT_X4R4G4B4) {
		ConvertFromBgra8(fmt, reinterpret_cast<const uint8_t *>(&color), 4, pixel, 4, 1u, 1u);
	} else {
		return D3DERR_INVALIDCALL;
	}
	const LONG w = static_cast<LONG>(m_desc.Width), h = static_cast<LONG>(m_desc.Height);
	const RECT r = rect ? RECT{ (std::max)(0L, rect->left), (std::max)(0L, rect->top),
	                            (std::min)(w, rect->right), (std::min)(h, rect->bottom) }
	                    : RECT{ 0, 0, w, h };
	if (r.right <= r.left || r.bottom <= r.top) return D3D_OK;
	D3DLOCKED_RECT lr{};
	const HRESULT hr = LockRect(&lr, &r, 0);
	if (FAILED(hr)) return hr;
	const size_t bpp = GetFormatInfo(fmt, false).bytesPerPixel;
	auto *first = static_cast<uint8_t *>(lr.pBits);
	const auto width = static_cast<size_t>(r.right - r.left);
	if (!first || bpp == 0u || bpp > sizeof(pixel) || lr.Pitch <= 0 || width > static_cast<size_t>(lr.Pitch) / bpp) {
		UnlockRect();
		return D3DERR_INVALIDCALL;
	}
	const size_t rowBytes = width * bpp;
	for (size_t x = 0; x < rowBytes; x += bpp) memcpy(first + x, pixel, bpp);
	for (LONG y = 1; y < r.bottom - r.top; ++y)
		memcpy(first + static_cast<size_t>(y) * lr.Pitch, first, rowBytes);
	return UnlockRect();
}

HRESULT STDMETHODCALLTYPE D11Surface9::GetDC(HDC *phdc)
{
	if (!phdc) return D3DERR_INVALIDCALL;
	*phdc = nullptr;
	if (m_tex && m_desc.Format == D3DFMT_L16) return D3DERR_INVALIDCALL; // GDI has no 16-bit gray, as in D3D9.
	if (FAILED(EnsureSurfaceDc(m_dc, m_dcBmp, m_dcBits, m_desc.Width, m_desc.Height))) return E_FAIL;
	// Preserve existing surface pixels into the GDI DIB before returning HDC.
	const bool plain = !m_tex && IsGdiFormat(m_desc.Format);
	if (plain && !EnsureCpuBuf(true)) return E_OUTOFMEMORY;
	if (plain || ((m_gpuWritten || m_uploadedOnce) && m_dev && m_tex)) {
		if (!plain && HasInflightUploads()) m_dev->DrainStaticTexUploads();
		if (!plain && (m_gpuWritten || m_cpuBuf.empty()) && !m_dev->ReadbackSurfaceToCpu(this, "GetDC"))
			return E_FAIL;
		if (!m_cpuBuf.empty()) {
			if (IsXrgbFormat(m_desc.Format)) {
				auto *dst = static_cast<uint8_t *>(m_dcBits);
				const size_t dstPitch = static_cast<size_t>(m_desc.Width) * 4u;
				for (uint32_t y = 0; y < m_desc.Height; ++y)
					TransferXrgbGdiRow(dst + y * dstPitch, m_cpuBuf.data() + y * static_cast<size_t>(m_cpuPitch),
					                   m_desc.Width, m_desc.Format == D3DFMT_X8B8G8R8);
			} else if (m_needsCpuConv || plain) {
				ConvertToBgra8(m_desc.Format, m_cpuBuf.data(), m_cpuPitch,
				               static_cast<uint8_t *>(m_dcBits), static_cast<int>(m_desc.Width * 4u),
				               m_desc.Width, m_desc.Height);
			} else if (m_cpuPitch >= static_cast<int>(m_desc.Width * 4u)) {
				for (uint32_t y = 0; y < m_desc.Height; ++y) {
					memcpy(static_cast<uint8_t *>(m_dcBits) + static_cast<size_t>(y) * m_desc.Width * 4u,
					       m_cpuBuf.data() + static_cast<size_t>(y) * m_cpuPitch, m_desc.Width * 4u);
				}
			}
		}
	}
	*phdc = m_dc;
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE D11Surface9::ReleaseDC(HDC hdc)
{
	if (!hdc || hdc != m_dc || !m_dcBits)
		return D3D_OK;
	if (!m_tex && IsGdiFormat(m_desc.Format)) {
		if (!EnsureCpuBuf(true) || !m_cpuBuf.ensureWritable(true)) return E_OUTOFMEMORY;
		GdiFlush();
		const auto *src = static_cast<const uint8_t *>(m_dcBits);
		const uint32_t srcPitch = m_desc.Width * 4u;
		if (IsXrgbFormat(m_desc.Format)) {
			for (uint32_t y = 0; y < m_desc.Height; ++y)
				TransferXrgbGdiRow(m_cpuBuf.data() + static_cast<size_t>(y) * m_cpuPitch, src + static_cast<size_t>(y) * srcPitch,
				                   m_desc.Width, m_desc.Format == D3DFMT_X8B8G8R8);
		} else {
			ConvertFromBgra8(m_desc.Format, src, static_cast<int>(srcPitch), m_cpuBuf.data(), m_cpuPitch, m_desc.Width, m_desc.Height);
		}
		m_keepCpuBuf = true; // This is the only copy of the pixels.
		return D3D_OK;
	}
	if (!m_dev || !m_tex)
		return D3D_OK;
	// Win32 GDI clears the alpha byte of 32bpp DIBs to 0; force opaque alpha for X*/opaque formats.
	const bool forceOpaque = (m_desc.Format == D3DFMT_R5G6B5   || m_desc.Format == D3DFMT_X1R5G5B5 ||
	                          m_desc.Format == D3DFMT_X4R4G4B4 || m_desc.Format == D3DFMT_R8G8B8);
	if (IsXrgbFormat(m_desc.Format)) {
		auto *px = static_cast<uint8_t *>(m_dcBits);
		TransferXrgbGdiRow(px, px, m_desc.Width * m_desc.Height, m_desc.Format == D3DFMT_X8B8G8R8);
	} else if (forceOpaque) {
		auto *px = static_cast<uint8_t *>(m_dcBits);
		const size_t n = static_cast<size_t>(m_desc.Width) * m_desc.Height;
		for (size_t i = 0; i < n; ++i) px[i * 4 + 3] = 255u;
	}
	if (!m_dev->RecordUploadTex2D(this, m_tex, m_subresource, 0, 0, m_desc.Width, m_desc.Height,
	                         m_dcBits, m_desc.Width * 4u, false)) {
		// A retry reuses the same DIB, whose pixels must still be in GDI channel order.
		if (m_desc.Format == D3DFMT_X8B8G8R8) {
			auto *px = static_cast<uint8_t *>(m_dcBits);
			TransferXrgbGdiRow(px, px, m_desc.Width * m_desc.Height, true);
		}
		return E_OUTOFMEMORY;
	}
	// Drop any older CPU shadow so a subsequent LockRect reads back the GDI-drawn pixels cleanly.
	if (HasInflightUploads() && m_dev) m_dev->DrainStaticTexUploads();
	m_cpuBuf.clear();
	m_gpuWritten    = false;
	m_uploadedOnce  = true;
	m_needsFullInit = false;
	if (m_ownerTex) {
		m_ownerTex->MarkMipUploaded(m_subresource);
		if (m_subresource == 0 && m_ownerTex->HasAutoGenMips() && m_ownerTex->FullSrv()) {
			m_dev->RecordGenerateMips(m_ownerTex, m_ownerTex->FullSrv());
			m_ownerTex->MarkAllMipsUploaded();
		}
	}
	return D3D_OK;
}

// -----------------------------------------------------------------------------
// D11Texture9
// -----------------------------------------------------------------------------

const void *D11Texture9::s_vtbl = nullptr;

D11Texture9::D11Texture9(ProxyD3D11Device9 *dev, ID3D11Texture2D *tex, ID3D11ShaderResourceView *srv,
                         UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, bool needsCpuConv,
                         ID3D11ShaderResourceView *srvMip0, bool autoGenMips, bool canGenMips)
	: m_dev(dev), m_tex(tex), m_srv(srv), m_srvMip0(srvMip0), m_w(w), m_h(h), m_levels(levels),
	  m_usage(usage), m_fmt(fmt), m_pool(pool), m_autoGenMips(autoGenMips), m_canGenMips(canGenMips),
	  m_uniqueId(g_nextTexUniqueId.fetch_add(1ull, std::memory_order_relaxed))
{
	if (!s_vtbl) s_vtbl = *reinterpret_cast<const void * const *>(this);
	UpdateValidMipCount();
	if (m_dev) { m_dev->AddRef(); m_dev->RegisterLiveTexture(this); }
	if (m_tex) m_tex->AddRef();
	if (m_srv) m_srv->AddRef();
	if (m_srvMip0) m_srvMip0->AddRef();

	m_isDepth = ((usage & D3DUSAGE_DEPTHSTENCIL) != 0) || GetFormatInfo(fmt, false).isDepth;
	m_surfs.resize(levels, nullptr);
	for (UINT lvl = 0; lvl < levels; ++lvl) {
		D3DSURFACE_DESC sd{};
		sd.Format = fmt;
		sd.Type   = D3DRTYPE_SURFACE;
		sd.Usage  = usage;
		sd.Pool   = pool;
		sd.Width  = (std::max)(1u, w >> lvl);
		sd.Height = (std::max)(1u, h >> lvl);

		ID3D11RenderTargetView *rtv = nullptr;
		ID3D11DepthStencilView *dsv = nullptr;
		if ((usage & D3DUSAGE_RENDERTARGET) && m_dev && m_tex)
			rtv = m_dev->CreateLevelRtv(m_tex, fmt, lvl);
		else if (m_isDepth && m_dev && m_tex)
			dsv = m_dev->CreateLevelDsv(m_tex, fmt, lvl, false);

		auto *s = new D11Surface9(m_dev, static_cast<IDirect3DTexture9 *>(this), m_tex,
		                          rtv, dsv, m_srv, lvl, sd, needsCpuConv);
		s->SetOwnerTex(this);
		if (rtv) rtv->Release();
		if (dsv) dsv->Release();
		m_surfs[lvl] = s;
	}
}

void D11Texture9::DropWorldMips(bool immediate)
{
	if (!m_worldMips.srv) return;
	s_worldMipBytes.fetch_sub(WorldMipBytes(), std::memory_order_relaxed);
	if (!immediate && m_dev) m_dev->DeferRelease(m_worldMips.srv); else m_worldMips.srv->Release();
	m_worldMips = {};
}

D11Texture9::~D11Texture9()
{
	DropWorldMips();
	delete m_privData;
	m_privData = nullptr;
	for (D11Surface9 *s : m_surfs)
		delete s;
	m_surfs.clear();
	if (m_dev) {
		m_dev->UnregisterLiveTexture(this);
		m_dev->RecordRetainedEvictTex(m_uniqueId);
		if (m_poolable && m_tex && m_srv) {
			ProxyD3D11Device9::Tex2DPoolKey pk{ m_w, m_h, m_levels, m_dxgiTexFmt, m_dxgiSrvFmt,
			                                    m_bindFlags, m_miscFlags, m_srvMip0 != nullptr };
			m_dev->RecyclePooledTex(pk, m_tex, m_srv, m_srvMip0);
			m_tex = nullptr; m_srv = nullptr; m_srvMip0 = nullptr;
		} else {
			m_dev->DeferRelease(m_srvMip0);
			m_dev->DeferRelease(m_srv);
			m_dev->DeferRelease(m_tex);
		}
		m_dev->Release();
	} else {
		if (m_srvMip0) m_srvMip0->Release();
		if (m_srv) m_srv->Release();
		if (m_tex) m_tex->Release();
	}
}

HRESULT STDMETHODCALLTYPE D11Texture9::QueryInterface(REFIID riid, void **ppv)
{
	if (!ppv) return E_POINTER;
	if (riid == IID_IUnknown || riid == IID_IDirect3DResource9 ||
	    riid == IID_IDirect3DBaseTexture9 || riid == IID_IDirect3DTexture9) {
		*ppv = static_cast<IDirect3DTexture9 *>(this);
		AddRef();
		return S_OK;
	}
	*ppv = nullptr;
	return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D11Texture9::AddRef() { return m_refs.AddRefPublic(); }
ULONG STDMETHODCALLTYPE D11Texture9::Release()
{
	bool del = false;
	const ULONG r = m_refs.ReleasePublic(del);
	if (del) delete this;
	return r;
}
void D11Texture9::AddRefPrivate()  { m_refs.AddRefPrivate(); }
void D11Texture9::ReleasePrivate() { if (m_refs.ReleasePrivate()) delete this; }

HRESULT STDMETHODCALLTYPE D11Texture9::GetDevice(IDirect3DDevice9 **pp)
{
	if (!pp) return D3DERR_INVALIDCALL;
	*pp = m_dev;
	if (m_dev) m_dev->AddRef();
	return D3D_OK;
}

void D11Texture9::GenerateMipSubLevels()
{
	if (m_dev && m_srv && m_autoGenMips) {
		m_dev->RecordGenerateMips(this, m_srv);
		MarkAllMipsUploaded();
	}
}

HRESULT STDMETHODCALLTYPE D11Texture9::GetLevelDesc(UINT Level, D3DSURFACE_DESC *pDesc)
{
	if (Level >= m_surfs.size() || !pDesc) return D3DERR_INVALIDCALL;
	return m_surfs[Level]->GetDesc(pDesc);
}

HRESULT STDMETHODCALLTYPE D11Texture9::GetSurfaceLevel(UINT Level, IDirect3DSurface9 **pp)
{
	if (Level >= m_surfs.size() || !pp) return D3DERR_INVALIDCALL;
	*pp = m_surfs[Level];
	m_surfs[Level]->AddRef();
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE D11Texture9::LockRect(UINT Level, D3DLOCKED_RECT *pLockedRect, CONST RECT *pRect, DWORD Flags)
{
	if (Level >= m_surfs.size()) return D3DERR_INVALIDCALL;
	return m_surfs[Level]->LockRect(pLockedRect, pRect, Flags);
}

HRESULT STDMETHODCALLTYPE D11Texture9::UnlockRect(UINT Level)
{
	if (Level >= m_surfs.size()) return D3DERR_INVALIDCALL;
	return m_surfs[Level]->UnlockRect();
}

static bool RestoreFromCpu(ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, UINT sub, D11Surface9 &s,
                           const FormatInfo &fi, std::vector<uint8_t> &convTmp)
{
	RawByteBuf saved;
	const uint8_t *src = s.CpuBuf().data();
	if (s.CpuBuf().empty()) {
		if (!s.Backup().Valid() || !saved.allocate(s.Backup().size, false) ||
		    !LoadTextureBackup(s.Backup(), saved.data(), saved.size())) return false;
		src = saved.data();
	}
	UINT pitch = static_cast<UINT>(s.CpuPitch());
	if (!fi.isBlockCompressed && s.NeedsCpuConv()) {
		const UINT w = s.Desc().Width, h = s.Desc().Height;
		const UINT rowBytes = w * UploadTexelBytes(s.Desc().Format);
		convTmp.resize(static_cast<size_t>(rowBytes) * h);
		ConvertForUpload(s.Desc().Format, src, s.CpuPitch(), convTmp.data(), static_cast<int>(rowBytes), w, h);
		src = convTmp.data();
		pitch = rowBytes;
	}
	ctx->UpdateSubresource(tex, sub, nullptr, src, pitch, 0u);
	return true;
}

bool D11Texture9::RebuildForNewDevice(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
	if (m_srvMip0) m_wantSrvMip0 = true;
	const bool hadSrvMip0 = m_wantSrvMip0;
	DropWorldMips(/*immediate=*/true);
	for (D11Surface9 *s : m_surfs)
		if (s) s->ResetDeviceViews(nullptr, nullptr, nullptr, nullptr);
	if (m_srvMip0) { m_srvMip0->Release(); m_srvMip0 = nullptr; }
	if (m_srv)     { m_srv->Release();     m_srv     = nullptr; }
	if (m_tex)     { m_tex->Release();     m_tex     = nullptr; }
	m_poolable = false;
	if (!dev) return false;
	const bool isRT = (m_usage & D3DUSAGE_RENDERTARGET) != 0;
	const FormatInfo fi = GetFormatInfo(m_fmt, isRT, m_w, m_h);
	D3D11_TEXTURE2D_DESC td{};
	td.Width      = (std::max)(1u, m_w);
	td.Height     = (std::max)(1u, m_h);
	td.MipLevels  = (std::max)(1u, m_levels);
	td.ArraySize  = 1u;
	td.Format     = fi.texFmt;
	td.SampleDesc = { 1u, 0u };
	td.Usage      = D3D11_USAGE_DEFAULT;
	td.BindFlags  = D3D11_BIND_SHADER_RESOURCE;
	if (m_isDepth || fi.isDepth) td.BindFlags |= D3D11_BIND_DEPTH_STENCIL;
	else if (isRT || m_canGenMips) td.BindFlags |= D3D11_BIND_RENDER_TARGET;
	if (m_canGenMips) td.MiscFlags |= D3D11_RESOURCE_MISC_GENERATE_MIPS;

	ID3D11Texture2D *newTex = nullptr;
	if (FAILED(dev->CreateTexture2D(&td, nullptr, &newTex)) || !newTex) {
		td.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS;
		if (!isRT && !m_isDepth && !fi.isDepth) td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		if (FAILED(dev->CreateTexture2D(&td, nullptr, &newTex)) || !newTex) return false;
	}
	D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
	sd.Format = fi.srvFmt; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = td.MipLevels;
	ID3D11ShaderResourceView *newSrv = nullptr, *newSrvMip0 = nullptr;
	if (FAILED(dev->CreateShaderResourceView(newTex, &sd, &newSrv)) || !newSrv) {
		newTex->Release(); return false;
	}
	if (hadSrvMip0) {
		sd.Texture2D.MipLevels = 1u;
		dev->CreateShaderResourceView(newTex, &sd, &newSrvMip0);
	}
	if (ctx) {
		std::vector<uint8_t> convTmp;
		bool restoredBaseLevel = false;
		for (UINT lvl = 0; lvl < m_surfs.size(); ++lvl)
			if (m_surfs[lvl] && RestoreFromCpu(ctx, newTex, lvl, *m_surfs[lvl], fi, convTmp)) restoredBaseLevel |= lvl == 0u;
		if (m_canGenMips && td.MipLevels > 1u && newSrv && restoredBaseLevel)
			ctx->GenerateMips(newSrv);
	}
	for (UINT lvl = 0; lvl < m_surfs.size(); ++lvl) {
		D11Surface9 *s = m_surfs[lvl];
		if (!s) continue;
		ID3D11RenderTargetView *rtv = (isRT && m_dev) ? m_dev->CreateLevelRtv(newTex, m_fmt, lvl) : nullptr;
		ID3D11DepthStencilView *dsv = (m_isDepth && m_dev) ? m_dev->CreateLevelDsv(newTex, m_fmt, lvl, false) : nullptr;
		s->ResetDeviceViews(newTex, rtv, dsv, newSrv);
		if (rtv) rtv->Release();
		if (dsv) dsv->Release();
	}
	m_tex = newTex; m_srv = newSrv; m_srvMip0 = newSrvMip0;
	++m_contentRev;
	return true;
}

// -----------------------------------------------------------------------------
// D11CubeTexture9
// -----------------------------------------------------------------------------

D11CubeTexture9::D11CubeTexture9(ProxyD3D11Device9 *dev, ID3D11Texture2D *tex, ID3D11ShaderResourceView *srv,
                                 UINT edge, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, bool needsCpuConv,
                                 bool autoGenMips)
	: m_dev(dev), m_tex(tex), m_srv(srv), m_edge(edge), m_levels(levels),
	  m_usage(usage), m_fmt(fmt), m_pool(pool), m_autoGenMips(autoGenMips),
	  m_uniqueId(g_nextTexUniqueId.fetch_add(1ull, std::memory_order_relaxed))
{
	if (m_dev) { m_dev->AddRef(); m_dev->RegisterLiveCube(this); }
	if (m_tex) m_tex->AddRef();
	if (m_srv) m_srv->AddRef();

	m_surfs.resize(6u * levels, nullptr);
	for (UINT face = 0; face < 6u; ++face) {
		for (UINT lvl = 0; lvl < levels; ++lvl) {
			D3DSURFACE_DESC sd{};
			sd.Format = fmt;
			sd.Type   = D3DRTYPE_SURFACE;
			sd.Usage  = usage;
			sd.Pool   = pool;
			sd.Width  = (std::max)(1u, edge >> lvl);
			sd.Height = (std::max)(1u, edge >> lvl);
			const UINT subres = face * levels + lvl;
			ID3D11RenderTargetView *rtv = nullptr;
			if ((usage & D3DUSAGE_RENDERTARGET) != 0 && m_dev && m_tex)
				rtv = m_dev->CreateLevelRtv(m_tex, fmt, subres);
			auto *s = new D11Surface9(m_dev, static_cast<IDirect3DCubeTexture9 *>(this), m_tex,
			                          rtv, nullptr, m_srv, subres, sd, needsCpuConv);
			if (rtv) rtv->Release();
			s->SetOwnerCube(this);
			m_surfs[subres] = s;
		}
	}
}

D11CubeTexture9::~D11CubeTexture9()
{
	delete m_privData;
	m_privData = nullptr;
	for (D11Surface9 *s : m_surfs) delete s;
	m_surfs.clear();
	if (m_dev) {
		m_dev->UnregisterLiveCube(this);
		m_dev->RecordRetainedEvictTex(m_uniqueId);
		m_dev->DeferRelease(m_srv);
		m_dev->DeferRelease(m_tex);
		m_dev->Release();
	}
}

HRESULT STDMETHODCALLTYPE D11CubeTexture9::QueryInterface(REFIID riid, void **ppv)
{
	if (!ppv) return E_POINTER;
	if (riid == IID_IUnknown || riid == IID_IDirect3DResource9 ||
	    riid == IID_IDirect3DBaseTexture9 || riid == IID_IDirect3DCubeTexture9) {
		*ppv = static_cast<IDirect3DCubeTexture9 *>(this);
		AddRef();
		return S_OK;
	}
	*ppv = nullptr;
	return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE D11CubeTexture9::AddRef() { return m_refs.AddRefPublic(); }
ULONG STDMETHODCALLTYPE D11CubeTexture9::Release()
{
	bool del = false;
	const ULONG r = m_refs.ReleasePublic(del);
	if (del) delete this;
	return r;
}

bool D11CubeTexture9::RebuildForNewDevice(ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
	for (D11Surface9 *s : m_surfs)
		if (s) s->ResetDeviceViews(nullptr, nullptr, nullptr, nullptr);
	if (m_srv) { m_srv->Release(); m_srv = nullptr; }
	if (m_tex) { m_tex->Release(); m_tex = nullptr; }
	if (!dev) return false;
	const bool isRT = (m_usage & D3DUSAGE_RENDERTARGET) != 0;
	const FormatInfo fi = GetFormatInfo(m_fmt, isRT, m_edge, m_edge);
	D3D11_TEXTURE2D_DESC td{};
	td.Width      = (std::max)(1u, m_edge);
	td.Height     = (std::max)(1u, m_edge);
	td.MipLevels  = (std::max)(1u, m_levels);
	td.ArraySize  = 6u;
	td.Format     = fi.texFmt;
	td.SampleDesc = { 1u, 0u };
	td.Usage      = D3D11_USAGE_DEFAULT;
	td.BindFlags  = D3D11_BIND_SHADER_RESOURCE | ((isRT || m_autoGenMips) ? D3D11_BIND_RENDER_TARGET : 0u);
	td.MiscFlags  = D3D11_RESOURCE_MISC_TEXTURECUBE | (m_autoGenMips ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0u);
	ID3D11Texture2D *newTex = nullptr;
	if (FAILED(dev->CreateTexture2D(&td, nullptr, &newTex)) || !newTex) return false;
	D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
	sd.Format = fi.srvFmt; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE; sd.TextureCube.MipLevels = td.MipLevels;
	ID3D11ShaderResourceView *newSrv = nullptr;
	if (FAILED(dev->CreateShaderResourceView(newTex, &sd, &newSrv)) || !newSrv) {
		newTex->Release(); return false;
	}
	if (ctx) {
		std::vector<uint8_t> convTmp;
		bool restoredBaseLevel = false;
		for (UINT i = 0; i < m_surfs.size(); ++i) {
			auto *surface = m_surfs[i];
			if (!surface || !RestoreFromCpu(ctx, newTex, i, *surface, fi, convTmp)) continue;
			restoredBaseLevel |= i % td.MipLevels == 0u;
		}
		if (m_autoGenMips && td.MipLevels > 1u && restoredBaseLevel)
			ctx->GenerateMips(newSrv);
	}
	for (UINT i = 0; i < m_surfs.size(); ++i) {
		D11Surface9 *s = m_surfs[i];
		if (!s) continue;
		ID3D11RenderTargetView *rtv = (isRT && m_dev) ? m_dev->CreateLevelRtv(newTex, m_fmt, i) : nullptr;
		s->ResetDeviceViews(newTex, rtv, nullptr, newSrv);
		if (rtv) rtv->Release();
	}
	m_tex = newTex; m_srv = newSrv;
	return true;
}
void D11CubeTexture9::AddRefPrivate()  { m_refs.AddRefPrivate(); }
void D11CubeTexture9::ReleasePrivate() { if (m_refs.ReleasePrivate()) delete this; }

HRESULT STDMETHODCALLTYPE D11CubeTexture9::GetDevice(IDirect3DDevice9 **pp)
{
	if (!pp) return D3DERR_INVALIDCALL;
	*pp = m_dev;
	if (m_dev) m_dev->AddRef();
	return D3D_OK;
}

void D11CubeTexture9::GenerateMipSubLevels()
{
	if (m_dev && m_srv && m_autoGenMips)
		m_dev->RecordGenerateMips(this, m_srv);
}

HRESULT STDMETHODCALLTYPE D11CubeTexture9::GetLevelDesc(UINT Level, D3DSURFACE_DESC *pDesc)
{
	if (Level >= m_levels || !pDesc) return D3DERR_INVALIDCALL;
	return m_surfs[Level]->GetDesc(pDesc);
}

HRESULT STDMETHODCALLTYPE D11CubeTexture9::GetCubeMapSurface(D3DCUBEMAP_FACES Face, UINT Level, IDirect3DSurface9 **pp)
{
	D11Surface9 *s = pp ? AccessibleSurface(Face, Level) : nullptr;
	if (!s) return D3DERR_INVALIDCALL;
	*pp = s;
	s->AddRef();
	return D3D_OK;
}

HRESULT STDMETHODCALLTYPE D11CubeTexture9::LockRect(D3DCUBEMAP_FACES Face, UINT Level, D3DLOCKED_RECT *pLockedRect, CONST RECT *pRect, DWORD Flags)
{
	D11Surface9 *s = AccessibleSurface(Face, Level);
	return s ? s->LockRect(pLockedRect, pRect, Flags) : D3DERR_INVALIDCALL;
}

HRESULT STDMETHODCALLTYPE D11CubeTexture9::UnlockRect(D3DCUBEMAP_FACES Face, UINT Level)
{
	D11Surface9 *s = AccessibleSurface(Face, Level);
	return s ? s->UnlockRect() : D3DERR_INVALIDCALL;
}

} // namespace mc::gfx
