// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace mc::gfx {

// Pixels of a texture level whose CPU buffer was freed. They live in pagefile-backed sections, so a TDR
// can be recovered from without spending 32-bit address space on every texture.
struct TextureBackup {
	uint32_t chunk    = UINT32_MAX;
	uint32_t offset   = 0u;
	uint32_t capacity = 0u;
	uint32_t size     = 0u;

	bool Valid() const { return chunk != UINT32_MAX; }
};

// Enabled by TextureBackup=1, or by the first device loss of the session.
bool TextureBackupEnabled();
void EnableTextureBackupAfterLoss();

// The calls below may race for one backup: its fields are only touched under the storage lock.
// Replaces the previous contents. Returns false and leaves the backup empty when there is no room.
bool StoreTextureBackup(TextureBackup &backup, const void *data, size_t bytes);
bool LoadTextureBackup(const TextureBackup &backup, void *out, size_t bytes);
void FreeTextureBackup(TextureBackup &backup);

size_t TextureBackupReservedBytes();

} // namespace mc::gfx
