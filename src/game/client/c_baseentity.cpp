//====== Copyright 1996-2005, Valve Corporation, All rights reserved. =======//
//
// Purpose: 
//
// $NoKeywords: $
//===========================================================================//

#include "core/stdafx.h"
#include "game/client/c_baseentity.h"
#include <atomic>

const HSCRIPT C_BaseEntity::GetScriptInstance()
{
    return v_C_BaseEntity__GetScriptInstance(this);
}

// The full native handle in the upper word prevents an old hide from affecting
// a replacement entity. The renderer can read these masks on its worker threads.
static std::atomic<uint64_t> s_scriptLocalRenderHides[MAX_EDICTS]{};

bool C_BaseEntity::SetScriptLocalRenderHidden(const CBaseHandle& handle, int viewSlot, bool hidden)
{
    if (!v_C_BaseEntity__IsHiddenForLocalView || !handle.IsValid() || m_RefEHandle != handle)
        return false;

    const auto fullHandle = static_cast<uint32_t>(handle.ToInt());
    const auto index = fullHandle & ENT_ENTRY_MASK;
    if (index == 0 || index >= MAX_EDICTS || viewSlot < 0 || viewSlot >= MAX_SPLITSCREEN_CLIENTS)
        return false;

    auto& entry = s_scriptLocalRenderHides[index];
    const uint64_t current = entry.load(std::memory_order_relaxed);
    uint32_t mask = (current >> 32) == fullHandle ? static_cast<uint32_t>(current) : 0;
    const uint32_t bit = 1u << viewSlot;
    if (((mask & bit) != 0) == hidden)
        return false;

    mask = hidden ? mask | bit : mask & ~bit;
    entry.store((static_cast<uint64_t>(fullHandle) << 32) | mask, std::memory_order_release);
    // The native local visibility setters use this virtual to refresh drawing.
    CallVFunc<void>(0x328 / sizeof(void*), this);
    return true;
}

void C_BaseEntity::ClearScriptLocalRenderHides()
{
    for (auto& entry : s_scriptLocalRenderHides)
        entry.store(0, std::memory_order_release);
}

bool C_BaseEntity::IsHiddenForLocalView(C_BaseEntity* entity, int viewSlot)
{
    // The native predicate at +0x618120 returns true to suppress rendering.
    if (entity && viewSlot >= 0 && viewSlot < MAX_SPLITSCREEN_CLIENTS)
    {
        const auto fullHandle = static_cast<uint32_t>(entity->m_RefEHandle.ToInt());
        const auto index = fullHandle & ENT_ENTRY_MASK;
        if (index > 0 && index < MAX_EDICTS)
        {
            const uint64_t current = s_scriptLocalRenderHides[index].load(std::memory_order_acquire);
            if ((current >> 32) == fullHandle && (static_cast<uint32_t>(current) & (1u << viewSlot)))
                return true;
        }
    }
    return v_C_BaseEntity__IsHiddenForLocalView(entity, viewSlot);
}
