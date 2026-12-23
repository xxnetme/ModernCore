// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#include <cstdio>
#include "gfx/d3d11_formats.cpp"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "user32.lib")

namespace mc {
JobSystem &JobSystem::Instance()
{
	static JobSystem pool;
	pool.m_workerCount.store(1u, std::memory_order_relaxed);
	return pool;
}

void JobSystem::ParallelFor(uint32_t count, uint32_t, RangeFn fn, void *ctx)
{
	fn(0, count / 2u, ctx);
	fn(count / 2u, count, ctx);
}

unsigned logCount = 0;
void LogWarn(const char *, ...) { ++logCount; }
}

static uint32_t ReferenceToBgra8(D3DFORMAT format, uint32_t p)
{
	auto expand5 = [](uint32_t v) { return v * 8u + v / 4u; };
	const uint32_t b = expand5(p & 31u);
	switch (format) {
	case D3DFMT_R5G6B5: {
		const uint32_t g = (p >> 5) & 63u;
		return 0xff000000u | (expand5(p >> 11) << 16) | ((g * 4u + g / 16u) << 8) | b;
	}
	case D3DFMT_A1R5G5B5:
	case D3DFMT_X1R5G5B5:
		return ((format == D3DFMT_X1R5G5B5 || p >= 32768u) ? 0xff000000u : 0u) |
		       (expand5((p >> 10) & 31u) << 16) | (expand5((p >> 5) & 31u) << 8) | b;
	case D3DFMT_A4R4G4B4:
	case D3DFMT_X4R4G4B4: {
		const uint32_t a = format == D3DFMT_X4R4G4B4 ? 255u : (p >> 12) * 17u;
		return (a << 24) | (((p >> 8) & 15u) * 17u << 16) | (((p >> 4) & 15u) * 17u << 8) | (p & 15u) * 17u;
	}
	case D3DFMT_L8: return 0xff000000u | p * 0x010101u;
	case D3DFMT_A8L8: return ((p >> 8) << 24) | (p & 255u) * 0x010101u;
	case D3DFMT_R8G8B8: return 0xff000000u | p;
	case D3DFMT_L16: return 0xff000000u | (p * 255u + 32767u) / 65535u * 0x010101u;
	case D3DFMT_V8U8: return 0x7f7f0000u | p;
	default: return 0u;
	}
}

static uint32_t ReferenceFromBgra8(D3DFORMAT format, uint32_t p)
{
	const uint32_t b = p & 255u, g = (p >> 8) & 255u, r = (p >> 16) & 255u, a = p >> 24;
	switch (format) {
	case D3DFMT_R5G6B5: return ((r / 8u) << 11) | ((g / 4u) << 5) | (b / 8u);
	case D3DFMT_A1R5G5B5:
	case D3DFMT_X1R5G5B5: return ((a / 128u) << 15) | ((r / 8u) << 10) | ((g / 8u) << 5) | (b / 8u);
	case D3DFMT_A4R4G4B4:
	case D3DFMT_X4R4G4B4: return ((a / 16u) << 12) | ((r / 16u) << 8) | ((g / 16u) << 4) | (b / 16u);
	case D3DFMT_L8: return r;
	case D3DFMT_A8L8: return (a << 8) | r;
	case D3DFMT_R8G8B8: return p & 0xffffffu;
	case D3DFMT_L16: return r * 257u;
	case D3DFMT_V8U8: return p & 0xffffu;
	default: return 0u;
	}
}

