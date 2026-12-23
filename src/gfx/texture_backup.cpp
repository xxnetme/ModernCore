// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "texture_backup.h"

#include "../core/config.h"
#include "../core/log.h"

#include <atomic>
#include <bit>
#include <string.h>
#include <vector>
#include <windows.h>

namespace mc::gfx {

namespace {

constexpr uint32_t kChunkBytes = 4u * 1024u * 1024u;
constexpr uint32_t kMaxChunks  = 192u; // 768 MB of commit
constexpr uint32_t kMinBlock   = 64u;
constexpr uint32_t kViews      = 3u;   // 12 MB of address space at most

struct View {
	uint32_t chunk = UINT32_MAX;
	uint8_t *data  = nullptr;
	uint32_t used  = 0u;
};

SRWLOCK                g_lock = SRWLOCK_INIT;
HANDLE                 g_chunks[kMaxChunks]{};
uint32_t               g_chunkCount = 0u;
uint32_t               g_chunkUsed  = kChunkBytes;
uint32_t               g_useCounter = 0u;
bool                   g_warned     = false;
View                   g_views[kViews];
std::vector<uint64_t>  g_free[32]; // by log2 of the block size
std::atomic<bool>      g_afterLoss{ false };
std::atomic<bool>      g_everStored{ false }; // Lets the common "nothing is saved" case skip the lock.

// Saving runs on the thread that frees the buffer, often the game thread, so its cost goes to the log.
struct StoreCost {
	uint32_t count = 0u, reportAt = 256u;
	uint64_t bytes = 0u;
	int64_t  ticks = 0, worst = 0;
} g_cost;

// Uploads come in bursts from one chunk, so a few cached views avoid mapping per texture.
uint8_t *MapChunkLocked(uint32_t chunk)
{
	View *oldest = &g_views[0];
	for (View &v : g_views) {
		if (v.chunk == chunk) {
			v.used = ++g_useCounter;
			return v.data;
		}
		if (v.used < oldest->used) oldest = &v;
	}
	if (oldest->data) UnmapViewOfFile(oldest->data);
	*oldest = {};
	auto *data = static_cast<uint8_t *>(MapViewOfFile(g_chunks[chunk], FILE_MAP_ALL_ACCESS, 0u, 0u, kChunkBytes));
	if (data) *oldest = { chunk, data, ++g_useCounter };
	return data;
}

bool AllocLocked(TextureBackup &out, uint32_t capacity)
{
	auto &freeBlocks = g_free[std::countr_zero(capacity)];
	if (!freeBlocks.empty()) {
		const uint64_t block = freeBlocks.back();
		freeBlocks.pop_back();
		out.chunk    = static_cast<uint32_t>(block >> 32);
		out.offset   = static_cast<uint32_t>(block);
		out.capacity = capacity;
		return true;
	}
	g_chunkUsed = (g_chunkUsed + capacity - 1u) & ~(capacity - 1u);
	if (g_chunkUsed + capacity > kChunkBytes) {
		const HANDLE section = g_chunkCount < kMaxChunks
			? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0u, kChunkBytes, nullptr) : nullptr;
		if (!section) {
			g_chunkUsed = kChunkBytes;
			return false;
		}
		g_chunks[g_chunkCount++] = section;
		g_chunkUsed = 0u;
	}
	out.chunk    = g_chunkCount - 1u;
	out.offset   = g_chunkUsed;
	out.capacity = capacity;
	g_chunkUsed += capacity;
	return true;
}

void FreeLocked(TextureBackup &backup)
{
	if (backup.Valid())
		g_free[std::countr_zero(backup.capacity)].push_back((static_cast<uint64_t>(backup.chunk) << 32) | backup.offset);
	backup = {};
}

} // namespace

bool TextureBackupEnabled()
{
	return g_cfg.textureBackup || g_afterLoss.load(std::memory_order_relaxed);
}

void EnableTextureBackupAfterLoss()
{
	g_afterLoss.store(true, std::memory_order_relaxed);
}

bool StoreTextureBackup(TextureBackup &backup, const void *data, size_t bytes)
{
	if (!data || bytes == 0u || bytes > kChunkBytes) {
		FreeTextureBackup(backup);
		return false;
	}
	LARGE_INTEGER start{}, end{};
	QueryPerformanceCounter(&start);
	const uint32_t size     = static_cast<uint32_t>(bytes);
	const uint32_t capacity = size <= kMinBlock ? kMinBlock : std::bit_ceil(size);
	AcquireSRWLockExclusive(&g_lock);
	g_everStored.store(true, std::memory_order_release);
	if (backup.capacity != capacity) FreeLocked(backup);
	bool ok = backup.Valid() || AllocLocked(backup, capacity);
	if (ok) {
		uint8_t *view = MapChunkLocked(backup.chunk);
		if (view) {
			memcpy(view + backup.offset, data, size);
			backup.size = size;
		} else {
			FreeLocked(backup);
			ok = false;
		}
	}
	const bool warn = !ok && !g_warned;
	if (warn) g_warned = true;
	const uint32_t chunks = g_chunkCount;
	QueryPerformanceCounter(&end);
	const int64_t ticks = end.QuadPart - start.QuadPart;
	++g_cost.count;
	g_cost.bytes += ok ? size : 0u;
	g_cost.ticks += ticks;
	if (ticks > g_cost.worst) g_cost.worst = ticks;
	const StoreCost cost = g_cost;
	const bool report = cost.count == cost.reportAt;
	if (report) g_cost.reportAt *= 4u;
	ReleaseSRWLockExclusive(&g_lock);
	if (report) {
		LARGE_INTEGER freq{};
		QueryPerformanceFrequency(&freq);
		const double ms = 1000.0 / static_cast<double>(freq.QuadPart);
		LogInfo("TextureBackup: saved %u levels, %.1f MB in %.2f ms, slowest %.3f ms", cost.count,
		        static_cast<double>(cost.bytes) / 1048576.0, static_cast<double>(cost.ticks) * ms,
		        static_cast<double>(cost.worst) * ms);
	}
	if (warn)
		LogWarn("TextureBackup: no room after %u MB, further textures are not saved", chunks * (kChunkBytes >> 20));
	return ok;
}

bool LoadTextureBackup(const TextureBackup &backup, void *out, size_t bytes)
{
	if (!out) return false;
	// Another thread may free this backup and hand its block to a new owner, so nothing is read before the lock.
	AcquireSRWLockExclusive(&g_lock);
	const uint8_t *view = backup.Valid() && backup.size == bytes ? MapChunkLocked(backup.chunk) : nullptr;
	if (view) memcpy(out, view + backup.offset, bytes);
	ReleaseSRWLockExclusive(&g_lock);
	return view != nullptr;
}

void FreeTextureBackup(TextureBackup &backup)
{
	if (!g_everStored.load(std::memory_order_acquire)) return;
	AcquireSRWLockExclusive(&g_lock);
	FreeLocked(backup);
	ReleaseSRWLockExclusive(&g_lock);
}

size_t TextureBackupReservedBytes()
{
	AcquireSRWLockShared(&g_lock);
	const size_t bytes = static_cast<size_t>(g_chunkCount) * kChunkBytes;
	ReleaseSRWLockShared(&g_lock);
	return bytes;
}

} // namespace mc::gfx
