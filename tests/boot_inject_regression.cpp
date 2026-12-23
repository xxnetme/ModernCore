// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
// Regression test for Issue #11:
//   1. InitPaths() must NOT self-rename the loaded .dll/.asi on disk (breaks 2nd launch for
//      .bat injectors, Amazing DLL replacements, and load-order prefixes).
//   2. SentinelBootBegin() must NOT force L1 Passive Safe-Mode when a non-system d3d9.dll
//      is already loaded in memory before ModernCore (D3D9Bridge bypasses it via system d3d9.dll).
//   3. Multi-launch Boot Sentinel state transitions: clean shutdown clears guard; 3 consecutive
//      boot failures enter L1 once and automatically recover on the next launch.
//   4. End-to-end live-injection test (when build\ModernCore.asi exists): pre-load a non-system
//      d3d9.dll, load a custom-named copy of ModernCore, and verify IAT LoadLibraryA("d3d9.dll")
//      and GetProcAddress(nonSysD3d9, "Direct3DCreate9") both redirect to system d3d9.dll + hook.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "core/config.h"
#include "core/issue_reporter.h"
#include "core/log.h"
#include "core/patch.h"
#include "core/sentinel.h"

namespace mc {

namespace {
std::atomic<int> g_bootDiagCount{ 0 };
std::string      g_capturedLogs;
} // namespace

void LogInit() {}
void LogMarkShutdown() noexcept {}
void LogShutdown() {}
void RecordLifecycle(LifecycleEvent, uint32_t, uint32_t) {}
void HangWatchdogBeat() {}
void SehProbeEnter() noexcept {}
void SehProbeLeave() noexcept {}

// patch.cpp names the module that owns an address; the host build has no module to look up, so the
// stub answers the same way the real one does when GetModuleHandleEx finds nothing.
void AppendModForAddr(char *buf, size_t cap, uintptr_t addr)
{
	_snprintf_s(buf, cap, _TRUNCATE, "0x%08X (?)", static_cast<unsigned>(addr));
}

void LogInfo(const char *fmt, ...)
{
	char buf[512]{};
	va_list ap;
	va_start(ap, fmt);
	_vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
	va_end(ap);
	g_capturedLogs += "[INFO] ";
	g_capturedLogs += buf;
	g_capturedLogs += "\n";
}

void LogWarn(const char *fmt, ...)
{
	char buf[512]{};
	va_list ap;
	va_start(ap, fmt);
	_vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
	va_end(ap);
	g_capturedLogs += "[WARN] ";
	g_capturedLogs += buf;
	g_capturedLogs += "\n";
}

void LogError(const char *fmt, ...)
{
	char buf[512]{};
	va_list ap;
	va_start(ap, fmt);
	_vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
	va_end(ap);
	g_capturedLogs += "[ERR] ";
	g_capturedLogs += buf;
	g_capturedLogs += "\n";
}

void IssueReportNotifyBootOrDegradeAsync(const char *, const char *)
{
	g_bootDiagCount.fetch_add(1, std::memory_order_acq_rel);
}

} // namespace mc

#include "../src/core/config.cpp"
#include "../src/core/patch.cpp"
static bool g_simulateGta10US = false;
static bool TestGta10US() { return g_simulateGta10US || mc::IsGta10US(); }
static uint32_t g_testFreeVaMB = 0u;
static DWORD g_testTickMs = 0u;
static BOOL TestGlobalMemoryStatusEx(LPMEMORYSTATUSEX status)
{
	if (!g_testFreeVaMB) return GlobalMemoryStatusEx(status);
	status->ullAvailVirtual = static_cast<ULONGLONG>(g_testFreeVaMB) * 1024u * 1024u;
	return TRUE;
}
static DWORD TestGetTickCount() { return g_testTickMs ? g_testTickMs : GetTickCount(); }
#define IsGta10US TestGta10US
#define GlobalMemoryStatusEx TestGlobalMemoryStatusEx
#define GetTickCount TestGetTickCount
#include "../src/core/sentinel.cpp"
#undef GetTickCount
#undef GlobalMemoryStatusEx
#undef IsGta10US

