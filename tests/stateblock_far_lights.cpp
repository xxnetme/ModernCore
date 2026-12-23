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
#include <algorithm>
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

double Seconds()
{
	LARGE_INTEGER now{}, freq{};
	QueryPerformanceCounter(&now);
	QueryPerformanceFrequency(&freq);
	return static_cast<double>(now.QuadPart) / static_cast<double>(freq.QuadPart);
}

// The best of several runs, so a busy machine does not decide the result.
double CreateTime(Device *dev)
{
	double best = 1e9;
	for (int i = 0; i < 7; ++i) {
		IDirect3DStateBlock9 *block = nullptr;
		const double start = Seconds();
		dev->CreateStateBlock(D3DSBT_ALL, &block);
		best = (std::min)(best, Seconds() - start);
		if (block) block->Release();
	}
	return best;
}

double RecordTime(Device *dev, DWORD count)
{
	double best = 1e9;
	for (int run = 0; run < 5; ++run) {
		IDirect3DStateBlock9 *block = nullptr;
		dev->BeginStateBlock();
		const double start = Seconds();
		for (DWORD i = count; i > 0; --i) dev->SetLight(7u + i, Red(0.5f)); // Descending: the worst order for a sorted list.
		best = (std::min)(best, Seconds() - start);
		dev->EndStateBlock(&block);
		if (block) block->Release();
	}
	return best;
}

void TestManyLights(Device *dev)
{
	// Two lights with a gap of 65 thousand unused indices between them.
	dev->SetLight(65535, Red(0.25f));
	const double sparse = CreateTime(dev);
	IDirect3DStateBlock9 *block = nullptr;
	if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &block)) || !block) { Check(false, "sparse block"); return; }
	dev->SetLight(65535, Red(0.75f));
	dev->LightEnable(65535, TRUE);
	block->Apply();
	Check(Holds(dev, 65535, 0.25f, FALSE), "the last index is restored");
	block->Release();

	constexpr DWORD kFew = 4000u, kMany = 32000u;
	for (DWORD i = 0; i < kFew; ++i) dev->SetLight(8u + i, Red(0.5f));
	const double few = CreateTime(dev);
	for (DWORD i = kFew; i < kMany; ++i) dev->SetLight(8u + i, Red(0.5f));
	const double many = CreateTime(dev);
	const double recordFew = RecordTime(dev, kFew), recordMany = RecordTime(dev, kMany);
	std::printf("[PERF] create: sparse %.1f us, %lu lights %.1f us, %lu lights %.1f us; record %.1f and %.1f us\n",
	            sparse * 1e6, kFew, few * 1e6, kMany, many * 1e6, recordFew * 1e6, recordMany * 1e6);
	Check(sparse < few, "unused indices cost nothing");
	// Eight times the lights: about 8 when linear, 64 when quadratic.
	Check(many < few * 28.0, "creating a block is linear in the number of lights");
	Check(recordMany < recordFew * 28.0, "recording is linear too");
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
	TestManyLights(dev);

	cmd->ReleaseRetained();
	Attach(Fixture{}, *dev, nullptr, nullptr);
	delete cmd;
	dev->Release();
	ctx->Release();
	warp->Release();
	return g_failures != 0;
}
