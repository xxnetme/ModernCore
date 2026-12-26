// Copyright (c) 2026 Softik Inquisitor (https://t.me/softik_inquisitor). SPDX-License-Identifier: CC-BY-NC-SA-4.0 (see LICENSE).
#pragma once

#include <stdint.h>

namespace mc::gta {

// GTA:SA 1.0 US verified addresses (gtasa-pc-matching)
constexpr uintptr_t kRasterReadReturn         = 0x004CA151u;
constexpr uintptr_t kExeCheckA                 = 0x0082457Cu;
constexpr uintptr_t kExeCheckB                 = 0x008245BCu;
constexpr uint16_t  kExeCheckVal               = 0x94BFu;
constexpr uintptr_t kRadmirActivatePatchSite   = 0x00747FAAu;
constexpr uintptr_t kRwD3D9DynVbReleaseSite    = 0x007F5A32u; // RwD3D9DynamicVertexBufferCreate: test esi,esi; je +0x2E; mov eax,[esi+8] (stops before 0x7F5A39!)

// Main loop & timing
constexpr uintptr_t kIdle                      = 0x0053E920u;
constexpr uintptr_t kIdleLastTickTime          = 0x00B72CA8u;
constexpr uintptr_t kIdleGameProcessCall       = 0x0053E981u;
constexpr uintptr_t kIdleAudioServiceCall      = 0x0053E98Bu;
constexpr uintptr_t kAudioEngine               = 0x00B6BC90u;
constexpr uintptr_t kAudioEngineService        = 0x00507750u;
constexpr uintptr_t kIdleMouseSetPosCall       = 0x0053E9F1u;
constexpr uintptr_t kConstructRenderList       = 0x005556E0u;
constexpr uintptr_t kIdleConstructRenderCall   = 0x0053E9F9u;
constexpr uintptr_t kIdleProcessPedsAfterPreRenderCall = 0x0053EA03u;
constexpr uintptr_t kIdleRenderEffectsCall     = 0x0053EAD3u;
constexpr uintptr_t kSceneRenderRoadsCall      = 0x0053DFD3u;
constexpr uintptr_t kSceneRenderObjectsCall    = 0x0053DFDDu; // CRenderer::RenderEverythingBarRoads
constexpr uintptr_t kEntityRenderSignCall      = 0x005342F9u; // CCustomRoadsignMgr::RenderRoadsignAtomic
constexpr uintptr_t kDeActivateDirectional     = 0x00735C70u;
constexpr uintptr_t kSetAmbientColours         = 0x00735D30u;
constexpr uintptr_t kRsGlobalMaximumWidth      = 0x00C17044u;
constexpr uintptr_t kRsGlobalMaxFps            = 0x00C1704Cu;

// InitializeScene loads RsGlobal and passes the cached dimensions to both RwRasterCreate calls.
constexpr uintptr_t kSceneCameraExtentLoadRva  = 0x1BD61Au;
constexpr uintptr_t kSceneColorRasterCallRva   = 0x1BD643u;
constexpr uintptr_t kSceneDepthRasterCallRva   = 0x1BD651u;
constexpr uintptr_t kRwRasterCreateRva         = 0x3FB230u;

constexpr uintptr_t kTimerUpdate               = 0x00561B10u;
constexpr uintptr_t kTimerFrameCounter         = 0x00B7CB4Cu;
constexpr uintptr_t kTimerGameFps              = 0x00B7CB50u;
constexpr uintptr_t kTimerTimeStepNonClipped   = 0x00B7CB58u;
constexpr uintptr_t kTimerTimeStep             = 0x00B7CB5Cu;
constexpr uintptr_t kTimerTimeMs               = 0x00B7CB84u;
constexpr uintptr_t kPrefsFrameLimiter         = 0x00BA6794u;
constexpr uintptr_t kFrontEndMenuActive        = 0x00BA67A4u;

// CFallingGlassPane::Update calls CrossProduct once for each basis axis.
constexpr uintptr_t kGlassPaneSpinBlock        = 0x0071AAAEu;
constexpr uintptr_t kGlassPaneSpinCalls[]      = { 0x0071AABAu, 0x0071AAE5u, 0x0071AB24u };
constexpr uintptr_t kGlassPaneCrossProduct     = 0x0059C730u;

// Model info & FLA-relocatable probes
constexpr uintptr_t kModelInfoPtrsDefault      = 0x00A9B0C8u;
constexpr uintptr_t kModelInfoMovzxOp          = 0x005343F7u; // 0xB7 = uint16 (FLA), 0xBF = int16
constexpr uintptr_t kModelInfoPtrLoadImm       = 0x005343FDu; // imm32 pointer to CBaseModelInfo**
constexpr uintptr_t kModelInfoCountCmpOp       = 0x004C5956u; // 81 F9 <imm32>
constexpr uintptr_t kModelInfoCountImm         = 0x004C5958u;
constexpr uintptr_t kModelInfoGetPtrsSite      = 0x00403DA4u; // 8B 04 85 <imm32> CModelInfo::GetModelInfo

// Pool layout probe sites inside CEntity::RegisterReference (FLA-relocatable)
constexpr uintptr_t kRefProbePedPoolLoad       = 0x00571BC3u; // 8B 3D <pool>
constexpr uintptr_t kRefProbePedStrideImul     = 0x00571BD2u; // 69 DB <stride>
constexpr uintptr_t kRefProbePedStrideSub      = 0x00571BE0u; // 81 EB <stride>
constexpr uintptr_t kRefProbeObjPoolLoad       = 0x00571C51u; // 8B 1D <pool>
constexpr uintptr_t kRefProbeObjStrideImul     = 0x00571C60u; // 69 FF <stride>
constexpr uintptr_t kRefProbeObjStrideSub      = 0x00571C6Eu; // 81 EF <stride>
constexpr uintptr_t kRefProbeVehPoolLoad       = 0x00571C0Eu; // 8B 1D <pool>
constexpr uintptr_t kRefProbeVehStrideImul     = 0x00571C1Cu; // 69 FF <stride>
constexpr uintptr_t kRefProbeVehStrideSub      = 0x00571C2Bu; // 81 EF <stride>

// CStreaming::Update calls the incremental loader before checking collision streaming.
constexpr uintptr_t kRequestModel              = 0x004087E0u;
constexpr uintptr_t kStreamingUpdate           = 0x0040E670u;
constexpr uintptr_t kLoadRequestedCall         = 0x0040E7FBu;
constexpr uintptr_t kLoadRequestedModels       = 0x0040E3A0u;
constexpr uintptr_t kRequestedModelsBody       = 0x015670A0u;
constexpr uintptr_t kLoadAllCountRead          = 0x0040EA2Eu;
constexpr uintptr_t kNumModelsRequested        = 0x008E4CB8u;
constexpr uintptr_t kCurrArea                  = 0x00B72914u;
constexpr uintptr_t kStreamingDisabled         = 0x009654B0u;
constexpr uintptr_t kStreamingScene            = 0x009654BDu;
constexpr uintptr_t kStreamingLoadAll          = 0x00965538u;

constexpr uintptr_t kScriptLoadAllModels       = 0x00483DDBu;

// Renderer & visibility
constexpr uintptr_t kVisibleSuperLodsCount     = 0x00B76838u;
constexpr uintptr_t kInVisibleEntitiesCount    = 0x00B7683Cu;
constexpr uintptr_t kVisibleLodsCount          = 0x00B76840u;
constexpr uintptr_t kVisibleEntitiesCount      = 0x00B76844u;
constexpr uintptr_t kInVisibleEntitiesArray    = 0x00B745D8u;
constexpr uintptr_t kVisibleSuperLodsArray     = 0x00B74830u;
constexpr uintptr_t kVisibleLodsArray          = 0x00B748F8u;
constexpr uintptr_t kVisibleEntitiesArray      = 0x00B75898u;
constexpr uintptr_t kPreRenderListLoads[4]     = { 0x00553920u, 0x00553941u, 0x00553962u, 0x00553983u };
constexpr uintptr_t kAddEntityToRenderList     = 0x005534B0u;
constexpr uintptr_t kPedPoolPtr                = 0x00B74490u;
constexpr uintptr_t kObjectPoolPtr             = 0x00B7449Cu;

// Camera, clamps, weapons & input
constexpr uintptr_t kTheCamera                 = 0x00B6F028u;
constexpr uintptr_t kCamClampRot               = 0x008CCC78u;
constexpr uintptr_t kCamClampTrans             = 0x008CCC7Cu;
constexpr uintptr_t kCamTargetSmoothFcompSite  = 0x005273F1u; // fcomp dword ptr [0x00858CC4] (0.2f = 4ms reset threshold)
constexpr uintptr_t kCamTargetSmoothStockThresh = 0x00858CC4u;
constexpr uintptr_t kMouseAccelVert            = 0x00B6EC18u;
constexpr uintptr_t kMouseAccelHorz            = 0x00B6EC1Cu;
constexpr uintptr_t kMousePointerXInvert       = 0x00BA6744u;
constexpr uintptr_t kMousePointerYInvert       = 0x00BA6745u;
constexpr uintptr_t kPadUpdateMouse            = 0x0053F3C0u;
constexpr uintptr_t kNewMouseState             = 0x00B73418u;
constexpr uintptr_t kPadMouseDeltaX            = 0x00B73424u;
constexpr uintptr_t kPadMouseDeltaY            = 0x00B73428u;
constexpr uintptr_t kPadActiveState            = 0x00B73458u; // CPad::Pads[0] (+0x10E = bDisablePlayerControls)
constexpr uintptr_t kPadMouseLock1             = 0x0053F417u;
constexpr uintptr_t kPadMouseLock2             = 0x0053F41Fu;
constexpr uintptr_t kPadMouseLock3             = 0x00541DF5u;
constexpr uintptr_t kPadClearMouseHistory      = 0x00541BD0u;
constexpr uintptr_t kRsMouseSetPos             = 0x006194A0u;
constexpr uintptr_t kPsGlobalPtr               = 0x00C17054u;
constexpr uintptr_t kGameState                 = 0x00C8D4C0u;
constexpr uintptr_t kPlayersArrayPed           = 0x00B7CD98u;
constexpr uintptr_t kLocalPlayerIndex          = 0x00B7CD74u; // uint8_t index into kPlayersArrayPed (valid 0..1)
constexpr uintptr_t kLocalPedPtr               = 0x00B6F5F0u;
constexpr uintptr_t kLocalVehPtr               = 0x00BA18FCu;
constexpr uintptr_t kWeaponFireInstantHit      = 0x0073FB10u;

// World physics & entity priority budget hooks
constexpr uintptr_t kGameProcessWorldCall      = 0x0053C095u; // E8 -> CWorld::Process
constexpr uintptr_t kWorldProcessFn            = 0x005684A0u;
constexpr uintptr_t kWorldProcessControlCall   = 0x0056863Bu; // 8B 06 8B CE FF 50 28 -> entity->ProcessControl() in CWorld::Process Pass 1
constexpr uintptr_t kAutoSkipPhysicsCall       = 0x006B2108u; // E8 -> CPhysical::SkipPhysics
constexpr uintptr_t kPhysicalSkipPhysicsFn     = 0x005433B0u;
constexpr uintptr_t kAutoProcessControlFn      = 0x006B1880u;
constexpr uintptr_t kPhysProcessColFn          = 0x0054DFB0u;
constexpr uintptr_t kPhysProcessShiftFn        = 0x0054DB10u;
constexpr uintptr_t kEntityUpdateRwMatFn       = 0x00446F90u;
constexpr uintptr_t kEntityUpdateRwFrameFn     = 0x00532B00u;

// SSE2 CMatrix / Transform / HAnim hooks
constexpr uintptr_t kMatrixUpdateRw            = 0x0059AD70u;
constexpr uintptr_t kMatrixSetRotateXOnly      = 0x0059AFA0u;
constexpr uintptr_t kMatrixSetRotateYOnly      = 0x0059AFE0u;
constexpr uintptr_t kMatrixSetRotateZOnly      = 0x0059B020u;
constexpr uintptr_t kMatrixSetRotateX          = 0x0059B060u;
constexpr uintptr_t kMatrixSetRotateY          = 0x0059B0A0u;
constexpr uintptr_t kMatrixSetRotateZ          = 0x0059B0E0u;
constexpr uintptr_t kMatrixInvert              = 0x0059B920u;
constexpr uintptr_t kMatrixMul                 = 0x0059BE30u;
constexpr uintptr_t kQuatSlerp                 = 0x0059C300u;
constexpr uintptr_t kCrossProduct              = 0x0059C730u;
constexpr uintptr_t kMatrixMulVec              = 0x0059C890u;
constexpr uintptr_t kTransformPoint            = 0x0054ECE0u;
constexpr uintptr_t kTransformPoints           = 0x0054ED20u;
constexpr uintptr_t kHAnimIDGetIndex           = 0x007C51A0u;
constexpr uintptr_t kHAnimStdKeyFrameToMatrix  = 0x007C5B80u;

// RenderWare global lighting (gtasa-pc-matching: src/Game/RwStuff/lights.cpp, verified in exe)
constexpr uintptr_t kLightAmbient              = 0x00C886E8u; // RpLight *pAmbient
constexpr uintptr_t kLightDirect               = 0x00C886ECu; // RpLight *pDirect
constexpr uintptr_t kLightExtraDirs            = 0x00C886F0u; // RpLight *pExtraDirectionals[6] (point lights near an entity)

// CPointLights::GenerateLightsAffectingObject: live array references, including limit-adjusted clients.
constexpr uintptr_t kPointLightAdd            = 0x007000E0u; // CPointLights::AddLight
constexpr uintptr_t kPointLightPosLoad        = 0x006FFBFEu; // fld [esi + aLights.pos.x]
constexpr uintptr_t kPointLightTypeLoad       = 0x006FFBE6u; // mov cl, [esi + aLights.type]
constexpr uintptr_t kPointLightCountLoad      = 0x006FFE4Bu; // mov ecx, [NumLights]

// RenderWare leaf pipelines & geometry lifecycle
constexpr uintptr_t kEntityCreateRwObject      = 0x00533D30u;
constexpr uintptr_t kEntityAttachToRwObject    = 0x00533ED0u;
constexpr uintptr_t kEntityDetachFromRwObject  = 0x00533FB0u;
constexpr uintptr_t kEntityDeleteRwObject      = 0x00534030u;
constexpr uintptr_t kGetAnimHierarchyFromSkinClump = 0x00734A40u;
constexpr uintptr_t kRwMatrixMultiply          = 0x007F18B0u;
constexpr uintptr_t kRwMatrixCreate            = 0x007F2A50u;
constexpr uintptr_t kActiveFxSystems            = 0x00A9AE8Cu;
constexpr uintptr_t kFxAddActiveSystem          = 0x004A9799u;
constexpr uintptr_t kFxCopyParentMatrix         = 0x004AA890u;
constexpr uintptr_t kRpGeometryDestroy         = 0x0074CCC0u;
constexpr uintptr_t kRpClumpRender             = 0x00749B20u;
constexpr uintptr_t kCVehicleRender            = 0x006D0E60u;
constexpr uintptr_t kCObjectRender             = 0x0059F180u;
constexpr uintptr_t kCPedRenderWeapon          = 0x005E6320u;
constexpr uintptr_t kCPedRender                = 0x005E7680u;
constexpr uintptr_t kPedGroundColLitLerp       = 0x005E29A9u; // CPed ground probe: movzx eax, [esp+0x89] (colpoint lighting, smoothed path)
constexpr uintptr_t kPedGroundColLitDirect     = 0x005E2A13u; // same load, direct-assign path
constexpr uintptr_t kRwResEntryDestroy         = 0x004C9990u;
constexpr uintptr_t kRwFrameGetLtm             = 0x007F0990u;
constexpr uintptr_t kRwD3D9RenderStateFlush    = 0x007FC200u;
constexpr uintptr_t kRwD3D9DirtyRsCount        = 0x00C9A5ECu;
constexpr uintptr_t kRwD3D9DirtyTssCount       = 0x00C9A5F0u;
constexpr uintptr_t kRwD3D9GetRasterStage      = 0x007FDE50u; // _rwD3D9RWGetRasterStage(RwUInt32 stage)
constexpr uintptr_t kRwD3D9LastFvf             = 0x008E2440u; // LastFVF cache (0xFFFFFFFF = invalidated)
constexpr uintptr_t kRwD3D9LastVertexDecl      = 0x008E2444u; // LastVertexDeclaration cache (0xFFFFFFFF = invalidated)
constexpr uintptr_t kRwD3D9LastVertexShader    = 0x008E2448u; // LastVertexShader cache (RwD3D9SetVertexShader 0x007F9FB0)
constexpr uintptr_t kRwD3D9LastPixelShader     = 0x008E244Cu; // LastPixelShader cache (RwD3D9SetPixelShader 0x007F9FF0)
constexpr uintptr_t kRwD3D9RasterExtOffset     = 0x00B4E9E0u;
constexpr uintptr_t kRwD3D9Device              = 0x00C97C28u;
constexpr uintptr_t kRwD3D9GetVertexShader     = 0x0075EED0u; // cached lookup by key, builds and assembles on a miss
constexpr uintptr_t kRwD3D9VertexShaderCache   = 0x00C926F8u; // 256 entries sorted by key
constexpr uintptr_t kRwD3D9VertexShaderCount   = 0x00C94BF8u;
constexpr uintptr_t kSceneCamera               = 0x00C1703Cu; // Scene.m_pCamera (RwCamera *)
constexpr uintptr_t kPostFxFrontRaster         = 0x00C402D8u; // CPostEffects::pRasterFrontBuffer
constexpr uintptr_t kPostFxSetupBackBuffer     = 0x007043D0u; // CPostEffects::SetupBackBufferVertex()
constexpr uintptr_t kRwEngineInstance          = 0x00C97B24u;
constexpr uintptr_t kRxPipelineGlobalsOffset   = 0x00C9BC60u;
constexpr uintptr_t kRxPipelineCreate          = 0x008057B0u;
constexpr uintptr_t kRxPipelineCreateResume    = 0x008057B5u;
constexpr uintptr_t kExtraVertColPluginOff     = 0x008D12BCu;
constexpr uintptr_t kDnBalanceParam            = 0x008D12C0u;
constexpr uintptr_t kCarEnvMapPluginOff        = 0x008D12C4u; // CCustomCarEnvMapPipeline::ms_envMapPluginOffset
constexpr uintptr_t kCarSpecMapPluginOff       = 0x008D12CCu; // CCustomCarEnvMapPipeline::ms_specularMapPluginOffset
constexpr uintptr_t kCarEnvMapLightMult        = 0x008D12D0u; // CCustomCarEnvMapPipeline::m_EnvMapLightingMult
constexpr uintptr_t kVisAtomicPluginOff        = 0x008D608Cu; // CVisibilityPlugins::ms_atomicPluginOffset
constexpr uintptr_t kFxQualityAddr             = 0x00A9AE54u; // g_fx.m_nFxQuality (0=Low..3=VeryHigh)

constexpr uintptr_t kDefaultRenderCB           = 0x00756DF0u;
constexpr uintptr_t kD3D9AtomicAllInOne        = 0x007575F0u;
constexpr uintptr_t kD3D9DefaultInstance       = 0x007578C0u;
constexpr uintptr_t kD3D9DefaultReinstance     = 0x00758270u;
constexpr uintptr_t kSkinD3D9AtomicAllInOne    = 0x007C7B90u;
constexpr uintptr_t kSkinGlobalsAtomicOff      = 0x00C978A4u;
constexpr uintptr_t kSkinGlobalsGeomOff        = 0x00C978A8u;
constexpr uintptr_t kBuildingDnRenderCB        = 0x005D6480u;
constexpr uintptr_t kBuildingRenderCB          = 0x005D77D0u;
constexpr uintptr_t kCarEnvMapRenderCB         = 0x005D9900u;
constexpr uintptr_t kMatFxRenderCB             = 0x00815C20u; // _rpMatFXD3D9AtomicMatFXDefaultRender
constexpr uintptr_t kMatFxMaterialPluginOff    = 0x00C9AB74u; // rpMatFXMaterialDataOffset

// World collision sectors (gtasa-pc-matching: CWorld::ms_aSectors / ms_aRepeatSectors)
constexpr uintptr_t kWorldSectors              = 0x00B7D0B8u; // 120 x 120 CSector (8B each)
constexpr uintptr_t kWorldRepeatSectors        = 0x00B992B8u; // 16 x 16 CRepeatSector (12B each)
constexpr uintptr_t kWorldGetIsLineOfSightClear = 0x0056A490u; // CWorld::GetIsLineOfSightClear (FLA-patched)

// World-space RwIm3D entry points
constexpr uintptr_t kRwIm3DTransform           = 0x007EF450u;
constexpr uintptr_t kRwIm3DEnd                 = 0x007EF520u;
constexpr uintptr_t kRwIm3DRenderIndexedPrim   = 0x007EF550u;
constexpr uintptr_t kRwIm3DRenderPrim          = 0x007EF6B0u;
constexpr uintptr_t kRwIm3DRenderTriangle      = 0x007EF810u;
constexpr uintptr_t kRwIm3DRenderLine          = 0x007EF900u;

// Vehicle headlights, shadows, coronas & HUD radar (verified in GTA:SA 1.0 US exe)
constexpr uintptr_t kVehDoHeadLightBeam        = 0x006E0E20u;
constexpr uintptr_t kVehDoHeadLightReflSingle  = 0x006E1600u;
constexpr uintptr_t kVehDoHeadLightReflTwin    = 0x006E1720u;
constexpr uintptr_t kShadowsStoreForVehicle    = 0x0070BDA0u;
constexpr uintptr_t kShadowsRenderStored       = 0x0070A960u;
constexpr uintptr_t kShadowsStoredCount        = 0x00C403DCu; // uint16_t CShadows::ShadowsStoredToBeRendered
constexpr uintptr_t kShadowsStoredArray        = 0x00C40430u; // CRegisteredShadow[48], stride 0x34
constexpr uintptr_t kMoonProjectionReturn      = 0x00713AC0u; // CClouds::Render after CSprite::CalcScreenCoors
constexpr uintptr_t kCoronasArray              = 0x00C3E058u; // CRegisteredCorona[64], stride 0x3C
constexpr uintptr_t kCoronasCallCalcRawCoors   = 0x006FB009u; // E8 call CSprite::CalcScreenCoors #1 (un-pulled world pos)
constexpr uintptr_t kCoronasCallCalcCoors      = 0x006FB24Eu; // E8 call CSprite::CalcScreenCoors #2 (after m_fNearClip pull)
constexpr uintptr_t kCoronasCallDrawSprite     = 0x006FB2E6u; // E8 call CSprite::RenderBufferedOneXLUSprite inside CCoronas::Render
constexpr uintptr_t kRadarDrawMap              = 0x00586880u;
constexpr uintptr_t kRadarDrawBlips            = 0x00588050u;
constexpr uintptr_t kHudDrawRadarJmpBlips      = 0x0058AA2Du; // E9 tail-jmp CRadar::DrawBlips inside CHud::DrawRadar
constexpr uintptr_t kHudDraw                   = 0x0058FAE0u;
constexpr uintptr_t kRadarTransformToScreen    = 0x00583480u;
constexpr uintptr_t kMenuDrawRadarOrMap        = 0x00BA67A1u;

// CPU sample labels require the 1.0 US executable layout, not just a familiar filename.
constexpr uint32_t kProfileImageBase = 0x00400000u;

constexpr bool IsProfileLayout(uintptr_t base, uint32_t size, uint32_t stamp)
{
	return base == kProfileImageBase && size == 0x01177000u &&
	       (stamp == 0x427101CAu || stamp == 0x437101CAu);
}

struct ProfileRange {
	uint32_t begin;
	uint32_t end;
	uint32_t entry;
	const char *name;
};

// Reachable instruction ranges shared by the four checked builds. Exclude padding, data and jump targets outside the function.
inline constexpr ProfileRange kProfileRanges[] = {
	{ 0x004087E0u, 0x004087F9u, 0x004087E0u, "CStreaming::RequestModel" },
	{ 0x0040E170u, 0x0040E391u, 0x0040E170u, "CStreaming::ProcessLoadingChannel" },
	{ 0x0040E670u, 0x0040E951u, 0x0040E670u, "CStreaming::Update" },
	{ 0x00410860u, 0x00410865u, 0x00410860u, "CColStore::LoadCollision" },
	{ 0x00413070u, 0x00413075u, 0x00413070u, "CCollision::TestLineBox" },
	{ 0x004165B0u, 0x004165B6u, 0x004165B0u, "CCollision::TestSphereTriangle" },
	{ 0x004185C0u, 0x004185C5u, 0x004185C0u, "CCollision::ProcessColModels" },
	{ 0x004A92A0u, 0x004A933Au, 0x004A92A0u, "FxManager_c::Render" },
	{ 0x004A98E0u, 0x004A99A5u, 0x004A98E0u, "FxManager_c::Init" },
	{ 0x004A9A80u, 0x004A9AE0u, 0x004A9A80u, "FxManager_c::Update" },
	{ 0x004D34F0u, 0x004D3774u, 0x004D34F0u, "RpAnimBlendClumpUpdateAnimations" },
	{ 0x004D41C0u, 0x004D4299u, 0x004D41C0u, "CAnimManager::UncompressAnimation" },
	{ 0x004D5620u, 0x004D56E1u, 0x004D5620u, "CAnimManager::LoadAnimFiles" },
	{ 0x00507750u, 0x00507759u, 0x00507750u, "CAudioEngine::Service" },
	{ 0x005078A0u, 0x005078ECu, 0x005078A0u, "CAudioEngine::ServiceLoadingTune" },
	{ 0x00534310u, 0x005343EEu, 0x00534310u, "CEntity::Render" },
	{ 0x00535FA0u, 0x00536982u, 0x00535FA0u, "CEntity::PreRender" },
	{ 0x00536B8Bu, 0x00536BB5u, 0x00535FA0u, "CEntity::PreRender" },
	{ 0x0053BEE0u, 0x0053C23Fu, 0x0053BEE0u, "CGame::Process" },
	{ 0x0053DF40u, 0x0053E15Eu, 0x0053DF40u, "RenderScene" },
	{ 0x0053E170u, 0x0053E22Cu, 0x0053E170u, "RenderEffects" },
	{ 0x0053E230u, 0x0053E530u, 0x0053E230u, "Render2dStuff" },
	{ 0x0053E920u, 0x0053EC0Du, 0x0053E920u, "Idle" },
	{ 0x005531E0u, 0x00553218u, 0x005531E0u, "CRenderer::RenderFadingInEntities" },
	{ 0x005534B0u, 0x005534C0u, 0x005534B0u, "CRenderer::AddEntityToRenderList" },
	{ 0x00553540u, 0x005535CBu, 0x00553540u, "CRenderer::SetupScanLists" },
	{ 0x00553910u, 0x005539DDu, 0x00553910u, "CRenderer::PreRender" },
	{ 0x005539E0u, 0x00553A09u, 0x00553910u, "CRenderer::PreRender" },
	{ 0x00553A10u, 0x00553AA0u, 0x00553A10u, "CRenderer::RenderRoads" },
	{ 0x00553AA0u, 0x00553AF8u, 0x00553AA0u, "CRenderer::RenderEverythingBarRoads" },
	{ 0x00553B00u, 0x00553CF8u, 0x00553AA0u, "CRenderer::RenderEverythingBarRoads" },
	{ 0x00553F60u, 0x0055422Au, 0x00553F60u, "CRenderer::SetupMapEntityVisibility" },
	{ 0x00554230u, 0x0055464Fu, 0x00554230u, "CRenderer::SetupEntityVisibility" },
	{ 0x00554650u, 0x0055483Fu, 0x00554650u, "CRenderer::SetupBigBuildingVisibility" },
	{ 0x00554840u, 0x0055494Fu, 0x00554840u, "CRenderer::ScanSectorList" },
	{ 0x00554AD5u, 0x00554AFFu, 0x00554840u, "CRenderer::ScanSectorList" },
	{ 0x00554B10u, 0x00554C53u, 0x00554B10u, "CRenderer::ScanBigBuildingList" },
	{ 0x00554FE0u, 0x00555677u, 0x00554FE0u, "CRenderer::ScanWorld" },
	{ 0x005556E0u, 0x005558F1u, 0x005556E0u, "CRenderer::ConstructRenderList" },
	{ 0x00561760u, 0x00561796u, 0x00561760u, "CTimeCycle::Update" },
	{ 0x00563430u, 0x00563465u, 0x00563430u, "CWorld::ProcessPedsAfterPreRender" },
	{ 0x005684A0u, 0x005684DAu, 0x005684A0u, "CWorld::Process" },
	{ 0x005684E0u, 0x005687BDu, 0x005684A0u, "CWorld::Process" },
	{ 0x005687C0u, 0x00568ACAu, 0x005684A0u, "CWorld::Process" },
	{ 0x00569660u, 0x00569694u, 0x00569660u, "CWorld::FindGroundZForCoord" },
	{ 0x0056BA00u, 0x0056C145u, 0x0056BA00u, "CWorld::ProcessLineOfSight" },
	{ 0x0056C150u, 0x0056C5ADu, 0x0056BA00u, "CWorld::ProcessLineOfSight" },
	{ 0x0056C5B0u, 0x0056C775u, 0x0056BA00u, "CWorld::ProcessLineOfSight" },
	{ 0x0056C780u, 0x0056C848u, 0x0056BA00u, "CWorld::ProcessLineOfSight" },
	{ 0x0056C850u, 0x0056C919u, 0x0056BA00u, "CWorld::ProcessLineOfSight" },
	{ 0x0056C920u, 0x0056CDD7u, 0x0056BA00u, "CWorld::ProcessLineOfSight" },
	{ 0x00586B00u, 0x00586D57u, 0x00586B00u, "CRadar::DrawMap" },
	{ 0x0058D490u, 0x0058D576u, 0x0058D490u, "CHud::DrawAfterFade" },
	{ 0x0058FAE0u, 0x0058FD14u, 0x0058FAE0u, "CHud::Draw" },
	{ 0x005E7680u, 0x005E7976u, 0x005E7680u, "CPed::Render" },
	{ 0x005E8A20u, 0x005E8A2Fu, 0x005E8A20u, "CPed::PreRender" },
	{ 0x005E8CD0u, 0x005E9531u, 0x005E8CD0u, "CPed::ProcessControl" },
	{ 0x006B1880u, 0x006B22BDu, 0x006B1880u, "CAutomobile::ProcessControl" },
	{ 0x006B22C0u, 0x006B3780u, 0x006B1880u, "CAutomobile::ProcessControl" },
	{ 0x006D0E60u, 0x006D0E8Eu, 0x006D0E60u, "CVehicle::Render" },
	{ 0x006D6480u, 0x006D64ECu, 0x006D6480u, "CVehicle::PreRender" },
	{ 0x006EF650u, 0x006EF673u, 0x006EF650u, "CWaterLevel::RenderWater" },
	{ 0x006F00C3u, 0x006F00CBu, 0x006EF650u, "CWaterLevel::RenderWater" },
	{ 0x00708300u, 0x00708368u, 0x00708300u, "CShadows::RenderStaticShadows" },
	{ 0x00708370u, 0x007085D9u, 0x00708300u, "CShadows::RenderStaticShadows" },
	{ 0x007085E0u, 0x007086A1u, 0x00708300u, "CShadows::RenderStaticShadows" },
	{ 0x0070A960u, 0x0070AA5Du, 0x0070A960u, "CShadows::RenderStoredShadows" },
	{ 0x0070AA60u, 0x0070AC57u, 0x0070A960u, "CShadows::RenderStoredShadows" },
	{ 0x0070AC60u, 0x0070AFA7u, 0x0070A960u, "CShadows::RenderStoredShadows" },
	{ 0x0070AFB0u, 0x0070B728u, 0x0070A960u, "CShadows::RenderStoredShadows" },
	{ 0x0070BA00u, 0x0070BA05u, 0x0070BA00u, "CShadows::StoreStaticShadow" },
	{ 0x00713950u, 0x00714641u, 0x00713950u, "CClouds::Render" },
	{ 0x00719800u, 0x00719833u, 0x00719800u, "CFont::InitPerFrame" },
	{ 0x00719840u, 0x00719B3Fu, 0x00719840u, "CFont::RenderFontBuffer" },
	{ 0x00732260u, 0x00732282u, 0x00732260u, "CVisibilityPlugins::GetModelInfo" },
	{ 0x00732820u, 0x0073284Au, 0x00732820u, "CVisibilityPlugins::RenderVehicleReallyLowDetailCB_BigVehicle" },
	{ 0x00732B40u, 0x00732C73u, 0x00732B40u, "CVisibilityPlugins::RenderEntity" },
	{ 0x007335B0u, 0x00733630u, 0x007335B0u, "CVisibilityPlugins::RenderPedCB" },
	{ 0x00733E90u, 0x00733EBAu, 0x00733E90u, "CVisibilityPlugins::RenderAlphaAtomics" },
	{ 0x00733F10u, 0x00733F3Eu, 0x00733F10u, "CVisibilityPlugins::RenderFadingEntities" },
};

struct ProfileLocation {
	const ProfileRange *range;
	uint32_t bucketVa;
};

constexpr ProfileLocation LocateSample(uint32_t va)
{
	uint32_t lo = 0, hi = sizeof(kProfileRanges) / sizeof(kProfileRanges[0]);
	while (lo < hi) {
		const uint32_t mid = lo + (hi - lo) / 2u;
		if (kProfileRanges[mid].begin <= va) lo = mid + 1u;
		else hi = mid;
	}
	const uint32_t bucket = va & ~0x3fu;
	if (lo == 0u) return {nullptr, bucket};
	const auto &r = kProfileRanges[lo - 1u];
	const bool inside = va < r.end;
	// A 64-byte bucket can contain two functions or a gap. Never borrow the first sample's label across a boundary.
	const uint32_t boundary = inside ? r.begin : r.end;
	return {inside ? &r : nullptr, boundary > bucket ? boundary : bucket};
}

} // namespace mc::gta
