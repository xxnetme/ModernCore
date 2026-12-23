// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include "d3d11_formats.h"
#include "presenter_pace_policy.h"
#include "../core/delay_load_guard.h"
#include "../core/job_system.h"
#include "../core/log.h"

#include <d3d11.h>
#include <dxgi1_6.h>
#include <algorithm>
#include <emmintrin.h>
#include <string.h>
#include <vector>

namespace mc::gfx {

namespace {

uint32_t AlignUp4(uint32_t v) { return (v + 3u) & ~3u; }

uint8_t Expand5(uint32_t v) { return static_cast<uint8_t>((v << 3) | (v >> 2)); }
uint8_t Expand6(uint32_t v) { return static_cast<uint8_t>((v << 2) | (v >> 4)); }
uint8_t Expand4(uint32_t v) { return static_cast<uint8_t>((v << 4) | v); }

} // namespace

FormatInfo GetFormatInfo(D3DFORMAT fmt, bool isRenderTarget, uint32_t baseW, uint32_t baseH)
{
	FormatInfo fi{};
	fi.isKnown = true; // every explicit case below; the default: branch clears it
	const bool sub4 = (baseW < 4u || baseH < 4u || (baseW & 3u) != 0u || (baseH & 3u) != 0u);

	switch (static_cast<uint32_t>(fmt)) {
	case D3DFMT_A8R8G8B8:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 4;
		return fi;
	case D3DFMT_X8R8G8B8:
		if (isRenderTarget) {
			// Hardware-enforced alpha=1.0 on SRV reads (D3D9 X8R8G8B8 contract, e.g. CPostEffects frontbuffer RT).
			fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8X8_UNORM;
			fi.bytesPerPixel = 4;
			fi.needsCpuConv = false;
			return fi;
		}
		// Force alpha=255 via CPU conv on non-RT uploads so shaders sampling alpha never see 0.
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 4;
		fi.needsCpuConv = true;
		return fi;
	case D3DFMT_A8B8G8R8:
	case D3DFMT_X8B8G8R8:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
		fi.bytesPerPixel = 4;
		fi.needsCpuConv = (fmt == D3DFMT_X8B8G8R8 && !isRenderTarget);
		return fi;
	case D3DFMT_A8:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_A8_UNORM;
		fi.bytesPerPixel = 1;
		return fi;
	case D3DFMT_R5G6B5:
	case D3DFMT_A1R5G5B5:
	case D3DFMT_X1R5G5B5:
	case D3DFMT_A4R4G4B4:
	case D3DFMT_X4R4G4B4:
	case D3DFMT_A8L8:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 2;
		fi.needsCpuConv = true;
		return fi;
	case D3DFMT_L8:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 1;
		fi.needsCpuConv = true;
		return fi;
	case D3DFMT_R8G8B8:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 3;
		fi.needsCpuConv = true;
		return fi;
	case D3DFMT_DXT1:
		if (sub4) {
			fi.texFmt = fi.srvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
			fi.bytesPerPixel = 8;
			fi.needsCpuConv = true;
			return fi;
		}
		fi.texFmt = fi.srvFmt = DXGI_FORMAT_BC1_UNORM;
		fi.bytesPerPixel = 8;
		fi.isBlockCompressed = true;
		return fi;
	case D3DFMT_DXT2:
	case D3DFMT_DXT3:
		if (sub4) {
			fi.texFmt = fi.srvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
			fi.bytesPerPixel = 16;
			fi.needsCpuConv = true;
			return fi;
		}
		fi.texFmt = fi.srvFmt = DXGI_FORMAT_BC2_UNORM;
		fi.bytesPerPixel = 16;
		fi.isBlockCompressed = true;
		return fi;
	case D3DFMT_DXT4:
	case D3DFMT_DXT5:
		if (sub4) {
			fi.texFmt = fi.srvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
			fi.bytesPerPixel = 16;
			fi.needsCpuConv = true;
			return fi;
		}
		fi.texFmt = fi.srvFmt = DXGI_FORMAT_BC3_UNORM;
		fi.bytesPerPixel = 16;
		fi.isBlockCompressed = true;
		return fi;
	case D3DFMT_R16F:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R16_FLOAT;
		fi.bytesPerPixel = 2;
		return fi;
	case D3DFMT_G16R16F:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R16G16_FLOAT;
		fi.bytesPerPixel = 4;
		return fi;
	case D3DFMT_A16B16G16R16F:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
		fi.bytesPerPixel = 8;
		return fi;
	case D3DFMT_R32F:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R32_FLOAT;
		fi.bytesPerPixel = 4;
		return fi;
	case D3DFMT_G32R32F:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R32G32_FLOAT;
		fi.bytesPerPixel = 8;
		return fi;
	case D3DFMT_A32B32G32R32F:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R32G32B32A32_FLOAT;
		fi.bytesPerPixel = 16;
		return fi;
	case D3DFMT_L16:
		// D3D9 samples (l,l,l,1), R16_UNORM samples (l,0,0,1). A render target has to stay native.
		fi.texFmt = fi.srvFmt = fi.rtvFmt = isRenderTarget ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R16G16B16A16_UNORM;
		fi.bytesPerPixel = 2;
		fi.needsCpuConv = !isRenderTarget;
		return fi;
	case D3DFMT_G16R16:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R16G16_UNORM;
		fi.bytesPerPixel = 4;
		return fi;
	case D3DFMT_A16B16G16R16:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R16G16B16A16_UNORM;
		fi.bytesPerPixel = 8;
		return fi;
	case D3DFMT_A2B10G10R10:
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_R10G10B10A2_UNORM;
		fi.bytesPerPixel = 4;
		return fi;
	case D3DFMT_V8U8:
		// D3D9 samples (u,v,1,1), R8G8_SNORM samples (u,v,0,1).
		fi.texFmt = fi.srvFmt = isRenderTarget ? DXGI_FORMAT_R8G8_SNORM : DXGI_FORMAT_R8G8B8A8_SNORM;
		fi.rtvFmt = isRenderTarget ? DXGI_FORMAT_R8G8_SNORM : DXGI_FORMAT_UNKNOWN;
		fi.bytesPerPixel = 2;
		fi.needsCpuConv = !isRenderTarget;
		return fi;
	case D3DFMT_Q8W8V8U8:
		fi.texFmt = fi.srvFmt = DXGI_FORMAT_R8G8B8A8_SNORM;
		fi.rtvFmt = isRenderTarget ? DXGI_FORMAT_R8G8B8A8_SNORM : DXGI_FORMAT_UNKNOWN;
		fi.bytesPerPixel = 4;
		return fi;
	case MAKEFOURCC('A', 'T', 'I', '1'):
		// D3D9 ATI1 replicates single channel to (r,r,r,1), whereas D3D11 BC4_UNORM samples (r,0,0,1).
		fi.texFmt = fi.srvFmt = DXGI_FORMAT_B8G8R8A8_UNORM; fi.bytesPerPixel = 8; fi.needsCpuConv = true; return fi;
	case MAKEFOURCC('A', 'T', 'I', '2'):
		// D3D9 ATI2 (3Dc) stores Block0=Green, Block1=Red (opposite of D3D11 BC5_UNORM R/G order).
		fi.texFmt = fi.srvFmt = DXGI_FORMAT_B8G8R8A8_UNORM; fi.bytesPerPixel = 16; fi.needsCpuConv = true; return fi;
	case D3DFMT_D24S8:
	case D3DFMT_D24X8:
	case D3DFMT_D24X4S4:
	case D3DFMT_D32:
	case MAKEFOURCC('I', 'N', 'T', 'Z'):
		fi.texFmt = DXGI_FORMAT_R32G8X24_TYPELESS;
		fi.srvFmt = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
		fi.dsvFmt = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
		fi.bytesPerPixel = 8;
		fi.isDepth = true;
		return fi;
	case D3DFMT_D16:
	case D3DFMT_D16_LOCKABLE:
		fi.texFmt = DXGI_FORMAT_R16_TYPELESS;
		fi.srvFmt = DXGI_FORMAT_R16_UNORM;
		fi.dsvFmt = DXGI_FORMAT_D16_UNORM;
		fi.bytesPerPixel = 2;
		fi.isDepth = true;
		return fi;
	default:
		// Preserve the storage shape for size math and legacy compatibility paths.
		fi.isKnown = false;
		fi.texFmt = fi.srvFmt = fi.rtvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		fi.bytesPerPixel = 4;
		return fi;
	}
}

bool RequiresUnsupportedSampledTextureDecoding(D3DFORMAT fmt)
{
	switch (fmt) {
	case D3DFMT_P8:
	case D3DFMT_A8P8:
	case D3DFMT_YUY2:
	case D3DFMT_UYVY:
		// Palette indices and packed video pixels cannot be sampled using BGRA storage.
		return true;
	case D3DFMT_L6V5U5:
	case D3DFMT_Q16W16V16U16:
		// Two-stage bump-map normals. The compatibility fallback stores them as 4-byte BGRA, but they
		// are 2 and 8 bytes per texel: L6V5U5 loses half of the data and Q16W16V16U16 runs past the
		// end of the texture. isKnown and the fallback size math stay as they are for the other paths
		// (render targets, depth, CPU surfaces), only sampled use is refused.
		return true;
	default:
		return false;
	}
}

void LogUnmappedFormat(const char *operation, D3DFORMAT fmt, UnmappedFormatAction action)
{
	struct Entry {
		D3DFORMAT format;
		UnmappedFormatAction action;
	};
	static SRWLOCK lock = SRWLOCK_INIT;
	static Entry reported[16]{};
	static size_t count = 0;

	AcquireSRWLockExclusive(&lock);
	bool record = count < _countof(reported);
	for (size_t i = 0; i < count && record; ++i)
		if (reported[i].format == fmt && reported[i].action == action) record = false;
	if (record) reported[count++] = {fmt, action};
	ReleaseSRWLockExclusive(&lock);
	if (!record) return;

	const char *decision = nullptr;
	switch (action) {
	case UnmappedFormatAction::RefuseCapability:          decision = "D3DERR_NOTAVAILABLE"; break;
	case UnmappedFormatAction::RefuseSampledTexture:      decision = "D3DERR_INVALIDCALL"; break;
	case UnmappedFormatAction::UseCompatibilityStorage:  decision = "using compatibility storage"; break;
	}
	LogWarn("%s: D3D9 format 0x%X has no D3D11 mapping (%s)", operation, static_cast<unsigned>(fmt), decision);
}

uint32_t CalcMipRowPitch(D3DFORMAT fmt, uint32_t w)
{
	if (w == 0)
		w = 1;
	switch (static_cast<uint32_t>(fmt)) {
	case D3DFMT_DXT1:
	case MAKEFOURCC('A', 'T', 'I', '1'):
		return (AlignUp4(w) / 4u) * 8u;
	case D3DFMT_DXT2:
	case D3DFMT_DXT3:
	case D3DFMT_DXT4:
	case D3DFMT_DXT5:
	case MAKEFOURCC('A', 'T', 'I', '2'):
		return (AlignUp4(w) / 4u) * 16u;
	default: {
		const FormatInfo fi = GetFormatInfo(fmt, false);
		// D3D9 guarantees 4-byte DWORD-aligned D3DLOCKED_RECT::Pitch (RenderWare _rwD3D9NativeTextureRead
		// writes TXD mip slices authored with DWORD-aligned pitch directly into m_cpuBuf without bounds checks).
		return AlignUp4(w * fi.bytesPerPixel);
	}
	}
}

uint32_t CalcMipSliceSize(D3DFORMAT fmt, uint32_t w, uint32_t h)
{
	if (w == 0) w = 1;
	if (h == 0) h = 1;
	const uint32_t pitch = CalcMipRowPitch(fmt, w);
	switch (static_cast<uint32_t>(fmt)) {
	case D3DFMT_DXT1:
	case D3DFMT_DXT2:
	case D3DFMT_DXT3:
	case D3DFMT_DXT4:
	case D3DFMT_DXT5:
	case MAKEFOURCC('A', 'T', 'I', '1'):
	case MAKEFOURCC('A', 'T', 'I', '2'):
		return pitch * (AlignUp4(h) / 4u);
	default:
		return pitch * h;
	}
}

static void DecodeDxtRowsToBgra8(D3DFORMAT fmt, const uint8_t *src, int srcPitch,
                                 uint8_t *dstBgra, int dstPitch, uint32_t w, uint32_t h,
                                 uint32_t byBegin, uint32_t byEnd)
{
	const bool isDxt1  = (fmt == D3DFMT_DXT1);
	const bool isDxt23 = (fmt == D3DFMT_DXT2 || fmt == D3DFMT_DXT3);
	const uint32_t blkBytes = isDxt1 ? 8u : 16u;
	const uint32_t bxCnt = (w + 3u) / 4u;
	for (uint32_t by = byBegin; by < byEnd; ++by) {
		const uint8_t *bRow = src + static_cast<size_t>(by) * static_cast<size_t>(srcPitch);
		for (uint32_t bx = 0; bx < bxCnt; ++bx) {
			const uint8_t *blk = bRow + static_cast<size_t>(bx) * blkBytes;
			const uint8_t *cBlk = isDxt1 ? blk : (blk + 8);
			const uint16_t c0 = static_cast<uint16_t>(cBlk[0] | (cBlk[1] << 8));
			const uint16_t c1 = static_cast<uint16_t>(cBlk[2] | (cBlk[3] << 8));
			uint8_t pal[4][4]{};
			pal[0][2] = Expand5((c0 >> 11) & 31u); pal[0][1] = Expand6((c0 >> 5) & 63u); pal[0][0] = Expand5(c0 & 31u); pal[0][3] = 255u;
			pal[1][2] = Expand5((c1 >> 11) & 31u); pal[1][1] = Expand6((c1 >> 5) & 63u); pal[1][0] = Expand5(c1 & 31u); pal[1][3] = 255u;
			if (!isDxt1 || c0 > c1) {
				for (int ch = 0; ch < 3; ++ch) {
					pal[2][ch] = static_cast<uint8_t>((2u * pal[0][ch] + pal[1][ch] + 1u) / 3u);
					pal[3][ch] = static_cast<uint8_t>((pal[0][ch] + 2u * pal[1][ch] + 1u) / 3u);
				}
				pal[2][3] = pal[3][3] = 255u;
			} else {
				for (int ch = 0; ch < 3; ++ch) {
					pal[2][ch] = static_cast<uint8_t>((pal[0][ch] + pal[1][ch]) >> 1);
					pal[3][ch] = 0u;
				}
				pal[2][3] = 255u; pal[3][3] = 0u;
			}
			const uint32_t bits = static_cast<uint32_t>(cBlk[4]) | (static_cast<uint32_t>(cBlk[5]) << 8) |
			                      (static_cast<uint32_t>(cBlk[6]) << 16) | (static_cast<uint32_t>(cBlk[7]) << 24);
			uint8_t aPal[8]{};
			uint64_t aIdx = 0;
			if (!isDxt1 && !isDxt23) {
				aPal[0] = blk[0]; aPal[1] = blk[1];
				if (aPal[0] > aPal[1]) {
					for (int i = 1; i <= 6; ++i)
						aPal[i + 1] = static_cast<uint8_t>(((7 - i) * aPal[0] + i * aPal[1] + 3) / 7);
				} else {
					for (int i = 1; i <= 4; ++i)
						aPal[i + 1] = static_cast<uint8_t>(((5 - i) * aPal[0] + i * aPal[1] + 2) / 5);
					aPal[6] = 0u; aPal[7] = 255u;
				}
				for (int k = 0; k < 6; ++k) aIdx |= (static_cast<uint64_t>(blk[2 + k]) << (k * 8));
			}
			for (uint32_t py = 0; py < 4u; ++py) {
				const uint32_t y = by * 4u + py;
				if (y >= h) break;
				uint8_t *dRow = dstBgra + static_cast<size_t>(y) * static_cast<size_t>(dstPitch);
				for (uint32_t px = 0; px < 4u; ++px) {
					const uint32_t x = bx * 4u + px;
					if (x >= w) break;
					const uint32_t pi = py * 4u + px;
					const uint32_t ci = (bits >> (pi * 2u)) & 3u;
					uint8_t a = pal[ci][3];
					if (isDxt23) {
						const uint8_t a4 = (blk[pi >> 1] >> ((pi & 1u) * 4u)) & 0xFu;
						a = Expand4(a4);
					} else if (!isDxt1) {
						a = aPal[(aIdx >> (pi * 3u)) & 7u];
					}
					dRow[x * 4 + 0] = pal[ci][0];
					dRow[x * 4 + 1] = pal[ci][1];
					dRow[x * 4 + 2] = pal[ci][2];
					dRow[x * 4 + 3] = a;
				}
			}
		}
	}
}

static inline __m128i Expand5x8(__m128i v)
{
	return _mm_or_si128(_mm_slli_epi16(v, 3), _mm_srli_epi16(v, 2));
}

static inline void StoreBgra8x8(uint8_t *dst, __m128i bg, __m128i ra)
{
	_mm_storeu_si128(reinterpret_cast<__m128i *>(dst), _mm_unpacklo_epi16(bg, ra));
	_mm_storeu_si128(reinterpret_cast<__m128i *>(dst + 16), _mm_unpackhi_epi16(bg, ra));
}

static void ConvertRowsToBgra8(D3DFORMAT srcFmt, const uint8_t *src, int srcPitch,
                               uint8_t *dstBgra, int dstPitch, uint32_t w, uint32_t yBegin, uint32_t yEnd)
{
	const __m128i kAlphaFF = _mm_set1_epi32(static_cast<int>(0xFF000000u));
	const __m128i kOpaqueWord = _mm_set1_epi16(static_cast<int16_t>(0xff00u));
	for (uint32_t y = yBegin; y < yEnd; ++y) {
		const uint8_t *sRow = src + static_cast<size_t>(y) * static_cast<size_t>(srcPitch);
		uint8_t       *dRow = dstBgra + static_cast<size_t>(y) * static_cast<size_t>(dstPitch);

		switch (srcFmt) {
		case D3DFMT_X8R8G8B8:
		case D3DFMT_X8B8G8R8: {
			uint32_t x = 0;
			for (; x + 4u <= w; x += 4u) {
				__m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(sRow + x * 4u));
				_mm_storeu_si128(reinterpret_cast<__m128i *>(dRow + x * 4u), _mm_or_si128(v, kAlphaFF));
			}
			for (; x < w; ++x) {
				dRow[x * 4 + 0] = sRow[x * 4 + 0];
				dRow[x * 4 + 1] = sRow[x * 4 + 1];
				dRow[x * 4 + 2] = sRow[x * 4 + 2];
				dRow[x * 4 + 3] = 255u;
			}
			break;
		}
		case D3DFMT_R5G6B5: {
			const __m128i mask5 = _mm_set1_epi16(31);
			const __m128i mask6 = _mm_set1_epi16(63);
			const __m128i alpha = _mm_set1_epi16(static_cast<int16_t>(0xff00u));
			uint32_t x = 0;
			for (; w - x >= 8u; x += 8u) {
				const __m128i pixels = _mm_loadu_si128(reinterpret_cast<const __m128i *>(sRow + x * 2u));
				const __m128i b = _mm_and_si128(pixels, mask5);
				const __m128i g = _mm_and_si128(_mm_srli_epi16(pixels, 5), mask6);
				const __m128i r = _mm_srli_epi16(pixels, 11);
				// These products replicate the high channel bits exactly before truncation.
				const __m128i b8 = _mm_srli_epi16(_mm_mullo_epi16(b, _mm_set1_epi16(33)), 2);
				const __m128i g8 = _mm_srli_epi16(_mm_mullo_epi16(g, _mm_set1_epi16(65)), 4);
				const __m128i r8 = _mm_srli_epi16(_mm_mullo_epi16(r, _mm_set1_epi16(33)), 2);
				const __m128i bg = _mm_or_si128(b8, _mm_slli_epi16(g8, 8));
				const __m128i ra = _mm_or_si128(r8, alpha);
				StoreBgra8x8(dRow + x * 4u, bg, ra);
			}
			for (; x < w; ++x) {
				uint16_t p;
				memcpy(&p, sRow + x * 2, sizeof(p));
				dRow[x * 4 + 0] = Expand5(p & 0x1Fu);
				dRow[x * 4 + 1] = Expand6((p >> 5) & 0x3Fu);
				dRow[x * 4 + 2] = Expand5((p >> 11) & 0x1Fu);
				dRow[x * 4 + 3] = 255u;
			}
			break;
		}
		case D3DFMT_A1R5G5B5:
		case D3DFMT_X1R5G5B5: {
			const __m128i mask5 = _mm_set1_epi16(31);
			const __m128i forceAlpha = srcFmt == D3DFMT_X1R5G5B5 ? kOpaqueWord : _mm_setzero_si128();
			uint32_t x = 0;
			for (; w - x >= 8u; x += 8u) {
				const __m128i p = _mm_loadu_si128(reinterpret_cast<const __m128i *>(sRow + x * 2u));
				const __m128i b = Expand5x8(_mm_and_si128(p, mask5));
				const __m128i g = Expand5x8(_mm_and_si128(_mm_srli_epi16(p, 5), mask5));
				const __m128i r = Expand5x8(_mm_and_si128(_mm_srli_epi16(p, 10), mask5));
				const __m128i a = _mm_or_si128(_mm_and_si128(_mm_srai_epi16(p, 15), kOpaqueWord), forceAlpha);
				StoreBgra8x8(dRow + x * 4u, _mm_or_si128(b, _mm_slli_epi16(g, 8)), _mm_or_si128(r, a));
			}
			for (; x < w; ++x) {
				uint16_t p;
				memcpy(&p, sRow + x * 2, sizeof(p));
				dRow[x * 4 + 0] = Expand5(p & 0x1Fu);
				dRow[x * 4 + 1] = Expand5((p >> 5) & 0x1Fu);
				dRow[x * 4 + 2] = Expand5((p >> 10) & 0x1Fu);
				dRow[x * 4 + 3] = (srcFmt == D3DFMT_X1R5G5B5 || (p & 0x8000u)) ? 255u : 0u;
			}
			break;
		}
		case D3DFMT_A4R4G4B4:
		case D3DFMT_X4R4G4B4: {
			const __m128i mask4 = _mm_set1_epi16(15);
			const __m128i scale = _mm_set1_epi16(17);
			const __m128i forceAlpha = srcFmt == D3DFMT_X4R4G4B4 ? kOpaqueWord : _mm_setzero_si128();
			uint32_t x = 0;
			for (; w - x >= 8u; x += 8u) {
				const __m128i p = _mm_loadu_si128(reinterpret_cast<const __m128i *>(sRow + x * 2u));
				const __m128i b = _mm_mullo_epi16(_mm_and_si128(p, mask4), scale);
				const __m128i g = _mm_mullo_epi16(_mm_and_si128(_mm_srli_epi16(p, 4), mask4), scale);
				const __m128i r = _mm_mullo_epi16(_mm_and_si128(_mm_srli_epi16(p, 8), mask4), scale);
				const __m128i a = _mm_mullo_epi16(_mm_srli_epi16(p, 12), scale);
				const __m128i ra = _mm_or_si128(_mm_or_si128(r, _mm_slli_epi16(a, 8)), forceAlpha);
				StoreBgra8x8(dRow + x * 4u, _mm_or_si128(b, _mm_slli_epi16(g, 8)), ra);
			}
			for (; x < w; ++x) {
				uint16_t p;
				memcpy(&p, sRow + x * 2, sizeof(p));
				dRow[x * 4 + 0] = Expand4(p & 0xFu);
				dRow[x * 4 + 1] = Expand4((p >> 4) & 0xFu);
				dRow[x * 4 + 2] = Expand4((p >> 8) & 0xFu);
				dRow[x * 4 + 3] = (srcFmt == D3DFMT_X4R4G4B4) ? 255u : Expand4((p >> 12) & 0xFu);
			}
			break;
		}
		case D3DFMT_L8: {
			const __m128i mask8 = _mm_set1_epi16(255);
			uint32_t x = 0;
			for (; w - x >= 8u; x += 8u) {
				const __m128i l = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(sRow + x));
				const __m128i bg = _mm_unpacklo_epi8(l, l);
				StoreBgra8x8(dRow + x * 4u, bg, _mm_or_si128(_mm_and_si128(bg, mask8), kOpaqueWord));
			}
			for (; x < w; ++x) {
				const uint8_t l = sRow[x];
				dRow[x * 4 + 0] = l;
				dRow[x * 4 + 1] = l;
				dRow[x * 4 + 2] = l;
				dRow[x * 4 + 3] = 255u;
			}
			break;
		}
		case D3DFMT_A8L8: {
			const __m128i mask8 = _mm_set1_epi16(255);
			uint32_t x = 0;
			for (; w - x >= 8u; x += 8u) {
				const __m128i ra = _mm_loadu_si128(reinterpret_cast<const __m128i *>(sRow + x * 2u));
				const __m128i l = _mm_and_si128(ra, mask8);
				StoreBgra8x8(dRow + x * 4u, _mm_or_si128(l, _mm_slli_epi16(l, 8)), ra);
			}
			for (; x < w; ++x) {
				const uint8_t l = sRow[x * 2 + 0];
				const uint8_t a = sRow[x * 2 + 1];
				dRow[x * 4 + 0] = l;
				dRow[x * 4 + 1] = l;
				dRow[x * 4 + 2] = l;
				dRow[x * 4 + 3] = a;
			}
			break;
		}
		case D3DFMT_R8G8B8: {
			uint32_t x = 0;
			for (; w - x >= 6u; x += 4u) {
				// Four pixels need 12 bytes. Require six remaining so the 16-byte load stays in the row.
				const __m128i p = _mm_loadu_si128(reinterpret_cast<const __m128i *>(sRow + x * 3u));
				const __m128i p0 = _mm_and_si128(p, _mm_set_epi32(0, 0, 0, 0xffffff));
				const __m128i p1 = _mm_and_si128(_mm_slli_si128(p, 1), _mm_set_epi32(0, 0, 0xffffff, 0));
				const __m128i p2 = _mm_and_si128(_mm_slli_si128(p, 2), _mm_set_epi32(0, 0xffffff, 0, 0));
				const __m128i p3 = _mm_and_si128(_mm_slli_si128(p, 3), _mm_set_epi32(0xffffff, 0, 0, 0));
				const __m128i bgra = _mm_or_si128(_mm_or_si128(p0, p1), _mm_or_si128(p2, p3));
				_mm_storeu_si128(reinterpret_cast<__m128i *>(dRow + x * 4u), _mm_or_si128(bgra, kAlphaFF));
			}
			for (; x < w; ++x) {
				dRow[x * 4 + 0] = sRow[x * 3 + 0];
				dRow[x * 4 + 1] = sRow[x * 3 + 1];
				dRow[x * 4 + 2] = sRow[x * 3 + 2];
				dRow[x * 4 + 3] = 255u;
			}
			break;
		}
		case D3DFMT_L16:
			for (uint32_t x = 0; x < w; ++x) {
				uint16_t l;
				memcpy(&l, sRow + x * 2, sizeof(l));
				const uint8_t l8 = static_cast<uint8_t>((l * 255u + 32767u) / 65535u);
				dRow[x * 4 + 0] = l8;
				dRow[x * 4 + 1] = l8;
				dRow[x * 4 + 2] = l8;
				dRow[x * 4 + 3] = 255u;
			}
			break;
		case D3DFMT_V8U8:
			// The texture is R8G8B8A8_SNORM, so 127 is 1.0.
			for (uint32_t x = 0; x < w; ++x) {
				dRow[x * 4 + 0] = sRow[x * 2 + 0];
				dRow[x * 4 + 1] = sRow[x * 2 + 1];
				dRow[x * 4 + 2] = 127u;
				dRow[x * 4 + 3] = 127u;
			}
			break;
		default:
			// Sub-4x4 DXT fallback: fill opaque neutral gray to avoid invalid BC dimensions.
			for (uint32_t x = 0; x < w; ++x) {
				dRow[x * 4 + 0] = 192u;
				dRow[x * 4 + 1] = 192u;
				dRow[x * 4 + 2] = 192u;
				dRow[x * 4 + 3] = 255u;
			}
			break;
		}
	}
}

