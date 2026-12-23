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
#include "core/config.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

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
void Check(bool ok, const char *name)
{
	std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
	g_failures += !ok;
}

struct Case { D3DFORMAT format; UINT blockBytes; };
constexpr UINT kEdge = 256u, kLevels = 3u;

UINT RowBytes(const Case &c, UINT edge) { return c.blockBytes ? edge / 4u * c.blockBytes : edge * 4u; }
UINT Rows(const Case &c, UINT edge) { return c.blockBytes ? edge / 4u : edge; }
uint8_t Pixel(UINT seed, UINT x, UINT y) { return static_cast<uint8_t>(seed + x * 7u + y * 13u); }

bool Write(IDirect3DTexture9 *tex, const Case &c, UINT level, UINT seed)
{
	D3DLOCKED_RECT lr{};
	if (FAILED(tex->LockRect(level, &lr, nullptr, 0)) || !lr.pBits) return false;
	for (UINT y = 0; y < Rows(c, kEdge >> level); ++y)
		for (UINT x = 0; x < RowBytes(c, kEdge >> level); ++x)
			static_cast<uint8_t *>(lr.pBits)[static_cast<size_t>(y) * lr.Pitch + x] = Pixel(seed + level, x, y);
	return SUCCEEDED(tex->UnlockRect(level));
}

bool GpuHolds(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *tex, const Case &c, UINT seed)
{
	D3D11_TEXTURE2D_DESC td{};
	tex->GetDesc(&td);
	td.Usage = D3D11_USAGE_STAGING;
	td.BindFlags = td.MiscFlags = 0u;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	ID3D11Texture2D *staging = nullptr;
	if (FAILED(dev->CreateTexture2D(&td, nullptr, &staging))) return false;
	ctx->CopyResource(staging, tex);
	bool same = true;
	for (UINT level = 0; same && level < kLevels; ++level) {
		D3D11_MAPPED_SUBRESOURCE map{};
		if (FAILED(ctx->Map(staging, level, D3D11_MAP_READ, 0u, &map))) { same = false; break; }
		for (UINT y = 0; y < Rows(c, kEdge >> level); ++y)
			for (UINT x = 0; x < RowBytes(c, kEdge >> level); ++x)
				same &= static_cast<const uint8_t *>(map.pData)[static_cast<size_t>(y) * map.RowPitch + x] == Pixel(seed + level, x, y);
		ctx->Unmap(staging, level);
	}
	staging->Release();
	return same;
}

D11Texture9 *Create(Device &dev, const Case &c, UINT seed)
{
	IDirect3DTexture9 *tex = nullptr;
	if (FAILED(dev.CreateTexture(kEdge, kEdge, kLevels, 0, c.format, D3DPOOL_MANAGED, &tex, nullptr)) || !tex) return nullptr;
	for (UINT level = 0; level < kLevels; ++level)
		if (!Write(tex, c, level, seed)) {
			tex->Release();
			return nullptr;
		}
	return static_cast<D11Texture9 *>(tex);
}

// The address space guard and the per-frame trim both end in this call.
bool Trim(D11Texture9 *tex)
{
	bool empty = true;
	for (UINT level = 0; level < kLevels; ++level) {
		IDirect3DSurface9 *surface = nullptr;
		if (FAILED(tex->GetSurfaceLevel(level, &surface))) return false;
		auto *s = static_cast<D11Surface9 *>(surface);
		s->TryTrimCpuBufIfTransient(true);
		empty &= s->CpuBuf().empty();
		surface->Release();
	}
	return empty;
}

bool Lose(D11Texture9 *tex, ID3D11Device *warp, ID3D11DeviceContext *ctx)
{
	tex->RebuildForNewDevice(nullptr, nullptr);
	return tex->RebuildForNewDevice(warp, ctx);
}

void TestFormat(Device &dev, ID3D11Device *warp, ID3D11DeviceContext *ctx, const Case &c, const char *name)
{
	std::printf("[%s]\n", name);
	mc::g_cfg.textureBackup = false;
	D11Texture9 *off = Create(dev, c, 3u);
	Check(off && Trim(off) && TextureBackupReservedBytes() == 0u, "disabled: nothing is saved");
	if (off) off->Release();

	mc::g_cfg.textureBackup = true;
	D11Texture9 *tex = Create(dev, c, 3u);
	Check(tex && Trim(tex), "the CPU buffers are still freed");
	if (!tex) return;
	Check(Lose(tex, warp, ctx) && GpuHolds(warp, ctx, tex->D3DTex(), c, 3u), "pixels survive the first loss");
	Check(Lose(tex, warp, ctx) && GpuHolds(warp, ctx, tex->D3DTex(), c, 3u), "and the second one");

	IDirect3DSurface9 *surface = nullptr;
	if (SUCCEEDED(tex->GetSurfaceLevel(0, &surface))) {
		auto *s = static_cast<D11Surface9 *>(surface);
		Check(s->Backup().Valid(), "the top level is saved");
		s->MarkGpuWritten();
		Check(!s->Backup().Valid(), "pixels drawn by the GPU make the saved copy stale");
		surface->Release();
	}
	Lose(tex, warp, ctx); // Clears the GPU-written mark, which would ask for a readback below.
	for (UINT level = 0; level < kLevels; ++level) Write(tex, c, level, 90u);
	Check(Lose(tex, warp, ctx) && GpuHolds(warp, ctx, tex->D3DTex(), c, 90u), "a rewritten texture restores its new pixels");
	tex->Release();
	mc::g_cfg.textureBackup = false;
}

