// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#pragma once

#include <stdint.h>

namespace mc {

constexpr uint32_t kSampR3EntryPoint = 0x0CC4D0u;
constexpr uint32_t kSampR3SpectatingOffset = 0x108u;

inline int ClassifySampR3Spectating(uint32_t entryPoint, int32_t value)
{
	if (entryPoint != kSampR3EntryPoint || (value != 0 && value != 1)) return -1;
	return value;
}

} // namespace mc
