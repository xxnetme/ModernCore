// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "d3d11_shaders.h"
#include "../core/debug_activity.h"
#include "../core/config.h"
#include "../core/log.h"
#include "../core/stall_progress.h"

#include <algorithm>
#include <atomic>
#include <d3dcompiler.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace mc::gfx {

namespace {

// Persistent disk DXBC shader cache (eliminates 25-50ms D3DCompile hitches on Amazing/Arizona).
constexpr uint32_t kShaderCacheMagic = 0x4353434Du; // "MCSC"
constexpr uint32_t kShaderCacheVer   = 18u;
constexpr uint8_t kStage0SrgbCacheFlag = 8u;
constexpr uint32_t kMaxShaderCacheBytes = 64u * 1024u * 1024u;

struct DiskShaderRecHdr {
	uint64_t hash;
	uint8_t  isPs;
	uint8_t  majorVer;
	uint8_t  minorVer;
	uint8_t  flags; // bit0=usesRelativeConst, bit1=usesBoolConst, bit2=wroteFog, bit3=stage 0 sRGB, bit4=usesIntConst
	uint32_t samplerMask;
	uint32_t maxConstF;
	uint32_t defBoolMask;
	uint32_t defBoolVal;
	uint32_t numInlines;
	uint32_t numVsInputs;
	uint32_t dxbcBytes;
	uint32_t dxbcAtBytes;
};

struct CachedShaderBlob {
	DiskShaderRecHdr             hdr{};
	std::vector<D3D9InlineConst> inlineConsts;
	std::vector<D3D9VsInputDecl> vsInputs;
	std::vector<uint8_t>         dxbc;
	std::vector<uint8_t>         dxbcAlphaTest;
};

SRWLOCK                                    g_shCacheLock = SRWLOCK_INIT;
SRWLOCK                                    g_shCacheDiskLock = SRWLOCK_INIT;
std::atomic<bool>                          g_shCacheLoaded{false};
size_t                                     g_shCacheRamBytes = 0;
wchar_t                                    g_shCachePath[MAX_PATH] = {};
std::unordered_map<uint64_t, CachedShaderBlob> g_shCache;

void BuildShaderCachePath(wchar_t *outPath, size_t cap)
{
	outPath[0] = L'\0';
	const wchar_t *dirW = PluginDirW();
	const char *dirA = PluginDir();
	if ((!dirW || !dirW[0]) && (!dirA || !dirA[0])) return;
	wchar_t base[MAX_PATH]{}, cacheDir[MAX_PATH]{};
	const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
	if (n == 0 || n >= MAX_PATH - 64u) return;
	swprintf_s(cacheDir, L"%s\\ModernCore", base);
	if (!CreateDirectoryW(cacheDir, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return;
	swprintf_s(outPath, cap, L"%s\\transpiled_v%u.bin", cacheDir, kShaderCacheVer);
	if (GetFileAttributesW(outPath) == INVALID_FILE_ATTRIBUTES) {
		wchar_t game[MAX_PATH]{}, legacy[MAX_PATH]{};
		const wchar_t *gameDir = (dirW && dirW[0]) ? dirW : nullptr;
		if (!gameDir && dirA && dirA[0] && MultiByteToWideChar(CP_ACP, 0, dirA, -1, game, MAX_PATH) > 0)
			gameDir = game;
		WIN32_FILE_ATTRIBUTE_DATA info{};
		if (gameDir &&
		    _snwprintf_s(legacy, _countof(legacy), _TRUNCATE, L"%s\\ModernCore_shaders.cache", gameDir) > 0 &&
		    GetFileAttributesExW(legacy, GetFileExInfoStandard, &info) && !info.nFileSizeHigh &&
		    info.nFileSizeLow >= 8u && info.nFileSizeLow <= kMaxShaderCacheBytes)
			CopyFileW(legacy, outPath, TRUE);
	}
}

SRWLOCK g_shCompileLock = SRWLOCK_INIT;
CONDITION_VARIABLE g_shCompileDone = CONDITION_VARIABLE_INIT;
std::unordered_set<uint64_t> g_shCompiling;

class ShaderCompileClaim {
public:
	ShaderCompileClaim(uint64_t hash, bool wait) : m_hash(hash)
	{
		AcquireSRWLockExclusive(&g_shCompileLock);
		while (!(m_acquired = g_shCompiling.insert(hash).second) && wait)
			SleepConditionVariableSRW(&g_shCompileDone, &g_shCompileLock, INFINITE, 0);
		ReleaseSRWLockExclusive(&g_shCompileLock);
	}

	~ShaderCompileClaim()
	{
		if (!m_acquired) return;
		AcquireSRWLockExclusive(&g_shCompileLock);
		g_shCompiling.erase(m_hash);
		ReleaseSRWLockExclusive(&g_shCompileLock);
		WakeAllConditionVariable(&g_shCompileDone);
	}

	ShaderCompileClaim(const ShaderCompileClaim &) = delete;
	ShaderCompileClaim &operator=(const ShaderCompileClaim &) = delete;
	bool Acquired() const { return m_acquired; }

private:
	uint64_t m_hash;
	bool m_acquired = false;
};

bool CreateTranspiledShader(ID3D11Device *dev, TranspiledShader &out, bool fromCache = false)
{
	if (!dev) return true;
	if (!out.isPixelShader)
		return SUCCEEDED(dev->CreateVertexShader(out.dxbc.data(), out.dxbc.size(), nullptr, &out.vs));
	if (FAILED(dev->CreatePixelShader(out.dxbc.data(), out.dxbc.size(), nullptr, &out.ps))) return false;
	if (!out.dxbcAlphaTest.empty()) {
		const HRESULT alpha = dev->CreatePixelShader(out.dxbcAlphaTest.data(), out.dxbcAlphaTest.size(), nullptr, &out.psAlphaTest);
		// A damaged cached variant needs recompilation. Device loss and OOM say nothing about its bytecode.
		if (fromCache && alpha == E_INVALIDARG) {
			if (out.ps) { out.ps->Release(); out.ps = nullptr; }
			return false;
		}
	}
	return true;
}

bool TrimShaderCache(HANDLE file, size_t validBytes)
{
	if (SetFilePointer(file, static_cast<LONG>(validBytes), nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
	    SetEndOfFile(file)) return true;
	LogWarn("ShaderCache: could not recover the last complete record (error %lu)", GetLastError());
	return false;
}

void EnsureShaderCacheLoaded()
{
	if (g_shCacheLoaded.load(std::memory_order_acquire)) return;
	AcquireSRWLockExclusive(&g_shCacheDiskLock);
	if (g_shCacheLoaded.load(std::memory_order_acquire)) {
		ReleaseSRWLockExclusive(&g_shCacheDiskLock);
		return;
	}
	std::vector<uint8_t> raw;
	bool openedReadOnly = false;
	DWORD openErr = 0, readErr = 0;
	size_t loadedCount = 0;
	// Disk load & parsing happen once under g_shCacheDiskLock (outside g_shCacheLock).
	struct LoadResult {
		std::unordered_map<uint64_t, CachedShaderBlob> entries;
		size_t ramBytes = 0;
		wchar_t path[MAX_PATH]{};
		bool readOnly = false;
		bool failedOpen = false;
		DWORD err1 = 0, err2 = 0;
	};
	auto *lr = new LoadResult();
	BuildShaderCachePath(lr->path, _countof(lr->path));
		if (lr->path[0] != L'\0') {
			HANDLE hf = CreateFileW(lr->path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
			                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			const bool writable = hf != INVALID_HANDLE_VALUE;
			if (!writable) {
				const DWORD err = GetLastError();
				if (err != ERROR_FILE_NOT_FOUND) {
					hf = CreateFileW(lr->path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
					                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
					lr->path[0] = L'\0';
					if (hf == INVALID_HANDLE_VALUE) { lr->failedOpen = true; lr->err1 = err; lr->err2 = GetLastError(); }
					else { lr->readOnly = true; lr->err1 = err; }
				}
			}
			if (hf != INVALID_HANDLE_VALUE) {
				LARGE_INTEGER fsz{};
				if (GetFileSizeEx(hf, &fsz)) {
					if (fsz.QuadPart < 8LL || fsz.QuadPart > kMaxShaderCacheBytes) {
						if (writable && !TrimShaderCache(hf, 0)) lr->path[0] = L'\0';
					} else {
						raw.resize(static_cast<size_t>(fsz.QuadPart));
						DWORD rd = 0;
						if (ReadFile(hf, raw.data(), static_cast<DWORD>(raw.size()), &rd, nullptr) && rd == raw.size()) {
							uint32_t magic = 0, ver = 0;
							memcpy(&magic, raw.data(), 4);
							memcpy(&ver, raw.data() + 4, 4);
							if (magic != kShaderCacheMagic || ver != kShaderCacheVer) {
								if (writable && !TrimShaderCache(hf, 0)) lr->path[0] = L'\0';
							} else {
								size_t off = 8u;
								while (off + sizeof(DiskShaderRecHdr) <= rd) {
									DiskShaderRecHdr h{};
									memcpy(&h, raw.data() + off, sizeof(h));
									const size_t inlBytes  = static_cast<size_t>(h.numInlines) * sizeof(D3D9InlineConst);
									const size_t vsiBytes  = static_cast<size_t>(h.numVsInputs) * sizeof(D3D9VsInputDecl);
									const size_t dxBytes   = static_cast<size_t>(h.dxbcBytes);
									const size_t dxAtBytes = static_cast<size_t>(h.dxbcAtBytes);
									const size_t recBytes  = sizeof(h) + inlBytes + vsiBytes + dxBytes + dxAtBytes;
									if (h.numInlines > 256u || h.numVsInputs > 32u || dxBytes == 0u || dxBytes > 4u * 1024u * 1024u ||
									    dxAtBytes > 4u * 1024u * 1024u || off + recBytes > rd)
										break;
									// Only pixel shaders that read stage 0 need rebuilding for sRGB world mips.
									if (h.isPs && (h.samplerMask & 1u) && !(h.flags & kStage0SrgbCacheFlag)) {
										off += recBytes;
										continue;
									}
									off += sizeof(h);
									if (lr->ramBytes + recBytes > kMaxShaderCacheBytes) { off += inlBytes + vsiBytes + dxBytes + dxAtBytes; continue; }
									CachedShaderBlob b{};
									b.hdr = h;
									if (h.numInlines)  { b.inlineConsts.resize(h.numInlines); memcpy(b.inlineConsts.data(), raw.data() + off, inlBytes); off += inlBytes; }
									if (h.numVsInputs) { b.vsInputs.resize(h.numVsInputs);    memcpy(b.vsInputs.data(), raw.data() + off, vsiBytes); off += vsiBytes; }
									b.dxbc.resize(dxBytes); memcpy(b.dxbc.data(), raw.data() + off, dxBytes); off += dxBytes;
									if (dxAtBytes) { b.dxbcAlphaTest.resize(dxAtBytes); memcpy(b.dxbcAlphaTest.data(), raw.data() + off, dxAtBytes); off += dxAtBytes; }
									lr->entries[h.hash] = std::move(b);
									lr->ramBytes += recBytes;
								}
								if (writable && off < rd && !TrimShaderCache(hf, off)) lr->path[0] = L'\0';
							}
						}
					}
				}
				CloseHandle(hf);
			}
		}
		loadedCount = lr->entries.size();
		openedReadOnly = lr->readOnly; openErr = lr->err1; readErr = lr->err2;
		const bool failOpen = lr->failedOpen;
		AcquireSRWLockExclusive(&g_shCacheLock);
		memcpy(g_shCachePath, lr->path, sizeof(g_shCachePath));
		g_shCacheRamBytes = lr->ramBytes;
		g_shCache = std::move(lr->entries);
		g_shCacheLoaded.store(true, std::memory_order_release);
		ReleaseSRWLockExclusive(&g_shCacheLock);
		ReleaseSRWLockExclusive(&g_shCacheDiskLock);
		delete lr;
		if (failOpen) LogWarn("ShaderCache: disk lookup failed (open=%lu read=%lu)", openErr, readErr);
		else if (openedReadOnly) LogInfo("ShaderCache: read-only disk cache (open=%lu)", openErr);
		if (loadedCount > 0u) LogInfo("ShaderCache: loaded %zu precompiled D3D11 shaders from disk", loadedCount);
}

bool TryLookupShaderCache(uint64_t hash, bool isPs, TranspiledShader &out)
{
	EnsureShaderCacheLoaded();
	AcquireSRWLockShared(&g_shCacheLock);
	auto it = g_shCache.find(hash);
	const bool hit = (it != g_shCache.end() && (it->second.hdr.isPs != 0) == isPs);
	if (hit) {
		const auto &b = it->second;
		out.isPixelShader     = (b.hdr.isPs != 0);
		out.majorVer          = b.hdr.majorVer;
		out.minorVer          = b.hdr.minorVer;
		out.hash              = b.hdr.hash;
		out.samplerMask       = b.hdr.samplerMask;
		out.maxConstF         = b.hdr.maxConstF;
		out.defBoolMask       = b.hdr.defBoolMask;
		out.defBoolVal        = b.hdr.defBoolVal;
		out.usesRelativeConst = (b.hdr.flags & 1u) != 0;
		out.usesBoolConst     = (b.hdr.flags & 2u) != 0;
		out.wroteFog          = (b.hdr.flags & 4u) != 0;
		out.usesIntConst      = (b.hdr.flags & 16u) != 0;
		out.inlineConsts      = b.inlineConsts;
		out.vsInputs          = b.vsInputs;
		out.dxbc              = b.dxbc;
		out.dxbcAlphaTest     = b.dxbcAlphaTest;
	}
	ReleaseSRWLockShared(&g_shCacheLock);
	return hit;
}

void StoreShaderCache(const TranspiledShader &ts)
{
	if (ts.dxbc.empty() || ts.hash == 0) return;
	EnsureShaderCacheLoaded();
	DiskShaderRecHdr h{};
	h.hash        = ts.hash;
	h.isPs        = ts.isPixelShader ? 1u : 0u;
	h.majorVer    = ts.majorVer;
	h.minorVer    = ts.minorVer;
	h.flags       = (ts.usesRelativeConst ? 1u : 0u) | (ts.usesBoolConst ? 2u : 0u) | (ts.wroteFog ? 4u : 0u) |
	                (ts.usesIntConst ? 16u : 0u) |
	                ((ts.isPixelShader && (ts.samplerMask & 1u)) ? kStage0SrgbCacheFlag : 0u);
	h.samplerMask = ts.samplerMask;
	h.maxConstF   = ts.maxConstF;
	h.defBoolMask = ts.defBoolMask;
	h.defBoolVal  = ts.defBoolVal;
	h.numInlines  = static_cast<uint32_t>(ts.inlineConsts.size());
	h.numVsInputs = static_cast<uint32_t>(ts.vsInputs.size());
	h.dxbcBytes   = static_cast<uint32_t>(ts.dxbc.size());
	h.dxbcAtBytes = static_cast<uint32_t>(ts.dxbcAlphaTest.size());
	const size_t inlineBytes = ts.inlineConsts.size() * sizeof(D3D9InlineConst);
	const size_t inputBytes  = ts.vsInputs.size() * sizeof(D3D9VsInputDecl);
	const size_t recordBytes = sizeof(h) + inlineBytes + inputBytes + ts.dxbc.size() + ts.dxbcAlphaTest.size();
	wchar_t diskPath[MAX_PATH]{};
	AcquireSRWLockExclusive(&g_shCacheLock);
	if (const auto it = g_shCache.find(ts.hash); it != g_shCache.end()) {
		const CachedShaderBlob &old = it->second;
		if (old.hdr.isPs == h.isPs && old.dxbc == ts.dxbc && old.dxbcAlphaTest == ts.dxbcAlphaTest) {
			ReleaseSRWLockExclusive(&g_shCacheLock);
			return;
		}
		// The cached copy was damaged. The loader keeps the last record of a hash, so appending repairs the file.
		g_shCacheRamBytes -= sizeof(old.hdr) + old.inlineConsts.size() * sizeof(D3D9InlineConst) +
		                     old.vsInputs.size() * sizeof(D3D9VsInputDecl) + old.dxbc.size() + old.dxbcAlphaTest.size();
		g_shCache.erase(it);
	}
	if (g_shCacheRamBytes + recordBytes <= kMaxShaderCacheBytes) {
		CachedShaderBlob b{};
		b.hdr           = h;
		b.inlineConsts  = ts.inlineConsts;
		b.vsInputs      = ts.vsInputs;
		b.dxbc          = ts.dxbc;
		b.dxbcAlphaTest = ts.dxbcAlphaTest;
		g_shCache[ts.hash] = std::move(b);
		g_shCacheRamBytes += recordBytes;
	}
	memcpy(diskPath, g_shCachePath, sizeof(diskPath));
	ReleaseSRWLockExclusive(&g_shCacheLock);

	if (diskPath[0] != L'\0') {
		AcquireSRWLockExclusive(&g_shCacheDiskLock);
		HANDLE hf = CreateFileW(diskPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
		                        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (hf != INVALID_HANDLE_VALUE) {
			LARGE_INTEGER fsz{};
			const uint32_t fileHdr[2] = { kShaderCacheMagic, kShaderCacheVer };
			if (GetFileSizeEx(hf, &fsz) && fsz.QuadPart + recordBytes + (fsz.QuadPart ? 0 : sizeof(fileHdr)) <= kMaxShaderCacheBytes &&
			    SetFilePointer(hf, 0, nullptr, FILE_END) != INVALID_SET_FILE_POINTER) {
				auto write = [hf](const void *p, size_t bytes) {
					DWORD written = 0;
					return !bytes || (WriteFile(hf, p, static_cast<DWORD>(bytes), &written, nullptr) && written == bytes);
				};
				if ((!fsz.QuadPart && !write(fileHdr, sizeof(fileHdr))) || !write(&h, sizeof(h)) ||
				    !write(ts.inlineConsts.data(), inlineBytes) || !write(ts.vsInputs.data(), inputBytes) ||
				    !write(ts.dxbc.data(), ts.dxbc.size()) || !write(ts.dxbcAlphaTest.data(), ts.dxbcAlphaTest.size())) {
					if (!TrimShaderCache(hf, static_cast<size_t>(fsz.QuadPart))) {
						AcquireSRWLockExclusive(&g_shCacheLock);
						g_shCachePath[0] = L'\0';
						ReleaseSRWLockExclusive(&g_shCacheLock);
					}
				}
			}
			CloseHandle(hf);
		}
		ReleaseSRWLockExclusive(&g_shCacheDiskLock);
	}
}

const char *UsageSemantic(uint8_t usage)
{
	switch (usage) {
	case D3DDECLUSAGE_POSITION:     return "POSITION";
	case D3DDECLUSAGE_BLENDWEIGHT:  return "BLENDWEIGHT";
	case D3DDECLUSAGE_BLENDINDICES: return "BLENDINDICES";
	case D3DDECLUSAGE_NORMAL:       return "NORMAL";
	case D3DDECLUSAGE_PSIZE:        return "PSIZE";
	case D3DDECLUSAGE_TEXCOORD:     return "TEXCOORD";
	case D3DDECLUSAGE_TANGENT:      return "TANGENT";
	case D3DDECLUSAGE_BINORMAL:     return "BINORMAL";
	case D3DDECLUSAGE_COLOR:        return "COLOR";
	default:                        return "TEXCOORD";
	}
}

const char *CmpOpStr(uint32_t cmp)
{
	switch (cmp) {
	case D3DSPC_GT: return ">";
	case D3DSPC_EQ: return "==";
	case D3DSPC_GE: return ">=";
	case D3DSPC_LT: return "<";
	case D3DSPC_NE: return "!=";
	case D3DSPC_LE: return "<=";
	default:        return "!=";
	}
}

uint32_t RegType(DWORD token)
{
	return ((token >> 28) & 0x7u) | ((token >> 8) & 0x18u);
}

std::string SwizzleStr(DWORD tok)
{
	static const char kC[4] = { 'x', 'y', 'z', 'w' };
	const uint32_t sx = (tok >> 16) & 3u;
	const uint32_t sy = (tok >> 18) & 3u;
	const uint32_t sz = (tok >> 20) & 3u;
	const uint32_t sw = (tok >> 22) & 3u;
	if (sx == 0 && sy == 1 && sz == 2 && sw == 3)
		return "";
	char b[6] = { '.', kC[sx], kC[sy], kC[sz], kC[sw], '\0' };
	return b;
}

std::string WriteMaskStr(DWORD tok)
{
	const uint32_t m = (tok >> 16) & 0xFu;
	if (m == 0xFu || m == 0u)
		return "";
	char b[6] = { '.' };
	int n = 1;
	if (m & 1u) b[n++] = 'x';
	if (m & 2u) b[n++] = 'y';
	if (m & 4u) b[n++] = 'z';
	if (m & 8u) b[n++] = 'w';
	b[n] = '\0';
	return b;
}

int MaskCount(DWORD tok)
{
	const uint32_t m = (tok >> 16) & 0xFu;
	if (m == 0u) return 4;
	return ((m & 1u) ? 1 : 0) + ((m & 2u) ? 1 : 0) + ((m & 4u) ? 1 : 0) + ((m & 8u) ? 1 : 0);
}

std::string FormatSrc(DWORD tok, bool isPs, bool hasRel, DWORD relTok,
                      bool &usesRel, uint32_t &maxC, bool &usesVFace,
                      uint32_t &psInputMask, uint32_t &psTexRegMask)
{
	const uint32_t rt  = RegType(tok);
	const uint32_t idx = tok & 0x7FFu;
	const uint32_t mod = (tok >> 24) & 0xFu;
	char buf[96];

	if (rt == D3DSPR_TEMP) {
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, "r%u", idx & 31u);
	} else if (rt == D3DSPR_INPUT) {
		if (isPs) psInputMask |= (1u << (idx & 15u));
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, isPs ? "vCol%u" : "v%u", idx & 15u);
	} else if (rt == D3DSPR_CONST) {
		if (hasRel) {
			usesRel = true;
			const char comp = "xyzw"[(relTok >> 16) & 3u];
			if (RegType(relTok) == D3DSPR_LOOP)
				_snprintf_s(buf, sizeof(buf), _TRUNCATE, "c[clamp((int)%u + _aL, 0, 255)]", idx);
			else
				_snprintf_s(buf, sizeof(buf), _TRUNCATE, "c[clamp((int)%u + (int)a0.%c, 0, 255)]", idx, comp);
		} else {
			if (idx + 1u > maxC) maxC = idx + 1u;
			_snprintf_s(buf, sizeof(buf), _TRUNCATE, "c[%u]", idx & 255u);
		}
	} else if (rt == D3DSPR_ADDR) { // D3DSPR_TEXTURE in PS
		if (isPs) psTexRegMask |= (1u << (idx & 7u));
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, isPs ? "t%u" : "a0", idx & 7u);
	} else if (rt == D3DSPR_CONSTINT) {
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, "float4(i%u)", idx & 15u);
	} else if (rt == D3DSPR_MISCTYPE && isPs) {
		if (idx == 0u) {
			_snprintf_s(buf, sizeof(buf), _TRUNCATE, "float4(inp.pos.x - 0.5f, inp.pos.y - 0.5f, 1.0f - inp.pos.z, inp.pos.w)");
		} else {
			usesVFace = true;
			_snprintf_s(buf, sizeof(buf), _TRUNCATE, "float4(isFrontFace ? 1.0f : -1.0f, 0.0f, 0.0f, 1.0f)");
		}
	} else {
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, "float4(0,0,0,1)");
	}

	std::string s = buf;
	s += SwizzleStr(tok);
	if (mod == 1u)       s = "(-" + s + ")";
	else if (mod == 2u)  s = "(" + s + " - 0.5f)";
	else if (mod == 3u)  s = "(-(" + s + " - 0.5f))";
	else if (mod == 4u)  s = "((" + s + " - 0.5f) * 2.0f)";
	else if (mod == 5u)  s = "(-(((" + s + ") - 0.5f) * 2.0f))";
	else if (mod == 6u)  s = "(1.0f - (" + s + "))";
	else if (mod == 7u)  s = "((" + s + ") * 2.0f)";
	else if (mod == 8u)  s = "(-((" + s + ") * 2.0f))";
	else if (mod == 9u)  s = "((" + s + ") / max(abs((" + s + ").z), 1e-6f))";
	else if (mod == 10u) s = "((" + s + ") / max(abs((" + s + ").w), 1e-6f))";
	else if (mod == 11u) s = "abs(" + s + ")";
	else if (mod == 12u) s = "(-abs(" + s + "))";
	return s;
}

std::string FormatDstBase(DWORD tok, bool isPs, uint8_t majorVer,
                          const std::string vsOutputMap[16], const bool vsOutputScalar[16],
                          bool &outIsScalar, uint32_t &psTexRegMask,
                          bool &vsWroteCol1, bool &vsWroteFog, uint32_t &vsTexMask, bool &psWroteDepth)
{
	const uint32_t rt  = RegType(tok);
	const uint32_t idx = tok & 0x7FFu;
	char buf[48];
	outIsScalar = false;

	if (rt == D3DSPR_TEMP) {
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, "r%u", idx & 31u);
	} else if (rt == D3DSPR_ADDR) {
		if (isPs) psTexRegMask |= (1u << (idx & 7u));
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, isPs ? "t%u" : "a0", idx & 7u);
	} else if (rt == D3DSPR_RASTOUT) {
		if (idx == 0u)      _snprintf_s(buf, sizeof(buf), _TRUNCATE, "oPos");
		else if (idx == 1u) { _snprintf_s(buf, sizeof(buf), _TRUNCATE, "o.fog"); outIsScalar = true; vsWroteFog = true; }
		else                _snprintf_s(buf, sizeof(buf), _TRUNCATE, "oPts");
	} else if (rt == D3DSPR_ATTROUT) {
		if (idx != 0u) vsWroteCol1 = true;
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, (idx == 0u) ? "o.col0" : "o.col1");
	} else if (rt == D3DSPR_OUTPUT) { // D3DSPR_TEXCRDOUT in SM 1/2, generic o0..o11 in vs_3_0
		if (!isPs && majorVer >= 3u) {
			const uint32_t slot = idx & 15u;
			outIsScalar = vsOutputScalar[slot];
			const std::string &m = vsOutputMap[slot];
			if (m == "o.col1") vsWroteCol1 = true;
			else if (m == "o.fog") vsWroteFog = true;
			else if (m.size() == 6 && m.compare(0, 5, "o.tex") == 0 && m[5] >= '0' && m[5] <= '9')
				vsTexMask |= (1u << static_cast<uint32_t>(m[5] - '0'));
			return m;
		}
		vsTexMask |= (1u << (idx & 7u));
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, "o.tex%u", idx & 7u);
	} else if (rt == D3DSPR_COLOROUT) {
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, isPs ? ((idx == 0u) ? "oColor" : "oColorExtra") : "o.col0");
	} else if (rt == D3DSPR_DEPTHOUT && isPs) {
		outIsScalar = true; psWroteDepth = true; _snprintf_s(buf, sizeof(buf), _TRUNCATE, "oDepth");
	} else if (rt == D3DSPR_SAMPLER) {
		vsTexMask |= (1u << (idx & 7u));
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, "o.tex%u", idx & 7u);
	} else {
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, "r0");
	}
	return buf;
}

