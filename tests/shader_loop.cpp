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
#include "gfx/d3d11_shaders.h"
#include <cmath>
#include <cstdio>
#include <d3d9types.h>
#include <vector>

// Runs a transpiled vertex shader and reads its first texture coordinate back through stream output.
static bool Run(ID3D11Device *dev, ID3D11DeviceContext *ctx, const char *name, const std::vector<DWORD> &code, float want)
{
	mc::gfx::TranspiledShader ts{};
	if (!mc::gfx::TranspileD3D9Shader(dev, code.data(), code.size(), ts) || !ts.vs) {
		std::printf("FAIL %s: not transpiled\n", name);
		return false;
	}
	const D3D11_SO_DECLARATION_ENTRY so{ 0, "TEXCOORD", 0, 0, 4, 0 };
	const UINT stride = 16, zero = 0;
	ID3D11GeometryShader *gs = nullptr;
	ID3D11Buffer *out = nullptr, *staging = nullptr;
	D3D11_BUFFER_DESC bd{ 256, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0, 0, 0 };
	bool ok = SUCCEEDED(dev->CreateGeometryShaderWithStreamOutput(ts.dxbc.data(), ts.dxbc.size(), &so, 1, &stride, 1,
	                                                              D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &gs)) &&
	          SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &out));
	bd.Usage = D3D11_USAGE_STAGING; bd.BindFlags = 0; bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	ok = ok && SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &staging));
	float got = -1.0f;
	if (ok) {
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
		ctx->VSSetShader(ts.vs, nullptr, 0);
		ctx->GSSetShader(gs, nullptr, 0);
		ctx->SOSetTargets(1, &out, &zero);
		ctx->Draw(1, 0);
		ID3D11Buffer *none = nullptr;
		ctx->SOSetTargets(1, &none, &zero);
		ctx->CopyResource(staging, out);
		D3D11_MAPPED_SUBRESOURCE map{};
		ok = SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map));
		if (ok) { got = *static_cast<const float *>(map.pData); ctx->Unmap(staging, 0); }
	}
	ok = ok && std::fabs(got - want) < 0.01f;
	std::printf("%s %s: %.1f, expected %.1f\n", ok ? "PASS" : "FAIL", name, got, want);
	return ok;
}

int main()
{
	ID3D11Device *dev = nullptr;
	ID3D11DeviceContext *ctx = nullptr;
	const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) return 2;
	// c[n] = n in every channel.
	static float c[256][4];
	for (int i = 0; i < 256; ++i) for (float &v : c[i]) v = static_cast<float>(i);
	const D3D11_BUFFER_DESC bd{ sizeof(c), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
	const D3D11_SUBRESOURCE_DATA init{ c, 0, 0 };
	ID3D11Buffer *consts = nullptr;
	if (FAILED(dev->CreateBuffer(&bd, &init, &consts))) return 2;
	ctx->VSSetConstantBuffers(0, 1, &consts);

	constexpr DWORD dstR0 = 0x800F0000u, srcR0 = 0x80E40000u, srcC0 = 0xA0E40000u, relative = 1u << 13;
	constexpr DWORD oPos = 0xC00F0000u, oT0 = 0xE00F0000u, i0 = 0xF0E40000u, aL = 0xF0E40800u;
	auto op = [](DWORD code, DWORD params) { return code | (params << 24); };
	auto shader = [&](int count, int start, int step) {
		return std::vector<DWORD>{ D3DVS_VERSION(2, 0),
			op(D3DSIO_DEFI, 5), 0xF00F0000u, static_cast<DWORD>(count), static_cast<DWORD>(start), static_cast<DWORD>(step), 0u,
			op(D3DSIO_MOV, 2), dstR0, srcC0,
			op(D3DSIO_LOOP, 2), aL, i0,
			op(D3DSIO_ADD, 4), dstR0, srcR0, srcC0 | 10u | relative, aL,
			op(D3DSIO_ENDLOOP, 0),
			op(D3DSIO_MOV, 2), oT0, srcR0, op(D3DSIO_MOV, 2), oPos, srcR0, D3DSIO_END };
	};
	bool ok = Run(dev, ctx, "loop 4 from 2 step 1", shader(4, 2, 1), 12.f + 13.f + 14.f + 15.f);
	ok &= Run(dev, ctx, "loop 3 from 0 step 5", shader(3, 0, 5), 10.f + 15.f + 20.f);
	ok &= Run(dev, ctx, "loop 0", shader(0, 0, 1), 0.f);
	return ok ? 0 : 1;
}
