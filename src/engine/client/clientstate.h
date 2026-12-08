#pragma once
#include "tier1/NetAdr.h"
#include "tier1/mempool.h"
#include "common/protocol.h"
#include "public/inetmsghandler.h"
#include "engine/isnapshotmgr.h"
#include "engine/net_chan.h"
#include "engine/networkstringtable.h"
#include "engine/clockdriftmgr.h"
#include "engine/framesnapshot.h"
#include "engine/packed_entity.h"
#include "datablock_receiver.h"

struct connectparams_t
{
	const char* netAdr;
	const char* netKey;
	int unkReconnect;
	int unk;
	bool challengeRequest;
	bool asSpectator_MAYBE;
};

struct RemoteMatchInfo_s // todo: dump an r2 packet to reverse more of it?
{
	char		serverAddress[128];		// 0x000

	uint32_t	field_080;				// 0x080
	bool		field_084;				// 0x084
	uint8_t		pad_085[3];

	uint32_t	field_088;				// 0x088
	int32_t		field_08C;				// 0x08C
	int64_t		field_090;				// 0x090

	char		field_098[128];			// 0x098
	char		datacenter[64];			// 0x118
	char		gamemode[32];			// 0x158
	char		field_178[32];			// 0x178
	char		playlist[32];			// 0x198
	char		map[32];			// 0x1B8

	uint16_t	field_1D8;				// 0x1D8
	uint16_t	pad_1DA;

	uint32_t	field_1DC;				// 0x1DC
	uint32_t	maxClients;				// 0x1E0
	uint32_t	numClients;				// 0x1E4

	uint32_t	field_1E8;				// 0x1E8
	uint32_t	field_1EC;				// 0x1EC
	uint32_t	field_1F0;				// 0x1F0
	uint32_t	field_1F4;				// 0x1F4

	int32_t		field_1F8;				// 0x1F8
	int32_t		field_1FC;				// 0x1FC
	int32_t		field_200;				// 0x200
	int32_t		field_204;				// 0x204

	uint32_t	field_208;				// 0x208
	uint32_t	field_20C;				// 0x20C
	uint32_t	field_210;				// 0x210
	uint32_t	field_214;				// 0x214

	uint8_t		clientInfo[0xB400];	// 0x218
	int32_t		teamScores[MAX_TEAMS];		// 0xB618
};

class CClientSnapshotManager : public IClientSnapshotManager
{
public:
	virtual ~CClientSnapshotManager(void){};

	SnapshotFrame* m_Frames;
	CUtlMemoryPool m_ClientFramePool;
};

///////////////////////////////////////////////////////////////////////////////
class CClientState : CS_INetChannelHandler, IConnectionlessPacketHandler, IServerMessageHandler, CClientSnapshotManager
{
	friend class ClientDataBlockReceiver;
public: // Hook statics.
	static bool VConnectionStart(CClientState* pClient, CNetChan* pChan);
	static void VConnectionClosing(CClientState* thisptr, const char* szReason);
	static bool _ProcessStringCmd(CClientState* thisptr, NET_StringCmd* msg);
	static bool VProcessServerTick(CClientState* thisptr, SVC_ServerTick* msg);
	static bool _ProcessCreateStringTable(CClientState* thisptr, SVC_CreateStringTable* msg);
	static bool _ProcessUpdateStringTable(CClientState* thisptr, SVC_UpdateStringTable* msg);
	static bool _ProcessUserMessage(CClientState* thisptr, SVC_UserMessage* msg);
	static void VConnect(CClientState* thisptr, connectparams_t* connectParams);
	static bool _ProcessConnectionlessPacket(CClientState* thisptr, netpacket_t* const packet);


public:
	bool IsPaused() const;
	bool IsActive(void) const;
	bool IsConnected(void) const;
	bool IsConnecting(void) const;
	bool IsChallenging(void) const;

	float GetClientTime() const;

	int GetTick() const;

	int GetServerTickCount() const;	// Get the server tick count.
	void SetServerTickCount(int tick);

	int GetClientTickCount() const;	// Get the client tick count.
	void SetClientTickCount(int tick);

	float GetFrameTime(void) const;
	inline CNetChan* GetNetChannel() const { return m_NetChannel; }

	bool Authenticate(connectparams_t* connectParams, char* const reasonBuf, const size_t reasonBufLen) const;

	void Reconnect();
	void Disconnect(const bool bShowMainMenu = true);

	void RegisterNetMsgs(CNetChan* chan);

	inline int GetServerCount() const { return m_nServerCount; }
	inline ClientDataBlockReceiver* GetDataBlockReceiver() { return &m_DataBlockReceiver; }

