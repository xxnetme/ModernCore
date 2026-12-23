// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#pragma once

#include "config.h"

#include <string.h>

namespace mc {

// Reset only mutable preferences. Logging, reporting consent, the registered chat command
// and startup renderer options must remain untouched while other threads use them.
inline void ApplyConfigDefaults(Config &dst, const Config &def)
{
	dst.enabled             = def.enabled;
	dst.allowTearing        = def.allowTearing;
	dst.asyncPresent        = def.asyncPresent;
	dst.borderless          = def.borderless;
	dst.exclusiveFullscreen = def.exclusiveFullscreen;
	dst.fontAtlas           = def.fontAtlas;
	dst.d3dxGpuCopy         = def.d3dxGpuCopy;
	dst.retainedStatic      = def.retainedStatic;
	dst.retainedDynamic     = def.retainedDynamic;
	dst.retainedIm3D        = def.retainedIm3D;
	dst.hiZCulling          = def.hiZCulling;
	dst.ambientOcclusion    = def.ambientOcclusion;
	dst.shaderFog           = def.shaderFog;
	dst.decoupledTick       = def.decoupledTick;
	dst.rawInput1000Hz      = def.rawInput1000Hz;
	dst.cameraInterp        = def.cameraInterp;
	dst.worldTextGpu        = def.worldTextGpu;
	dst.refPoolFix          = def.refPoolFix;
	dst.staticShadowCache   = def.staticShadowCache;
	dst.occlusionOff        = def.occlusionOff;
	dst.mathSse2            = def.mathSse2;
	dst.arizonaCpuOpt       = def.arizonaCpuOpt;
	dst.textureBackup       = def.textureBackup;
	dst.hudEnabled          = def.hudEnabled;
	dst.hudToggleVk         = def.hudToggleVk;
	dst.hudToggleVkCount    = def.hudToggleVkCount;
	memcpy(dst.hudToggleVks, def.hudToggleVks, sizeof(dst.hudToggleVks));
	dst.maxFps              = def.maxFps;
	dst.simHz               = def.simHz;
	dst.pedTickHz           = def.pedTickHz;
	dst.serverFps           = def.serverFps;
	dst.autoDumpFrame       = def.autoDumpFrame;
	dst.startupDiagnostics  = def.startupDiagnostics;

	memcpy(dst.hudToggleKeyName, def.hudToggleKeyName, sizeof(dst.hudToggleKeyName));
	dst.language = def.language;
}

} // namespace mc