static void DecodeBc4Block(const uint8_t *blk, uint8_t out16[16])
{
	uint8_t pal[8]{ blk[0], blk[1] };
	if (pal[0] > pal[1]) {
		for (int i = 1; i <= 6; ++i) pal[i + 1] = static_cast<uint8_t>(((7 - i) * pal[0] + i * pal[1] + 3) / 7);
	} else {
		for (int i = 1; i <= 4; ++i) pal[i + 1] = static_cast<uint8_t>(((5 - i) * pal[0] + i * pal[1] + 2) / 5);
		pal[6] = 0u; pal[7] = 255u;
	}
	uint64_t idx = 0;
	for (int k = 0; k < 6; ++k) idx |= (static_cast<uint64_t>(blk[2 + k]) << (k * 8));
	for (uint32_t pi = 0; pi < 16u; ++pi) out16[pi] = pal[(idx >> (pi * 3u)) & 7u];
}

static void DecodeBc45RowsToBgra8(bool isBc5, const uint8_t *src, int srcPitch,
                                   uint8_t *dstBgra, int dstPitch, uint32_t w, uint32_t h)
{
	const uint32_t blkBytes = isBc5 ? 16u : 8u;
	const uint32_t bxCnt = (w + 3u) / 4u, byCnt = (h + 3u) / 4u;
	for (uint32_t by = 0; by < byCnt; ++by) {
		const uint8_t *bRow = src + static_cast<size_t>(by) * static_cast<size_t>(srcPitch);
		for (uint32_t bx = 0; bx < bxCnt; ++bx) {
			const uint8_t *blk = bRow + static_cast<size_t>(bx) * blkBytes;
			uint8_t c0[16]{}, c1[16]{};
			DecodeBc4Block(blk, c0);
			if (isBc5) DecodeBc4Block(blk + 8, c1);
			for (uint32_t py = 0; py < 4u; ++py) {
				const uint32_t y = by * 4u + py;
				if (y >= h) break;
				uint8_t *dRow = dstBgra + static_cast<size_t>(y) * static_cast<size_t>(dstPitch);
				for (uint32_t px = 0; px < 4u; ++px) {
					const uint32_t x = bx * 4u + px;
					if (x >= w) break;
					const uint32_t pi = py * 4u + px;
					dRow[x * 4 + 0] = isBc5 ? 0u : c0[pi];
					dRow[x * 4 + 1] = c0[pi];
					dRow[x * 4 + 2] = isBc5 ? c1[pi] : c0[pi];
					dRow[x * 4 + 3] = 255u;
				}
			}
		}
	}
}