static bool CheckConversion(D3DFORMAT format, uint32_t packedBytes, bool toBgra,
                            uint32_t width, uint32_t height, bool mipPitch = false, uint32_t offset = 2u)
{
	const uint32_t srcBytes = toBgra ? packedBytes : 4u;
	const uint32_t dstBytes = toBgra ? 4u : packedBytes;
	const uint32_t srcPitch = mipPitch ? mc::gfx::CalcMipRowPitch(toBgra ? format : D3DFMT_A8R8G8B8, width) : width * srcBytes + 6u;
	const uint32_t dstPitch = mipPitch ? mc::gfx::CalcMipRowPitch(toBgra ? D3DFMT_A8R8G8B8 : format, width) : width * dstBytes + 6u;
	std::vector<uint8_t> src(offset + srcPitch * height);
	std::vector<uint8_t> dst(offset + dstPitch * height, 0xcdu);
	std::vector<uint8_t> expected(dst);
	for (uint32_t y = 0; y < height; ++y) {
		for (uint32_t x = 0; x < width; ++x) {
			const uint32_t index = y * width + x;
			const uint32_t p = srcBytes <= 2u ? index & ((1u << (8u * srcBytes)) - 1u) :
			                   (index * 0x01234567u) & (srcBytes == 3u ? 0xffffffu : 0xffffffffu);
			const uint32_t out = toBgra ? ReferenceToBgra8(format, p) : ReferenceFromBgra8(format, p);
			memcpy(src.data() + offset + y * srcPitch + x * srcBytes, &p, srcBytes);
			memcpy(expected.data() + offset + y * dstPitch + x * dstBytes, &out, dstBytes);
		}
	}
	const auto convert = toBgra ? mc::gfx::ConvertToBgra8 : mc::gfx::ConvertFromBgra8;
	convert(format, src.data() + offset, static_cast<int>(srcPitch), dst.data() + offset, static_cast<int>(dstPitch), width, height);
	return dst == expected;
}

static bool CheckTightRgb()
{
	SYSTEM_INFO info{};
	GetSystemInfo(&info);
	auto *page = static_cast<uint8_t *>(VirtualAlloc(nullptr, 2u * info.dwPageSize, MEM_RESERVE, PAGE_NOACCESS));
	if (!page) return false;
	bool ok = VirtualAlloc(page, info.dwPageSize, MEM_COMMIT, PAGE_READWRITE) != nullptr;
	if (ok) {
		for (const uint32_t w : {5u, 6u, 9u, 10u}) {
			auto *src = page + info.dwPageSize - w * 3u;
			memset(src, 0x7d, w * 3u);
			uint32_t dst[10]{};
			mc::gfx::ConvertToBgra8(D3DFMT_R8G8B8, src, static_cast<int>(w * 3u),
			                        reinterpret_cast<uint8_t *>(dst), static_cast<int>(w * 4u), w, 1u);
			for (uint32_t i = 0; i < w; ++i) ok &= dst[i] == 0xff7d7d7du;
		}
	}
	VirtualFree(page, 0, MEM_RELEASE);
	return ok;
}

