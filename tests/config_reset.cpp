// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "core/config_defaults.h"

#include <cstdio>
#include <cstring>

using mc::Config;

namespace {

int g_failures = 0;

void Check(bool cond, const char *what)
{
	if (!cond) { ++g_failures; std::printf("  FAIL: %s\n", what); }
}

// Every field gets a value that differs from its default.
void MakeNonDefault(Config &c)
{
	c.enabled = !c.enabled;
	c.allowTearing = !c.allowTearing;
	c.asyncPresent = !c.asyncPresent;
	c.borderless = !c.borderless;
	c.exclusiveFullscreen = !c.exclusiveFullscreen;
	c.fontAtlas = !c.fontAtlas;
	c.d3dxGpuCopy = !c.d3dxGpuCopy;
	c.retainedStatic = !c.retainedStatic;
	c.retainedDynamic = !c.retainedDynamic;
	c.retainedIm3D = !c.retainedIm3D;
	c.hiZCulling = !c.hiZCulling;
	c.ambientOcclusion = c.ambientOcclusion + 1u;
	c.shaderFog = !c.shaderFog;
	c.decoupledTick = !c.decoupledTick;
	c.rawInput1000Hz = !c.rawInput1000Hz;
	c.cameraInterp = !c.cameraInterp;
	c.worldTextGpu = !c.worldTextGpu;
	c.refPoolFix = !c.refPoolFix;
	c.staticShadowCache = !c.staticShadowCache;
	c.occlusionOff = !c.occlusionOff;
	c.mathSse2 = !c.mathSse2;
	c.arizonaCpuOpt = !c.arizonaCpuOpt;
	c.textureBackup = !c.textureBackup;
	c.hudEnabled = !c.hudEnabled;
	c.hudToggleVk = c.hudToggleVk + 1u;
	c.hudToggleKeyName[0] = 'X';
	std::memset(c.chatCommandName, 'z', sizeof(c.chatCommandName) - 1u);
	c.chatCommandName[sizeof(c.chatCommandName) - 1u] = '\0';
	c.maxFps = 144u;
	c.simHz = 240u;
	c.pedTickHz = 240u;
	c.serverFps = 77;
	c.autoDumpFrame = 4242u;
	c.logEnabled = !c.logEnabled;
	c.startupDiagnostics = !c.startupDiagnostics;
	c.telemetry = !c.telemetry;
	c.language = static_cast<uint8_t>((c.language + 1u) % 3u);
}

} // namespace

int main()
{
	puts("[config_reset]");

	Config custom{};
	MakeNonDefault(custom);
	const Config before = custom;
	const Config defaults{};

	// Field-by-field: padding bytes are unspecified, so a whole-struct memcmp would be flaky.
	mc::ApplyConfigDefaults(custom, defaults);
	Check(custom.enabled == defaults.enabled && custom.allowTearing == defaults.allowTearing &&
	      custom.asyncPresent == defaults.asyncPresent && custom.borderless == defaults.borderless &&
	      custom.exclusiveFullscreen == defaults.exclusiveFullscreen && custom.fontAtlas == defaults.fontAtlas &&
	      custom.d3dxGpuCopy == defaults.d3dxGpuCopy &&
	      custom.retainedStatic == defaults.retainedStatic && custom.retainedDynamic == defaults.retainedDynamic &&
	      custom.retainedIm3D == defaults.retainedIm3D && custom.hiZCulling == defaults.hiZCulling &&
	      custom.ambientOcclusion == defaults.ambientOcclusion && custom.shaderFog == defaults.shaderFog &&
	      custom.decoupledTick == defaults.decoupledTick && custom.rawInput1000Hz == defaults.rawInput1000Hz &&
	      custom.cameraInterp == defaults.cameraInterp && custom.worldTextGpu == defaults.worldTextGpu &&
	      custom.refPoolFix == defaults.refPoolFix && custom.staticShadowCache == defaults.staticShadowCache &&
	      custom.occlusionOff == defaults.occlusionOff && custom.mathSse2 == defaults.mathSse2 &&
	      custom.arizonaCpuOpt == defaults.arizonaCpuOpt && custom.textureBackup == defaults.textureBackup && custom.hudEnabled == defaults.hudEnabled &&
	      custom.hudToggleVk == defaults.hudToggleVk && custom.logEnabled == before.logEnabled &&
	      custom.startupDiagnostics == defaults.startupDiagnostics && custom.telemetry == before.telemetry &&
	      custom.maxFps == defaults.maxFps && custom.simHz == defaults.simHz &&
	      custom.pedTickHz == defaults.pedTickHz && custom.serverFps == defaults.serverFps &&
	      custom.autoDumpFrame == defaults.autoDumpFrame && custom.language == defaults.language,
	      "every scalar field is restored");

	Check(std::strcmp(custom.hudToggleKeyName, defaults.hudToggleKeyName) == 0, "the HUD key name is restored");
	Check(std::strcmp(custom.chatCommandName, before.chatCommandName) == 0, "the chat command survives the reset");

	// Idempotent, and a no-op on an already-default config.
	Config twice = custom;
	mc::ApplyConfigDefaults(twice, defaults);
	Check(twice.maxFps == defaults.maxFps && twice.simHz == defaults.simHz &&
	      std::strcmp(twice.chatCommandName, before.chatCommandName) == 0,
	      "applying the defaults is idempotent");

	// The runtime-owned values ResetConfigDefaults() preserves must stay untouched by the helper.
	Config keep{};
	keep.logEnabled = false;
	keep.telemetry = false;
	mc::ApplyConfigDefaults(keep, defaults);
	Check(!keep.logEnabled && !keep.telemetry, "never re-enable logging or reporting during reset");

	if (g_failures) { std::printf("[config_reset] %d failure(s)\n", g_failures); return 1; }
	puts("[config_reset] OK");
	return 0;
}
