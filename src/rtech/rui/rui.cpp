//=============================================================================//
//
// Purpose: rUI Utilities
//
//=============================================================================//

#include "core/stdafx.h"

#include "rui.h"
#include "rtech/pak/pakstate.h"
#include "rtech/pak/paktools.h"
#include "tier1/cvar.h"
#include <gameui/IRUIDebugger.h>
#include <vscript/languages/squirrel_re/include/squirrel.h>
#include <vscript/languages/squirrel_re/include/sqvm.h>
#include <vscript/languages/squirrel_re/include/sqarray.h>
#include <vscript/languages/squirrel_re/include/sqstring.h>
#include <vscript/languages/squirrel_re/vsquirrel.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

static ConVar rui_drawEnable("rui_drawEnable", "1", FCVAR_RELEASE, "Draws the RUI if set", false, 0.f, false, 0.f, "1 = draw; 0 (zero) = no draw");
static ConVar rui_codeAsserts("rui_codeAsserts", "0", FCVAR_RELEASE, "Prints the RUI code assertions that fail to the console if set", false, 0.f, false, 0.f, "1 = print; 0 (zero) = no print");

struct RuiLocalizationAlias
{
	std::string ruiName;
	std::string token;
	std::string replacement;
};

using RuiLocalizationAliases = std::vector<RuiLocalizationAlias>;
static std::mutex s_ruiLocalizationAliasMutex;
static std::shared_ptr<const RuiLocalizationAliases> s_ruiLocalizationAliases;
static std::atomic<bool> s_hasRuiLocalizationAliases{false};
static decltype(RuiFuncs_s::Localize) s_nativeRuiLocalize;

struct RuiLayerHide
{
	std::string ruiName;
	u16 transformIndex;
	u16 expectedTransformCount;
};
using RuiLayerHides = std::vector<RuiLayerHide>;
static std::mutex s_ruiLayerHideMutex;
static std::shared_ptr<const RuiLayerHides> s_ruiLayerHides;
static std::atomic<bool> s_hasRuiLayerHides{false};

struct RuiPanelSlot
{
	u32 handle = UINT32_MAX;
	u32 state = 0;
	RuiHeader_s* header = nullptr;
};
static_assert(sizeof(RuiPanelSlot) == 0x10);
static_assert(sizeof(RuiArgCluster_s) == 0x12);

struct RuiPanelVariant
{
	RuiPanelSlot* slot;
	RuiPanelSlot original;
	u32 replacement;
};

static std::mutex s_ruiPanelVariantMutex;
static std::vector<RuiPanelVariant> s_ruiPanelVariants;
static std::atomic<bool> s_hasRuiPanelVariants{false};

static RuiPanelSlot* Rui_GetPanelSlot(SQVM* vm, void*& panel)
{
	HSQOBJECT object;
	if (!ThreadInMainThread() || !v_Rui_ResolveScriptHud || !s_ruiScriptHudClassTag ||
		SQ_FAILED(sq_getstackobj(vm, 2, &object)))
		return nullptr;

	void* nativeHud = v_Rui_ResolveScriptHud(vm, &object, s_ruiScriptHudClassTag);
	if (!nativeHud)
		return nullptr;

	// Hud_GetRui uses the ScriptHud wrapper's panel and these two VGUI class predicates.
	panel = *reinterpret_cast<void**>(static_cast<byte*>(nativeHud) + 0x28);
	if (!panel)
		return nullptr;

	using PanelPredicate = bool (*)(void*);
	const auto methods = *reinterpret_cast<PanelPredicate**>(panel);
	if (!methods[0x658 / sizeof(void*)](panel))
		return nullptr;

	const ptrdiff_t offset = methods[0x610 / sizeof(void*)](panel) ? 0x6D0 : 0x280;
	return reinterpret_cast<RuiPanelSlot*>(static_cast<byte*>(panel) + offset);
}

static RuiScriptInstance_s* Rui_GetLiveSlot(const u32 handle)
{
	constexpr u32 slotMask = 0xFFF;
	const u32 index = handle & slotMask;
	if (!s_ruiTracker || handle == UINT32_MAX || index >= MAX_RUI_SCRIPT_INSTANCES)
		return nullptr;

	RuiScriptInstance_s& slot = s_ruiTracker->scriptInstances[index];
	u32 storedHandle;
	memcpy(&storedHandle, slot.unk, sizeof(storedHandle));
	return slot.instance && storedHandle == handle && slot.state <= 1 ? &slot : nullptr;
}

