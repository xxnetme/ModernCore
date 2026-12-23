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
	friend void SetMain(Fixture, Device *, D11Surface9 *);
	friend void Attach(Fixture, Device *, ID3D11Device *, FrameCmdBuffer *);
};
template<auto Presenter, auto Device11, auto Cmd>
struct Gpu {
	friend void Attach(Fixture, Device *dev, ID3D11Device *warp, FrameCmdBuffer *cmd)
	{
		(dev->*Presenter).*Device11 = warp;
		dev->*Cmd = cmd;
	}
};
template struct Gpu<&Device::m_presenter, &D3D11Presenter::m_dev, &Device::m_curCmd>;
template<auto Main>
struct Access {
	friend void SetMain(Fixture, Device *dev, D11Surface9 *surf) { dev->*Main = surf; }
};
template struct Access<&Device::m_mainColor>;

int failures;
void Check(bool ok, const char *msg)
{
	std::printf("%s %s\n", ok ? "PASS" : "FAIL", msg);
	if (!ok) ++failures;
}

void Expect(Device *dev, UINT chain, UINT idx, IDirect3DSurface9 *want, const char *msg)
{
	IDirect3DSurface9 *got = nullptr;
	const HRESULT hr = dev->GetBackBuffer(chain, idx, D3DBACKBUFFER_TYPE_MONO, &got);
	Check(got == want && hr == (want ? D3D_OK : D3DERR_INVALIDCALL), msg);
	if (got) got->Release();
}

UINT Buffers(Device *dev)
{
	UINT n = 0u;
	IDirect3DSurface9 *surf = nullptr;
	while (n < 8u && SUCCEEDED(dev->GetBackBuffer(0u, n, D3DBACKBUFFER_TYPE_MONO, &surf))) { surf->Release(); ++n; }
	return n;
}

int TestReset()
{
	ID3D11Device *warp = nullptr;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &warp, nullptr, nullptr))) return 2;
	D3DPRESENT_PARAMETERS pp{};
	pp.BackBufferWidth = pp.BackBufferHeight = 64u;
	pp.BackBufferCount = 1u;
	pp.Windowed = TRUE;
	auto *dev = new Device(nullptr, nullptr, pp, 0, D3DDEVTYPE_HAL, 0);
	auto *cmd = new FrameCmdBuffer;
	cmd->Reset(1);
	Attach(Fixture{}, dev, warp, cmd);
	for (const UINT count : { 1u, 2u, 1u, 3u, 0u, 2u }) {
		pp.BackBufferCount = count;
		Check(SUCCEEDED(dev->ResetInternal(&pp)) && Buffers(dev) == (count ? count : 1u), "Reset changes the number of buffers");
	}
	D3DPRESENT_PARAMETERS bad = pp;
	bad.BackBufferWidth = 1u << 30; // No device can create this.
	bad.BackBufferCount = 3u;
	Check(FAILED(dev->ResetInternal(&bad)), "an impossible Reset fails");
	Check(dev->PresentParams().BackBufferCount == 2u && Buffers(dev) <= 2u, "and keeps the old number of buffers");
	pp.BackBufferCount = 2u;
	Check(SUCCEEDED(dev->ResetInternal(&pp)) && Buffers(dev) == 2u, "the next Reset works");
	cmd->ReleaseRetained();
	Attach(Fixture{}, dev, nullptr, nullptr);
	delete cmd;
	dev->Release();
	warp->Release();
	return 0;
}
}

int main()
{
	D3DSURFACE_DESC sd{};
	sd.Format = D3DFMT_A8R8G8B8;
	sd.Width = sd.Height = 8u;
	D11Surface9 main(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0, sd, false, true);
	for (UINT count = 0u; count <= 2u; ++count) {
		D3DPRESENT_PARAMETERS pp{};
		pp.BackBufferCount = count;
		auto *dev = new Device(nullptr, nullptr, pp, 0, D3DDEVTYPE_HAL, 0);
		SetMain(Fixture{}, dev, &main);
		Expect(dev, 0u, 0u, &main, "the first back buffer");
		Expect(dev, 0u, 1u, count == 2u ? &main : nullptr, "the second one exists only when asked for");
		Expect(dev, 0u, 2u, nullptr, "a back buffer past the end");
		Expect(dev, 1u, 0u, nullptr, "another swap chain");
		SetMain(Fixture{}, dev, nullptr);
		dev->Release();
	}
	if (const int err = TestReset()) return err;
	return failures != 0;
}
