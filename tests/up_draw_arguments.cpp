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

	const float tri[9]{};
	const WORD indices[3]{ 0, 1, 2 };
	const size_t before = cmd->CmdBytes();
	Check(dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, 0) == D3DERR_INVALIDCALL, "zero stride");
	Check(dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, nullptr, 12) == D3DERR_INVALIDCALL, "no vertices");
	Check(dev->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, 3, 1, indices, D3DFMT_INDEX16, tri, 0) == D3DERR_INVALIDCALL,
	      "indexed: zero stride");
	Check(dev->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, 3, 1, nullptr, D3DFMT_INDEX16, tri, 12) == D3DERR_INVALIDCALL,
	      "indexed: no indices");
	Check(dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 0, tri, 0) == D3DERR_INVALIDCALL, "zero stride with no primitives");
	Check(dev->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, 3, 0, indices, D3DFMT_INDEX16, tri, 0) == D3DERR_INVALIDCALL,
	      "indexed: zero stride with no primitives");
	Check(dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 0, tri, 12) == D3D_OK, "an empty draw with a stride is accepted");
	Check(dev->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, 3, 0, indices, D3DFMT_INDEX16, tri, 12) == D3D_OK,
	      "indexed: an empty draw with a stride is accepted");
	Check(cmd->CmdBytes() == before, "nothing is recorded");

	cmd->ReleaseRetained();
	Attach(Fixture{}, *dev, nullptr, nullptr);
	delete cmd;
	dev->Release();
	ctx->Release();
	warp->Release();
	return g_failures != 0;
}
