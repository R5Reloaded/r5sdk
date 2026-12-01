//=============================================================================
//
//
//=============================================================================

#include "core/stdafx.h"
/*****************************************************************************/
#include "tier0/commandline.h"
#include "tier1/cvar.h"
#include "tier1/keyvalues.h"
#include "engine/net_chan.h"
#include "engine/client/cl_rcon.h"
#include "networksystem/bansystem.h"
#include "windows/id3dx.h"
#include "geforce/reflex.h"
#include "vengineclient_impl.h"
#include "globalvars_base.h"
#include "cdll_engine_int.h"
#ifndef DEDICATED
#include "game/client/c_baseentity.h"
#include "materialsystem/cmaterialsystem.h"
#include "rtech/rui/rui.h"
#include "particles/particles.h"
#include "game/shared/r1/weapon_spread.h"
#endif // !DEDICATED
/*****************************************************************************/

#ifndef DEDICATED
static CGlobalVarsBase dummyvars(true);
// So stuff that might reference gpGlobals during DLL initialization won't have a NULL pointer.
// Once the engine calls Init on this DLL, this pointer gets assigned to the shared data in the engine
CGlobalVarsBase* gpGlobals = &dummyvars;

int CHLClient::Init(CHLClient* thisptr, CreateInterfaceFn appSystemFactory, CGlobalVarsBase* pGlobals)
{
	gpGlobals = pGlobals;
	return CHLClient__Init(thisptr, appSystemFactory, pGlobals);
}

IUniformRandomStream* g_randomStream;

int CHLClient::PostInit(CHLClient* thisptr)
{
	g_randomStream = (IUniformRandomStream*)GetFactorySystem()->GetFactory(VENGINE_RANDOM_INTERFACE_VERSION);
	return CHLClient__PostInit(thisptr);
}

static void* CHLClient_LevelShutdown(CHLClient* thisptr)
{
    WeaponSpread_ClearBindings(WeaponSpreadRole::Client);
    ClientParticle_ClearViewModelTraces();
	Rui_ClearLocalizationAliases();
	Rui_ClearLayerHides();
	C_BaseEntity::ClearScriptLocalRenderHides();
	return CHLClient__LevelShutdown(thisptr);
}

//-----------------------------------------------------------------------------
// Purpose: pre frame stage notify hook
//-----------------------------------------------------------------------------
void FrameStageNotify_Pre(const ClientFrameStage_t frameStage)
{
	switch (frameStage)
	{
	case ClientFrameStage_t::FRAME_START:
		break;
	case ClientFrameStage_t::FRAME_NET_UPDATE_START:
		break;
	case ClientFrameStage_t::FRAME_NET_UPDATE_POSTDATAUPDATE_START:
		break;
	case ClientFrameStage_t::FRAME_NET_UPDATE_POSTDATAUPDATE_END:
		break;
	case ClientFrameStage_t::FRAME_NET_UPDATE_END:
		break;
	case ClientFrameStage_t::FRAME_RENDER_START:
		break;
	case ClientFrameStage_t::FRAME_RENDER_END:
		break;
	case ClientFrameStage_t::FRAME_NET_FULL_FRAME_UPDATE_ON_REMOVE:
		break;
	}
}

//-----------------------------------------------------------------------------
// Purpose: post frame stage notify hook
//-----------------------------------------------------------------------------
static bool IsVerifiedNativeRenderStart(const ClientFrameStage_t frameStage)
{
	// S3 emits6 before VClient RenderView(+108) and7 after it. The legacy
	// SDK enum labels render start/end5/6; leave unrelated hooks unchanged.
	if (static_cast<int>(frameStage) != 6)
		return false;
	static const bool verified = []
	{
		const uintptr_t base = g_GameDll.GetModuleBase();
		const byte start[] = { 0xBA, 6, 0, 0, 0, 0xFF, 0x90, 0xD0, 1, 0, 0 };
		const byte render[] = { 0xFF, 0x90, 8, 1, 0, 0 };
		const byte end[] = { 0xBA, 7, 0, 0, 0, 0xFF, 0x90, 0xD0, 1, 0, 0 };
		return base && g_GameDll.GetModuleSize() >= 0x22AE64 &&
			memcmp(reinterpret_cast<const void*>(base + 0x22ACF9), start, sizeof(start)) == 0 &&
			memcmp(reinterpret_cast<const void*>(base + 0x22AE23), render, sizeof(render)) == 0 &&
			memcmp(reinterpret_cast<const void*>(base + 0x22AE59), end, sizeof(end)) == 0;
	}();
	return verified;
}

void FrameStageNotify_Post(const ClientFrameStage_t frameStage)
{
	if (IsVerifiedNativeRenderStart(frameStage))
		ClientParticle_PrepareViewModelTraces();
	switch (frameStage)
	{
	case ClientFrameStage_t::FRAME_START:
		break;
	case ClientFrameStage_t::FRAME_NET_UPDATE_START:
		break;
	case ClientFrameStage_t::FRAME_NET_UPDATE_POSTDATAUPDATE_START:
		break;
	case ClientFrameStage_t::FRAME_NET_UPDATE_POSTDATAUPDATE_END:
		break;
	case ClientFrameStage_t::FRAME_NET_UPDATE_END:
		break;
	case ClientFrameStage_t::FRAME_RENDER_START:
		break;
	case ClientFrameStage_t::FRAME_RENDER_END:
		GeForce_SetLatencyMarker(D3D11Device(), SIMULATION_END, MaterialSystem()->GetCurrentFrameCount());
		break;
	case ClientFrameStage_t::FRAME_NET_FULL_FRAME_UPDATE_ON_REMOVE:
		break;
	}
}

//-----------------------------------------------------------------------------
// Purpose: 
//-----------------------------------------------------------------------------
void CHLClient::FrameStageNotify(CHLClient* pHLClient, ClientFrameStage_t frameStage)
{
	FrameStageNotify_Pre(frameStage);
	CHLClient__FrameStageNotify(pHLClient, frameStage);
	FrameStageNotify_Post(frameStage);
}

//-----------------------------------------------------------------------------
// Purpose: Get g_pClientClassHead Pointer for all ClientClasses.
// Input  :
// Output : ClientClass*
//-----------------------------------------------------------------------------
ClientClass* CHLClient::GetAllClasses()
{
	return CHLClient__GetAllClasses();
}
#endif // !DEDICATED

///////////////////////////////////////////////////////////////////////////////
void VDll_Engine_Int::Detour(const bool bAttach) const
{
#ifndef DEDICATED
	DetourSetup(&CHLClient__Init, &CHLClient::Init, bAttach);
	DetourSetup(&CHLClient__PostInit, &CHLClient::PostInit, bAttach);
	DetourSetup(&CHLClient__LevelShutdown, &CHLClient_LevelShutdown, bAttach);
	DetourSetup(&CHLClient__FrameStageNotify, &CHLClient::FrameStageNotify, bAttach);
#endif // !DEDICATED
}
