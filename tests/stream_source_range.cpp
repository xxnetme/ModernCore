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
using namespace mc::gfx;
using Device = ProxyD3D11Device9;
struct Fixture {
	friend void Attach(Fixture, Device &, ID3D11Device *, FrameCmdBuffer *);
};
template<auto Presenter, auto Device11, auto Cmd>
struct Access {
	friend void Attach(Fixture, Device &dev, ID3D11Device *warp, FrameCmdBuffer *cmd)
	{
		(dev.*Presenter).*Device11 = warp;
		dev.*Cmd = cmd;
	}
};
template struct Access<&Device::m_presenter, &D3D11Presenter::m_dev, &Device::m_curCmd>;

// The real D3D9 object reports more streams than the proxy draws from.
struct Parent final : IDirect3D9 {
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **out) override { *out = nullptr; return E_NOINTERFACE; }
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
		caps->MaxStreams = 16;
		caps->MaxPointSize = 8192.0f;
		return D3D_OK;
	}
	HMONITOR STDMETHODCALLTYPE GetAdapterMonitor(UINT) override { return nullptr; }
	HRESULT STDMETHODCALLTYPE CreateDevice(UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS *, IDirect3DDevice9 **) override { return E_NOTIMPL; }
};

int g_failures = 0;
void Check(bool ok, const char *msg)
{
	std::printf("%s %s\n", ok ? "PASS" : "FAIL", msg);
	g_failures += !ok;
}
}

int main()
{
	ID3D11Device *warp = nullptr;
	ID3D11DeviceContext *ctx = nullptr;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
	                             D3D11_SDK_VERSION, &warp, nullptr, &ctx))) return 2;
	auto *dev = new Device(nullptr, nullptr, {}, 0, D3DDEVTYPE_HAL, 0);
	auto *cmd = new FrameCmdBuffer;
	cmd->Reset(1);
	Attach(Fixture{}, *dev, warp, cmd);

	D3DCAPS9 caps{};
	dev->GetDeviceCaps(&caps);
	IDirect3DVertexBuffer9 *vb = nullptr, *got = nullptr;
	if (FAILED(dev->CreateVertexBuffer(64, 0, 0, D3DPOOL_MANAGED, &vb, nullptr)) || !vb) return 3;
	UINT offset = 0, stride = 0;
	Check(caps.MaxStreams == 4u, "four streams are advertised");
	Check(SUCCEEDED(dev->SetStreamSource(3, vb, 0, 16)), "the last stream");
	Check(SUCCEEDED(dev->GetStreamSource(3, &got, &offset, &stride)) && got == vb && stride == 16u, "and it is stored");
	if (got) got->Release();
	Check(dev->SetStreamSource(4, vb, 0, 16) == D3DERR_INVALIDCALL, "a stream past MaxStreams is refused");
	Check(dev->SetStreamSource(16, nullptr, 0, 0) == D3DERR_INVALIDCALL, "also without a buffer");
	dev->SetStreamSource(3, nullptr, 0, 0);
	vb->Release();

	Parent parent;
	auto *child = new Device(&parent, nullptr, {}, 0, D3DDEVTYPE_HAL, 0);
	caps = {};
	Check(SUCCEEDED(child->GetDeviceCaps(&caps)) && caps.MaxPointSize == 8192.0f, "caps come from the real device");
	Check(caps.MaxStreams == 4u, "but report only the streams SetStreamSource accepts");
	Check(SUCCEEDED(child->SetStreamSource(caps.MaxStreams - 1u, nullptr, 0, 0)) &&
	      child->SetStreamSource(caps.MaxStreams, nullptr, 0, 0) == D3DERR_INVALIDCALL, "both sides of that limit agree");
	child->Release();

	cmd->ReleaseRetained();
	Attach(Fixture{}, *dev, nullptr, nullptr);
	delete cmd;
	dev->Release();
	ctx->Release();
	warp->Release();
	return g_failures != 0;
}
