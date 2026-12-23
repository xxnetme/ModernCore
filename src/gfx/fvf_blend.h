// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#pragma once

#include <d3d9.h>

namespace mc::gfx {

// The blend values after an XYZBn position: weights, then optionally one element with matrix indices.
inline void AppendFvfBlendElements(DWORD fvf, D3DVERTEXELEMENT9 *out, int &n, WORD &off)
{
	const DWORD pos = fvf & D3DFVF_POSITION_MASK;
	if (pos < D3DFVF_XYZB1 || pos > D3DFVF_XYZB5) return;
	const DWORD values     = (pos - D3DFVF_XYZB1) / 2u + 1u;
	const bool  hasIndices = pos == D3DFVF_XYZB5 || (fvf & (D3DFVF_LASTBETA_UBYTE4 | D3DFVF_LASTBETA_D3DCOLOR)) != 0;
	const DWORD weights    = hasIndices ? values - 1u : values;
	if (weights) {
		out[n++] = { 0, off, static_cast<BYTE>(D3DDECLTYPE_FLOAT1 + weights - 1u), 0, D3DDECLUSAGE_BLENDWEIGHT, 0 };
		off = static_cast<WORD>(off + weights * 4u);
	}
	if (hasIndices) {
		const D3DDECLTYPE type = (fvf & D3DFVF_LASTBETA_UBYTE4) ? D3DDECLTYPE_UBYTE4
		                       : (fvf & D3DFVF_LASTBETA_D3DCOLOR) ? D3DDECLTYPE_D3DCOLOR : D3DDECLTYPE_FLOAT1;
		out[n++] = { 0, off, static_cast<BYTE>(type), 0, D3DDECLUSAGE_BLENDINDICES, 0 };
		off = static_cast<WORD>(off + 4u);
	}
}

} // namespace mc::gfx
