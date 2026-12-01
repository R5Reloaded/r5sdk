//===========================================================================//
//
// Purpose: particle system definitions
//
//===========================================================================//
#ifndef PARTICLES_H
#define PARTICLES_H

inline void (*v_ParticleSystem_Init)(void);

#ifndef DEDICATED
// Opt-in endpoint updates for the native three-point viewmodel laser layout.
// CP0 must already use POINT_FOLLOW; CP1/CP2 are the capped/full trace ends,
// with the existing proximity and length scalars in CP10/CP11.
bool ClientParticle_BindViewModelTrace(int effectHandle, int playerIndex, float beamLength, float traceRange, int attachment);
void ClientParticle_UnbindViewModelTrace(int effectHandle);
void ClientParticle_ClearViewModelTraces();
// Main-only world-hit cache preparation after interpolation, before render jobs.
void ClientParticle_PrepareViewModelTraces();
void ClientParticle_DiscoverViewModelTraceFunctions();
void ClientParticle_LogViewModelTraceFunctions();
#endif

///////////////////////////////////////////////////////////////////////////////
class VParticles : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogFunAdr("ParticleSystem_Init", v_ParticleSystem_Init);
#ifndef DEDICATED
		ClientParticle_LogViewModelTraceFunctions();
#endif
	}
	virtual void GetFun(void) const
	{
		Module_FindPattern(g_GameDll, "48 89 4C 24 ?? 55 53 56 57 48 8D AC 24 ?? ?? ?? ?? 48 81 EC ?? ?? ?? ?? 33 F6").GetPtr(v_ParticleSystem_Init);
#ifndef DEDICATED
		ClientParticle_DiscoverViewModelTraceFunctions();
#endif
	}
	virtual void GetVar(void) const { }
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////

#endif // PARTICLES_H
