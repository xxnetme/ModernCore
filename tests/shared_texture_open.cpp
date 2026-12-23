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

#include "gfx/d3d11_device9.h"
#include <cstdio>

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
	Attach(Fixture{}, *dev, nullptr);
	dev->Release();
	warp->Release();
	return ok ? 0 : 1;
}
