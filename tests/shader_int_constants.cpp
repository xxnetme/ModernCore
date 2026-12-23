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
#include "gfx/d3d11_device9.h"
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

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

struct BufferFixture {
	friend ID3D11Buffer *&VertexInts(BufferFixture, D3D11Executor *);
};
template<auto Ints>
struct BufferAccess {
	friend ID3D11Buffer *&VertexInts(BufferFixture, D3D11Executor *exec) { return (exec->*Ints).cb; }
};
template struct BufferAccess<&D3D11Executor::m_vsIntCb>;

// Refuses to map one buffer a given number of times.
using MapFn = HRESULT(STDMETHODCALLTYPE *)(ID3D11DeviceContext *, ID3D11Resource *, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE *);
MapFn         g_map;
ID3D11Buffer *g_failBuffer;
int           g_failMaps, g_failedMaps;
HRESULT STDMETHODCALLTYPE FailingMap(ID3D11DeviceContext *ctx, ID3D11Resource *res, UINT sub, D3D11_MAP type, UINT flags,
                                     D3D11_MAPPED_SUBRESOURCE *out)
{
	if (res == g_failBuffer && g_failMaps > 0) {
		--g_failMaps;
		++g_failedMaps;
		return E_OUTOFMEMORY;
	}
	return g_map(ctx, res, sub, type, flags, out);
}

constexpr DWORD kDstR0 = 0x800F0000u, kR0 = 0x80E40000u, kC0 = 0xA0E40000u, kI0 = 0xF0E40000u, kAL = 0xF0E40800u;
constexpr DWORD kRelative = 1u << 13;

int failures;
void Check(bool ok, const char *msg)
{
	if (!ok) {
		printf("FAIL %s\n", msg);
		++failures;
	}
}

constexpr DWORD Op(DWORD code, DWORD params)
{
	return code | (params << 24);
}

// Sums c[10 + aL] over the i0 loop, then adds c1 i1.x times.
const std::vector<DWORD> kVs = { D3DVS_VERSION(2, 0),
	Op(D3DSIO_DCL, 2), 0x80000000u, 0x900F0000u,
	Op(D3DSIO_MOV, 2), kDstR0, kC0,
	Op(D3DSIO_LOOP, 2), kAL, kI0,
	Op(D3DSIO_ADD, 4), kDstR0, kR0, kC0 | 10u | kRelative, kAL,
	Op(D3DSIO_ENDLOOP, 0),
	Op(D3DSIO_REP, 1), kI0 | 1u,
	Op(D3DSIO_ADD, 3), kDstR0, kR0, kC0 | 1u,
	Op(D3DSIO_ENDREP, 0),
	Op(D3DSIO_MOV, 2), 0xD00F0000u, kR0,
	Op(D3DSIO_MOV, 2), 0xC00F0000u, 0x90E40000u, D3DSIO_END };

// Adds c1 i0.x times, then c2 i1.x times. i2 has a defi, which wins over any value set by the application.
const std::vector<DWORD> kPs = { D3DPS_VERSION(3, 0),
	Op(D3DSIO_DEFI, 5), 0xF00F0002u, 1u, 0u, 0u, 0u,
	Op(D3DSIO_MOV, 2), kDstR0, kC0,
	Op(D3DSIO_REP, 1), kI0,
	Op(D3DSIO_ADD, 3), kDstR0, kR0, kC0 | 1u,
	Op(D3DSIO_ENDREP, 0),
	Op(D3DSIO_REP, 1), kI0 | 1u,
	Op(D3DSIO_ADD, 3), kDstR0, kR0, kC0 | 2u,
	Op(D3DSIO_ENDREP, 0),
	Op(D3DSIO_REP, 1), kI0 | 2u,
	Op(D3DSIO_ADD, 3), kDstR0, kR0, kC0 | 1u,
	Op(D3DSIO_ENDREP, 0),
	Op(D3DSIO_MOV, 2), 0x800F0800u, kR0, D3DSIO_END };

struct Target {
	ID3D11Texture2D *rt = nullptr, *readback = nullptr;
	ID3D11RenderTargetView *rtv = nullptr;
};

void DrawAt(Device *dev, FrameCmdBuffer *cmd, DWORD x)
{
	constexpr float tri[9] = { -1, -1, 0.5f, -1, 3, 0.5f, 3, -1, 0.5f };
	cmd->Emit(CmdOp::SetViewport, CmdSetViewport{ { x, 0, 4, 4, 0, 1 } });
	dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, 3 * sizeof(float));
}

