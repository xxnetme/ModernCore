// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#pragma once

#include <d3d9.h>
#include <dxgi.h>
#include <stdint.h>

namespace mc::gfx {

struct FormatInfo {
	DXGI_FORMAT texFmt            = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT srvFmt            = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT rtvFmt            = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT dsvFmt            = DXGI_FORMAT_UNKNOWN;
	uint32_t    bytesPerPixel     = 4;
	bool        isBlockCompressed = false;
	bool        isDepth           = false;
	bool        needsCpuConv      = false;
	bool        isKnown           = false; // an explicit case in GetFormatInfo, not the BGRA fallback
};

inline bool IsBlockCompressedD3D9Format(D3DFORMAT fmt)
{
	const uint32_t f = static_cast<uint32_t>(fmt);
	return f == D3DFMT_DXT1 || f == D3DFMT_DXT2 || f == D3DFMT_DXT3 || f == D3DFMT_DXT4 ||
	       f == D3DFMT_DXT5 || f == MAKEFOURCC('A', 'T', 'I', '1') || f == MAKEFOURCC('A', 'T', 'I', '2');
}

FormatInfo GetFormatInfo(D3DFORMAT fmt, bool isRenderTarget, uint32_t baseW = 4, uint32_t baseH = 4);

bool RequiresUnsupportedSampledTextureDecoding(D3DFORMAT fmt);

enum class UnmappedFormatAction {
	RefuseCapability,
	RefuseSampledTexture,
	UseCompatibilityStorage,
};
void LogUnmappedFormat(const char *operation, D3DFORMAT fmt, UnmappedFormatAction action);

uint32_t   CalcMipRowPitch(D3DFORMAT fmt, uint32_t w);
uint32_t   CalcMipSliceSize(D3DFORMAT fmt, uint32_t w, uint32_t h);

void ConvertToBgra8(D3DFORMAT srcFmt, const uint8_t *src, int srcPitch,
                    uint8_t *dstBgra, int dstPitch, uint32_t w, uint32_t h);
// Texels as the texture of GetFormatInfo stores them: 4 bytes, except 8 for L16.
uint32_t UploadTexelBytes(D3DFORMAT srcFmt);
void ConvertForUpload(D3DFORMAT srcFmt, const uint8_t *src, int srcPitch,
                      uint8_t *dst, int dstPitch, uint32_t w, uint32_t h);
void ConvertFromBgra8(D3DFORMAT dstFmt, const uint8_t *srcBgra, int srcPitch,
                      uint8_t *dst, int dstPitch, uint32_t w, uint32_t h);

bool QueryWindowDisplayCrossAdapter(HWND hwnd, LUID renderLuid, bool isVirtualGpu,
                                    uint32_t vramMb, bool adapterHasOutputs,
                                    LUID *outDisplayLuid = nullptr);

} // namespace mc::gfx
