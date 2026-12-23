// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
// Regression test for Bug #1: D3D9 Device-Loss recovery state machine (Healthy -> LostCooldown -> NotReset -> Reset)
// plus real WARP cross-device resource recreation verification.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>

#pragma comment(lib, "d3d11.lib")

#include "gfx/device_loss_policy.h"
#include "gfx/texture_device_loss.h"

namespace {

int g_fails = 0;

void Check(bool cond, const char *msg)
{
	if (!cond) {
		++g_fails;
		std::printf("FAIL: %s\n", msg);
	}
}

void TestStateMachine()
{
	using namespace mc::gfx;
	DeviceLossRecoveryState st{};
	Check(st.EvaluateCooperativeLevel(1000ull) == D3D_OK, "Fresh state must return D3D_OK");
	Check(!st.CanAttemptReset(1000ull), "Healthy state must not request loss recovery reset");

	// Confirmed TDR #1 at t=1000ms -> cooldown for 250ms -> NotReset -> Reset -> Healthy.
	Check(st.OnDeviceLost(1000ull), "First TDR must allow recovery");
	Check(st.EvaluateCooperativeLevel(1050ull) == D3DERR_DEVICELOST, "Within cooldown must return DEVICELOST");
	Check(!st.CanAttemptReset(1050ull), "Within cooldown must not attempt reset yet");
	Check(st.EvaluateCooperativeLevel(1250ull) == D3DERR_DEVICENOTRESET, "After 250ms cooldown must transition to DEVICENOTRESET");
	Check(st.CanAttemptReset(1250ull), "NotReset must allow Reset recovery");
	st.OnResetSucceeded();
	Check(st.EvaluateCooperativeLevel(1300ull) == D3D_OK && st.recoveryGen == 1u, "Reset success must restore Healthy");

	// Confirmed TDR #2 within 60s window -> still allowed (max 2 recoveries in 60s).
	// Also verify CreateTexture race: SimThread EvaluateCooperativeLevel records TDR #2 first,
	// then RenderThread HandleDeviceLoss calls RecordDeviceLossOnce 15ms later without double-counting to PermanentFail.
	Check(st.RecordDeviceLossOnce(5000ull), "Second TDR within 60s must still allow recovery");
	Check(st.RecordDeviceLossOnce(5015ull), "Duplicate HandleDeviceLoss for same TDR #2 must not double-count into PermanentFail");
	Check(st.lossesInWindow == 2u, "lossesInWindow must remain 2 after idempotent RecordDeviceLossOnce");
	Check(st.EvaluateCooperativeLevel(5300ull) == D3DERR_DEVICENOTRESET, "Second TDR transitions to DEVICENOTRESET");
	st.OnResetSucceeded();
	Check(st.EvaluateCooperativeLevel(5400ull) == D3D_OK && st.recoveryGen == 2u, "Second recovery restores Healthy");

	// Confirmed TDR #3 within the same 60s window -> PermanentFail (no infinite reset loop).
	Check(!st.OnDeviceLost(10000ull), "Third TDR within 60s must enter PermanentFail");
	Check(st.EvaluateCooperativeLevel(15000ull) == D3DERR_DEVICELOST, "PermanentFail stays DEVICELOST");
	Check(!st.CanAttemptReset(15000ull), "PermanentFail forbids further resets");

	// Fresh state: after >=60s healthy window, recovery budget resets cleanly.
	DeviceLossRecoveryState st2{};
	Check(st2.OnDeviceLost(1000ull), "Window reset: TDR 1");
	st2.OnResetSucceeded();
	Check(st2.OnDeviceLost(2000ull), "Window reset: TDR 2");
	st2.OnResetSucceeded();
	Check(st2.OnDeviceLost(70000ull), "TDR after 60s healthy window must reset attempt budget");
	Check(st2.EvaluateCooperativeLevel(70300ull) == D3DERR_DEVICENOTRESET, "Post-window TDR transitions to NotReset");

	// A driver that is still restarting fails several Resets after one loss. None of them is a new loss.
	DeviceLossRecoveryState st3{};
	Check(st3.OnDeviceLost(1000ull), "Failed resets: TDR 1");
	uint64_t now = 1000ull;
	for (int i = 0; i < 5; ++i) {
		now += DeviceLossRecoveryState::kCooldownMs;
		Check(st3.CanAttemptReset(now), "Failed resets: another attempt is allowed after the cooldown");
		Check(st3.OnResetFailed(now), "Failed resets: a failed Reset keeps recovery possible");
		Check(st3.EvaluateCooperativeLevel(now) == D3DERR_DEVICELOST, "Failed resets: cooldown restarts");
	}
	Check(st3.lossesInWindow == 1u, "Failed resets: only the TDR counts");
	st3.OnResetSucceeded();
	Check(st3.OnDeviceLost(now + 1000ull), "Failed resets: TDR 2 still recovers");
	st3.OnResetSucceeded();
	Check(!st3.OnDeviceLost(now + 2000ull), "Failed resets: TDR 3 within 60s still gives up");
	Check(!st3.OnResetFailed(now + 3000ull) && st3.EvaluateCooperativeLevel(now + 9000ull) == D3DERR_DEVICELOST,
	      "Failed resets: a failed Reset cannot leave PermanentFail");

	// A driver that never comes back: the game retries every cooldown until the budget runs out.
	DeviceLossRecoveryState dead{};
	Check(dead.OnDeviceLost(1000ull), "Dead driver: TDR");
	uint32_t attempts = 0u;
	uint64_t clock = 1000ull;
	for (bool retry = true; retry && attempts < 10000u; ++attempts) {
		clock += DeviceLossRecoveryState::kCooldownMs;
		if (!dead.CanAttemptReset(clock)) break;
		retry = dead.OnResetFailed(clock);
	}
	Check(attempts >= DeviceLossRecoveryState::kMaxFailedResets && attempts < 200u, "Dead driver: the attempts end");
	Check(clock - 1000ull >= DeviceLossRecoveryState::kFailedResetMs, "Dead driver: but not before the time budget");
	Check(dead.phase == DeviceLossPhase::kPermanentFail && !dead.CanAttemptReset(clock + 60000ull) &&
	      dead.EvaluateCooperativeLevel(clock + 60000ull) == D3DERR_DEVICELOST, "Dead driver: no Reset is asked for any more");

	// A slow driver: failures for 20 s, then success. The next loss starts with a full budget.
	DeviceLossRecoveryState slow{};
	slow.OnDeviceLost(1000ull);
	for (clock = 1250ull; clock < 21000ull; clock += DeviceLossRecoveryState::kCooldownMs)
		Check(slow.OnResetFailed(clock), "Slow driver: 20 seconds of failures are tolerated");
	slow.OnResetSucceeded();
	Check(slow.phase == DeviceLossPhase::kHealthy && slow.failedResets == 0u, "Slow driver: success clears the failures");
	Check(slow.OnDeviceLost(40000ull) && slow.OnResetFailed(60000ull), "Slow driver: old failures do not count again");

	// A minimized game: few attempts spread over minutes.
	DeviceLossRecoveryState idle{};
	idle.OnDeviceLost(1000ull);
	Check(idle.OnResetFailed(2000ull) && idle.OnResetFailed(600000ull), "Rare attempts: time alone does not end recovery");
}

void TestTextureLossResetAndWarpCrossDevice()
{
	using Microsoft::WRL::ComPtr;
	mc::gfx::TextureDeviceLoss tdl{};
	struct FakeDev { HRESULT GetDeviceRemovedReason() { return DXGI_ERROR_DEVICE_HUNG; } } fake{};
	Check(tdl.Observe(&fake, DXGI_ERROR_DEVICE_REMOVED) && FAILED(tdl.Reason()), "TextureDeviceLoss observes TDR");
	tdl.Reset();
	Check(tdl.Reason() == S_OK, "TextureDeviceLoss::Reset clears latched reason for new device");

	// Verify creating a second WARP D3D11Device after releasing device #1 produces valid textures/buffers.
	ComPtr<ID3D11Device> dev1, dev2;
	ComPtr<ID3D11DeviceContext> ctx1, ctx2;
	Check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
	                                  D3D11_SDK_VERSION, &dev1, nullptr, &ctx1)), "WARP device #1 create");
	dev1.Reset(); ctx1.Reset();
	Check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
	                                  D3D11_SDK_VERSION, &dev2, nullptr, &ctx2)), "WARP device #2 create after teardown");
	D3D11_TEXTURE2D_DESC td{ 4u, 4u, 1u, 1u, DXGI_FORMAT_B8G8R8A8_UNORM, { 1u, 0u },
	                         D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0u, 0u };
	uint32_t px[16]{};
	for (uint32_t &p : px) p = 0xFF112233u;
	D3D11_SUBRESOURCE_DATA init{ px, 16u, 0u };
	ComPtr<ID3D11Texture2D> tex2;
	Check(dev2 && SUCCEEDED(dev2->CreateTexture2D(&td, &init, &tex2)), "Rebuilt texture on device #2 succeeds");
}