static RuiHeader_s* Rui_FindPanelVariantAsset(const char* name)
{
	if (!g_pakGlobals)
		return nullptr;

	std::string path(name);
	constexpr size_t extensionLength = sizeof(".rpak") - 1;
	if (path.size() < extensionLength || V_stricmp(path.c_str() + path.size() - extensionLength, ".rpak"))
		path += ".rpak";
	std::replace(path.begin(), path.end(), '/', '\\');
	const PakGuid_t guid = Pak_StringToGuid(path.c_str());
	if (!guid)
		return nullptr;

	// The native RUI loader reports a fatal engine error for missing assets. Read the
	// same loaded GUID table and verify the asset binding before interpreting its header.
	constexpr u32 uiAssetType = 'u' | ('i' << 8);
	u32 index = static_cast<u32>(guid) & PAK_MAX_LOADED_ASSETS_MASK;
	for (u32 checked = 0; checked < PAK_MAX_LOADED_ASSETS; ++checked)
	{
		const PakAssetShort_s& entry = g_pakGlobals->loadedAssets[index];
		if (!entry.guid)
			return nullptr;
		if (entry.guid == guid)
		{
			if (!entry.head || entry.trackerIndex >= PAK_MAX_TRACKED_ASSETS)
				return nullptr;

			const PakAssetTracker_s& tracker = g_pakGlobals->trackedAssets[entry.trackerIndex];
			if (tracker.assetTypeHashIdx >= PAK_MAX_TRACKED_TYPES ||
				g_pakGlobals->assetBindings[tracker.assetTypeHashIdx].extension != uiAssetType)
				return nullptr;

			return static_cast<RuiHeader_s*>(entry.head);
		}
		index = (index + 1) & PAK_MAX_LOADED_ASSETS_MASK;
	}
	return nullptr;
}

static const RuiArg_s* Rui_FindPanelVariantArg(const RuiHeader_s* header, const char* name)
{
	if (!header->argClusters || !header->args)
		return nullptr;

	for (u16 i = 0; i < header->argClusterCount; ++i)
	{
		const RuiArgCluster_s& cluster = header->argClusters[i];
		const u32 count = cluster.argCount;
		if (!count || (count & (count - 1)) || cluster.argIndex + count > header->argCount)
			continue;

		u32 hash = 0;
		for (const unsigned char* c = reinterpret_cast<const unsigned char*>(name); *c; ++c)
			hash = (*c + static_cast<u8>(cluster.byte1) * hash + static_cast<u8>(cluster.byte2)) ^ (hash >> 20);

		const RuiArg_s& argument = header->args[cluster.argIndex + (hash & (count - 1))];
		if (static_cast<u16>(argument.shortHash) == static_cast<u16>(hash >> 4) && argument.valueOffset >= 0)
			return &argument;
	}
	return nullptr;
}

static bool Rui_CopyPanelVariantArg(RuiScriptInstance_s* original, RuiScriptInstance_s* replacement, const char* name)
{
	const RuiArg_s* const from = Rui_FindPanelVariantArg(original->instance->header, name);
	const RuiArg_s* const to = Rui_FindPanelVariantArg(replacement->instance->header, name);
	if (!from || !to || from->type != to->type)
		return false;

	const auto fieldType = from->type;
	const bool ownedString = fieldType == RuiArgumentType_e::TYPE_STRING || fieldType == RuiArgumentType_e::TYPE_ASSET ||
		fieldType == RuiArgumentType_e::TYPE_IMAGE || fieldType == RuiArgumentType_e::TYPE_FONT_FACE;
	size_t size = sizeof(const char*);
	if (!ownedString)
	{
		switch (fieldType)
		{
		case RuiArgumentType_e::TYPE_BOOL: size = sizeof(bool); break;
		case RuiArgumentType_e::TYPE_INT:
		case RuiArgumentType_e::TYPE_FLOAT:
		case RuiArgumentType_e::TYPE_GAMETIME:
		case RuiArgumentType_e::TYPE_WALLTIME:
		case RuiArgumentType_e::TYPE_FONT_HASH: size = sizeof(u32); break;
		case RuiArgumentType_e::TYPE_FLOAT2: size = 2 * sizeof(float); break;
		case RuiArgumentType_e::TYPE_FLOAT3: size = 3 * sizeof(float); break;
		case RuiArgumentType_e::TYPE_COLOR_ALPHA: size = 4 * sizeof(float); break;
		default: return false;
		}
	}

	if (static_cast<size_t>(from->valueOffset) + size > original->instance->header->ruiDataStructSize ||
		static_cast<size_t>(to->valueOffset) + size > replacement->instance->header->ruiDataStructSize)
		return false;

	const byte* const source = original->instance->data + from->valueOffset;
	byte* const destination = replacement->instance->data + to->valueOffset;
	if (ownedString)
	{
		const char* value;
		memcpy(&value, source, sizeof(value));
		v_Rui_SetOwnedString(replacement, reinterpret_cast<const char**>(destination), value ? value : "");
	}
	else
		memcpy(destination, source, size);
	return true;
}