bool NeedsSamplerCacheRefresh(const DWORD *p, size_t n)
{
	if (!n || ((p[0] >> 8) & 0xffu) < 2u) return false;
	const bool vs = (p[0] >> 16) == 0xfffeu;
	for (size_t i = 1; i < n;) {
		const DWORD token = p[i++];
		const DWORD op = token & D3DSI_OPCODE_MASK;
		if (op == D3DSIO_END) break;
		const size_t count = op == D3DSIO_COMMENT ? ((token >> 16) & 0x7fffu) : ((token >> 24) & 0xfu);
		if (count > n - i) break;
		if (vs && op == D3DSIO_TEXLDL) return true;
		if (!vs && op == D3DSIO_DCL && count >= 2 && RegType(p[i + 1]) == D3DSPR_SAMPLER &&
		    (p[i + 1] & D3DSP_REGNUM_MASK) >= 8u) return true;
		i += count;
	}
	return false;
}

bool HasLoop(const DWORD *p, size_t n)
{
	if (!n || ((p[0] >> 8) & 0xffu) < 2u) return false;
	for (size_t i = 1; i < n;) {
		const DWORD token = p[i++], op = token & D3DSI_OPCODE_MASK;
		if (op == D3DSIO_END) break;
		if (op == D3DSIO_LOOP) return true;
		i += op == D3DSIO_COMMENT ? ((token >> 16) & 0x7fffu) : ((token >> 24) & 0xfu);
	}
	return false;
}