void TestTex2DPoolBudgetPolicy()
{
	using namespace mc::gfx;
	Check(ComputeTex2DPoolMaxBytes(128u, 2000u) == (16ull << 20), "Intel UHD 128MB caps Tex2DPool at 16 MB");
	Check(ComputeTex2DPoolMaxBytes(512u, 2000u) == (16ull << 20), "512MB iGPU caps Tex2DPool at 16 MB");
	Check(ComputeTex2DPoolMaxBytes(8192u, 450u) == (16ull << 20), "Soft VA pressure (<600 MB) caps Tex2DPool at 16 MB");
	Check(ComputeTex2DPoolMaxBytes(8192u, 200u) == 0ull, "Critical VA (<260 MB) disables Tex2DPool caching");
	Check(ComputeTex2DPoolMaxBytes(8192u, 2000u) == (128ull << 20), "Healthy desktop GPU keeps 128 MB Tex2DPool");
	Check(ComputeTex2DPoolMaxBytes(0u, 0u) == (128ull << 20), "Unknown VRAM/VA defaults to 128 MB Tex2DPool");

	Check(ComputeRawPoolMaxBytes(2000u) == (64u << 20), "Healthy VA keeps 64 MB RawByteBuf pool");
	Check(ComputeRawPoolMaxBytes(0u) == (64u << 20), "Unknown VA defaults to 64 MB RawByteBuf pool");
	Check(ComputeRawPoolMaxBytes(517u) == (8u << 20), "Soft VA pressure (<550 MB) caps RawByteBuf pool at 8 MB");
	Check(ComputeRawPoolMaxBytes(216u) == 0u, "Critical VA (<260 MB) disables RawByteBuf caching");

	Check(ComputeTdrDemoteLevel(5u) == 3u, "2 TDRs at L5 skips no-op L4 and demotes to L3 (no Replay)");
	Check(ComputeTdrDemoteLevel(4u) == 3u, "2 TDRs at L4 demotes to L3");
	Check(ComputeTdrDemoteLevel(3u) == 2u, "2 TDRs at L3 demotes to L2 (passthrough)");
	Check(ComputeTdrDemoteLevel(2u) == 1u, "2 TDRs at L2 demotes to L1");
	Check(ComputeTdrDemoteLevel(1u) == 1u, "L1 stays at L1");
}

} // namespace

int main()
{
	TestStateMachine();
	TestTextureLossResetAndWarpCrossDevice();
	TestTex2DPoolBudgetPolicy();
	if (g_fails != 0) {
		std::printf("device_loss_recovery: FAILED (%d)\n", g_fails);
		return 1;
	}
	std::printf("device_loss_recovery: PASS\n");
	return 0;
}
