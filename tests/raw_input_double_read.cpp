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
#include "input/raw_input_thread.h"
#include <cstdio>

static int failures;
static void Check(bool ok, const char *what)
{
	if (!ok) ++failures;
	std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
}

using mc::input::ClaimRawInputEvent;

static HRAWINPUT Handle(uintptr_t v) { return reinterpret_cast<HRAWINPUT>(v); }

// A window on this thread receives WM_INPUT with made-up handles; the real hook sees them.
static HWND g_wnd;
static bool Arrive(HRAWINPUT h, UINT flags = PM_REMOVE, bool post = true)
{
	MSG msg{};
	return (!post || PostMessageW(g_wnd, WM_INPUT, RIM_INPUT, reinterpret_cast<LPARAM>(h))) &&
	       PeekMessageW(&msg, g_wnd, WM_INPUT, WM_INPUT, flags) && msg.lParam == reinterpret_cast<LPARAM>(h);
}

static DWORD WINAPI OtherThread(void *result)
{
	const bool first = ClaimRawInputEvent(Handle(0x90));
	*static_cast<bool *>(result) = first && !ClaimRawInputEvent(Handle(0x90));
	return 0;
}

int main()
{
	g_wnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
	if (!g_wnd) return 2;
	const HRAWINPUT a = Handle(0x10), b = Handle(0x20);
	Check(ClaimRawInputEvent(a), "the packet that arrived before the hook counts");
	Check(!ClaimRawInputEvent(a), "once");
	if (!Arrive(a)) return 3;
	Check(ClaimRawInputEvent(a), "the first read counts");
	Check(!ClaimRawInputEvent(a) && !ClaimRawInputEvent(a), "a repeat does not, whoever asks");
	if (!Arrive(b)) return 4;
	Check(ClaimRawInputEvent(b) && !ClaimRawInputEvent(a) && !ClaimRawInputEvent(b), "A, B, then A again");
	if (!Arrive(a)) return 5;
	Check(ClaimRawInputEvent(a), "a reused handle with an equal movement is a new event");
	if (!Arrive(a)) return 6;
	Check(ClaimRawInputEvent(a) && !ClaimRawInputEvent(a), "and so is the next one");
	if (!Arrive(a) || !Arrive(b)) return 7;
	Check(ClaimRawInputEvent(b) && ClaimRawInputEvent(a) && !ClaimRawInputEvent(b), "two waiting events are read in any order");
	if (!Arrive(a, PM_NOREMOVE)) return 8;
	Check(ClaimRawInputEvent(a), "a packet can be read while its message is only peeked");
	if (!Arrive(a, PM_REMOVE, false)) return 9;
	Check(!ClaimRawInputEvent(a), "taking that message later is not a new event");
	bool separate = false;
	if (HANDLE t = CreateThread(nullptr, 0, OtherThread, &separate, 0, nullptr)) { WaitForSingleObject(t, INFINITE); CloseHandle(t); }
	Check(separate, "threads do not share events");

	LARGE_INTEGER t0{}, t1{}, freq{};
	QueryPerformanceFrequency(&freq);
	mc::input::RawInputEvents events;
	constexpr int kPackets = 1000000;
	int counted = 0;
	QueryPerformanceCounter(&t0);
	for (int i = 0; i < kPackets; ++i) { events.OnMessage(i & 1 ? a : b, true); counted += events.Claim(i & 1 ? a : b); }
	QueryPerformanceCounter(&t1);
	Check(counted == kPackets, "no event is lost");
	std::printf("[PERF] bookkeeping %.1f ns per packet\n", static_cast<double>(t1.QuadPart - t0.QuadPart) * 1e9 / static_cast<double>(freq.QuadPart) / kPackets);

	// The whole message path, with and without the hook.
	auto pump = [&](bool hooked) {
		if (hooked) ClaimRawInputEvent(a);
		HWND wnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
		LARGE_INTEGER s{}, e{};
		QueryPerformanceCounter(&s);
		for (int i = 0; i < 20000; ++i) {
			MSG msg{};
			PostMessageW(wnd, WM_INPUT, RIM_INPUT, reinterpret_cast<LPARAM>(a));
			PeekMessageW(&msg, wnd, WM_INPUT, WM_INPUT, PM_REMOVE);
		}
		QueryPerformanceCounter(&e);
		DestroyWindow(wnd);
		return static_cast<double>(e.QuadPart - s.QuadPart) * 1e9 / static_cast<double>(freq.QuadPart) / 20000.0;
	};
	struct Plain { decltype(pump) *run; double ns; } plain{ &pump, 0.0 };
	if (HANDLE t = CreateThread(nullptr, 0, [](void *p) -> DWORD { auto &x = *static_cast<Plain *>(p); x.ns = (*x.run)(false); return 0; }, &plain, 0, nullptr)) {
		WaitForSingleObject(t, INFINITE);
		CloseHandle(t);
	}
	std::printf("[PERF] post and take one message: %.0f ns, with the hook %.0f ns\n", plain.ns, pump(true));
	DestroyWindow(g_wnd);
	return failures != 0;
}