void ConvertToBgra8(D3DFORMAT srcFmt, const uint8_t *src, int srcPitch,
                    uint8_t *dstBgra, int dstPitch, uint32_t w, uint32_t h)
{
	if (!src || !dstBgra || w == 0 || h == 0)
		return;
	const uint32_t uFmt = static_cast<uint32_t>(srcFmt);
	if (uFmt == MAKEFOURCC('A', 'T', 'I', '1') || uFmt == MAKEFOURCC('A', 'T', 'I', '2')) {
		DecodeBc45RowsToBgra8(uFmt == MAKEFOURCC('A', 'T', 'I', '2'), src, srcPitch, dstBgra, dstPitch, w, h);
		return;
	}
	const bool isDxt = (srcFmt == D3DFMT_DXT1 || srcFmt == D3DFMT_DXT2 || srcFmt == D3DFMT_DXT3 ||
	                    srcFmt == D3DFMT_DXT4 || srcFmt == D3DFMT_DXT5);
	const uint64_t pixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
	const bool useParallel = (h >= 64u && pixels >= 65536ull && JobSystem::Instance().WorkerCount() > 0u);

	if (isDxt) {
		const uint32_t byCnt = (h + 3u) / 4u;
		if (useParallel && byCnt >= 16u) {
			struct DxtCtx {
				D3DFORMAT fmt; const uint8_t *src; int srcPitch;
				uint8_t *dst; int dstPitch; uint32_t w, h;
			} ctx{ srcFmt, src, srcPitch, dstBgra, dstPitch, w, h };
			JobSystem::Instance().ParallelFor(byCnt, 4u, [](uint32_t b, uint32_t e, void *p) {
				const auto &c = *static_cast<const DxtCtx *>(p);
				DecodeDxtRowsToBgra8(c.fmt, c.src, c.srcPitch, c.dst, c.dstPitch, c.w, c.h, b, e);
			}, &ctx);
		} else {
			DecodeDxtRowsToBgra8(srcFmt, src, srcPitch, dstBgra, dstPitch, w, h, 0u, byCnt);
		}
		return;
	}

	if (useParallel) {
		struct RowCtx {
			D3DFORMAT fmt; const uint8_t *src; int srcPitch;
			uint8_t *dst; int dstPitch; uint32_t w;
		} ctx{ srcFmt, src, srcPitch, dstBgra, dstPitch, w };
		JobSystem::Instance().ParallelFor(h, 16u, [](uint32_t b, uint32_t e, void *p) {
			const auto &c = *static_cast<const RowCtx *>(p);
			ConvertRowsToBgra8(c.fmt, c.src, c.srcPitch, c.dst, c.dstPitch, c.w, b, e);
		}, &ctx);
	} else {
		ConvertRowsToBgra8(srcFmt, src, srcPitch, dstBgra, dstPitch, w, 0u, h);
	}
}