static bool Rui_SetPanelVariant(SQVM* vm)
{
	void* panel = nullptr;
	RuiPanelSlot* const slot = Rui_GetPanelSlot(vm, panel);
	const char* assetName = nullptr;
	HSQOBJECT args;
	if (!slot || !v_Rui_LoadAssetForVGuiPanel || !v_Rui_Destroy || !v_Rui_SetOwnedString ||
		SQ_FAILED(sq_getstring(vm, 3, &assetName)) || !assetName || !*assetName ||
		SQ_FAILED(sq_getstackobj(vm, 4, &args)) || sq_type(args) != OT_ARRAY || _array(args)->Size() > 64)
		return false;

	{
		const std::lock_guard<std::mutex> lock(s_ruiPanelVariantMutex);
		if (std::any_of(s_ruiPanelVariants.begin(), s_ruiPanelVariants.end(), [slot](const RuiPanelVariant& variant)
			{ return variant.slot == slot; }))
			return false;
	}

	RuiPanelSlot replacement;
	replacement.header = Rui_FindPanelVariantAsset(assetName);
	if (!replacement.header || !v_Rui_LoadAssetForVGuiPanel(slot, panel))
		return false;
	const RuiPanelSlot originalSlot = *slot;

	// Create and initialize the candidate before replacing the live descriptor. Stock .res setup
	// likewise initializes the new instance's scalar fields before the renderer draws it.
	if (!v_Rui_LoadAssetForVGuiPanel(&replacement, panel))
		return false;

	RuiScriptInstance_s* const original = Rui_GetLiveSlot(originalSlot.handle);
	RuiScriptInstance_s* const candidate = Rui_GetLiveSlot(replacement.handle);
	bool copied = original && candidate && original->instance->header == originalSlot.header &&
		candidate->instance->header == replacement.header && candidate->state == 0;
	for (SQInteger i = 0; copied && i < _array(args)->Size(); ++i)
	{
		SQObjectPtr name;
		copied = _array(args)->Get(i, name) && sq_type(name) == OT_STRING &&
			Rui_CopyPanelVariantArg(original, candidate, _stringval(name));
	}
	if (copied)
	{
		const std::lock_guard<std::mutex> lock(s_ruiPanelVariantMutex);
		if (slot->handle == originalSlot.handle && slot->header == originalSlot.header &&
			Rui_GetLiveSlot(originalSlot.handle) && Rui_GetLiveSlot(replacement.handle))
		{
			s_ruiPanelVariants.push_back({slot, originalSlot, replacement.handle});
			*slot = replacement;
			s_hasRuiPanelVariants.store(true, std::memory_order_release);
			return true;
		}
	}
	if (Rui_GetLiveSlot(replacement.handle))
		v_Rui_Destroy(replacement.handle);
	return false;
}

static bool Rui_ResetPanelVariant(SQVM* vm)
{
	void* panel = nullptr;
	RuiPanelSlot* const slot = Rui_GetPanelSlot(vm, panel);
	if (!slot)
		return false;

	u32 replacement;
	{
		const std::lock_guard<std::mutex> lock(s_ruiPanelVariantMutex);
		const auto variant = std::find_if(s_ruiPanelVariants.begin(), s_ruiPanelVariants.end(), [slot](const RuiPanelVariant& entry)
			{ return entry.slot == slot; });
		if (variant == s_ruiPanelVariants.end())
			return true;
		if (slot->handle != variant->replacement)
			return false;

		replacement = variant->replacement;
		RuiPanelSlot original = variant->original;
		if (!Rui_GetLiveSlot(original.handle))
		{
			// Permit the stock control to recreate its original layout if an external owner
			// already destroyed the saved instance.
			original.handle = UINT32_MAX;
			original.state = 0;
		}
		*slot = original;
		s_ruiPanelVariants.erase(variant);
		s_hasRuiPanelVariants.store(!s_ruiPanelVariants.empty(), std::memory_order_release);
	}
	if (Rui_GetLiveSlot(replacement))
		v_Rui_Destroy(replacement);
	return true;
}

