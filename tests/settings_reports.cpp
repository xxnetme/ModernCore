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
#include "core/config.cpp"
#include "ui/overlay_commands.cpp"

static int failures;
static void Check(bool ok, const char *message)
{
	if (ok) return;
	++failures;
	printf("FAIL %s\n", message);
}

static bool LoadSettings(const char *settings, unsigned version = 22)
{
	FILE *file = nullptr;
	if (fopen_s(&file, mc::g_iniPath, "wb")) return false;
	fprintf(file, "[ModernCore]\r\nConfigVersion=%u\r\n%s", version, settings);
	if (fclose(file)) return false;
	mc::LoadConfig();
	return true;
}

int main()
{
	using namespace mc;
	char tmp[MAX_PATH]{};
	if (!GetTempPathA(MAX_PATH, tmp) || !GetTempFileNameA(tmp, "mcr", 0, g_iniPath)) return 2;
	struct Cleanup { ~Cleanup() { DeleteFileA(g_iniPath); } } cleanup;

	if (!LoadSettings("Telemetry=0\r\nLogEnabled=0\r\nMaxFps=120\r\n")) return 2;
	Check(!g_cfg.telemetry, "opt-out ignored at load");
	Check(strcmp(g_cfg.chatCommandName, "mc") == 0, "default chat command lost");
	if (!LoadSettings("Telemetry=0\r\nLogEnabled=0\r\nMaxFps=120\r\nChatCommand=modern\r\n")) return 2;
	ui::hkCmdMc("reset");
	Check(!g_cfg.telemetry && !g_cfg.logEnabled, "reset re-enabled reporting");
	LoadConfig();
	Check(!g_cfg.telemetry && !g_cfg.logEnabled, "reset persisted reporting");
	Check(GetMaxFps() == Config{}.maxFps, "other settings did not reset");
	Check(strcmp(g_cfg.chatCommandName, "modern") == 0, "reset changed or failed to persist the active chat command");
	if (!LoadSettings("ChatCommand=/bad\r\n")) return 2;
	Check(strcmp(g_cfg.chatCommandName, "mc") == 0, "invalid chat command from INI was accepted");
	if (!LoadSettings("Telemetry=1\r\nLogEnabled=0\r\n")) return 2;
	ResetConfigDefaults();
	LoadConfig();
	Check(g_cfg.telemetry && !g_cfg.logEnabled, "opt-in lost on reset");
	if (!LoadSettings("AutoHitchReport=0\r\n", 20)) return 2;
	LoadConfig();
	Check(!g_cfg.telemetry, "legacy opt-out lost on migration");
	if (!LoadSettings("AutoHitchReport=1\r\n", 20)) return 2;
	Check(g_cfg.telemetry, "legacy opt-in lost on migration");
	for (const char *bad : { "Telemetry=1oops\r\n", "Telemetry=2\r\n", "Telemetry=-1\r\n",
	                         "Telemetry=0\r\nAutoHitchReport=1\r\n", "Telemetry=\r\nAutoHitchReport=1\r\n",
	                         "AutoHitchReport=1oops\r\n" }) {
		if (!LoadSettings(bad)) return 2;
		Check(!g_cfg.telemetry, bad);
	}
	// Reporting is opt-in: with no telemetry keys at all it must stay off.
	if (!LoadSettings("MaxFps=120\r\n")) return 2;
	Check(!g_cfg.telemetry, "reporting must be off without any key");
	if (!LoadSettings("StartupDiagnostics=1\r\nTelemetry=0\r\n")) return 2;
	Check(g_cfg.startupDiagnostics && !g_cfg.telemetry, "startup diagnostics did not preserve opt-out");
	SaveConfig();
	LoadConfig();
	Check(g_cfg.startupDiagnostics, "startup diagnostics lost when saving");
	for (const char *setting : { "", "StartupDiagnostics=0\r\n", "StartupDiagnostics=1oops\r\n" }) {
		if (!LoadSettings(setting)) return 2;
		Check(!g_cfg.startupDiagnostics, "startup diagnostics must be explicit");
	}
	if (!LoadSettings("HiZCulling=1\r\nCameraInterp=1\r\nRetainedDynamic=0\r\n")) return 2;
	for (auto *command : {"ab hiz", "ab replay", "ab ret", "ab cam", "ab font", "ab delay", "ab wt", "ab mip"}) ui::hkCmdMc(command);
	Check(!g_cfg.cameraPoseDelay && !g_cfg.worldTextGpu, "last A/B toggle ignored");
	Check(!g_cfg.worldMips && !g_cfg.hiZCulling && !g_cfg.cameraInterp && !g_cfg.decoupledTick && !g_cfg.retainedStatic, "A/B inactive");
	ui::hkCmdMc("fps 144");
	LoadConfig();
	Check(g_cfg.worldMips && g_cfg.cameraPoseDelay && g_cfg.hiZCulling && g_cfg.cameraInterp && g_cfg.decoupledTick && g_cfg.retainedStatic &&
	      !g_cfg.retainedDynamic && g_cfg.retainedIm3D && g_cfg.fontAtlas && g_cfg.worldTextGpu &&
	      GetMaxFps() == 144, "unrelated save persisted temporary A/B settings");
	ui::hkCmdMc("ab cam");
	ui::hkCmdMc("cam 0");
	LoadConfig();
	Check(!g_cfg.cameraInterp, "explicit camera command lost");
	ui::hkCmdMc("ab hiz");
	ui::hkCmdMc("ab mip");
	ResetConfigDefaults();
	Check(g_cfg.worldMips == Config{}.worldMips, "reset retained temporary mip setting");
	LoadConfig();
	Check(g_cfg.hiZCulling == Config{}.hiZCulling, "reset restored A/B overrides");
	printf("Report settings failures=%d\n", failures);
	return failures != 0;
}