template<D3DFORMAT Format>
static inline __m128i PackBgra8Lanes(__m128i p)
{
	if constexpr (Format == D3DFMT_A8L8) {
		return _mm_srli_epi32(p, 16);
	} else if constexpr (Format == D3DFMT_A4R4G4B4) {
		const __m128i b = _mm_and_si128(_mm_srli_epi32(p, 4), _mm_set1_epi32(0x000f));
		const __m128i g = _mm_and_si128(_mm_srli_epi32(p, 8), _mm_set1_epi32(0x00f0));
		const __m128i r = _mm_and_si128(_mm_srli_epi32(p, 12), _mm_set1_epi32(0x0f00));
		const __m128i a = _mm_and_si128(_mm_srli_epi32(p, 16), _mm_set1_epi32(0xf000));
		return _mm_or_si128(_mm_or_si128(b, g), _mm_or_si128(r, a));
	} else {
		const __m128i b = _mm_and_si128(_mm_srli_epi32(p, 3), _mm_set1_epi32(31));
		if constexpr (Format == D3DFMT_R5G6B5) {
			const __m128i g = _mm_and_si128(_mm_srli_epi32(p, 5), _mm_set1_epi32(0x07e0));
			const __m128i r = _mm_and_si128(_mm_srli_epi32(p, 8), _mm_set1_epi32(0xf800));
			return _mm_or_si128(_mm_or_si128(b, g), r);
		} else {
			static_assert(Format == D3DFMT_A1R5G5B5);
			const __m128i g = _mm_and_si128(_mm_srli_epi32(p, 6), _mm_set1_epi32(0x03e0));
			const __m128i r = _mm_and_si128(_mm_srli_epi32(p, 9), _mm_set1_epi32(0x7c00));
			const __m128i a = _mm_and_si128(_mm_srli_epi32(p, 16), _mm_set1_epi32(0x8000));
			return _mm_or_si128(_mm_or_si128(b, g), _mm_or_si128(r, a));
		}
	}
}

