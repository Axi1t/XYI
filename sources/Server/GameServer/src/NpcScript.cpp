// NpcScript.cpp Created by knight-gongjian 2004.11.30.
//---------------------------------------------------------
#include "stdafx.h"
#include "NpcScript.h"
#include "Npc.h"
#include "WorldEudemon.h"
#include "SubMap.h"
#include "GameAppNet.h"
#include <NpcRecord.h>
#include <CharacterRecord.h>
#include <assert.h>
#include "AreaRecordStore.h"
#include "lua_gamectrl.h"
#include "LuaUserdataRegistry.h"

#include <cstdint>
#include <deque>
//---------------------------------------------------------
_DBC_USING
using namespace mission;

namespace
{
constexpr size_t kMaxNpcScriptPacketsPerLuaScope = 256;

thread_local std::uint64_t t_npcScriptPacketScope = 0;
thread_local std::deque<net::WPacket> t_npcScriptPackets;

void ResetNpcScriptPacketsForScope(std::uint64_t scopeId)
{
	if (t_npcScriptPacketScope == scopeId)
		return;

	t_npcScriptPackets.clear();
	t_npcScriptPacketScope = scopeId;
}
}

static void CopyNpcScriptText(char* dest, size_t destSize, const char* src, const char* context)
{
	if (dest == nullptr || destSize == 0)
	{
		ToLogService("errors", LogLevel::Error, "npc script text copy failed: invalid destination, context={}", context);
		return;
	}

	const errno_t copyResult = strncpy_s(dest, destSize, src ? src : "", _TRUNCATE);
	if (copyResult == STRUNCATE)
	{
		ToLogService("errors", LogLevel::Warning, "npc script text truncated: src_len={}, dest_size={}, context={}", src ? strlen(src) : 0, destSize, context);
		return;
	}

	if (copyResult != 0)
	{
		dest[0] = '\0';
		ToLogService("errors", LogLevel::Error, "npc script text copy failed, context={}", context);
	}
}

// Packet I/O

net::WPacket* GetPacket()
{
	if (!g_gmsvr)
		return nullptr;

	const std::uint64_t scopeId = LuaUserdataRegistry::CurrentExecutionScope();
	ResetNpcScriptPacketsForScope(scopeId);

	if (t_npcScriptPackets.size() >= kMaxNpcScriptPacketsPerLuaScope)
	{
		ToLogService("lua", LogLevel::Error, "GetPacket rejected: packet scratch limit {} exceeded in current Lua scope",
			kMaxNpcScriptPacketsPerLuaScope);
		return nullptr;
	}

	t_npcScriptPackets.emplace_back(g_gmsvr->GetWPacket());
	return &t_npcScriptPackets.back();
}

int ReadByte(net::RPacket* pPacket)
{
	if (!pPacket) return -1;
	const int64_t val = (*pPacket).ReadInt64();
	if (val < 0 || val > 255)
		ToLogService("lua", LogLevel::Warning, "ReadByte: value {} truncated to byte", val);
	return static_cast<BYTE>(val);
}

int ReadWord(net::RPacket* pPacket)
{
	if (!pPacket) return -1;
	const int64_t val = (*pPacket).ReadInt64();
	if (val < 0 || val > 65535)
		ToLogService("lua", LogLevel::Warning, "ReadWord: value {} truncated to word", val);
	return static_cast<WORD>(val);
}

int ReadDword(net::RPacket* pPacket)
{
	if (!pPacket) return -1;
	const int64_t val = (*pPacket).ReadInt64();
	if (val < 0 || val > UINT32_MAX)
		ToLogService("lua", LogLevel::Warning, "ReadDword: value {} truncated to dword", val);
	return static_cast<int>(val);
}

std::string ReadString(net::RPacket* pPacket)
{
	if (!pPacket) return "";
	std::string pszData = (*pPacket).ReadString();
	return pszData;
}

int ReadCmd(net::RPacket* pPacket)
{
	if (!pPacket) return -1;
	return static_cast<WORD>((*pPacket).ReadCmd());
}

void WriteByte(net::WPacket* pPacket, int byData)
{
	if (!pPacket) return;
	(*pPacket).WriteInt64(static_cast<BYTE>(byData));
}

void WriteWord(net::WPacket* pPacket, int wData)
{
	if (!pPacket) return;
	(*pPacket).WriteInt64(static_cast<WORD>(wData));
}

