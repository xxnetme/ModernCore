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

#include "core/debug_diag.h"
#include "gfx/d3d11_device9.h"
#include "gfx/d3d11_formats.h"
#include <cstdio>

namespace {
using namespace mc::gfx;
using Device = ProxyD3D11Device9;
struct Fixture {
	friend bool Attach(Fixture, Device &, ID3D11Device *, FrameCmdBuffer *);
};

template<auto Presenter, auto Device11, auto Cmd>
struct Access {
	friend bool Attach(Fixture, Device &dev, ID3D11Device *warp, FrameCmdBuffer *cmd)
	{
		(dev.*Presenter).*Device11 = warp;
		dev.*Cmd = cmd;
		return true;
	}
};
template struct Access<&Device::m_presenter, &D3D11Presenter::m_dev, &Device::m_curCmd>;

int g_failures = 0;

void Check(bool ok, const char *what, const char *name)
{
	if (ok) return;
	std::printf("FAIL %s: %s\n", name, what);
	++g_failures;
}

uint8_t Pattern(size_t i) { return static_cast<uint8_t>(i * 31u + (i >> 9)); }

// These formats live on the GPU as BGRA8, so the original blocks exist only in the CPU copy.
void TestBlocks(Device &dev, D3DFORMAT fmt, UINT w, UINT h, const char *name)
{
	IDirect3DTexture9 *tex = nullptr;
	if (FAILED(dev.CreateTexture(w, h, 1, 0, fmt, D3DPOOL_MANAGED, &tex, nullptr)) || !tex) {
		Check(false, "create", name);
		return;
	}
	// CalcMipSliceSize reports a refusal instead of returning a wrapped size (see d3d9_slice_math.h).
	uint32_t sliceBytes = 0;
	if (!CalcMipSliceSize(fmt, w, h, sliceBytes)) {
		Check(false, "slice size", name);
		tex->Release();
		return;
	}
	const size_t bytes = sliceBytes;
	D3DLOCKED_RECT lr{};
	Check(SUCCEEDED(tex->LockRect(0, &lr, nullptr, 0)) && lr.pBits, "write lock", name);
	if (lr.pBits)
		for (size_t i = 0; i < bytes; ++i) static_cast<uint8_t *>(lr.pBits)[i] = Pattern(i);
	Check(SUCCEEDED(tex->UnlockRect(0)), "unlock", name);

	auto *surf = static_cast<D11Texture9 *>(tex)->Surface(0);
	surf->TryTrimCpuBufIfTransient(true);

	const auto reads = mc::Diag().readbackCnt.load();
	lr = {};
	bool same = SUCCEEDED(tex->LockRect(0, &lr, nullptr, D3DLOCK_READONLY)) && lr.pBits;
	if (same) {
		for (size_t i = 0; same && i < bytes; ++i) same = static_cast<uint8_t *>(lr.pBits)[i] == Pattern(i);
		tex->UnlockRect(0);
	}
	Check(same, "blocks survive a trim", name);
	Check(!dev.ReadbackSurfaceToCpu(surf, "test") && mc::Diag().readbackCnt.load() == reads,
	      "decoded pixels must not be read into block storage", name);
	tex->Release();
}
}

int main()
{
	ID3D11Device *warp = nullptr;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
	                             D3D11_SDK_VERSION, &warp, nullptr, nullptr))) return 2;
	auto *dev = new Device(nullptr, nullptr, {}, 0, D3DDEVTYPE_HAL, 0);
	auto *cmd = new FrameCmdBuffer;
	cmd->Reset(1);
	Attach(Fixture{}, *dev, warp, cmd);

	TestBlocks(*dev, static_cast<D3DFORMAT>(MAKEFOURCC('A', 'T', 'I', '1')), 1024, 1024, "ATI1 1024x1024");
	TestBlocks(*dev, static_cast<D3DFORMAT>(MAKEFOURCC('A', 'T', 'I', '2')), 1024, 1024, "ATI2 1024x1024");
	TestBlocks(*dev, D3DFMT_DXT1, 1022, 1022, "DXT1 1022x1022");
	TestBlocks(*dev, D3DFMT_DXT5, 1022, 1022, "DXT5 1022x1022");

	cmd->ReleaseRetained();
	Attach(Fixture{}, *dev, nullptr, nullptr);
	delete cmd;
	dev->Release();
	warp->Release();
	if (!g_failures) std::puts("PASS block-compressed textures without a GPU block format keep their data");
	return g_failures ? 1 : 0;
}
