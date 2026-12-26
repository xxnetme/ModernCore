// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace mc {

struct Config {
	bool     enabled              = true;
	bool     allowTearing         = true;
	bool     asyncPresent         = true;
	bool     gpuPace              = true;  // Hold the RenderThread until the GPU finishes earlier frames (0 = never wait: uncapped FPS, ~1-2 frames more latency)
	bool     borderless           = false;
	bool     exclusiveFullscreen  = false; // True Exclusive Fullscreen (SetFullscreenState(TRUE); /mc fse)
	bool     fontAtlas            = true;
	bool     d3dxGpuCopy          = true;
	bool     retainedStatic       = true;
	bool     retainedDynamic      = true;
	bool     retainedIm3D         = true;
	bool     hiZCulling           = true;
	uint32_t ambientOcclusion     = 0;     // Native D3D11 HBAO+: 0 = off (default), 1 = medium, 2 = high (NVIDIA HQ)
	bool     shaderFog            = true;  // D3D9 SM1.x/2.0 fixed-function fog on custom shaders (1 = on [default], restores fogdist on Amazing/mods)
	bool     decoupledTick        = true;
	bool     rawInput1000Hz       = true;  // Passive RawInput 1000-8000 Hz observer + LMB/RMB/+C click latching
	bool     cameraInterp         = true;  // True 3D GPU Reprojection: 0.0ms RawInput camera + GPU Sub-Tick Motion (ON by default; /mc cam)
	bool     cameraPoseDelay      = true;  // Camera glides from the previous pose over a Sim tick; 0 = newest pose, no lag (/mc ab delay, not saved)
	bool     worldMips            = true;  // mips for buildings drawn outside the retained path (/mc ab mip, not saved)
	bool     worldTextGpu         = true;  // M5 Tier-2 GPU 3D labels + parallel LOS
	bool     refPoolFix           = true;  // Dynamic CReferences pool expansion + sliced prune (up to -30% CPU in crowds)
	bool     staticShadowCache    = true;  // Cache empty CShadows::StoreStaticShadow results (up to -60% CPU in mapping)
	bool     occlusionOff         = true;  // Disable 2004 PS2 CPU software occlusion (-5-19% CPU in dense city)
	bool     mathSse2             = true;  // SSE2 GTA:SA collision, CMatrix & Slerp/HAnim math (-15-20% Sim CPU)
	bool     arizonaCpuOpt        = true;  // Arizona RP ONLY: MinGW SJLJ TEB TLS fast-path + main-thread WinAPI caches
	bool     textureBackup        = false; // Page-file copies of textures for TDR recovery from the start of the session
	static constexpr uint8_t kMaxHudToggleKeys = 3u;
	bool     hudEnabled           = true;  // M6 Telemetry HUD (HudToggleKey / /mc hud)
	uint32_t hudToggleVk          = 0x7Bu; // VK_F12 default (primary/last key of combo; 0 = disabled)
	uint32_t hudToggleVks[kMaxHudToggleKeys] = { 0x7Bu, 0u, 0u };
	uint8_t  hudToggleVkCount     = 1u;    // 0..3 keys required simultaneously
	char     hudToggleKeyName[48] = "F12";
	char     chatCommandName[32]  = "mc";
	uint32_t maxFps               = 0;     // 0 = uncapped
	uint32_t simHz                = 100;   // 100 Hz default (0 = uncapped 1:1 true FPS, or 20-1000 Hz)
	uint32_t pedTickHz            = 100;   // Local player physics tickrate (running/jumping/+C/driving): 100 default, 0 = off, or 20-1000 Hz (/mc pedtick)
	int32_t  serverFps            = 0;     // INI-only SA-MP DrunkLevel FPS reporter: 0 = SimHz (vanilla) [default], -1 = real RenderFPS (<=250), 1..10000 = custom FPS
	uint32_t autoDumpFrame        = 0;     // optional INI developer key: auto-trigger 1-frame dump at frame N
	bool     logEnabled           = true;
	bool     startupDiagnostics   = false;
	bool     fullLog              = false; // Every tick, frame, resource and window event appended to ModernCore.log (/mc log)
	bool     telemetry            = false; // Opt-in: automatic crash reports, FPS & 3-min diagnostics (manual /mc debug still sends)
	uint8_t  language             = 0u;    // 0 = Russian (default), 1 = English, 2 = Chinese
};

extern Config g_cfg;