namespace {

int g_fails = 0;

void Check(bool cond, const char *fmt, ...)
{
	if (!cond) {
		++g_fails;
		va_list ap;
		va_start(ap, fmt);
		fprintf(stderr, "[FAIL] ");
		vfprintf(stderr, fmt, ap);
		fprintf(stderr, "\n");
		va_end(ap);
	}
}

std::string MakeTempDir(const char *tag)
{
	char tmp[MAX_PATH]{};
	GetTempPathA(MAX_PATH, tmp);
	char dir[MAX_PATH]{};
	_snprintf_s(dir, sizeof(dir), _TRUNCATE, "%smc_issue11_%s_%lu", tmp, tag,
	            static_cast<unsigned long>(GetCurrentProcessId()));
	CreateDirectoryA(dir, nullptr);
	return std::string(dir);
}

std::string ReadWholeFile(const char *path)
{
	std::string out;
	HANDLE hf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
	                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hf == INVALID_HANDLE_VALUE) return out;
	char buf[1024];
	DWORD n = 0;
	while (ReadFile(hf, buf, sizeof(buf), &n, nullptr) && n > 0)
		out.append(buf, n);
	CloseHandle(hf);
	return out;
}

bool CopySystemDll(const char *dllName, const std::string &dstPath)
{
	char sysDir[MAX_PATH]{};
	if (GetSystemDirectoryA(sysDir, MAX_PATH) == 0) return false;
	char src[MAX_PATH]{};
	_snprintf_s(src, sizeof(src), _TRUNCATE, "%s\\%s", sysDir, dllName);
	return CopyFileA(src, dstPath.c_str(), FALSE) != FALSE;
}

void ResetSentinelGlobalsForTest()
{
	mc::g_consecutiveFails = 0;
	mc::g_healthyFrames    = 0;
	mc::g_bootArmed        = false;
	mc::g_bootCleared      = false;
	mc::g_level.store(static_cast<uint32_t>(mc::DegradeLevel::kL2Passthrough), std::memory_order_release);
	mc::g_capturedLogs.clear();
}

void Test1_InitPathsDoesNotRenameModule()
{
	const std::string dir = MakeTempDir("rename");
	const std::string customDll = dir + "\\ModernCore.dll";
	const std::string canonicalDll = dir + "\\ModernCore(tg @softik_inquisitor).dll";
	DeleteFileA(customDll.c_str());
	DeleteFileA(canonicalDll.c_str());

	const bool copied = CopySystemDll("version.dll", customDll);
	Check(copied, "Test1: failed to copy version.dll to %s", customDll.c_str());
	if (!copied) return;

	HMODULE hm = LoadLibraryA(customDll.c_str());
	Check(hm != nullptr, "Test1: LoadLibraryA(%s) failed (err=%lu)", customDll.c_str(),
	      static_cast<unsigned long>(GetLastError()));
	if (hm) {
		mc::InitPaths(hm);
		const bool origStillExists = (GetFileAttributesA(customDll.c_str()) != INVALID_FILE_ATTRIBUTES);
		const bool renamedCreated  = (GetFileAttributesA(canonicalDll.c_str()) != INVALID_FILE_ATTRIBUTES);
		Check(origStillExists, "Test1: InitPaths renamed/deleted loaded module %s on disk (breaks 2nd launch!)",
		      customDll.c_str());
		Check(!renamedCreated, "Test1: InitPaths unexpectedly created %s", canonicalDll.c_str());
		Check(_stricmp(mc::PluginModulePath(), customDll.c_str()) == 0,
		      "Test1: PluginModulePath changed to '%s' (expected '%s')",
		      mc::PluginModulePath(), customDll.c_str());
		FreeLibrary(hm);
	}
	DeleteFileA(customDll.c_str());
	DeleteFileA(canonicalDll.c_str());
	RemoveDirectoryA(dir.c_str());
}

