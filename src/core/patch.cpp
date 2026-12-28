// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "patch.h"
#include "refusal_note.h"
#include "config.h"
#include "gta_addrs.h"
#include "log.h"
#include "jump_chain.h"
#include "pe_iat_bounds.h"
#include "call_detour_chain.h"
#include "site_chain_policy.h"
#include "site_owner.h"
#include "trampoline_owner.h"

#include <atomic>
#include <ctype.h>
#include <stdio.h>
#include <string.h>

namespace mc {

namespace {

constexpr DWORD kMsVcSetThreadName = 0x406D1388u;

// One line per target, however many times an install path runs (Reset, re-init, retries).
SRWLOCK         g_siteNoteLock = SRWLOCK_INIT;
SiteNoteTable   g_siteNotes;

bool ClaimSiteNote(uintptr_t site)
{
	AcquireSRWLockExclusive(&g_siteNoteLock);
	const bool claimed = g_siteNotes.Claim(site);
	ReleaseSRWLockExclusive(&g_siteNoteLock);
	return claimed;
}

void NameAddr(uintptr_t addr, char *out, size_t cap)
{
	AppendModForAddr(out, cap, addr);
	// An allocated trampoline is in no module, so the plain lookup prints "(?)" and the reader cannot
	// tell which plugin owns the site. Name the module that jumps there instead.
	if (strstr(out, "(?)") && NameTrampolineOwner(addr, out, cap))
		return;
}

// A call into a loaded image is a real callee the stock code still reaches; a call into no module at
// all is the allocated stub a foreign detour uses when it avoids an E9 entry.
bool IsBackedByModule(uintptr_t addr)
{
	HMODULE mod = nullptr;
	return GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
	                          GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
	                          reinterpret_cast<LPCSTR>(addr), &mod) != FALSE && mod != nullptr;
}

using RaiseExceptionFn = void(WINAPI *)(DWORD, DWORD, DWORD, const ULONG_PTR *);
RaiseExceptionFn g_origRaiseException = nullptr;

LONG WINAPI ModloaderExcGuardVeh(EXCEPTION_POINTERS *ep)
{
	if (ep && ep->ExceptionRecord &&
	    ep->ExceptionRecord->ExceptionCode == kMsVcSetThreadName &&
	    !IsDebuggerPresent()) {
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

void WINAPI hkRaiseException(DWORD code, DWORD flags, DWORD nArgs, const ULONG_PTR *args)
{
	if (code == kMsVcSetThreadName && !IsDebuggerPresent())
		return;
	g_origRaiseException(code, flags, nArgs, args);
}

int32_t Rel32(uintptr_t from, uintptr_t to)
{
	return static_cast<int32_t>(to - (from + 5u));
}

bool HasHotpatchPad(const uint8_t *target)
{
	if (!target || target[0] != 0x8B || target[1] != 0xFF)
		return false;
	if (!IsReadableRange(target - 5, 7))
		return false;
	for (int i = -5; i < 0; ++i) {
		if (target[i] != 0x90 && target[i] != 0xCC)
			return false;
	}
	return true;
}

bool ApplyHotpatch(uint8_t *target, void *hook, void **origTrampoline)
{
	if (origTrampoline)
		*origTrampoline = target + 2;
	uint8_t patch[7];
	patch[0] = 0xE9;
	const int32_t rel = static_cast<int32_t>(
		reinterpret_cast<uintptr_t>(hook) - reinterpret_cast<uintptr_t>(target));
	memcpy(patch + 1, &rel, 4);
	patch[5] = 0xEB;
	patch[6] = 0xF9;
	if (!PatchBytes(reinterpret_cast<uintptr_t>(target - 5), nullptr, patch, 7)) {
		if (origTrampoline) *origTrampoline = nullptr;
		return false;
	}
	return true;
}

size_t MatchInlinePrologueLen(const uint8_t *p)
{
	if (p[0] == 0x8B && p[1] == 0xFF &&
	    ((p[2] == 0x55 && p[3] == 0x8B && p[4] == 0xEC) ||
	     (p[2] == 0x53 && p[3] == 0x8B && p[4] == 0xDC)))
		return 5;
	if (p[0] == 0xB8)
		return 5;
	if (p[0] == 0x6A && (p[2] == 0xB8 || p[2] == 0x68))
		return 7;
	if (p[0] == 0x55 && p[1] == 0x8B && p[2] == 0xEC) {
		if (p[3] == 0x83 && (p[4] == 0xEC || p[4] == 0xE4))
			return 6;
		if (p[3] == 0x6A)
			return 5;
		if (p[3] >= 0x50 && p[3] <= 0x57 && p[4] >= 0x50 && p[4] <= 0x57)
			return 5;
	}
	return 0;
}

bool InstallPrologueTrampoline(uint8_t *target, size_t copyLen, void *hook, void **origTrampoline)
{
	auto *tramp = reinterpret_cast<uint8_t *>(
		VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
	if (!tramp)
		return false;
	memset(tramp, 0x90, 32);
	memcpy(tramp, target, copyLen);
	tramp[copyLen] = 0xE9;
	const int32_t backRel = Rel32(reinterpret_cast<uintptr_t>(tramp + copyLen),
	                              reinterpret_cast<uintptr_t>(target + copyLen));
	memcpy(tramp + copyLen + 1, &backRel, 4);
	FlushInstructionCache(GetCurrentProcess(), tramp, copyLen + 5);
	if (origTrampoline)
		*origTrampoline = tramp;

	uint8_t patch[16];
	memset(patch, 0x90, copyLen);
	patch[0] = 0xE9;
	const int32_t rel = Rel32(reinterpret_cast<uintptr_t>(target), reinterpret_cast<uintptr_t>(hook));
	memcpy(patch + 1, &rel, 4);
	if (!PatchBytes(reinterpret_cast<uintptr_t>(target), nullptr, patch, copyLen)) {
		VirtualFree(tramp, 0, MEM_RELEASE);
		if (origTrampoline) *origTrampoline = nullptr;
		return false;
	}
	return true;
}

} // namespace

bool IsReadableRange(const void *addr, size_t size)
{
	if (!addr || !size)
		return false;
	uintptr_t cur = reinterpret_cast<uintptr_t>(addr);
	const uintptr_t end = cur + size;
	if (end < cur)
		return false;
	while (cur < end) {
		MEMORY_BASIC_INFORMATION mbi{};
		if (!VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)))
			return false;
		if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
			return false;
		const uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
		if (next <= cur)
			return false;
		cur = next;
	}
	return true;
}

namespace {

bool SafeReadBytesSeh(const void *src, void *dst, size_t size)
{
	__try {
		memcpy(dst, src, size);
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

} // namespace

bool SafeReadBytes(const void *src, void *dst, size_t size)
{
	if (!src || !dst || !size || !IsReadableRange(src, size))
		return false;
	ScopedSehProbe probe;
	return SafeReadBytesSeh(src, dst, size);
}

bool FastReadGtaBytes(const void *src, void *dst, size_t size)
{
	const uintptr_t addr = reinterpret_cast<uintptr_t>(src);
	if (addr < 0x10000u || !dst || !size || addr > UINTPTR_MAX - size || !IsGta10US())
		return false;
	ScopedSehProbe probe;
	return SafeReadBytesSeh(src, dst, size);
}

bool PatchBytes(uintptr_t addr, const void *expect, const void *data, size_t n)
{
	if (!addr || !data || !n)
		return false;
	__try {
		if (expect && (!IsReadableRange(reinterpret_cast<void *>(addr), n) ||
		               memcmp(reinterpret_cast<void *>(addr), expect, n) != 0)) {
			return false;
		}
		DWORD oldProt = 0;
		if (!VirtualProtect(reinterpret_cast<void *>(addr), n, PAGE_EXECUTE_READWRITE, &oldProt))
			return false;
		if (n == 4 && (addr & 3u) == 0) {
			LONG v = 0;
			memcpy(&v, data, 4);
			InterlockedExchange(reinterpret_cast<volatile LONG *>(addr), v);
		} else {
			memcpy(reinterpret_cast<void *>(addr), data, n);
		}
		VirtualProtect(reinterpret_cast<void *>(addr), n, oldProt, &oldProt);
		if (auto cb = g_patchProtRestoreCb.load(std::memory_order_acquire)) cb(addr, n);
		FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void *>(addr), n);
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

bool PatchIat(HMODULE mod, const char *dll, const char *fn, void *hook, void **orig)
{
	if (!mod || !dll || !fn || !hook)
		return false;
	__try {
		auto *base = reinterpret_cast<uint8_t *>(mod);
		auto *dos  = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
		if (!IsReadableRange(dos, sizeof(*dos)) || dos->e_magic != IMAGE_DOS_SIGNATURE)
			return false;
		auto *nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
		if (!IsReadableRange(nt, sizeof(*nt)) || nt->Signature != IMAGE_NT_SIGNATURE)
			return false;
		const auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		const auto bounds = ComputePeImportDirBounds(nt->OptionalHeader.SizeOfImage, dir.VirtualAddress,
		                                             dir.Size, sizeof(IMAGE_IMPORT_DESCRIPTOR));
		if (!bounds.valid)
			return false;

		const auto *imps = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR *>(base + bounds.dirRva);
		for (uint32_t di = 0u; di < bounds.maxDescriptors && imps[di].Name != 0u; ++di) {
			const auto &imp = imps[di];
			if (!PeRvaRangeValid(bounds.imageSize, imp.Name, 1u))
				continue;
			const char *modName = reinterpret_cast<const char *>(base + imp.Name);
			if (dll && _stricmp(modName, dll) != 0)
				continue;
			const uint32_t oftRva = imp.OriginalFirstThunk ? imp.OriginalFirstThunk : imp.FirstThunk;
			if (!PeRvaRangeValid(bounds.imageSize, oftRva, sizeof(IMAGE_THUNK_DATA)) ||
			    !PeRvaRangeValid(bounds.imageSize, imp.FirstThunk, sizeof(IMAGE_THUNK_DATA)))
				continue;
			auto *oft = reinterpret_cast<IMAGE_THUNK_DATA *>(base + oftRva);
			auto *ft  = reinterpret_cast<IMAGE_THUNK_DATA *>(base + imp.FirstThunk);
			for (uint32_t ti = 0u; ti < kPeMaxImportThunks; ++ti) {
				const uint32_t need = (ti + 1u) * static_cast<uint32_t>(sizeof(IMAGE_THUNK_DATA));
				if (!PeRvaRangeValid(bounds.imageSize, oftRva, need) ||
				    !PeRvaRangeValid(bounds.imageSize, imp.FirstThunk, need))
					break;
				if (!oft[ti].u1.AddressOfData)
					break;
				if (IMAGE_SNAP_BY_ORDINAL(oft[ti].u1.Ordinal))
					continue;
				const uint32_t ibnRva = static_cast<uint32_t>(oft[ti].u1.AddressOfData);
				if (!PeRvaRangeValid(bounds.imageSize, ibnRva, sizeof(IMAGE_IMPORT_BY_NAME)))
					continue;
				auto *ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + ibnRva);
				if (strcmp(reinterpret_cast<char *>(ibn->Name), fn) != 0)
					continue;
				if (orig)
					*orig = reinterpret_cast<void *>(ft[ti].u1.Function);
				return PatchBytes(reinterpret_cast<uintptr_t>(&ft[ti].u1.Function), nullptr, &hook, sizeof(hook));
			}
		}
		return false;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

bool PatchDelayIat(HMODULE mod, const char *dll, const char *fn, void *hook, void **orig)
{
	if (!mod || !fn || !hook)
		return false;
	__try {
		auto *base = reinterpret_cast<uint8_t *>(mod);
		auto *dos  = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
		if (!IsReadableRange(dos, sizeof(*dos)) || dos->e_magic != IMAGE_DOS_SIGNATURE)
			return false;
		auto *nt = reinterpret_cast<IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
		if (!IsReadableRange(nt, sizeof(*nt)) || nt->Signature != IMAGE_NT_SIGNATURE)
			return false;
		const auto &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
		const auto bounds = ComputePeImportDirBounds(nt->OptionalHeader.SizeOfImage, dir.VirtualAddress,
		                                             dir.Size, sizeof(IMAGE_DELAYLOAD_DESCRIPTOR));
		if (!bounds.valid)
			return false;

		const auto *descs = reinterpret_cast<const IMAGE_DELAYLOAD_DESCRIPTOR *>(base + bounds.dirRva);
		const uintptr_t baseAddr = reinterpret_cast<uintptr_t>(base);
		auto fieldToRva = [baseAddr](DWORD val, bool rvaBased) -> uint32_t {
			if (!val) return 0u;
			if (rvaBased) return static_cast<uint32_t>(val);
			return (static_cast<uintptr_t>(val) >= baseAddr) ? static_cast<uint32_t>(static_cast<uintptr_t>(val) - baseAddr) : 0u;
		};

		for (uint32_t di = 0u; di < bounds.maxDescriptors && descs[di].DllNameRVA != 0u; ++di) {
			const auto &d = descs[di];
			const bool rvaBased = (d.Attributes.RvaBased != 0u);
			const uint32_t nameRva = fieldToRva(d.DllNameRVA, rvaBased);
			const uint32_t iatRva  = fieldToRva(d.ImportAddressTableRVA, rvaBased);
			const uint32_t intRva  = fieldToRva(d.ImportNameTableRVA, rvaBased);
			if (!nameRva || !iatRva || !intRva)
				continue;
			if (!PeRvaRangeValid(bounds.imageSize, nameRva, 1u) ||
			    !PeRvaRangeValid(bounds.imageSize, iatRva, sizeof(IMAGE_THUNK_DATA)) ||
			    !PeRvaRangeValid(bounds.imageSize, intRva, sizeof(IMAGE_THUNK_DATA)))
				continue;
			const char *modName = reinterpret_cast<const char *>(base + nameRva);
			if (dll && _stricmp(modName, dll) != 0)
				continue;
			auto *oft = reinterpret_cast<IMAGE_THUNK_DATA *>(base + intRva);
			auto *ft  = reinterpret_cast<IMAGE_THUNK_DATA *>(base + iatRva);
			for (uint32_t ti = 0u; ti < kPeMaxImportThunks; ++ti) {
				const uint32_t need = (ti + 1u) * static_cast<uint32_t>(sizeof(IMAGE_THUNK_DATA));
				if (!PeRvaRangeValid(bounds.imageSize, intRva, need) ||
				    !PeRvaRangeValid(bounds.imageSize, iatRva, need))
					break;
				if (!oft[ti].u1.AddressOfData)
					break;
				if (IMAGE_SNAP_BY_ORDINAL(oft[ti].u1.Ordinal))
					continue;
				const uint32_t ibnRva = fieldToRva(static_cast<DWORD>(oft[ti].u1.AddressOfData), rvaBased);
				if (!ibnRva || !PeRvaRangeValid(bounds.imageSize, ibnRva, sizeof(IMAGE_IMPORT_BY_NAME)))
					continue;
				auto *ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + ibnRva);
				if (strcmp(reinterpret_cast<char *>(ibn->Name), fn) != 0)
					continue;
				if (orig)
					*orig = reinterpret_cast<void *>(ft[ti].u1.Function);
				return PatchBytes(reinterpret_cast<uintptr_t>(&ft[ti].u1.Function), nullptr, &hook, sizeof(hook));
			}
		}
		return false;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

namespace {

using GetWindowLongFn = LONG(WINAPI *)(HWND, int);
using SetWindowLongFn = LONG(WINAPI *)(HWND, int, LONG);
GetWindowLongFn g_pGetWindowLongW = nullptr;
GetWindowLongFn g_pGetWindowLongA = nullptr;
SetWindowLongFn g_pSetWindowLongW = nullptr;
SetWindowLongFn g_pSetWindowLongA = nullptr;

LONG WINAPI hkDxgiGetWindowLongA(HWND hWnd, int nIndex)
{
	// Amazing aggmain.asi hooks GetWindowLongA with a lockless unpatch/MakeJMP sequence for nIndex != GWL_WNDPROC.
	// Forwarding style/userdata queries to GetWindowLongW avoids torn-JMP crashes when RenderThread calls Present().
	if (nIndex != GWL_WNDPROC && g_pGetWindowLongW)
		return g_pGetWindowLongW(hWnd, nIndex);
	return g_pGetWindowLongA ? g_pGetWindowLongA(hWnd, nIndex) : 0;
}

LONG WINAPI hkDxgiSetWindowLongA(HWND hWnd, int nIndex, LONG dwNewLong)
{
	if (nIndex != GWL_WNDPROC && g_pSetWindowLongW)
		return g_pSetWindowLongW(hWnd, nIndex, dwNewLong);
	return g_pSetWindowLongA ? g_pSetWindowLongA(hWnd, nIndex, dwNewLong) : 0;
}

} // namespace

bool InstallAmazingDxgiWindowLongGuard()
{
	static std::atomic<bool> s_done{ false };
	if (s_done.exchange(true, std::memory_order_acq_rel))
		return true;
	HMODULE user32 = GetModuleHandleA("user32.dll");
	if (!user32) user32 = LoadLibraryA("user32.dll");
	if (!user32) return false;
	g_pGetWindowLongW = reinterpret_cast<GetWindowLongFn>(GetProcAddress(user32, "GetWindowLongW"));
	g_pGetWindowLongA = reinterpret_cast<GetWindowLongFn>(GetProcAddress(user32, "GetWindowLongA"));
	g_pSetWindowLongW = reinterpret_cast<SetWindowLongFn>(GetProcAddress(user32, "SetWindowLongW"));
	g_pSetWindowLongA = reinterpret_cast<SetWindowLongFn>(GetProcAddress(user32, "SetWindowLongA"));
	if (!g_pGetWindowLongW || !g_pSetWindowLongW) return false;
	bool patchedAny = false;
	const wchar_t *mods[] = { L"dxgi.dll", L"d3d11.dll" };
	for (const wchar_t *name : mods) {
		HMODULE hm = GetModuleHandleW(name);
		if (!hm) continue;
		const bool g1 = PatchDelayIat(hm, nullptr, "GetWindowLongA", reinterpret_cast<void *>(&hkDxgiGetWindowLongA), nullptr);
		const bool g2 = PatchIat(hm, nullptr, "GetWindowLongA", reinterpret_cast<void *>(&hkDxgiGetWindowLongA), nullptr);
		const bool s1 = PatchDelayIat(hm, nullptr, "SetWindowLongA", reinterpret_cast<void *>(&hkDxgiSetWindowLongA), nullptr);
		const bool s2 = PatchIat(hm, nullptr, "SetWindowLongA", reinterpret_cast<void *>(&hkDxgiSetWindowLongA), nullptr);
		if (g1 || g2 || s1 || s2) {
			patchedAny = true;
			LogInfo("AmazingDxgiGuard: redirected %ls WindowLongA IAT (get=%d/%d set=%d/%d)",
			        name, g1 ? 1 : 0, g2 ? 1 : 0, s1 ? 1 : 0, s2 ? 1 : 0);
		}
	}
	return patchedAny;
}

void *ResolveExportRaw(HMODULE mod, const char *exportName)
{
	if (!mod || !exportName)
		return nullptr;
	// RtlFindExportedRoutineByName bypasses Windows shim GetProcAddress redirections.
	using RtlFindExportFn = void *(NTAPI *)(void *, const char *);
	if (HMODULE ntdll = GetModuleHandleA("ntdll.dll")) {
		auto fn = reinterpret_cast<RtlFindExportFn>(GetProcAddress(ntdll, "RtlFindExportedRoutineByName"));
		if (fn) {
			if (void *p = fn(mod, exportName))
				return p;
		}
	}
	return reinterpret_cast<void *>(GetProcAddress(mod, exportName));
}

bool GetModuleImageRange(HMODULE mod, uintptr_t &startOut, uintptr_t &endOut)
{
	if (!mod)
		return false;
	__try {
		auto *base = reinterpret_cast<const uint8_t *>(mod);
		auto *dos  = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
		if (!IsReadableRange(dos, sizeof(*dos)) || dos->e_magic != IMAGE_DOS_SIGNATURE)
			return false;
		auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
		if (!IsReadableRange(nt, sizeof(*nt)) || nt->Signature != IMAGE_NT_SIGNATURE)
			return false;
		startOut = reinterpret_cast<uintptr_t>(base);
		endOut   = startOut + nt->OptionalHeader.SizeOfImage;
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

bool PatchInlineJump5(void *targetFn, void *hook, void **origTrampoline)
{
	auto *target = reinterpret_cast<uint8_t *>(targetFn);
	if (!target || !hook || !IsReadableRange(target, 12))
		return false;

	// Already hotpatched (EB F9 + E9 rel32 at p-5): chain cleanly onto existing detour.
	if (target[0] == 0xEB && target[1] == 0xF9 && IsReadableRange(target - 5, 5) && target[-5] == 0xE9) {
		int32_t oldRel = 0;
		memcpy(&oldRel, target - 4, 4);
		void *oldTarget = reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(target) + static_cast<intptr_t>(oldRel));
		if (oldTarget == hook) return true;
		if (!IsExecutableCodeAddr(reinterpret_cast<uintptr_t>(oldTarget))) return false;
		if (ClaimSiteNote(reinterpret_cast<uintptr_t>(target))) {
			char owner[160]{};
			NameAddr(reinterpret_cast<uintptr_t>(oldTarget), owner, sizeof(owner));
			LogInfo("Patch: 0x%08X already hotpatched by %s, chained below it",
			        static_cast<unsigned>(reinterpret_cast<uintptr_t>(target)), owner);
		}
		if (origTrampoline)
			*origTrampoline = oldTarget;
		const int32_t newRel = static_cast<int32_t>(
			reinterpret_cast<uintptr_t>(hook) - reinterpret_cast<uintptr_t>(target));
		if (!PatchBytes(reinterpret_cast<uintptr_t>(target - 4), nullptr, &newRel, 4)) {
			if (origTrampoline) *origTrampoline = nullptr;
			return false;
		}
		return true;
	}

	// Already detoured (E9 rel32 at p): chain cleanly onto existing detour.
	if (target[0] == 0xE9) {
		int32_t oldRel = 0;
		memcpy(&oldRel, target + 1, 4);
		void *oldTarget = reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(target + 5) + static_cast<intptr_t>(oldRel));
		if (oldTarget == hook) return true;
		if (!IsExecutableCodeAddr(reinterpret_cast<uintptr_t>(oldTarget))) return false;
		if (ClaimSiteNote(reinterpret_cast<uintptr_t>(target))) {
			char owner[160]{};
			NameAddr(reinterpret_cast<uintptr_t>(oldTarget), owner, sizeof(owner));
			LogInfo("Patch: 0x%08X already detoured by %s, chained below it",
			        static_cast<unsigned>(reinterpret_cast<uintptr_t>(target)), owner);
		}
		if (origTrampoline)
			*origTrampoline = oldTarget;
		const int32_t rel = Rel32(reinterpret_cast<uintptr_t>(target), reinterpret_cast<uintptr_t>(hook));
		if (!PatchBytes(reinterpret_cast<uintptr_t>(target + 1), nullptr, &rel, 4)) {
			if (origTrampoline) *origTrampoline = nullptr;
			return false;
		}
		return true;
	}

	// Direct jmp [mem32] import thunk.
	if (target[0] == 0xFF && target[1] == 0x25) {
		void **slot = nullptr;
		memcpy(&slot, target + 2, 4);
		if (!slot || !IsReadableRange(slot, sizeof(void *)) || !*slot)
			return false;
		if (*slot == hook) return true;
		if (!IsExecutableCodeAddr(reinterpret_cast<uintptr_t>(*slot)))
			return false;
		if (origTrampoline)
			*origTrampoline = *slot;
		uint8_t jmp[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
		const int32_t rel = Rel32(reinterpret_cast<uintptr_t>(target), reinterpret_cast<uintptr_t>(hook));
		memcpy(jmp + 1, &rel, 4);
		if (!PatchBytes(reinterpret_cast<uintptr_t>(target), nullptr, jmp, 6)) {
			if (origTrampoline) *origTrampoline = nullptr;
			return false;
		}
		return true;
	}

	// Prefer a 5-byte E9 prologue trampoline jumping to target+5 instead of 2-byte Win32 hotpatch (EB F9 -> target+2):
	// if SAMPFUNCS/MinHook/another ASI later overwrites target[0..4] with E9 rel32, target+2 lands mid-displacement and crashes.
	const size_t copyLen = MatchInlinePrologueLen(target);
	if (copyLen >= 5)
		return InstallPrologueTrampoline(target, copyLen, hook, origTrampoline);
	if (HasHotpatchPad(target))
		return ApplyHotpatch(target, hook, origTrampoline);
	return false;
}

bool PatchBottomInlineJump(void *targetFn, void *hook, void **origTrampoline)
{
	auto *target = reinterpret_cast<uint8_t *>(targetFn);
	if (!target || !hook || !IsReadableRange(target, 12))
		return false;

	// If another mod already installed a Win32 hotpatch (EB F9), its trampoline resumes at target+2.
	// Hooking at target+2 places our bottom handler cleanly below that mod in the call chain.
	if (target[0] == 0xEB && target[1] == 0xF9 && IsReadableRange(target - 5, 5) && target[-5] == 0xE9) {
		target += 2;
	} else if (target[0] == 0xE9 || target[0] == 0xEB) {
		if (ClaimSiteNote(reinterpret_cast<uintptr_t>(target))) {
			const SiteProbe probe = ProbeSite(target, 5);
			char owner[160]{};
			NameAddr(probe.target ? probe.target : reinterpret_cast<uintptr_t>(target), owner, sizeof(owner));
			LogWarn("Patch: 0x%08X left untouched - %s (%s)",
			        static_cast<unsigned>(reinterpret_cast<uintptr_t>(target)), SiteShapeNote(probe.shape), owner);
		}
		return false;
	}

	// Never emit 2-byte Win32 hotpatch (EB F9) on d3d9!Reset/Present: MinHook, kthook, and memwrapper
	// fail or emit broken trampolines when chaining onto EB F9, whereas a standard 5-byte E9 chains cleanly.
	const size_t copyLen = MatchInlinePrologueLen(target);
	if (copyLen < 5)
		return false;
	return InstallPrologueTrampoline(target, copyLen, hook, origTrampoline);
}

bool IsExecutableCodeAddr(uintptr_t addr)
{
	if (addr < 0x10000u) return false;
	MEMORY_BASIC_INFORMATION mbi{};
	if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == 0) return false;
	if (mbi.State != MEM_COMMIT) return false;
	const DWORD p = mbi.Protect & 0xFFu;
	return (p == PAGE_EXECUTE || p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY);
}

bool ValidateJumpChainExecutable(void *entry, uintptr_t *outBadAddr)
{
	const auto r = mc::jump_chain::ValidateJumpChainExecutable(
		reinterpret_cast<uintptr_t>(entry),
		[](uintptr_t addr) { return IsExecutableCodeAddr(addr); },
		[](uintptr_t addr, size_t n) { return IsReadableRange(reinterpret_cast<const void *>(addr), n); },
		[](uintptr_t addr) { return reinterpret_cast<const uint8_t *>(addr)[0]; });
	if (outBadAddr) *outBadAddr = r.badAddr;
	return r.valid;
}

bool PatchTrampoline(uintptr_t addr, size_t copyLen, const uint8_t *expect, void *hook, void **origTrampoline,
                     const char *feature)
{
	if (!addr || copyLen < 5 || copyLen > 16 || !hook)
		return false;
	auto *target = reinterpret_cast<uint8_t *>(addr);
	if (!IsReadableRange(target, copyLen))
		return false;

	// If another mod already placed a detour at addr (E9 rel32, EB F9 hotpatch, push+ret, or jmp [mem32]),
	// chain cleanly onto its target so both mods coexist. Refused chaining must never fall through
	// to the trampoline install below - that would overwrite the other module's detour bytes with
	// our own trampoline and break its chain.
	const uintptr_t hookAddr = reinterpret_cast<uintptr_t>(hook);
	const auto verdictAt = [&](uintptr_t site, bool isHotpatch, uintptr_t oldTgt) {
		return mc::VerdictForDetour(site, isHotpatch, oldTgt, hookAddr,
			[](uintptr_t a) { return IsExecutableCodeAddr(a); });
	};
	const auto refuse = [&](const uintptr_t site, const uintptr_t oldTgt, const char *form) {
		if (ClaimSiteNote(site)) {
			char owner[160]{};
			NameAddr(oldTgt, owner, sizeof(owner));
			LogWarn("PatchTrampoline: 0x%08X %s detour not chainable (%s) - hook stays off",
			        static_cast<unsigned>(site), form, oldTgt ? owner : "target is null");
		}
		return false;
	};

	if (target[0] == 0xE9) {
		uint8_t cur5[5]{};
		memcpy(cur5, target, 5);
		int32_t oldRel = 0;
		memcpy(&oldRel, cur5 + 1, 4);
		const uintptr_t oldTgt = addr + 5u + static_cast<uintptr_t>(static_cast<intptr_t>(oldRel));
		const auto v = verdictAt(addr, false, oldTgt);
		if (v == mc::ChainVerdict::kIdempotent) return true;
		if (v == mc::ChainVerdict::kChain) {
			if (ClaimSiteNote(addr)) {
				char owner[160]{};
				NameAddr(oldTgt, owner, sizeof(owner));
				LogInfo("PatchTrampoline: 0x%08X chaining below %s", static_cast<unsigned>(addr), owner);
			}
			if (origTrampoline)
				*origTrampoline = reinterpret_cast<void *>(oldTgt);
			uint8_t jmp[5] = { 0xE9 };
			const int32_t rel = Rel32(addr, hookAddr);
			memcpy(jmp + 1, &rel, 4);
			if (!PatchBytes(addr, cur5, jmp, 5)) {
				if (origTrampoline) *origTrampoline = nullptr;
				return false;
			}
			return true;
		}
		return refuse(addr, oldTgt, "E9");
	}

	if (target[0] == 0xEB && target[1] == 0xF9) {
		uintptr_t oldTgt = 0;
		const uint8_t *cur5 = target - 5;
		if (IsReadableRange(target - 5, 5) && target[-5] == 0xE9) {
			int32_t oldRel = 0;
			memcpy(&oldRel, cur5 + 1, 4);
			oldTgt = addr + static_cast<uintptr_t>(static_cast<intptr_t>(oldRel));
		}
		const auto v = verdictAt(addr, true, oldTgt);
		if (v == mc::ChainVerdict::kIdempotent) return true;
		if (v == mc::ChainVerdict::kChain) {
			if (origTrampoline) *origTrampoline = reinterpret_cast<void *>(oldTgt);
			uint8_t jmp[5] = { 0xE9 };
			const int32_t rel = Rel32(addr - 5u, hookAddr);
			memcpy(jmp + 1, &rel, 4);
			if (!PatchBytes(addr - 5u, cur5, jmp, 5)) {
				if (origTrampoline) *origTrampoline = nullptr;
				return false;
			}
			return true;
		}
		return refuse(addr, oldTgt, "hotpatch");
	}

	if (copyLen >= 6 && target[0] == 0x68 && target[5] == 0xC3) {
		uint8_t cur6[6]{};
		memcpy(cur6, target, 6);
		uintptr_t oldTgt = 0;
		memcpy(&oldTgt, cur6 + 1, 4);
		const auto v = verdictAt(addr, false, oldTgt);
		if (v == mc::ChainVerdict::kIdempotent) return true;
		if (v == mc::ChainVerdict::kChain) {
			if (origTrampoline) *origTrampoline = reinterpret_cast<void *>(oldTgt);
			uint8_t jmp[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
			const int32_t rel = Rel32(addr, hookAddr);
			memcpy(jmp + 1, &rel, 4);
			if (!PatchBytes(addr, cur6, jmp, 6)) {
				if (origTrampoline) *origTrampoline = nullptr;
				return false;
			}
			return true;
		}
		return refuse(addr, oldTgt, "push+ret");
	}

	if (copyLen >= 6 && target[0] == 0xFF && target[1] == 0x25) {
		uint8_t cur6[6]{};
		memcpy(cur6, target, 6);
		uintptr_t slotAddr = 0, oldTgt = 0;
		memcpy(&slotAddr, cur6 + 2, 4);
		const bool slotReadable = IsReadableRange(reinterpret_cast<const void *>(slotAddr), 4) &&
			SafeReadBytes(reinterpret_cast<const void *>(slotAddr), &oldTgt, 4);
		const auto v = slotReadable ? verdictAt(addr, false, oldTgt) : mc::ChainVerdict::kRefuse;
		if (v == mc::ChainVerdict::kIdempotent) return true;
		if (v == mc::ChainVerdict::kChain) {
			if (origTrampoline) *origTrampoline = reinterpret_cast<void *>(oldTgt);
			uint8_t jmp[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
			const int32_t rel = Rel32(addr, hookAddr);
			memcpy(jmp + 1, &rel, 4);
			if (!PatchBytes(addr, cur6, jmp, 6)) {
				if (origTrampoline) *origTrampoline = nullptr;
				return false;
			}
			return true;
		}
		return refuse(addr, oldTgt, "indirect jmp");
	}

	// A foreign detour can hold the site's first five bytes as a call to an allocated stub instead of a
	// jump. Refusing that shape switched three features off on a live install, so chain through it: our
	// E9 takes the site and the stub replays the call, which keeps the other module's handler running.
	if (expect && target[0] == 0xE8) {
		uint8_t cur5[5]{};
		memcpy(cur5, target, 5);
		const uintptr_t callTgt = addr + 5u + static_cast<uintptr_t>(static_cast<intptr_t>(mc::CallRel32FromSite(cur5)));
		mc::CallEntryFacts facts{};
		facts.stockStartsWithCall = (expect[0] == 0xE8);
		facts.targetExecutable    = IsExecutableCodeAddr(callTgt);
		facts.targetInModule      = IsBackedByModule(callTgt);
		const auto v = mc::VerdictForCallEntry(addr, callTgt, hookAddr, facts);
		if (v == mc::CallEntryVerdict::kIdempotent)
			return true;
		// A stock call is the function's own prologue, so the normal path below owns it.
		if (v != mc::CallEntryVerdict::kNotADetour) {
			// Without somewhere to keep the stub the hook could never reach the other module's handler,
			// which would silently drop it. Refuse instead of half-chaining.
			if (v == mc::CallEntryVerdict::kChain && origTrampoline) {
				auto *stub = reinterpret_cast<uint8_t *>(VirtualAlloc(nullptr, mc::kCallDetourTrampBytes,
				                                                      MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
				const uintptr_t stubAddr = reinterpret_cast<uintptr_t>(stub);
				if (stub && mc::EmitCallDetourTrampoline(stub, mc::kCallDetourTrampBytes, stubAddr, callTgt, addr + 5u)) {
					FlushInstructionCache(GetCurrentProcess(), stub, mc::kCallDetourTrampBytes);
					uint8_t jmp[5] = { 0xE9 };
					const int32_t rel = Rel32(addr, hookAddr);
					memcpy(jmp + 1, &rel, 4);
					if (PatchBytes(addr, cur5, jmp, 5)) {
						*origTrampoline = stub;
						if (ClaimSiteNote(addr)) {
							char owner[160]{};
							NameAddr(callTgt, owner, sizeof(owner));
							LogInfo("PatchTrampoline: 0x%08X chaining below a call-form detour (%s)",
							        static_cast<unsigned>(addr), owner);
						}
						return true;
					}
					*origTrampoline = nullptr;
				}
				if (stub) VirtualFree(stub, 0, MEM_RELEASE);
			}
			return refuse(addr, callTgt, "call");
		}
	}

	uint8_t curPrologue[16]{};
	memcpy(curPrologue, target, copyLen);
	if (expect && memcmp(curPrologue, expect, copyLen) != 0) {
		// Another module owns these bytes in a form we do not recognise, so this hook stays off.
		if (ClaimSiteNote(addr)) {
			const SiteProbe probe = ProbeSite(curPrologue, copyLen, addr);
			char owner[160]{};
			NameAddr(probe.target ? probe.target : addr, owner, sizeof(owner));
			const RefusalNote note = MakeRefusalNote(feature);
			LogWarn("PatchTrampoline: 0x%08X refused - prologue is %02X %02X %02X %02X %02X, expected %02X %02X %02X %02X %02X (%s)%s%s",
			        static_cast<unsigned>(addr), curPrologue[0], curPrologue[1], curPrologue[2], curPrologue[3], curPrologue[4],
			        expect[0], expect[1], expect[2], expect[3], expect[4], owner,
			        note.Separator(), note.Feature());
		}
		return false;
	}

	uint8_t *tramp = nullptr;
	if (origTrampoline) {
		constexpr size_t kTrampBytes = 32;
		tramp = reinterpret_cast<uint8_t *>(
			VirtualAlloc(nullptr, kTrampBytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
		if (!tramp)
			return false;
		uint8_t code[kTrampBytes];
		memset(code, 0x90, sizeof(code));
		for (size_t i = 0; i < copyLen; ++i)
			code[i] = curPrologue[i];
		code[copyLen] = 0xE9;
		const int32_t backRel = Rel32(reinterpret_cast<uintptr_t>(tramp + copyLen), addr + copyLen);
		memcpy(code + copyLen + 1, &backRel, 4);
		memcpy(tramp, code, sizeof(code));
		FlushInstructionCache(GetCurrentProcess(), tramp, sizeof(code));
		*origTrampoline = tramp;
	}

	uint8_t patch[16];
	memset(patch, 0x90, copyLen);
	patch[0] = 0xE9;
	const int32_t rel = Rel32(addr, reinterpret_cast<uintptr_t>(hook));
	memcpy(patch + 1, &rel, 4);
	if (!PatchBytes(addr, expect ? expect : curPrologue, patch, copyLen)) {
		if (tramp) VirtualFree(tramp, 0, MEM_RELEASE);
		if (origTrampoline) *origTrampoline = nullptr;
		return false;
	}
	return true;
}

bool PatchOffsetTrampoline(uintptr_t fnAddr, const uint8_t *prefix, size_t prefixLen,
                           const uint8_t *midExpect, size_t midLen, void *hook, void **origTrampoline)
{
	if (!fnAddr || !prefix || prefixLen < 1 || prefixLen > 12 || !midExpect || midLen < 5 || midLen > 12 || !hook)
		return false;
	if (prefixLen + midLen + 5u > 32u)
		return false;
	auto *entry = reinterpret_cast<uint8_t *>(fnAddr);
	if (!IsReadableRange(entry, prefixLen + midLen))
		return false;

	// If another mod already placed a full E9 detour at function entry, chain onto it cleanly.
	if (entry[0] == 0xE9u && prefixLen >= 5u)
		return PatchTrampoline(fnAddr, prefixLen, nullptr, hook, origTrampoline);

	// Leave entry byte 0 untouched so third-party 1-byte RET/restore toggles (0xC3 <-> prefix[0]) stay valid.
	if ((entry[0] != prefix[0] && entry[0] != 0xC3u) ||
	    (prefixLen > 1u && memcmp(entry + 1, prefix + 1, prefixLen - 1u) != 0))
		return false;

	const uintptr_t midAddr = fnAddr + prefixLen;
	auto *mid = reinterpret_cast<uint8_t *>(midAddr);
	if (mid[0] == 0xE9u) {
		void *midTramp = nullptr;
		if (!PatchTrampoline(midAddr, midLen, nullptr, hook, &midTramp))
			return false;
		if (!midTramp)
			return true; // Idempotent re-install at midAddr.
		if (origTrampoline) {
			constexpr size_t kTrampBytes = 32;
			auto *tramp = reinterpret_cast<uint8_t *>(
				VirtualAlloc(nullptr, kTrampBytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
			if (!tramp)
				return false;
			uint8_t code[kTrampBytes];
			memset(code, 0x90, sizeof(code));
			for (size_t i = 0; i < prefixLen; ++i)
				code[i] = prefix[i];
			code[prefixLen] = 0xE9u;
			const int32_t rel = Rel32(reinterpret_cast<uintptr_t>(tramp + prefixLen),
			                          reinterpret_cast<uintptr_t>(midTramp));
			memcpy(code + prefixLen + 1u, &rel, 4);
			memcpy(tramp, code, sizeof(code));
			FlushInstructionCache(GetCurrentProcess(), tramp, sizeof(code));
			*origTrampoline = tramp;
		}
		return true;
	}

	if (memcmp(mid, midExpect, midLen) != 0)
		return false;

	uint8_t *tramp = nullptr;
	if (origTrampoline) {
		constexpr size_t kTrampBytes = 32;
		tramp = reinterpret_cast<uint8_t *>(
			VirtualAlloc(nullptr, kTrampBytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
		if (!tramp)
			return false;
		uint8_t code[kTrampBytes];
		memset(code, 0x90, sizeof(code));
		for (size_t i = 0; i < prefixLen; ++i)
			code[i] = prefix[i];
		for (size_t i = 0; i < midLen; ++i)
			code[prefixLen + i] = midExpect[i];
		const size_t total = prefixLen + midLen;
		code[total] = 0xE9u;
		const int32_t backRel = Rel32(reinterpret_cast<uintptr_t>(tramp + total), midAddr + midLen);
		memcpy(code + total + 1u, &backRel, 4);
		memcpy(tramp, code, sizeof(code));
		FlushInstructionCache(GetCurrentProcess(), tramp, sizeof(code));
		*origTrampoline = tramp;
	}

	uint8_t patch[16];
	memset(patch, 0x90, midLen);
	patch[0] = 0xE9u;
	const int32_t rel = Rel32(midAddr, reinterpret_cast<uintptr_t>(hook));
	memcpy(patch + 1, &rel, 4);
	if (!PatchBytes(midAddr, midExpect, patch, midLen)) {
		if (tramp) VirtualFree(tramp, 0, MEM_RELEASE);
		if (origTrampoline) *origTrampoline = nullptr;
		return false;
	}
	return true;
}

bool PatchExportJump5(HMODULE mod, const char *exportName, void *hook, void **origTrampoline)
{
	return PatchInlineJump5(ResolveExportRaw(mod, exportName), hook, origTrampoline);
}

bool IsGta10US()
{
	static int8_t s_cached = -1;
	if (s_cached >= 0)
		return s_cached != 0;
	uint16_t a = 0, b = 0;
	const bool ok = (SafeReadBytes(reinterpret_cast<const void *>(gta::kExeCheckA), &a, 2) && a == gta::kExeCheckVal) ||
	                (SafeReadBytes(reinterpret_cast<const void *>(gta::kExeCheckB), &b, 2) && b == gta::kExeCheckVal);
	s_cached = ok ? 1 : 0;
	return ok;
}

bool IsProcessLAA()
{
	static std::atomic<int8_t> s_cached{ -1 };
	const int8_t cached = s_cached.load(std::memory_order_acquire);
	if (cached >= 0)
		return cached != 0;
	HMODULE exe = GetModuleHandleA(nullptr);
	if (!exe)
		return false;
	auto *base = reinterpret_cast<const uint8_t *>(exe);
	auto *dos  = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
	if (!IsReadableRange(dos, sizeof(*dos)) || dos->e_magic != IMAGE_DOS_SIGNATURE)
		return false;
	auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
	if (!IsReadableRange(nt, sizeof(*nt)) || nt->Signature != IMAGE_NT_SIGNATURE)
		return false;
	const bool laa = (nt->FileHeader.Characteristics & IMAGE_FILE_LARGE_ADDRESS_AWARE) != 0;
	s_cached.store(laa ? 1 : 0, std::memory_order_release);
	return laa;
}

bool HasLocalD3D9Dll()
{
	char exePath[MAX_PATH] = {};
	if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) == 0)
		return false;
	if (char *sl = strrchr(exePath, '\\'))
		*sl = '\0';
	char d3dPath[MAX_PATH] = {};
	_snprintf_s(d3dPath, sizeof(d3dPath), _TRUNCATE, "%s\\d3d9.dll", exePath);
	return GetFileAttributesA(d3dPath) != INVALID_FILE_ATTRIBUTES;
}

bool IsSystemModulePath(HMODULE mod)
{
	if (!mod)
		return false;
	wchar_t modPath[MAX_PATH] = {};
	wchar_t sysDir[MAX_PATH]  = {};
	wchar_t wowDir[MAX_PATH]  = {};
	if (GetModuleFileNameW(mod, modPath, MAX_PATH) == 0)
		return false;
	const wchar_t *cmpPath = modPath;
	if (cmpPath[0] == L'\\' && cmpPath[1] == L'\\' && cmpPath[2] == L'?' && cmpPath[3] == L'\\')
		cmpPath += 4;
	const UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
	if (sysLen == 0 || sysLen >= MAX_PATH) sysDir[0] = L'\0';
	const UINT wowLen = GetSystemWow64DirectoryW(wowDir, MAX_PATH);
	if (wowLen == 0 || wowLen >= MAX_PATH) wowDir[0] = L'\0';

	auto startsWithDir = [&](const wchar_t *dir) -> bool {
		size_t n = wcslen(dir);
		while (n > 0 && (dir[n - 1] == L'\\' || dir[n - 1] == L'/'))
			--n;
		return n > 0 && _wcsnicmp(cmpPath, dir, n) == 0 &&
		       (cmpPath[n] == L'\\' || cmpPath[n] == L'/');
	};
	return startsWithDir(sysDir) || startsWithDir(wowDir);
}

HMODULE FindLoadedSystemModule(const wchar_t *dllName)
{
	if (!dllName || !dllName[0])
		return nullptr;
	wchar_t dir[MAX_PATH]  = {};
	wchar_t full[MAX_PATH] = {};
	if (GetSystemDirectoryW(dir, MAX_PATH) > 0) {
		_snwprintf_s(full, _countof(full), _TRUNCATE, L"%s\\%s", dir, dllName);
		if (HMODULE hm = GetModuleHandleW(full)) {
			if (IsSystemModulePath(hm))
				return hm;
		}
	}
	if (GetSystemWow64DirectoryW(dir, MAX_PATH) > 0) {
		_snwprintf_s(full, _countof(full), _TRUNCATE, L"%s\\%s", dir, dllName);
		if (HMODULE hm = GetModuleHandleW(full)) {
			if (IsSystemModulePath(hm))
				return hm;
		}
	}
	if (HMODULE hm = GetModuleHandleW(dllName)) {
		if (IsSystemModulePath(hm))
			return hm;
	}
	return nullptr;
}

ModelInfoTable ProbeModelInfoTable()
{
	ModelInfoTable t{};
	t.ptrs  = reinterpret_cast<void **>(gta::kModelInfoPtrsDefault);
	t.count = 20000;

	void **livePtrs = nullptr;
	if (SafeReadBytes(reinterpret_cast<const void *>(gta::kModelInfoPtrLoadImm), &livePtrs, 4) &&
	    IsReadableRange(livePtrs, 64)) {
		t.ptrs = livePtrs;
	}
	uint8_t op = 0;
	if (SafeReadBytes(reinterpret_cast<const void *>(gta::kModelInfoMovzxOp), &op, 1))
		t.uint16Index = (op == 0xB7u);

	auto probeCmpLimit = [](uintptr_t opAddr, uintptr_t immAddr, int32_t &outCnt) -> bool {
		uint16_t cmpOp = 0;
		int32_t  cnt   = 0;
		if (SafeReadBytes(reinterpret_cast<const void *>(opAddr), &cmpOp, 2) &&
		    cmpOp == 0xF981u &&
		    SafeReadBytes(reinterpret_cast<const void *>(immAddr), &cnt, 4) &&
		    cnt >= 1000 && cnt <= 524288) {
			outCnt = cnt;
			return true;
		}
		return false;
	};
	int32_t cntGet = 0, cntHash = 0;
	const bool hasGet  = probeCmpLimit(gta::kModelInfoCountCmpOp, gta::kModelInfoCountImm, cntGet);
	const bool hasHash = probeCmpLimit(gta::kModelInfoHashCountCmpOp, gta::kModelInfoHashCountImm, cntHash);
	if (hasGet || hasHash) {
		const int32_t a = hasGet ? cntGet : 0;
		const int32_t b = hasHash ? cntHash : 0;
		t.count = (a >= b) ? a : b;
		if (t.ptrs != reinterpret_cast<void **>(gta::kModelInfoPtrsDefault) && t.uint16Index && t.count <= 20000)
			t.count = 65535;
	} else if (t.ptrs != reinterpret_cast<void **>(gta::kModelInfoPtrsDefault)) {
		t.count = 65535;
	}
	return t;
}

LPCSTR FormatModloaderSdkMappingName(LPCSTR lpName, DWORD pid, char out[32]) noexcept
{
	if (!lpName || !out) return lpName;
	if (strcmp(lpName, "GTA_PLUGIN_SDK") != 0) return lpName;
	_snprintf_s(out, 32, _TRUNCATE, "MLSDK_%08lX", static_cast<unsigned long>(pid));
	return out;
}

namespace {

using OpenFileMappingAFn   = HANDLE(WINAPI *)(DWORD, BOOL, LPCSTR);
using CreateFileMappingAFn = HANDLE(WINAPI *)(HANDLE, LPSECURITY_ATTRIBUTES, DWORD, DWORD, DWORD, LPCSTR);
OpenFileMappingAFn   g_origOpenFileMappingA   = nullptr;
CreateFileMappingAFn g_origCreateFileMappingA = nullptr;

LPCSTR MaybeRewriteModloaderMappingName(LPCSTR lpName, char out[32]) noexcept
{
	if (!lpName || lpName[0] != 'G') return lpName;
	if (strcmp(lpName, "GTA_PLUGIN_SDK") != 0) return lpName;
	if (GetModuleHandleA("ModLoaderMultiprocess.asi") != nullptr) return lpName;
	return FormatModloaderSdkMappingName(lpName, GetCurrentProcessId(), out);
}

HANDLE WINAPI hkOpenFileMappingA(DWORD dwDesiredAccess, BOOL bInheritHandle, LPCSTR lpName)
{
	char renamed[32]{};
	LPCSTR useName = MaybeRewriteModloaderMappingName(lpName, renamed);
	return g_origOpenFileMappingA ? g_origOpenFileMappingA(dwDesiredAccess, bInheritHandle, useName) : nullptr;
}

HANDLE WINAPI hkCreateFileMappingA(HANDLE hFile, LPSECURITY_ATTRIBUTES lpAttributes, DWORD flProtect,
                                   DWORD dwMaximumSizeHigh, DWORD dwMaximumSizeLow, LPCSTR lpName)
{
	char renamed[32]{};
	LPCSTR useName = MaybeRewriteModloaderMappingName(lpName, renamed);
	return g_origCreateFileMappingA
		? g_origCreateFileMappingA(hFile, lpAttributes, flProtect, dwMaximumSizeHigh, dwMaximumSizeLow, useName)
		: nullptr;
}

} // namespace

void InstallModloaderExceptionGuard()
{
	AddVectoredExceptionHandler(1, ModloaderExcGuardVeh);
	if (HMODULE kb = GetModuleHandleA("kernelbase.dll")) {
		PatchExportJump5(kb, "RaiseException", reinterpret_cast<void *>(&hkRaiseException),
		                 reinterpret_cast<void **>(&g_origRaiseException));
	}
	// ModLoader's ControllerBlockManager stores a raw 32-bit process-private heap pointer inside the
	// global "GTA_PLUGIN_SDK" file mapping. Isolate it per PID so relaunches / multi-window sessions
	// never crash at modloader.asi+0xA34E / +0xAACE reading another process's heap address.
	// Note: CreateFileMappingA / OpenFileMappingA are implemented in kernel32.dll (forwarding to W in kernelbase).
	HMODULE k32 = GetModuleHandleA("kernel32.dll");
	HMODULE kb  = GetModuleHandleA("kernelbase.dll");
	if (!g_origOpenFileMappingA) {
		if (!k32 || !PatchExportJump5(k32, "OpenFileMappingA", reinterpret_cast<void *>(&hkOpenFileMappingA),
		                              reinterpret_cast<void **>(&g_origOpenFileMappingA))) {
			if (kb) PatchExportJump5(kb, "OpenFileMappingA", reinterpret_cast<void *>(&hkOpenFileMappingA),
			                         reinterpret_cast<void **>(&g_origOpenFileMappingA));
		}
	}
	if (!g_origCreateFileMappingA) {
		if (!k32 || !PatchExportJump5(k32, "CreateFileMappingA", reinterpret_cast<void *>(&hkCreateFileMappingA),
		                              reinterpret_cast<void **>(&g_origCreateFileMappingA))) {
			if (kb) PatchExportJump5(kb, "CreateFileMappingA", reinterpret_cast<void *>(&hkCreateFileMappingA),
			                         reinterpret_cast<void **>(&g_origCreateFileMappingA));
		}
	}
}

namespace {

constexpr uint8_t kRxPipePrologue[11] = {
	0xA1, 0x24, 0x7B, 0xC9, 0x00,       // mov eax, dword ptr [0x00C97B24] (RwEngineInstance)
	0x8B, 0x0D, 0x60, 0xBC, 0xC9, 0x00  // mov ecx, dword ptr [0x00C9BC60] (RxPipelineGlobalsOffset)
};
uintptr_t g_rxPipeResumeAddr = gta::kRxPipelineCreateResume;
bool      g_rxPipeGuardOn    = false;

__declspec(naked) void HkRxPipelineCreateGuard()
{
	__asm {
		mov  eax, dword ptr ds:[0x00C97B24]
		test eax, eax
		jz   ret_null
		mov  ecx, dword ptr ds:[0x00C9BC60]
		test ecx, ecx
		jz   ret_null
		cmp  dword ptr [ecx + eax], 0
		jz   ret_null
		cmp  dword ptr [eax + 0x144], 0
		jz   ret_null
		jmp  dword ptr [g_rxPipeResumeAddr]
	ret_null:
		xor  eax, eax
		ret
	}
}

} // namespace

void InstallRxPipelineInitGuard()
{
	if (g_rxPipeGuardOn || !IsGta10US()) return;
	uint8_t cur[11]{};
	if (!SafeReadBytes(reinterpret_cast<const void *>(gta::kRxPipelineCreate), cur, sizeof(cur)))
		return;
	if (memcmp(cur, kRxPipePrologue, sizeof(kRxPipePrologue)) != 0)
		return;
	uint8_t jmp[5]{ 0xE9 };
	const int32_t rel = static_cast<int32_t>(
		reinterpret_cast<uintptr_t>(&HkRxPipelineCreateGuard) - (gta::kRxPipelineCreate + 5u));
	memcpy(jmp + 1, &rel, 4);
	if (PatchBytes(gta::kRxPipelineCreate, kRxPipePrologue, jmp, 5))
		g_rxPipeGuardOn = true;
}

void ShutdownRxPipelineInitGuard()
{
	if (!g_rxPipeGuardOn) return;
	uint8_t cur = 0;
	if (SafeReadBytes(reinterpret_cast<const void *>(gta::kRxPipelineCreate), &cur, 1) && cur == 0xE9u)
		PatchBytes(gta::kRxPipelineCreate, nullptr, kRxPipePrologue, 5);
	g_rxPipeGuardOn = false;
}

namespace {

// Vanilla RwD3D9DynamicVertexBufferCreate (0x007F5A32..0x007F5A38, 7 bytes):
//   007F5A32: 85 F6     test esi, esi
//   007F5A34: 74 2E     je   007F5A64
//   007F5A36: 8B 46 08  mov  eax, [esi+8]
//   --- 0x007F5A39: 50 8B 08 FF 51 08 (push eax; mov ecx,[eax]; call [ecx+8]) ---
// We MUST NOT touch 0x007F5A39..0x007F5A3E because Arizona (vorbisfile.dll) late-patches a 5-byte
// CALL (E8 ..) at 0x007F5A39 during on_load_game; patching at 0x007F5A36 would get bytes +3..+4
// overwritten into a wild JMP (0x7C68xxxx). Patching 0x007F5A32..0x007F5A38 leaves 0x007F5A39 clean.
constexpr uint8_t kRwDynVbExpect[7]   = { 0x85u, 0xF6u, 0x74u, 0x2Eu, 0x8Bu, 0x46u, 0x08u };
uintptr_t         g_rwDynVbAllocAddr   = gta::kRwD3D9DynVbReleaseSite + 4u + 0x2Eu; // 0x007F5A64
uintptr_t         g_rwDynVbReleaseAddr = gta::kRwD3D9DynVbReleaseSite + 7u;        // 0x007F5A39
uintptr_t         g_rwDynVbSkipAddr    = gta::kRwD3D9DynVbReleaseSite + 13u;       // 0x007F5A3F
bool              g_rwDynVbGuardOn     = false;

// Static .text guard (zero VirtualAlloc / zero RWX pages) matching HkRxPipelineCreateGuard.
__declspec(naked) void HkRwDynVbNullGuard()
{
	__asm {
		test esi, esi
		je   alloc_new
		mov  eax, dword ptr [esi + 8]
		test eax, eax
		je   skip_release
		mov  ecx, dword ptr [eax]
		test ecx, ecx
		je   skip_release
		jmp  dword ptr [g_rwDynVbReleaseAddr]
	skip_release:
		jmp  dword ptr [g_rwDynVbSkipAddr]
	alloc_new:
		jmp  dword ptr [g_rwDynVbAllocAddr]
	}
}

} // namespace

bool InstallRwDynVbNullGuardAt(uintptr_t site)
{
	uint8_t cur[7]{};
	if (!site || !SafeReadBytes(reinterpret_cast<const void *>(site), cur, sizeof(cur)))
		return false;
	if (memcmp(cur, kRwDynVbExpect, sizeof(kRwDynVbExpect)) != 0)
		return false;

	g_rwDynVbAllocAddr   = site + 4u + 0x2Eu;
	g_rwDynVbReleaseAddr = site + 7u;
	g_rwDynVbSkipAddr    = site + 13u;
	uint8_t patch[7] = { 0xE9u, 0, 0, 0, 0, 0x90u, 0x90u };
	const int32_t rel = Rel32(site, reinterpret_cast<uintptr_t>(&HkRwDynVbNullGuard));
	memcpy(patch + 1, &rel, 4);
	return PatchBytes(site, kRwDynVbExpect, patch, sizeof(patch));
}

void InstallRwDynVbNullGuard()
{
	if (g_rwDynVbGuardOn || !IsGta10US()) return;
	if (InstallRwDynVbNullGuardAt(gta::kRwD3D9DynVbReleaseSite)) {
		g_rwDynVbGuardOn = true;
		LogInfo("RwDynVbNullGuard: armed at 0x%08X -> 0x%08X",
		        static_cast<unsigned>(gta::kRwD3D9DynVbReleaseSite),
		        static_cast<unsigned>(reinterpret_cast<uintptr_t>(&HkRwDynVbNullGuard)));
	}
}

void ShutdownRwDynVbNullGuard()
{
	if (!g_rwDynVbGuardOn) return;
	uint8_t cur = 0;
	if (SafeReadBytes(reinterpret_cast<const void *>(gta::kRwD3D9DynVbReleaseSite), &cur, 1) && cur == 0xE9u)
		PatchBytes(gta::kRwD3D9DynVbReleaseSite, nullptr, kRwDynVbExpect, sizeof(kRwDynVbExpect));
	g_rwDynVbGuardOn = false;
}

namespace {

using LoadLibraryExWFn = HMODULE(WINAPI *)(LPCWSTR, HANDLE, DWORD);
LoadLibraryExWFn                   g_origLoadLibraryExW = nullptr;
std::atomic<bool>                  g_supersededGuardOn{ false };
std::atomic<PreLoadLibraryFn>      g_preLoadLibFn{ nullptr };
std::atomic<LoadLibraryRedirectFn> g_redirectLibFn{ nullptr };
std::atomic<DWORD>                 g_dllMainAttachTid{ 0u };

bool IsSupersededPluginFilename(LPCWSTR path, char *outBase, size_t outCap)
{
	if (reinterpret_cast<uintptr_t>(path) < 0x10000u || !path[0]) return false;
	const wchar_t *base = path;
	for (const wchar_t *p = path; *p; ++p) {
		if (*p == L'\\' || *p == L'/') base = p + 1;
	}
	char lower[128]{};
	size_t n = 0;
	for (const wchar_t *p = base; *p && n + 1 < sizeof(lower); ++p) {
		const unsigned ch = static_cast<unsigned>(*p);
		lower[n++] = (ch < 128u) ? static_cast<char>(tolower(static_cast<int>(ch))) : '?';
	}
	if (base[n]) return false;
	lower[n] = '\0';
	if (char *dot = strrchr(lower, '.')) {
		if (strcmp(dot, ".asi") != 0 && strcmp(dot, ".dll") != 0) return false;
		*dot = '\0';
	}
	// Loaders use ordering prefixes and browsers append copy numbers. A shared substring
	// alone also matches unrelated plugins such as ModernTicket.asi (#13).
	const char *stem = lower + strspn(lower, " !#_-.0123456789");
	if (char *copy = strrchr(lower, '('); copy && copy > stem && copy[-1] == ' ') {
		const size_t digits = strspn(copy + 1, "0123456789");
		if (digits && strcmp(copy + 1 + digits, ")") == 0) copy[-1] = '\0';
	}
	if (strcmp(stem, "modernfpsboost") != 0 && strcmp(stem, "moderndisplay") != 0 &&
	    strcmp(stem, "moderntick") != 0 && strcmp(stem, "moderntickbysoftikinquisitor") != 0) {
		return false;
	}
	if (outBase && outCap > 0) {
		size_t k = 0;
		for (const wchar_t *p = base; *p && k + 1 < outCap; ++p) {
			const unsigned ch = static_cast<unsigned>(*p);
			outBase[k++] = (ch >= 0x20u && ch < 127u) ? static_cast<char>(ch) : '?';
		}
		outBase[k] = '\0';
	}
	return true;
}

HMODULE WINAPI hkLoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags)
{
	constexpr DWORD kDataFlags =
		LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE;
	const bool isCodeLoad = (dwFlags & kDataFlags) == 0u;
	if (isCodeLoad && g_supersededGuardOn.load(std::memory_order_acquire)) {
		char baseName[128]{};
		if (IsSupersededPluginFilename(lpLibFileName, baseName, sizeof(baseName))) {
			LogInfo("CompatGuard: skipped '%s' (already built into ModernCore)", baseName);
			SetLastError(ERROR_DLL_INIT_FAILED);
			return nullptr;
		}
	}
	static thread_local bool t_inBridgeHook = false;
	wchar_t redirected[MAX_PATH]{};
	LPCWSTR effPath = lpLibFileName;
	if (isCodeLoad && !t_inBridgeHook &&
	    g_dllMainAttachTid.load(std::memory_order_acquire) != GetCurrentThreadId()) {
		t_inBridgeHook = true;
		if (auto preFn = g_preLoadLibFn.load(std::memory_order_acquire))
			preFn();
		if (effPath) {
			if (auto redirFn = g_redirectLibFn.load(std::memory_order_acquire)) {
				if (redirFn(effPath, redirected, _countof(redirected)) && redirected[0])
					effPath = redirected;
			}
		}
		t_inBridgeHook = false;
	}
	return g_origLoadLibraryExW ? g_origLoadLibraryExW(effPath, hFile, dwFlags) : nullptr;
}

} // namespace

void SetLoadLibraryBridgeHooks(PreLoadLibraryFn preLoad, LoadLibraryRedirectFn redirect)
{
	g_preLoadLibFn.store(preLoad, std::memory_order_release);
	g_redirectLibFn.store(redirect, std::memory_order_release);
}

void SetDllMainAttachActive(bool active)
{
	g_dllMainAttachTid.store(active ? GetCurrentThreadId() : 0u, std::memory_order_release);
}

void InstallSupersededPluginGuard()
{
	if (g_origLoadLibraryExW) {
		g_supersededGuardOn.store(true, std::memory_order_release);
		return;
	}
	HMODULE kb = GetModuleHandleA("kernelbase.dll");
	if (kb && PatchExportJump5(kb, "LoadLibraryExW", reinterpret_cast<void *>(&hkLoadLibraryExW),
	                           reinterpret_cast<void **>(&g_origLoadLibraryExW))) {
		g_supersededGuardOn.store(true, std::memory_order_release);
		return;
	}
	if (HMODULE k32 = GetModuleHandleA("kernel32.dll")) {
		if (PatchExportJump5(k32, "LoadLibraryExW", reinterpret_cast<void *>(&hkLoadLibraryExW),
		                     reinterpret_cast<void **>(&g_origLoadLibraryExW))) {
			g_supersededGuardOn.store(true, std::memory_order_release);
		}
	}
}

void ShutdownSupersededPluginGuard()
{
	g_supersededGuardOn.store(false, std::memory_order_release);
}

void InvalidateRwVertexCache(bool includeFvf, uintptr_t boundDecl, uint32_t boundFvf)
{
	if (!IsGta10US()) return;
	auto &lastDecl = *reinterpret_cast<uint32_t *>(gta::kRwD3D9LastVertexDecl);
	auto &lastFvf = *reinterpret_cast<uint32_t *>(gta::kRwD3D9LastFvf);
	UpdateRwVertexCacheValues(lastDecl, lastFvf, includeFvf, boundDecl, boundFvf);
}

bool HasRadmirBadActivatePatch()
{
	if (!IsGta10US()) return false;
	static const uint8_t kRadmirBadJmp[5] = { 0xE9, 0x1D, 0x00, 0x00, 0x00 };
	uint8_t curBytes[5] = {};
	return SafeReadBytes(reinterpret_cast<const void *>(gta::kRadmirActivatePatchSite), curBytes, 5) &&
	       memcmp(curBytes, kRadmirBadJmp, 5) == 0;
}

GtaPoolLayout ProbePedPoolLayout()
{
	static bool s_done = false;
	static GtaPoolLayout s_cached{};
	if (s_done) return s_cached;
	s_done = true;
	if (!IsGta10US()) return s_cached;
	auto readU32 = [](uintptr_t addr, uint32_t &out) -> bool {
		return IsReadableRange(reinterpret_cast<const void *>(addr), 4) &&
		       SafeReadBytes(reinterpret_cast<const void *>(addr), &out, 4);
	};
	auto matchB = [](uintptr_t addr, const uint8_t *pat, size_t n) -> bool {
		uint8_t buf[8]{};
		return n <= sizeof(buf) && SafeReadBytes(reinterpret_cast<const void *>(addr), buf, n) &&
		       memcmp(buf, pat, n) == 0;
	};
	static constexpr uint8_t kMovEdi[2]  = { 0x8B, 0x3D };
	static constexpr uint8_t kImulEbx[2] = { 0x69, 0xDB };
	static constexpr uint8_t kSubEbx[2]  = { 0x81, 0xEB };
	uint32_t pPool = 0, pStr1 = 0, pStr2 = 0;
	if (matchB(gta::kRefProbePedPoolLoad, kMovEdi, 2) &&
	    matchB(gta::kRefProbePedStrideImul, kImulEbx, 2) &&
	    matchB(gta::kRefProbePedStrideSub, kSubEbx, 2) &&
	    readU32(gta::kRefProbePedPoolLoad + 2u, pPool) &&
	    readU32(gta::kRefProbePedStrideImul + 2u, pStr1) &&
	    readU32(gta::kRefProbePedStrideSub + 2u, pStr2) &&
	    pStr1 == pStr2 && pStr1 >= 0x200u && pStr1 <= 0x4000u &&
	    IsReadableRange(reinterpret_cast<const void *>(pPool), 4)) {
		s_cached = { pPool, static_cast<int32_t>(pStr1), true };
	}
	return s_cached;
}

GtaPoolLayout ProbeObjectPoolLayout()
{
	static bool s_done = false;
	static GtaPoolLayout s_cached{};
	if (s_done) return s_cached;
	s_done = true;
	if (!IsGta10US()) return s_cached;
	auto readU32 = [](uintptr_t addr, uint32_t &out) -> bool {
		return IsReadableRange(reinterpret_cast<const void *>(addr), 4) &&
		       SafeReadBytes(reinterpret_cast<const void *>(addr), &out, 4);
	};
	auto matchB = [](uintptr_t addr, const uint8_t *pat, size_t n) -> bool {
		uint8_t buf[8]{};
		return n <= sizeof(buf) && SafeReadBytes(reinterpret_cast<const void *>(addr), buf, n) &&
		       memcmp(buf, pat, n) == 0;
	};
	static constexpr uint8_t kMovEbx[2]  = { 0x8B, 0x1D };
	static constexpr uint8_t kImulEdi[2] = { 0x69, 0xFF };
	static constexpr uint8_t kSubEdi[2]  = { 0x81, 0xEF };
	uint32_t oPool = 0, oStr1 = 0, oStr2 = 0;
	if (matchB(gta::kRefProbeObjPoolLoad, kMovEbx, 2) &&
	    matchB(gta::kRefProbeObjStrideImul, kImulEdi, 2) &&
	    matchB(gta::kRefProbeObjStrideSub, kSubEdi, 2) &&
	    readU32(gta::kRefProbeObjPoolLoad + 2u, oPool) &&
	    readU32(gta::kRefProbeObjStrideImul + 2u, oStr1) &&
	    readU32(gta::kRefProbeObjStrideSub + 2u, oStr2) &&
	    oStr1 == oStr2 && oStr1 >= 0x100u && oStr1 <= 0x4000u &&
	    IsReadableRange(reinterpret_cast<const void *>(oPool), 4)) {
		s_cached = { oPool, static_cast<int32_t>(oStr1), true };
	}
	return s_cached;
}

GtaPoolLayout ProbeVehiclePoolLayout()
{
	static bool s_done = false;
	static GtaPoolLayout s_cached{};
	if (s_done) return s_cached;
	s_done = true;
	if (!IsGta10US()) return s_cached;
	auto readU32 = [](uintptr_t addr, uint32_t &out) -> bool {
		return IsReadableRange(reinterpret_cast<const void *>(addr), 4) &&
		       SafeReadBytes(reinterpret_cast<const void *>(addr), &out, 4);
	};
	auto matchB = [](uintptr_t addr, const uint8_t *pat, size_t n) -> bool {
		uint8_t buf[8]{};
		return n <= sizeof(buf) && SafeReadBytes(reinterpret_cast<const void *>(addr), buf, n) &&
		       memcmp(buf, pat, n) == 0;
	};
	static constexpr uint8_t kMovEbx[2]  = { 0x8B, 0x1D };
	static constexpr uint8_t kImulEdi[2] = { 0x69, 0xFF };
	static constexpr uint8_t kSubEdi[2]  = { 0x81, 0xEF };
	uint32_t vPool = 0, vStr1 = 0, vStr2 = 0;
	if (matchB(gta::kRefProbeVehPoolLoad, kMovEbx, 2) &&
	    matchB(gta::kRefProbeVehStrideImul, kImulEdi, 2) &&
	    matchB(gta::kRefProbeVehStrideSub, kSubEdi, 2) &&
	    readU32(gta::kRefProbeVehPoolLoad + 2u, vPool) &&
	    readU32(gta::kRefProbeVehStrideImul + 2u, vStr1) &&
	    readU32(gta::kRefProbeVehStrideSub + 2u, vStr2) &&
	    vStr1 == vStr2 && vStr1 >= 0x400u && vStr1 <= 0x4000u &&
	    IsReadableRange(reinterpret_cast<const void *>(vPool), 4)) {
		s_cached = { vPool, static_cast<int32_t>(vStr1), true };
	}
	return s_cached;
}

} // namespace mc
