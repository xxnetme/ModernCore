// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#pragma comment(lib, "build/obj/moderncore_test.lib")
#pragma comment(lib, "delayimp.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "kernel32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "d3d9.lib")

#include "gfx/d3d11_device9.h"
#include <cstdio>
#include <cstring>

namespace {
using namespace mc::gfx;
using Device = ProxyD3D11Device9;
struct Fixture {
	friend void Attach(Fixture, Device &, ID3D11Device *);
};
template<auto Presenter, auto Device11>
struct Access {
	friend void Attach(Fixture, Device &dev, ID3D11Device *warp) { (dev.*Presenter).*Device11 = warp; }
};
template struct Access<&Device::m_presenter, &D3D11Presenter::m_dev>;

constexpr size_t kCreateSrv = 7; // ID3D11Device vtable slot
unsigned g_calls = 0;

HRESULT STDMETHODCALLTYPE OutOfMemorySrv(ID3D11Device *, ID3D11Resource *, const D3D11_SHADER_RESOURCE_VIEW_DESC *,
                                         ID3D11ShaderResourceView **out)
{
	++g_calls;
	if (out) *out = nullptr;
	return E_OUTOFMEMORY;
}

void *SwapSlot(void **slot, void *fn)
{
	DWORD prot = 0;
	if (!VirtualProtect(slot, sizeof(*slot), PAGE_EXECUTE_READWRITE, &prot)) return nullptr;
	void *old = *slot;
	*slot = fn;
	VirtualProtect(slot, sizeof(*slot), prot, &prot);
	return old;
}

bool g_failed = false;
void Check(bool ok, const char *what)
{
	std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	g_failed |= !ok;
}

// The Arizona browser draws with Direct3D 9Ex and hands over the shared handle of its texture.
struct Browser {
	IDirect3D9Ex       *d3d = nullptr;
	IDirect3DDevice9Ex *dev = nullptr;
	HWND                wnd = nullptr;

	bool Start()
	{
		wnd = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPED, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
		if (!wnd || FAILED(Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d))) return false;
		D3DPRESENT_PARAMETERS pp{};
		pp.Windowed = TRUE;
		pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
		pp.hDeviceWindow = wnd;
		pp.BackBufferWidth = pp.BackBufferHeight = 64;
		pp.BackBufferFormat = D3DFMT_X8R8G8B8;
		return SUCCEEDED(d3d->CreateDeviceEx(0, D3DDEVTYPE_HAL, wnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, nullptr, &dev));
	}

	IDirect3DTexture9 *Create(UINT w, UINT h, HANDLE &handle)
	{
		IDirect3DTexture9 *tex = nullptr;
		handle = nullptr;
		if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, &handle))) return nullptr;
		return tex;
	}

	// Returns after the GPU has finished, like a browser that signals a ready frame.
	void Fill(IDirect3DTexture9 *tex, const RECT *rect, D3DCOLOR color)
	{
		IDirect3DSurface9 *surface = nullptr;
		if (FAILED(tex->GetSurfaceLevel(0, &surface))) return;
		dev->ColorFill(surface, rect, color);
		surface->Release();
		IDirect3DQuery9 *query = nullptr;
		if (FAILED(dev->CreateQuery(D3DQUERYTYPE_EVENT, &query))) return;
		query->Issue(D3DISSUE_END);
		for (int i = 0; i < 2000 && query->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE; ++i) Sleep(1);
		query->Release();
	}

	~Browser()
	{
		if (dev) dev->Release();
		if (d3d) d3d->Release();
		if (wnd) DestroyWindow(wnd);
	}
};

DWORD PixelAt(ID3D11Device *warp, IDirect3DTexture9 *tex, UINT x, UINT y)
{
	ID3D11Texture2D *source = static_cast<D11Texture9 *>(tex)->D3DTex(), *staging = nullptr;
	D3D11_TEXTURE2D_DESC td{};
	source->GetDesc(&td);
	td.Usage = D3D11_USAGE_STAGING;
	td.BindFlags = td.MiscFlags = 0u;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	if (FAILED(warp->CreateTexture2D(&td, nullptr, &staging))) return 0u;
	ID3D11DeviceContext *ctx = nullptr;
	warp->GetImmediateContext(&ctx);
	ctx->CopyResource(staging, source);
	D3D11_MAPPED_SUBRESOURCE map{};
	DWORD pixel = 0u;
	if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map))) {
		memcpy(&pixel, static_cast<const uint8_t *>(map.pData) + y * map.RowPitch + x * 4u, sizeof(pixel));
		ctx->Unmap(staging, 0);
	}
	ctx->Release();
	staging->Release();
	return pixel;
}