int main()
{
	if (!CheckTightRgb()) return 1;
	struct Format { D3DFORMAT id; uint32_t bytes; };
	constexpr Format formats[] = {
		{D3DFMT_R5G6B5, 2}, {D3DFMT_A1R5G5B5, 2}, {D3DFMT_X1R5G5B5, 2},
		{D3DFMT_A4R4G4B4, 2}, {D3DFMT_X4R4G4B4, 2}, {D3DFMT_L8, 1},
		{D3DFMT_A8L8, 2}, {D3DFMT_R8G8B8, 3},
		{D3DFMT_L16, 2}, {D3DFMT_V8U8, 2}
	};
	// Sampled textures need every D3D9 channel, render targets keep the format they are drawn in.
	if (mc::gfx::GetFormatInfo(D3DFMT_L16, false).srvFmt != DXGI_FORMAT_R16G16B16A16_UNORM ||
	    mc::gfx::GetFormatInfo(D3DFMT_V8U8, false).srvFmt != DXGI_FORMAT_R8G8B8A8_SNORM ||
	    mc::gfx::GetFormatInfo(D3DFMT_L16, true).texFmt != DXGI_FORMAT_R16_UNORM ||
	    mc::gfx::GetFormatInfo(D3DFMT_V8U8, true).texFmt != DXGI_FORMAT_R8G8_SNORM) {
		std::printf("FAIL L16 or V8U8 storage\n");
		return 1;
	}
	for (const auto &format : formats) {
		for (const bool toBgra : {true, false}) {
			for (const uint32_t width : {1u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 15u, 16u, 17u, 23u, 257u}) {
				if (!CheckConversion(format.id, format.bytes, toBgra, width, width == 257u ? 256u : 5u) ||
				    !CheckConversion(format.id, format.bytes, toBgra, width, 2u, false, 1u)) {
					std::printf("FAIL format=%u toBgra=%d width=%u\n", static_cast<unsigned>(format.id), toBgra, width);
					return 1;
				}
			}
			for (uint32_t mip = 0; mip <= 8u; ++mip) {
				const uint32_t w = 257u >> mip;
				const uint32_t h = (std::max)(1u, 129u >> mip);
				if (!CheckConversion(format.id, format.bytes, toBgra, w, h, true)) {
					std::printf("FAIL format=%u toBgra=%d mip=%u\n", static_cast<unsigned>(format.id), toBgra, mip);
					return 1;
				}
			}
		}
	}
	std::puts("Packed texture formats: PASS");

	// GetFormatInfo() falls back to 4-byte BGRA for anything it does not know. That fallback keeps
	// size math safe, but a texture created from it is silently wrong: D3D9 formats the bridge has no
	// mapping for must be distinguishable from formats that use the same physical storage.
	const D3DFORMAT supported[] = {
		D3DFMT_A8R8G8B8, D3DFMT_X8R8G8B8, D3DFMT_A8B8G8R8, D3DFMT_X8B8G8R8, D3DFMT_R8G8B8,
		D3DFMT_R5G6B5, D3DFMT_A1R5G5B5, D3DFMT_X1R5G5B5, D3DFMT_A4R4G4B4, D3DFMT_X4R4G4B4,
		D3DFMT_A8, D3DFMT_L8, D3DFMT_A8L8, D3DFMT_L16, D3DFMT_G16R16, D3DFMT_A16B16G16R16,
		D3DFMT_A2B10G10R10, D3DFMT_V8U8, D3DFMT_Q8W8V8U8,
		D3DFMT_R16F, D3DFMT_G16R16F, D3DFMT_A16B16G16R16F, D3DFMT_R32F, D3DFMT_G32R32F, D3DFMT_A32B32G32R32F,
		D3DFMT_DXT1, D3DFMT_DXT2, D3DFMT_DXT3, D3DFMT_DXT4, D3DFMT_DXT5,
		D3DFMT_D24S8, D3DFMT_D24X8, D3DFMT_D24X4S4, D3DFMT_D32, D3DFMT_D16, D3DFMT_D16_LOCKABLE,
	};
	for (const D3DFORMAT id : supported) {
		if (!mc::gfx::GetFormatInfo(id, false).isKnown) {
			std::printf("FAIL format=0x%X must stay emulated\n", static_cast<unsigned>(id));
			return 1;
		}
	}
	// uint32_t here, not D3DFORMAT: MAKEFOURCC() yields a DWORD and C++ refuses the implicit
	// int -> enum conversion of a non-enumerator value.
	const uint32_t unsupported[] = {
		static_cast<uint32_t>(D3DFMT_YUY2), static_cast<uint32_t>(D3DFMT_UYVY),
		static_cast<uint32_t>(D3DFMT_P8), static_cast<uint32_t>(D3DFMT_A8P8),
		static_cast<uint32_t>(D3DFMT_A2R10G10B10), static_cast<uint32_t>(D3DFMT_Q16W16V16U16),
		static_cast<uint32_t>(D3DFMT_L6V5U5), static_cast<uint32_t>(D3DFMT_A2W10V10U10),
		static_cast<uint32_t>(MAKEFOURCC('D', 'F', '2', '4')),
	};
	for (const uint32_t raw : unsupported) {
		const D3DFORMAT id = static_cast<D3DFORMAT>(raw);
		if (mc::gfx::GetFormatInfo(id, false).isKnown) {
			std::printf("FAIL format=0x%X must be marked unmapped\n", static_cast<unsigned>(raw));
			return 1;
		}
		if (mc::gfx::GetFormatInfo(id, false).bytesPerPixel != 4) {
			std::printf("FAIL format=0x%X fallback size math changed\n", static_cast<unsigned>(raw));
			return 1;
		}
	}
	using namespace mc::gfx;
	for (unsigned i = 0; i < 2; ++i) {
		LogUnmappedFormat("test", D3DFMT_YUY2, UnmappedFormatAction::RefuseCapability);
		LogUnmappedFormat("test", D3DFMT_YUY2, UnmappedFormatAction::RefuseSampledTexture);
	}
	if (mc::logCount != 2) return 1;
	for (unsigned i = 0; i < 64; ++i)
		LogUnmappedFormat("test", static_cast<D3DFORMAT>(0x2000u + i), UnmappedFormatAction::UseCompatibilityStorage);
	if (mc::logCount != 16) return 1;
	std::puts("Format support table: PASS");
	return 0;
}