void Test2_SentinelDoesNotDropToL1WithNonSystemD3D9()
{
	const std::string dir = MakeTempDir("nonsys");
	const std::string fakeD3d9 = dir + "\\d3d9.dll";
	DeleteFileA(fakeD3d9.c_str());

	const bool copied = CopySystemDll("d3d9.dll", fakeD3d9);
	Check(copied, "Test2: failed to copy d3d9.dll to %s", fakeD3d9.c_str());
	if (!copied) return;

	// Pre-load the non-system d3d9.dll before system d3d9.dll (simulates Amazing's 3.8MB d3d9.dll
	// or ENB/ReShade/DXVK loaded by an earlier ASI like enbseries.asi / fastSAMP.asi).
	HMODULE hNonSys = LoadLibraryA(fakeD3d9.c_str());
	Check(hNonSys != nullptr, "Test2: LoadLibraryA(%s) failed", fakeD3d9.c_str());
	if (hNonSys) {
		HMODULE bare = GetModuleHandleA("d3d9.dll");
		Check(bare == hNonSys, "Test2: expected bare GetModuleHandleA(\"d3d9.dll\") to return non-system copy");
		Check(!mc::IsSystemModulePath(hNonSys), "Test2: non-system copy should not match IsSystemModulePath");

		mc::InitPaths(GetModuleHandleA(nullptr));
		DeleteFileA(mc::StatePath());
		mc::g_cfg = mc::Config{};
		mc::g_cfg.enabled = true;
		ResetSentinelGlobalsForTest();

		mc::SentinelBootBegin();
		const auto lvl = mc::SentinelLevel();
		Check(lvl > mc::DegradeLevel::kL1PassiveSafe,
		      "Test2: SentinelBootBegin dropped to L%u when non-system d3d9.dll was pre-loaded (logs: %s)",
		      static_cast<unsigned>(lvl), mc::g_capturedLogs.c_str());

		// Also verify FindLoadedSystemModule finds real system d3d9.dll even though hNonSys is first in PEB.
		char sysDir[MAX_PATH]{}, sysD3d9[MAX_PATH]{};
		if (GetSystemDirectoryA(sysDir, MAX_PATH) > 0) {
			_snprintf_s(sysD3d9, sizeof(sysD3d9), _TRUNCATE, "%s\\d3d9.dll", sysDir);
			HMODULE hSys = LoadLibraryA(sysD3d9);
			Check(hSys != nullptr && hSys != hNonSys, "Test2: failed to load system d3d9.dll alongside non-sys copy");
			if (hSys) {
				Check(GetModuleHandleA("d3d9.dll") == hNonSys,
				      "Test2: bare GetModuleHandleA unexpectedly did not return first-loaded non-sys d3d9");
				HMODULE found = mc::FindLoadedSystemModule(L"d3d9.dll");
				Check(found == hSys, "Test2: FindLoadedSystemModule returned %p (expected sys %p, nonSys %p)",
				      static_cast<void *>(found), static_cast<void *>(hSys), static_cast<void *>(hNonSys));
				FreeLibrary(hSys);
			}
		}

		DeleteFileA(mc::StatePath());
		FreeLibrary(hNonSys);
	}
	DeleteFileA(fakeD3d9.c_str());
	RemoveDirectoryA(dir.c_str());
}

void Test3_BootSentinelMultiLaunchRecovery()
{
	mc::InitPaths(GetModuleHandleA(nullptr));
	WritePrivateProfileStringA(nullptr, nullptr, nullptr, mc::StatePath());
	DeleteFileA(mc::StatePath());
	mc::g_cfg = mc::Config{};
	mc::g_cfg.enabled = true;

	// Launch 1: arm INIT_D3D11, then clean shutdown -> Launch 2 must NOT see a boot failure.
	ResetSentinelGlobalsForTest();
	mc::SentinelBootBegin();
	mc::SentinelSetPhase("INIT_D3D11");
	mc::SentinelShutdown();
	ResetSentinelGlobalsForTest();
	mc::SentinelBootBegin();
	Check(!mc::SentinelHadPrevBootFail(), "Test3: clean SentinelShutdown left stale boot failure");
	Check(mc::SentinelLevel() >= mc::DegradeLevel::kL2Passthrough, "Test3: Launch 2 demoted after clean exit");

	// On non-1.0US (default target=L2):
	//   Crash 1 -> Launch 2 keeps full L2 (single interrupted boot tolerance).
	//   Crash 2 -> Launch 3 demotes L2 -> L1 and clears BootInProgress=0.
	//   Launch 4 -> automatically recovers back to L2 (never permanently stuck in L1!).
	ResetSentinelGlobalsForTest();
	mc::SentinelBootBegin();
	mc::SentinelSetPhase("INIT_D3D11");

	// Launch 2 after Crash 1: single interrupted boot -> keeps full L2, then crashes again.
	ResetSentinelGlobalsForTest();
	mc::SentinelBootBegin();
	Check(mc::SentinelHadPrevBootFail(), "Test3: Launch 2 should observe previous interrupted boot");
	Check(mc::SentinelLevel() == mc::DegradeLevel::kL2Passthrough,
	      "Test3: Launch 2 should tolerate single interrupted boot (got L%u)",
	      static_cast<unsigned>(mc::SentinelLevel()));
	mc::SentinelSetPhase("INIT_D3D11");

	// Launch 3 after Crash 2: 2 consecutive boot failures -> demotes L2 -> L1 and clears BootInProgress=0.
	ResetSentinelGlobalsForTest();
	mc::SentinelBootBegin();
	Check(mc::SentinelLevel() == mc::DegradeLevel::kL1PassiveSafe,
	      "Test3: expected L1 after 2 consecutive boot crashes on L2 target, got L%u",
	      static_cast<unsigned>(mc::SentinelLevel()));

	// Launch 4: must recover automatically back to active level (never permanently stuck in L1!).
	ResetSentinelGlobalsForTest();
	mc::SentinelBootBegin();
	Check(mc::SentinelLevel() == mc::DegradeLevel::kL2Passthrough,
	      "Test3: Launch 4 stuck in L%u after L1 recovery boot",
	      static_cast<unsigned>(mc::SentinelLevel()));
	Check(!mc::SentinelHadPrevBootFail(), "Test3: Launch 4 should reset consecutive fails after L1 recovery");

	WritePrivateProfileStringA(nullptr, nullptr, nullptr, mc::StatePath());
	DeleteFileA(mc::StatePath());
}

