// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "core/samp_spectate_state.h"
#include <cstdio>

int main()
{
	if (mc::ClassifySampR3Spectating(mc::kSampR3EntryPoint, 0) != 0 ||
	    mc::ClassifySampR3Spectating(mc::kSampR3EntryPoint, 1) != 1 ||
	    mc::ClassifySampR3Spectating(mc::kSampR3EntryPoint, -1) != -1 ||
	    mc::ClassifySampR3Spectating(mc::kSampR3EntryPoint, 2) != -1 ||
	    mc::ClassifySampR3Spectating(0x31DF13u, 1) != -1) {
		std::fprintf(stderr, "samp_spectate_state: FAIL\n");
		return 1;
	}
	std::printf("samp_spectate_state: PASS\n");
	return 0;
}