// True when a rep or loop counts with a register that has no defi, so Set*ShaderConstantI supplies it.
bool HasRuntimeLoopCount(const DWORD *p, size_t n)
{
	if (!n || ((p[0] >> 8) & 0xffu) < 2u) return false;
	uint32_t defined = 0u;
	for (size_t i = 1; i < n;) {
		const DWORD token = p[i++], op = token & D3DSI_OPCODE_MASK;
		if (op == D3DSIO_END) break;
		const size_t count = op == D3DSIO_COMMENT ? ((token >> 16) & 0x7fffu) : ((token >> 24) & 0xfu);
		if (count > n - i) break;
		if (op == D3DSIO_DEFI && count >= 1u) defined |= 1u << (p[i] & 15u);
		if (op == D3DSIO_REP && count >= 1u && !(defined & (1u << (p[i] & 15u)))) return true;
		if (op == D3DSIO_LOOP && count >= 2u && !(defined & (1u << (p[i + 1] & 15u)))) return true;
		i += count;
	}
	return false;
}

uint64_t HashBytecode(const DWORD *p, size_t n)
{
	uint64_t h = 14695981039346656037ull;
	const auto *b = reinterpret_cast<const uint8_t *>(p);
	for (size_t i = 0; i < n * 4u; ++i)
		h = (h ^ b[i]) * 1099511628211ull;
	// Only invalidate old translations that aliased upper PS slots or dropped VS texture reads.
	if (NeedsSamplerCacheRefresh(p, n)) h = (h ^ kPixelSamplerCount) * 1099511628211ull;
	if (HasLoop(p, n)) h = (h ^ 0x4C4F4F50ull) * 1099511628211ull;
	// Cached translations of these had the count baked in.
	if (HasRuntimeLoopCount(p, n)) h = (h ^ 0x494E5443ull) * 1099511628211ull;
	// Only legacy pixel shaders emit the fog epilogue.
	if (n != 0u && (p[0] >> 16) == 0xffffu && ((p[0] >> 8) & 0xffu) < 3u)
		h = (h ^ 0x464F4702ull) * 1099511628211ull;
	// Cached ps_1_x translations ignored the result scale and lost the instruction after phase.
	if (n != 0u && (p[0] >> 8) == 0xffff01u) h = (h ^ 0x50533101ull) * 1099511628211ull;
	return h;
}

} // namespace