// One thread restores a backup while another one drops and rewrites it, and a third reuses the freed blocks.
void TestRace()
{
	constexpr size_t kBytes = 20000u;
	TextureBackup shared;
	std::atomic<bool> stop{ false };
	std::atomic<int> loads{ 0 }, wrong{ 0 };
	std::thread writer([&] {
		std::vector<uint8_t> pixels(kBytes);
		for (int i = 0; i < 60000; ++i) {
			memset(pixels.data(), 1 + i % 100, kBytes);
			StoreTextureBackup(shared, pixels.data(), kBytes);
			FreeTextureBackup(shared);
		}
		stop = true;
	});
	std::thread other([&] {
		const std::vector<uint8_t> pixels(kBytes, 0xEEu);
		while (!stop) {
			TextureBackup own[4];
			for (auto &b : own) StoreTextureBackup(b, pixels.data(), kBytes);
			for (auto &b : own) FreeTextureBackup(b);
		}
	});
	std::vector<uint8_t> out(kBytes);
	while (!stop) {
		if (!LoadTextureBackup(shared, out.data(), kBytes)) continue;
		++loads;
		// Whole pixels of one write, never those of the other owner.
		if (out[0] == 0xEEu || memcmp(out.data(), out.data() + 1, kBytes - 1u) != 0) ++wrong;
	}
	writer.join();
	other.join();
	std::printf("loads=%d wrong=%d\n", loads.load(), wrong.load());
	Check(loads > 0 && wrong == 0, "a restore racing with a drop returns whole pixels or nothing");
	Check(!shared.Valid() && !LoadTextureBackup(shared, out.data(), kBytes), "a dropped backup restores nothing");
}

void MeasureStore()
{
	LARGE_INTEGER freq{}, a{}, b{};
	QueryPerformanceFrequency(&freq);
	for (const size_t bytes : { size_t{ 8192 }, size_t{ 32768 }, size_t{ 131072 }, size_t{ 524288 }, size_t{ 2097152 } }) {
		const std::vector<uint8_t> pixels(bytes, 7u);
		std::vector<TextureBackup> all(64u * 1048576u / bytes);
		QueryPerformanceCounter(&a);
		for (auto &backup : all) StoreTextureBackup(backup, pixels.data(), bytes);
		QueryPerformanceCounter(&b);
		const double us = static_cast<double>(b.QuadPart - a.QuadPart) * 1e6 / static_cast<double>(freq.QuadPart);
		for (auto &backup : all) FreeTextureBackup(backup);
		std::printf("[PERF] bookkeeping %zu KB levels: %.1f us each, %.2f ms per MB\n", bytes / 1024u,
		            us / static_cast<double>(all.size()), us / 64000.0);
	}
}

void TestStorage()
{
	std::vector<uint8_t> in(200000u), out(in.size());
	for (size_t i = 0; i < in.size(); ++i) in[i] = static_cast<uint8_t>(i * 31u + (i >> 8));
	const size_t before = TextureBackupReservedBytes();
	bool ok = true;
	for (int i = 0; ok && i < 200; ++i) {
		TextureBackup b;
		ok = StoreTextureBackup(b, in.data(), in.size()) && LoadTextureBackup(b, out.data(), out.size()) && in == out;
		FreeTextureBackup(b);
		ok &= !b.Valid();
	}
	Check(ok, "store, load and free");
	Check(TextureBackupReservedBytes() - before <= 4u * 1024u * 1024u, "freed blocks are reused");

	// More chunks than cached views.
	TextureBackup many[40];
	for (size_t i = 0; i < 40u; ++i) {
		in[0] = static_cast<uint8_t>(i);
		ok &= StoreTextureBackup(many[i], in.data(), in.size());
	}
	for (size_t i = 0; i < 40u; ++i) ok &= LoadTextureBackup(many[i], out.data(), out.size()) && out[0] == i && out[199999] == in[199999];
	Check(ok, "blocks in different chunks stay apart");
	Check(!LoadTextureBackup(many[0], out.data(), out.size() - 1u), "a size mismatch is refused");
	for (auto &b : many) FreeTextureBackup(b);
	std::vector<uint8_t> big(5u * 1024u * 1024u);
	TextureBackup tooBig;
	Check(!StoreTextureBackup(tooBig, big.data(), big.size()) && !tooBig.Valid(), "levels over 4 MB are skipped");

	mc::g_cfg.textureBackup = false;
	Check(!TextureBackupEnabled(), "off by default");
	EnableTextureBackupAfterLoss();
	Check(TextureBackupEnabled(), "a device loss turns it on");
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

	TestFormat(*dev, warp, ctx, { D3DFMT_DXT1, 8u }, "DXT1");
	TestStorage();
	TestRace();
	MeasureStore();

	cmd->ReleaseRetained();
	Attach(Fixture{}, *dev, nullptr, nullptr);
	delete cmd;
	dev->Release();
	ctx->Release();
	warp->Release();
	std::printf("texture_backup failures=%d\n", g_failures);
	return g_failures != 0;
}