// Runs the frame, then replays it, and compares the red channel of each 4x4 tile.
void Expect(D3D11Executor *exec, ID3D11DeviceContext *ctx, FrameCmdBuffer *cmd, const Target &t,
            const std::vector<unsigned> &want, const char *name)
{
	for (const bool replay : { false, true }) {
		const float clear[4]{};
		ctx->ClearRenderTargetView(t.rtv, clear);
		exec->Execute(*cmd, replay, nullptr, t.rtv);
		ctx->CopyResource(t.readback, t.rt);
		D3D11_MAPPED_SUBRESOURCE map{};
		if (FAILED(ctx->Map(t.readback, 0, D3D11_MAP_READ, 0, &map))) {
			Check(false, "map");
			return;
		}
		for (size_t i = 0; i < want.size(); ++i) {
			const unsigned got = static_cast<const uint8_t *>(map.pData)[2 * map.RowPitch + (i * 4 + 2) * 4];
			if (got != want[i]) printf("%s draw=%zu replay=%d got=%u expected=%u\n", name, i, replay, got, want[i]);
			Check(got == want[i], name);
		}
		ctx->Unmap(t.readback, 0);
	}
}

unsigned RedAt(ID3D11DeviceContext *ctx, const Target &t, UINT tile)
{
	ctx->CopyResource(t.readback, t.rt);
	D3D11_MAPPED_SUBRESOURCE map{};
	if (FAILED(ctx->Map(t.readback, 0, D3D11_MAP_READ, 0, &map))) return 999u;
	const unsigned red = static_cast<const uint8_t *>(map.pData)[2 * map.RowPitch + (tile * 4 + 2) * 4];
	ctx->Unmap(t.readback, 0);
	return red;
}

// The buffer holds other counts from the frame before. The first draw cannot write it, the second one has the same counts.
void CheckLostUpload(Device *dev, D3D11Executor *exec, ID3D11DeviceContext *ctx, FrameCmdBuffer *cmd, const Target &t)
{
	const int counts[8] = { 4, 2, 1, 0, 3, 0, 0, 0 };
	cmd->ReleaseRetained();
	cmd->Reset(2);
	cmd->Emit(CmdOp::SetTargets, CmdSetTargets{ t.rtv, nullptr, nullptr, nullptr, 16, 4 });
	const int before[8] = { 3, 0, 5, 0, 0, 0, 0, 0 };
	dev->SetVertexShaderConstantI(0, before, 2);
	DrawAt(dev, cmd, 8);
	dev->SetVertexShaderConstantI(0, counts, 2);
	DrawAt(dev, cmd, 0);
	DrawAt(dev, cmd, 4);
	const float clear[4]{};
	exec->Execute(*cmd, false, nullptr, t.rtv); // Leaves the later counts in the buffer.
	ctx->ClearRenderTargetView(t.rtv, clear);

	void **slot = *reinterpret_cast<void ***>(ctx) + 14; // ID3D11DeviceContext::Map
	DWORD protect = 0;
	VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protect);
	g_map = reinterpret_cast<MapFn>(*slot);
	*slot = reinterpret_cast<void *>(&FailingMap);
	g_failBuffer = VertexInts(BufferFixture{}, exec);
	g_failMaps = 1;
	exec->Execute(*cmd, false, nullptr, t.rtv);
	*slot = reinterpret_cast<void *>(g_map);
	VirtualProtect(slot, sizeof(*slot), protect, &protect);
	Check(g_failedMaps == 1, "one write of the integers fails");
	const unsigned lost = RedAt(ctx, t, 2), next = RedAt(ctx, t, 0), same = RedAt(ctx, t, 1);
	printf("lost=%u next=%u same=%u\n", lost, next, same);
	Check(lost == 0u, "the draw without its counts is skipped");
	Check(next == 57u && same == 57u, "later draws write their counts again");

	// The same counts on both sides of the failure.
	cmd->ReleaseRetained();
	cmd->Reset(3);
	cmd->Emit(CmdOp::SetTargets, CmdSetTargets{ t.rtv, nullptr, nullptr, nullptr, 16, 4 });
	dev->SetVertexShaderConstantI(0, before, 2);
	DrawAt(dev, cmd, 0);
	DrawAt(dev, cmd, 4);
	ctx->ClearRenderTargetView(t.rtv, clear);
	VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protect);
	*slot = reinterpret_cast<void *>(&FailingMap);
	g_failMaps = 1;
	exec->Execute(*cmd, false, nullptr, t.rtv);
	*slot = reinterpret_cast<void *>(g_map);
	VirtualProtect(slot, sizeof(*slot), protect, &protect);
	Check(RedAt(ctx, t, 0) == 0u && RedAt(ctx, t, 1) == 45u, "the same counts are written again after a failure");

	ID3D11Buffer *const kept = std::exchange(VertexInts(BufferFixture{}, exec), nullptr);
	ctx->ClearRenderTargetView(t.rtv, clear);
	exec->Execute(*cmd, false, nullptr, t.rtv);
	Check(RedAt(ctx, t, 0) == 0u && RedAt(ctx, t, 1) == 0u, "nothing is drawn without the buffer");
	VertexInts(BufferFixture{}, exec) = kept;
	exec->Execute(*cmd, false, nullptr, t.rtv);
	Check(RedAt(ctx, t, 0) == 45u, "drawing resumes with it");
}