	i64 ProcessMatchInfoUpdate(const netadr_t& from, bf_read& msg);
	bool ProcessDisconnect(const netadr_t& from, bf_read& msg);
	void CreateConnectMessage(bf_write* const buf, const int challenge) const;
	bool ProcessChallenge(const netadr_t& from, bf_read& msg);
	bool ProcessConnectionAccept(const netadr_t& from, bf_read& msg);
	bool ProcessConnectionReject(const netadr_t& from, bf_read& msg);
	bool ProcessDataBlockFragment(const netadr_t& from, bf_read& msg);

	bool ProcessConnectionlessPacketGuts(netpacket_t* const packet);

protected:
	FORCEINLINE CClientState* GetShiftedBasePointer(const u64 shiftAmount = 0x10)
	{
		// NOTE: you must check in the disassembler if the CClientState method
		// you detour is shifting the 'this' pointer with xx bytes forward, if
		// so, you need to call this and use this pointer instead! The shifting
		// happens as part of a compiler optimization that truncated the vtable
		// pointers off so the 'this' pointer points directly to the class data
		char* const pShifted = reinterpret_cast<char*>(this) - shiftAmount;
		return reinterpret_cast<CClientState*>(pShifted);
	}

public:
	int m_Socket;
	int _padding_maybe;
	CNetChan* m_NetChannel;
	double m_flConnectTime;
	_DWORD m_nRetryNumber;
	_DWORD m_nChallengeRetryLimit;
	_BYTE encrypted_connection_MAYBE;
	_BYTE gap79[3];
	netadr_t m_RemoteAddress;
	bool m_bUnk_used_during_auth;
	bool m_bSendChallengeRequest;
	_BYTE m_bDoNetParamsReconnect_MAYBE;
	_BYTE field_97;
	SIGNONSTATE m_nSignonState;
	_BYTE gap9C[4];
	double m_flNextCmdTime;
	int m_nServerCount;
	int m_nInSequenceNr;
	float m_flClockDriftFrameTime;
	CClockDriftMgr m_ClockDriftMgr;
	_BYTE field_148;
	_BYTE field_149;
	int m_nDeltaTick;
	int m_nStringTableAckTick;
	int m_nProcessedDeltaTick;
	int m_nProcessedStringTableAckTick;
	bool m_bPendingTicksAvailable;
	_BYTE field_15D;
	_BYTE field_15E;
	_BYTE field_15F;
	_BYTE m_bPaused;
	char field_161;
	char field_162;
	_DWORD dword164;
	int m_nViewEntity_MAYBE_ClientSlot_Plus_One;
	int m_nPlayerSlot;
	char m_szLevelFileName[64];
	char m_szLevelBaseName[64];
	char m_szLastLevelBaseName[64];
	char m_szSkyBoxBaseName[64];
	char m_szServerAddresString[128];
	int m_bInMpLobbyMenu;
	int m_nTeam;
	_DWORD m_nMaxClients;
	_DWORD field_2FC;
	_DWORD reconnect_unk;
	float m_flTickTime;
	float m_flOldTickTime;
	_BYTE m_bSignonChallengeReceived;
	int m_challenge;
	netadr_t m_challengeAddr;
	bool m_bUseLocalSendTableFile;
	_QWORD m_pServerClasses;
	int m_nServerClasses;
	int m_nServerClassBits;
	CNetworkStringTableContainer* m_StringTableContainer;
	char m_PersistenceData[98304];
	bool m_bPersistenceBaselineRecvd;
	int m_nPersistenceBaselineEntries;
	int field_18350;
	bool m_bRestrictServerCommands;
	bool m_bRestrictClientCommands;
	char buffer_0x400[1024];
	ClientDataBlockReceiver m_DataBlockReceiver;
	char client_requested_disconnect;
	char error_message[512];
	_BYTE gap18CA1[3];
	_DWORD last_usercmd_time_from_server_maybe;
	SnapshotFrame* m_PrevFrameSnapshot;
	SnapshotFrame* qword18CB0;
	SnapshotFrame* m_CurrFrameSnapshot;
	_BYTE gap18CC0[8];
	char m_bClockCorrectionEnabled;
	char m_b_unknown;
	bool m_bLocalPredictionInitialized_MAYBE;
	int m_nServerTick;
	int dword18CD0;
	int field_18CD4;
	float m_flFrameTime;
	int m_nOutgoingCommandNr;
	int current_movement_sequence_number;
	char gap18CE4[4];
	__int64 qword18CE8;
	int field_18CF0;
	int hit_prespawn;
	int field_18CF8;
	int dword18CFC;
	float m_flClockDriftUnknown_rounded;
	char something_with_prediction;
	char field_18D05;
	char gap18D06[2];
	int dword18D08;
	char gap18D0C[13];
	char do_local_prediction_update;
	char gap18D1A[2];
	int dword18D1C;
	__int64 qword18D20;
	int dword18D28;
	int dword18D2C;
	Vector3D field_18D30;
	int dword18D3C;
	int dword18D40;
	char gap18D44[4];
	__int64 qword18D48;
	__int64 qword18D50;
	__int64 qword18D58;
	int dword18D60;
	char gap18D64[4];
	__int64 qword18D68;
	char unk[16];
	RemoteMatchInfo_s m_remoteMatchInfo;
	u64 m_entitlementBits;
	__int64 qword24588;
	__int64 qword24590;
	__int64 qword24598;
	__int64 qword245A0;
	__int64 qword245A8;
	__int64 qword245B0;
	__int64 qword245B8;
	__int64 qword245C0;
	__int64 qword245C8;
	__int64 qword245D0;
	__int64 qword245D8;
	int dword245F8;
	char gap245FC[1024];
	int dword249EC;
	__int64 m_pModelPrecacheTable;
	__int64 qword24A10;
	__int64 m_pInstanceBaselineTable;
	__int64 m_pLightStyleTable;
	__int64 m_pUserInfoTable;
	__int64 m_pServerStartupTable;
	PackedEntity m_pEntityBaselines_maybe[4096];
	char byte34A38;
	char field_34A39[7];
};
static_assert(sizeof(CClientState) == 0x34A20);

