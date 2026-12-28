// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
// Host test for chaining below a foreign detour that hooked a site through a five-byte call.
#include "core/call_detour_chain.h"

#include <cstdint>
#include <cstdio>

using namespace mc;

static int g_fails = 0;

static void Check(bool cond, const char *what)
{
	if (!cond) {
		std::printf("FAIL %s\n", what);
		++g_fails;
	}
}

static constexpr uintptr_t kSite   = 0x004A2C40u;
static constexpr uintptr_t kResume = kSite + 5u;
static constexpr uintptr_t kHook   = 0x10001000u;
static constexpr uintptr_t kStub   = 0x03D10685u; // allocated, belongs to no module

static CallEntryFacts Facts(bool exec, bool inModule, bool stockCall = false)
{
	CallEntryFacts f;
	f.stockStartsWithCall = stockCall;
	f.targetExecutable    = exec;
	f.targetInModule      = inModule;
	return f;
}

int main()
{
	// The three sites from a live install: prologue E8 rel32 into an allocated stub, stock prologue
	// something else entirely.
	{
		const uint8_t site[5] = { 0xE8, 0x40, 0xDA, 0x86, 0x03 };
		const uintptr_t tgt = kSite + 5u + static_cast<uintptr_t>(static_cast<intptr_t>(CallRel32FromSite(site)));
		Check(tgt == kStub, "0x004A2C40 calls 0x03D10685");
		Check(VerdictForCallEntry(kSite, tgt, kHook, Facts(true, false)) == CallEntryVerdict::kChain,
		      "an allocated executable stub is chainable");
	}
	{
		const uint8_t site[5] = { 0xE8, 0xF3, 0xC1, 0x39, 0x04 };
		const uintptr_t tgt = 0x00534030u + 5u + static_cast<uintptr_t>(static_cast<intptr_t>(CallRel32FromSite(site)));
		Check(tgt == 0x048D0228u, "0x00534030 calls 0x048D0228");
	}
	{
		const uint8_t site[5] = { 0xE8, 0x26, 0x88, 0xDF, 0x03 };
		const uintptr_t tgt = 0x00588050u + 5u + static_cast<uintptr_t>(static_cast<intptr_t>(CallRel32FromSite(site)));
		Check(tgt == 0x0438087Bu, "0x00588050 calls 0x0438087B");
	}

	// Nothing is chained onto a call the stock function makes itself, nor onto anything that is not
	// an allocated executable stub. Guessing here would overwrite a real callee.
	{
		Check(VerdictForCallEntry(kSite, kStub, kHook, Facts(true, false, true)) == CallEntryVerdict::kNotADetour,
		      "a stock call is not a detour");
		Check(VerdictForCallEntry(kSite, kStub, kHook, Facts(true, true)) == CallEntryVerdict::kRefuse,
		      "a call into a module is a real callee");
		Check(VerdictForCallEntry(kSite, kStub, kHook, Facts(false, false)) == CallEntryVerdict::kRefuse,
		      "a call into unreadable memory is refused");
		Check(VerdictForCallEntry(kSite, 0u, kHook, Facts(true, false)) == CallEntryVerdict::kRefuse,
		      "a null call target is refused");
		Check(VerdictForCallEntry(kSite, kSite, kHook, Facts(true, false)) == CallEntryVerdict::kRefuse,
		      "a call to the site itself is refused");
		Check(VerdictForCallEntry(kSite, kHook, kHook, Facts(true, false)) == CallEntryVerdict::kIdempotent,
		      "the call already leads to our hook");
	}

	// The stub has to replay the call and then resume after the five bytes it replaced.
	{
		uint8_t code[kCallDetourTrampBytes]{};
		const uintptr_t tramp = 0x10000000u;
		Check(EmitCallDetourTrampoline(code, sizeof(code), tramp, kStub, kResume), "the stub is emitted");
		Check(code[0] == 0xFF && code[1] == 0x15, "it calls through an absolute slot");
		const int32_t disp = static_cast<int32_t>(CallDetourReadU32(code + 2));
		const uintptr_t slot = tramp + 6u + static_cast<uintptr_t>(static_cast<intptr_t>(disp));
		Check(slot == tramp + kCallDetourSlotOffset, "the slot is inside the stub");
		Check(CallDetourReadU32(code + slot - tramp) == kStub, "the slot holds the replaced call target");
		Check(code[6] == 0x68 && CallDetourReadU32(code + 7) == kResume && code[11] == 0xC3,
		      "after the call it pushes the resume address and returns");
	}

	// A buffer that cannot hold the stub is left untouched so a caller can fall back to refusing.
	{
		uint8_t code[kCallDetourTrampBytes];
		for (size_t i = 0; i < sizeof(code); ++i)
			code[i] = 0xCCu;
		Check(!EmitCallDetourTrampoline(code, kCallDetourTrampBytes - 1u, 0x10000000u, kStub, kResume),
		      "a short buffer is refused");
		bool untouched = true;
		for (size_t i = 0; i < sizeof(code); ++i)
			untouched = untouched && code[i] == 0xCCu;
		Check(untouched, "and nothing was written into it");
	}

	// 32-bit immediates are the limit. A 32-bit build cannot express an address above 4 GB at all, so
	// this only compiles where uintptr_t is wider than the immediate it is about to embed.
#if UINTPTR_MAX > 0xFFFFFFFFu
	{
		uint8_t code[kCallDetourTrampBytes]{};
		Check(!EmitCallDetourTrampoline(code, sizeof(code), 0x10000000u, 0x1FFFFFFFFull, kResume),
		      "a 64-bit target is refused");
		Check(!EmitCallDetourTrampoline(code, sizeof(code), 0x10000000u, kStub, 0x1FFFFFFFFull),
		      "a 64-bit resume address is refused");
	}
#endif

	if (g_fails == 0)
		std::printf("call_detour_chain: all checks passed\n");
	return g_fails == 0 ? 0 : 1;
}