template<D3DFORMAT Format>
static inline uint32_t PackBgra8Row(const uint8_t *src, uint8_t *dst, uint32_t w)
{
	uint32_t x = 0;
	for (; w - x >= 8u; x += 8u) {
		const __m128i lo = PackBgra8Lanes<Format>(_mm_loadu_si128(reinterpret_cast<const __m128i *>(src + x * 4u)));
		const __m128i hi = PackBgra8Lanes<Format>(_mm_loadu_si128(reinterpret_cast<const __m128i *>(src + x * 4u + 16u)));
		// Sign-extend each 16-bit result before the signed pack so opaque pixels do not saturate.
		const __m128i packed = _mm_packs_epi32(_mm_srai_epi32(_mm_slli_epi32(lo, 16), 16),
		                                      _mm_srai_epi32(_mm_slli_epi32(hi, 16), 16));
		_mm_storeu_si128(reinterpret_cast<__m128i *>(dst + x * 2u), packed);
	}
	return x;
}

static void ConvertRowsFromBgra8(D3DFORMAT dstFmt, const uint8_t *srcBgra, int srcPitch,
                                 uint8_t *dst, int dstPitch, uint32_t w, uint32_t yBegin, uint32_t yEnd)
{
	for (uint32_t y = yBegin; y < yEnd; ++y) {
		const uint8_t *sRow = srcBgra + static_cast<size_t>(y) * static_cast<size_t>(srcPitch);
		uint8_t       *dRow = dst + static_cast<size_t>(y) * static_cast<size_t>(dstPitch);
		switch (dstFmt) {
		case D3DFMT_A8R8G8B8:
		case D3DFMT_X8R8G8B8:
			memcpy(dRow, sRow, static_cast<size_t>(w) * 4u);
			break;
		case D3DFMT_R5G6B5:
			for (uint32_t x = PackBgra8Row<D3DFMT_R5G6B5>(sRow, dRow, w); x < w; ++x) {
				const uint16_t b = static_cast<uint16_t>(sRow[x * 4 + 0] >> 3);
				const uint16_t g = static_cast<uint16_t>(sRow[x * 4 + 1] >> 2);
				const uint16_t r = static_cast<uint16_t>(sRow[x * 4 + 2] >> 3);
				const uint16_t packed = static_cast<uint16_t>((r << 11) | (g << 5) | b);
				memcpy(dRow + x * 2, &packed, sizeof(packed));
			}
			break;
		case D3DFMT_A4R4G4B4:
		case D3DFMT_X4R4G4B4:
			for (uint32_t x = PackBgra8Row<D3DFMT_A4R4G4B4>(sRow, dRow, w); x < w; ++x) {
				const uint16_t b = static_cast<uint16_t>(sRow[x * 4 + 0] >> 4);
				const uint16_t g = static_cast<uint16_t>(sRow[x * 4 + 1] >> 4);
				const uint16_t r = static_cast<uint16_t>(sRow[x * 4 + 2] >> 4);
				const uint16_t a = static_cast<uint16_t>(sRow[x * 4 + 3] >> 4);
				const uint16_t packed = static_cast<uint16_t>((a << 12) | (r << 8) | (g << 4) | b);
				memcpy(dRow + x * 2, &packed, sizeof(packed));
			}
			break;
		case D3DFMT_A1R5G5B5:
		case D3DFMT_X1R5G5B5:
			for (uint32_t x = PackBgra8Row<D3DFMT_A1R5G5B5>(sRow, dRow, w); x < w; ++x) {
				const uint16_t b = static_cast<uint16_t>(sRow[x * 4 + 0] >> 3);
				const uint16_t g = static_cast<uint16_t>(sRow[x * 4 + 1] >> 3);
				const uint16_t r = static_cast<uint16_t>(sRow[x * 4 + 2] >> 3);
				const uint16_t a = (sRow[x * 4 + 3] >= 128u) ? 1u : 0u;
				const uint16_t packed = static_cast<uint16_t>((a << 15) | (r << 10) | (g << 5) | b);
				memcpy(dRow + x * 2, &packed, sizeof(packed));
			}
			break;
		case D3DFMT_A8L8:
			for (uint32_t x = PackBgra8Row<D3DFMT_A8L8>(sRow, dRow, w); x < w; ++x) {
				dRow[x * 2 + 0] = sRow[x * 4 + 2];
				dRow[x * 2 + 1] = sRow[x * 4 + 3];
			}
			break;
		case D3DFMT_L8: {
			const __m128i mask8 = _mm_set1_epi32(255);
			auto loadRed = [mask8](const uint8_t *p) {
				const __m128i bgra = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p));
				return _mm_and_si128(_mm_srli_epi32(bgra, 16), mask8);
			};
			uint32_t x = 0;
			for (; w - x >= 16u; x += 16u) {
				const auto *p = sRow + x * 4u;
				const __m128i lo = _mm_packs_epi32(loadRed(p), loadRed(p + 16));
				const __m128i hi = _mm_packs_epi32(loadRed(p + 32), loadRed(p + 48));
				_mm_storeu_si128(reinterpret_cast<__m128i *>(dRow + x), _mm_packus_epi16(lo, hi));
			}
			for (; x < w; ++x)
				dRow[x] = sRow[x * 4 + 2];
			break;
		}
		case D3DFMT_R8G8B8: {
			uint32_t x = 0;
			for (; w - x >= 4u; x += 4u) {
				const __m128i p = _mm_loadu_si128(reinterpret_cast<const __m128i *>(sRow + x * 4u));
				const __m128i p0 = _mm_and_si128(p, _mm_set_epi32(0, 0, 0, 0xffffff));
				const __m128i p1 = _mm_srli_si128(_mm_and_si128(p, _mm_set_epi32(0, 0, 0xffffff, 0)), 1);
				const __m128i p2 = _mm_srli_si128(_mm_and_si128(p, _mm_set_epi32(0, 0xffffff, 0, 0)), 2);
				const __m128i p3 = _mm_srli_si128(_mm_and_si128(p, _mm_set_epi32(0xffffff, 0, 0, 0)), 3);
				const __m128i rgb = _mm_or_si128(_mm_or_si128(p0, p1), _mm_or_si128(p2, p3));
				_mm_storel_epi64(reinterpret_cast<__m128i *>(dRow + x * 3u), rgb);
				const int tail = _mm_cvtsi128_si32(_mm_srli_si128(rgb, 8));
				memcpy(dRow + x * 3u + 8u, &tail, sizeof(tail));
			}
			for (; x < w; ++x) {
				dRow[x * 3 + 0] = sRow[x * 4 + 0];
				dRow[x * 3 + 1] = sRow[x * 4 + 1];
				dRow[x * 3 + 2] = sRow[x * 4 + 2];
			}
			break;
		}
		case D3DFMT_L16:
			for (uint32_t x = 0; x < w; ++x) {
				const uint16_t l = static_cast<uint16_t>(sRow[x * 4 + 2] * 257u);
				memcpy(dRow + x * 2, &l, sizeof(l));
			}
			break;
		case D3DFMT_V8U8:
			for (uint32_t x = 0; x < w; ++x) {
				dRow[x * 2 + 0] = sRow[x * 4 + 0];
				dRow[x * 2 + 1] = sRow[x * 4 + 1];
			}
			break;
		default: {
			const size_t nCopy = (dstPitch > 0) ? (std::min)(static_cast<size_t>(dstPitch), static_cast<size_t>(w) * 4u) : 0u;
			if (nCopy > 0) memcpy(dRow, sRow, nCopy);
			break;
		}
		}
	}
}

