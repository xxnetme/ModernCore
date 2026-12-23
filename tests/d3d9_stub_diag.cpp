// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "gfx/d3d9_stub_diag.h"

#include <atomic>
#include <barrier>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

static std::atomic<int> g_warnCount{ 0 };
static std::string      g_lastWarn;

namespace mc {
void LogWarn(const char *fmt, ...)
{
	char buf[512]{};
	va_list ap;
	va_start(ap, fmt);
	std::vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	g_lastWarn = buf;
	g_warnCount.fetch_add(1, std::memory_order_relaxed);
}
}

using mc::gfx::D3D9IgnoredCall;
using mc::gfx::D3D9IgnoredCallLog;
using mc::gfx::D3D9IgnoredCallNote;

static_assert(alignof(D3D9IgnoredCallLog) == 64u);

static int failures;
static void Check(bool value, const char *message)
{
	if (!value) { ++failures; std::printf("FAIL %s\n", message); }
}

int main()
{
	const D3D9IgnoredCall all[] = {
		D3D9IgnoredCall::kProcessVertices, D3D9IgnoredCall::kSetSoftwareVertexProcessing,
		D3D9IgnoredCall::kSetClipPlane, D3D9IgnoredCall::kSetPaletteEntries,
		D3D9IgnoredCall::kSetRenderTargetMrt, D3D9IgnoredCall::kSetStreamSourceFreq,
		D3D9IgnoredCall::kSetNPatchMode,
		D3D9IgnoredCall::kDrawPatch,
	};

	for (const D3D9IgnoredCall a : all) {
		const char *na = D3D9IgnoredCallNote(a);
		Check(na && na[0], "every ignored call has a note");
		for (const D3D9IgnoredCall b : all) {
			if (a >= b) continue;
			Check(std::strcmp(na, D3D9IgnoredCallNote(b)) != 0, "ignored-call notes are distinct");
		}
	}

	{
		D3D9IgnoredCallLog log;
		Check(log.Claim(D3D9IgnoredCall::kProcessVertices), "the first call reports itself");
		Check(!log.Claim(D3D9IgnoredCall::kProcessVertices), "a repeated call stays quiet");
		Check(!log.Claim(D3D9IgnoredCall::kProcessVertices), "and keeps staying quiet");
		Check(log.Claim(D3D9IgnoredCall::kSetClipPlane), "another entry point still reports once");
		Check(!log.Claim(D3D9IgnoredCall::kSetClipPlane), "then stays quiet on its own");
		Check(log.Claim(D3D9IgnoredCall::kSetPaletteEntries), "a third entry point reports");
		Check(log.Claim(D3D9IgnoredCall::kSetSoftwareVertexProcessing), "a fourth entry point reports");
		Check(log.Claim(D3D9IgnoredCall::kSetRenderTargetMrt), "SetRenderTargetMrt reports once");
		Check(log.Claim(D3D9IgnoredCall::kSetStreamSourceFreq), "SetStreamSourceFreq reports once");
		Check(log.Claim(D3D9IgnoredCall::kSetNPatchMode), "SetNPatchMode reports once");
		Check(log.Claim(D3D9IgnoredCall::kDrawPatch), "DrawPatch reports once");
		for (const D3D9IgnoredCall a : all) {
			Check(!log.Claim(a), "every entry point is claimed exactly once");
		}
	}

	// Verify Note() emits exactly one formatted LogWarn call per entry point.
	{
		g_warnCount.store(0, std::memory_order_relaxed);
		g_lastWarn.clear();
		D3D9IgnoredCallLog log;
		Check(log.Note(D3D9IgnoredCall::kSetClipPlane), "the first Note() reports");
		Check(!log.Note(D3D9IgnoredCall::kSetClipPlane), "a repeated Note() stays quiet");
		Check(g_warnCount.load(std::memory_order_relaxed) == 1, "Note() invokes LogWarn exactly once");
		const std::string expected = std::string("D3D9 stub: ") + D3D9IgnoredCallNote(D3D9IgnoredCall::kSetClipPlane);
		Check(g_lastWarn == expected, "Note() formats the expected stub warning");
	}

	// Barrier-synchronized multi-round race across 8 threads.
	{
		constexpr int kThreads = 8;
		constexpr int kRounds  = 256;
		D3D9IgnoredCallLog log;
		std::atomic<int> roundWinners{ 0 };
		std::atomic<int> badRounds{ 0 };
		std::barrier sync(kThreads, [&]() noexcept {
			if (roundWinners.exchange(0, std::memory_order_relaxed) != 1)
				badRounds.fetch_add(1, std::memory_order_relaxed);
			log.claimed.store(0u, std::memory_order_relaxed);
		});
		std::barrier start(kThreads);
		std::vector<std::thread> threads;
		threads.reserve(kThreads);
		for (int i = 0; i < kThreads; ++i) {
			threads.emplace_back([&] {
				for (int r = 0; r < kRounds; ++r) {
					start.arrive_and_wait();
					if (log.Claim(D3D9IgnoredCall::kProcessVertices))
						roundWinners.fetch_add(1, std::memory_order_relaxed);
					sync.arrive_and_wait();
				}
			});
		}
		for (std::thread &t : threads) t.join();
		Check(badRounds.load(std::memory_order_relaxed) == 0, "eight threads racing across 256 rounds produce one winner each");
	}

	{
		D3D9IgnoredCallLog log;
		Check(log.Claim(D3D9IgnoredCall::kSetClipPlane), "clip plane claims");
		Check(log.Claim(D3D9IgnoredCall::kSetPaletteEntries), "palette is unaffected by the clip plane claim");
		Check(!log.Claim(D3D9IgnoredCall::kSetPaletteEntries), "palette is claimed only once");
	}

	if (!failures) std::puts("Ignored D3D9 stubs: PASS");
	return failures ? 1 : 0;
}
