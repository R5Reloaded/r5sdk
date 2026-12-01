//===========================================================================//
//
// Purpose: particle system code
//
//===========================================================================//
#include "tier0/commandline.h"
#include "rtech/pak/pakstate.h"
#include "particles.h"

#ifndef DEDICATED
#include <cmath>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>
#include "game/client/cliententitylist.h"
#include "game/client/vscript_client.h"
#include "engine/enginetrace.h"
#include "game/shared/particle_parse.h"
#include "public/bspflags.h"
#include "public/gametrace.h"
#include "public/worldsize.h"
#include "public/globalvars_base.h"

namespace
{
// Native S3 script effects use 1200 generation-bearing slots (7FB410),
// independently of entity handles. Do not index them with an entity mask.
constexpr unsigned int SCRIPT_PARTICLE_SLOTS = 1200;
struct ScriptParticleSlot
{
    unsigned int handle;
    byte reserved[0x1C];
    void* collection;
};
static_assert(sizeof(ScriptParticleSlot) == 0x28);
static_assert(offsetof(ScriptParticleSlot, collection) == 0x20);
static_assert(offsetof(CGlobalVarsBase, frameCount) == 8);

struct ParticleFollowPoint
{
    int controlPoint;
    int attachmentType;
    int attachment;
    Vector3D offset;
    byte matrix[0x30];
    unsigned int entityHandle;
};
static_assert(sizeof(ParticleFollowPoint) == 0x4C);
static_assert(offsetof(ParticleFollowPoint, entityHandle) == 0x48);

struct ParticleFollowEffect
{
    ParticleFollowPoint* points;
    byte reserved[0x10];
    int pointCount;
    int padding;
    void* collection;
};
static_assert(offsetof(ParticleFollowEffect, pointCount) == 0x18);
static_assert(offsetof(ParticleFollowEffect, collection) == 0x20);

// The native CP setter5A8B20 proves these fields and the112-byte stride.
struct ParticleControlPointPosition
{
    Vector3D position;
    byte reserved[0x64];
};
static_assert(sizeof(ParticleControlPointPosition) == 0x70);
struct ParticleCollectionView
{
    byte reserved0[0x98];
    const byte* definition;
    byte reserved1[0xAC];
    int controlPointCount;
    ParticleControlPointPosition* controlPoints;
};
static_assert(offsetof(ParticleCollectionView, controlPointCount) == 0x14C);
static_assert(offsetof(ParticleCollectionView, controlPoints) == 0x150);

struct ViewModelTraceBinding
{
    unsigned int effectHandle;
    int playerIndex;
    CBaseHandle playerHandle;
    CBaseHandle parentHandle;
    float beamLength;
    float traceRange;
    int attachment;
    Vector3D worldHit{};
    int traceFrame = -1;
    unsigned long long traceSequence = 0;
    bool hasWorldHit = false;
};

ScriptParticleSlot* s_scriptParticles = nullptr;
void (*s_updateFollowPoint)(void* owner, ParticleFollowEffect* effect, int index, bool force) = nullptr;
void (*s_setControlPoint)(void* collection, int point, const Vector3D* value) = nullptr;
bool (*s_getAttachmentMatrix)(void* renderable, int attachment, matrix3x4_t* matrix) = nullptr;
void (*s_traceClientLine)(const Vector3D* start, const Vector3D* end, unsigned int mask,
    C_BaseEntity* skip, int collisionGroup, int traceType, int flags, trace_t* result, C_BaseEntity* extraSkip) = nullptr;
CEngineTraceClient** s_nativeTraceInterface = nullptr;
CGlobalVarsBase** s_nativeClientGlobals = nullptr;
std::mutex s_traceMutex;
std::unordered_map<void*, ViewModelTraceBinding> s_traceBindings;
std::atomic<unsigned int> s_traceBindingCount{ 0 };
bool Finite(const Vector3D& value)
{
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

void* ResolveScriptParticle(const unsigned int handle)
{
    const unsigned int index = handle & 0xFFFF;
    if (!s_scriptParticles || handle == 0xFFFFFFFF || index >= SCRIPT_PARTICLE_SLOTS)
        return nullptr;
    const ScriptParticleSlot& slot = s_scriptParticles[index];
    return slot.handle == handle ? slot.collection : nullptr;
}

C_BaseEntity* ResolveNativeClientEntity(const CBaseHandle& handle)
{
    // Native7FB590 uses16 entry bits and16 serial bits. Do not route a
    // serial-bearing value through SDK LookupEntity/GetEntryIndex: that
    // legacy inline currently returns the entire encoded handle as index.
    const unsigned int value = static_cast<unsigned int>(handle.ToInt());
    const unsigned int index = value & 0xFFFF;
    if (!g_clientEntityList || value == 0xFFFFFFFF || index >= NUM_ENT_ENTRIES)
        return nullptr;
    const C_EntInfo* const info = g_clientEntityList->GetEntInfoPtrByIndex(static_cast<int>(index));
    if (static_cast<unsigned int>(info->m_SerialNumber) != (value >> 16))
        return nullptr;
    return static_cast<C_BaseEntity*>(info->m_pEntity);
}

bool ValidCollection(const ParticleCollectionView* collection)
{
    // This is the same viewmodel flag used by the native following updater
    // before its inverse FOV conversion (9063E5); it is not an entity field.
    return collection && collection->definition && collection->definition[0x1A6] &&
        collection->controlPoints && collection->controlPointCount >= 12 && collection->controlPointCount <= 64;
}

void RemoveBinding(void* collection, unsigned int handle)
{
    std::lock_guard<std::mutex> lock(s_traceMutex);
    const auto it = s_traceBindings.find(collection);
    if (it != s_traceBindings.end() && it->second.effectHandle == handle)
    {
        s_traceBindings.erase(it);
        s_traceBindingCount.store(static_cast<unsigned int>(s_traceBindings.size()), std::memory_order_relaxed);

    }
}

int NativeClientFrame()
{
    // Native FrameCount binding8F9DD0 reads this pointer and then int+8.
    // The pointer is rebound at client initialization; never assume its fallback object.
    return s_nativeClientGlobals && *s_nativeClientGlobals ? (*s_nativeClientGlobals)->frameCount : -1;
}

bool SameBinding(const ViewModelTraceBinding& current, const ViewModelTraceBinding& expected)
{
    return current.effectHandle == expected.effectHandle && current.playerHandle == expected.playerHandle &&
        current.parentHandle == expected.parentHandle && current.playerIndex == expected.playerIndex &&
        current.beamLength == expected.beamLength && current.traceRange == expected.traceRange &&
        current.attachment == expected.attachment;
}

bool StillBound(void* pointer, const ViewModelTraceBinding& binding, bool requireCachedTrace)
{
    std::lock_guard<std::mutex> lock(s_traceMutex);
    const auto it = s_traceBindings.find(pointer);
    return it != s_traceBindings.end() && SameBinding(it->second, binding) &&
        (!requireCachedTrace || (it->second.hasWorldHit && it->second.traceFrame == binding.traceFrame &&
            it->second.traceSequence == binding.traceSequence));
}

bool TraceFromViewModel(C_BaseEntity* player, C_BaseEntity* viewModel, const ViewModelTraceBinding& binding,
    Vector3D& worldMuzzle, Vector3D& worldHit)
{
    matrix3x4_t attachment;
    // The native attachment getter takes the IClientRenderable subobject at +0x10.
    if (!viewModel || !s_getAttachmentMatrix(reinterpret_cast<byte*>(viewModel) + 0x10, binding.attachment, &attachment))
        return false;
    MatrixGetColumn(attachment, 3, worldMuzzle);
    Vector3D forward;
    MatrixGetColumn(attachment, 0, forward);
    Vector3D worldAhead = worldMuzzle + forward;
    v_FormatViewModelAttachment(player, &worldMuzzle, false);
    v_FormatViewModelAttachment(player, &worldAhead, false);
    const Vector3D direction = worldAhead - worldMuzzle;
    const float length = direction.Length();
    if (!Finite(worldMuzzle) || !std::isfinite(length) || length < 0.001f)
        return false;
    const Vector3D end = worldMuzzle + direction * (binding.traceRange / length);
    trace_t trace{};
    s_traceClientLine(&worldMuzzle, &end, TRACE_MASK_SHOT, player, 0, 0, 0, &trace, nullptr);
    worldHit = trace.endpos;
    return Finite(worldHit);
}

int PrepareWorldHit(void* pointer, const ViewModelTraceBinding& binding, int frame)
{
    if (!ThreadInMainThread())
        return 2;
    if (frame < 0)
        return 15;
    if (!s_getAttachmentMatrix || !v_FormatViewModelAttachment || !s_traceClientLine || !s_nativeTraceInterface ||
        !g_pEngineTraceClient || *s_nativeTraceInterface != g_pEngineTraceClient)
        return 1;
    if (ResolveScriptParticle(binding.effectHandle) != pointer)
        return 8;
    if (!ValidCollection(static_cast<ParticleCollectionView*>(pointer)))
        return 5;
    unsigned int parentHandle;
    memcpy(&parentHandle, static_cast<const byte*>(pointer) + 0x7B0, sizeof(parentHandle));
    auto* const viewModel = ResolveNativeClientEntity(binding.parentHandle);
    if (parentHandle != static_cast<unsigned int>(binding.parentHandle.ToInt()) || !viewModel)
        return 7;
    auto* const player = ResolveNativeClientEntity(binding.playerHandle);
    if (!player || !CallVFunc<bool>(0x4B8 / sizeof(void*), player))
        return 10;
    if (!StillBound(pointer, binding, false))
        return 14;

    Vector3D worldMuzzle, worldHit;
    if (!TraceFromViewModel(player, viewModel, binding, worldMuzzle, worldHit))
        return 11;

    // This stage runs after native interpolation, before render jobs. Cache
    // only the actual WORLD collision; CP0 and every projected CP stay native-
    // follow-owned until the later attachment callback. No binding mutex is
    // held over eye/view/trace callbacks, and no CP setter is called here.
    if (NativeClientFrame() != frame || ResolveScriptParticle(binding.effectHandle) != pointer ||
        !ValidCollection(static_cast<ParticleCollectionView*>(pointer)) ||
        ResolveNativeClientEntity(binding.playerHandle) != player ||
        !ResolveNativeClientEntity(binding.parentHandle))
        return 14;
    memcpy(&parentHandle, static_cast<const byte*>(pointer) + 0x7B0, sizeof(parentHandle));
    if (parentHandle != static_cast<unsigned int>(binding.parentHandle.ToInt()))
        return 14;
    std::lock_guard<std::mutex> lock(s_traceMutex);
    const auto it = s_traceBindings.find(pointer);
    if (it == s_traceBindings.end() || !SameBinding(it->second, binding) ||
        it->second.traceSequence != binding.traceSequence)
        return 14;
    it->second.worldHit = worldHit;
    it->second.traceFrame = frame;
    it->second.hasWorldHit = true;
    ++it->second.traceSequence;
    return 0;
}

bool ValidateFollowEffect(ParticleFollowEffect* effect, const ViewModelTraceBinding& binding)
{
    // The native callback owns this effect for its invocation. Slot and serial
    // checks prevent a stopped/rebound SDK registration from changing another effect.
    const auto* collection = static_cast<ParticleCollectionView*>(effect->collection);
    return ResolveScriptParticle(binding.effectHandle) == effect->collection && ValidCollection(collection) &&
        effect->pointCount >= 1 && effect->pointCount <= 64 && effect->points &&
        effect->points[0].controlPoint == 0 && effect->points[0].attachmentType == PATTACH_POINT_FOLLOW &&
        effect->points[0].attachment == binding.attachment &&
        effect->points[0].entityHandle == static_cast<unsigned int>(binding.parentHandle.ToInt()) &&
        ResolveNativeClientEntity(binding.parentHandle) && ResolveNativeClientEntity(binding.playerHandle);
}

bool ComputeTraceEndpoints(const Vector3D& muzzle, const Vector3D& hit, float cap,
    Vector3D& shortEnd, float& cappedLength)
{
    if (!Finite(muzzle) || !Finite(hit) || !std::isfinite(cap) || cap <= 0.0f)
        return false;
    const Vector3D direction = hit - muzzle;
    const float length = direction.Length();
    if (!std::isfinite(length))
        return false;
    cappedLength = (std::min)(length, cap);
    shortEnd = length > 0.0f ? muzzle + direction * (cappedLength / length) : muzzle;
    return Finite(shortEnd) && std::isfinite(cappedLength);
}

void UpdateWorkerTrace(ParticleFollowEffect* effect, const ViewModelTraceBinding& binding, int frame)
{
    if (frame < 0)
    {

        return;
    }
    if (!binding.hasWorldHit || binding.traceFrame != frame || !Finite(binding.worldHit))
    {

        return;
    }
    auto* const player = ResolveNativeClientEntity(binding.playerHandle);
    if (!player)
    {

        return;
    }
    auto* const collection = static_cast<ParticleCollectionView*>(effect->collection);
    const Vector3D muzzle = collection->controlPoints[0].position;
    Vector3D hit = binding.worldHit;
    // Native905FF0 already invokes this exact projection helper626C10 from
    // the same worker path, immediately before publishing CP0 (9063FD).
    // Reproject the actual cached WORLD collision for the current view context;
    // no worker trace, extra eye/view-vector query or depth prediction.
    v_FormatViewModelAttachment(player, &hit, true);
    Vector3D shortEnd;
    float cappedLength;
    if (!ComputeTraceEndpoints(muzzle, hit, binding.beamLength, shortEnd, cappedLength))
    {

        return;
    }
    // The projection uses current native view state. Revalidate the full handle,
    // parent descriptor, frame and cache revision before publishing any CP.
    if (NativeClientFrame() != frame || !ValidateFollowEffect(effect, binding) ||
        !StillBound(effect->collection, binding, true) ||
        memcmp(&muzzle, &collection->controlPoints[0].position, sizeof(muzzle)) != 0)
    {

        return;
    }

    const Vector3D lengthScalar(cappedLength, 0.0f, 0.0f);
    s_setControlPoint(effect->collection, 1, &shortEnd);
    s_setControlPoint(effect->collection, 2, &hit);
    s_setControlPoint(effect->collection, 11, &lengthScalar);
    // CP10 remains the main thread's physical proximity from its real trace.


}

void UpdateBoundTrace(ParticleFollowEffect* effect, int index)
{
    if (index != 0 || !effect || !s_traceBindingCount.load(std::memory_order_relaxed))
        return;
    ViewModelTraceBinding binding;
    {
        std::lock_guard<std::mutex> lock(s_traceMutex);
        const auto it = s_traceBindings.find(effect->collection);
        if (it == s_traceBindings.end())
            return;
        binding = it->second;
    }
    void* const pointer = effect->collection;
    auto* const collection = static_cast<ParticleCollectionView*>(pointer);
    if (!ValidateFollowEffect(effect, binding))
    {

        RemoveBinding(pointer, binding.effectHandle);
        return;
    }
    const int frame = NativeClientFrame();
    if (!ThreadInMainThread())
    {
        UpdateWorkerTrace(effect, binding, frame);
        return;
    }
    const CBaseHandle current = g_clientEntityList->GetNetworkableHandle(binding.playerIndex);
    auto* const player = static_cast<C_BaseEntity*>(g_clientEntityList->LookupEntityByNetworkIndex(binding.playerIndex));
    if (current != binding.playerHandle || !player || !CallVFunc<bool>(0x4B8 / sizeof(void*), player))
    {

        RemoveBinding(pointer, binding.effectHandle);
        return;
    }

    // CP0 has just been refreshed through the native renderable attachment
    // getter, which forces the current pose before applying the paired FOV
    // transforms. Trace and update its endpoints here, not in a script tick.
    const Vector3D muzzle = collection->controlPoints[0].position;
    Vector3D worldMuzzle, worldHit;
    if (!Finite(muzzle) || !TraceFromViewModel(player, ResolveNativeClientEntity(binding.parentHandle), binding, worldMuzzle, worldHit))
    {

        return;
    }
    Vector3D hit = worldHit;
    const float physicalDistanceSqr = (worldHit - worldMuzzle).LengthSqr();
    v_FormatViewModelAttachment(player, &hit, true);
    if (!Finite(hit) || !Finite(worldMuzzle) || !std::isfinite(physicalDistanceSqr))
    {

        return;
    }
    Vector3D shortEnd;
    float cappedLength;
    if (!ComputeTraceEndpoints(muzzle, hit, binding.beamLength, shortEnd, cappedLength))
    {

        return;
    }
    if (!ValidateFollowEffect(effect, binding) || !StillBound(pointer, binding, false))
    {

        return;
    }
    const Vector3D lengthScalar(cappedLength, 0.0f, 0.0f);
    const Vector3D proximity(1.0f - std::clamp((physicalDistanceSqr - 2000.0f) / 1500.0f, 0.0f, 1.0f), 0.0f, 0.0f);
    s_setControlPoint(pointer, 1, &shortEnd);
    s_setControlPoint(pointer, 2, &hit);
    s_setControlPoint(pointer, 10, &proximity);
    s_setControlPoint(pointer, 11, &lengthScalar);
    if (frame >= 0 && NativeClientFrame() == frame)
    {
        std::lock_guard<std::mutex> lock(s_traceMutex);
        const auto it = s_traceBindings.find(pointer);
        if (it != s_traceBindings.end() && SameBinding(it->second, binding))
        {
            it->second.worldHit = worldHit;
            it->second.traceFrame = frame;
            it->second.hasWorldHit = true;
            ++it->second.traceSequence;
        }
    }

}

void UpdateFollowPoint(void* owner, ParticleFollowEffect* effect, int index, bool force)
{
    s_updateFollowPoint(owner, effect, index, force);
    UpdateBoundTrace(effect, index);
}
}

void ClientParticle_PrepareViewModelTraces()
{
    if (!s_traceBindingCount.load(std::memory_order_relaxed))
        return;
    std::vector<std::pair<void*, ViewModelTraceBinding>> bindings;
    {
        std::lock_guard<std::mutex> lock(s_traceMutex);
        if (s_traceBindings.size() > SCRIPT_PARTICLE_SLOTS)
            return;
        bindings.reserve(s_traceBindings.size());
        for (const auto& binding : s_traceBindings)
            bindings.push_back(binding);
    }
    const int frame = NativeClientFrame();
    for (const auto& snapshot : bindings)
    {
        PrepareWorldHit(snapshot.first, snapshot.second, frame);

    }
}

bool ClientParticle_BindViewModelTrace(int effectHandle, int playerIndex, float beamLength, float traceRange, int attachment)
{
    const auto reject = [effectHandle](int)
    {
        ClientParticle_UnbindViewModelTrace(effectHandle);

        return false;
    };
    if (!ThreadInMainThread())
        return reject(2);
    if (!s_updateFollowPoint || !s_setControlPoint || !s_getAttachmentMatrix ||
        !s_traceClientLine || !v_FormatViewModelAttachment || !g_clientEntityList ||
        !s_nativeTraceInterface || !g_pEngineTraceClient || *s_nativeTraceInterface != g_pEngineTraceClient)
        return reject(1);
    if (playerIndex < 1 || playerIndex > MAX_PLAYERS || attachment < 1 || !std::isfinite(beamLength) ||
        !std::isfinite(traceRange) || beamLength <= 0.0f || traceRange < beamLength || traceRange > MAX_TRACE_LENGTH)
        return reject(3);
    void* const pointer = ResolveScriptParticle(static_cast<unsigned int>(effectHandle));
    if (!pointer)
        return reject(4);
    if (!ValidCollection(static_cast<ParticleCollectionView*>(pointer)))
        return reject(5);
    const CBaseHandle playerHandle = g_clientEntityList->GetNetworkableHandle(playerIndex);
    auto* const player = static_cast<C_BaseEntity*>(g_clientEntityList->LookupEntityByNetworkIndex(playerIndex));
    if (!playerHandle.IsValid() || !player || !CallVFunc<bool>(0x4B8 / sizeof(void*), player))
        return reject(6);
    // Native7FB590 resolves collection+7B0 as its ParticleProperty owner.
    // Capture that serial-bearing handle; each native update must still
    // supply the same POINT_FOLLOW parent before any endpoints are changed.
    CBaseHandle parent;
    const auto* bytes = static_cast<const byte*>(pointer);
    unsigned int parentValue;
    memcpy(&parentValue, bytes + 0x7B0, sizeof(parentValue));
    parent = CBaseHandle(static_cast<unsigned long>(parentValue));
    if (!ResolveNativeClientEntity(parent))
        return reject(7);
    std::lock_guard<std::mutex> lock(s_traceMutex);
    // Prune stopped/recycled script effects without dereferencing old pointers.
    for (auto it = s_traceBindings.begin(); it != s_traceBindings.end(); )
        if (ResolveScriptParticle(it->second.effectHandle) != it->first)
        {

            it = s_traceBindings.erase(it);
        }
        else
            ++it;
    const ViewModelTraceBinding requested{ static_cast<unsigned int>(effectHandle), playerIndex, playerHandle, parent, beamLength, traceRange, attachment };
    const auto existing = s_traceBindings.find(pointer);
    if (existing == s_traceBindings.end() || !SameBinding(existing->second, requested))
        s_traceBindings[pointer] = requested;
    // Repeated script binds to the same generation preserve its verified trace.
    s_traceBindingCount.store(static_cast<unsigned int>(s_traceBindings.size()), std::memory_order_relaxed);

    return true;
}

void ClientParticle_UnbindViewModelTrace(int effectHandle)
{
    std::lock_guard<std::mutex> lock(s_traceMutex);
    for (auto it = s_traceBindings.begin(); it != s_traceBindings.end(); )
        if (it->second.effectHandle == static_cast<unsigned int>(effectHandle))
        {
            it = s_traceBindings.erase(it);

        }
        else
            ++it;
    s_traceBindingCount.store(static_cast<unsigned int>(s_traceBindings.size()), std::memory_order_relaxed);
}

void ClientParticle_ClearViewModelTraces()
{
    std::lock_guard<std::mutex> lock(s_traceMutex);
    s_traceBindings.clear();
    s_traceBindingCount.store(0, std::memory_order_relaxed);
}

void ClientParticle_DiscoverViewModelTraceFunctions()
{
    const CMemory frameCount = Module_FindPattern(g_GameDll, "40 53 48 83 EC 30 33 C0 48 C7 44 24 20 02 00 00 05 48 89 44 24 28 48 8B D9 48 8B 05 ?? ?? ?? ?? 8B 50 08 89 54 24 28");
    if (frameCount)
        CMemory(frameCount).Offset(0x19).ResolveRelativeAddressSelf(3, 7).GetPtr(s_nativeClientGlobals);
    Module_FindPattern(g_GameDll, "40 55 53 56 48 8D 6C 24 A0 48 81 EC 60 01 00 00 49 63 C0 48 8B F2 48 6B D8 4C 48 03 1A 45 85 C0")
        .GetPtr(s_updateFollowPoint);
    // The CP setter has an identical server-side implementation. Resolve
    // the client version from the generation-checked CLIENT script pool.
    Module_FindPattern(g_GameDll, "39 5C F5 00 75 ?? 48 8B 4C F5 20 48 85 C9 74 ?? 4D 8B C6 8B D7 E8 ?? ?? ?? ??")
        .Offset(0x15).FollowNearCallSelf().GetPtr(s_setControlPoint);
    // Native C_BaseViewModel::GetAttachment calls this getter before applying its FOV adjustment.
    Module_FindPattern(g_GameDll, "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 63 DA 49 8B F0 48 8B F9 83 FB 01 7C 54 3B 99 A0 10 00 00 7F 4C 48 8B 41 F0")
        .GetPtr(s_getAttachmentMatrix);
    // The client and server clones differ only in relocation operands. Keep
    // the exact target client's filter-vtable displacement as discriminator,
    // and also verify its trace interface against EngineTraceClient004 at bind.
    Module_FindPattern(g_GameDll, "48 89 5C 24 08 57 48 81 EC D0 00 00 00 48 8D 05 3C A4 BC 00 4C 89 4C 24 40 48 89 44 24 30 48 8B DA 8B 84 24 00 01 00 00 33 D2")
        .GetPtr(s_traceClientLine);
    if (s_traceClientLine)
        CMemory(s_traceClientLine).Offset(0x8E).ResolveRelativeAddressSelf(3, 7).GetPtr(s_nativeTraceInterface);
    Module_FindPattern(g_GameDll, "0F B7 C1 49 8B D8 3D B0 04 00 00 73 ?? 4C 8D 0C 80 4C 8D 1D ?? ?? ?? ?? 43 39 0C CB 75 ?? 4F 8B 5C CB 20")
        .Offset(0x11).ResolveRelativeAddressSelf(3, 7).GetPtr(s_scriptParticles);
}

void ClientParticle_LogViewModelTraceFunctions()
{
    LogFunAdr("ParticleUpdateFollowPoint", s_updateFollowPoint);
    LogFunAdr("ParticleSetControlPoint", s_setControlPoint);
    LogFunAdr("ParticleGetAttachmentMatrix", s_getAttachmentMatrix);
    LogFunAdr("ClientTraceLine", s_traceClientLine);
    LogVarAdr("g_clientScriptParticles", s_scriptParticles);
    LogVarAdr("g_boundClientTraceInterface", s_nativeTraceInterface);
    LogVarAdr("g_particleTraceClientGlobals", s_nativeClientGlobals);
}

#endif

static void ParticleSystem_Init()
{
#ifndef DEDICATED
	ClientParticle_ClearViewModelTraces();
#endif
	// Call the original function to load the core particle files, and then
	// load our effects rpak afterwards to we can patch what is loaded in the
	// effects.rpak loaded by the engine.
	v_ParticleSystem_Init();

	// This tells the engine to load the raw DMX files instead, which are
	// listed inside the particles_manifest.txt file as PCF files.
	const bool loadUnbaked = CommandLine()->FindParm("-tools") || CommandLine()->FindParm("-nobakedparticles");

	if (!loadUnbaked || CommandLine()->FindParm("-bakedparticles"))
	{
		const char* const pakName = "effects_sdk.rpak";
		const PakHandle_t pakId = g_pakLoadApi->LoadAsyncAndWait(pakName, AlignedMemAlloc(), 3, nullptr);
		
		if (pakId == PAK_INVALID_HANDLE)
			Error(eDLL_T::ENGINE, EXIT_FAILURE, "Failed to load pak file '%s'\n", pakName);
	}
}

void VParticles::Detour(const bool bAttach) const
{
	DetourSetup(&v_ParticleSystem_Init, ParticleSystem_Init, bAttach);
#ifndef DEDICATED
	if (s_updateFollowPoint && s_setControlPoint && s_getAttachmentMatrix && s_traceClientLine && s_scriptParticles)
		DetourSetup(&s_updateFollowPoint, UpdateFollowPoint, bAttach);
	if (!bAttach)
		ClientParticle_ClearViewModelTraces();
#endif
}