void ConvertFromBgra8(D3DFORMAT dstFmt, const uint8_t *srcBgra, int srcPitch,
                      uint8_t *dst, int dstPitch, uint32_t w, uint32_t h)
{
	if (!srcBgra || !dst || w == 0 || h == 0)
		return;
	const uint64_t pixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
	if (h >= 64u && pixels >= 65536ull && JobSystem::Instance().WorkerCount() > 0u) {
		struct FromCtx {
			D3DFORMAT fmt; const uint8_t *src; int srcPitch;
			uint8_t *dst; int dstPitch; uint32_t w;
		} ctx{ dstFmt, srcBgra, srcPitch, dst, dstPitch, w };
		JobSystem::Instance().ParallelFor(h, 16u, [](uint32_t b, uint32_t e, void *p) {
			const auto &c = *static_cast<const FromCtx *>(p);
			ConvertRowsFromBgra8(c.fmt, c.src, c.srcPitch, c.dst, c.dstPitch, c.w, b, e);
		}, &ctx);
		return;
	}
	ConvertRowsFromBgra8(dstFmt, srcBgra, srcPitch, dst, dstPitch, w, 0u, h);
}

HRESULT CreateHighPerfD3D11Device(IDXGIFactory1 *factory, UINT flags, ID3D11Device **outDev,
                                  ID3D11DeviceContext **outCtx, D3D_FEATURE_LEVEL *outFl)
{
	if (!EnsureDelayLoadDll(L"d3d11.dll")) return E_FAIL;
	static constexpr D3D_FEATURE_LEVEL kLevels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
	auto tryCreateOnAdapter = [&](IDXGIAdapter1 *ad) -> HRESULT {
		HRESULT r = D3D11CreateDevice(ad, ad ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
		                              nullptr, flags, kLevels, 2, D3D11_SDK_VERSION, outDev, outFl, outCtx);
		if (FAILED(r)) {
			r = D3D11CreateDevice(ad, ad ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
			                      nullptr, flags, &kLevels[1], 1, D3D11_SDK_VERSION, outDev, outFl, outCtx);
		}
		return r;
	};

	HRESULT lastHr = E_FAIL;
	if (factory) {
		// 1) Windows 10 1803+: let DXGI 1.6 pick the discrete / high-performance GPU automatically (Optimus / AMD Switchable).
		IDXGIFactory6 *fac6 = nullptr;
		if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&fac6))) && fac6) {
			for (UINT idx = 0; ; ++idx) {
				IDXGIAdapter1 *ad = nullptr;
				// A failing driver may repeat the same error for every index. Try the next selection path.
				if (FAILED(fac6->EnumAdapterByGpuPreference(idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad))) || !ad)
					break;
				DXGI_ADAPTER_DESC1 desc{};
				const bool isSw = SUCCEEDED(ad->GetDesc1(&desc)) &&
				                  ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u || desc.VendorId == 0x1414u);
				if (!isSw) {
					lastHr = tryCreateOnAdapter(ad);
					if (SUCCEEDED(lastHr) && *outDev && *outCtx) {
						ad->Release(); fac6->Release();
						return lastHr;
					}
				}
				ad->Release();
			}
			fac6->Release();
		}

		// 2) Windows 7 / 8 / pre-1803 fallback: enumerate hardware adapters and prefer discrete GPU / largest dedicated VRAM.
		struct AdCand { IDXGIAdapter1 *ad; bool discrete; SIZE_T vram; UINT idx; };
		std::vector<AdCand> cands;
		for (UINT idx = 0; ; ++idx) {
			IDXGIAdapter1 *ad = nullptr;
			if (FAILED(factory->EnumAdapters1(idx, &ad)) || !ad) break;
			DXGI_ADAPTER_DESC1 desc{};
			const bool ok = SUCCEEDED(ad->GetDesc1(&desc));
			const bool isSw = ok && ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u || desc.VendorId == 0x1414u);
			if (isSw) { ad->Release(); continue; }
			const bool isDisc = ok && (desc.VendorId == 0x10DEu || desc.VendorId == 0x1002u) &&
			                    desc.DedicatedVideoMemory >= (256ull * 1024ull * 1024ull);
			cands.push_back({ ad, isDisc, ok ? desc.DedicatedVideoMemory : 0u, idx });
		}
		std::sort(cands.begin(), cands.end(), [](const AdCand &a, const AdCand &b) {
			if (a.discrete != b.discrete) return a.discrete > b.discrete;
			if (a.vram     != b.vram)     return a.vram     > b.vram;
			return a.idx < b.idx;
		});
		bool created = false;
		for (const auto &c : cands) {
			if (!created) {
				lastHr = tryCreateOnAdapter(c.ad);
				if (SUCCEEDED(lastHr) && *outDev && *outCtx) created = true;
			}
			c.ad->Release();
		}
		if (created) return lastHr;
	}

	// 3) Final fallback: default adapter.
	return tryCreateOnAdapter(nullptr);
}