void WriteDword(net::WPacket* pPacket, int dwData)
{
	if (!pPacket) return;
	(*pPacket).WriteInt64(static_cast<DWORD>(dwData));
}

void WriteString(net::WPacket* pPacket, const std::string& pszData)
{
	if (!pPacket) return;
	(*pPacket).WriteString(pszData.c_str());
}

void WriteCmd(net::WPacket* pPacket, int wData)
{
	if (!pPacket) return;
	(*pPacket).WriteCmd(static_cast<WORD>(wData));
}

void SendPacket(CCharacter* pChar, net::WPacket* pPacket)
{
	if (!pChar || !pPacket) return;
	pChar->ReflectINFof(pChar, *pPacket);
}

void SynPacket(CCharacter* pChar, net::WPacket* pPacket)
{
	if (!pChar || !pPacket) return;
	pChar->NotiChgToEyeshot(*pPacket);
}

// Character info

int GetCharID(CCharacter* pChar)
{
	if (!pChar) return 0;
	return pChar->GetID();
}

std::string GetCharName(CCharacter* pChar)
{
	if (!pChar) return "";
	return pChar->GetName();
}

std::string GetMonsterName(int sMonsterID)
{
	char szName[64];
	CopyNpcScriptText(szName, sizeof(szName), RES_STRING(GM_NPCSCRIPT_CPP_00001), "GetMonsterName.szName.default");

	CChaRecord* pRec = GetChaRecordInfo(static_cast<USHORT>(sMonsterID));
	if (pRec)
	{
		CopyNpcScriptText(szName, sizeof(szName), pRec->szName.c_str(), "GetMonsterName.szName.record");
	}

	return szName;
}

std::string GetItemName(int sItemID)
{
	char szItem[64];
	CopyNpcScriptText(szItem, sizeof(szItem), RES_STRING(GM_NPCSCRIPT_CPP_00001), "GetItemName.szItem.default");

	CItemRecord* pRec = GetItemRecordInfo(static_cast<USHORT>(sItemID));
	if (pRec)
	{
		CopyNpcScriptText(szItem, sizeof(szItem), pRec->szName.c_str(), "GetItemName.szItem.record");
	}

	return szItem;
}

std::string GetAreaName(int sAreaID)
{
	char szArea[128];
	CopyNpcScriptText(szArea, sizeof(szArea), RES_STRING(GM_NPCSCRIPT_CPP_00002), "GetAreaName.szArea.default");

	CAreaInfo* pInfo = AreaRecordStore::Instance()->Get(static_cast<int>(sAreaID));
	if (pInfo)
	{
		CopyNpcScriptText(szArea, sizeof(szArea), pInfo->szDataName, "GetAreaName.szArea.record");
	}

	return szArea;
}

std::string GetMapName(CCharacter* pChar)
{
	if (!pChar) return "";
	SubMap* pMap = pChar->GetSubMap();
	if (!pMap) return "";
	return pMap->GetName();
}

// Movement

int MoveTo(CCharacter* pChar, int x, int y, const std::string& pszData)
{
	if (!pChar) return LUA_FALSE;
	if (!pChar->GetSubMap()) return LUA_FALSE;
	if (x < -20000000 || x > 20000000 || y < -20000000 || y > 20000000)
	{
		ToLogService("lua", LogLevel::Warning, "MoveTo: coordinate out of range, x={}, y={}", x, y);
		return LUA_FALSE;
	}
	long lx = static_cast<long>(x) * 100;
	long ly = static_cast<long>(y) * 100;
	pChar->SwitchMap(pChar->GetSubMap(), pszData.c_str(), lx, ly);
	return LUA_TRUE;
}

// MoveCity — variable args (2 or 3), kept as lua_CFunction
int MoveCity_raw(lua_State* L)
{
	int nParamNum = lua_gettop(L);
	BOOL bValid = FALSE;
	if (nParamNum == 2)
	{
		if (lua_isuserdata(L, 1) && lua_isstring(L, 2))
			bValid = TRUE;
	}
	else if (nParamNum == 3)
	{
		if (lua_isuserdata(L, 1) && lua_isstring(L, 2) && lua_isnumber(L, 3))
			bValid = TRUE;
	}
	if (!bValid)
	{
		E_LUAPARAM;
		return 0;
	}

	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult || !*pCharResult) { PARAM_ERROR return 0; }
	CCharacter* pChar = *pCharResult;
	const char* pszData = lua_tostring(L, 2);
	Long lMapCpyNO = -1;
	if (nParamNum == 3)
		lMapCpyNO = static_cast<Long>(lua_tonumber(L, 3)) - 1;

	pChar->MoveCity(pszData, lMapCpyNO);

	lua_pushnumber(L, LUA_TRUE);
	return 1;
}