int Rui_SetPanelVariantFromScript(SQVM* vm)
{
	sq_pushbool(vm, Rui_SetPanelVariant(vm));
	return 1;
}

int Rui_ResetPanelVariantFromScript(SQVM* vm)
{
	sq_pushbool(vm, Rui_ResetPanelVariant(vm));
	return 1;
}

int Rui_GetPanelLayoutNameFromScript(SQVM* vm)
{
	void* panel = nullptr;
	const RuiPanelSlot* const slot = Rui_GetPanelSlot(vm, panel);
	const char* const name = slot && slot->header ? slot->header->name : nullptr;
	sq_pushstring(vm, name ? name : "", -1);
	return 1;
}

static void Rui_DestroyPanelVariant(const u32 handle)
{
	if (!s_hasRuiPanelVariants.load(std::memory_order_acquire))
		return v_Rui_Destroy(handle);

	u32 original = UINT32_MAX;
	{
		const std::lock_guard<std::mutex> lock(s_ruiPanelVariantMutex);
		const auto variant = std::find_if(s_ruiPanelVariants.begin(), s_ruiPanelVariants.end(), [handle](const RuiPanelVariant& entry)
			{ return entry.replacement == handle; });
		if (variant != s_ruiPanelVariants.end())
		{
			// A panel destructor or resource reload owns the replacement. It cannot also see the
			// saved stock instance, and the panel pointer is no longer needed to destroy that instance.
			original = variant->original.handle;
			s_ruiPanelVariants.erase(variant);
			s_hasRuiPanelVariants.store(!s_ruiPanelVariants.empty(), std::memory_order_release);
		}
	}
	v_Rui_Destroy(handle);
	if (Rui_GetLiveSlot(original))
		v_Rui_Destroy(original);
}

void Rui_SetLocalizationAlias(const char* ruiName, const char* token, const char* replacement)
{
	const std::lock_guard<std::mutex> lock(s_ruiLocalizationAliasMutex);
	const auto current = std::atomic_load(&s_ruiLocalizationAliases);
	auto updated = current ? std::make_shared<RuiLocalizationAliases>(*current) : std::make_shared<RuiLocalizationAliases>();

	const auto existing = std::find_if(updated->begin(), updated->end(), [ruiName, token](const RuiLocalizationAlias& alias)
	{
		return alias.ruiName == ruiName && alias.token == token;
	});

	if (existing == updated->end())
		updated->push_back({ruiName, token, replacement});
	else
		existing->replacement = replacement;

	std::atomic_store(&s_ruiLocalizationAliases, std::shared_ptr<const RuiLocalizationAliases>(std::move(updated)));
	s_hasRuiLocalizationAliases.store(true, std::memory_order_release);
}

void Rui_ClearLocalizationAliases()
{
	const std::lock_guard<std::mutex> lock(s_ruiLocalizationAliasMutex);
	s_hasRuiLocalizationAliases.store(false, std::memory_order_release);
	std::atomic_store(&s_ruiLocalizationAliases, std::shared_ptr<const RuiLocalizationAliases>{});
}

bool Rui_SetLayerHidden(const char* ruiName, const int transformIndex, const int expectedTransformCount, const bool hidden)
{
	if (!ruiName || !*ruiName || strlen(ruiName) > 127 || expectedTransformCount < 1 ||
		expectedTransformCount > 4096 || transformIndex < 0 || transformIndex >= expectedTransformCount)
		return false;
	const std::lock_guard<std::mutex> lock(s_ruiLayerHideMutex);
	const auto current = std::atomic_load(&s_ruiLayerHides);
	auto updated = current ? std::make_shared<RuiLayerHides>(*current) : std::make_shared<RuiLayerHides>();
	const auto existing = std::find_if(updated->begin(), updated->end(), [=](const RuiLayerHide& entry)
	{
		return entry.ruiName == ruiName && entry.transformIndex == transformIndex && entry.expectedTransformCount == expectedTransformCount;
	});
	if (hidden && existing == updated->end())
	{
		if (updated->size() >= 128)
			return false;
		updated->push_back({ruiName, static_cast<u16>(transformIndex), static_cast<u16>(expectedTransformCount)});
	}
	else if (!hidden && existing != updated->end())
		updated->erase(existing);
	const bool hasEntries = !updated->empty();
	std::atomic_store(&s_ruiLayerHides, std::shared_ptr<const RuiLayerHides>(std::move(updated)));
	s_hasRuiLayerHides.store(hasEntries, std::memory_order_release);
	return true;
}

