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
	friend void Record(Fixture, Device *, FrameCmdBuffer *);
};
template<auto Current>
struct Access {
	friend void Record(Fixture, Device *device, FrameCmdBuffer *buffer) { device->*Current = buffer; }
};
template struct Access<&Device::m_curCmd>;

int failures;
void Check(bool ok, const char *msg)
{
	std::printf("%s %s\n", ok ? "PASS" : "FAIL", msg);
	if (!ok) ++failures;
}

D3DMATRIX Scale(float s)
{
	D3DMATRIX m{};
	m._11 = m._22 = m._33 = s;
	m._44 = 1.0f;
	return m;
}

bool Is(Device *dev, D3DTRANSFORMSTATETYPE state, float s)
{
	D3DMATRIX got{};
	const D3DMATRIX want = Scale(s);
	return SUCCEEDED(dev->GetTransform(state, &got)) && memcmp(&got, &want, sizeof(want)) == 0;
}

Device *g_dev;
bool    g_armed;
HRESULT g_nested;

void BeginOnce()
{
	if (!g_armed) return;
	g_armed  = false;
	g_nested = g_dev->BeginStateBlock();
}
}

int main()
{
	auto *dev = new Device(nullptr, nullptr, {}, 0, D3DDEVTYPE_HAL, 0);
	auto *cmd = new FrameCmdBuffer;
	cmd->Reset(1);
	Record(Fixture{}, dev, cmd);
	const D3DMATRIX two = Scale(2.0f), three = Scale(3.0f), five = Scale(5.0f);
	for (const auto state : { D3DTS_WORLD, D3DTS_VIEW, D3DTS_PROJECTION, D3DTS_TEXTURE0 }) {
		IDirect3DStateBlock9 *block = nullptr;
		dev->SetTransform(state, &two);
		if (FAILED(dev->BeginStateBlock())) return 2;
		dev->MultiplyTransform(state, &three);
		if (FAILED(dev->EndStateBlock(&block)) || !block) return 3;
		Check(Is(dev, state, 6.0f), "MultiplyTransform changes the device while recording");
		dev->SetTransform(state, &five);
		block->Apply();
		Check(Is(dev, state, 5.0f), "the block does not hold the product");
		block->Release();

		if (FAILED(dev->BeginStateBlock())) return 4;
		dev->SetTransform(state, &three);
		dev->MultiplyTransform(state, &two);
		if (FAILED(dev->EndStateBlock(&block)) || !block) return 5;
		Check(Is(dev, state, 10.0f), "the recorded matrix is not used as the source");
		block->Apply();
		Check(Is(dev, state, 3.0f), "SetTransform is still recorded");
		block->Release();
	}

	// VIEW and PROJECTION run a flush callback, which must still see the recording.
	g_dev = dev;
	dev->SetRetainedCallbacks(BeginOnce, nullptr);
	for (const auto state : { D3DTS_VIEW, D3DTS_PROJECTION }) {
		IDirect3DStateBlock9 *block = nullptr;
		dev->SetTransform(state, &two);
		if (FAILED(dev->BeginStateBlock())) return 6;
		dev->SetRenderState(D3DRS_TEXTUREFACTOR, 7u);
		g_armed = true;
		dev->MultiplyTransform(state, &three);
		Check(!g_armed && g_nested == D3DERR_INVALIDCALL, "a nested recording is refused inside MultiplyTransform");
		Check(Is(dev, state, 6.0f), "the live matrix is still multiplied");
		if (FAILED(dev->EndStateBlock(&block)) || !block) return 7;
		dev->SetRenderState(D3DRS_TEXTUREFACTOR, 1u);
		block->Apply();
		DWORD factor = 0;
		dev->GetRenderState(D3DRS_TEXTUREFACTOR, &factor);
		Check(factor == 7u, "the first recording is kept");
		block->Release();
	}
	dev->SetRetainedCallbacks(nullptr, nullptr);
	cmd->ReleaseRetained();
	Record(Fixture{}, dev, nullptr);
	delete cmd;
	dev->Release();
	return failures != 0;
}