void TestAmazingInterruptedBoot()
{
	g_simulateGta10US = true;
	mc::InitPaths(GetModuleHandleA(nullptr));
	DeleteFileA(mc::StatePath());
	mc::g_cfg = mc::Config{};
	mc::g_cfg.enabled = true;
	const unsigned levels[] = {4, 4, 3, 1, 4};
	for (unsigned i = 0; i < 5; ++i) {
		ResetSentinelGlobalsForTest();
		mc::SentinelBootBegin();
		Check(static_cast<unsigned>(mc::SentinelLevel()) == levels[i],
		      "Amazing: unexpected level on launch %u", i + 1u);
		Check(mc::SentinelHadPrevBootFail() == (i > 0 && i < 4),
		      "Amazing: wrong interrupted-boot flag on launch %u", i + 1u);
		const auto &log = mc::g_capturedLogs;
		if (i > 0 && i < 4) {
			Check(log.find(i == 1 ? "prevPhase=INIT_D3D11" : "prevPhase=RUNNING_M4") != std::string::npos,
			      "Amazing: missing previous phase on launch %u", i + 1u);
			const std::string reason = mc::SentinelBootReason();
			Check(!reason.empty() && log.find(reason) != std::string::npos &&
			      reason.find("-> L" + std::to_string(levels[i])) != std::string::npos,
			      "Amazing: diagnostic reason differs from log on launch %u", i + 1u);
		} else {
			Check(!mc::SentinelBootReason()[0], "Amazing: stale diagnostic reason");
		}
		Check((log.find("overlay unavailable") != std::string::npos) == (i == 3),
		      "Amazing: explain unavailable overlay only during passive boot");
		if (i < 3) {
			mc::SentinelSetPhase("INIT_D3D11");
			if (i != 0) mc::SentinelSetPhase("RUNNING_M4");
		}
	}
	Check(GetFileAttributesA(mc::StatePath()) == INVALID_FILE_ATTRIBUTES,
	      "Amazing: stale boot guard after passive recovery");
	mc::SentinelSetPhase("INIT_D3D11");
	mc::SentinelSetPhase("UNRECOGNIZED");
	ResetSentinelGlobalsForTest();
	mc::SentinelBootBegin();
	Check(strstr(mc::SentinelBootReason(), "prevPhase=unknown") != nullptr &&
	      !strstr(mc::SentinelBootReason(), "UNRECOGNIZED"), "Amazing: unvalidated phase in boot report");
	DeleteFileA(mc::StatePath());
	// Fast GPU boot guard clearance: 5 healthy frames clear BootInProgress immediately without a 3000ms wait (#18).
	ResetSentinelGlobalsForTest();
	g_testTickMs = 1000u;
	mc::SentinelBootBegin();
	mc::SentinelSetPhase("INIT_D3D11");
	mc::SentinelSetPhase("RUNNING_M4");
	for (int f = 0; f < 5; ++f) mc::SentinelOnHealthyFrame();
	Check(GetFileAttributesA(mc::StatePath()) == INVALID_FILE_ATTRIBUTES,
	      "Boot guard must clear after 5 healthy frames without waiting 3000ms");
	g_testTickMs = 0u;
	DeleteFileA(mc::StatePath());
	g_simulateGta10US = false;
}

void TestStepDownReachesNextLaunch()
{
	g_simulateGta10US = true;
	mc::InitPaths(GetModuleHandleA(nullptr));
	DeleteFileA(mc::StatePath());
	mc::g_cfg = mc::Config{};
	mc::g_cfg.enabled = true;
	auto launch = [](bool degrade) {
		ResetSentinelGlobalsForTest();
		mc::SentinelBootBegin();
		const auto level = static_cast<unsigned>(mc::SentinelLevel());
		mc::SentinelSetPhase("INIT_D3D11");
		for (int f = 0; f < 5; ++f) mc::SentinelOnHealthyFrame();
		if (degrade) mc::SentinelStepDownTo(mc::DegradeLevel::kL3CoupledRetained, "2 TDRs within 60s");
		return level;
	};
	Check(launch(true) == 4u, "StepDown: first launch starts at L4");
	Check(launch(false) == 3u, "StepDown: the launch after a runtime step-down starts at L3");
	Check(!mc::SentinelHadPrevBootFail(), "StepDown: a runtime step-down is not a failed boot");
	Check(launch(false) == 4u, "StepDown: a healthy launch restores L4");
	// L1 has no renderer, so a step-down to it must not disable the next launch.
	ResetSentinelGlobalsForTest();
	mc::SentinelBootBegin();
	for (int f = 0; f < 5; ++f) mc::SentinelOnHealthyFrame();
	mc::SentinelStepDownTo(mc::DegradeLevel::kL1PassiveSafe, "fault");
	Check(launch(false) == 4u, "StepDown: L1 is not carried over");
	DeleteFileA(mc::StatePath());
	g_simulateGta10US = false;
}