// Utility

int Rand(int dwMax)
{
	return (dwMax > 0) ? rand() % dwMax : 0;
}

void DebugInfo(int dwData)
{
	// no-op
}

// Notices

void BickerNotice(CCharacter* pChar, const std::string& pszData)
{
	if (!pChar) return;
	pChar->BickerNotice(pszData.c_str());
}

void SystemNotice(CCharacter* pChar, const std::string& pszData)
{
	if (!pChar) return;
	pChar->SystemNotice(pszData.c_str());
}

void SynTigerString(CCharacter* pChar, const std::string& pszData)
{
	if (!pChar) return;
	pChar->SynTigerString(pszData.c_str());
}

// Trading

std::tuple<int, int> SafeBuy(CCharacter* pChar, int wItemID, int byIndex, int byCount)
{
	if (!pChar) return {LUA_FALSE, 0};
	if (wItemID < 0 || wItemID > USHRT_MAX || byIndex < 0 || byIndex > 255 || byCount < 0 || byCount > 255)
		return {LUA_FALSE, 0};
	DWORD dwMoney;
	BOOL bRet = pChar->SafeBuy(static_cast<WORD>(wItemID), static_cast<BYTE>(byCount), static_cast<BYTE>(byIndex), dwMoney);
	return {bRet ? LUA_TRUE : LUA_FALSE, static_cast<int>(dwMoney)};
}

int ExchangeReq(CCharacter* pChar, CNpc* pNpc, int sSrcID, int sSrcNum, int sTarID, int sTarNum, int sTimeNum)
{
	if (!pChar) return LUA_FALSE;
	if (sSrcID < 0 || sSrcID > SHRT_MAX || sSrcNum < 0 || sSrcNum > SHRT_MAX ||
		sTarID < 0 || sTarID > SHRT_MAX || sTarNum < 0 || sTarNum > SHRT_MAX)
	{
		ToLogService("lua", LogLevel::Warning, "ExchangeReq: parameter out of range, srcID={}, srcNum={}, tarID={}, tarNum={}", sSrcID, sSrcNum, sTarID, sTarNum);
		return LUA_FALSE;
	}
	BOOL bRet = pChar->ExchangeReq(static_cast<short>(sSrcID), static_cast<short>(sSrcNum), static_cast<short>(sTarID), static_cast<short>(sTarNum));
	return bRet ? LUA_TRUE : LUA_FALSE;
}

std::tuple<int, int, int> SafeSale(CCharacter* pChar, int byIndex, int byCount)
{
	if (!pChar) return {LUA_FALSE, 0, 0};
	if (byIndex < 0 || byIndex > 255 || byCount < 0 || byCount > 255)
		return {LUA_FALSE, 0, 0};
	WORD wItemID;
	DWORD dwMoney;
	BOOL bRet = pChar->SafeSale(static_cast<BYTE>(byIndex), static_cast<BYTE>(byCount), wItemID, dwMoney);
	return {bRet ? LUA_TRUE : LUA_FALSE, static_cast<int>(wItemID), static_cast<int>(dwMoney)};
}

std::tuple<int, int, int> SafeSaleGoods(CCharacter* pChar, int dwBoatID, int byIndex, int byCount, int dwMoney)
{
	if (!pChar) return {LUA_FALSE, 0, 0};
	if (dwBoatID < 0 || byIndex < 0 || byIndex > 255 || byCount < 0 || byCount > 255)
		return {LUA_FALSE, 0, 0};
	WORD wItemID;
	DWORD dwMoneyOut = 0;
	BOOL bRet = pChar->SafeSaleGoods(static_cast<DWORD>(dwBoatID), static_cast<BYTE>(byIndex), static_cast<BYTE>(byCount), wItemID, dwMoneyOut);
	return {bRet ? LUA_TRUE : LUA_FALSE, static_cast<int>(wItemID), static_cast<int>(dwMoneyOut)};
}

