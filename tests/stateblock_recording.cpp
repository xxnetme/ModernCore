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

DWORD Factor(Device *dev)
{
	DWORD v = 0;
	dev->GetRenderState(D3DRS_TEXTUREFACTOR, &v);
	return v;
}

Device *g_dev;
bool    g_armed;
HRESULT g_nested;
HANDLE  g_thread;
bool    g_blocked;

void BeginOnce()
{
	if (!g_armed) return;
	g_armed  = false;
	g_nested = g_dev->BeginStateBlock();
}

DWORD WINAPI BeginThread(void *)
{
	g_nested = g_dev->BeginStateBlock();
	return 0;
}

void BeginOnOtherThread()
{
	if (!g_armed) return;
	g_armed   = false;
	g_thread  = CreateThread(nullptr, 0, BeginThread, nullptr, 0, nullptr);
	g_blocked = g_thread && WaitForSingleObject(g_thread, 100) == WAIT_TIMEOUT;
}

D3DMATRIX View(float x)
{
	D3DMATRIX m{};
	m._11 = m._22 = m._33 = m._44 = 1.0f;
	m._41 = x;
	return m;
}

float ViewX(Device *dev)
{
	D3DMATRIX m{};
	dev->GetTransform(D3DTS_VIEW, &m);
	return m._41;
}

void FaultOnce()
{
	if (!g_armed) return;
	g_armed = false;
	RaiseException(0xE0001234u, 0, 0, nullptr);
}

// No objects here: a function with __try cannot unwind them.
bool ApplyFaults(IDirect3DStateBlock9 *block)
{
	__try {
		block->Apply();
	} __except (GetExceptionCode() == 0xE0001234u ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
		return true;
	}
	return false;
}

// The caller catches a fault inside Apply and goes on using the device.
void TestFault(DWORD flags, const char *name)
{
	std::printf("[%s]\n", name);
	auto *dev = new Device(nullptr, nullptr, {}, 0, D3DDEVTYPE_HAL, flags);
	auto *cmd = new FrameCmdBuffer;
	cmd->Reset(1);
	Record(Fixture{}, dev, cmd);
	IDirect3DStateBlock9 *saved = nullptr, *recorded = nullptr;
	const D3DMATRIX one = View(1.0f), two = View(2.0f);
	dev->SetTransform(D3DTS_VIEW, &one);
	if (SUCCEEDED(dev->CreateStateBlock(D3DSBT_ALL, &saved)) && saved) {
		dev->SetTransform(D3DTS_VIEW, &two);
		dev->SetRetainedCallbacks(FaultOnce, nullptr);
		g_armed = true;
		Check(ApplyFaults(saved) && !g_armed, "the fault reaches the caller");
		dev->SetRetainedCallbacks(nullptr, nullptr);
		g_dev = dev;
		g_nested = E_FAIL;
		HANDLE thread = CreateThread(nullptr, 0, BeginThread, nullptr, 0, nullptr);
		const bool free = thread && WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0;
		Check(free && g_nested == D3D_OK, "another thread can lock the device and start a recording");
		if (!free) ExitProcess(9); // It still waits for the lock, nothing below can run.
		CloseHandle(thread);
		Check(SUCCEEDED(dev->EndStateBlock(nullptr)), "and it can be finished");
		Check(SUCCEEDED(dev->BeginStateBlock()) && SUCCEEDED(dev->EndStateBlock(&recorded)) && recorded, "recording works again");
		if (recorded) recorded->Release();
		Check(SUCCEEDED(saved->Apply()) && ViewX(dev) == 1.0f, "and so does Apply");
		saved->Release();
	} else {
		Check(false, "a block to apply");
	}
	cmd->ReleaseRetained();
	Record(Fixture{}, dev, nullptr);
	delete cmd;
	dev->Release();
}