int RunDisabledChild(const char *asiSrcPath, const char *dirArg)
{
	const std::string dir(dirArg);
	const auto dll = dir + "\\CustomInjectedMC.dll";
	const auto ini = dir + "\\ModernCore.ini";
	const auto log = dir + "\\ModernCore.log";
	const auto prev = dir + "\\ModernCore_prev.log";
	const char settings[] = "[ModernCore]\r\nEnabled=0\r\nTelemetry=0\r\nConfigVersion=20\r\n";
	FILE *file = nullptr;
	if (fopen_s(&file, ini.c_str(), "wb")) return 2;
	fputs(settings, file);
	fclose(file);
	if (!CopyFileA(asiSrcPath, dll.c_str(), FALSE) || !CopyFileA(ini.c_str(), prev.c_str(), FALSE)) return 3;
	HMODULE module = LoadLibraryExA(dll.c_str(), nullptr, 0);
	if (!module) return 4;
	Check(GetFileAttributesA(log.c_str()) == INVALID_FILE_ATTRIBUTES, "Enabled=0 opened the session log");
	Check(ReadWholeFile(ini.c_str()) == settings, "Enabled=0 migrated an inactive config");
	Check(ReadWholeFile(prev.c_str()) == settings, "Enabled=0 removed previous diagnostics");
	char name[64]{};
	sprintf_s(name, "Local\\ModernCore_Inst_%lu", GetCurrentProcessId());
	HANDLE guard = OpenMutexA(SYNCHRONIZE, FALSE, name);
	Check(!guard && GetLastError() == ERROR_FILE_NOT_FOUND, "Enabled=0 retained the instance guard");
	if (guard) CloseHandle(guard);
	if (g_fails) return 1;
	return FreeLibrary(module) ? 0 : 5;
}

