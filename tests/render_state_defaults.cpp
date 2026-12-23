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
#include <cstring>

namespace {
// Only GetDeviceCaps matters: the largest point size belongs to the device.
struct Parent final : IDirect3D9 {
	float maxPoint = 0.0f;
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **ppv) override { if (ppv) *ppv = nullptr; return E_NOINTERFACE; }
	ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
	ULONG STDMETHODCALLTYPE Release() override { return 1; }
	HRESULT STDMETHODCALLTYPE RegisterSoftwareDevice(void *) override { return E_NOTIMPL; }
	UINT STDMETHODCALLTYPE GetAdapterCount() override { return 1; }
	HRESULT STDMETHODCALLTYPE GetAdapterIdentifier(UINT, DWORD, D3DADAPTER_IDENTIFIER9 *) override { return E_NOTIMPL; }
	UINT STDMETHODCALLTYPE GetAdapterModeCount(UINT, D3DFORMAT) override { return 0; }
	HRESULT STDMETHODCALLTYPE EnumAdapterModes(UINT, D3DFORMAT, UINT, D3DDISPLAYMODE *) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE GetAdapterDisplayMode(UINT, D3DDISPLAYMODE *) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE CheckDeviceType(UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, BOOL) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE CheckDeviceFormat(UINT, D3DDEVTYPE, D3DFORMAT, DWORD, D3DRESOURCETYPE, D3DFORMAT) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE CheckDeviceMultiSampleType(UINT, D3DDEVTYPE, D3DFORMAT, BOOL, D3DMULTISAMPLE_TYPE, DWORD *) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE CheckDepthStencilMatch(UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT, D3DFORMAT) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE CheckDeviceFormatConversion(UINT, D3DDEVTYPE, D3DFORMAT, D3DFORMAT) override { return E_NOTIMPL; }
	HRESULT STDMETHODCALLTYPE GetDeviceCaps(UINT, D3DDEVTYPE, D3DCAPS9 *caps) override
	{
		*caps = {};
		caps->MaxPointSize = maxPoint;
		return D3D_OK;
	}
	HMONITOR STDMETHODCALLTYPE GetAdapterMonitor(UINT) override { return nullptr; }
	HRESULT STDMETHODCALLTYPE CreateDevice(UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS *, IDirect3DDevice9 **) override { return E_NOTIMPL; }
};

// want == 0 means "whatever the proxy itself reports".
bool PointSizeMatchesCaps(IDirect3D9 *parent, float want)
{
	auto *dev = new mc::gfx::ProxyD3D11Device9(parent, nullptr, {}, 0, D3DDEVTYPE_HAL, 0);
	D3DCAPS9 caps{};
	DWORD bits = 0;
	const bool read = SUCCEEDED(dev->GetDeviceCaps(&caps)) && SUCCEEDED(dev->GetRenderState(D3DRS_POINTSIZE_MAX, &bits));
	dev->Release();
	float got = 0.0f;
	memcpy(&got, &bits, sizeof(got));
	const bool ok = read && got == caps.MaxPointSize && got >= 1.0f && (want == 0.0f || got == want);
	std::printf("%s POINTSIZE_MAX=%g caps=%g\n", ok ? "PASS" : "FAIL", got, caps.MaxPointSize);
	return ok;
}
}

int main()
{
	constexpr DWORD kOne = 0x3F800000u;
	const struct { D3DRENDERSTATETYPE state; DWORD want; const char *name; } cases[] = {
		{ D3DRS_MULTISAMPLEMASK, 0xFFFFFFFFu, "MULTISAMPLEMASK" },
		{ D3DRS_COLORWRITEENABLE1, 0xFu, "COLORWRITEENABLE1" },
		{ D3DRS_COLORWRITEENABLE2, 0xFu, "COLORWRITEENABLE2" },
		{ D3DRS_COLORWRITEENABLE3, 0xFu, "COLORWRITEENABLE3" },
		{ D3DRS_POINTSIZE, kOne, "POINTSIZE" },
		{ D3DRS_POINTSIZE_MIN, kOne, "POINTSIZE_MIN" },
		{ D3DRS_POINTSCALE_A, kOne, "POINTSCALE_A" },
		{ D3DRS_POINTSCALE_B, 0u, "POINTSCALE_B" },
		{ D3DRS_POSITIONDEGREE, D3DDEGREE_CUBIC, "POSITIONDEGREE" },
		{ D3DRS_NORMALDEGREE, D3DDEGREE_LINEAR, "NORMALDEGREE" },
		{ D3DRS_MINTESSELLATIONLEVEL, kOne, "MINTESSELLATIONLEVEL" },
		{ D3DRS_MAXTESSELLATIONLEVEL, kOne, "MAXTESSELLATIONLEVEL" },
		{ D3DRS_ADAPTIVETESS_Z, kOne, "ADAPTIVETESS_Z" },
	};
	auto *dev = new mc::gfx::ProxyD3D11Device9(nullptr, nullptr, {}, 0, D3DDEVTYPE_HAL, 0);
	int failures = 0;
	for (const auto &c : cases) {
		DWORD got = 0xDEADBEEFu;
		if (SUCCEEDED(dev->GetRenderState(c.state, &got)) && got == c.want) continue;
		std::printf("FAIL %s: 0x%08lX, expected 0x%08lX\n", c.name, got, c.want);
		++failures;
	}
	dev->Release();
	Parent parent;
	for (const float size : { 8192.0f, 256.0f }) {
		parent.maxPoint = size;
		if (!PointSizeMatchesCaps(&parent, size)) ++failures;
	}
	if (!PointSizeMatchesCaps(nullptr, 0.0f)) ++failures;
	std::printf("render_state_defaults failures=%d\n", failures);
	return failures != 0;
}