#ifndef DEDICATED
extern CClientState* g_pClientState;
extern CClientState** g_pClientState_Shifted; // Shifted by 0x10 forward!
#endif // DEDICATED

/* ==== CCLIENTSTATE ==================================================================================================================================================== */
inline void(*CClientState__RunFrame)(CClientState* thisptr);
inline void(*CClientState__Connect)(CClientState* thisptr, connectparams_t* connectParams);
inline void(*CClientState__Disconnect)(CClientState* thisptr, const bool bShowMainMenu);
inline bool(*CClientState__ConnectionStart)(CClientState* thisptr, CNetChan* chan);
inline void(*CClientState__ConnectionClosing)(CClientState* thisptr, const char* szReason);
inline bool(*CClientState__SetSignonState)(CClientState* thisptr, SIGNONSTATE signonState, int spawnCount, NET_SignonState* msg);
inline bool(*CClientState__HookClientStringTable)(CClientState* thisptr, const char* tableName);

inline bool(*CClientState__ProcessStringCmd)(CClientState* thisptr, NET_StringCmd* msg);
inline bool(*CClientState__ProcessServerTick)(CClientState* thisptr, SVC_ServerTick* msg);
inline bool(*CClientState__ProcessCreateStringTable)(CClientState* thisptr, SVC_CreateStringTable* msg);
inline bool(*CClientState__ProcessUpdateStringTable)(CClientState* thisptr, SVC_UpdateStringTable* msg);
inline bool(*CClientState__ProcessUserMessage)(CClientState* thisptr, SVC_UserMessage* msg);

inline bool (*CClientState__ProcessConnectionlessPacket)(CClientState* const client, netpacket_t* const packet);

inline void(*CClientState__C2S_WriteConnectMsg)(CClientState* thisptr, bf_write* const buf, const int challenge);

inline void (*v_ClientState_UpdateStatusFromBuffer)(SVC_MatchmakingStatus* const msg);