void InitPaths(void *hModule);
const char *PluginDir();
const char *PluginModulePath();
const char *IniPath();
const char *LogPath();
const char *PrevLogPath();
const char *StatePath();
const char *CrashLogPath();
const char *PendingCrashPath();
const wchar_t *PluginDirW();
const wchar_t *IniPathW();
const wchar_t *LogPathW();
const wchar_t *PrevLogPathW();

void LoadConfig();
void SaveConfig();
void ResetConfigDefaults();
// Changes a setting until restart. Saving other settings keeps its old value in the INI.
void SetForSession(bool Config::*field, bool value);
// The user has chosen the current value explicitly, so save it as usual.
void KeepSessionSetting(bool Config::*field);
bool ParseRate(const char *text, unsigned long minimum, unsigned long maximum, unsigned long &out);
uint32_t GetMaxFps();
void SetMaxFps(uint32_t fps, bool persistToIni);
uint32_t ParseKeyNameToVk(const char *str);
void FormatVkName(uint32_t vk, char *out, size_t cap);
uint32_t NormalizeComboVk(uint32_t vk);
uint8_t ParseKeyComboToVks(const char *str, uint32_t outVks[Config::kMaxHudToggleKeys]);
void FormatVkComboName(const uint32_t *vks, uint8_t count, char *out, size_t cap);
void SetHudToggleCombo(const uint32_t *vks, uint8_t count);

// True only when decoupled sub-tick interpolation / 3D reprojection is actually active
// (CameraInterp enabled, SimHz > 0, and Render FPS cap is uncapped or above SimHz).
inline bool IsSubTickInterpActive()
{
	if (!g_cfg.cameraInterp || g_cfg.simHz == 0u)
		return false;
	const uint32_t cap = GetMaxFps();
	return (cap == 0u || cap > g_cfg.simHz);
}

// Camera hooks serve both features, so turning raw input off must not drop them for camera interpolation.
inline bool WantsCameraHooks(const Config &cfg)
{
	return cfg.cameraInterp || cfg.rawInput1000Hz;
}

// Resolves effective SimHz before ComputeSimPacing:
// - Normal SA-MP: CameraInterp=0 with cap <= simHz drops SimHz to 0 (true 1:1 FPS lockstep).
// - Amazing Online (#243): never unpace SimHz above user's cap when CameraInterp=0 (avoids breaching 200 FPS ceiling).
inline constexpr uint32_t ResolveEffectiveSimHz(uint32_t simHz, uint32_t capFps,
                                                bool cameraInterp, bool hasAmazing) noexcept
{
	if (simHz == 0u) return 0u;
	if (cameraInterp || (capFps > 0u && simHz > capFps) || hasAmazing) return simHz;
	return 0u;
}

// Resolves Sim-to-Render pacing:
// - cfgSimHz == 0: 1:1 True FPS (uncapped if capFps == 0, or exact 1:1 lock-step at capFps).
// - cfgSimHz > 0: Sim always runs at user's exact cfgSimHz (e.g. /mc tick 500 + /mc fps 100 -> 500 Hz Sim / 100 FPS Render via QPC Present pacing).
//   Only uses integer k:1 stride for ultra-low caps (< 60 FPS) to keep high-Hz physics without beat judder.
inline void ComputeSimPacing(uint32_t cfgSimHz, uint32_t capFps, uint32_t &outEffSimHz, uint32_t &outPresentStride)
{
	if (cfgSimHz == 0u) {
		outEffSimHz      = capFps;
		outPresentStride = (capFps > 0u) ? 1u : 0u;
		return;
	}
	const uint32_t baseSim = (cfgSimHz < 20u) ? 20u : ((cfgSimHz > 1000u) ? 1000u : cfgSimHz);
	if (capFps > 0u && capFps < 60u && capFps <= baseSim) {
		// Below 60 FPS (e.g. /fpslimit 30), keep high-Hz physics via exact integer k:1 stride (e.g. 90 Hz / 30 FPS = 3:1).
		uint32_t k = (baseSim + capFps / 2u) / capFps;
		if (k < 1u) k = 1u;
		const uint32_t maxSim = (baseSim > 120u) ? baseSim : 120u;
		if (k > 1u && k * capFps > maxSim) --k;
		outEffSimHz      = k * capFps;
		outPresentStride = k;
	} else {
		// Honor user's exact SimHz independently of MaxFps (e.g. 500 Hz Sim + 100 FPS visual cap).
		outEffSimHz      = baseSim;
		outPresentStride = 0u;
	}
}

} // namespace mc