void Rui_ClearLayerHides()
{
	const std::lock_guard<std::mutex> lock(s_ruiLayerHideMutex);
	s_hasRuiLayerHides.store(false, std::memory_order_release);
	std::atomic_store(&s_ruiLayerHides, std::shared_ptr<const RuiLayerHides>{});
}

static void Rui_ApplyLayerHides(RuiInstance_s* instance)
{
	if (!s_hasRuiLayerHides.load(std::memory_order_acquire) || !instance || !instance->header ||
		!instance->header->name || !instance->str_v1)
		return;
	const auto entries = std::atomic_load(&s_ruiLayerHides);
	if (!entries)
		return;
	// This runs immediately after this owner's native draw, before another
	// callback can reuse its transform scratch. Target GetTransformSize returns
	// context+3E90; resolved quads are+CB0 beyond that and count at context+8.
	static_assert(offsetof(RuiInstance_s, str_v1) == 0x18);
	static_assert(offsetof(RuiHeader_s, unk_4A) == 0x4A);
	auto* context = static_cast<byte*>(instance->str_v1);
	for (const RuiLayerHide& entry : *entries)
	{
		if (entry.ruiName != instance->header->name || instance->header->unk_4A != entry.expectedTransformCount)
			continue;
		u32 count;
		memcpy(&count, context + 8, sizeof(count));
		if (count != entry.expectedTransformCount || entry.transformIndex >= count)
			continue;
		// Degenerate only the selected transform. Preserve the original native
		// callback, arguments, timing, all other layers and topology ownership.
		const __m128 emptyAxes = _mm_setzero_ps();
		memcpy(context + 0x4B40 + static_cast<size_t>(entry.transformIndex) * 0x20, &emptyAxes, sizeof(emptyAxes));
	}
}

static const char* Rui_Localize(RuiInstance_s* rui, const char* key, __int64 a3, __int64 a4, __int64 a5, __int64 a6, __int64 a7)
{
	if (s_hasRuiLocalizationAliases.load(std::memory_order_acquire) && key && key[0] == '#' && rui && rui->header && rui->header->name)
	{
		// Script shutdown may clear the registry while RUI jobs are rendering.
		const auto aliases = std::atomic_load(&s_ruiLocalizationAliases);
		if (aliases)
		{
			for (const RuiLocalizationAlias& alias : *aliases)
			{
				if (alias.ruiName == rui->header->name && alias.token == key)
					return s_nativeRuiLocalize(rui, alias.replacement.c_str(), a3, a4, a5, a6, a7);
			}
		}
	}

	return s_nativeRuiLocalize(rui, key, a3, a4, a5, a6, a7);
}

//-----------------------------------------------------------------------------
// Purpose: draw RUI frame
//-----------------------------------------------------------------------------
static bool Rui_Draw(__int64* a1, __m128* a2, const __m128i* a3, __int64 a4, __m128* a5)
{
	if (!rui_drawEnable.GetBool())
		return false;

	const bool drawn = v_Rui_Draw(a1, a2, a3, a4, a5);
	if (drawn)
		Rui_ApplyLayerHides(reinterpret_cast<RuiInstance_s*>(a2));
	return drawn;
}

