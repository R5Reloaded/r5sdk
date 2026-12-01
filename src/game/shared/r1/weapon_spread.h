#pragma once

struct ScriptClassDescriptor_t;

enum class WeaponSpreadRole
{
    Client,
    Server
};

void WeaponSpread_ClearBindings(WeaponSpreadRole role);
void WeaponSpread_RegisterClientFunctions(ScriptClassDescriptor_t* descriptor);
void WeaponSpread_RegisterServerFunctions(ScriptClassDescriptor_t* descriptor);
void WeaponSpread_DiscoverFunctions(bool client, bool server);
void WeaponSpread_LogFunctions();

class V_Weapon_Spread : public IDetour
{
    void GetAdr() const override { WeaponSpread_LogFunctions(); }
    void GetFun() const override
    {
#ifdef DEDICATED
        constexpr bool client = false;
#else
        constexpr bool client = true;
#endif
#ifdef CLIENT_DLL
        constexpr bool server = false;
#else
        constexpr bool server = true;
#endif
        // This class is instantiated by each DLL's core, while the helper
        // implementation is linked from the shared static library.
        WeaponSpread_DiscoverFunctions(client, server);
    }
    void GetVar() const override { }
    void GetCon() const override { }
    void Detour(bool attach) const override;
};