int RunE2eChild(const char *asiSrcPath, const char *dirArg, bool loadNonSysAfterMc)
{
	const std::string dir(dirArg);
	const std::string fakeD3d9 = dir + "\\d3d9.dll";
	const std::string customMc = dir + "\\CustomInjectedMC.dll";
	const std::string canonMc  = dir + "\\ModernCore(tg @softik_inquisitor).dll";
	const std::string logPath  = dir + "\\ModernCore.log";
	const std::string iniPath  = dir + "\\ModernCore.ini";

	if (!CopySystemDll("d3d9.dll", fakeD3d9) || !CopyFileA(asiSrcPath, customMc.c_str(), FALSE)) {
		fprintf(stderr, "[FAIL] E2E: failed to stage temp DLLs in %s\n", dir.c_str());
		return 1;
	}
	// Disable telemetry in test INI so the child never hits the network.
	{
		const char *ini = "[ModernCore]\r\nEnabled=1\r\nTelemetry=0\r\nLogEnabled=1\r\nConfigVersion=22\r\n";
		HANDLE hf = CreateFileA(iniPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (hf != INVALID_HANDLE_VALUE) {
			DWORD w = 0;
			WriteFile(hf, ini, static_cast<DWORD>(strlen(ini)), &w, nullptr);
			CloseHandle(hf);
		}
	}

	// Reserve LoadLibraryA for the game call. MSVC can reuse a single import address
	// across calls, even when loading the plugin changes that import in between.
	HMODULE hNonSys = nullptr;
	HMODULE hMc     = nullptr;
	if (!loadNonSysAfterMc) {
		// Step 1: Pre-load the non-system d3d9.dll BEFORE ModernCore (exact Amazing / ENB / SAMP bug).
		hNonSys = LoadLibraryExA(fakeD3d9.c_str(), nullptr, 0);
		if (!hNonSys) {
			fprintf(stderr, "[FAIL] E2E: LoadLibraryExA(fakeD3d9) failed\n");
			return 1;
		}
	}

	// Step 2: Load ModernCore under a custom filename (exact golandec6011 / Amazing injector scenario).
	hMc = LoadLibraryExA(customMc.c_str(), nullptr, 0);
	if (!hMc) {
		fprintf(stderr, "[FAIL] E2E: LoadLibraryExA(customMc) failed (err=%lu)\n",
		        static_cast<unsigned long>(GetLastError()));
		return 1;
	}
	if (loadNonSysAfterMc) {
		// Simulate a third-party module (sampp.dll / enbseries.asi) loading a non-system d3d9.dll
		// AFTER ModernCore's DllMain, firing OnLdrDllNotification before gta_sa.exe loads d3d9.dll.
		hNonSys = LoadLibraryExA(fakeD3d9.c_str(), nullptr, 0);
		if (!hNonSys) {
			fprintf(stderr, "[FAIL] E2E-late: LoadLibraryExA(fakeD3d9) failed\n");
			return 1;
		}
	}
	// The game can request D3D9 as soon as the plugin returns, regardless of background preload.
	HMODULE hGot = LoadLibraryA("d3d9.dll");
	Check(GetModuleHandleA(fakeD3d9.c_str()) == hNonSys && !mc::IsSystemModulePath(hNonSys),
	      "E2E(%s): expected the staged d3d9.dll as the non-system module",
	      loadNonSysAfterMc ? "late" : "early");

	// Verify 1: Custom filename was NOT renamed on disk.
	Check(GetFileAttributesA(customMc.c_str()) != INVALID_FILE_ATTRIBUTES,
	      "E2E: ModernCore renamed %s on disk!", customMc.c_str());
	Check(GetFileAttributesA(canonMc.c_str()) == INVALID_FILE_ATTRIBUTES,
	      "E2E: ModernCore unexpectedly created %s", canonMc.c_str());

	// Verify 2: Calling LoadLibraryA("d3d9.dll") through this exe's IAT MUST return SYSTEM d3d9.dll,
	// even though hNonSys is already loaded.
	Check(hGot != nullptr && hGot != hNonSys && mc::IsSystemModulePath(hGot),
	      "E2E(%s): IAT LoadLibraryA(\"d3d9.dll\") returned %p (nonSys=%p, isSys=%d)",
	      loadNonSysAfterMc ? "late" : "early",
	      static_cast<void *>(hGot), static_cast<void *>(hNonSys), mc::IsSystemModulePath(hGot) ? 1 : 0);

	// Verify 3: GetProcAddress(hGot, "Direct3DCreate9") AND GetProcAddress(hNonSys, "Direct3DCreate9")
	// through this exe's IAT must both resolve inside ModernCore (hkDirect3DCreate9), not unhooked non-sys d3d9!
	uintptr_t mcStart = 0, mcEnd = 0;
	const bool gotRange = mc::GetModuleImageRange(hMc, mcStart, mcEnd);
	Check(gotRange, "E2E: GetModuleImageRange(hMc) failed");
	FARPROC pFromSys = hGot ? GetProcAddress(hGot, "Direct3DCreate9") : nullptr;
	FARPROC pFromNon = GetProcAddress(hNonSys, "Direct3DCreate9");
	const auto aSys = reinterpret_cast<uintptr_t>(pFromSys);
	const auto aNon = reinterpret_cast<uintptr_t>(pFromNon);
	Check(gotRange && aSys >= mcStart && aSys < mcEnd,
	      "E2E(%s): GetProcAddress(sysD3d9, Direct3DCreate9)=0x%08X not routed to ModernCore [0x%08X..0x%08X)",
	      loadNonSysAfterMc ? "late" : "early",
	      static_cast<unsigned>(aSys), static_cast<unsigned>(mcStart), static_cast<unsigned>(mcEnd));
	Check(gotRange && aNon >= mcStart && aNon < mcEnd,
	      "E2E(%s): GetProcAddress(nonSysD3d9, Direct3DCreate9)=0x%08X not routed to ModernCore [0x%08X..0x%08X)",
	      loadNonSysAfterMc ? "late" : "early",
	      static_cast<unsigned>(aNon), static_cast<unsigned>(mcStart), static_cast<unsigned>(mcEnd));

	// Verify 4: ModernCore.log confirms active bridge (not L1 Safe-Mode).
	const std::string logTxt = ReadWholeFile(logPath.c_str());
	Check(logTxt.find("Level=L1") == std::string::npos,
	      "E2E(%s): ModernCore.log entered L1 Safe-Mode!\n%s",
	      loadNonSysAfterMc ? "late" : "early", logTxt.c_str());
	Check(logTxt.find("D3D9Bridge armed") != std::string::npos,
	      "E2E(%s): ModernCore.log missing 'D3D9Bridge armed'!\n%s",
	      loadNonSysAfterMc ? "late" : "early", logTxt.c_str());

	// Keep hMc loaded until process exit (matches real GTA:SA lifecycle; parent cleans temp dir).
	return (g_fails == 0) ? 0 : 1;
}

void RunE2eSubprocess(const char *flag, const char *tag, const char *asiPath)
{
	const std::string dir = MakeTempDir(tag);
	char selfExe[MAX_PATH]{};
	GetModuleFileNameA(nullptr, selfExe, MAX_PATH);
	char cmd[MAX_PATH * 3 + 64]{};
	_snprintf_s(cmd, sizeof(cmd), _TRUNCATE, "\"%s\" %s \"%s\" \"%s\"", selfExe, flag, asiPath, dir.c_str());

	STARTUPINFOA si{};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi{};
	const BOOL ok = CreateProcessA(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
	Check(ok != FALSE, "Test4(%s): CreateProcessA for E2E child failed", flag);
	if (ok) {
		const DWORD wr = WaitForSingleObject(pi.hProcess, 15000);
		DWORD ec = 1;
		if (wr == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &ec);
		else TerminateProcess(pi.hProcess, 1);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		Check(wr == WAIT_OBJECT_0 && ec == 0u, "Test4(%s): E2E child failed (wait=%lu exit=%lu)",
		      flag, static_cast<unsigned long>(wr), static_cast<unsigned long>(ec));
	}
	DeleteFileA((dir + "\\ModernCore.log").c_str());
	DeleteFileA((dir + "\\ModernCore_prev.log").c_str());
	DeleteFileA((dir + "\\ModernCore.ini").c_str());
	DeleteFileA((dir + "\\CustomInjectedMC.dll").c_str());
	DeleteFileA((dir + "\\ModernCore(tg @softik_inquisitor).dll").c_str());
	DeleteFileA((dir + "\\d3d9.dll").c_str());
	RemoveDirectoryA(dir.c_str());
}

void TestSupersededPluginNames()
{
	char logged[128]{};
	const auto skipped = [&](const wchar_t *path) {
		return mc::IsSupersededPluginFilename(path, logged, sizeof(logged));
	};
	Check(skipped(L"C:\\Games\\ModernFPSBoost.ASI") && strcmp(logged, "ModernFPSBoost.ASI") == 0,
	      "#13: standalone booster or original log spelling lost");
	Check(skipped(L"scripts/ModernTickBySoftikInquisitor.dll") && skipped(L"ModernTick") &&
	      skipped(L"00_ModernDisplay.asi") && skipped(L"!ModernFPSBoost (1).asi"),
	      "#13: a known standalone plugin is no longer recognized");
	Check(!skipped(L"ModernTicket.asi") && !skipped(L"MyModernTick.asi"),
	      "#13: unrelated ASI skipped because of a partial name");
	Check(!skipped(L"ModernDisplayHelper.dll") && !skipped(L"ModernFpsBoost_Config.asi"),
	      "#13: a companion module was treated as a standalone plugin");
	Check(!skipped(L"x/ModernTick.asi/other.dll") && !skipped(L"ModernDisplay.asi.bak"),
	      "#13: guard matched a directory or a different extension");
	const std::wstring longName = L"ModernTick" + std::wstring(128, L'0') + L".other";
	Check(!skipped(longName.c_str()), "#13: truncated filename matched a plugin");
}

void Test4_LiveModernCoreEndToEnd()
{
	const char *asiPath = "build\\ModernCore.asi";
	if (GetFileAttributesA(asiPath) == INVALID_FILE_ATTRIBUTES) {
		Check(false, "Test4 E2E: %s not found (build ModernCore.asi before running boot_inject_regression)", asiPath);
		return;
	}
	RunE2eSubprocess("--e2e-early", "e2e_early", asiPath);
	RunE2eSubprocess("--e2e-late", "e2e_late", asiPath);
	RunE2eSubprocess("--e2e-disabled", "e2e_disabled", asiPath);
}

void TestUnicodePathConfigRoundTrip()
{
	wchar_t tmpRoot[MAX_PATH]{};
	if (!GetTempPathW(MAX_PATH, tmpRoot)) {
		Check(false, "TestUnicode: GetTempPathW failed");
		return;
	}
	wchar_t dir[MAX_PATH]{};
	_snwprintf_s(dir, _countof(dir), _TRUNCATE, L"%smc_unicode_\u0442\u0435\u0441\u0442_%lu_%lu",
	             tmpRoot, static_cast<unsigned long>(GetCurrentProcessId()),
	             static_cast<unsigned long>(GetTickCount()));
	if (!CreateDirectoryW(dir, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
		Check(false, "TestUnicode: CreateDirectoryW failed (err=%lu)", static_cast<unsigned long>(GetLastError()));
		return;
	}
	wchar_t sysDir[MAX_PATH]{};
	wchar_t srcDll[MAX_PATH]{};
	wchar_t dstDll[MAX_PATH]{};
	GetSystemDirectoryW(sysDir, MAX_PATH);
	_snwprintf_s(srcDll, _countof(srcDll), _TRUNCATE, L"%s\\version.dll", sysDir);
	_snwprintf_s(dstDll, _countof(dstDll), _TRUNCATE, L"%s\\ModernCore_unicode.dll", dir);
	if (!CopyFileW(srcDll, dstDll, FALSE)) {
		Check(false, "TestUnicode: CopyFileW failed");
		RemoveDirectoryW(dir);
		return;
	}
	HMODULE hm = LoadLibraryW(dstDll);
	Check(hm != nullptr, "TestUnicode: LoadLibraryW failed (err=%lu)", static_cast<unsigned long>(GetLastError()));
	if (hm) {
		mc::InitPaths(hm);
		mc::g_cfg = mc::Config{};
		mc::SetMaxFps(187u, false);
		mc::g_cfg.simHz = 144u;
		mc::SaveConfig();
		Check(GetFileAttributesW(mc::IniPathW()) != INVALID_FILE_ATTRIBUTES,
		      "TestUnicode: SaveConfig did not create ModernCore.ini in Cyrillic directory");
		mc::SetMaxFps(0u, false);
		mc::g_cfg.simHz = 100u;
		mc::LoadConfig();
		Check(mc::GetMaxFps() == 187u && mc::g_cfg.simHz == 144u,
		      "TestUnicode: LoadConfig failed to read MaxFPS=187/SimHz=144 from Cyrillic path (got %u/%u)",
		      static_cast<unsigned>(mc::GetMaxFps()), static_cast<unsigned>(mc::g_cfg.simHz));
		DeleteFileW(mc::IniPathW());
		FreeLibrary(hm);
	}
	DeleteFileW(dstDll);
	RemoveDirectoryW(dir);
}

void TestVaTelemetryPreservesTrim()
{
	g_testFreeVaMB = 300u;
	g_testTickMs = 1000u;
	uint32_t freeVaMB = 0u;
	Check(mc::SentinelQueryFreeVaMB() == 300u, "VA telemetry reports the actual sample");
	Check(mc::SentinelTakeVaTrimRequest(freeVaMB) && freeVaMB == 300u, "VA telemetry must leave the trim available to Present");
	Check(!mc::SentinelTakeVaTrimRequest(freeVaMB), "Present still rate-limits repeated trims");
	g_testTickMs += 14999u;
	Check(mc::SentinelQueryFreeVaMB() == 300u && !mc::SentinelTakeVaTrimRequest(freeVaMB),
	      "soft-pressure trim cooldown is preserved");
	++g_testTickMs;
	Check(mc::SentinelQueryFreeVaMB() == 300u && mc::SentinelTakeVaTrimRequest(freeVaMB),
	      "VA telemetry cannot steal the next eligible trim");
	g_testFreeVaMB = 250u;
	g_testTickMs += 5000u;
	Check(mc::SentinelQueryFreeVaMB() == 250u && mc::SentinelTakeVaTrimRequest(freeVaMB),
	      "critical pressure still allows an earlier trim");
	g_testFreeVaMB = 0u;
	g_testTickMs = 0u;
}

} // namespace

int main(int argc, char **argv)
{
	if (argc >= 4 && strcmp(argv[1], "--e2e-disabled") == 0)
		return RunDisabledChild(argv[2], argv[3]);
	if (argc >= 4 && strcmp(argv[1], "--e2e-early") == 0)
		return RunE2eChild(argv[2], argv[3], false);
	if (argc >= 4 && strcmp(argv[1], "--e2e-late") == 0)
		return RunE2eChild(argv[2], argv[3], true);

	Test1_InitPathsDoesNotRenameModule();
	TestUnicodePathConfigRoundTrip();
	Test2_SentinelDoesNotDropToL1WithNonSystemD3D9();
	Test3_BootSentinelMultiLaunchRecovery();
	TestAmazingInterruptedBoot();
	TestStepDownReachesNextLaunch();
	TestSupersededPluginNames();
	Test4_LiveModernCoreEndToEnd();
	TestVaTelemetryPreservesTrim();

	if (g_fails == 0) {
		printf("[PASS] boot_inject_regression: all tests passed\n");
		return 0;
	}
	fprintf(stderr, "[FAIL] boot_inject_regression: %d failure(s)\n", g_fails);
	return 1;
}