static void Rui_CodeAssert(RuiInstance_s* const ruiInstance, const char* const errorMsg)
{
	if (rui_codeAsserts.GetBool())
	{
		Error(eDLL_T::UI, 0, "%s", errorMsg);
		Assert(0);
	}

	ruiInstance->hasError = true;
}
//
//static u32 Rui_CreateClientScriptInstance(RuiHeader_s* asset, RuiDrawGroup_e drawGroup, u16 hash, i32 a4, i32 a5)
//{
//	const u32 returnValue = v_Rui_CreateClientScriptInstance(asset, drawGroup, hash, a4, a5);
//	const u16 handle = static_cast<u16>(returnValue);
//
//	if (returnValue != 0xFFFFFFFF)
//	{
//		// exclude all the draw groups that i know are not intended for script
//		if (drawGroup != 0 && drawGroup != 1 && drawGroup != 4)
//		{
//			CSquirrelVM* clientVm = g_pClientScript;
//			HSQUIRRELVM vm = clientVm->GetVM();
//
//			// hacky sure but it works!
//			if (vm && vm->_stacklevel != 0)
//			{
//				SQStackInfos si;
//				if (SQ_FAILED(v_sq_stackinfos(vm, 1, &si, vm->_stacklevel)))
//					si.funcname = "(unk)";
//
//				g_ruiDebugger.RecordSource(handle, si.funcname);
//			}
//			else
//				g_ruiDebugger.RecordSource(handle, "(stacklevel == 0)");
//		}
//		else
//			g_ruiDebugger.RecordSource(handle, "NATIVE");
//	}
//
//	return returnValue;
//}

//static void Rui_Destroy(u16 handle)
//{
//	//const RuiScriptInstance_s* scriptInstance = &s_ruiTracker->scriptInstances[handle & 0xFFF];
//
//	//if (scriptInstance->instance)
//	//	Msg(eDLL_T::UI, "Destroying client script RUI instance: \"%s\"\n", scriptInstance->instance->header->name);
//	//else
//	//	Msg(eDLL_T::UI, "Destroying client script RUI instance: handle %u\n", handle);
//
//	g_ruiDebugger.RemoveSource(handle);
//
//	return v_Rui_Destroy(handle);
//}
//
//static bool Rui_LoadAssetForVGuiPanel(void* a1, void* panel)
//{
//	const int v2 = *reinterpret_cast<int*>((char*)a1 + 4);
//
//	// idk what any of these numbers mean
//	if (v2 == 1)
//		return true;
//
//	if (v2 == 0)
//	{
//		RuiHeader_s* asset = *reinterpret_cast<RuiHeader_s**>((char*)a1 + 8);
//
//		if (asset)
//		{
//			const u32 handle = Rui_CreateClientScriptInstance(asset, RUI_DRAW_NATIVE, 0, -1, 0);
//
//			*reinterpret_cast<int*>(a1) = handle;
//
//			if (handle != UINT32_MAX)
//			{
//				*reinterpret_cast<int*>((char*)a1 + 4) = 1;
//
//				const char* panelName = (const char*)(*(__int64(__fastcall**)(void*))(*(_QWORD*)panel + 192LL))(panel);
//
//				g_ruiDebugger.RecordSource(static_cast<u16>(handle), panelName);
//
//				v_sub_140937E40(s_ruiTracker->scriptInstances[handle & 0xFFF].instance, panel);
//				return true;
//			}
//		}
//		*reinterpret_cast<int*>((char*)a1 + 4) = 2;
//	}
//
//	return false;
//}

void V_Rui::Detour(const bool bAttach) const
{
	DetourSetup(&v_Rui_Draw, &Rui_Draw, bAttach);
	DetourSetup(&v_Rui_Destroy, &Rui_DestroyPanelVariant, bAttach);

	void* orgCodeAssertMethod;
	CMemory::HookVirtualMethod((uintptr_t)s_ruiApi, Rui_CodeAssert, 2, &orgCodeAssertMethod);

	constexpr ptrdiff_t localizeMethodIndex = 9;
	static_assert(offsetof(RuiFuncs_s, Localize) == localizeMethodIndex * sizeof(void*));

	void* previousLocalizeMethod;
	if (bAttach)
	{
		s_nativeRuiLocalize = s_ruiApi->Localize;
		CMemory::HookVirtualMethod((uintptr_t)s_ruiApi, Rui_Localize, localizeMethodIndex, &previousLocalizeMethod);
	}
	else if (s_nativeRuiLocalize)
	{
		CMemory::HookVirtualMethod((uintptr_t)s_ruiApi, s_nativeRuiLocalize, localizeMethodIndex, &previousLocalizeMethod);
		Rui_ClearLocalizationAliases();
		Rui_ClearLayerHides();
	}

	//DetourSetup(&v_Rui_LoadAssetForVGuiPanel, &Rui_LoadAssetForVGuiPanel, bAttach);
	//DetourSetup(&v_Rui_CreateClientScriptInstance, &Rui_CreateClientScriptInstance, bAttach);
	//DetourSetup(&v_Rui_Destroy, &Rui_Destroy, bAttach);
}