bool QueryWindowDisplayCrossAdapter(HWND hwnd, LUID renderLuid, bool isVirtualGpu,
                                    uint32_t vramMb, bool adapterHasOutputs,
                                    LUID *outDisplayLuid)
{
	if (outDisplayLuid) *outDisplayLuid = LUID{ 0u, 0 };
	const DisplayLuid rLuid{ static_cast<uint32_t>(renderLuid.LowPart), static_cast<int32_t>(renderLuid.HighPart) };
	if (isVirtualGpu || rLuid.IsZero())
		return IsCrossAdapterDisplayTopology(isVirtualGpu, vramMb, adapterHasOutputs, rLuid, nullptr, 0u, nullptr);

	HMONITOR hMon = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
	                     : MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
	MONITORINFOEXW mi{};
	mi.cbSize = sizeof(mi);
	DisplayPathLuid matched[16]{};
	size_t matchedCnt = 0u;
	if (hMon && GetMonitorInfoW(hMon, &mi) && mi.szDevice[0] != L'\0') {
		DISPLAYCONFIG_PATH_INFO stackPaths[32]{};
		DISPLAYCONFIG_MODE_INFO stackModes[64]{};
		std::vector<DISPLAYCONFIG_PATH_INFO> dynPaths;
		std::vector<DISPLAYCONFIG_MODE_INFO> dynModes;
		DISPLAYCONFIG_PATH_INFO *paths = nullptr;
		UINT32 np = 0u, nm = 0u;
		LONG qrc = ERROR_GEN_FAILURE;
		for (int attempt = 0; attempt < 2; ++attempt) {
			if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS || np == 0u)
				break;
			DISPLAYCONFIG_MODE_INFO *modes = nullptr;
			if (np <= 32u && nm <= 64u) {
				paths = stackPaths;
				modes = stackModes;
			} else {
				dynPaths.resize(np);
				dynModes.resize(nm);
				paths = dynPaths.data();
				modes = dynModes.data();
			}
			qrc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths, &nm, modes, nullptr);
			if (qrc != ERROR_INSUFFICIENT_BUFFER) break;
		}
		if (qrc == ERROR_SUCCESS && paths) {
			for (UINT32 i = 0u; i < np && matchedCnt < 16u; ++i) {
				DISPLAYCONFIG_SOURCE_DEVICE_NAME sdn{};
				sdn.header.type      = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
				sdn.header.size      = sizeof(sdn);
				sdn.header.adapterId = paths[i].sourceInfo.adapterId;
				sdn.header.id        = paths[i].sourceInfo.id;
				if (DisplayConfigGetDeviceInfo(&sdn.header) == ERROR_SUCCESS &&
				    wcscmp(sdn.viewGdiDeviceName, mi.szDevice) == 0) {
					matched[matchedCnt].sourceLuid = { static_cast<uint32_t>(paths[i].sourceInfo.adapterId.LowPart),
					                                   static_cast<int32_t>(paths[i].sourceInfo.adapterId.HighPart) };
					matched[matchedCnt].targetLuid = { static_cast<uint32_t>(paths[i].targetInfo.adapterId.LowPart),
					                                   static_cast<int32_t>(paths[i].targetInfo.adapterId.HighPart) };
					++matchedCnt;
				}
			}
		}
	}
	DisplayLuid dispOut{};
	const bool hybrid = IsCrossAdapterDisplayTopology(isVirtualGpu, vramMb, adapterHasOutputs,
	                                                  rLuid, matched, matchedCnt, &dispOut);
	if (outDisplayLuid) {
		outDisplayLuid->LowPart  = static_cast<DWORD>(dispOut.low);
		outDisplayLuid->HighPart = static_cast<LONG>(dispOut.high);
	}
	return hybrid;
}

uint32_t UploadTexelBytes(D3DFORMAT srcFmt)
{
	return srcFmt == D3DFMT_L16 ? 8u : 4u;
}

void ConvertForUpload(D3DFORMAT srcFmt, const uint8_t *src, int srcPitch, uint8_t *dst, int dstPitch, uint32_t w, uint32_t h)
{
	if (srcFmt != D3DFMT_L16) {
		ConvertToBgra8(srcFmt, src, srcPitch, dst, dstPitch, w, h);
		return;
	}
	// All 65536 levels survive: three equal 16-bit channels and an opaque alpha.
	for (uint32_t y = 0; y < h; ++y) {
		const uint8_t *s = src + static_cast<ptrdiff_t>(y) * srcPitch;
		uint8_t       *d = dst + static_cast<ptrdiff_t>(y) * dstPitch;
		for (uint32_t x = 0; x < w; ++x) {
			uint16_t l;
			memcpy(&l, s + x * 2u, sizeof(l));
			const uint16_t texel[4] = { l, l, l, 0xFFFFu };
			memcpy(d + x * 8u, texel, sizeof(texel));
		}
	}
}

} // namespace mc::gfx