void CheckStateBlocks(Device *dev)
{
	const int a[4] = { 1, 2, 3, 4 }, b[4] = { 5, 6, 7, 8 };
	int got[4]{};
	IDirect3DStateBlock9 *recorded = nullptr, *all = nullptr;
	dev->SetVertexShaderConstantI(3, a, 1);
	dev->SetPixelShaderConstantI(15, a, 1);
	dev->BeginStateBlock();
	dev->SetVertexShaderConstantI(3, b, 1);
	dev->SetPixelShaderConstantI(15, b, 1);
	if (FAILED(dev->EndStateBlock(&recorded)) || !recorded) {
		Check(false, "EndStateBlock");
		return;
	}
	dev->GetVertexShaderConstantI(3, got, 1);
	Check(!memcmp(got, a, sizeof(a)), "recording leaves the vertex integer alone");
	dev->GetPixelShaderConstantI(15, got, 1);
	Check(!memcmp(got, a, sizeof(a)), "recording leaves the pixel integer alone");
	if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &all)) || !all) {
		Check(false, "CreateStateBlock");
		return;
	}
	recorded->Apply();
	dev->GetVertexShaderConstantI(3, got, 1);
	Check(!memcmp(got, b, sizeof(b)), "a recorded block restores the vertex integer");
	dev->GetPixelShaderConstantI(15, got, 1);
	Check(!memcmp(got, b, sizeof(b)), "a recorded block restores the pixel integer");
	all->Apply();
	dev->GetVertexShaderConstantI(3, got, 1);
	Check(!memcmp(got, a, sizeof(a)), "a full block restores the vertex integer");
	dev->GetPixelShaderConstantI(15, got, 1);
	Check(!memcmp(got, a, sizeof(a)), "a full block restores the pixel integer");
	recorded->Release();
	all->Release();
}
}

