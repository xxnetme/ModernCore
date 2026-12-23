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

	// What GetVertexDeclaration returned for SetFVF(XYZBn | last) on the Direct3D 9 runtime: weight type, index type.
	constexpr BYTE kNone = D3DDECLTYPE_UNUSED;
	struct Native { BYTE weight, index; };
	constexpr Native kNative[5][3] = {
		{ { D3DDECLTYPE_FLOAT1, kNone }, { kNone, D3DDECLTYPE_UBYTE4 }, { kNone, D3DDECLTYPE_D3DCOLOR } },
		{ { D3DDECLTYPE_FLOAT2, kNone }, { D3DDECLTYPE_FLOAT1, D3DDECLTYPE_UBYTE4 }, { D3DDECLTYPE_D3DCOLOR, D3DDECLTYPE_UBYTE4 } },
		{ { D3DDECLTYPE_FLOAT3, kNone }, { D3DDECLTYPE_FLOAT2, D3DDECLTYPE_UBYTE4 }, { D3DDECLTYPE_FLOAT2, D3DDECLTYPE_D3DCOLOR } },
		{ { D3DDECLTYPE_FLOAT4, kNone }, { D3DDECLTYPE_FLOAT3, D3DDECLTYPE_UBYTE4 }, { D3DDECLTYPE_FLOAT3, D3DDECLTYPE_D3DCOLOR } },
		{ { D3DDECLTYPE_FLOAT4, D3DDECLTYPE_FLOAT1 }, { D3DDECLTYPE_FLOAT4, D3DDECLTYPE_UBYTE4 }, { D3DDECLTYPE_FLOAT4, D3DDECLTYPE_D3DCOLOR } },
	};
	constexpr DWORD kLast[3] = { 0u, D3DFVF_LASTBETA_UBYTE4, D3DFVF_LASTBETA_D3DCOLOR };
	for (DWORD values = 1; values <= 5u; ++values)
		for (int last = 0; last < 3; ++last) {
			const DWORD fvf = (D3DFVF_XYZB1 + (values - 1u) * 2u) | kLast[last] | D3DFVF_DIFFUSE;
			const Native want = kNative[values - 1u][last];
			const WORD end = static_cast<WORD>(12u + values * 4u);
			bool ok = Declares(dev, fvf, D3DDECLUSAGE_COLOR, D3DDECLTYPE_D3DCOLOR, end);
			if (want.weight != kNone) ok &= Declares(dev, fvf, D3DDECLUSAGE_BLENDWEIGHT, want.weight, 12);
			else for (WORD type = 0; type < kNone; ++type) ok &= !Declares(dev, fvf, D3DDECLUSAGE_BLENDWEIGHT, static_cast<BYTE>(type), 12);
			if (want.index != kNone) ok &= Declares(dev, fvf, D3DDECLUSAGE_BLENDINDICES, want.index, static_cast<WORD>(end - 4u));
			char name[64];
			std::snprintf(name, sizeof(name), "XYZB%lu with last value %04lX", values, kLast[last]);
			Check(ok, name);
		}

	D3D11_TEXTURE2D_DESC td{ 4u, 4u, 1u, 1u, DXGI_FORMAT_B8G8R8A8_UNORM, { 1u, 0u }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0u, 0u };
	ID3D11Texture2D *rt = nullptr, *readback = nullptr;
	ID3D11RenderTargetView *rtv = nullptr;
	if (FAILED(warp->CreateTexture2D(&td, nullptr, &rt)) || FAILED(warp->CreateRenderTargetView(rt, nullptr, &rtv))) return 4;
	td.BindFlags = 0u;
	td.Usage = D3D11_USAGE_STAGING;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	if (FAILED(warp->CreateTexture2D(&td, nullptr, &readback))) return 5;

	auto *exec = new D3D11Executor;
	if (!exec->Init(warp, ctx)) return 7;
	dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
	dev->SetRenderState(D3DRS_ZENABLE, FALSE);
	dev->SetTextureStageState(0u, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0u, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
	dev->SetTextureStageState(0u, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
	dev->SetTextureStageState(0u, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
	const float scale[4] = { 1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f, 1.0f / 255.0f };
	dev->SetVertexShaderConstantF(0, scale, 1);
	const float corners[3][3] = { { -1, -1, 0.5f }, { -1, 3, 0.5f }, { 3, -1, 0.5f } };
	// Draws one triangle whose vertices all carry the given values after the position and reads a pixel back.
	auto draw = [&](const DWORD *code, DWORD fvf, const DWORD *values, UINT count) -> DWORD {
		IDirect3DVertexShader9 *vs = nullptr;
		if (FAILED(dev->CreateVertexShader(code, &vs)) || !vs) return 0u;
		DWORD verts[3 * 8]{};
		for (UINT v = 0; v < 3u; ++v) {
			memcpy(&verts[v * (3u + count)], corners[v], sizeof(corners[v]));
			memcpy(&verts[v * (3u + count) + 3u], values, count * sizeof(DWORD));
		}
		dev->SetFVF(fvf);
		dev->SetVertexShader(vs);
		cmd->Emit(CmdOp::SetTargets, CmdSetTargets{ rtv, nullptr, nullptr, nullptr, 4, 4 });
		cmd->Emit(CmdOp::SetViewport, CmdSetViewport{ { 0, 0, 4, 4, 0, 1 } });
		dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1u, verts, (3u + count) * sizeof(DWORD));
		exec->Execute(*cmd, false, nullptr, rtv);
		ctx->CopyResource(readback, rt);
		D3D11_MAPPED_SUBRESOURCE map{};
		DWORD pixel = 0;
		if (SUCCEEDED(ctx->Map(readback, 0u, D3D11_MAP_READ, 0u, &map))) {
			memcpy(&pixel, static_cast<const uint8_t *>(map.pData) + map.RowPitch * 2u + 8u, sizeof(pixel));
			ctx->Unmap(readback, 0u);
		}
		dev->SetVertexShader(nullptr);
		vs->Release();
		std::printf("pixel=0x%08lX\n", pixel);
		return pixel;
	};

	// The shader writes the weights and the point size to the color.
	const DWORD weightsAndSize[] = { D3DVS_VERSION(2, 0),
		0x0200001Fu, 0x80000000u, 0x900F0000u, // dcl_position v0
		0x0200001Fu, 0x80000001u, 0x900F0001u, // dcl_blendweight v1
		0x0200001Fu, 0x80000004u, 0x900F0002u, // dcl_psize v2
		0x02000001u, 0xC00F0000u, 0x90E40000u, // mov oPos, v0
		0x02000001u, 0xD0030000u, 0x90E40001u, // mov oD0.xy, v1
		0x02000001u, 0xD00C0000u, 0x90000002u, // mov oD0.zw, v2.x
		D3DSIO_END };
	const float floats[3] = { 0.2f, 0.4f, 1.0f };
	DWORD data[3];
	memcpy(data, floats, sizeof(floats));
	Check(draw(weightsAndSize, D3DFVF_XYZB2 | D3DFVF_PSIZE, data, 3u) == 0xFF3366FFu, "a vertex shader reads the weights and the point size");

	const DWORD indices[] = { D3DVS_VERSION(2, 0),
		0x0200001Fu, 0x80000000u, 0x900F0000u, // dcl_position v0
		0x0200001Fu, 0x80000002u, 0x900F0001u, // dcl_blendindices v1
		0x02000001u, 0xC00F0000u, 0x90E40000u, // mov oPos, v0
		0x03000005u, 0xD00F0000u, 0x90E40001u, 0xA0E40000u, // mul oD0, v1, c0
		D3DSIO_END };
	// UBYTE4 reads bytes 0x11, 0x22, 0x33, 0x44 as x, y, z, w; the pixel stores them as A, R, G, B.
	const DWORD packed[2] = { 0x80402010u, 0x44332211u };
	Check(draw(indices, D3DFVF_XYZB2 | D3DFVF_LASTBETA_UBYTE4, packed, 2u) == 0x44112233u, "byte indices after a float weight");
	Check(draw(indices, D3DFVF_XYZB2 | D3DFVF_LASTBETA_D3DCOLOR, packed, 2u) == 0x44112233u, "byte indices after a packed weight");
	const DWORD weights[] = { D3DVS_VERSION(2, 0),
		0x0200001Fu, 0x80000000u, 0x900F0000u, // dcl_position v0
		0x0200001Fu, 0x80000001u, 0x900F0001u, // dcl_blendweight v1
		0x02000001u, 0xC00F0000u, 0x90E40000u, // mov oPos, v0
		0x02000001u, 0xD00F0000u, 0x90E40001u, // mov oD0, v1
		D3DSIO_END };
	Check(draw(weights, D3DFVF_XYZB2 | D3DFVF_LASTBETA_D3DCOLOR, packed, 2u) == 0x80402010u, "a packed weight");
	exec->Shutdown();
	delete exec;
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
