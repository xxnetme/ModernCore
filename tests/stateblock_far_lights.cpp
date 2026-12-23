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

int g_failures = 0;
void Check(bool ok, const char *msg)
{
	std::printf("%s %s\n", ok ? "PASS" : "FAIL", msg);
	g_failures += !ok;
}

const D3DLIGHT9 *Red(float red)
{
	static D3DLIGHT9 light;
	light = {};
	light.Type = D3DLIGHT_DIRECTIONAL;
	light.Diffuse.r = red;
	light.Direction.z = 1.0f;
	return &light;
}

bool Holds(Device *dev, DWORD index, float red, BOOL enabled)
{
	D3DLIGHT9 light{};
	BOOL on = FALSE;
	return SUCCEEDED(dev->GetLight(index, &light)) && SUCCEEDED(dev->GetLightEnable(index, &on)) &&
	       light.Diffuse.r == red && (on != FALSE) == (enabled != FALSE);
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

	dev->SetLight(9, Red(0.25f));
	dev->LightEnable(9, TRUE);
	dev->SetLight(300, Red(0.5f));

	IDirect3DStateBlock9 *all = nullptr;
	if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &all)) || !all) return 3;
	dev->SetLight(9, Red(0.75f));
	dev->LightEnable(9, FALSE);
	dev->SetLight(300, Red(1.0f));
	all->Apply();
	Check(Holds(dev, 9, 0.25f, TRUE), "a full block restores light 9");
	Check(Holds(dev, 300, 0.5f, FALSE), "a full block restores light 300");
	dev->SetLight(9, Red(0.125f));
	all->Capture();
	dev->SetLight(9, Red(0.75f));
	all->Apply();
	Check(Holds(dev, 9, 0.125f, TRUE), "Capture updates light 9");
	all->Release();

	IDirect3DStateBlock9 *recorded = nullptr;
	dev->BeginStateBlock();
	dev->SetLight(20, Red(0.5f));
	dev->LightEnable(20, TRUE);
	dev->LightEnable(9, FALSE);
	if (FAILED(dev->EndStateBlock(&recorded)) || !recorded) return 4;
	Check(Holds(dev, 9, 0.125f, TRUE), "recording leaves the device alone");
	recorded->Apply();
	Check(Holds(dev, 20, 0.5f, TRUE), "a recorded block sets light 20");
	Check(Holds(dev, 9, 0.125f, FALSE), "recording only the enable flag keeps the light itself");
	recorded->Release();

	IDirect3DStateBlock9 *pixel = nullptr;
	if (FAILED(dev->CreateStateBlock(D3DSBT_PIXELSTATE, &pixel)) || !pixel) return 5;
	dev->SetLight(9, Red(0.875f));
	pixel->Apply();
	Check(Holds(dev, 9, 0.875f, FALSE), "a pixel block has no lights");
	pixel->Release();

	cmd->ReleaseRetained();
	Attach(Fixture{}, *dev, nullptr, nullptr);
	delete cmd;
	dev->Release();
	ctx->Release();
	warp->Release();
	return g_failures != 0;
}
