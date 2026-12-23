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

bool Declares(Device *dev, DWORD fvf, BYTE usage, BYTE type, WORD offset)
{
	IDirect3DVertexDeclaration9 *decl = nullptr;
	if (FAILED(dev->SetFVF(fvf)) || FAILED(dev->GetVertexDeclaration(&decl)) || !decl) return false;
	D3DVERTEXELEMENT9 elems[MAXD3DDECLLENGTH + 1]{};
	UINT count = 0;
	decl->GetDeclaration(elems, &count);
	decl->Release();
	for (UINT i = 0; i < count && elems[i].Stream != 0xFF; ++i)
		if (elems[i].Usage == usage && elems[i].UsageIndex == 0) return elems[i].Type == type && elems[i].Offset == offset;
	return false;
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

	constexpr DWORD kFvf = D3DFVF_XYZB3 | D3DFVF_LASTBETA_UBYTE4 | D3DFVF_NORMAL | D3DFVF_PSIZE | D3DFVF_DIFFUSE | D3DFVF_TEX1;
	Check(Declares(dev, kFvf, D3DDECLUSAGE_BLENDWEIGHT, D3DDECLTYPE_FLOAT2, 12), "two weights");
	Check(Declares(dev, kFvf, D3DDECLUSAGE_BLENDINDICES, D3DDECLTYPE_UBYTE4, 20), "packed indices");
	Check(Declares(dev, kFvf, D3DDECLUSAGE_NORMAL, D3DDECLTYPE_FLOAT3, 24), "the normal keeps its offset");
	Check(Declares(dev, kFvf, D3DDECLUSAGE_PSIZE, D3DDECLTYPE_FLOAT1, 36), "point size");
	Check(Declares(dev, kFvf, D3DDECLUSAGE_COLOR, D3DDECLTYPE_D3DCOLOR, 40), "the color keeps its offset");
	Check(Declares(dev, D3DFVF_XYZB4, D3DDECLUSAGE_BLENDWEIGHT, D3DDECLTYPE_FLOAT4, 12), "four weights without indices");
	Check(Declares(dev, D3DFVF_XYZB5, D3DDECLUSAGE_BLENDINDICES, D3DDECLTYPE_FLOAT1, 28), "XYZB5 ends with an index");

	D3D11_TEXTURE2D_DESC td{ 4u, 4u, 1u, 1u, DXGI_FORMAT_B8G8R8A8_UNORM, { 1u, 0u }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0u, 0u };
	ID3D11Texture2D *rt = nullptr, *readback = nullptr;
	ID3D11RenderTargetView *rtv = nullptr;
	if (FAILED(warp->CreateTexture2D(&td, nullptr, &rt)) || FAILED(warp->CreateRenderTargetView(rt, nullptr, &rtv))) return 4;
	td.BindFlags = 0u;
	td.Usage = D3D11_USAGE_STAGING;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	if (FAILED(warp->CreateTexture2D(&td, nullptr, &readback))) return 5;

	// The shader writes the weights and the point size to the color.
	const DWORD code[] = { D3DVS_VERSION(2, 0),
		0x0200001Fu, 0x80000000u, 0x900F0000u, // dcl_position v0
		0x0200001Fu, 0x80000001u, 0x900F0001u, // dcl_blendweight v1
		0x0200001Fu, 0x80000004u, 0x900F0002u, // dcl_psize v2
		0x02000001u, 0xC00F0000u, 0x90E40000u, // mov oPos, v0
		0x02000001u, 0xD0030000u, 0x90E40001u, // mov oD0.xy, v1
		0x02000001u, 0xD00C0000u, 0x90000002u, // mov oD0.zw, v2.x
		D3DSIO_END };
	IDirect3DVertexShader9 *vs = nullptr;
	if (FAILED(dev->CreateVertexShader(code, &vs)) || !vs) return 6;
	struct Vertex { float x, y, z, w0, w1, size; };
	const Vertex tri[3] = { { -1, -1, 0.5f, 0.2f, 0.4f, 1.0f }, { -1, 3, 0.5f, 0.2f, 0.4f, 1.0f }, { 3, -1, 0.5f, 0.2f, 0.4f, 1.0f } };
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	dev->SetTextureStageState(0u, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0u, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	dev->SetTextureStageState(0u, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0u, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
	dev->SetFVF(D3DFVF_XYZB2 | D3DFVF_PSIZE);
	dev->SetVertexShader(vs);
	cmd->Emit(CmdOp::SetTargets, CmdSetTargets{ rtv, nullptr, nullptr, nullptr, 4, 4 });
	cmd->Emit(CmdOp::SetViewport, CmdSetViewport{ { 0, 0, 4, 4, 0, 1 } });
	dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1u, tri, sizeof(Vertex));
	auto *exec = new D3D11Executor;
	if (!exec->Init(warp, ctx)) return 7;
	exec->Execute(*cmd, false, nullptr, rtv);
	ctx->CopyResource(readback, rt);
	D3D11_MAPPED_SUBRESOURCE map{};
	if (FAILED(ctx->Map(readback, 0u, D3D11_MAP_READ, 0u, &map))) return 8;
	DWORD pixel = 0;
	memcpy(&pixel, static_cast<const uint8_t *>(map.pData) + map.RowPitch * 2u + 8u, sizeof(pixel));
	ctx->Unmap(readback, 0u);
	std::printf("pixel=0x%08lX\n", pixel);
	Check(pixel == 0xFF3366FFu, "a vertex shader reads the weights and the point size");
	exec->Shutdown();
	delete exec;
	dev->SetVertexShader(nullptr);
	vs->Release();
	readback->Release();
	rtv->Release();
	rt->Release();

	cmd->ReleaseRetained();
	Attach(Fixture{}, *dev, nullptr, nullptr);
	delete cmd;
	dev->Release();
	ctx->Release();
	warp->Release();
	return g_failures != 0;
}
