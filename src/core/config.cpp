// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "config.h"
#include "config_defaults.h"
#include "samp_detect.h"

#include <atomic>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

namespace mc {

Config g_cfg{};

namespace {

char g_dir[MAX_PATH]      = {};
char g_modPath[MAX_PATH]  = {};
char g_iniPath[MAX_PATH]     = {};
char g_logPath[MAX_PATH]     = {};
char g_prevLogPath[MAX_PATH] = {};
char g_statePath[MAX_PATH]   = {};
char g_crashPath[MAX_PATH]   = {};
char g_pendingPath[MAX_PATH] = {};
wchar_t g_dirW[MAX_PATH]       = {};
wchar_t g_modPathW[MAX_PATH]   = {};
wchar_t g_iniPathW[MAX_PATH]   = {};
wchar_t g_logPathW[MAX_PATH]   = {};
wchar_t g_prevLogPathW[MAX_PATH] = {};
std::atomic<uint32_t> g_maxFpsAtomic{ 0u };

// [SimThread] Settings switched by /mc ab. The INI keeps the value from before the comparison.
struct SessionSetting {
	bool Config::*field;
	bool saved, current;
};
SessionSetting g_sessionSettings[8]{};
uint32_t g_sessionSettingCount = 0;

Config PersistentConfig()
{
	Config cfg = g_cfg;
	for (uint32_t i = 0; i < g_sessionSettingCount;) {
		const SessionSetting s = g_sessionSettings[i];
		if (g_cfg.*s.field == s.current) {
			cfg.*s.field = s.saved;
			++i;
		} else {
			// The user has changed it from the menu or with another command since then.
			g_sessionSettings[i] = g_sessionSettings[--g_sessionSettingCount];
		}
	}
	return cfg;
}

uint32_t DetectDefaultSimHz()
{
	// Fixed 100 Hz simulation default (ideal GTA:SA physics & +C) paired with True-3D GPU Reprojection.
	return 100u;
}

void WriteIniUtf8(bool onlyIfMissing)
{
	wchar_t path[MAX_PATH]{};
	if (g_iniPathW[0] != L'\0')
		wcscpy_s(path, g_iniPathW);
	else if (g_iniPath[0] == '\0' || !MultiByteToWideChar(CP_ACP, 0, g_iniPath, -1, path, MAX_PATH))
		return;
	if (onlyIfMissing && GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
		return;

	char buf[8192]{};
	int n = 0;
	const Config ini = PersistentConfig();
	if (g_cfg.language != 0u) {
		n = _snprintf_s(
			buf, sizeof(buf), _TRUNCATE,
			"; ModernCore by Softik Inquisitor | tg: @softik_inquisitor (https://t.me/softik_inquisitor)\r\n"
			"; 1 = on, 0 = off. Most changes apply immediately; window/engine flags apply on restart.\r\n"
			"\r\n"
			"[ModernCore]\r\n"
			"; Master switch (0 = completely disable plugin, game runs on vanilla D3D9)\r\n"
			"Enabled=%u\r\n"
			"\r\n"
			"; Present without VSync (DXGI Tearing), removes monitor refresh rate cap\r\n"
			"AllowTearing=%u\r\n"
			"\r\n"
			"; Dedicated D3D11 RenderThread so the game simulation thread never waits for the GPU\r\n"
			"AsyncPresent=%u\r\n"
			"\r\n"
			"; GPU fence pacing: hold the RenderThread until the GPU has finished earlier frames\r\n"
			"; 0 = never wait (uncapped FPS, 1-2 frames more input latency; try it when FPS is lower than an older build)\r\n"
			"GpuPace=%u\r\n"
			"\r\n"
			"; Force borderless fullscreen window instead of exclusive fullscreen\r\n"
			"Borderless=%u\r\n"
			"\r\n"
			"; True Exclusive Fullscreen (DXGI SetFullscreenState(TRUE), bypasses DWM Present ceiling; /mc fse)\r\n"
			"ExclusiveFullscreen=%u\r\n"
			"\r\n"
			"; Persistent glyph atlas cache - eliminates FPS drops on crowded markets, chat and 3D labels\r\n"
			"FontAtlas=%u\r\n"
			"\r\n"
			"; GPU-accelerated D3DX texture copies (market signs / dynamic text) without CPU stalls\r\n"
			"D3dxGpuCopy=%u\r\n"
			"\r\n"
			"; GPU Retained Mega-Draw for buildings, map geometry and static props\r\n"
			"RetainedStatic=%u\r\n"
			"\r\n"
			"; GPU Retained rendering for vehicles, multithreaded skinned peds and accessories\r\n"
			"RetainedDynamic=%u\r\n"
			"\r\n"
			"; GPU Retained rendering for world-space Im3D (water, shadows, particles, effects)\r\n"
			"RetainedIm3D=%u\r\n"
			"\r\n"
			"; Hardware Hi-Z occlusion culling skips hidden geometry behind walls and buildings\r\n"
			"HiZCulling=%u\r\n"
			"\r\n"
			"; Native D3D11 HBAO+ Ambient Occlusion (0 = off [default], 1 = medium, 2 = high / NVIDIA Inspector look)\r\n"
			"AmbientOcclusion=%u\r\n"
			"\r\n"
			"; D3D9 fixed-function fog on custom SM2.0 shaders (1 = on [default], restores smooth fogdist on Amazing & mods)\r\n"
			"ShaderFog=%u\r\n"
			"\r\n"
			"; Decoupled Sim/Render loop: game physics stays locked at SimHz (100 Hz) while GPU renders real 3D frames uncapped\r\n"
			"DecoupledTick=%u\r\n"
			"\r\n"
			"; Passive RawInput mouse observer for 0ms camera rotation and zero-loss +C clicks\r\n"
			"RawInput1000Hz=%u\r\n"
			"\r\n"
			"; True-3D GPU Reprojection: 0.0ms RawInput camera + GPU Sub-Tick motion for vehicles/peds (1 = on [default], 0 = 1:1 SimHz; /mc cam)\r\n"
			"CameraInterp=%u\r\n"
			"\r\n"
			"; GPU-instanced SA-MP 3D text labels & nametags + parallel LOS checks (Level L5)\r\n"
			"WorldTextGpu=%u\r\n"
			"\r\n"
			"; [CPU] RefPoolFix (up to -30%% frame time in crowds): dynamically grows GTA:SA's 3000-slot CReferences\r\n"
			"; pool and prunes stale refs incrementally instead of scanning every ped/vehicle/object on overflow\r\n"
			"RefPoolFix=%u\r\n"
			"\r\n"
			"; [CPU] StaticShadowCache (up to -60%% in custom mapping / Mine / Central Market): caches empty\r\n"
			"; CShadows::StoreStaticShadow results so GTA does not re-cast lights/pickups over thousands of triangles\r\n"
			"StaticShadowCache=%u\r\n"
			"\r\n"
			"; [CPU] OcclusionOff (-5-19%% in dense city): disables 2004 PS2 CPU software occlusion (COcclusion),\r\n"
			"; ModernCore already uses hardware Z-buffer and GPU Hi-Z occlusion culling\r\n"
			"OcclusionOff=%u\r\n"
			"\r\n"
			"; [CPU] MathSse2 (-15-20%% SimThread CPU): SSE2-accelerated GTA:SA triangle/box collision,\r\n"
			"; CMatrix vector/matrix math, CQuaternion::Slerp and RpHAnimIDGetIndex cache\r\n"
			"MathSse2=%u\r\n"
			"\r\n"
			"; [CPU] ArizonaCpuOpt (Arizona RP ONLY, auto-skipped on SA-MP / Amazing): replaces MinGW SJLJ\r\n"
			"; winpthreads spinlocks with lock-free TEB TLS + caches per-frame GetModuleHandleA/GetFileAttributesA\r\n"
			"ArizonaCpuOpt=%u\r\n"
			"\r\n"
			"; TextureBackup: keep a copy of textures and static meshes in the page file (768 MB-2 GB by RAM, <=12 MB VA) so a driver reset does not turn them\r\n"
			"; black. 0 = after the first reset, on Intel with 128 MB from the start [default], 1 = always from the start\r\n"
			"TextureBackup=%u\r\n"
			"\r\n"
			"; Show built-in ModernCore telemetry HUD on startup (first option inside F12 menu, or /mc hud)\r\n"
			"HudEnabled=%u\r\n"
			"\r\n"
			"; Settings menu hotkey: F12 default (F1-F24, INSERT, HOME, END, DELETE, PAUSE, A-Z, 0-9, 0x7B, or NONE)\r\n"
			"HudToggleKey=%s\r\n"
			"\r\n"
			"; ModernCore chat command name without the leading slash\r\n"
			"ChatCommand=%s\r\n"
			"\r\n"
			"; Visual FPS cap (0 = unlimited, or 10-10000; changeable live via /mc fps or /fpslimit)\r\n"
			"MaxFps=%u\r\n"
			"\r\n"
			"; Simulation tick rate: 100 Hz default for ideal GTA physics (0 = 1:1 FPS, or 20-1000 Hz; SimHz > MaxFps enables Subtick)\r\n"
			"SimHz=%u\r\n"
			"\r\n"
			"; Local player physics tickrate (running, jumping, +C/shooting, driving): 100 default, 0 = off, or 20-1000 Hz (/mc pedtick 100)\r\n"
			"; Keeps your character & car responsive at PedTick Hz even when world SimHz is lower or CPU-bound\r\n"
			"PedTick=%u\r\n"
			"\r\n"
			"; FPS reported to SA-MP server via DrunkLevel (INI-only): 0 = SimHz (vanilla) [default], -1 = real RenderFPS (up to 250), 1-10000 = custom FPS\r\n"
			"ServerFps=%d\r\n"
			"\r\n"
			"; Write diagnostic log to ModernCore.log\r\n"
			"LogEnabled=%u\r\n"
			"StartupDiagnostics=%u\r\n"
			"; Append full tick/frame/resource trace to ModernCore.log, for bug reports only (/mc log): 0 = off [default], 1 = on\r\n"
			"FullLog=%u\r\n"
			"\r\n"
			"; Telemetry & auto-diagnostics (1 = on, 0 = off [default]; a manual /mc debug still sends a report)\r\n"
			"; Automatic reports send: performance metrics, FPS stats, crash logs, a hardware fingerprint, the game log,\r\n"
			"; ModernCore.ini and the list of loaded modules. A manual /mc debug report also includes your description.\r\n"
			"; Logs and descriptions can contain personal data (for example nicknames or server addresses). Review before sending.\r\n"
			"Telemetry=%u\r\n"
			"\r\n"
			"; Language: 0 = Russian (default), 1 = English, 2 = Chinese\r\n"
			"Language=%u\r\n"
			"ConfigVersion=22\r\n",
			g_cfg.enabled ? 1u : 0u,
			g_cfg.allowTearing ? 1u : 0u,
			g_cfg.asyncPresent ? 1u : 0u,
			g_cfg.gpuPace ? 1u : 0u,
			g_cfg.borderless ? 1u : 0u,
			g_cfg.exclusiveFullscreen ? 1u : 0u,
			ini.fontAtlas ? 1u : 0u,
			g_cfg.d3dxGpuCopy ? 1u : 0u,
			ini.retainedStatic ? 1u : 0u,
			ini.retainedDynamic ? 1u : 0u,
			ini.retainedIm3D ? 1u : 0u,
			ini.hiZCulling ? 1u : 0u,
			g_cfg.ambientOcclusion,
			g_cfg.shaderFog ? 1u : 0u,
			ini.decoupledTick ? 1u : 0u,
			g_cfg.rawInput1000Hz ? 1u : 0u,
			ini.cameraInterp ? 1u : 0u,
			ini.worldTextGpu ? 1u : 0u,
			g_cfg.refPoolFix ? 1u : 0u,
			g_cfg.staticShadowCache ? 1u : 0u,
			g_cfg.occlusionOff ? 1u : 0u,
			g_cfg.mathSse2 ? 1u : 0u,
			g_cfg.arizonaCpuOpt ? 1u : 0u,
			g_cfg.textureBackup ? 1u : 0u,
			g_cfg.hudEnabled ? 1u : 0u,
			g_cfg.hudToggleKeyName,
			g_cfg.chatCommandName,
			GetMaxFps(),
			g_cfg.simHz,
			g_cfg.pedTickHz,
			g_cfg.serverFps,
			g_cfg.logEnabled ? 1u : 0u,
			g_cfg.startupDiagnostics ? 1u : 0u,
			g_cfg.fullLog ? 1u : 0u,
			g_cfg.telemetry ? 1u : 0u,
			static_cast<unsigned>(g_cfg.language));
	} else {
		n = _snprintf_s(
			buf, sizeof(buf), _TRUNCATE,
			"; ModernCore by Softik Inquisitor | tg: @softik_inquisitor (https://t.me/softik_inquisitor)\r\n"
			"; 1 = вкл, 0 = выкл. Изменения применяются сразу либо после перезапуска игры.\r\n"
			"\r\n"
			"[ModernCore]\r\n"
			"; Главный рубильник плагина (0 = полностью отключить, игра пойдёт на обычном D3D9)\r\n"
			"Enabled=%u\r\n"
			"\r\n"
			"; Вывод без вертикальной синхронизации (DXGI Tearing), убирает лок FPS под герцовку монитора\r\n"
			"AllowTearing=%u\r\n"
			"\r\n"
			"; Отдельный поток рендера D3D11, чтобы главный поток игры не ждал видеокарту\r\n"
			"AsyncPresent=%u\r\n"
			"\r\n"
			"; Пейсинг по GPU-забору: RenderThread ждёт, пока GPU дорисует предыдущие кадры\r\n"
			"; 0 = не ждать вовсе (FPS без потолка, +1-2 кадра задержки ввода; попробуй, если FPS ниже, чем в старой сборке)\r\n"
			"GpuPace=%u\r\n"
			"; Принудительное окно без рамок вместо обычного полноэкранного режима\r\n"
			"Borderless=%u\r\n"
			"\r\n"
			"; Настоящий Exclusive Fullscreen (DXGI SetFullscreenState(TRUE), обходит потолок DWM Present; /mc fse)\r\n"
			"ExclusiveFullscreen=%u\r\n"
			"\r\n"
			"; Кеш шрифтов (атлас глифов) - убирает просадки FPS от кучи ников, чата и 3D текстов на ЦР\r\n"
			"FontAtlas=%u\r\n"
			"\r\n"
			"; Копирование текстур D3DX (текст на лавках и объектах) силами видеокарты без фризов\r\n"
			"D3dxGpuCopy=%u\r\n"
			"\r\n"
			"; GPU-рендер карты, зданий и статичных объектов (лавок ЦР, пропов) через единые буферы\r\n"
			"RetainedStatic=%u\r\n"
			"\r\n"
			"; GPU-рендер машин, скинов игроков (многопоточный скиннинг) и аксессуаров\r\n"
			"RetainedDynamic=%u\r\n"
			"\r\n"
			"; GPU-рендер воды, теней, частиц, неба и эффектов в мировых координатах\r\n"
			"RetainedIm3D=%u\r\n"
			"\r\n"
			"; Отсечение невидимых объектов за стенами и зданиями силами видеокарты (Hi-Z)\r\n"
			"HiZCulling=%u\r\n"
			"\r\n"
			"; Встроенный D3D11 HBAO+ Ambient Occlusion (0 = выкл [по умолчанию], 1 = средний, 2 = высокий как NVIDIA AO)\r\n"
			"AmbientOcclusion=%u\r\n"
			"\r\n"
			"; Мягкий D3D9-туман (fogdist) на кастомных SM2.0 шейдерах зданий/модов (1 = вкл [по умолчанию], 0 = выкл)\r\n"
			"ShaderFog=%u\r\n"
			"\r\n"
			"; Разделение физики и рендера: физика игры идёт ровно на 100 Гц, а GPU честно рисует 3D-кадры без потолка\r\n"
			"DecoupledTick=%u\r\n"
			"\r\n"
			"; Пассивный RawInput (1000-8000 Гц): мгновенный отклик камеры и защита коротких кликов для +C\r\n"
			"RawInput1000Hz=%u\r\n"
			"\r\n"
			"; Честная GPU-перерисовка 3D: 0.0ms RawInput камера + плавное движение машин и педов (1 = вкл [по умолчанию], 0 = 1:1 SimHz; /mc cam)\r\n"
			"CameraInterp=%u\r\n"
			"\r\n"
			"; GPU-репроекция 3D-текстов и ников SA-MP на 1000+ Гц + многопоточный LOS (уровень L5)\r\n"
			"WorldTextGpu=%u\r\n"
			"\r\n"
			"; [CPU] RefPoolFix (до -30%% времени кадра в толпе): расширяет пул ссылок GTA:SA (3000 мест) и чистит\r\n"
			"; устаревшие ссылки плавно по кадрам вместо полного перебора всех педов, машин и объектов при переполнении\r\n"
			"RefPoolFix=%u\r\n"
			"\r\n"
			"; [CPU] StaticShadowCache (до -60%% в маппинге / на Шахте / ЦР): кеширует пустые проекции статических\r\n"
			"; теней (CShadows::StoreStaticShadow), чтобы игра не гоняла лампы и пикапы по коллизии каждый кадр\r\n"
			"StaticShadowCache=%u\r\n"
			"\r\n"
			"; [CPU] OcclusionOff (-5-19%% кадра в городе): отключает старую PS2 софт-окклюзию 2004 года на CPU\r\n"
			"; (COcclusion), т.к. ModernCore использует аппаратный Z-буфер и GPU Hi-Z отсечение\r\n"
			"OcclusionOff=%u\r\n"
			"\r\n"
			"; [CPU] MathSse2 (-15-20%% нагрузки CPU в симуляции): переносит коллизии треугольников/боксов,\r\n"
			"; математику CMatrix, CQuaternion::Slerp и кеш RpHAnimIDGetIndex с x87 на SSE2\r\n"
			"MathSse2=%u\r\n"
			"\r\n"
			"; [CPU] ArizonaCpuOpt (ТОЛЬКО для Arizona RP, на SA-MP / Amazing не включается): убирает спинлоки\r\n"
			"; MinGW SJLJ (vorbisFile/crashlog/AZVoice) + кеширует ежекадровые GetModuleHandleA и GetFileAttributesA\r\n"
			"ArizonaCpuOpt=%u\r\n"
			"\r\n"
			"; TextureBackup: хранит копию текстур и мешей в файле подкачки (768 МБ-2 ГБ по ОЗУ, <=12 МБ VA), чтобы после сброса драйвера они не стали\r\n"
			"; чёрными. 0 = после первого сброса, на Intel со 128 МБ сразу [по умолчанию], 1 = всегда с самого запуска\r\n"
			"TextureBackup=%u\r\n"
			"\r\n"
			"; Встроенный HUD телеметрии ModernCore при запуске (первая настройка в меню F12 или /mc hud)\r\n"
			"HudEnabled=%u\r\n"
			"\r\n"
			"; Клавиша меню настроек: по умолчанию F12 (F1-F24, INSERT, HOME, END, DELETE, PAUSE, A-Z, 0-9, 0x7B, либо NONE)\r\n"
			"HudToggleKey=%s\r\n"
			"\r\n"
			"; Имя чат-команды ModernCore без начальной косой черты\r\n"
			"ChatCommand=%s\r\n"
			"\r\n"
			"; Лимит FPS на рендер (0 = без лимита, либо любое число 10-10000; меняется прямо в игре через /mc fps)\r\n"
			"MaxFps=%u\r\n"
			"\r\n"
			"; Частота логики и физики игры: по умолчанию 100 Гц (0 = 1:1 FPS, либо 20-1000 Гц; при SimHz > MaxFps работает сабтик)\r\n"
			"SimHz=%u\r\n"
			"\r\n"
			"; Частота физики твоего персонажа и машины (бег, прыжки, +C/стрельба, езда): 100 по умолчанию, 0 = выкл, либо 20-1000 Гц (/mc pedtick 100)\r\n"
			"; Держит твоего персонажа и авто на PedTick Гц даже если мир просел или стоит низкий SimHz\r\n"
			"PedTick=%u\r\n"
			"\r\n"
			"; FPS, отправляемый на сервер SA-MP через DrunkLevel (только в INI): 0 = по тику SimHz [по умолчанию], -1 = реальный RenderFPS (до 250), 1-10000 = свой FPS\r\n"
			"ServerFps=%d\r\n"
			"\r\n"
			"; Писать подробный лог работы в ModernCore.log\r\n"
			"LogEnabled=%u\r\n"
			"StartupDiagnostics=%u\r\n"
			"; Писать подробный лог тиков/кадров/ресурсов в ModernCore.log, только для поиска бага (/mc log): 0 = выкл [по умолчанию], 1 = вкл\r\n"
			"FullLog=%u\r\n"
			"\r\n"
			"; Телеметрия и авто-диагностика (1 = вкл, 0 = выкл [по умолчанию]; ручной /mc debug всё равно отправляет отчёт)\r\n"
			"; Автоматические отчёты содержат: метрики производительности, FPS, логи крашей, отпечаток оборудования, лог игры,\r\n"
			"; ModernCore.ini и список загруженных модулей. Ручной отчёт /mc debug дополнительно включает ваше описание.\r\n"
			"; Логи и описания могут содержать личные данные (например, ники или адреса серверов). Проверяйте перед отправкой.\r\n"
			"Telemetry=%u\r\n"
			"\r\n"
			"; Язык интерфейса: 0 = Русский (по умолчанию), 1 = English, 2 = 中文\r\n"
			"Language=%u\r\n"
			"ConfigVersion=22\r\n",
			g_cfg.enabled ? 1u : 0u,
			g_cfg.allowTearing ? 1u : 0u,
			g_cfg.asyncPresent ? 1u : 0u,
			g_cfg.gpuPace ? 1u : 0u,
			g_cfg.borderless ? 1u : 0u,
			g_cfg.exclusiveFullscreen ? 1u : 0u,
			ini.fontAtlas ? 1u : 0u,
			g_cfg.d3dxGpuCopy ? 1u : 0u,
			ini.retainedStatic ? 1u : 0u,
			ini.retainedDynamic ? 1u : 0u,
			ini.retainedIm3D ? 1u : 0u,
			ini.hiZCulling ? 1u : 0u,
			g_cfg.ambientOcclusion,
			g_cfg.shaderFog ? 1u : 0u,
			ini.decoupledTick ? 1u : 0u,
			g_cfg.rawInput1000Hz ? 1u : 0u,
			ini.cameraInterp ? 1u : 0u,
			ini.worldTextGpu ? 1u : 0u,
			g_cfg.refPoolFix ? 1u : 0u,
			g_cfg.staticShadowCache ? 1u : 0u,
			g_cfg.occlusionOff ? 1u : 0u,
			g_cfg.mathSse2 ? 1u : 0u,
			g_cfg.arizonaCpuOpt ? 1u : 0u,
			g_cfg.textureBackup ? 1u : 0u,
			g_cfg.hudEnabled ? 1u : 0u,
			g_cfg.hudToggleKeyName,
			g_cfg.chatCommandName,
			GetMaxFps(),
			g_cfg.simHz,
			g_cfg.pedTickHz,
			g_cfg.serverFps,
			g_cfg.logEnabled ? 1u : 0u,
			g_cfg.startupDiagnostics ? 1u : 0u,
			g_cfg.fullLog ? 1u : 0u,
			g_cfg.telemetry ? 1u : 0u,
			static_cast<unsigned>(g_cfg.language));
	}
	if (n > 0 && g_cfg.autoDumpFrame > 0u && static_cast<size_t>(n) + 32u < sizeof(buf)) {
		const int extra = _snprintf_s(buf + n, sizeof(buf) - static_cast<size_t>(n), _TRUNCATE,
		                              "\r\nAutoDumpFrame=%u\r\n", g_cfg.autoDumpFrame);
		if (extra > 0) n += extra;
	}

	if (n <= 0)
		return;

	// Each writer owns its staging file so a failed replacement cannot touch the previous settings.
	static std::atomic<uint32_t> s_saveId{0};
	wchar_t tmp[MAX_PATH + 32]{};
	_snwprintf_s(tmp, _countof(tmp), _TRUNCATE, L"%s.%08lX.%08X.tmp",
	             path, GetCurrentProcessId(), s_saveId.fetch_add(1, std::memory_order_relaxed));
	HANDLE hf = CreateFileW(tmp, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hf == INVALID_HANDLE_VALUE)
		return;
	static const uint8_t kUtf8Bom[3] = { 0xEF, 0xBB, 0xBF };
	const DWORD size = static_cast<DWORD>(n);
	DWORD bom = 0, body = 0;
	const bool written = WriteFile(hf, kUtf8Bom, sizeof(kUtf8Bom), &bom, nullptr) && bom == sizeof(kUtf8Bom) &&
	                     WriteFile(hf, buf, size, &body, nullptr) && body == size;
	CloseHandle(hf);
	if (!written || !MoveFileExW(tmp, path, onlyIfMissing ? 0u : MOVEFILE_REPLACE_EXISTING))
		DeleteFileW(tmp);
}

bool IniNeedsRewrite(bool wantEnglish)
{
	HANDLE hf = (g_iniPathW[0] != L'\0')
		? CreateFileW(g_iniPathW, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
		              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)
		: CreateFileA(g_iniPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
		              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (hf == INVALID_HANDLE_VALUE)
		return false;
	char head[640]{};
	DWORD rd = 0;
	const BOOL ok = ReadFile(hf, head, sizeof(head) - 1u, &rd, nullptr);
	CloseHandle(hf);
	if (!ok || rd == 0) return false;
	if (strstr(head, "???") != nullptr) return true;
	const bool hasEnMarker = (strstr(head, "Master switch") != nullptr);
	const bool hasRuMarker = (strstr(head, "рубильник") != nullptr);
	if (wantEnglish && !hasEnMarker) return true;
	if (!wantEnglish && !hasRuMarker) return true;
	return false;
}

} // namespace

void InitPaths(void *hModule)
{
	// Resolve via UTF-16 W-API first so Cyrillic/Unicode game folders work on any Windows locale (#20).
	g_modPathW[0] = L'\0';
	g_dirW[0]     = L'\0';
	if (GetModuleFileNameW(static_cast<HMODULE>(hModule), g_modPathW, MAX_PATH) > 0u) {
		wcscpy_s(g_dirW, MAX_PATH, g_modPathW);
		if (wchar_t *wslash = wcsrchr(g_dirW, L'\\'))
			*wslash = L'\0';
		_snwprintf_s(g_iniPathW, _countof(g_iniPathW), _TRUNCATE, L"%s\\ModernCore.ini", g_dirW);
		_snwprintf_s(g_logPathW, _countof(g_logPathW), _TRUNCATE, L"%s\\ModernCore.log", g_dirW);
	}
	GetModuleFileNameA(static_cast<HMODULE>(hModule), g_modPath, MAX_PATH);
	strcpy_s(g_dir, sizeof(g_dir), g_modPath);
	if (char *slash = strrchr(g_dir, '\\'))
		*slash = '\0';

	_snprintf_s(g_iniPath,   sizeof(g_iniPath),   _TRUNCATE, "%s\\ModernCore.ini", g_dir);
	_snprintf_s(g_logPath,   sizeof(g_logPath),   _TRUNCATE, "%s\\ModernCore.log", g_dir);
	_snprintf_s(g_crashPath, sizeof(g_crashPath), _TRUNCATE, "%s\\ModernCore.log", g_dir);

	// Keep transient state, previous-session log snapshot, and crash marker strictly in %TEMP%
	// (keyed by game folder hash so multiple GTA installs never collide, and game folder stays clean).
	uint32_t dirHash = 2166136261u;
	if (g_dirW[0] != L'\0') {
		for (const wchar_t *p = g_dirW; *p; ++p) {
			const wchar_t ch = (*p >= L'A' && *p <= L'Z') ? static_cast<wchar_t>(*p + 32) : *p;
			dirHash ^= static_cast<uint32_t>(ch);
			dirHash *= 16777619u;
		}
	} else {
		for (const char *p = g_dir; *p; ++p) {
			dirHash ^= static_cast<uint8_t>(tolower(static_cast<unsigned char>(*p)));
			dirHash *= 16777619u;
		}
	}
	wchar_t tmpDirW[MAX_PATH] = {};
	if (GetTempPathW(MAX_PATH, tmpDirW) > 0u) {
		_snwprintf_s(g_prevLogPathW, _countof(g_prevLogPathW), _TRUNCATE, L"%sModernCore_%08X_prev.log", tmpDirW, dirHash);
	} else if (g_dirW[0] != L'\0') {
		_snwprintf_s(g_prevLogPathW, _countof(g_prevLogPathW), _TRUNCATE, L"%s\\ModernCore_prev.log", g_dirW);
	}
	char tmpDir[MAX_PATH] = {};
	if (GetTempPathA(sizeof(tmpDir), tmpDir) > 0) {
		_snprintf_s(g_statePath,   sizeof(g_statePath),   _TRUNCATE, "%sModernCore_%08X.state",         tmpDir, dirHash);
		_snprintf_s(g_prevLogPath, sizeof(g_prevLogPath), _TRUNCATE, "%sModernCore_%08X_prev.log",      tmpDir, dirHash);
		_snprintf_s(g_pendingPath, sizeof(g_pendingPath), _TRUNCATE, "%sModernCore_%08X_crash.pending", tmpDir, dirHash);
	} else {
		_snprintf_s(g_statePath,   sizeof(g_statePath),   _TRUNCATE, "%s\\ModernCore.state",         g_dir);
		_snprintf_s(g_prevLogPath, sizeof(g_prevLogPath), _TRUNCATE, "%s\\ModernCore_prev.log",      g_dir);
		_snprintf_s(g_pendingPath, sizeof(g_pendingPath), _TRUNCATE, "%s\\ModernCore_crash.pending", g_dir);
	}
}

static void CleanLegacyDiagnostics()
{
	if (g_dirW[0] != L'\0') {
		wchar_t oldFileW[MAX_PATH] = {};
		_snwprintf_s(oldFileW, _countof(oldFileW), _TRUNCATE, L"%s\\ModernCore.state", g_dirW);
		DeleteFileW(oldFileW);
		_snwprintf_s(oldFileW, _countof(oldFileW), _TRUNCATE, L"%s\\ModernCore_prev.log", g_dirW);
		if (_wcsicmp(oldFileW, g_prevLogPathW) != 0) DeleteFileW(oldFileW);
	} else if (g_dir[0] != '\0') {
		char oldFile[MAX_PATH] = {};
		_snprintf_s(oldFile, sizeof(oldFile), _TRUNCATE, "%s\\ModernCore.state", g_dir);
		if (_stricmp(oldFile, g_statePath) != 0) DeleteFileA(oldFile);
		_snprintf_s(oldFile, sizeof(oldFile), _TRUNCATE, "%s\\ModernCore_prev.log", g_dir);
		if (_stricmp(oldFile, g_prevLogPath) != 0) DeleteFileA(oldFile);
	}
}

const char *PluginDir()        { return g_dir; }
const char *PluginModulePath() { return g_modPath; }
const char *IniPath()          { return g_iniPath; }
const char *LogPath()          { return g_logPath; }
const char *PrevLogPath()      { return g_prevLogPath; }
const char *StatePath()        { return g_statePath; }
const char *CrashLogPath()     { return g_crashPath; }
const char *PendingCrashPath() { return g_pendingPath; }
const wchar_t *PluginDirW()    { return g_dirW; }
const wchar_t *IniPathW()      { return g_iniPathW; }
const wchar_t *LogPathW()      { return g_logPathW; }
const wchar_t *PrevLogPathW()  { return g_prevLogPathW; }

bool ParseRate(const char *text, unsigned long minimum, unsigned long maximum, unsigned long &out)
{
	if (!text) return false;
	while (*text == ' ' || *text == '\t') ++text;
	if (*text < '0' || *text > '9') return false;
	char *end = nullptr;
	const unsigned long value = strtoul(text, &end, 10);
	while (*end == ' ' || *end == '\t') ++end;
	if (*end || (value && (value < minimum || value > maximum))) return false;
	out = value;
	return true;
}

void SetForSession(bool Config::*field, bool value)
{
	uint32_t i = 0;
	while (i < g_sessionSettingCount && g_sessionSettings[i].field != field) ++i;
	if (i == _countof(g_sessionSettings)) return;
	if (i == g_sessionSettingCount) {
		g_sessionSettings[i] = { field, g_cfg.*field, value };
		++g_sessionSettingCount;
	} else if (g_cfg.*field != g_sessionSettings[i].current) {
		g_sessionSettings[i].saved = g_cfg.*field;
	}
	g_sessionSettings[i].current = value;
	g_cfg.*field = value;
}

void KeepSessionSetting(bool Config::*field)
{
	for (uint32_t i = 0; i < g_sessionSettingCount; ++i)
		if (g_sessionSettings[i].field == field) {
			g_sessionSettings[i] = g_sessionSettings[--g_sessionSettingCount];
			return;
		}
}

void LoadConfig()
{
	g_sessionSettingCount = 0;
	g_cfg.cameraPoseDelay = Config{}.cameraPoseDelay;
	g_cfg.worldMips = Config{}.worldMips;
	const bool useW = (g_iniPathW[0] != L'\0');
	auto readIniInt = [&](const wchar_t *kW, const char *kA, int def) -> int {
		return useW
			? static_cast<int>(GetPrivateProfileIntW(L"ModernCore", kW, def, g_iniPathW))
			: static_cast<int>(GetPrivateProfileIntA("ModernCore", kA, def, g_iniPath));
	};
	auto readIniStr = [&](const wchar_t *kW, const char *kA, const wchar_t *defW, const char *defA,
	                      char *out, size_t outCap) -> DWORD {
		if (!out || outCap == 0u) return 0u;
		out[0] = '\0';
		if (useW) {
			wchar_t wbuf[64]{};
			const DWORD n = GetPrivateProfileStringW(L"ModernCore", kW, defW, wbuf, static_cast<DWORD>(_countof(wbuf)), g_iniPathW);
			size_t j = 0u;
			for (DWORD i = 0u; i < n && j + 1u < outCap; ++i)
				out[j++] = (wbuf[i] < 0x80u) ? static_cast<char>(wbuf[i]) : '?';
			out[j] = '\0';
			return static_cast<DWORD>(j);
		}
		return GetPrivateProfileStringA("ModernCore", kA, defA, out, static_cast<DWORD>(outCap), g_iniPath);
	};
	auto getBool = [&](const wchar_t *kW, const char *kA, int def) {
		return readIniInt(kW, kA, def) != 0;
	};
	g_cfg.enabled = getBool(L"Enabled", "Enabled", 1);
	if (!g_cfg.enabled) return;

	CleanLegacyDiagnostics();
	const uint32_t defaultSimHz = DetectDefaultSimHz();
	g_cfg.simHz = defaultSimHz;
	WriteIniUtf8(true);
	g_cfg.allowTearing      = getBool(L"AllowTearing", "AllowTearing", 1);
	g_cfg.asyncPresent      = getBool(L"AsyncPresent", "AsyncPresent", 1);
	g_cfg.gpuPace           = getBool(L"GpuPace", "GpuPace", 1);
	g_cfg.borderless        = getBool(L"Borderless", "Borderless", 0);
	g_cfg.exclusiveFullscreen = getBool(L"ExclusiveFullscreen", "ExclusiveFullscreen", 0);
	g_cfg.fontAtlas         = getBool(L"FontAtlas", "FontAtlas", 1);
	g_cfg.d3dxGpuCopy       = getBool(L"D3dxGpuCopy", "D3dxGpuCopy", 1);
	g_cfg.retainedStatic    = getBool(L"RetainedStatic", "RetainedStatic", 1);
	g_cfg.retainedDynamic   = getBool(L"RetainedDynamic", "RetainedDynamic", 1);
	g_cfg.retainedIm3D      = getBool(L"RetainedIm3D", "RetainedIm3D", 1);
	g_cfg.hiZCulling        = getBool(L"HiZCulling", "HiZCulling", 1);
	g_cfg.ambientOcclusion  = static_cast<uint32_t>(readIniInt(L"AmbientOcclusion", "AmbientOcclusion", 0));
	if (g_cfg.ambientOcclusion > 2u) g_cfg.ambientOcclusion = 2u;
	g_cfg.shaderFog         = getBool(L"ShaderFog", "ShaderFog", 1);
	g_cfg.decoupledTick     = getBool(L"DecoupledTick", "DecoupledTick", 1);
	g_cfg.rawInput1000Hz    = getBool(L"RawInput1000Hz", "RawInput1000Hz", 1);
	g_cfg.cameraInterp      = getBool(L"CameraInterp", "CameraInterp", 1);
	g_cfg.worldTextGpu      = getBool(L"WorldTextGpu", "WorldTextGpu", 1);
	g_cfg.refPoolFix        = getBool(L"RefPoolFix", "RefPoolFix", 1);
	g_cfg.staticShadowCache = getBool(L"StaticShadowCache", "StaticShadowCache", 1);
	g_cfg.occlusionOff      = getBool(L"OcclusionOff", "OcclusionOff", 1);
	g_cfg.mathSse2          = getBool(L"MathSse2", "MathSse2", 1);
	g_cfg.arizonaCpuOpt     = getBool(L"ArizonaCpuOpt", "ArizonaCpuOpt", 1);
	g_cfg.textureBackup     = getBool(L"TextureBackup", "TextureBackup", 0);
	g_cfg.hudEnabled        = getBool(L"HudEnabled", "HudEnabled", 1);
	{
		char keyBuf[64]{};
		readIniStr(L"HudToggleKey", "HudToggleKey", L"F12", "F12", keyBuf, sizeof(keyBuf));
		uint32_t vks[Config::kMaxHudToggleKeys]{};
		const uint8_t count = ParseKeyComboToVks(keyBuf, vks);
		SetHudToggleCombo(vks, count);
	}
	char chatCommand[sizeof(g_cfg.chatCommandName) + 1u]{};
	readIniStr(L"ChatCommand", "ChatCommand", L"mc", "mc", chatCommand, sizeof(chatCommand));
	strcpy_s(g_cfg.chatCommandName, IsValidSampCommandName(chatCommand) ? chatCommand : "mc");
	auto readRate = [&](const wchar_t *nameW, const char *nameA, uint32_t minimum, uint32_t maximum, uint32_t fallback,
	                    uint32_t missing = UINT32_MAX) -> uint32_t {
		char text[32]{};
		unsigned long value = 0;
		const DWORD n = readIniStr(nameW, nameA, L"", "", text, sizeof(text));
		if (!n && missing != UINT32_MAX) return missing;
		return n < sizeof(text) - 1 && ParseRate(text, minimum, maximum, value) ? value : fallback;
	};
	g_cfg.maxFps = readRate(L"MaxFps", "MaxFps", 10, 10000, 0);
	g_cfg.simHz = readRate(L"SimHz", "SimHz", 20, 1000, defaultSimHz);
	const uint32_t legacyTick = readRate(L"CbugTicks", "CbugTicks", 20, 1000, 100);
	g_cfg.pedTickHz = readRate(L"PedTick", "PedTick", 20, 1000, 100, legacyTick ? legacyTick : 100u);
	{
		char sfBuf[32]{};
		readIniStr(L"ServerFps", "ServerFps", L"0", "0", sfBuf, sizeof(sfBuf));
		long sfVal = strtol(sfBuf, nullptr, 10);
		if (sfVal < -1L) sfVal = -1L;
		if (sfVal > 10000L) sfVal = 10000L;
		g_cfg.serverFps = static_cast<int32_t>(sfVal);
	}
	g_cfg.autoDumpFrame     = static_cast<uint32_t>(readIniInt(L"AutoDumpFrame", "AutoDumpFrame", 0));
	g_cfg.logEnabled        = getBool(L"LogEnabled", "LogEnabled", 1);
	// GetPrivateProfileInt accepts numeric prefixes such as "1oops" as enabled.
	char startup[16]{}, legacy[16]{}, reporting[16]{};
	readIniStr(L"StartupDiagnostics", "StartupDiagnostics", L"0", "0", startup, sizeof(startup));
	g_cfg.startupDiagnostics = strcmp(startup, "1") == 0;
	g_cfg.fullLog           = getBool(L"FullLog", "FullLog", 0);
	// Legacy key: an explicit AutoHitchReport=1 still opts in. Without any key, reporting is off.
	readIniStr(L"AutoHitchReport", "AutoHitchReport", L"0", "0", legacy, sizeof(legacy));
	wchar_t legacyW[16]{};
	for (size_t i = 0u; i < sizeof(legacy) && legacy[i]; ++i) legacyW[i] = static_cast<wchar_t>(legacy[i]);
	readIniStr(L"Telemetry", "Telemetry", legacyW, legacy, reporting, sizeof(reporting));
	g_cfg.telemetry = strcmp(reporting, "1") == 0;
	{
		const int langVal = readIniInt(L"Language", "Language", -1);
		if (langVal >= 0 && langVal <= 2) {
			g_cfg.language = static_cast<uint8_t>(langVal);
		} else {
			g_cfg.language = getBool(L"English", "English", 0) ? 1u : 0u;
		}
	}

	const uint32_t cfgVer   = static_cast<uint32_t>(readIniInt(L"ConfigVersion", "ConfigVersion", 1));
	bool migrated = false;
	if (cfgVer < 3u) {
		if (g_cfg.simHz == 0u)
			g_cfg.simHz = defaultSimHz;
		migrated = true;
	}
	if (cfgVer < 7u) {
		// Restore core engine killer features in case a user accidentally toggled them off in older F11 menus.
		g_cfg.allowTearing    = true;
		g_cfg.hiZCulling      = true;
		g_cfg.decoupledTick   = true;
		g_cfg.worldTextGpu    = true;
		g_cfg.retainedStatic  = true;
		g_cfg.retainedDynamic = true;
		g_cfg.retainedIm3D    = true;
		migrated = true;
	}
	if (cfgVer < 9u) {
		// Rebind HUD toggle key to F12 and write HudToggleKey into INI.
		migrated = true;
	}
	if (cfgVer < 13u) {
		// Enable True-3D GPU Reprojection (0ms RawInput Camera + GPU Sub-Tick Motion, zero CopyResource duplicates)
		// with ideal 100 Hz simulation default.
		g_cfg.cameraInterp = true;
		migrated = true;
	}
	if (cfgVer < 15u) {
		migrated = true;
	}
	if (cfgVer < 18u) {
		// Default ServerFps to 0 (vanilla SimHz); user can override to -1 (real RenderFPS <=250) or 1..10000 in INI.
		g_cfg.serverFps = 0;
		migrated = true;
	}
	if (cfgVer < 21u) {
		// CbugTicks was read above when PedTick was absent.
		migrated = true;
	}
	if (cfgVer < 22u) {
		// Remove ForcedLevel from user INI (engine tier is managed automatically by Boot Sentinel).
		migrated = true;
	}

	g_maxFpsAtomic.store(g_cfg.maxFps, std::memory_order_relaxed);

	// Auto-repair INI files whose comments are corrupted, need schema migration, or need RU<->EN rewrite.
	if (migrated || IniNeedsRewrite(g_cfg.language != 0u))
		WriteIniUtf8(false);
}

uint32_t GetMaxFps()
{
	return g_maxFpsAtomic.load(std::memory_order_relaxed);
}

void SetMaxFps(uint32_t fps, bool persistToIni)
{
	if (fps && (fps < 10u || fps > 10000u)) return;
	g_cfg.maxFps = fps;
	g_maxFpsAtomic.store(fps, std::memory_order_relaxed);
	if (persistToIni)
		WriteIniUtf8(false);
}

void SaveConfig()
{
	WriteIniUtf8(false);
}

void ResetConfigDefaults()
{
	g_sessionSettingCount = 0;
	Config defaults{};
	defaults.simHz = DetectDefaultSimHz();
	ApplyConfigDefaults(g_cfg, defaults);
	g_maxFpsAtomic.store(g_cfg.maxFps, std::memory_order_relaxed);
	SaveConfig();
}

namespace {

// Returns false for names that are not a key. vk == 0 means the key is explicitly disabled.
bool LookupKeyName(const char *str, uint32_t &vk)
{
	vk = VK_F12;
	if (!str) return false;
	while (*str == ' ' || *str == '\t') ++str;
	char buf[32]{};
	size_t len = 0;
	while (str[len] && str[len] != ' ' && str[len] != '\t' && str[len] != '\r' && str[len] != '\n' && len + 1 < sizeof(buf)) {
		buf[len] = static_cast<char>(toupper(static_cast<unsigned char>(str[len])));
		++len;
	}
	buf[len] = '\0';
	if (len == 0) return false;
	if (strcmp(buf, "NONE") == 0 || strcmp(buf, "OFF") == 0 || strcmp(buf, "0") == 0) { vk = 0u; return true; }
	char *endp = nullptr;
	if (buf[0] == 'F' && len >= 2 && isdigit(static_cast<unsigned char>(buf[1]))) {
		const unsigned long n = strtoul(buf + 1, &endp, 10);
		if (*endp == '\0' && n >= 1u && n <= 24u) { vk = static_cast<uint32_t>(VK_F1 + (n - 1u)); return true; }
	}
	if (len == 1 && ((buf[0] >= 'A' && buf[0] <= 'Z') || (buf[0] >= '0' && buf[0] <= '9'))) {
		vk = static_cast<uint32_t>(static_cast<unsigned char>(buf[0]));
		return true;
	}
	static constexpr struct { const char *name; uint32_t vk; } kMap[] = {
		{ "CTRL", VK_CONTROL }, { "CONTROL", VK_CONTROL },
		{ "SHIFT", VK_SHIFT },
		{ "ALT", VK_MENU },
		{ "INSERT", VK_INSERT }, { "INS", VK_INSERT },
		{ "DELETE", VK_DELETE }, { "DEL", VK_DELETE },
		{ "HOME", VK_HOME }, { "END", VK_END },
		{ "PAGEUP", VK_PRIOR }, { "PGUP", VK_PRIOR },
		{ "PAGEDOWN", VK_NEXT }, { "PGDN", VK_NEXT },
		{ "PAUSE", VK_PAUSE }, { "SCROLL", VK_SCROLL }, { "SCRLK", VK_SCROLL },
		{ "TAB", VK_TAB }, { "CAPS", VK_CAPITAL }, { "SPACE", VK_SPACE },
		{ "TILDE", VK_OEM_3 }, { "~", VK_OEM_3 }, { "`", VK_OEM_3 },
		{ "MINUS", VK_OEM_MINUS }, { "-", VK_OEM_MINUS },
		{ "PLUS", VK_OEM_PLUS }, { "=", VK_OEM_PLUS },
		{ "NUM0", VK_NUMPAD0 }, { "NUM1", VK_NUMPAD1 }, { "NUM2", VK_NUMPAD2 },
		{ "NUM3", VK_NUMPAD3 }, { "NUM4", VK_NUMPAD4 }, { "NUM5", VK_NUMPAD5 },
		{ "NUM6", VK_NUMPAD6 }, { "NUM7", VK_NUMPAD7 }, { "NUM8", VK_NUMPAD8 },
		{ "NUM9", VK_NUMPAD9 }, { "NUM*", VK_MULTIPLY }, { "NUM+", VK_ADD },
		{ "NUM-", VK_SUBTRACT }, { "NUM.", VK_DECIMAL }, { "NUM/", VK_DIVIDE },
	};
	for (const auto &e : kMap) {
		if (strcmp(buf, e.name) == 0) { vk = e.vk; return true; }
	}
	const unsigned long v = strtoul(buf, &endp, 0);
	if (*endp != '\0' || v < 1u || v > 254u) return false;
	vk = static_cast<uint32_t>(v);
	return true;
}

} // namespace

uint32_t ParseKeyNameToVk(const char *str)
{
	uint32_t vk = VK_F12;
	LookupKeyName(str, vk);
	return vk;
}

void FormatVkName(uint32_t vk, char *out, size_t cap)
{
	if (!out || cap == 0) return;
	if (vk == 0u) { _snprintf_s(out, cap, _TRUNCATE, "NONE"); return; }
	if (vk >= VK_F1 && vk <= VK_F24) {
		_snprintf_s(out, cap, _TRUNCATE, "F%u", static_cast<unsigned>(vk - VK_F1 + 1u));
		return;
	}
	// Bare "0" disables the menu in old INIs. Use the hex fallback for the top-row key.
	if ((vk >= 'A' && vk <= 'Z') || (vk >= '1' && vk <= '9')) {
		_snprintf_s(out, cap, _TRUNCATE, "%c", static_cast<char>(vk));
		return;
	}
	if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
		_snprintf_s(out, cap, _TRUNCATE, "NUM%u", static_cast<unsigned>(vk - VK_NUMPAD0));
		return;
	}
	const char *n = nullptr;
	switch (vk) {
	case VK_CONTROL:  n = "CTRL"; break;
	case VK_SHIFT:    n = "SHIFT"; break;
	case VK_MENU:     n = "ALT"; break;
	case VK_INSERT:   n = "INS"; break;
	case VK_DELETE:   n = "DEL"; break;
	case VK_HOME:     n = "HOME"; break;
	case VK_END:      n = "END"; break;
	case VK_PRIOR:    n = "PGUP"; break;
	case VK_NEXT:     n = "PGDN"; break;
	case VK_PAUSE:    n = "PAUSE"; break;
	case VK_SCROLL:   n = "SCRLK"; break;
	case VK_TAB:      n = "TAB"; break;
	case VK_CAPITAL:  n = "CAPS"; break;
	case VK_SPACE:    n = "SPACE"; break;
	case VK_OEM_3:    n = "TILDE"; break;
	case VK_OEM_MINUS:n = "MINUS"; break;
	case VK_OEM_PLUS: n = "PLUS"; break;
	case VK_MULTIPLY: n = "NUM*"; break;
	case VK_ADD:      n = "NUM+"; break;
	case VK_SUBTRACT: n = "NUM-"; break;
	case VK_DECIMAL:  n = "NUM."; break;
	case VK_DIVIDE:   n = "NUM/"; break;
	default: break;
	}
	if (n) _snprintf_s(out, cap, _TRUNCATE, "%s", n);
	else   _snprintf_s(out, cap, _TRUNCATE, "0x%02X", static_cast<unsigned>(vk));
}

uint32_t NormalizeComboVk(uint32_t vk)
{
	switch (vk) {
	case VK_LCONTROL: case VK_RCONTROL: return VK_CONTROL;
	case VK_LSHIFT:   case VK_RSHIFT:   return VK_SHIFT;
	case VK_LMENU:    case VK_RMENU:    return VK_MENU;
	default:                            return vk;
	}
}

namespace {

int ComboKeyOrder(uint32_t vk)
{
	switch (vk) {
	case VK_CONTROL: return 0;
	case VK_SHIFT:   return 1;
	case VK_MENU:    return 2;
	default:         return 3;
	}
}

uint8_t CanonicalizeComboVks(const uint32_t *src, uint8_t srcCount, uint32_t outVks[Config::kMaxHudToggleKeys])
{
	outVks[0] = outVks[1] = outVks[2] = 0u;
	uint8_t count = 0u;
	for (uint8_t i = 0u; i < srcCount && count < Config::kMaxHudToggleKeys; ++i) {
		const uint32_t vk = NormalizeComboVk(src[i]);
		if (vk == 0u || vk > 254u) continue;
		bool dup = false;
		for (uint8_t j = 0u; j < count; ++j)
			if (outVks[j] == vk) { dup = true; break; }
		if (!dup) outVks[count++] = vk;
	}
	// Stable insertion sort: modifiers (CTRL, SHIFT, ALT) precede non-modifier keys.
	for (uint8_t i = 1u; i < count; ++i) {
		const uint32_t cur = outVks[i];
		const int ord = ComboKeyOrder(cur);
		uint8_t j = i;
		while (j > 0u && ComboKeyOrder(outVks[j - 1u]) > ord) {
			outVks[j] = outVks[j - 1u];
			--j;
		}
		outVks[j] = cur;
	}
	return count;
}

} // namespace

uint8_t ParseKeyComboToVks(const char *str, uint32_t outVks[Config::kMaxHudToggleKeys])
{
	outVks[0] = outVks[1] = outVks[2] = 0u;
	if (!str) { outVks[0] = VK_F12; return 1u; }
	while (*str == ' ' || *str == '\t') ++str;
	if (!*str) { outVks[0] = VK_F12; return 1u; }

	// Single-token check for explicit disable ("NONE", "OFF", "0").
	if (strchr(str, '+') == nullptr) {
		const uint32_t single = ParseKeyNameToVk(str);
		if (single == 0u) return 0u;
		outVks[0] = single;
		return 1u;
	}

	uint32_t raw[Config::kMaxHudToggleKeys]{};
	uint8_t rawCount = 0u;
	const char *p = str;
	while (*p && rawCount < Config::kMaxHudToggleKeys) {
		while (*p == ' ' || *p == '\t') ++p;
		if (!*p || *p == '\r' || *p == '\n') break;
		char tok[32]{};
		size_t len = 0u;
		while (*p && *p != '\r' && *p != '\n' && len + 1u < sizeof(tok)) {
			if (*p == '+') {
				// Keep trailing '+' inside "NUM+" token before the combo separator.
				if (len == 3u && _strnicmp(tok, "NUM", 3) == 0) {
					tok[len++] = *p++;
					if (*p == '+') ++p;
					break;
				}
				++p;
				break;
			}
			tok[len++] = *p++;
		}
		while (len > 0u && (tok[len - 1u] == ' ' || tok[len - 1u] == '\t')) --len;
		tok[len] = '\0';
		if (len == 0u) continue;
		// A bare "0" disables the menu only on its own. In a combination it is the top-row key.
		uint32_t vk = '0';
		if (strcmp(tok, "0") != 0 && (!LookupKeyName(tok, vk) || vk == 0u)) {
			// Dropping the bad part would leave the menu on a lone CTRL or on another combination.
			outVks[0] = VK_F12;
			return 1u;
		}
		raw[rawCount++] = vk;
	}
	const uint8_t count = CanonicalizeComboVks(raw, rawCount, outVks);
	if (count == 0u) {
		outVks[0] = VK_F12;
		return 1u;
	}
	return count;
}

void FormatVkComboName(const uint32_t *vks, uint8_t count, char *out, size_t cap)
{
	if (!out || cap == 0u) return;
	if (!vks || count == 0u) {
		_snprintf_s(out, cap, _TRUNCATE, "NONE");
		return;
	}
	if (count > Config::kMaxHudToggleKeys) count = Config::kMaxHudToggleKeys;
	out[0] = '\0';
	size_t pos = 0u;
	for (uint8_t i = 0u; i < count; ++i) {
		char part[16]{};
		FormatVkName(vks[i], part, sizeof(part));
		const int n = _snprintf_s(out + pos, cap - pos, _TRUNCATE, "%s%s", i ? "+" : "", part);
		if (n <= 0) break;
		pos += static_cast<size_t>(n);
		if (pos + 1u >= cap) break;
	}
}

void SetHudToggleCombo(const uint32_t *vks, uint8_t count)
{
	uint32_t clean[Config::kMaxHudToggleKeys]{};
	const uint8_t n = CanonicalizeComboVks(vks, count, clean);
	g_cfg.hudToggleVkCount = n;
	memcpy(g_cfg.hudToggleVks, clean, sizeof(g_cfg.hudToggleVks));
	g_cfg.hudToggleVk = (n > 0u) ? clean[n - 1u] : 0u;
	FormatVkComboName(clean, n, g_cfg.hudToggleKeyName, sizeof(g_cfg.hudToggleKeyName));
}

} // namespace mc