std::tuple<int, int> SafeBuyGoods(CCharacter* pChar, int dwBoatID, int wItemID, int byIndex, int byCount, int dwMoney)
{
	if (!pChar) return {LUA_FALSE, 0};
	if (dwBoatID < 0 || wItemID < 0 || wItemID > USHRT_MAX || byIndex < 0 || byIndex > 255 || byCount < 0 || byCount > 255)
		return {LUA_FALSE, 0};
	DWORD dwMoneyOut = 0;
	BOOL bRet = pChar->SafeBuyGoods(static_cast<DWORD>(dwBoatID), static_cast<WORD>(wItemID), static_cast<BYTE>(byCount), static_cast<BYTE>(byIndex), dwMoneyOut);
	return {bRet ? LUA_TRUE : LUA_FALSE, static_cast<int>(dwMoneyOut)};
}

std::tuple<int, int> GetSaleGoodsItem(CCharacter* pChar, int dwBoatID, int byIndex)
{
	if (!pChar) return {LUA_FALSE, 0};
	if (dwBoatID < 0 || byIndex < 0 || byIndex > 255)
		return {LUA_FALSE, 0};
	WORD wItemID;
	BOOL bRet = pChar->GetSaleGoodsItem(static_cast<DWORD>(dwBoatID), static_cast<BYTE>(byIndex), wItemID);
	return {bRet ? LUA_TRUE : LUA_FALSE, static_cast<int>(wItemID)};
}

// NPC management

void SetNpcScriptID(CNpc* pNpc, int sID)
{
	if (!pNpc) return;
	if (sID < 0 || sID > USHRT_MAX) return;
	pNpc->SetScriptID(static_cast<USHORT>(sID));
}

int GetScriptID_raw(lua_State* L)
{
	auto npcResult = luabridge::Stack<CNpc*>::get(L, 1);
	if (!npcResult || !*npcResult)
	{
		ToLogService("lua", "GetScriptID_raw failed: null npc.");
		lua_pushinteger(L, LUA_FALSE);
		lua_pushinteger(L, 0);
		return 2;
	}

	CNpc* pNpc = *npcResult;
	USHORT sID = pNpc->GetScriptID();
	const int result = (sID != static_cast<USHORT>(-1)) ? LUA_TRUE : LUA_FALSE;
	ToLogService("lua", "GetScriptID_raw completed. npc_id={}, script_id={}, result={}",
		pNpc->GetID(), static_cast<int>(sID), result);
	lua_pushinteger(L, result);
	lua_pushinteger(L, static_cast<int>(sID));
	return 2;
}

std::tuple<int, CNpc*, int> FindNpc(const std::string& pszNpc)
{
	if (!g_pGameApp)
		return {LUA_FALSE, nullptr, 0};

	CNpc* pNpc = NULL;
	try { pNpc = g_pGameApp->FindNpc(pszNpc.c_str()); }
	catch (const std::exception& ex) { ToLogService("common", LogLevel::Error, "FindNpc exception: npc={}, what={}", pszNpc, ex.what()); }
	catch (...) { ToLogService("common", LogLevel::Error, "FindNpc unknown exception: npc={}", pszNpc); }

	if (!pNpc)
	{
		return {LUA_FALSE, nullptr, 0};
	}

	USHORT sID = pNpc->GetScriptID();
	return {(sID != static_cast<USHORT>(-1)) ? LUA_TRUE : LUA_FALSE, pNpc, static_cast<int>(sID)};
}

void ReloadNpcInfo()
{
	//LoadScript();
	//if( g_pGameApp->ReloadNpcInfo( *this ) )
	//{
	//}
}

void SetNpcHasMission(CNpc* pNpc, int byRet)
{
	if (!pNpc) return;
	if (byRet < 0 || byRet > 255) return;
	pNpc->SetNpcHasMission(static_cast<BYTE>(byRet));
}

int GetNpcHasMission(CNpc* pNpc)
{
	if (!pNpc) return LUA_FALSE;
	return (pNpc->GetNpcHasMission()) ? LUA_TRUE : LUA_FALSE;
}

// Area / Map checks

