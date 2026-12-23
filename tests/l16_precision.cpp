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

constexpr UINT kW = 256u, kH = 256u; // Every 16-bit level once.

struct Gpu {
	ID3D11Device *dev = nullptr;
	ID3D11DeviceContext *ctx = nullptr;
	ID3D11Texture2D *rt = nullptr, *staging = nullptr;
	ID3D11RenderTargetView *rtv = nullptr;
};

// Compares the 16-bit pixels of a texture with the levels 0..65535 in reading order.
void CheckLevels(const Gpu &gpu, ID3D11Texture2D *tex, const char *name)
{
	gpu.ctx->CopySubresourceRegion(gpu.staging, 0, 0, 0, 0, tex, 0, nullptr);
	D3D11_MAPPED_SUBRESOURCE map{};
	if (FAILED(gpu.ctx->Map(gpu.staging, 0, D3D11_MAP_READ, 0, &map))) { Check(false, "map"); return; }
	UINT wrong = 0;
	for (UINT i = 0; i < kW * kH; ++i) {
		uint16_t px[4];
		memcpy(px, static_cast<const uint8_t *>(map.pData) + (i / kW) * map.RowPitch + (i % kW) * 8u, sizeof(px));
		if (px[0] != i || px[1] != i || px[2] != i || px[3] != 0xFFFFu) {
			if (!wrong++) std::printf("%s: level %u is %u %u %u %u\n", name, i, px[0], px[1], px[2], px[3]);
		}
	}
	gpu.ctx->Unmap(gpu.staging, 0);
	Check(wrong == 0, name);
}
}

int main()
{
	Gpu gpu;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
	                             D3D11_SDK_VERSION, &gpu.dev, nullptr, &gpu.ctx))) return 2;
	auto *dev = new Device(nullptr, nullptr, {}, 0, D3DDEVTYPE_HAL, 0);
	auto *cmd = new FrameCmdBuffer;
	cmd->Reset(1);
	Attach(Fixture{}, *dev, gpu.dev, cmd);
	D3D11_TEXTURE2D_DESC td{ kW, kH, 1u, 1u, DXGI_FORMAT_R16G16B16A16_UNORM, { 1u, 0u }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0u, 0u };
	if (FAILED(gpu.dev->CreateTexture2D(&td, nullptr, &gpu.rt)) || FAILED(gpu.dev->CreateRenderTargetView(gpu.rt, nullptr, &gpu.rtv))) return 3;
	td.BindFlags = 0u;
	td.Usage = D3D11_USAGE_STAGING;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	if (FAILED(gpu.dev->CreateTexture2D(&td, nullptr, &gpu.staging))) return 4;

	IDirect3DTexture9 *tex = nullptr;
	if (FAILED(dev->CreateTexture(kW, kH, 1, 0, D3DFMT_L16, D3DPOOL_MANAGED, &tex, nullptr)) || !tex) return 5;
	D3DLOCKED_RECT lr{};
	if (FAILED(tex->LockRect(0, &lr, nullptr, 0)) || !lr.pBits) return 6;
	for (UINT i = 0; i < kW * kH; ++i) {
		const uint16_t level = static_cast<uint16_t>(i);
		memcpy(static_cast<uint8_t *>(lr.pBits) + (i / kW) * lr.Pitch + (i % kW) * 2u, &level, sizeof(level));
	}
	if (FAILED(tex->UnlockRect(0))) return 7;

	struct Vertex { float x, y, z, u, v; };
	const Vertex tri[3] = { { -1, 1, 0.5f, 0, 0 }, { 3, 1, 0.5f, 2, 0 }, { -1, -3, 0.5f, 0, 2 } };
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	dev->SetTexture(0u, tex);
	dev->SetSamplerState(0u, D3DSAMP_MINFILTER, D3DTEXF_POINT);
	dev->SetSamplerState(0u, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
	const DWORD ps[] = { D3DPS_VERSION(2, 0),
		0x0200001Fu, 0x80000000u, 0xB00F0000u, // dcl t0
		0x0200001Fu, 0x90000000u, 0xA00F0800u, // dcl_2d s0
		0x03000042u, 0x800F0000u, 0xB0E40000u, 0xA0E40800u, // texld r0, t0, s0
		0x02000001u, 0x800F0800u, 0x80E40000u, // mov oC0, r0
		D3DSIO_END };
	IDirect3DPixelShader9 *shader = nullptr;
	if (FAILED(dev->CreatePixelShader(ps, &shader)) || !shader) return 8;
	dev->SetPixelShader(shader);
	dev->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1);
	cmd->Emit(CmdOp::SetTargets, CmdSetTargets{ gpu.rtv, nullptr, nullptr, nullptr, kW, kH });
	cmd->Emit(CmdOp::SetViewport, CmdSetViewport{ { 0, 0, kW, kH, 0, 1 } });
	dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1u, tri, sizeof(Vertex));
	auto *exec = new D3D11Executor;
	if (!exec->Init(gpu.dev, gpu.ctx)) return 9;
	exec->Execute(*cmd, false, nullptr, gpu.rtv);

	auto *proxy = static_cast<D11Texture9 *>(tex);
	CheckLevels(gpu, proxy->D3DTex(), "every level reaches the texture");
	CheckLevels(gpu, gpu.rt, "a shader samples (l, l, l, 1) with all 65536 levels");
	proxy->RebuildForNewDevice(nullptr, nullptr);
	Check(proxy->RebuildForNewDevice(gpu.dev, gpu.ctx), "rebuild after a device loss");
	CheckLevels(gpu, proxy->D3DTex(), "the levels survive it");
	HDC dc = nullptr;
	IDirect3DSurface9 *surface = nullptr;
	tex->GetSurfaceLevel(0, &surface);
	Check(surface && FAILED(surface->GetDC(&dc)) && !dc, "GDI cannot draw into L16");
	if (surface) surface->Release();

	exec->Shutdown();
	delete exec;
	dev->SetPixelShader(nullptr);
	dev->SetTexture(0u, nullptr);
	shader->Release();
	tex->Release();
	cmd->ReleaseRetained();
	Attach(Fixture{}, *dev, nullptr, nullptr);
	delete cmd;
	dev->Release();
	gpu.staging->Release();
	gpu.rtv->Release();
	gpu.rt->Release();
	gpu.ctx->Release();
	gpu.dev->Release();
	return g_failures != 0;
}