bool IsColdIndexedVertexShader(const DWORD *bc, size_t n)
{
	if (!bc || n < 2 || (bc[0] >> 16) != 0xfffeu || ((bc[0] >> 8) & 0xffu) < 2u) return false;
	for (size_t i = 1; i < n;) {
		const DWORD token = bc[i++];
		const DWORD op = token & D3DSI_OPCODE_MASK;
		if (op == D3DSIO_END) break;
		const size_t count = op == D3DSIO_COMMENT ? ((token >> 16) & 0x7fffu) : ((token >> 24) & 0xfu);
		if (count > n - i) break;
		if (op == D3DSIO_MOVA) {
			const auto hash = HashBytecode(bc, n);
			EnsureShaderCacheLoaded();
			AcquireSRWLockShared(&g_shCacheLock);
			const bool cold = g_shCache.find(hash) == g_shCache.end();
			ReleaseSRWLockShared(&g_shCacheLock);
			return cold;
		}
		i += count;
	}
	return false;
}

bool TranspileD3D9Shader(ID3D11Device *dev, const DWORD *bc, size_t dwords, TranspiledShader &out,
                         bool parallelPixelVariants)
{
	if (!bc || dwords < 2)
		return false;

	const DWORD ver = bc[0];
	const bool isPs = ((ver >> 16) == 0xFFFFu);
	const bool isVs = ((ver >> 16) == 0xFFFEu);
	if (!isPs && !isVs)
		return false;

	const uint64_t hash = HashBytecode(bc, dwords);
	out = {};
	DebugShaderTimer request{dev ? StartDebugTimer() : 0, hash};
	const bool cacheHit = TryLookupShaderCache(hash, isPs, out);
	if (cacheHit && CreateTranspiledShader(dev, out, true)) {
		request.kind = TickActivity::ShaderHit;
		return true;
	}
	ShaderCompileClaim claim(hash, dev != nullptr);
	if (!claim.Acquired()) return false;
	// A renderer request may have arrived while startup prewarm was producing this entry.
	if (!cacheHit && TryLookupShaderCache(hash, isPs, out) && CreateTranspiledShader(dev, out, true)) return true;

	out = {};
	out.isPixelShader = isPs;
	out.majorVer      = static_cast<uint8_t>((ver >> 8) & 0xFFu);
	out.minorVer      = static_cast<uint8_t>(ver & 0xFFu);
	out.hash          = hash;

	std::string body;
	body.reserve(12288);

	std::string psInputMap[16] = {
		"inp.col0", "inp.col1", "inp.tex0", "inp.tex1",
		"inp.tex2", "inp.tex3", "inp.tex4", "inp.tex5",
		"inp.tex6", "inp.tex7", "float4(0,0,0,1)", "float4(0,0,0,1)",
		"float4(0,0,0,1)", "float4(0,0,0,1)", "float4(0,0,0,1)", "float4(0,0,0,1)"
	};
	std::string vsOutputMap[16] = {
		"oPos", "o.tex0", "o.tex1", "o.tex2",
		"o.tex3", "o.tex4", "o.tex5", "o.tex6",
		"o.tex7", "o.tex8", "o.tex9", "o.col0",
		"o.col1", "oPts", "oPts", "oPts"
	};
	bool     vsOutputScalar[16] = {};
	bool     samplerIsCube[kPixelSamplerCount]   = {};
	int32_t  intConsts[16][4]   = {};
	bool     intConstUsed[16]   = {};
	bool     intConstDefined[16] = {};
	bool     usesVFace          = false;
	bool     psUsesTexkill = false, psWroteDepth = false;
	bool     hasRepLoop         = false;
	int      repDepth           = 0;
	bool     repNeedsUnroll     = false;
	bool     vsWroteCol1        = false;
	bool     vsWroteFog         = false;
	uint32_t vsTexMask          = 0u;
	uint32_t psInputMask        = 0u;
	uint32_t psTexRegMask       = 0u;
	uint32_t maxC               = 0;
	uint32_t repCounter         = 0;

	size_t i = 1;
	while (i < dwords) {
		const DWORD tok = bc[i++];
		const uint32_t op = tok & 0xFFFFu;
		if (op == 0xFFFFu) break; // D3DSIO_END
		if (op == 0xFFFEu) {      // D3DSIO_COMMENT
			const uint32_t skip = (tok >> 16) & 0x7FFFu;
			i += skip;
			continue;
		}

		// Determine instruction length (SM 2.0+ encodes count in bits 24..27).
		uint32_t nParam = (out.majorVer >= 2) ? ((tok >> 24) & 0xFu) : 0u;
		if (out.majorVer < 2) {
			switch (op) {
			case D3DSIO_NOP: case D3DSIO_PHASE: case D3DSIO_ELSE: case D3DSIO_ENDIF: case D3DSIO_ENDREP: case D3DSIO_BREAK:
				nParam = 0; break;
			case D3DSIO_TEXKILL: case D3DSIO_REP: case D3DSIO_IF:
				nParam = 1; break;
			case D3DSIO_MOV: case D3DSIO_RCP: case D3DSIO_RSQ: case D3DSIO_EXP: case D3DSIO_LOG:
			case D3DSIO_LIT: case D3DSIO_FRC: case D3DSIO_EXPP: case D3DSIO_LOGP:
			case D3DSIO_MOVA: case D3DSIO_ABS: case D3DSIO_NRM: case D3DSIO_DCL:
			case D3DSIO_IFC: case D3DSIO_BREAKC: case D3DSIO_DSX: case D3DSIO_DSY:
				nParam = 2; break;
			case D3DSIO_ADD: case D3DSIO_SUB: case D3DSIO_MUL: case D3DSIO_DP3: case D3DSIO_DP4:
			case D3DSIO_MIN: case D3DSIO_MAX: case D3DSIO_SLT: case D3DSIO_SGE: case D3DSIO_DST:
			case D3DSIO_M4x4: case D3DSIO_M4x3: case D3DSIO_M3x4: case D3DSIO_M3x3: case D3DSIO_M3x2:
			case D3DSIO_POW: case D3DSIO_CRS: case D3DSIO_TEXLDL:
				nParam = 3; break;
			case D3DSIO_TEX:
				nParam = (isPs && out.minorVer <= 3) ? 1u : ((isPs && out.minorVer == 4) ? 2u : 3u);
				break;
			case D3DSIO_TEXCOORD:
				nParam = (isPs && out.minorVer <= 3) ? 1u : 2u;
				break;
			case D3DSIO_MAD: case D3DSIO_LRP: case D3DSIO_SGN: case D3DSIO_SINCOS:
			case D3DSIO_DP2ADD: case D3DSIO_CMP: case D3DSIO_CND:
				nParam = 4; break;
			case D3DSIO_DEF: case D3DSIO_DEFI: case D3DSIO_TEXLDD:
				nParam = 5; break;
			default:
				nParam = 2; break;
			}
		}
		if (i + nParam > dwords)
			break;

		// Constant declarations
		if (op == D3DSIO_DEF && nParam >= 5) {
			D3D9InlineConst ic{};
			ic.regIndex = bc[i] & 0x7FFu;
			memcpy(ic.val, &bc[i + 1], 16);
			out.inlineConsts.push_back(ic);
			if (ic.regIndex + 1u > maxC) maxC = ic.regIndex + 1u;
			i += nParam;
			continue;
		}
		if (op == D3DSIO_DEFI && nParam >= 5) {
			const uint32_t rIdx = bc[i] & 15u;
			memcpy(intConsts[rIdx], &bc[i + 1], 16);
			intConstUsed[rIdx] = intConstDefined[rIdx] = true;
			i += nParam;
			continue;
		}
		if (op == D3DSIO_DEFB && nParam >= 2) {
			const uint32_t bIdx = bc[i] & 15u;
			out.defBoolMask |= (1u << bIdx);
			if (bc[i + 1] != 0u) out.defBoolVal |= (1u << bIdx);
			i += nParam;
			continue;
		}

		// Semantic / sampler declarations
		if (op == D3DSIO_DCL && nParam >= 2) {
			const DWORD usageTok = bc[i];
			const DWORD regTok   = bc[i + 1];
			const uint32_t rt    = RegType(regTok);
			const uint32_t rIdx  = regTok & 0x7FFu;
			const uint8_t  u     = static_cast<uint8_t>(usageTok & 0x1Fu);
			const uint8_t  ui    = static_cast<uint8_t>((usageTok >> 16) & 0xFu);

			if (!isPs && rt == D3DSPR_INPUT && rIdx < 16u) {
				D3D9VsInputDecl d{};
				d.vReg       = static_cast<uint8_t>(rIdx);
				d.usage      = u;
				d.usageIndex = ui;
				out.vsInputs.push_back(d);
			} else if (!isPs && out.majorVer >= 3u && rt == D3DSPR_OUTPUT && rIdx < 16u) {
				if (u == D3DDECLUSAGE_POSITION) {
					if (ui == 0u) vsOutputMap[rIdx] = "oPos";
					else { vsOutputMap[rIdx] = "o.tex8"; vsTexMask |= (1u << 8u); }
				} else if (u == D3DDECLUSAGE_COLOR) {
					vsOutputMap[rIdx] = (ui == 0u) ? "o.col0" : "o.col1";
				} else if (u == D3DDECLUSAGE_TEXCOORD) {
					const uint32_t ti = (ui < 10u) ? ui : 9u;
					char tb[24]; _snprintf_s(tb, sizeof(tb), _TRUNCATE, "o.tex%u", ti);
					vsOutputMap[rIdx] = tb; vsTexMask |= (1u << ti);
				} else if (u == D3DDECLUSAGE_NORMAL)   { vsOutputMap[rIdx] = "o.tex9"; vsTexMask |= (1u << 9u); }
				else if (u == D3DDECLUSAGE_TANGENT)    { vsOutputMap[rIdx] = "o.tex7"; vsTexMask |= (1u << 7u); }
				else if (u == D3DDECLUSAGE_BINORMAL)   { vsOutputMap[rIdx] = "o.tex6"; vsTexMask |= (1u << 6u); }
				else if (u == D3DDECLUSAGE_FOG)        { vsOutputMap[rIdx] = "o.fog"; vsOutputScalar[rIdx] = true; }
				else if (u == D3DDECLUSAGE_PSIZE)      { vsOutputMap[rIdx] = "oPts"; }
			} else if (isPs && out.majorVer >= 3u && rt == D3DSPR_INPUT && rIdx < 16u) {
				if (u == D3DDECLUSAGE_COLOR) {
					psInputMap[rIdx] = (ui == 0u) ? "inp.col0" : "inp.col1";
				} else if (u == D3DDECLUSAGE_TEXCOORD) {
					char tb[24]; _snprintf_s(tb, sizeof(tb), _TRUNCATE, "inp.tex%u", (ui < 10u) ? ui : 9u);
					psInputMap[rIdx] = tb;
				} else if (u == D3DDECLUSAGE_FOG)      { psInputMap[rIdx] = "float4(inp.fog, inp.fog, inp.fog, 1.0f)"; }
				else if (u == D3DDECLUSAGE_POSITION)   { psInputMap[rIdx] = (ui == 0u) ? "inp.pos" : "inp.tex8"; }
				else if (u == D3DDECLUSAGE_NORMAL)     { psInputMap[rIdx] = "inp.tex9"; }
				else if (u == D3DDECLUSAGE_TANGENT)    { psInputMap[rIdx] = "inp.tex7"; }
				else if (u == D3DDECLUSAGE_BINORMAL)   { psInputMap[rIdx] = "inp.tex6"; }
			} else if (rt == D3DSPR_SAMPLER && (isPs || out.majorVer >= 3u)) {
				const uint32_t sIdx = rIdx;
				if (sIdx >= static_cast<uint32_t>(isPs ? kPixelSamplerCount : kVertexSamplerCount)) return false;
				out.samplerMask |= (1u << sIdx);
				const uint32_t texType = (usageTok >> D3DSP_TEXTURETYPE_SHIFT) & 0xFu;
				if (texType == 3u) // D3DSTT_CUBE
					samplerIsCube[sIdx] = true;
			}
			i += nParam;
			continue;
		}

		// Flow-control instructions (no destination operand)
		if (op == D3DSIO_REP && nParam >= 1) {
			const uint32_t iIdx = bc[i] & 15u;
			intConstUsed[iIdx] = true;
			char lb[112];
			const int32_t cnt = intConsts[iIdx][0];
			if (!intConstDefined[iIdx]) {
				// [unroll] cannot take a runtime count, so these loops never use MC_REP_ATTR.
				out.usesIntConst = true;
				_snprintf_s(lb, sizeof(lb), _TRUNCATE, "\t[loop] for (int _rep%u = 0; _rep%u < clamp(i%u.x, 0, 255); ++_rep%u) {\n",
				            repCounter, repCounter, iIdx, repCounter);
			} else if (cnt > 0 && cnt <= 2) {
				_snprintf_s(lb, sizeof(lb), _TRUNCATE, "\t[unroll] for (int _rep%u = 0; _rep%u < %d; ++_rep%u) {\n",
				            repCounter, repCounter, cnt, repCounter);
			} else if (cnt > 2 && cnt <= 64) {
				hasRepLoop = true;
				_snprintf_s(lb, sizeof(lb), _TRUNCATE, "\tMC_REP_ATTR for (int _rep%u = 0; _rep%u < %d; ++_rep%u) {\n",
				            repCounter, repCounter, cnt, repCounter);
			} else {
				hasRepLoop = true;
				_snprintf_s(lb, sizeof(lb), _TRUNCATE, "\tMC_REP_ATTR for (int _rep%u = 0; _rep%u < i%u.x; ++_rep%u) {\n",
				            repCounter, repCounter, iIdx, repCounter);
			}
			++repCounter;
			++repDepth;
			body += lb;
			i += nParam;
			continue;
		}
		if (op == D3DSIO_LOOP && nParam >= 2) {
			// The register holds count, start and step.
			const uint32_t iIdx = bc[i + 1] & 15u;
			const int32_t *ic = intConsts[iIdx];
			const int32_t cnt = (std::clamp)(ic[0], 0, 255);
			intConstUsed[iIdx] = true;
			char lb[192];
			if (!intConstDefined[iIdx]) {
				out.usesIntConst = true;
				_snprintf_s(lb, sizeof(lb), _TRUNCATE, "\t[loop] for (int _rep%u = 0; _rep%u < clamp(i%u.x, 0, 255); ++_rep%u) { const int _aL = i%u.y + _rep%u * i%u.z;\n",
				            repCounter, repCounter, iIdx, repCounter, iIdx, repCounter, iIdx);
			} else {
				hasRepLoop = true;
				_snprintf_s(lb, sizeof(lb), _TRUNCATE, "\tMC_REP_ATTR for (int _rep%u = 0; _rep%u < %d; ++_rep%u) { const int _aL = %d + _rep%u * %d;\n",
				            repCounter, repCounter, cnt, repCounter, ic[1], repCounter, ic[2]);
			}
			++repCounter;
			++repDepth;
			body += lb;
			i += nParam;
			continue;
		}
		if (op == D3DSIO_ENDREP || op == D3DSIO_ENDLOOP || op == D3DSIO_ENDIF) {
			if (op != D3DSIO_ENDIF && repDepth > 0) --repDepth;
			body += "\t}\n";
			i += nParam;
			continue;
		}
		if (op == D3DSIO_ELSE) {
			body += "\t} else {\n";
			i += nParam;
			continue;
		}
		if (op == D3DSIO_BREAK) {
			body += "\tbreak;\n";
			i += nParam;
			continue;
		}
		if (op == D3DSIO_IF && nParam >= 1) {
			const uint32_t bIdx = bc[i] & 15u;
			const bool neg = (((bc[i] >> 24) & 0xFu) == 13u); // D3DSPSM_NOT
			out.usesBoolConst = true;
			char ib[64];
			_snprintf_s(ib, sizeof(ib), _TRUNCATE, "\tif ((%s & %uu) %s 0u) {\n",
			            isPs ? "psMeta.x" : "vsMeta.y", (1u << bIdx), neg ? "==" : "!=");
			body += ib;
			i += nParam;
			continue;
		}
		if ((op == D3DSIO_IFC || op == D3DSIO_BREAKC) && nParam >= 2) {
			size_t cur = i;
			const size_t end = i + nParam;
			std::string cmpSrc[2];
			for (int k = 0; k < 2 && cur < end; ++k) {
				const DWORD st = bc[cur++];
				bool hasRel = false;
				DWORD relTok = 0;
				if ((st & (1u << 13)) && cur < end) { hasRel = true; relTok = bc[cur++]; }
				cmpSrc[k] = FormatSrc(st, isPs, hasRel, relTok, out.usesRelativeConst, maxC, usesVFace, psInputMask, psTexRegMask);
			}
			const char *cop = CmpOpStr((tok >> 16) & 7u);
			if (op == D3DSIO_IFC)
				body += "\tif ((" + cmpSrc[0] + ").x " + cop + " (" + cmpSrc[1] + ").x) {\n";
			else
				body += "\tif ((" + cmpSrc[0] + ").x " + cop + " (" + cmpSrc[1] + ").x) break;\n";
			i = end;
			continue;
		}

		// Legacy PS 1.x / clip instructions
		if (op == D3DSIO_TEXKILL && isPs && nParam >= 1) {
			psUsesTexkill = true;
			bool sc = false;
			const std::string t = FormatDstBase(bc[i], true, out.majorVer, vsOutputMap, vsOutputScalar, sc,
			                                    psTexRegMask, vsWroteCol1, vsWroteFog, vsTexMask, psWroteDepth);
			body += "\tclip((" + t + ").xyz);\n";
			i += nParam;
			continue;
		}
		if (op == D3DSIO_TEX && isPs && out.majorVer == 1 && out.minorVer <= 3 && nParam == 1) {
			const uint32_t tIdx = bc[i] & 7u;
			out.samplerMask |= (1u << tIdx);
			psTexRegMask    |= (1u << tIdx);
			char tb[128];
			_snprintf_s(tb, sizeof(tb), _TRUNCATE, "\tt%u = _mcTexFix(g_tex%u.Sample(g_smp%u, t%u.xy), %uu);\n", tIdx, tIdx, tIdx, tIdx, 1u << tIdx);
			body += tb;
			i += nParam;
			continue;
		}
		if (op == D3DSIO_TEXCOORD && isPs && out.majorVer == 1 && out.minorVer <= 3 && nParam == 1) {
			psTexRegMask |= (1u << (bc[i] & 7u));
			i += nParam;
			continue;
		}

		// Parse destination + sources (handling relative address token on dst/src; vs_1_1 uses implicit a0.x with no extra token).
		if (nParam < 2) { i += nParam; continue; }
		size_t cur = i;
		const size_t end = i + nParam;
		const DWORD dstTok = bc[cur++];
		if (out.majorVer >= 2u && (dstTok & (1u << 13)) && cur < end) ++cur; // skip SM2+ dst relative address token if present
		const bool sat = ((dstTok >> 20) & 1u) != 0;
		bool isScalarDst = false;
		const std::string baseDst = FormatDstBase(dstTok, isPs, out.majorVer, vsOutputMap, vsOutputScalar, isScalarDst,
		                                          psTexRegMask, vsWroteCol1, vsWroteFog, vsTexMask, psWroteDepth);
		std::string wm            = isScalarDst ? std::string(".x") : WriteMaskStr(dstTok);
		const std::string dst     = isScalarDst ? baseDst : (baseDst + wm);
		const int mc              = isScalarDst ? 1 : MaskCount(dstTok);

		std::string src[4];
		DWORD srcToks[4]   = {};
		bool  srcHasRel[4] = {};
		DWORD srcRelTok[4] = {};
		int nSrc = 0;
		while (cur < end && nSrc < 4) {
			const DWORD st = bc[cur++];
			bool hasRel = false;
			DWORD relTok = 0;
			if (st & (1u << 13)) {
				hasRel = true;
				if (out.majorVer >= 2u && cur < end)
					relTok = bc[cur++];
				// SM 1.x (vs_1_1) encodes relative addressing inline via bit 13 with implicit a0.x and NO extra token.
			}
			srcToks[nSrc]   = st;
			srcHasRel[nSrc] = hasRel;
			srcRelTok[nSrc] = relTok;
			src[nSrc] = FormatSrc(st, isPs, hasRel, relTok, out.usesRelativeConst, maxC, usesVFace, psInputMask, psTexRegMask);
			++nSrc;
		}
		i = end;

		// In SM3 the sampler swizzle selects channels after lookup and before the destination mask.
		if (out.majorVer >= 3u && nSrc >= 2 &&
		    (op == D3DSIO_TEX || op == D3DSIO_TEXLDL || op == D3DSIO_TEXLDD))
			wm = SwizzleStr(srcToks[1]) + wm;

		// Matrix multiply instructions (RW vs_1_1 skinning uses m4x3/m4x4/m3x3).
		if ((op == D3DSIO_M4x4 || op == D3DSIO_M4x3 || op == D3DSIO_M3x4 || op == D3DSIO_M3x3 || op == D3DSIO_M3x2) && nSrc >= 2) {
			const int rows = (op == D3DSIO_M4x4 || op == D3DSIO_M3x4) ? 4 : ((op == D3DSIO_M3x2) ? 2 : 3);
			const bool is3 = (op == D3DSIO_M3x4 || op == D3DSIO_M3x3 || op == D3DSIO_M3x2);
			static const char kComp[4] = { 'x', 'y', 'z', 'w' };
			for (int r = 0; r < rows; ++r) {
				const DWORD rowTok = (srcToks[1] & ~0x7FFu) | ((srcToks[1] + static_cast<DWORD>(r)) & 0x7FFu);
				const std::string rowSrc = FormatSrc(rowTok, isPs, srcHasRel[1], srcRelTok[1],
				                                     out.usesRelativeConst, maxC, usesVFace, psInputMask, psTexRegMask);
				std::string dotExpr = is3
					? ("dot((" + src[0] + ").xyz, (" + rowSrc + ").xyz)")
					: ("dot(" + src[0] + ", " + rowSrc + ")");
				if (sat) dotExpr = "saturate(" + dotExpr + ")";
				body += "\t" + baseDst + "." + kComp[r] + " = " + dotExpr + ";\n";
			}
			continue;
		}

		std::string expr;
		if (op == D3DSIO_MOV)
			expr = (!isPs && RegType(dstTok) == D3DSPR_ADDR) ? ("floor(" + src[0] + ")" + wm) : ("(" + src[0] + ")" + wm);
		else if (op == D3DSIO_ADD) expr = "(" + src[0] + " + " + src[1] + ")" + wm;
		else if (op == D3DSIO_SUB) expr = "(" + src[0] + " - " + src[1] + ")" + wm;
		else if (op == D3DSIO_MAD) expr = "(" + src[0] + " * " + src[1] + " + " + src[2] + ")" + wm;
		else if (op == D3DSIO_MUL) expr = "(" + src[0] + " * " + src[1] + ")" + wm;
		else if (op == D3DSIO_RCP) expr = "(abs((" + src[0] + ").x) > 1e-20f ? rcp((" + src[0] + ").x) : 0.0f)";
		else if (op == D3DSIO_RSQ) expr = "rsqrt(max(abs((" + src[0] + ").x), 1e-12f))";
		else if (op == D3DSIO_DP3) expr = "dot((" + src[0] + ").xyz, (" + src[1] + ").xyz)";
		else if (op == D3DSIO_DP4) expr = "dot(" + src[0] + ", " + src[1] + ")";
		else if (op == D3DSIO_MIN) expr = "min(" + src[0] + ", " + src[1] + ")" + wm;
		else if (op == D3DSIO_MAX) expr = "max(" + src[0] + ", " + src[1] + ")" + wm;
		else if (op == D3DSIO_SLT) expr = "float4(" + src[0] + " < " + src[1] + ")" + wm;
		else if (op == D3DSIO_SGE) expr = "float4(" + src[0] + " >= " + src[1] + ")" + wm;
		else if (op == D3DSIO_EXP || op == D3DSIO_EXPP) expr = "exp2((" + src[0] + ").x)";
		else if (op == D3DSIO_LOG || op == D3DSIO_LOGP) expr = "log2(max(abs((" + src[0] + ").x), 1e-12f))";
		else if (op == D3DSIO_LIT) expr = "lit((" + src[0] + ").x, (" + src[0] + ").y, (" + src[0] + ").w)" + wm;
		else if (op == D3DSIO_LRP) expr = "lerp(" + src[2] + ", " + src[1] + ", " + src[0] + ")" + wm;
		else if (op == D3DSIO_FRC) expr = "frac(" + src[0] + ")" + wm;
		else if (op == D3DSIO_POW) expr = "pow(max(abs((" + src[0] + ").x), 1e-12f), (" + src[1] + ").x)";
		else if (op == D3DSIO_CRS) expr = "float4(cross((" + src[0] + ").xyz, (" + src[1] + ").xyz), 0.0f)" + wm;
		else if (op == D3DSIO_ABS) expr = "abs(" + src[0] + ")" + wm;
		else if (op == D3DSIO_NRM) expr = "((" + src[0] + ") * rsqrt(max(dot((" + src[0] + ").xyz, (" + src[0] + ").xyz), 1e-20f)))" + wm;
		else if (op == D3DSIO_SINCOS) expr = "float4(cos((" + src[0] + ").x), sin((" + src[0] + ").x), 0.0f, 1.0f)" + wm;
		else if (op == D3DSIO_CMP && nSrc >= 3) expr = "((" + src[0] + " >= 0.0f) ? (" + src[1] + ") : (" + src[2] + "))" + wm;
		else if (op == D3DSIO_CND && nSrc >= 3) expr = "((" + src[0] + " > 0.5f) ? (" + src[1] + ") : (" + src[2] + "))" + wm;
		else if (op == D3DSIO_DST && nSrc >= 2) expr = "float4(1.0f, (" + src[0] + ").y * (" + src[1] + ").y, (" + src[0] + ").z, (" + src[1] + ").w)" + wm;
		else if (op == D3DSIO_SGN && nSrc >= 1) expr = "float4(sign(" + src[0] + "))" + wm;
		else if (op == D3DSIO_DP2ADD && nSrc >= 3) expr = "(dot((" + src[0] + ").xy, (" + src[1] + ").xy) + (" + src[2] + ").x)";
		else if (op == D3DSIO_DSX && isPs) { if (repDepth > 0) repNeedsUnroll = true; expr = "ddx(" + src[0] + ")" + wm; }
		else if (op == D3DSIO_DSY && isPs) { if (repDepth > 0) repNeedsUnroll = true; expr = "ddy(" + src[0] + ")" + wm; }
		else if (op == D3DSIO_MOVA) expr = "round(" + src[0] + ")" + wm;
		else if (op == D3DSIO_TEX && isPs) {
			if (repDepth > 0) repNeedsUnroll = true;
			const uint32_t sIdx = (nSrc >= 2) ? (srcToks[1] & D3DSP_REGNUM_MASK) : (dstTok & 7u);
			if (sIdx >= kPixelSamplerCount) return false;
			out.samplerMask |= (1u << sIdx);
			const uint32_t texMod = (tok >> 16) & 0xFFu;
			char tb[256];
			if (samplerIsCube[sIdx]) {
				_snprintf_s(tb, sizeof(tb), _TRUNCATE, "g_tex%u.Sample(g_smp%u, (%s).xyz)%s",
				            sIdx, sIdx, src[0].c_str(), wm.c_str());
			} else if (texMod == 1u) { // D3DSI_TEXLD_PROJECT
				_snprintf_s(tb, sizeof(tb), _TRUNCATE, "_mcTexFix(g_tex%u.Sample(g_smp%u, (%s).xy / max((%s).w, 1e-6f)), %uu)%s",
				            sIdx, sIdx, src[0].c_str(), src[0].c_str(), 1u << sIdx, wm.c_str());
			} else if (texMod == 2u) { // D3DSI_TEXLD_BIAS
				_snprintf_s(tb, sizeof(tb), _TRUNCATE, "_mcTexFix(g_tex%u.SampleBias(g_smp%u, (%s).xy, (%s).w), %uu)%s",
				            sIdx, sIdx, src[0].c_str(), src[0].c_str(), 1u << sIdx, wm.c_str());
			} else {
				_snprintf_s(tb, sizeof(tb), _TRUNCATE, "_mcTexFix(g_tex%u.Sample(g_smp%u, (%s).xy), %uu)%s",
				            sIdx, sIdx, src[0].c_str(), 1u << sIdx, wm.c_str());
			}
			expr = tb;
		} else if (op == D3DSIO_TEXLDL && (isPs || out.majorVer >= 3u) && nSrc >= 2) {
			const uint32_t sIdx = srcToks[1] & D3DSP_REGNUM_MASK;
			if (sIdx >= static_cast<uint32_t>(isPs ? kPixelSamplerCount : kVertexSamplerCount)) return false;
			out.samplerMask |= (1u << sIdx);
			char tb[300];
			if (samplerIsCube[sIdx])
				_snprintf_s(tb, sizeof(tb), _TRUNCATE, "g_tex%u.SampleLevel(g_smp%u, (%s).xyz, (%s).w)%s", sIdx, sIdx, src[0].c_str(), src[0].c_str(), wm.c_str());
			else if (!isPs)
				_snprintf_s(tb, sizeof(tb), _TRUNCATE, "g_tex%u.SampleLevel(g_smp%u, (%s).xy, (%s).w)%s", sIdx, sIdx, src[0].c_str(), src[0].c_str(), wm.c_str());
			else
				_snprintf_s(tb, sizeof(tb), _TRUNCATE, "_mcTexFix(g_tex%u.SampleLevel(g_smp%u, (%s).xy, (%s).w), %uu)%s", sIdx, sIdx, src[0].c_str(), src[0].c_str(), 1u << sIdx, wm.c_str());
			expr = tb;
		} else if (op == D3DSIO_TEXLDD && isPs && nSrc >= 4) {
			const uint32_t sIdx = srcToks[1] & D3DSP_REGNUM_MASK;
			if (sIdx >= kPixelSamplerCount) return false;
			out.samplerMask |= (1u << sIdx);
			char tb[360];
			if (samplerIsCube[sIdx])
				_snprintf_s(tb, sizeof(tb), _TRUNCATE, "g_tex%u.SampleGrad(g_smp%u, (%s).xyz, (%s).xyz, (%s).xyz)%s", sIdx, sIdx, src[0].c_str(), src[2].c_str(), src[3].c_str(), wm.c_str());
			else
				_snprintf_s(tb, sizeof(tb), _TRUNCATE, "_mcTexFix(g_tex%u.SampleGrad(g_smp%u, (%s).xy, (%s).xy, (%s).xy), %uu)%s", sIdx, sIdx, src[0].c_str(), src[2].c_str(), src[3].c_str(), 1u << sIdx, wm.c_str());
			expr = tb;
		} else if (op == D3DSIO_TEXCOORD && isPs && nSrc >= 1) {
			expr = "saturate(" + src[0] + ")" + wm;
		} else {
			LogWarn("ShaderTranspile(%s %u.%u): skipped unhandled op=0x%X",
			        isPs ? "ps" : "vs", out.majorVer, out.minorVer, op);
			continue;
		}

		// Scalar results assigned to multi-component dst broadcast cleanly via .xxxx
		if (op == D3DSIO_RCP || op == D3DSIO_RSQ || op == D3DSIO_DP3 || op == D3DSIO_DP4 ||
		    op == D3DSIO_EXP || op == D3DSIO_EXPP || op == D3DSIO_LOG || op == D3DSIO_LOGP ||
		    op == D3DSIO_POW || op == D3DSIO_DP2ADD) {
			if (mc > 1)
				expr = "(" + expr + ").xxxx" + wm;
		}
		// ps_1_x result scale (_x2, _x4, _x8, _d2, _d4, _d8) is a signed power of two applied before _sat.
		if (isPs && out.majorVer < 2u) {
			static constexpr const char *kScale[16] = { nullptr, "2.0f", "4.0f", "8.0f", nullptr, nullptr, nullptr, nullptr,
			                                            nullptr, nullptr, nullptr, nullptr, nullptr, "0.125f", "0.25f", "0.5f" };
			if (const char *scale = kScale[(dstTok & D3DSP_DSTSHIFT_MASK) >> D3DSP_DSTSHIFT_SHIFT])
				expr = "((" + expr + ") * " + scale + ")";
		}
		if (sat)
			expr = "saturate(" + expr + ")";
		body += "\t" + dst + " = " + expr + ";\n";
	}

	// Default vs_1_1 RW skinning input layout if no explicit DCL tokens were present.
	if (!isPs && out.vsInputs.empty()) {
		out.vsInputs = {
			{ 0, D3DDECLUSAGE_POSITION,     0 },
			{ 1, D3DDECLUSAGE_BLENDWEIGHT,  0 },
			{ 2, D3DDECLUSAGE_BLENDINDICES, 0 },
			{ 3, D3DDECLUSAGE_NORMAL,       0 },
			{ 4, D3DDECLUSAGE_COLOR,        0 },
			{ 5, D3DDECLUSAGE_TEXCOORD,     0 },
			{ 6, D3DDECLUSAGE_TEXCOORD,     1 },
		};
	}

	out.maxConstF = out.usesRelativeConst ? 256u : ((maxC + 15u) & ~15u);
	if (out.maxConstF == 0) out.maxConstF = 16u;
	if (out.maxConstF > 256u) out.maxConstF = 256u;

	// D3D11 VS->PS linkage is strictly POSITIONAL by register index (o0->v0, o1->v1, ...), NOT by semantic name!
	// Never omit interior fields (that shifts every later semantic to the wrong VS output register!).
	// Canonical prefix o0..o7 matches FFP VsOut in d3d11_shaders.cpp 1:1; only trailing unused slots may be trimmed.
	int maxSlot = isPs ? 0 : 7; // VS always emits full FFP prefix o0..o7 so Custom VS + FFP PS pairs cleanly.
	auto touchSlot = [&](int slot) { if (slot > maxSlot) maxSlot = slot; };
	out.wroteFog = vsWroteFog;
	if (vsWroteCol1) touchSlot(2);
	if (vsWroteFog)  touchSlot(7);
	const uint32_t texMask = isPs ? psTexRegMask : vsTexMask;
	for (uint32_t t = 0; t < 10u; ++t) {
		if ((texMask & (1u << t)) == 0u) continue;
		if (t < 4u)      touchSlot(3 + static_cast<int>(t));
		else             touchSlot(4 + static_cast<int>(t)); // tex4..tex9 -> slots 8..13 after fog(7)
	}
	if (isPs) {
		if (out.majorVer < 3u) touchSlot(7); // always pass VS o.fog for D3D9 vertex-fog mode (mode 4)
		for (int vi = 0; vi < 16; ++vi) {
			if ((psInputMask & (1u << vi)) == 0u) continue;
			const std::string &m = psInputMap[vi];
			if (m == "inp.col0")                         touchSlot(1);
			else if (m == "inp.col1")                    touchSlot(2);
			else if (m.find("inp.fog") != std::string::npos) touchSlot(7);
			else if (m.size() == 8 && m.compare(0, 7, "inp.tex") == 0 && m[7] >= '0' && m[7] <= '9') {
				const int ti = m[7] - '0';
				touchSlot((ti < 4) ? (3 + ti) : (4 + ti));
			}
		}
	}
	const bool needCol0 = (maxSlot >= 1);
	const bool needFog  = (maxSlot >= 7);

	std::string hlsl;
	hlsl.reserve(body.size() + 2560);
	hlsl += "struct VsToPs {\n\tfloat4 pos : SV_POSITION;\n";
	if (maxSlot >= 1)  hlsl += "\tfloat4 col0 : COLOR0;\n";
	if (maxSlot >= 2)  hlsl += "\tfloat4 col1 : COLOR1;\n";
	if (maxSlot >= 3)  hlsl += "\tfloat4 tex0 : TEXCOORD0;\n";
	if (maxSlot >= 4)  hlsl += "\tfloat4 tex1 : TEXCOORD1;\n";
	if (maxSlot >= 5)  hlsl += "\tfloat4 tex2 : TEXCOORD2;\n";
	if (maxSlot >= 6)  hlsl += "\tfloat4 tex3 : TEXCOORD3;\n";
	if (maxSlot >= 7)  hlsl += "\tfloat fog : TEXCOORD8;\n";
	if (maxSlot >= 8)  hlsl += "\tfloat4 tex4 : TEXCOORD4;\n";
	if (maxSlot >= 9)  hlsl += "\tfloat4 tex5 : TEXCOORD5;\n";
	if (maxSlot >= 10) hlsl += "\tfloat4 tex6 : TEXCOORD6;\n";
	if (maxSlot >= 11) hlsl += "\tfloat4 tex7 : TEXCOORD7;\n";
	if (maxSlot >= 12) hlsl += "\tfloat4 tex8 : TEXCOORD9;\n";
	if (maxSlot >= 13) hlsl += "\tfloat4 tex9 : TEXCOORD10;\n";
	hlsl += "};\n";
	{
		char cbLine[128];
		_snprintf_s(cbLine, sizeof(cbLine), _TRUNCATE, "cbuffer D3D9ConstF : register(b0) { float4 c[%u]; };\n", out.maxConstF);
		hlsl += cbLine;
	}
	if (out.usesIntConst)
		hlsl += "cbuffer D3D9ConstI : register(b6) { int4 _mcConstI[16]; };\n";
	if (!isPs)
		hlsl += "cbuffer D3D9VsMeta : register(b1) { uint4 vsMeta; };\n"
		        "cbuffer D3D9VsReproj : register(b3) { float4 reprojRow[4]; float4 reprojFlags; };\n";
	else {
		hlsl += "cbuffer D3D9PsMeta : register(b1) { uint4 psMeta; };\n";
		if (out.majorVer < 3u)
			hlsl += "cbuffer D3D9PsFog : register(b3) { float4 psFogColor; float4 psFogParams; };\n";
	}

	for (int s = 0; s < (isPs ? kPixelSamplerCount : kVertexSamplerCount); ++s) {
		if ((out.samplerMask & (1u << s)) == 0u) continue;
		char tline[96];
		_snprintf_s(tline, sizeof(tline), _TRUNCATE, "%s g_tex%d:register(t%d); SamplerState g_smp%d:register(s%d);\n",
		            samplerIsCube[s] ? "TextureCube" : "Texture2D", s, isPs ? s : kVertexSrvBase + s, s, s);
		hlsl += tline;
	}

	if (!isPs) {
		hlsl += "struct VsIn {\n";
		for (const auto &d : out.vsInputs) {
			char line[96];
			_snprintf_s(line, sizeof(line), _TRUNCATE, "\tfloat4 v%u : %s%u;\n",
			            d.vReg, UsageSemantic(d.usage), d.usageIndex);
			hlsl += line;
		}
		hlsl += "};\nVsToPs main(VsIn inp) {\n\tVsToPs o = (VsToPs)0; o.col0 = 1;";
		if (needFog) hlsl += " o.fog = 1;";
		hlsl += "\n"
		        "\tfloat4 r0=0,r1=0,r2=0,r3=0,r4=0,r5=0,r6=0,r7=0,r8=0,r9=0,r10=0,r11=0,r12=0,r13=0,r14=0,r15=0;\n"
		        "\tfloat4 r16=0,r17=0,r18=0,r19=0,r20=0,r21=0,r22=0,r23=0,r24=0,r25=0,r26=0,r27=0,r28=0,r29=0,r30=0,r31=0;\n"
		        "\tfloat4 a0=0,oPos=float4(0,0,0,1),oPts=0;\n";
		for (int ii = 0; ii < 16; ++ii) {
			if (!intConstUsed[ii]) continue;
			char iline[96];
			if (!intConstDefined[ii]) _snprintf_s(iline, sizeof(iline), _TRUNCATE, "\tint4 i%d = _mcConstI[%d];\n", ii, ii);
			else _snprintf_s(iline, sizeof(iline), _TRUNCATE, "\tint4 i%d = int4(%d,%d,%d,%d);\n",
			            ii, intConsts[ii][0], intConsts[ii][1], intConsts[ii][2], intConsts[ii][3]);
			hlsl += iline;
		}
		for (const auto &d : out.vsInputs) {
			char line[192];
			_snprintf_s(line, sizeof(line), _TRUNCATE,
			            "\tfloat4 v%u = (vsMeta.x & %uu) ? round(inp.v%u * 255.0f) : ((vsMeta.x & %uu) ? round(inp.v%u * 32767.0f) : inp.v%u);\n",
			            d.vReg, (1u << d.vReg), d.vReg, (1u << (16u + d.vReg)), d.vReg, d.vReg);
			hlsl += line;
		}
		hlsl += body;
		if (out.majorVer < 3u) hlsl += vsWroteCol1 ? "\to.col0 = saturate(o.col0); o.col1 = saturate(o.col1);\n" : "\to.col0 = saturate(o.col0);\n";
		hlsl += "\tif (reprojFlags.x > 0.5f) oPos = float4(dot(oPos, reprojRow[0]), dot(oPos, reprojRow[1]), dot(oPos, reprojRow[2]), dot(oPos, reprojRow[3]));\n"
		        "\toPos.xy += asfloat(vsMeta.zw) * oPos.w;\n"
		        "\to.pos = float4(oPos.x, oPos.y, oPos.w - oPos.z, oPos.w);\n\treturn o;\n}\n";
	} else {
		if (out.samplerMask != 0u)
			hlsl += "cbuffer D3D9PsTexLight : register(b4) { float4 psTexLight; };\n"
			        "float4 _mcTexFix(float4 v, uint b) {\n"
			        "\tif (b == 1u && psTexLight.x > 0.5f) v.rgb = v.rgb <= 0.0031308f ? v.rgb * 12.92f : 1.055f * pow(abs(v.rgb), 1.0f / 2.4f) - 0.055f;\n"
			        "\tif ((psMeta.w & b) == 0u) return v; float z = 1.0f - v.x; return float4(z, z, z, 1.0f); }\n";
		std::string psBody; psBody.reserve(body.size() + 1024);
		psBody += "float4 main(VsToPs inp"; if (usesVFace) psBody += ", bool isFrontFace : SV_IsFrontFace"; if (psWroteDepth) psBody += ", out float _mcDepth : SV_Depth"; psBody += ") : SV_TARGET {\n";
		psBody += "\tfloat4 r0=0,r1=0,r2=0,r3=0,r4=0,r5=0,r6=0,r7=0,r8=0,r9=0,r10=0,r11=0,r12=0,r13=0,r14=0,r15=0;\n"
		          "\tfloat4 r16=0,r17=0,r18=0,r19=0,r20=0,r21=0,r22=0,r23=0,r24=0,r25=0,r26=0,r27=0,r28=0,r29=0,r30=0,r31=0;\n";
		psBody += needCol0 ? ((out.majorVer < 3u) ? "\tfloat4 oColor=saturate(inp.col0), oColorExtra=0;\n" : "\tfloat4 oColor=inp.col0, oColorExtra=0;\n") : "\tfloat4 oColor=float4(1,1,1,1), oColorExtra=0;\n";
		if (psWroteDepth) psBody += "\tfloat oDepth = 0.0f;\n";
		for (int ii = 0; ii < 16; ++ii) {
			if (!intConstUsed[ii]) continue;
			char iline[96];
			if (!intConstDefined[ii]) _snprintf_s(iline, sizeof(iline), _TRUNCATE, "\tint4 i%d = _mcConstI[%d];\n", ii, ii);
			else _snprintf_s(iline, sizeof(iline), _TRUNCATE, "\tint4 i%d = int4(%d,%d,%d,%d);\n",
			            ii, intConsts[ii][0], intConsts[ii][1], intConsts[ii][2], intConsts[ii][3]);
			psBody += iline;
		}
		for (int vi = 0; vi < 16; ++vi) {
			if ((psInputMask & (1u << vi)) == 0u) continue;
			const bool satCol = (out.majorVer < 3u) && (psInputMap[vi] == "inp.col0" || psInputMap[vi] == "inp.col1");
			char vline[112];
			_snprintf_s(vline, sizeof(vline), _TRUNCATE, satCol ? "\tfloat4 vCol%d = saturate(%s);\n" : "\tfloat4 vCol%d = %s;\n", vi, psInputMap[vi].c_str());
			psBody += vline;
		}
		for (uint32_t ti = 0; ti < 8u; ++ti) {
			if ((psTexRegMask & (1u << ti)) == 0u) continue;
			char tline[64];
			_snprintf_s(tline, sizeof(tline), _TRUNCATE, "\tfloat4 t%u = inp.tex%u;\n", ti, ti);
			psBody += tline;
		}
		psBody += body;
		psBody += (out.majorVer < 2) ? "\tfloat4 _mcOut = r0;\n" : "\tfloat4 _mcOut = oColor;\n";
		std::string fogEpi;
		if (out.majorVer < 3u)
			// The mode is uniform across a draw. Keep exponentials out of the linear and disabled paths.
			fogEpi = R"(
	[branch] if (psFogParams.w > 0.5f) {
		float _f;
		[branch] if (psFogParams.w > 3.5f) {
			_f = saturate(inp.fog);
		} else {
			float _d = abs(inp.pos.w);
			[branch] if (psFogParams.w < 1.5f) {
				_f = saturate((psFogParams.x - _d) * psFogParams.y);
			} else {
				float _e = _d * psFogParams.z;
				_f = exp(-((psFogParams.w < 2.5f) ? _e : (_e * _e)));
			}
		}
		_mcOut.rgb = lerp(psFogColor.rgb, _mcOut.rgb, _f);
	}
)";
		const std::string depthEpi = psWroteDepth ? "\t_mcDepth = saturate(1.0f - oDepth);\n" : std::string();
		std::string hlslNoAt = hlsl;
		if (!psUsesTexkill && !psWroteDepth) hlslNoAt += "[earlydepthstencil]\n";
		hlslNoAt += psBody + fogEpi + depthEpi + "\treturn _mcOut;\n}\n";
		std::string hlslWithAt = hlsl + psBody +
			"\tuint _a = (uint)round(saturate(_mcOut.a) * 255.0f), _r = psMeta.z; bool _pass = true;\n"
			"\tif (psMeta.y == 5u) _pass = (_a > _r); else if (psMeta.y == 7u) _pass = (_a >= _r); else if (psMeta.y == 1u) _pass = false;\n"
			"\telse if (psMeta.y == 2u) _pass = (_a < _r); else if (psMeta.y == 3u) _pass = (_a == _r); else if (psMeta.y == 4u) _pass = (_a <= _r);\n"
			"\telse if (psMeta.y == 6u) _pass = (_a != _r); if (!_pass) discard;\n" + fogEpi + depthEpi + "\treturn _mcOut;\n}\n";

		// Transpiled D3D9 shaders use LEVEL1 (15-50ms vs 730-1200ms LEVEL3 hangs on SimThread)
		// and skip generic dxbc_cache_v1.bin since transpiled_v*.bin already caches them (saves up to 24 MB VA).
		constexpr UINT kTranspileOpt = D3DCOMPILE_OPTIMIZATION_LEVEL1;
		auto compileVariant = [&](const std::string &src, std::vector<uint8_t> &dxbc) -> bool {
			g_stallProgress.TouchSimBeat(GetTickCount64());
			bool ok = false;
			if (!hasRepLoop) {
				ok = CompileHlslWithOptions(src.data(), src.size(), "main", "ps_5_0", dxbc, false, kTranspileOpt, false);
			} else if (repNeedsUnroll) {
				std::string sUnroll = "#define MC_REP_ATTR [unroll]\n" + src;
				ok = CompileHlslWithOptions(sUnroll.data(), sUnroll.size(), "main", "ps_5_0", dxbc, false, kTranspileOpt, false);
			} else {
				std::string sLoop = "#define MC_REP_ATTR [loop]\n" + src;
				ok = CompileHlslWithOptions(sLoop.data(), sLoop.size(), "main", "ps_5_0", dxbc, true, kTranspileOpt, false);
				if (!ok) {
					g_stallProgress.TouchSimBeat(GetTickCount64());
					std::string sUnroll = "#define MC_REP_ATTR [unroll]\n" + src;
					ok = CompileHlslWithOptions(sUnroll.data(), sUnroll.size(), "main", "ps_5_0", dxbc, false, kTranspileOpt, false);
				}
			}
			g_stallProgress.TouchSimBeat(GetTickCount64());
			return ok;
		};

		struct AlphaCompile {
			const decltype(compileVariant) &compile;
			const std::string &hlsl;
			std::vector<uint8_t> &dxbc;
			bool started = false;
			bool ok = false;

			static void CALLBACK Run(PTP_CALLBACK_INSTANCE, void *context, PTP_WORK)
			{
				auto &job = *static_cast<AlphaCompile *>(context);
				job.started = true;
				job.ok = job.compile(job.hlsl, job.dxbc);
			}
		} alpha{compileVariant, hlslWithAt, out.dxbcAlphaTest};

		DWORD_PTR processMask = 0, systemMask = 0;
		const bool canOverlap = parallelPixelVariants &&
		                        GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask) &&
		                        (processMask & (processMask - 1u)) != 0u;
		PTP_WORK work = canOverlap ? CreateThreadpoolWork(AlphaCompile::Run, &alpha, nullptr) : nullptr;
		if (work) SubmitThreadpoolWork(work);
		const bool baseOk = compileVariant(hlslNoAt, out.dxbc);
		if (work) {
			// Work still queued after the base compile can run locally without waiting for a new worker.
			WaitForThreadpoolWorkCallbacks(work, TRUE);
			CloseThreadpoolWork(work);
		}
		if (!baseOk) return false;
		if (!alpha.started) AlphaCompile::Run(nullptr, &alpha, nullptr);
		if (!alpha.ok) out.dxbcAlphaTest.clear();

		StoreShaderCache(out);
		return CreateTranspiledShader(dev, out);
	}

	constexpr UINT kTranspileOpt = D3DCOMPILE_OPTIMIZATION_LEVEL1;
	g_stallProgress.TouchSimBeat(GetTickCount64());
	if (hasRepLoop) {
		std::string sLoop = "#define MC_REP_ATTR [loop]\n" + hlsl;
		if (!CompileHlslWithOptions(sLoop.data(), sLoop.size(), "main", "vs_5_0", out.dxbc, true, kTranspileOpt, false)) {
			g_stallProgress.TouchSimBeat(GetTickCount64());
			std::string sUnroll = "#define MC_REP_ATTR [unroll]\n" + hlsl;
			if (!CompileHlslWithOptions(sUnroll.data(), sUnroll.size(), "main", "vs_5_0", out.dxbc, false, kTranspileOpt, false)) {
				g_stallProgress.TouchSimBeat(GetTickCount64());
				return false;
			}
		}
	} else if (!CompileHlslWithOptions(hlsl.data(), hlsl.size(), "main", "vs_5_0", out.dxbc, false, kTranspileOpt, false)) {
		g_stallProgress.TouchSimBeat(GetTickCount64());
		return false;
	}
	g_stallProgress.TouchSimBeat(GetTickCount64());

	StoreShaderCache(out);
	return CreateTranspiledShader(dev, out);
}

} // namespace mc::gfx