int IsInArea(CCharacter* pChar, int sAreaID)
{
	if (!pChar) return LUA_FALSE;
	if (sAreaID < 0 || sAreaID > 255) return LUA_FALSE;
	BOOL bRet = (USHORT)pChar->GetIslandID() == static_cast<USHORT>(sAreaID);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int IsInMap(CCharacter* pChar, const std::string& pszMap, int dwxPos, int dwyPos, int wWith, int wHeight)
{
	if (!pChar || !pChar->GetSubMap()) return LUA_FALSE;
	BOOL bRet = strcmp(pszMap.c_str(), pChar->GetSubMap()->GetName()) == 0;
	if (!bRet) return LUA_FALSE;

	if (wWith > 0 && wHeight > 0 && wWith <= 65535 && wHeight <= 65535)
	{
		const Point& pt = pChar->GetPos();
		if (pt.x < 0 || pt.y < 0 || dwxPos < 0 || dwyPos < 0)
			return LUA_FALSE;

		const uint64_t right = static_cast<uint64_t>(dwxPos) + static_cast<uint64_t>(static_cast<uint16_t>(wWith));
		const uint64_t bottom = static_cast<uint64_t>(dwyPos) + static_cast<uint64_t>(static_cast<uint16_t>(wHeight));
		if (static_cast<uint64_t>(pt.x) > static_cast<uint64_t>(dwxPos) && static_cast<uint64_t>(pt.y) > static_cast<uint64_t>(dwyPos) &&
			static_cast<uint64_t>(pt.x) < right && static_cast<uint64_t>(pt.y) < bottom)
			bRet = TRUE;
		else
			bRet = FALSE;
	}
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int IsMapChar(CCharacter* pChar, const std::string& pszMap)
{
	if (!pChar || !pChar->GetSubMap()) return LUA_FALSE;
	return (strcmp(pszMap.c_str(), pChar->GetSubMap()->GetName()) == 0) ? LUA_TRUE : LUA_FALSE;
}

int IsMapNpc(CNpc* pNpc, const std::string& pszMap, int sNpcID)
{
	if (!pNpc) return LUA_FALSE;
	return (pNpc->IsMapNpc(pszMap.c_str(), static_cast<USHORT>(sNpcID))) ? LUA_TRUE : LUA_FALSE;
}

int AddNpcTrigger(CNpc* pNpc, int wID, int e, int wParam1, int wParam2, int wParam3, int wParam4)
{
	if (!pNpc) return LUA_FALSE;
	if (wID < 0 || wID > USHRT_MAX || e < 0 || e > 255 ||
		wParam1 < 0 || wParam1 > USHRT_MAX || wParam2 < 0 || wParam2 > USHRT_MAX ||
		wParam3 < 0 || wParam3 > USHRT_MAX || wParam4 < 0 || wParam4 > USHRT_MAX)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pNpc->AddNpcTrigger(
		static_cast<WORD>(wID), static_cast<mission::TRIGGER_EVENT>(e),
		static_cast<WORD>(wParam1), static_cast<WORD>(wParam2),
		static_cast<WORD>(wParam3), static_cast<WORD>(wParam4));
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int SetActive(CNpc* pNpc)
{
	if (!pNpc) return LUA_FALSE;
	pNpc->SetEyeshotAbility(true);
	return LUA_TRUE;
}

int GetEudemon_raw(lua_State* L)
{
	// Must return two values: ret, npc.
	// LuaBridge 3 pushes std::tuple as a Lua table, breaking multi-return.
	// Raw C function solves this: push int + push CNpc*.
	// The g_WorldEudemon sentinel has ID 0xFFFFFFFF, which the Mission SDK
	// correctly interprets as the global/world mission source.
	lua_pushinteger(L, LUA_TRUE);
	luabridge::push(L, static_cast<mission::CNpc*>(&g_WorldEudemon));
	return 2;
}

int SummonNpc(int byMapID, int sAreaID, const std::string& pszNpc, int sTime)
{
	if (!g_pGameApp) return LUA_FALSE;
	if (byMapID < 0 || byMapID > 255 || sAreaID < 0 || sAreaID > USHRT_MAX || sTime < 0 || sTime > USHRT_MAX)
		return LUA_FALSE;
	BOOL bRet = g_pGameApp->SummonNpc(
		static_cast<BYTE>(byMapID), static_cast<USHORT>(sAreaID),
		pszNpc.c_str(), static_cast<USHORT>(sTime));
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int ChaPlayEffect(CCharacter* pChar, int nEffectID)
{
	if (!pChar) return LUA_FALSE;
	if (nEffectID < 0) return LUA_FALSE;

	auto l_wpk = net::msg::serialize(net::msg::McChaPlayEffectMessage{pChar->GetID(), (int64_t)nEffectID});
	pChar->NotiChgToEyeshot(l_wpk);
	return LUA_TRUE;
}

inline int RegisterNpcScript()
{
	std::optional<LuaExecutionGuard> luaGuard;
	if (!LuaExecutionGuard::IsActiveOnCurrentThread())
	{
		luaGuard.emplace("RegisterNpcScript");
		if (!luaGuard->Entered())
			return FALSE;
	}

	lua_State* L = g_pLuaState;
	if (!L)
	{
		ToLogService("lua", LogLevel::Error, "RegisterNpcScript skipped because Lua state is null");
		return FALSE;
	}

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(ReloadNpcInfo)
		LUABRIDGE_REGISTER_FUNC(FindNpc)

		// Packet read
		LUABRIDGE_REGISTER_FUNC(ReadCmd)
		LUABRIDGE_REGISTER_FUNC(ReadByte)
		LUABRIDGE_REGISTER_FUNC(ReadWord)
		LUABRIDGE_REGISTER_FUNC(ReadDword)
		LUABRIDGE_REGISTER_FUNC(ReadString)

		// Packet write
		LUABRIDGE_REGISTER_FUNC(WriteCmd)
		LUABRIDGE_REGISTER_FUNC(WriteByte)
		LUABRIDGE_REGISTER_FUNC(WriteWord)
		LUABRIDGE_REGISTER_FUNC(WriteDword)
		LUABRIDGE_REGISTER_FUNC(WriteString)

		// Packet send
		LUABRIDGE_REGISTER_FUNC(GetPacket)
		LUABRIDGE_REGISTER_FUNC(SendPacket)
		LUABRIDGE_REGISTER_FUNC(SynPacket)

		// Character info
		LUABRIDGE_REGISTER_FUNC(GetCharID)
		LUABRIDGE_REGISTER_FUNC(MoveTo)
		LUABRIDGE_REGISTER_FUNC(GetAreaName)
		LUABRIDGE_REGISTER_FUNC(GetMapName)
		LUABRIDGE_REGISTER_FUNC(GetCharName)
		LUABRIDGE_REGISTER_FUNC(GetItemName)
		LUABRIDGE_REGISTER_FUNC(GetMonsterName)
		LUABRIDGE_REGISTER_FUNC(Rand)

		// Trading
		LUABRIDGE_REGISTER_FUNC(SafeSale)
		LUABRIDGE_REGISTER_FUNC(SafeBuy)
		LUABRIDGE_REGISTER_FUNC(SafeSaleGoods)
		LUABRIDGE_REGISTER_FUNC(SafeBuyGoods)
		LUABRIDGE_REGISTER_FUNC(GetSaleGoodsItem)
		LUABRIDGE_REGISTER_FUNC(ExchangeReq)

		// NPC management
		LUABRIDGE_REGISTER_FUNC(SetNpcScriptID)
		LUABRIDGE_REGISTER_FUNC(SetNpcHasMission)
		LUABRIDGE_REGISTER_FUNC(GetNpcHasMission)

		// Area / Map
		LUABRIDGE_REGISTER_FUNC(IsMapChar)
		LUABRIDGE_REGISTER_FUNC(IsMapNpc)
		LUABRIDGE_REGISTER_FUNC(IsInMap)
		LUABRIDGE_REGISTER_FUNC(IsInArea)

		// NPC triggers & misc
		LUABRIDGE_REGISTER_FUNC(AddNpcTrigger)
		LUABRIDGE_REGISTER_FUNC(SetActive)
		LUABRIDGE_REGISTER_FUNC(SummonNpc)
		LUABRIDGE_REGISTER_FUNC(ChaPlayEffect)

		// Notices
		LUABRIDGE_REGISTER_FUNC(DebugInfo)
		LUABRIDGE_REGISTER_FUNC(SystemNotice)
		LUABRIDGE_REGISTER_FUNC(SynTigerString)
		LUABRIDGE_REGISTER_FUNC(BickerNotice);

	// Variable args / multi-return — kept as lua_CFunction
	lua_register(L, "MoveCity", MoveCity_raw);
	lua_register(L, "GetEudemon", GetEudemon_raw);
	lua_register(L, "GetScriptID", GetScriptID_raw);

	return TRUE;
}
