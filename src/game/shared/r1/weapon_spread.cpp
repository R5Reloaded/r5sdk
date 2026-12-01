#include "core/stdafx.h"
#include "weapon_spread.h"
#include "public/const.h"
#include "public/globalvars_base.h"
#include "vscript/vscript.h"
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript/languages/squirrel_re/include/sqvm.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace
{
using SpreadShot = void (*)(void* weapon, void* player);
using SpreadDecay = void (*)(void* weapon);
using SpreadGetter = float (*)(void* weapon);

struct NativeFunctions
{
    SpreadShot shot = nullptr;
    SpreadDecay decay = nullptr;
    SpreadGetter getter = nullptr;
    CGlobalVarsBase** globals = nullptr;
    const unsigned char* entityPool = nullptr;
    bool attached = false;
};

struct NativeLayout
{
    size_t playerData, hip, ads, kickTime, rate, delay;
    size_t predictionCount, predictionFlag, predictionByte, predictionEnabled, predictionTime;
};

// Actual S3 accumulator/getter/decay instructions establish these offsets.
// Do not derive them from the partially reversed client C_WeaponX layout.
constexpr NativeLayout layouts[] = {
    {0x1368, 0x1380, 0x1384, 0x1388, 0x2028, 0x202C,
     0x18A4, 0x27E0, 0x19F1, 0x2A4C, 0x1310},
    {0x1258, 0x1270, 0x1274, 0x1278, 0x1F98, 0x1F9C,
     0x1814, 0x2750, 0x1961, 0x29BC, 0x1200}
};

struct Binding
{
    int index = -1;
    unsigned int serial = 0;
    float minimum = 0.0f;
};

struct Registry
{
    std::mutex mutex;
    std::unordered_map<void*, Binding> weapons;
};

constexpr size_t maxBindings = 1024;
NativeFunctions native[2];
Registry registries[2];

size_t RoleIndex(WeaponSpreadRole role) { return static_cast<size_t>(role); }

template <typename T>
T Read(const void* entity, size_t offset)
{
    T value;
    memcpy(&value, static_cast<const unsigned char*>(entity) + offset, sizeof(value));
    return value;
}

bool Ready(WeaponSpreadRole role)
{
    const auto& functions = native[RoleIndex(role)];
    return functions.attached && functions.shot && functions.decay && functions.getter && functions.globals && functions.entityPool;
}

bool SlotMatches(WeaponSpreadRole role, void* weapon, int index, unsigned int serial)
{
    if (index <= 0 || index >= MAX_EDICTS)
        return false;
    const auto* pool = native[RoleIndex(role)].entityPool;
    if (!pool)
        return false;
    // Native client getters use index*32; server getters use index*48.
    // Both compare the full serial at +8 before reading the entity at +0.
    const size_t stride = role == WeaponSpreadRole::Client ? 0x20 : 0x30;
    const auto* info = pool + static_cast<size_t>(index) * stride;
    return Read<void*>(info, 0) == weapon && Read<unsigned int>(info, 8) == serial;
}

bool FindNetworkSlot(WeaponSpreadRole role, void* weapon, Binding& binding)
{
    // Registration is infrequent. A bounded scan avoids assuming a native
    // entity handle member offset or using the SDK's unmasked handle lookup.
    for (int index = 1; index < MAX_EDICTS; ++index)
    {
        const auto* pool = native[RoleIndex(role)].entityPool;
        if (!pool)
            return false;
        const size_t stride = role == WeaponSpreadRole::Client ? 0x20 : 0x30;
        const auto* info = pool + static_cast<size_t>(index) * stride;
        if (Read<void*>(info, 0) == weapon)
        {
            binding.index = index;
            binding.serial = Read<unsigned int>(info, 8);
            return true;
        }
    }
    return false;
}

bool GetBinding(WeaponSpreadRole role, void* weapon, Binding& binding)
{
    auto& registry = registries[RoleIndex(role)];
    std::lock_guard<std::mutex> lock(registry.mutex);
    const auto found = registry.weapons.find(weapon);
    if (found == registry.weapons.end())
        return false;
    if (!SlotMatches(role, weapon, found->second.index, found->second.serial))
    {
        registry.weapons.erase(found);
        return false;
    }
    binding = found->second;
    return true;
}

void WriteKick(WeaponSpreadRole role, void* weapon, size_t offset, float value)
{
    auto* field = reinterpret_cast<float*>(static_cast<unsigned char*>(weapon) + offset);
    if (*field == value)
        return;
    if (role == WeaponSpreadRole::Server)
    {
        // Both native SERVER spread paths notify this component before a
        // field write; preserve replication/prediction's dirty tracking.
        void* component = static_cast<unsigned char*>(weapon) + layouts[RoleIndex(role)].playerData;
        CallVFunc<void>(0, component, field);
    }
    *field = value;
}

void ClampKicks(WeaponSpreadRole role, void* weapon, const Binding& binding)
{
    const auto& layout = layouts[RoleIndex(role)];
    for (size_t offset : {layout.hip, layout.ads})
    {
        const float value = Read<float>(weapon, offset);
        if (std::isfinite(value) && value < binding.minimum)
        {
            WriteKick(role, weapon, offset, binding.minimum);
        }
    }
}

bool NativeTime(WeaponSpreadRole role, void* weapon, float& time, float& dt)
{
    auto* globals = *native[RoleIndex(role)].globals;
    if (!globals)
        return false;
    // Use the exact native source fields: +28 current simulation time,
    // +30 frame delta, with the same weapon prediction-time override.
    time = Read<float>(globals, 0x28);
    dt = Read<float>(globals, 0x30);
    const auto& layout = layouts[RoleIndex(role)];
    if ((Read<int>(weapon, layout.predictionCount) > 0 ||
         (Read<int>(weapon, layout.predictionFlag) == 0 && Read<unsigned char>(weapon, layout.predictionByte) == 0)) &&
        Read<int>(weapon, layout.predictionEnabled) > 0)
        time = Read<float>(weapon, layout.predictionTime);
    return std::isfinite(time) && std::isfinite(dt) && dt >= 0.0f;
}

void RecoverNegativeKicks(WeaponSpreadRole role, void* weapon, const Binding& binding)
{
    const auto& layout = layouts[RoleIndex(role)];
    float time, dt;
    if (!NativeTime(role, weapon, time, dt))
        return;
    const float lastKick = Read<float>(weapon, layout.kickTime);
    const float delay = Read<float>(weapon, layout.delay);
    const float rate = Read<float>(weapon, layout.rate);
    if (!std::isfinite(lastKick) || !std::isfinite(delay) || !std::isfinite(rate) ||
        rate < 0.0f || time < lastKick + delay)
        return;
    const float delta = rate * dt;
    if (!std::isfinite(delta) || delta <= 0.0f)
        return;
    for (size_t offset : {layout.hip, layout.ads})
    {
        const float value = Read<float>(weapon, offset);
        if (std::isfinite(value) && value < 0.0f)
        {
            // This is the donor negative branch. Native S3 handles positive
            // recovery immediately afterward using the same rate and delay.
            const float recovered = (std::min)(0.0f, (std::max)(binding.minimum, value) + delta);
            WriteKick(role, weapon, offset, recovered);
        }
    }
}

bool SetMinimum(WeaponSpreadRole role, void* weapon, float minimum)
{
    if (!Ready(role) || !weapon || !std::isfinite(minimum) || minimum > 0.0f ||
        !ThreadInMainOrServerFrameThread())
        return false;
    Binding binding;
    if (!FindNetworkSlot(role, weapon, binding))
        return false;
    binding.minimum = minimum;
    auto& registry = registries[RoleIndex(role)];
    {
        std::lock_guard<std::mutex> lock(registry.mutex);
        auto found = registry.weapons.find(weapon);
        if (found == registry.weapons.end())
        {
            for (auto entry = registry.weapons.begin(); entry != registry.weapons.end();)
                if (!SlotMatches(role, entry->first, entry->second.index, entry->second.serial))
                    entry = registry.weapons.erase(entry);
                else
                    ++entry;
            if (registry.weapons.size() >= maxBindings)
                return false;
            registry.weapons.emplace(weapon, binding);
        }
        else
        {
            if (found->second.index == binding.index && found->second.serial == binding.serial)
            {


            }
            found->second = binding;
        }
    }
    ClampKicks(role, weapon, binding);
    return true;
}

void ClearMinimum(WeaponSpreadRole role, void* weapon)
{
    auto& registry = registries[RoleIndex(role)];
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.weapons.erase(weapon);
}

void Shot(WeaponSpreadRole role, void* weapon, void* player)
{
    native[RoleIndex(role)].shot(weapon, player);
    Binding binding;
    if (GetBinding(role, weapon, binding))
        ClampKicks(role, weapon, binding);
}

void Decay(WeaponSpreadRole role, void* weapon)
{
    Binding binding;
    if (GetBinding(role, weapon, binding))
        RecoverNegativeKicks(role, weapon, binding);
    native[RoleIndex(role)].decay(weapon);
}

float Spread(WeaponSpreadRole role, void* weapon)
{
    const float spread = native[RoleIndex(role)].getter(weapon);
    Binding binding;
    return GetBinding(role, weapon, binding) && std::isfinite(spread) ? (std::max)(0.0f, spread) : spread;
}

void ClientShot(void* weapon, void* player) { Shot(WeaponSpreadRole::Client, weapon, player); }
void ServerShot(void* weapon, void* player) { Shot(WeaponSpreadRole::Server, weapon, player); }
void ClientDecay(void* weapon) { Decay(WeaponSpreadRole::Client, weapon); }
void ServerDecay(void* weapon) { Decay(WeaponSpreadRole::Server, weapon); }
float ClientSpread(void* weapon) { return Spread(WeaponSpreadRole::Client, weapon); }
float ServerSpread(void* weapon) { return Spread(WeaponSpreadRole::Server, weapon); }

template <WeaponSpreadRole role>
static SQRESULT ScriptSetMinimum(HSQUIRRELVM v)
{
    SQEntity weapon = nullptr;
    if (!v_sq_getentity(v, &weapon))
        SCRIPT_CHECK_AND_RETURN(v, SQ_ERROR);
    SQFloat minimum = 0.0f;
    const bool valid = SQ_SUCCEEDED(sq_getfloat(v, 2, &minimum));
    sq_pushbool(v, valid && SetMinimum(role, weapon, minimum));
    SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

template <WeaponSpreadRole role>
static SQRESULT ScriptClearMinimum(HSQUIRRELVM v)
{
    SQEntity weapon = nullptr;
    if (!v_sq_getentity(v, &weapon))
        SCRIPT_CHECK_AND_RETURN(v, SQ_ERROR);
    ClearMinimum(role, weapon);
    SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

template <WeaponSpreadRole role>
void Register(ScriptClassDescriptor_t* descriptor)
{
    descriptor->AddFunction("SetWeaponSpreadKickMinimum", "ScriptSetWeaponSpreadKickMinimum",
        "Opts this weapon into bounded signed spread kick and native-rate negative recovery; minimum must be finite and <= 0",
        "bool", "float minimum", false, ScriptSetMinimum<role>);
    descriptor->AddFunction("ClearWeaponSpreadKickMinimum", "ScriptClearWeaponSpreadKickMinimum",
        "Releases this weapon's signed spread support without resetting its current kick",
        "void", "", false, ScriptClearMinimum<role>);
}
} // namespace

void WeaponSpread_ClearBindings(WeaponSpreadRole role)
{
    auto& registry = registries[RoleIndex(role)];
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.weapons.clear();
}

void WeaponSpread_RegisterClientFunctions(ScriptClassDescriptor_t* descriptor) { Register<WeaponSpreadRole::Client>(descriptor); }
void WeaponSpread_RegisterServerFunctions(ScriptClassDescriptor_t* descriptor) { Register<WeaponSpreadRole::Server>(descriptor); }

void WeaponSpread_DiscoverFunctions(bool discoverClient, bool discoverServer)
{
    if (discoverClient)
    {
    auto& client = native[RoleIndex(WeaponSpreadRole::Client)];
    Module_FindPattern(g_GameDll, "48 89 5C 24 08 57 48 83 EC 20 48 8B FA 48 8B D9 E8 ?? ?? ?? ?? 84 C0 0F 85 60 01 00 00").GetPtr(client.shot);
    Module_FindPattern(g_GameDll, "48 89 5C 24 10 48 89 6C 24 18 57 48 83 EC 20 48 8B D9 48 8D 2D ?? ?? ?? ?? 8B 89 00 13 00 00 83 F9 FF 74 27").GetPtr(client.decay);
    Module_FindPattern(g_GameDll, "40 53 48 83 EC 20 8B 81 00 13 00 00 48 8B D9 83 F8 FF 74 63 0F B7 C8 48 8D 15 ?? ?? ?? ?? 48 C1 E1 05").GetPtr(client.getter);
    if (client.decay)
        CMemory(client.decay).FindPatternSelf("48 8B 05", CMemory::Direction::DOWN, 0x90).ResolveRelativeAddressSelf(3, 7).GetPtr(client.globals);
    if (client.getter)
        CMemory(client.getter).FindPatternSelf("48 8D 15", CMemory::Direction::DOWN, 0x40).ResolveRelativeAddressSelf(3, 7).GetPtr(client.entityPool);
    }
    if (discoverServer)
    {
    auto& server = native[RoleIndex(WeaponSpreadRole::Server)];
    Module_FindPattern(g_GameDll, "48 89 5C 24 18 57 48 83 EC 30 48 8B FA 48 8B D9 E8 ?? ?? ?? ?? 84 C0 0F 85 EA 01 00 00").GetPtr(server.shot);
    Module_FindPattern(g_GameDll, "48 89 5C 24 10 57 48 83 EC 40 48 8B D9 8B 89 F0 11 00 00 83 F9 FF 74 33 0F B7 C1 C1 E9 10 48 8D 3C 40").GetPtr(server.decay);
    Module_FindPattern(g_GameDll, "48 89 5C 24 08 57 48 83 EC 20 48 8B D9 8B 89 F0 11 00 00 83 F9 FF 74 59 0F B7 C1 C1 E9 10 48 8D 3C 40").GetPtr(server.getter);
    if (server.decay)
        CMemory(server.decay).FindPatternSelf("48 8B 05", CMemory::Direction::DOWN, 0x90).ResolveRelativeAddressSelf(3, 7).GetPtr(server.globals);
    if (server.getter)
        CMemory(server.getter).FindPatternSelf("48 8D 05", CMemory::Direction::DOWN, 0x40).ResolveRelativeAddressSelf(3, 7).GetPtr(server.entityPool);
    }
}

void WeaponSpread_LogFunctions()
{
    const auto& client = native[RoleIndex(WeaponSpreadRole::Client)];
    LogFunAdr("WeaponSpread_ClientShot", client.shot);
    LogFunAdr("WeaponSpread_ClientDecay", client.decay);
    LogFunAdr("WeaponSpread_ClientGetter", client.getter);
    LogVarAdr("WeaponSpread_ClientGlobals", client.globals);
    LogVarAdr("WeaponSpread_ClientEntityPool", client.entityPool);
    const auto& server = native[RoleIndex(WeaponSpreadRole::Server)];
    LogFunAdr("WeaponSpread_ServerShot", server.shot);
    LogFunAdr("WeaponSpread_ServerDecay", server.decay);
    LogFunAdr("WeaponSpread_ServerGetter", server.getter);
    LogVarAdr("WeaponSpread_ServerGlobals", server.globals);
    LogVarAdr("WeaponSpread_ServerEntityPool", server.entityPool);
}

void V_Weapon_Spread::Detour(bool attach) const
{
    for (size_t index = 0; index < 2; ++index)
    {
        auto& functions = native[index];
        if (!functions.shot || !functions.decay || !functions.getter || !functions.globals || !functions.entityPool)
            continue;
        DetourSetup(&functions.shot, index == 0 ? ClientShot : ServerShot, attach);
        DetourSetup(&functions.decay, index == 0 ? ClientDecay : ServerDecay, attach);
        DetourSetup(&functions.getter, index == 0 ? ClientSpread : ServerSpread, attach);
        functions.attached = attach;
        if (!attach)
            WeaponSpread_ClearBindings(static_cast<WeaponSpreadRole>(index));
    }
}