///////////////////////////////////////////////////////////////////////////////
class VClientState : public IDetour
{
	virtual void GetAdr(void) const
	{
		LogFunAdr("CClientState::RunFrame", CClientState__RunFrame);
		LogFunAdr("CClientState::Connect", CClientState__Connect);
		LogFunAdr("CClientState::Disconnect", CClientState__Disconnect);
		LogFunAdr("CClientState::ConnectionStart", CClientState__ConnectionStart);
		LogFunAdr("CClientState::ConnectionClosing", CClientState__ConnectionClosing);
		LogFunAdr("CClientState::SetSignonState", CClientState__SetSignonState);
		LogFunAdr("CClientState::HookClientStringTable", CClientState__HookClientStringTable);
		LogFunAdr("CClientState::ProcessStringCmd", CClientState__ProcessStringCmd);
		LogFunAdr("CClientState::ProcessServerTick", CClientState__ProcessServerTick);
		LogFunAdr("CClientState::ProcessCreateStringTable", CClientState__ProcessCreateStringTable);
		LogFunAdr("CClientState::ProcessUpdateStringTable", CClientState__ProcessUpdateStringTable);
		LogFunAdr("CClientState::ProcessUserMessage", CClientState__ProcessUserMessage);
		LogFunAdr("CClientState::ProcessConnectionlessPacket", CClientState__ProcessConnectionlessPacket);
		LogFunAdr("CClientState::C2S_WriteConnectMsg", CClientState__C2S_WriteConnectMsg);
		LogVarAdr("g_ClientState", g_pClientState);
		LogVarAdr("g_ClientState_Shifted", g_pClientState_Shifted);
	}
	virtual void GetFun(void) const
	{
		Module_FindPattern(g_GameDll, "40 53 48 81 EC ?? ?? ?? ?? 83 B9 ?? ?? ?? ?? ?? 48 8B D9 7D 0B").GetPtr(CClientState__RunFrame);
		Module_FindPattern(g_GameDll, "48 89 5C 24 ?? 48 89 74 24 ?? 48 89 7C 24 ?? 41 56 48 81 EC ?? ?? ?? ?? 48 8B 32").GetPtr(CClientState__Connect);
		Module_FindPattern(g_GameDll, "40 56 57 41 54 41 55 41 57 48 83 EC 30 44 0F B6 FA").GetPtr(CClientState__Disconnect);
		Module_FindPattern(g_GameDll, "48 89 5C 24 ?? 48 89 6C 24 ?? 48 89 74 24 ?? 57 41 56 41 57 48 83 EC ?? 48 8B 05 ?? ?? ?? ?? 48 8B F2").GetPtr(CClientState__ConnectionStart);
		Module_FindPattern(g_GameDll, "40 53 48 83 EC 20 83 B9 ?? ?? ?? ?? ?? 48 8B DA 0F 8E ?? ?? ?? ??").GetPtr(CClientState__ConnectionClosing);
		Module_FindPattern(g_GameDll, "44 89 44 24 ?? 55 53 41 54 41 55 41 57 48 8D AC 24").GetPtr(CClientState__SetSignonState);
		Module_FindPattern(g_GameDll, "48 89 5C 24 ?? 57 48 83 EC 20 48 8B D9 48 8B FA 48 8B 89 ?? ?? ?? ?? 48 85 C9 0F 84 ?? ?? ?? ??").GetPtr(CClientState__HookClientStringTable);
		Module_FindPattern(g_GameDll, "40 53 48 81 EC ?? ?? ?? ?? 80 B9 ?? ?? ?? ?? ?? 48 8B DA").GetPtr(CClientState__ProcessStringCmd);
		Module_FindPattern(g_GameDll, "40 57 48 83 EC 20 83 B9 ?? ?? ?? ?? ?? 48 8B F9 7C 66").GetPtr(CClientState__ProcessServerTick);
		Module_FindPattern(g_GameDll, "48 89 4C 24 ?? 53 56 48 81 EC ?? ?? ?? ?? 83 B9 ?? ?? ?? ?? ??").GetPtr(CClientState__ProcessCreateStringTable);
		Module_FindPattern(g_GameDll, "40 53 48 83 EC ?? 83 B9 ?? ?? ?? ?? ?? 48 8B DA 4C 8B C1").GetPtr(CClientState__ProcessUpdateStringTable);
		Module_FindPattern(g_GameDll, "48 89 5C 24 ?? 55 48 8D AC 24 ?? ?? ?? ?? 48 81 EC ?? ?? ?? ?? 83 B9 ?? ?? ?? ?? ??").GetPtr(CClientState__ProcessUserMessage);
		Module_FindPattern(g_GameDll, "48 89 5C 24 ?? 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 ?? ?? ?? ?? 48 81 EC ?? ?? ?? ?? 44 8B 52").GetPtr(CClientState__ProcessConnectionlessPacket);
		Module_FindPattern(g_GameDll, "48 89 5C 24 ?? 48 89 6C 24 ? 56 57 41 56 48 83 EC ?? 48 8B FA").GetPtr(CClientState__C2S_WriteConnectMsg);
		Module_FindPattern(g_GameDll, "48 89 5C 24 ? 48 89 6C 24 ? 56 48 81 EC ? ? ? ? 44 8B 41").GetPtr(v_ClientState_UpdateStatusFromBuffer);
	}
	virtual void GetVar(void) const
	{
		g_pClientState = Module_FindPattern(g_GameDll, "0F 84 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? 48 83 C4 28").FindPatternSelf("48 8D").ResolveRelativeAddressSelf(0x3, 0x7).RCast<CClientState*>(); /*0F 84 ? ? ? ? 48 8D 0D ? ? ? ? 48 83 C4 28*/
		g_pClientState_Shifted = reinterpret_cast<CClientState**>(reinterpret_cast<int64_t*>(g_pClientState)+1); // Shift by 8 bytes.
	}
	virtual void GetCon(void) const { }
	virtual void Detour(const bool bAttach) const;
};
///////////////////////////////////////////////////////////////////////////////