// A recording may start from a callback inside Capture, CreateStateBlock and Apply.
void TestCallbacks(Device *dev)
{
	IDirect3DStateBlock9 *saved = nullptr, *other = nullptr, *recorded = nullptr;
	const D3DMATRIX one = View(1.0f), two = View(2.0f);
	g_dev = dev;
	dev->SetTransform(D3DTS_VIEW, &one);
	dev->SetRenderState(D3DRS_TEXTUREFACTOR, 1u);
	Check(SUCCEEDED(dev->CreateStateBlock(D3DSBT_ALL, &saved)) && saved, "a block to reuse");
	if (!saved) return;

	dev->SetRenderState(D3DRS_TEXTUREFACTOR, 2u);
	dev->SetGtaHostCallbacks(nullptr, BeginOnce);
	g_armed = true;
	Check(saved->Capture() == D3DERR_INVALIDCALL && g_nested == D3D_OK, "Capture fails if its flush starts a recording");
	Check(SUCCEEDED(dev->EndStateBlock(&recorded)) && recorded, "that recording can be finished");
	if (recorded) recorded->Release();
	Check(SUCCEEDED(saved->Apply()) && Factor(dev) == 1u, "the failed Capture keeps the old values");
	g_armed = true;
	Check(dev->CreateStateBlock(D3DSBT_ALL, &other) == D3DERR_INVALIDCALL && !other, "CreateStateBlock fails the same way");
	Check(SUCCEEDED(dev->EndStateBlock(nullptr)), "and leaves the recording open");
	dev->SetGtaHostCallbacks(nullptr, nullptr);

	dev->SetTransform(D3DTS_VIEW, &two);
	dev->SetRetainedCallbacks(BeginOnce, nullptr);
	g_armed = true;
	Check(SUCCEEDED(saved->Apply()) && !g_armed && g_nested == D3DERR_INVALIDCALL, "no recording starts inside Apply");
	Check(ViewX(dev) == 1.0f && dev->EndStateBlock(nullptr) == D3DERR_INVALIDCALL, "Apply reaches the device");

	dev->SetTransform(D3DTS_VIEW, &two);
	dev->SetRenderState(D3DRS_TEXTUREFACTOR, 2u);
	dev->SetRetainedCallbacks(BeginOnOtherThread, nullptr);
	g_armed = true;
	Check(SUCCEEDED(saved->Apply()) && g_blocked, "another thread waits until Apply ends");
	if (g_thread) { WaitForSingleObject(g_thread, INFINITE); CloseHandle(g_thread); }
	Check(g_nested == D3D_OK && ViewX(dev) == 1.0f && Factor(dev) == 1u, "then records without taking any of its states");
	dev->SetRetainedCallbacks(nullptr, nullptr);
	dev->EndStateBlock(nullptr);
	saved->Release();
}
}

int main()
{
	auto *dev = new Device(nullptr, nullptr, {}, 0, D3DDEVTYPE_HAL, D3DCREATE_MULTITHREADED);
	auto *cmd = new FrameCmdBuffer;
	cmd->Reset(1);
	Record(Fixture{}, dev, cmd);
	IDirect3DStateBlock9 *saved = nullptr, *other = nullptr, *recorded = nullptr;
	Check(dev->CreateStateBlock(static_cast<D3DSTATEBLOCKTYPE>(0), &other) == D3DERR_INVALIDCALL && !other, "invalid type is refused");
	dev->SetRenderState(D3DRS_TEXTUREFACTOR, 1u);
	if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &saved)) || !saved) return 2;
	dev->SetRenderState(D3DRS_TEXTUREFACTOR, 2u);

	if (FAILED(dev->BeginStateBlock())) return 3;
	dev->SetRenderState(D3DRS_TEXTUREFACTOR, 3u);
	Check(dev->BeginStateBlock() == D3DERR_INVALIDCALL, "nested BeginStateBlock is refused");
	Check(dev->CreateStateBlock(D3DSBT_ALL, &other) == D3DERR_INVALIDCALL && !other, "CreateStateBlock is refused while recording");
	Check(saved->Capture() == D3DERR_INVALIDCALL, "Capture is refused while recording");
	Check(saved->Apply() == D3DERR_INVALIDCALL, "Apply is refused while recording");
	if (FAILED(dev->EndStateBlock(&recorded)) || !recorded) return 4;

	Check(Factor(dev) == 2u, "recording leaves the device alone");
	Check(SUCCEEDED(recorded->Apply()) && Factor(dev) == 3u, "the first recording survives");
	Check(SUCCEEDED(saved->Apply()) && Factor(dev) == 1u, "the older block keeps its values");
	if (other) other->Release();
	recorded->Release();
	saved->Release();
	TestCallbacks(dev);
	TestFault(0, "single-threaded device");
	TestFault(D3DCREATE_MULTITHREADED, "multithreaded device");
	cmd->ReleaseRetained();
	Record(Fixture{}, dev, nullptr);
	delete cmd;
	dev->Release();
	return failures != 0;
}