void TestBrowser(Device *dev, ID3D11Device *warp)
{
	Browser browser;
	if (!browser.Start()) {
		std::printf("SKIP no Direct3D 9Ex device\n");
		return;
	}
	auto open = [&](UINT w, UINT h, HANDLE handle, HRESULT &hr) -> IDirect3DTexture9 * {
		IDirect3DTexture9 *tex = nullptr;
		hr = dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, &handle);
		return tex;
	};
	HRESULT hr = S_OK;
	HANDLE first = nullptr, second = nullptr;
	IDirect3DTexture9 *source = browser.Create(32, 16, first);
	Check(source && first, "D3D9Ex creates a shared texture");
	if (!source || !first) return;
	const RECT left{ 0, 0, 16, 16 };
	browser.Fill(source, nullptr, 0xFF123456u);
	browser.Fill(source, &left, 0x80ABCDEFu);
	IDirect3DTexture9 *opened = open(32, 16, first, hr);
	Check(SUCCEEDED(hr) && opened, "the proxy opens it");
	if (FAILED(hr) || !opened) return;
	Check(PixelAt(warp, opened, 3, 3) == 0x80ABCDEFu && PixelAt(warp, opened, 20, 9) == 0xFF123456u, "with the pixels D3D9Ex drew");
	browser.Fill(source, nullptr, 0xFF00FF00u);
	Check(PixelAt(warp, opened, 3, 3) == 0xFF00FF00u, "and sees what is drawn later");

	// The browser is resized: a new texture and a new handle, then the old texture goes away.
	IDirect3DTexture9 *resized = browser.Create(64, 48, second);
	Check(resized && second && second != first, "a resize gives another handle");
	if (!resized || !second) return;
	browser.Fill(resized, nullptr, 0xFF445566u);
	opened->Release();
	source->Release();
	const HANDLE dead = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x7ffffffcu));
	IDirect3DTexture9 *failed = open(32, 16, dead, hr);
	Check(hr == D3DERR_INVALIDCALL && !failed, "a dead handle gives an error and no texture");
	opened = open(64, 48, second, hr);
	Check(SUCCEEDED(hr) && opened, "the caller recovers with the new handle");
	if (SUCCEEDED(hr) && opened) {
		D3DSURFACE_DESC desc{};
		opened->GetLevelDesc(0, &desc);
		Check(desc.Width == 64 && desc.Height == 48 && PixelAt(warp, opened, 60, 40) == 0xFF445566u, "with its size and pixels");
		opened->Release();
	}
	resized->Release();
}
}

int main()
{
	ID3D11Device *warp = nullptr;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
	                             D3D11_SDK_VERSION, &warp, nullptr, nullptr))) return 2;
	auto *dev = new Device(nullptr, nullptr, {}, 0, D3DDEVTYPE_HAL, 0);
	Attach(Fixture{}, *dev, warp);

	HANDLE bogus = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0x7ffffffcu));
	IDirect3DTexture9 *tex = nullptr;
	HRESULT hr = dev->CreateTexture(64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, &bogus);
	bool ok = hr == D3DERR_INVALIDCALL && !tex;
	std::printf("%s dead shared handle: hr=0x%08X tex=%d\n", ok ? "PASS" : "FAIL", static_cast<unsigned>(hr), tex != nullptr);
	if (tex) tex->Release();
	tex = nullptr;

	D3D11_TEXTURE2D_DESC td{ 32, 16, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
	                         D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_SHARED };
	ID3D11Texture2D *source = nullptr;
	IDXGIResource *res = nullptr;
	HANDLE handle = nullptr;
	const bool shared = SUCCEEDED(warp->CreateTexture2D(&td, nullptr, &source)) &&
	                    SUCCEEDED(source->QueryInterface(IID_PPV_ARGS(&res))) &&
	                    SUCCEEDED(res->GetSharedHandle(&handle)) && handle;
	if (!shared) return 3;
	hr = dev->CreateTexture(32, 16, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, &handle);
	const bool opened = SUCCEEDED(hr) && tex;
	std::printf("%s live shared handle: hr=0x%08X\n", opened ? "PASS" : "FAIL", static_cast<unsigned>(hr));
	ok &= opened;
	if (tex) tex->Release();
	tex = nullptr;

	void **slot = *reinterpret_cast<void ***>(warp) + kCreateSrv;
	void *const original = SwapSlot(slot, reinterpret_cast<void *>(&OutOfMemorySrv));
	if (!original) return 2;
	hr = dev->CreateTexture(32, 16, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, &handle);
	SwapSlot(slot, original);
	const bool viewless = g_calls == 1 && hr == D3DERR_OUTOFVIDEOMEMORY && !tex;
	std::printf("%s shared texture without a shader view: hr=0x%08X tex=%d\n", viewless ? "PASS" : "FAIL",
	            static_cast<unsigned>(hr), tex != nullptr);
	ok &= viewless;
	if (tex) tex->Release();

	res->Release();
	source->Release();
	TestBrowser(dev, warp);
	ok &= !g_failed;
	Attach(Fixture{}, *dev, nullptr);
	dev->Release();
	warp->Release();
	return ok ? 0 : 1;
}
