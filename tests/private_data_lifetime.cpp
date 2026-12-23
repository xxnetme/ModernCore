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

namespace {
using namespace mc::gfx;
int failures;
void Check(bool ok, const char *msg)
{
	std::printf("%s %s\n", ok ? "PASS" : "FAIL", msg);
	if (!ok) ++failures;
}

// Stays allocated after the last Release, so a use after free shows up as a flag.
struct Object final : IUnknown {
	ULONG refs = 1;
	bool  dead = false, reused = false;
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **ppv) override { if (ppv) *ppv = nullptr; return E_NOINTERFACE; }
	ULONG STDMETHODCALLTYPE AddRef() override { reused |= dead; return ++refs; }
	ULONG STDMETHODCALLTYPE Release() override { if (--refs == 0) dead = true; return refs; }
};

constexpr GUID kKey{ 0x4d434b31u, 0x11, 0x22, { 1, 2, 3, 4, 5, 6, 7, 8 } };
}

int main()
{
	Object obj, next;
	PrivateDataStore *store = nullptr;
	if (FAILED(PrivateDataStore::Set(store, kKey, &obj, sizeof(IUnknown *), D3DSPD_IUNKNOWN))) return 2;
	obj.Release(); // Only the store holds it now.
	Check(SUCCEEDED(PrivateDataStore::Set(store, kKey, &obj, sizeof(IUnknown *), D3DSPD_IUNKNOWN)) && !obj.reused && !obj.dead && obj.refs == 1u,
	      "setting the same object again keeps it alive");

	DWORD size = 1u;
	Check(PrivateDataStore::Get(store, kKey, nullptr, &size) == D3D_OK && size == sizeof(IUnknown *), "size query succeeds");
	size = 0u;
	Check(PrivateDataStore::Get(store, kKey, nullptr, &size) == D3D_OK && size == sizeof(IUnknown *), "size query from zero");
	IUnknown *got = nullptr;
	size = 1u;
	Check(PrivateDataStore::Get(store, kKey, &got, &size) == D3DERR_MOREDATA && size == sizeof(IUnknown *) && !got, "a short buffer reports the size");
	Check(PrivateDataStore::Get(store, kKey, &got, &size) == D3D_OK && got == &obj && obj.refs == 2u, "the object comes back referenced");
	if (got) got->Release();

	Check(SUCCEEDED(PrivateDataStore::Set(store, kKey, &next, sizeof(IUnknown *), D3DSPD_IUNKNOWN)) && obj.dead && next.refs == 2u,
	      "another object releases the old one");
	delete store;
	Check(next.refs == 1u, "the store releases its last object");
	return failures != 0;
}