int main()
{
	ID3D11Device *warp = nullptr;
	ID3D11DeviceContext *ctx = nullptr;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
	                            D3D11_SDK_VERSION, &warp, nullptr, &ctx))) return 2;
	TranspiledShader tv{}, tp{};
	if (!TranspileD3D9Shader(warp, kVs.data(), kVs.size(), tv) || !tv.vs) return 3;
	if (!TranspileD3D9Shader(warp, kPs.data(), kPs.size(), tp) || !tp.ps) return 4;
	ID3D11VertexShader *const compiledVs = tv.vs;
	ID3D11PixelShader *const compiledPs = tp.ps;

	auto *dev = new Device(nullptr, nullptr, {}, 0, D3DDEVTYPE_HAL, 0);
	auto *cmd = new FrameCmdBuffer;
	cmd->Reset(1);
	Record(Fixture{}, dev, cmd);
	auto *vs = new D11VertexShader9(dev, kVs.data(), kVs.size(), std::move(tv));
	auto *ps = new D11PixelShader9(dev, kPs.data(), kPs.size(), std::move(tp));

	Target t;
	D3D11_TEXTURE2D_DESC td{ 16, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
	                         D3D11_BIND_RENDER_TARGET, 0, 0 };
	if (FAILED(warp->CreateTexture2D(&td, nullptr, &t.rt)) || FAILED(warp->CreateRenderTargetView(t.rt, nullptr, &t.rtv))) return 5;
	td.BindFlags = 0;
	td.Usage = D3D11_USAGE_STAGING;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	if (FAILED(warp->CreateTexture2D(&td, nullptr, &t.readback))) return 6;
	auto *exec = new D3D11Executor;
	if (!exec->Init(warp, ctx)) return 7;

	// c[n] = n / 255, so the red channel is the exact integer sum.
	static float c[256][4];
	for (int i = 0; i < 256; ++i)
		for (float &v : c[i]) v = static_cast<float>(i) / 255.0f;
	dev->SetVertexShaderConstantF(0, c[0], 64);
	dev->SetPixelShaderConstantF(0, c[0], 64);
	dev->SetFVF(D3DFVF_XYZ);

	cmd->Emit(CmdOp::SetTargets, CmdSetTargets{ t.rtv, nullptr, nullptr, nullptr, 16, 4 });
	dev->SetVertexShader(vs);
	const int first[8] = { 4, 2, 1, 0, 3, 0, 0, 0 };
	dev->SetVertexShaderConstantI(0, first, 2);
	DrawAt(dev, cmd, 0);
	// More sets than there are registers: only the last values may reach the next draw.
	for (int i = 0; i < 40; ++i) {
		const int v[4] = { 40 - i, i % 3, 1, 0 };
		dev->SetVertexShaderConstantI(0, v, 1);
	}
	const int second[8] = { 3, 0, 5, 0, 0, 0, 0, 0 };
	dev->SetVertexShaderConstantI(0, second, 2);
	DrawAt(dev, cmd, 4);
	const int none[8] = {};
	dev->SetVertexShaderConstantI(0, none, 2);
	DrawAt(dev, cmd, 8);
	IDirect3DStateBlock9 *sb = nullptr;
	dev->BeginStateBlock();
	dev->SetVertexShaderConstantI(0, first, 2);
	if (FAILED(dev->EndStateBlock(&sb)) || !sb) return 8;
	sb->Apply();
	sb->Release();
	DrawAt(dev, cmd, 12);
	Expect(exec, ctx, cmd, t, { 57, 45, 0, 57 }, "vertex shader integers");
	ID3D11VertexShader *boundVs = nullptr;
	ctx->VSGetShader(&boundVs, nullptr, nullptr);
	Check(boundVs == compiledVs, "new values keep the vertex shader compiled at creation");
	if (boundVs) boundVs->Release();
	CheckLostUpload(dev, exec, ctx, cmd, t);

	cmd->ReleaseRetained();
	cmd->Reset(4);
	cmd->Emit(CmdOp::SetTargets, CmdSetTargets{ t.rtv, nullptr, nullptr, nullptr, 16, 4 });
	dev->SetPixelShader(ps);
	for (int i = 0; i < 40; ++i) {
		const int v[12] = { i, 0, 0, 0, i, 0, 0, 0, 90, 0, 0, 0 };
		dev->SetPixelShaderConstantI(0, v, 3);
	}
	DrawAt(dev, cmd, 0);
	const int psSecond[8] = { 7, 0, 0, 0, 2, 0, 0, 0 };
	dev->SetPixelShaderConstantI(0, psSecond, 2);
	DrawAt(dev, cmd, 4);
	// Counts outside 0..255 are clamped instead of hanging the GPU.
	const int psWild[8] = { -5, 0, 0, 0, 3, 0, 0, 0 };
	dev->SetPixelShaderConstantI(0, psWild, 2);
	DrawAt(dev, cmd, 8);
	Expect(exec, ctx, cmd, t, { 39 + 78 + 1, 7 + 4 + 1, 6 + 1 }, "pixel shader integers");
	ID3D11PixelShader *boundPs = nullptr;
	ctx->PSGetShader(&boundPs, nullptr, nullptr);
	Check(boundPs == compiledPs, "new values keep the pixel shader compiled at creation");
	if (boundPs) boundPs->Release();

	CheckStateBlocks(dev);

	exec->Shutdown();
	delete exec;
	dev->SetVertexShader(nullptr);
	dev->SetPixelShader(nullptr);
	Record(Fixture{}, dev, nullptr);
	cmd->ReleaseRetained();
	delete cmd;
	vs->Release();
	ps->Release();
	Check(dev->Release() == 0, "device reference leak");
	t.rtv->Release(); t.rt->Release(); t.readback->Release();
	ctx->Release(); warp->Release();
	printf("shader_int_constants failures=%d\n", failures);
	return failures != 0;
}
