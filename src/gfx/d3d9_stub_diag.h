// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#pragma once

#include <atomic>
#include <stdint.h>

#include "../core/log.h"

namespace mc::gfx {

// D3D9 stubs that return D3D_OK for mod compatibility while logging once per entry point.
enum class D3D9IgnoredCall : uint8_t {
	kProcessVertices             = 0u,
	kSetSoftwareVertexProcessing = 1u,
	kSetClipPlane                = 2u,
	kSetPaletteEntries           = 3u,
	kSetRenderTargetMrt          = 4u,
	kSetStreamSourceFreq         = 5u,
	kSetNPatchMode               = 7u,
	kDrawPatch                   = 8u,
};

inline const char *D3D9IgnoredCallNote(D3D9IgnoredCall call)
{
	switch (call) {
	case D3D9IgnoredCall::kProcessVertices:
		return "ProcessVertices() is ignored - the destination vertex buffer is left unmodified "
		       "(the bridge has no software vertex processing)";
	case D3D9IgnoredCall::kSetSoftwareVertexProcessing:
		return "SetSoftwareVertexProcessing(TRUE) is ignored - the bridge always runs hardware vertex processing";
	case D3D9IgnoredCall::kSetClipPlane:
		return "SetClipPlane() is ignored - user clip planes are not applied";
	case D3D9IgnoredCall::kSetPaletteEntries:
		return "SetPaletteEntries() is ignored - palette entries are not applied to paletted textures";
	case D3D9IgnoredCall::kSetRenderTargetMrt:
		return "SetRenderTarget(idx >= 1) is unsupported - NumSimultaneousRTs is 1";
	case D3D9IgnoredCall::kSetStreamSourceFreq:
		return "SetStreamSourceFreq(divider != 1) is ignored - D3D9 hardware instancing dividers are not applied";
	case D3D9IgnoredCall::kSetNPatchMode:
		return "SetNPatchMode(>0) is ignored - N-patch tessellation is not supported";
	case D3D9IgnoredCall::kDrawPatch:
		return "DrawRectPatch/DrawTriPatch is ignored - higher-order patches are not supported";
	}
	return "unknown ignored D3D9 call";
}

// One-shot per-stub bitmask isolated on its own cache line; fast relaxed load avoids RMW on repeat calls.
struct alignas(64) D3D9IgnoredCallLog {
	std::atomic<uint32_t> claimed{ 0u }; // [Atomic: Any->Any]
	uint8_t               pad[60]{};

	bool Claim(D3D9IgnoredCall call)
	{
		const uint32_t bit = 1u << static_cast<uint32_t>(call);
		if ((claimed.load(std::memory_order_relaxed) & bit) != 0u) return false;
		return (claimed.fetch_or(bit, std::memory_order_relaxed) & bit) == 0u;
	}

	bool Note(D3D9IgnoredCall call)
	{
		if (!Claim(call)) return false;
		LogWarn("D3D9 stub: %s", D3D9IgnoredCallNote(call));
		return true;
	}
};

inline D3D9IgnoredCallLog &D3D9IgnoredCalls()
{
	static constinit D3D9IgnoredCallLog log{};
	return log;
}

} // namespace mc::gfx
