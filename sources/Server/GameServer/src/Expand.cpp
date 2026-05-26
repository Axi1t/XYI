// Expand.cpp — function implementations moved from Expand.h

#include "Character.h"
#include "excp.h"
#include "GameDB.h"
#include "MapEntry.h"
#include "Script.h"
#include "GameApp.h"
#include "GameServerApp.h"
#include "SubMap.h"
#include "lua_gamectrl.h"
#include <climits>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <limits>
#include <string>
#include <tuple>
#include <algorithm>

_DBC_USING

extern const char* GetResPath(const char* pszRes);

#ifndef PARAM_ERROR
#define PARAM_ERROR do { ToLogService("lua", LogLevel::Error, "Lua parameter extraction failed."); } while (0);
#endif

#ifndef ENABLE_LUA_BRIDGE_EVAL
#define ENABLE_LUA_BRIDGE_EVAL 0
#endif

namespace
{
	constexpr int kMaxLuaEvalDepth = 1;
	constexpr size_t kMaxLuaEvalChunkBytes = 4096;
	constexpr long kMaxExpirationSeconds = 10L * 365L * 24L * 60L * 60L;
	constexpr long long kMaxForgeDbParam = 0xFFFFFFFFLL;

	bool LuaGetInteger(lua_State* L, int index, long long minValue, long long maxValue, long long& out, const char* funcName)
	{
		if (!lua_isnumber(L, index))
		{
			ToLogService("lua", "{} failed: argument {} is not numeric", funcName, index);
			return false;
		}

		const lua_Number raw = lua_tonumber(L, index);
		if (!std::isfinite(static_cast<double>(raw)) || std::floor(static_cast<double>(raw)) != static_cast<double>(raw))
		{
			ToLogService("lua", "{} failed: argument {} is not an integer", funcName, index);
			return false;
		}

		const double rawDouble = static_cast<double>(raw);
		if (rawDouble < static_cast<double>(minValue) || rawDouble > static_cast<double>(maxValue))
		{
			ToLogService("lua", "{} failed: argument {} is out of range", funcName, index);
			return false;
		}

		out = static_cast<long long>(raw);
		return true;
	}

	bool LuaGetInt(lua_State* L, int index, int minValue, int maxValue, int& out, const char* funcName)
	{
		long long value = 0;
		if (!LuaGetInteger(L, index, minValue, maxValue, value, funcName))
			return false;
		out = static_cast<int>(value);
		return true;
	}

	bool LuaGetShort(lua_State* L, int index, short minValue, short maxValue, short& out, const char* funcName)
	{
		long long value = 0;
		if (!LuaGetInteger(L, index, minValue, maxValue, value, funcName))
			return false;
		out = static_cast<short>(value);
		return true;
	}

	bool LuaGetChar(lua_State* L, int index, int minValue, int maxValue, char& out, const char* funcName)
	{
		if (minValue < SCHAR_MIN || maxValue > SCHAR_MAX || minValue > maxValue)
			return false;

		long long value = 0;
		if (!LuaGetInteger(L, index, minValue, maxValue, value, funcName))
			return false;
		out = static_cast<char>(value);
		return true;
	}

	bool LuaGetString(lua_State* L, int index, const char*& out, const char* funcName)
	{
		if (!lua_isstring(L, index))
		{
			ToLogService("lua", "{} failed: argument {} is not string", funcName, index);
			return false;
		}

		out = lua_tostring(L, index);
		if (!out)
		{
			ToLogService("lua", "{} failed: argument {} converted to null string", funcName, index);
			return false;
		}
		return true;
	}

	void PushLuaBool(lua_State* L, bool value)
	{
		lua_pushnumber(L, value ? 1 : 0);
	}

	bool HasLuaStack(lua_State* L, int slots, const char* funcName)
	{
		if (lua_checkstack(L, slots))
			return true;
		ToLogService("lua", "{} failed: lua_checkstack rejected {} slots", funcName, slots);
		return false;
	}

	bool IsValidMapCopyParamIndex(int paramIdx)
	{
		return paramIdx >= 1 && paramIdx <= defMAPCOPY_INFO_PARAM_NUM;
	}

	bool IsValidChaScriptParamIndex(int paramIdx)
	{
		return paramIdx >= 1 && paramIdx <= defCHA_SCRIPT_PARAM_NUM;
	}

	bool ParseLongStrict(const std::string& text, long minValue, long maxValue, long& out)
	{
		if (text.empty())
			return false;

		size_t parsed = 0;
		long long value = 0;
		try
		{
			value = std::stoll(text, &parsed, 10);
		}
		catch (...)
		{
			return false;
		}

		if (parsed != text.size() || value < minValue || value > maxValue)
			return false;

		out = static_cast<long>(value);
		return true;
	}

	bool ParseDelimitedLongs(const char* text, std::string* parts, int partCount, int expectedCount, char delimiter, const char* funcName)
	{
		if (!text)
		{
			ToLogService("lua", "{} failed: null time string", funcName);
			return false;
		}

		const int actualCount = Util_ResolveTextLine(text, parts, partCount, delimiter);
		if (actualCount != expectedCount)
		{
			ToLogService("lua", "{} failed: invalid delimited field count. expected={} actual={}", funcName, expectedCount, actualCount);
			return false;
		}

		for (int i = 0; i < expectedCount; ++i)
		{
			if (parts[i].empty())
			{
				ToLogService("lua", "{} failed: empty time field at index={}", funcName, i);
				return false;
			}
		}
		return true;
	}

	bool ParseDurationSeconds(const char* text, long& seconds, const char* funcName)
	{
		std::string parts[4];
		if (!ParseDelimitedLongs(text, parts, 4, 3, '/', funcName))
			return false;

		long days = 0;
		long hours = 0;
		long minutes = 0;
		if (!ParseLongStrict(parts[0], 0, 3650, days) ||
			!ParseLongStrict(parts[1], 0, 23, hours) ||
			!ParseLongStrict(parts[2], 0, 59, minutes))
		{
			ToLogService("lua", "{} failed: duration value out of range", funcName);
			return false;
		}

		seconds = ((days * 24 + hours) * 60 + minutes) * 60;
		return true;
	}
}

void SynLook(CCharacter* pCha) {
	if (!pCha) return;
	pCha->SynSkillStateToEyeshot();
	pCha->SynLook();
}

int IsAttributeEditable(SItemGrid* item, int attribute) {
	if (!item) return -1;
	for (int i = 0; i < 5; i++) {
		if (item->sInstAttr[i][0] == attribute) {
			return i;
		}
	}
	return -1;
}

void SetAttributeEditable(SItemGrid* item, int slot, int attribute) {
	if (!item) return;
	if (slot >= 0 && slot < 5) {
		auto itemAttrIt = g_itemAttrMap.find(item->sID);
		if (itemAttrIt == g_itemAttrMap.end()) return;
		item->sInstAttr[slot][0] = attribute;
		item->sInstAttr[slot][1] = itemAttrIt->second.GetAttr(attribute, false);
	}
}

void EquipItem(CCharacter* pCha, int chEquipPos, SItemGrid* equip) {
	if (!pCha || !equip) return;
	if (chEquipPos < enumEQUIP_HEAD || chEquipPos >= enumEQUIP_NUM) return;
	pCha->m_SChaPart.SLink[chEquipPos] = *equip;
	pCha->m_SChaPart.SLink[chEquipPos].SetChange();
	pCha->ChangeItem(true, equip, chEquipPos);
	pCha->SynSkillStateToEyeshot();
	pCha->SynLook();
}

void EquipStringItem() {
	// Commented out in original
}

int GetChaGuildPermission(CCharacter* pCha) {
	if (!pCha) return 0;
	return pCha->guildPermission;
}

int GetIMP(CCharacter* pCCha) {
	if (!pCCha) return 0;
	return pCCha->GetIMP();
}

// Variable args: 2 or 3 params with different behavior
int SetIMP_raw(lua_State* pLS) {
	const int argCount = lua_gettop(pLS);
	if (argCount != 2 && argCount != 3) return 0;
	auto pCChaResult = luabridge::Stack<CCharacter*>::get(pLS, 1);
	if (!pCChaResult) { PARAM_ERROR return 0; }
	CCharacter* pCCha = *pCChaResult;
	if (!pCCha) return 0;
	int IMP = 0;
	if (!LuaGetInt(pLS, 2, 0, INT_MAX, IMP, "SetIMP_raw"))
		return 0;
	if (argCount == 3) {
		int unusedArg = 0;
		if (!LuaGetInt(pLS, 3, 0, 1, unusedArg, "SetIMP_raw"))
			return 0;
		pCCha->SetIMP(IMP, false);
	}
	else {
		pCCha->SetIMP(IMP, true);
	}
	return 0;
}

// GetChaAttr has special unsigned handling
int GetChaAttr_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	if (nParaNum != 2) {
		ToLogService("lua", "GetChaAttr_raw failed: invalid parameter count. param_count={}", nParaNum);
		return 0;
	}

	auto pCChaResult = luabridge::Stack<CCharacter*>::get(pLS, 1);
	if (!pCChaResult) { PARAM_ERROR return 0; }
	CCharacter* pCCha = *pCChaResult;
	int attrIndex = 0;
	if (!LuaGetInt(pLS, 2, 0, ATTR_MAX_NUM - 1, attrIndex, "GetChaAttr_raw"))
		return 0;
	short sAttrIndex = static_cast<short>(attrIndex);

	int nAttrVal = pCCha->getAttr(sAttrIndex);

	if (nAttrVal < 0 && g_IsNosignChaAttr(sAttrIndex))
		lua_pushnumber(pLS, (double)(unsigned int)nAttrVal);
	else
		lua_pushnumber(pLS, (double)nAttrVal);
	return 1;
}

int SetChaAttr(CCharacter* pCCha, int sAttrIndex, int64_t lValue) {
	if (!pCCha) return 0;
	if (sAttrIndex < 0 || sAttrIndex >= ATTR_MAX_NUM) return 0;
	auto clamped = std::clamp(lValue, static_cast<int64_t>(INT32_MIN), static_cast<int64_t>(INT32_MAX));
	long lSetRet = pCCha->setAttr(sAttrIndex, static_cast<LONG32>(clamped));
	return lSetRet != 0 ? 1 : 0;
}

int CheckChaRole(CCharacter* pCCha) {
	if (!pCCha) return 0;
	return pCCha->IsPlayerCha() ? 1 : 0;
}

CPlayer* GetChaPlayer(CCharacter* pCCha) {
	if (!pCCha) return nullptr;
	return pCCha->GetPlayer();
}

int GetPlayerTeamID(CPlayer* pCPly) {
	if (!pCPly) return 0;
	return pCPly->getTeamLeaderID();
}

int GetPlayerID(CPlayer* pCPly) {
	if (!pCPly) return 0;
	return pCPly->GetID();
}

// Variable args: 1..defSKILL_RANGE_EXTEP_NUM params
int SetSkillRange_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	if (nParaNum < 1 || nParaNum > defSKILL_RANGE_EXTEP_NUM)
		return 0;

	short sRangeE[defSKILL_RANGE_EXTEP_NUM] = {};
	for (int i = 0; i < nParaNum; i++)
	{
		if (!LuaGetShort(pLS, i + 1, SHRT_MIN, SHRT_MAX, sRangeE[i], "SetSkillRange_raw"))
			return 0;
	}
	g_pGameApp->SetSkillTDataRange(sRangeE);
	return 0;
}

void SetRangeState(int s1, int s2, int s3) {
	short sState[defSKILL_STATE_PARAM_NUM];
	sState[0] = (short)s1;
	sState[1] = (short)s2;
	sState[2] = (short)s3;
	g_pGameApp->SetSkillTDataState(sState);
}

int GetSkillPos_raw(lua_State* L) {
	const Point skillPoint = GetFightScratchSkillPoint();
	lua_pushinteger(L, skillPoint.x);
	lua_pushinteger(L, skillPoint.y);
	return 2;
}

int GetSkillLv(CCharacter* pCCha, int nSkillID) {
	if (!pCCha) return 0;
	SSkillGrid* pSkill = pCCha->m_CSkillBag.GetSkillContByID(nSkillID);
	if (pSkill)
		return pSkill->chLv;
	return 0;
}

int GetChaStateLv(CCharacter* pCCha, int uchStateID) {
	if (!pCCha) return 0;
	SSkillStateUnit* pState = pCCha->m_CSkillState.GetSStateByID((unsigned char)uchStateID);
	if (pState)
		return pState->GetStateLv();
	return 0;
}

int GetObjDire(CCharacter* pCCha) {
	if (!pCCha) return 0;
	return pCCha->GetAngle();
}

void AddState(CCharacter* pCSrcCha, CCharacter* pCTarCha, int uchStateID, int uchStateLV, int nOnTime) {
	if (!pCSrcCha || !pCTarCha) return;
	pCTarCha->AddSkillState(GetFightScratchFightId(), pCSrcCha->GetID(), pCSrcCha->GetHandle(),
							enumSKILL_TYPE_SELF, enumSKILL_TAR_LORS, enumSKILL_EFF_HELPFUL,
							(unsigned char)uchStateID, (unsigned char)uchStateLV, nOnTime,
							enumSSTATE_ADD_UNDEFINED, false);
}

void RemoveState(CCharacter* pCCha, int uchStateID) {
	if (!pCCha) return;
	pCCha->DelSkillState((unsigned char)uchStateID);
}

int GetAreaStateLevel(CCharacter* pCCha, int uchStateID) {
	unsigned char uchStateLv = 0;
	if (!pCCha) return 0;
	SSkillStateUnit* pState = pCCha->GetAreaState((unsigned char)uchStateID);
	if (pState)
		uchStateLv = pState->GetStateLv();
	return uchStateLv;
}

void SkillMiss(CCharacter* pCCha) {
	if (!pCCha) return;
	pCCha->m_SFightProc.bMiss = true;
}

void SkillCrt(CCharacter* pCCha) {
	if (!pCCha) return;
	pCCha->m_SFightProc.bCrt = true;
}

void SkillUnable(CCharacter* pCCha) {
	if (!pCCha) return;
	pCCha->m_SFightProc.sState = enumFSTATE_NO_EXPEND;
	ToLogService("errors", LogLevel::Error, "skill failed, role's name {}", pCCha->GetLogName());
}

// Variable args: 5 or 6 params
int AddChaSkill_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	if (nParaNum < 5) {
		lua_pushnumber(pLS, 0);
		return 1;
	}

	auto pCChaResult = luabridge::Stack<CCharacter*>::get(pLS, 1);
	if (!pCChaResult) { PARAM_ERROR lua_pushnumber(pLS, 0); return 1; }
	CCharacter* pCCha = *pCChaResult;
	if (!pCCha) { lua_pushnumber(pLS, 0); return 1; }
	int nSkillID = 0;
	char nSkillLv = 0;
	int bSetLvArg = 0;
	int bUsePointArg = 0;
	if (!LuaGetInt(pLS, 2, 1, SHRT_MAX, nSkillID, "AddChaSkill_raw") ||
		!LuaGetChar(pLS, 3, 0, SCHAR_MAX, nSkillLv, "AddChaSkill_raw") ||
		!LuaGetInt(pLS, 4, 0, 1, bSetLvArg, "AddChaSkill_raw") ||
		!LuaGetInt(pLS, 5, 0, 1, bUsePointArg, "AddChaSkill_raw"))
	{
		lua_pushnumber(pLS, 0);
		return 1;
	}
	bool bSetLv = bSetLvArg == 1;
	bool bUsePoint = bUsePointArg == 1;
	bool checkReq = true;
	if (nParaNum == 6) {
		int skipReqArg = 0;
		if (!LuaGetInt(pLS, 6, 0, 1, skipReqArg, "AddChaSkill_raw")) {
			lua_pushnumber(pLS, 0);
			return 1;
		}
		checkReq = skipReqArg != 1;
	}
	if (pCCha->GetPlayer())
		pCCha = pCCha->GetPlayer()->GetMainCha();
	if (!pCCha) {
		lua_pushnumber(pLS, 0);
		return 1;
	}

	if (!pCCha->LearnSkill((short)nSkillID, nSkillLv, bSetLv, bUsePoint, checkReq)) {
		lua_pushnumber(pLS, 0);
		return 1;
	}

	lua_pushnumber(pLS, 1);
	return 1;
}

void UseItemFailed(CCharacter* pCCha) {
	if (!pCCha) return;
	MarkUseItemLuaFailed();
}

// Variable args: 1..N params
int SetItemFall_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	if (nParaNum < 1) {
		ToLogService("lua", "SetItemFall_raw failed: missing count argument");
		ResetFightScratchItemFall();
		return 0;
	}

	int itemCount = 0;
	if (!LuaGetInt(pLS, 1, 0, defCHA_INIT_ITEM_NUM, itemCount, "SetItemFall_raw") || nParaNum < itemCount + 1)
	{
		ToLogService("lua", "SetItemFall_raw failed: invalid item count or insufficient item arguments. param_count={}", nParaNum);
		ResetFightScratchItemFall();
		return 0;
	}

	SetFightScratchItemFallCount(static_cast<dbc::uChar>(itemCount));
	for (int i = 0; i < itemCount; i++)
	{
		char itemId = 0;
		if (!LuaGetChar(pLS, i + 2, 1, defCHA_INIT_ITEM_NUM, itemId, "SetItemFall_raw"))
		{
			ResetFightScratchItemFall();
			return 0;
		}
		SetFightScratchItemFallIndex(i, static_cast<dbc::uChar>(itemId));
	}
	return 0;
}

void BeatBack(CCharacter* pCSrcCha, CCharacter* pCTarCha, int nBackLen) {
	if (!pCSrcCha || !pCTarCha) return;
	SubMap* targetSubMap = pCTarCha->GetSubMap();
	if (!targetSubMap || nBackLen <= 0) return;

	Point SSrcPos, STarPos;
	Point STarNewPos;
	SSrcPos = pCSrcCha->GetPos();
	STarPos = pCTarCha->GetPos();
	const long long dx = static_cast<long long>(SSrcPos.x) - static_cast<long long>(STarPos.x);
	const long long dy = static_cast<long long>(SSrcPos.y) - static_cast<long long>(STarPos.y);
	const double dist = std::sqrt(static_cast<double>(dx * dx + dy * dy));
	if (dist <= 0.0 || dist > static_cast<double>((std::numeric_limits<int>::max)()))
		return;

	int nDist1 = static_cast<int>(dist);
	int nDist2 = nDist1 + nBackLen;
	STarNewPos.x = nDist2 * (STarPos.x - SSrcPos.x) / nDist1 + SSrcPos.x;
	STarNewPos.y = nDist2 * (STarPos.y - SSrcPos.y) / nDist1 + SSrcPos.y;
	unsigned long ulElapse;
	pCTarCha->LinearAttemptMove(STarNewPos, nBackLen, &ulElapse);
	if (pCTarCha->GetSubMap() != targetSubMap)
		return;
	STarNewPos = pCTarCha->GetPos();
	pCTarCha->SetPos(STarPos);
	targetSubMap->MoveTo(pCTarCha, STarNewPos);
	MarkFightScratchBeatBack();
}

int IsInGymkhana(CCharacter* pCCha) {
	if (!pCCha) return 0;
	return pCCha->IsInGymkhana() ? 1 : 0;
}

int IsInPK(CCharacter* pCCha) {
	if (!pCCha) return 0;
	return pCCha->IsInPK() ? 1 : 0;
}

int CheckBagItem(CCharacter* pCCha, int sID) {
	short sItemNum = 0;
	if (!pCCha) return 0;

	short sGridNum = pCCha->m_CKitbag.GetUseGridNum();
	SItemGrid* pGridCont;
	for (short i = 0; i < sGridNum; i++) {
		pGridCont = pCCha->m_CKitbag.GetGridContByNum(i);
		if (!pGridCont || pGridCont->sID != (short)sID)
			continue;
		sItemNum += pGridCont->sNum;
	}
	return sItemNum;
}

int GetChaFreeTempBagGridNum(CCharacter* pCCha) {
	if (!pCCha) return 0;
	if (!pCCha->m_pCKitbagTmp) return 0;
	return pCCha->m_pCKitbagTmp->GetCapacity() - pCCha->m_pCKitbagTmp->GetUseGridNum();
}

int GetChaFreeBagGridNum(CCharacter* pCCha) {
	if (!pCCha) return 0;
	return pCCha->m_CKitbag.GetCapacity() - pCCha->m_CKitbag.GetUseGridNum();
}

int DelBagItem(CCharacter* pCCha, int sID, int sNum) {
	if (!pCCha) return 0;
	if (sID <= 0 || sID > SHRT_MAX || sNum <= 0 || sNum > SHRT_MAX) {
		ToLogService("lua", "DelBagItem failed: invalid item id or count. item_id={}, item_num={}", sID, sNum);
		return 0;
	}

	SItemGrid *pGridCont, DelCont;
	short sLeftNum = (short)sNum;
	short sGridNum = pCCha->m_CKitbag.GetUseGridNum();
	for (short i = 0; i < sGridNum; i++) {
		pGridCont = pCCha->m_CKitbag.GetGridContByNum(i);
		if (!pGridCont || pGridCont->sID != (short)sID)
			continue;
		sLeftNum -= pGridCont->sNum;
		if (sLeftNum <= 0)
			break;
	}
	if (sLeftNum > 0) return 0;

	sLeftNum = (short)sNum;
	pCCha->m_CKitbag.SetChangeFlag(false);
	DelCont.sID = (short)sID;
	for (short i = 0; i < sGridNum; i++) {
		pGridCont = pCCha->m_CKitbag.GetGridContByNum(i);
		if (!pGridCont || pGridCont->sID != (short)sID)
			continue;
		if (pGridCont->sNum >= sLeftNum)
			DelCont.sNum = sLeftNum;
		else
			DelCont.sNum = pGridCont->sNum;
		pCCha->KbPopItem(true, true, &DelCont, pCCha->m_CKitbag.GetPosIDByNum(i));
		sLeftNum -= pGridCont->sNum;
		if (sLeftNum <= 0)
			break;
	}
	pCCha->SynKitbagNew(enumSYN_KITBAG_TO_NPC);
	return 1;
}

int DelBagItem2(CCharacter* pCCha, SItemGrid* pGridCont, int sNum) {
	if (!pCCha || !pGridCont) return 0;
	if (sNum == 0)
		sNum = pGridCont->sNum;
	if (sNum <= 0 || sNum > SHRT_MAX) return 0;
	if (pGridCont->sNum < (short)sNum) return 0;

	pCCha->m_CKitbag.SetChangeFlag(false);
	pCCha->KbClearItem(true, true, pGridCont, (short)sNum);
	pCCha->SynKitbagNew(enumSYN_KITBAG_TO_NPC);
	return 1;
}

// Variable args: 7 or 8 params
int RemoveChaItem_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	if (nParaNum < 7) {
		lua_pushnumber(pLS, 0);
		return 1;
	}

	auto pCChaResult = luabridge::Stack<CCharacter*>::get(pLS, 1);
	if (!pCChaResult) { PARAM_ERROR lua_pushnumber(pLS, 0); return 1; }
	CCharacter* pCCha = *pCChaResult;
	if (!pCCha) { lua_pushnumber(pLS, 0); return 1; }
	if (pCCha->m_CKitbag.IsLock()) {
		pCCha->SystemNotice("Unable to remove item. Inventory locked!");
		lua_pushnumber(pLS, 0);
		return 1;
	}

	int lItemID = 0;
	int lItemNum = 0;
	char chFromType = 0;
	short sFromID = 0;
	char chToType = 0;
	char chForcible = 0;
	if (!LuaGetInt(pLS, 2, 1, SHRT_MAX, lItemID, "RemoveChaItem_raw") ||
		!LuaGetInt(pLS, 3, 1, SHRT_MAX, lItemNum, "RemoveChaItem_raw") ||
		!LuaGetChar(pLS, 4, 0, SCHAR_MAX, chFromType, "RemoveChaItem_raw") ||
		!LuaGetShort(pLS, 5, 0, SHRT_MAX, sFromID, "RemoveChaItem_raw") ||
		!LuaGetChar(pLS, 6, 0, SCHAR_MAX, chToType, "RemoveChaItem_raw") ||
		!LuaGetChar(pLS, 7, 0, 1, chForcible, "RemoveChaItem_raw"))
	{
		lua_pushnumber(pLS, 0);
		return 1;
	}
	bool bNotice = true;
	if (nParaNum == 8) {
		int noticeArg = 0;
		if (!LuaGetInt(pLS, 8, 0, 1, noticeArg, "RemoveChaItem_raw")) {
			lua_pushnumber(pLS, 0);
			return 1;
		}
		bNotice = noticeArg != 0;
	}

	if (pCCha->Cmd_RemoveItem(lItemID, lItemNum, chFromType, sFromID, chToType, 0, bNotice, chForcible) !=
		enumITEMOPT_SUCCESS) {
		lua_pushnumber(pLS, 0);
		return 1;
	}

	lua_pushnumber(pLS, 1);
	return 1;
}

std::string GetChaMapName(CCharacter* pCCha) {
	if (!pCCha) return "";
	if (!pCCha->GetSubMap()) return "";
	return std::string(pCCha->GetSubMap()->GetName());
}

int GetChaMapCopyNO(CCharacter* pCCha) {
	if (!pCCha) return 0;
	if (!pCCha->GetSubMap()) return 0;
	return pCCha->GetSubMap()->GetCopyNO() + 1;
}

SubMap* GetChaMapCopy(CCharacter* pCCha) {
	if (!pCCha) return nullptr;
	return pCCha->GetSubMap();
}

CCharacter* GetMainCha(CCharacter* pCCha) {
	if (!pCCha || !pCCha->GetPlayer()) return nullptr;
	return pCCha->GetPlayer()->GetMainCha();
}

CCharacter* GetCtrlBoat(CCharacter* pCCha) {
	if (!pCCha || !pCCha->GetPlayer()) return nullptr;
	CCharacter* pCCtrlBoat = pCCha->GetPlayer()->GetCtrlCha();
	if (!pCCtrlBoat) return nullptr;
	if (!pCCtrlBoat->IsBoat()) return nullptr;
	return pCCtrlBoat;
}

int ChaIsBoat(CCharacter* pCCha) {
	if (!pCCha || !pCCha->GetPlayer()) return 0;
	return pCCha->IsBoat() ? 1 : 0;
}

SItemGrid* GetChaItem(CCharacter* pCCha, int type, int id) {
	if (!pCCha) return nullptr;
	return pCCha->GetItem2((char)type, (long)id);
}

SItemGrid* GetChaItem2(CCharacter* pCCha, int type, int id) {
	if (!pCCha) return nullptr;
	return pCCha->GetItem((char)type, (long)id);
}

int MoveToTemp(CCharacter* pCCha, SItemGrid* pSItem) {
	if (!pCCha || !pSItem) return LUA_FALSE;
	if (!pCCha->m_pCKitbagTmp) return LUA_FALSE;

	short sPushPos = defKITBAG_DEFPUSH_POS;
	SItemGrid Grid;
	Grid.sNum = 0;

	short slot = -1;
	SItemGrid* pSItemCont;
	for (int i = 0; i < pCCha->m_CKitbag.GetCapacity(); i++) {
		pSItemCont = pCCha->m_CKitbag.GetGridContByID(i);
		if (pSItemCont == pSItem) {
			slot = i;
			break;
		}
	}
	if (slot == -1) return LUA_FALSE;

	if (pCCha->m_pCKitbagTmp->CanPush(pSItem, sPushPos) != enumKBACT_SUCCESS)
		return LUA_FALSE;
	if (pCCha->m_pCKitbagTmp->Push(pSItem, sPushPos) != enumKBACT_SUCCESS)
		return LUA_FALSE;
	if (pCCha->m_CKitbag.Pop(&Grid, slot) != enumKBACT_SUCCESS)
	{
		SItemGrid rollback;
		pCCha->m_pCKitbagTmp->Pop(&rollback, sPushPos);
		return LUA_FALSE;
	}
	pCCha->SynKitbagNew(enumSYN_KITBAG_SWITCH);

	if (Grid.sNum > 0) {
		pCCha->m_CKitbag.Push(&Grid, slot);
		pCCha->SynKitbagTmpNew(enumSYN_KITBAG_SWITCH);
		pCCha->SynKitbagNew(enumSYN_KITBAG_SWITCH);
		return LUA_FALSE;
	}

	pCCha->SynKitbagTmpNew(enumSYN_KITBAG_SWITCH);
	return LUA_TRUE;
}

// GetItemAttr has complex branching on attrID
int GetItemAttr_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	long lItemAttr = 0;

	if (nParaNum != 2) return 0;

	auto pSItemResult = luabridge::Stack<SItemGrid*>::get(pLS, 1);
	if (!pSItemResult) { PARAM_ERROR return 0; }
	SItemGrid* pSItem = *pSItemResult;
	if (!pSItem) return 0;

	int lAttrID = 0;
	if (!LuaGetInt(pLS, 2, 1, ITEMATTR_VAL_FUSIONID, lAttrID, "GetItemAttr_raw"))
		return 0;
	if (lAttrID == ITEMATTR_VAL_PARAM1)
		lItemAttr = pSItem->GetDBParam(0);
	else if (lAttrID == ITEMATTR_VAL_PARAM2)
		lItemAttr = pSItem->GetDBParam(1);
	else if (lAttrID == ITEMATTR_VAL_LEVEL)
		lItemAttr = pSItem->GetItemLevel();
	else if (lAttrID == ITEMATTR_VAL_FUSIONID)
		lItemAttr = pSItem->GetFusionItemID();
	else
		lItemAttr = pSItem->GetInstAttr(lAttrID);

	lua_pushnumber(pLS, lItemAttr);
	return 1;
}

int GetItemStackSize(SItemGrid* pSItem) {
	if (!pSItem) {
		ToLogService("lua", "GetItemStackSize failed: null item pointer.");
		return 0;
	}
	ToLogService("lua", "GetItemStackSize succeeded. item_id={}, stack_size={}, db_id={}", pSItem->sID, pSItem->sNum, pSItem->dwDBID);
	return pSItem->sNum;
}

int IsItemLocked(SItemGrid* pSItem) {
	if (!pSItem) {
		ToLogService("lua", "IsItemLocked failed: null item pointer.");
		return 0;
	}
	if (pSItem->dwDBID > 0) {
		ToLogService("lua", "IsItemLocked resolved locked state. item_id={}, db_id={}", pSItem->sID, pSItem->dwDBID);
		return 1;
	}
	ToLogService("lua", "IsItemLocked resolved unlocked state. item_id={}, db_id={}", pSItem->sID, pSItem->dwDBID);
	return 0;
}

// SetItemAttr has complex branching on attrID
int SetItemAttr_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	bool bSuccess = true;

	if (nParaNum != 3) {
		lua_pushnumber(pLS, 0);
		return 1;
	}

	auto pSItemResult = luabridge::Stack<SItemGrid*>::get(pLS, 1);
	if (!pSItemResult) { PARAM_ERROR lua_pushnumber(pLS, 0); return 1; }
	SItemGrid* pSItem = *pSItemResult;
	if (!pSItem) { lua_pushnumber(pLS, 0); return 1; }

	int lAttrID = 0;
	short sAttr = 0;
	if (!LuaGetInt(pLS, 2, 1, ITEMATTR_VAL_FUSIONID, lAttrID, "SetItemAttr_raw") ||
		!LuaGetShort(pLS, 3, SHRT_MIN, SHRT_MAX, sAttr, "SetItemAttr_raw"))
	{
		lua_pushnumber(pLS, 0);
		return 1;
	}
	if (lAttrID == ITEMATTR_VAL_PARAM1)
		pSItem->SetDBParam(0, sAttr);
	else if (lAttrID == ITEMATTR_VAL_PARAM2)
		pSItem->SetDBParam(1, sAttr);
	else if (lAttrID == ITEMATTR_VAL_LEVEL)
		pSItem->SetItemLevel(char(sAttr));
	else if (lAttrID == ITEMATTR_VAL_FUSIONID)
		pSItem->SetFusionItemID(sAttr);
	else {
		if (!pSItem->SetInstAttr(lAttrID, sAttr))
			bSuccess = false;
	}

	lua_pushnumber(pLS, bSuccess ? 1 : 0);
	return 1;
}

// AddItemAttr has complex branching on attrID
int AddItemAttr_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	bool bSuccess = true;

	if (nParaNum != 3) {
		lua_pushnumber(pLS, 0);
		return 1;
	}

	auto pSItemResult = luabridge::Stack<SItemGrid*>::get(pLS, 1);
	if (!pSItemResult) { PARAM_ERROR lua_pushnumber(pLS, 0); return 1; }
	SItemGrid* pSItem = *pSItemResult;
	if (!pSItem) { lua_pushnumber(pLS, 0); return 1; }

	int lAttrID = 0;
	short sAttr = 0;
	if (!LuaGetInt(pLS, 2, 1, ITEMATTR_VAL_FUSIONID, lAttrID, "AddItemAttr_raw") ||
		!LuaGetShort(pLS, 3, SHRT_MIN, SHRT_MAX, sAttr, "AddItemAttr_raw"))
	{
		lua_pushnumber(pLS, 0);
		return 1;
	}

	if (lAttrID == ITEMATTR_VAL_PARAM1) {
	}
	else if (lAttrID == ITEMATTR_VAL_PARAM2) {
	}
	else if (lAttrID == ITEMATTR_VAL_LEVEL)
		pSItem->AddItemLevel(char(sAttr));
	else if (lAttrID == ITEMATTR_VAL_FUSIONID) {
	}
	else {
		if (!pSItem->SetInstAttr(lAttrID, sAttr))
			bSuccess = false;
	}

	lua_pushnumber(pLS, bSuccess ? 1 : 0);
	return 1;
}

int GetItemFinalAttr(SItemGrid* pSItem, int lAttrID) {
	if (!pSItem) {
		ToLogService("lua", "GetItemFinalAttr failed: null item pointer. attr_id={}", lAttrID);
		return 0;
	}
	ToLogService("lua", "GetItemFinalAttr succeeded. item_id={}, attr_id={}, attr_value={}", pSItem->sID, lAttrID, pSItem->GetAttr(lAttrID));
	return pSItem->GetAttr(lAttrID);
}

int SetItemFinalAttr(SItemGrid* pSItem, int lAttrID, int sAttr) {
	if (!pSItem) {
		ToLogService("lua", "SetItemFinalAttr failed: null item pointer. attr_id={}, attr_value={}", lAttrID, sAttr);
		return 0;
	}
	if (lAttrID < 1 || lAttrID >= ITEMATTR_MAX_NUM || sAttr < SHRT_MIN || sAttr > SHRT_MAX) {
		ToLogService("lua", "SetItemFinalAttr failed: invalid attr arguments. item_id={}, attr_id={}, attr_value={}", pSItem->sID, lAttrID, sAttr);
		return 0;
	}
	if (!pSItem->SetAttr(lAttrID, (short)sAttr)) {
		ToLogService("lua", "SetItemFinalAttr failed: SetAttr rejected. item_id={}, attr_id={}, attr_value={}", pSItem->sID, lAttrID, sAttr);
		return 0;
	}
	ToLogService("lua", "SetItemFinalAttr succeeded. item_id={}, attr_id={}, attr_value={}", pSItem->sID, lAttrID, sAttr);
	return 1;
}

int AddItemFinalAttr(SItemGrid* pSItem, int lAttrID, int sAttr) {
	if (!pSItem) {
		ToLogService("lua", "AddItemFinalAttr failed: null item pointer. attr_id={}, attr_value={}", lAttrID, sAttr);
		return 0;
	}
	if (lAttrID < 1 || lAttrID >= ITEMATTR_MAX_NUM || sAttr < SHRT_MIN || sAttr > SHRT_MAX) {
		ToLogService("lua", "AddItemFinalAttr failed: invalid attr arguments. item_id={}, attr_id={}, attr_value={}", pSItem->sID, lAttrID, sAttr);
		return 0;
	}
	if (!pSItem->AddAttr(lAttrID, (short)sAttr)) {
		ToLogService("lua", "AddItemFinalAttr failed: AddAttr rejected. item_id={}, attr_id={}, attr_value={}", pSItem->sID, lAttrID, sAttr);
		return 0;
	}
	ToLogService("lua", "AddItemFinalAttr succeeded. item_id={}, attr_id={}, attr_value={}", pSItem->sID, lAttrID, sAttr);
	return 1;
}

int ResetItemFinalAttr(SItemGrid* pSItem) {
	if (!pSItem) {
		ToLogService("lua", "ResetItemFinalAttr failed: null item pointer.");
		return 0;
	}
	if (!pSItem->InitAttr()) {
		ToLogService("lua", "ResetItemFinalAttr failed: InitAttr rejected. item_id={}, db_id={}", pSItem->sID, pSItem->dwDBID);
		return 0;
	}
	ToLogService("lua", "ResetItemFinalAttr succeeded. item_id={}, db_id={}", pSItem->sID, pSItem->dwDBID);
	return 1;
}

int GetItemAttrRange(int sItemID, int sAttrID, int sType) {
	if (sItemID <= 0 || sItemID > SHRT_MAX || sAttrID < 1 || sAttrID >= ITEMATTR_MAX_NUM || (sType != 0 && sType != 1)) return 0;
	CItemRecord* pCItemRec = GetItemRecordInfo((short)sItemID);
	if (!pCItemRec) return 0;
	auto itemAttrIt = g_itemAttrMap.find((short)sItemID);
	if (itemAttrIt == g_itemAttrMap.end()) return 0;
	bool bMax = (sType == 0) ? false : true;
	return itemAttrIt->second.GetAttr((short)sAttrID, bMax);
}

int GetItemForgeParam(SItemGrid* pSItem, int lType) {
	if (!pSItem) {
		ToLogService("lua", "GetItemForgeParam failed: null item pointer. type={}", lType);
		return 0;
	}
	if (lType == 0)
	{
		ToLogService("lua", "GetItemForgeParam resolved forge level. item_id={}, forge_level={}", pSItem->sID, pSItem->GetForgeLv());
		return pSItem->GetForgeLv();
	}
	else
	{
		ToLogService("lua", "GetItemForgeParam resolved forge db param. item_id={}, forge_param={}", pSItem->sID, pSItem->GetDBParam(enumITEMDBP_FORGE));
		return pSItem->GetDBParam(enumITEMDBP_FORGE);
	}
}

static long ForgeDbParamToStorage(long long forgeParam)
{
	const auto raw = static_cast<std::uint32_t>(forgeParam);
	return static_cast<long>(static_cast<std::int32_t>(raw));
}

int SetItemForgeParam_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	if (nParaNum != 3) {
		ToLogService("lua", "SetItemForgeParam_raw failed: invalid parameter count. param_count={}", nParaNum);
		lua_pushnumber(pLS, 0);
		return 1;
	}

	auto pSItemResult = luabridge::Stack<SItemGrid*>::get(pLS, 1);
	if (!pSItemResult) {
		ToLogService("lua", "SetItemForgeParam_raw failed: unable to read item pointer from Lua stack.");
		PARAM_ERROR
		lua_pushnumber(pLS, 0);
		return 1;
	}
	SItemGrid* pSItem = *pSItemResult;
	if (!pSItem) {
		ToLogService("lua", "SetItemForgeParam_raw failed: null item pointer.");
		lua_pushnumber(pLS, 0);
		return 1;
	}

	int lType = 0;
	if (!LuaGetInt(pLS, 2, 0, 1, lType, "SetItemForgeParam_raw"))
	{
		lua_pushnumber(pLS, 0);
		return 1;
	}
	if (lType == 0) {
		char forgeLevel = 0;
		if (!LuaGetChar(pLS, 3, 0, SCHAR_MAX, forgeLevel, "SetItemForgeParam_raw"))
		{
			lua_pushnumber(pLS, 0);
			return 1;
		}
		ToLogService("lua", "SetItemForgeParam_raw applying forge level. item_id={}, forge_level={}", pSItem->sID, static_cast<int>(forgeLevel));
		pSItem->SetForgeLv(forgeLevel);
	}
	else {
		long long forgeParam = 0;
		if (!LuaGetInteger(pLS, 3, 0, kMaxForgeDbParam, forgeParam, "SetItemForgeParam_raw"))
		{
			lua_pushnumber(pLS, 0);
			return 1;
		}
		const long storedForgeParam = ForgeDbParamToStorage(forgeParam);
		ToLogService("lua", "SetItemForgeParam_raw applying forge db param. item_id={}, forge_param={}, stored_forge_param={}",
			pSItem->sID, forgeParam, storedForgeParam);
		pSItem->SetDBParam(enumITEMDBP_FORGE, storedForgeParam);
	}

	lua_pushnumber(pLS, 1);
	return 1;
}

int AddEquipEnergy(CCharacter* pCCha, int chPos, int sItemType, int sVal) {
	if (!pCCha || !pCCha->GetPlayer()) {
		ToLogService("lua", "AddEquipEnergy failed: invalid character context. equip_pos={}, item_type={}, delta={}", chPos, sItemType, sVal);
		return 0;
	}
	pCCha = pCCha->GetPlayer()->GetMainCha();
	if (!pCCha) {
		ToLogService("lua", "AddEquipEnergy failed: missing main character context. equip_pos={}, item_type={}, delta={}", chPos, sItemType, sVal);
		return 0;
	}

	if (chPos < enumEQUIP_HEAD || chPos >= enumEQUIP_NUM) {
		ToLogService("lua", "AddEquipEnergy failed: invalid equip position. equip_pos={}, item_type={}, delta={}", chPos, sItemType, sVal);
		return 0;
	}

	SItemGrid* pEquip = &pCCha->m_SChaPart.SLink[chPos];
	if (pEquip->sID > 0) {
		ToLogService("lua", "AddEquipEnergy equip item resolved. equip_pos={}, item_id={}, expected_type={}, delta={}", chPos, pEquip->sID, sItemType, sVal);
		CItemRecord* pItemRec = GetItemRecordInfo(pEquip->sID);
		if (!pItemRec) {
			ToLogService("lua", "AddEquipEnergy failed: item record not found. equip_pos={}, item_id={}, expected_type={}, delta={}", chPos, pEquip->sID, sItemType, sVal);
			return 0;
		}
		if (pItemRec->sType == (short)sItemType) {
			pEquip->AddInstAttr(ITEMATTR_ENERGY, (short)sVal);
			ToLogService("lua", "AddEquipEnergy succeeded. equip_pos={}, item_id={}, delta={}", chPos, pEquip->sID, sVal);
		}
		else {
			ToLogService("lua", "AddEquipEnergy skipped: item type mismatch. equip_pos={}, item_id={}, expected_type={}, actual_type={}",
				chPos, pEquip->sID, sItemType, pItemRec->sType);
		}
	}
	else {
		ToLogService("lua", "AddEquipEnergy skipped: empty equip slot. equip_pos={}, expected_type={}, delta={}", chPos, sItemType, sVal);
	}
	return 1;
}

void SetRelive(CCharacter* pCSrcCha, CCharacter* pCTarCha, int hpPercent, const std::string& mapName) {
	if (!pCSrcCha || !pCSrcCha->GetPlayer() || !pCTarCha || !pCTarCha->GetPlayer()) {
		ToLogService("lua", "SetRelive failed: invalid source or target context. hp_percent={}, map_name={}", hpPercent, mapName);
		return;
	}
	if (hpPercent < 0 || hpPercent > 100 || mapName.empty() || !g_pGameApp->FindMapByName(mapName.c_str(), true)) {
		ToLogService("lua", "SetRelive failed: invalid relive parameters. hp_percent={}, map_name={}", hpPercent, mapName);
		return;
	}
	if (pCTarCha->GetChaRelive()) {
		ToLogService("lua", "SetRelive skipped: target already has relive state. target_name={}, hp_percent={}, map_name={}",
			pCTarCha->GetName(), hpPercent, mapName);
		pCSrcCha->SystemNotice(RES_STRING(GM_EXPAND_H_00007));
		return;
	}
	if (!pCTarCha->IsBoat()) {
		ToLogService("lua", "SetRelive applying relive. target_name={}, hp_percent={}, map_name={}",
			pCTarCha->GetName(), hpPercent, mapName);
		pCTarCha->SetRelive(enumEPLAYER_RELIVE_ORIGIN, hpPercent, mapName.c_str());
	}
	else {
		ToLogService("lua", "SetRelive skipped: target is boat. target_name={}, hp_percent={}, map_name={}",
			pCTarCha->GetName(), hpPercent, mapName);
	}
}

void LuaPrint() {
	// No-op
}

void Stop(int seconds) {
	g_pGameApp->m_CTimerReset.Begin(1000);
	g_pGameApp->m_ulLeftSec = seconds;
}

void Notice(const std::string& msg) {
	g_pGameApp->WorldNotice(msg.c_str());
	if (strstr(msg.c_str(), RES_STRING(GM_EXPAND_H_00102)))
		if (g_cchLogMapEntry)
			ToLogService("common", "system notice : {}", msg.c_str());
}

void GuildNotice(unsigned int guildID, const std::string& msg) {
	g_pGameApp->GuildNotice((DWORD)guildID, msg.c_str());
}

void ScrollNotice(const std::string& msg, int SetNum, unsigned int color) {
	g_pGameApp->ScrollNotice(msg.c_str(), SetNum, (DWORD)color);
	if (strstr(msg.c_str(), RES_STRING(GM_EXPAND_H_00102)))
		if (g_cchLogMapEntry)
			ToLogService("common", "system notice : {}", msg.c_str());
}

void GMNotice(const std::string& gmNotice) {
	g_pGameApp->GMNotice(gmNotice.c_str());
	if (strstr(gmNotice.c_str(), RES_STRING(GM_EXPAND_H_00102)))
		if (g_cchLogMapEntry)
			ToLogService("common", "system notice : {}", gmNotice.c_str());
}

void ChaNotice(const std::string& cszChaName, const std::string& cszNotiStr) {
	g_pGameApp->ChaNotice(cszNotiStr.c_str(), cszChaName.c_str());
	if (strstr(cszNotiStr.c_str(), RES_STRING(GM_EXPAND_H_00102)))
		if (g_cchLogMapEntry)
			ToLogService("common", "system notice : {}", cszNotiStr.c_str());
}

void MapCopyNotice(SubMap* pCMapCopy, const std::string& msg) {
	if (!pCMapCopy) return;
	pCMapCopy->Notice(msg.c_str());
}

void MapCopyNotice2(CMapRes* pCMap, int copyNO, const std::string& msg) {
	if (!pCMap) return;
	if (copyNO <= 0 || copyNO > SHRT_MAX) return;
	pCMap->CopyNotice(msg.c_str(), (short)copyNO - 1);
}

void MapChaLight() {
	// No-op
}

int SetItemHost(CCharacter* pCDropCha, CCharacter* pCOwnCha) {
	if (!pCDropCha || !pCOwnCha) return 0;
	pCDropCha->SetItemHostObj(pCOwnCha);
	return 1;
}

std::string GetChaName(CCharacter* pCCha) {
	if (!pCCha) return "";
	return std::string(pCCha->GetLogName());
}

// SetMapEntryTime has complex string parsing
int SetMapEntryTime_raw(lua_State* pLS) {
	std::string strList[5];
	int nParaNum = lua_gettop(pLS);

	if (nParaNum != 5) {
		lua_pushnumber(pLS, 0);
		return 1;
	}

	auto pCMapResult = luabridge::Stack<CMapRes*>::get(pLS, 1);
	if (!pCMapResult) { PARAM_ERROR lua_pushnumber(pLS, 0); return 1; }
	auto pCMap = *pCMapResult;
	if (!pCMap)
	{
		ToLogService("lua", "SetMapEntryTime_raw failed: null map resource");
		lua_pushnumber(pLS, 0);
		return 1;
	}

	struct tm time_set = {};
	struct tm time_get = {};
	time_t timep = 0;
	time(&timep);
	if (localtime_s(&time_get, &timep) != 0)
	{
		ToLogService("lua", "SetMapEntryTime_raw failed: localtime_s failed");
		lua_pushnumber(pLS, 0);
		return 1;
	}

	const char* szTime = nullptr;
	if (!LuaGetString(pLS, 2, szTime, "SetMapEntryTime_raw") ||
		!ParseDelimitedLongs(szTime, strList, 5, 5, '/', "SetMapEntryTime_raw"))
	{
		lua_pushnumber(pLS, 0);
		return 1;
	}

	long year = 0;
	long month = 0;
	long day = 0;
	long hour = 0;
	long minute = 0;
	if (!ParseLongStrict(strList[0], 1900, 3000, year) ||
		!ParseLongStrict(strList[1], 1, 12, month) ||
		!ParseLongStrict(strList[2], 1, 31, day) ||
		!ParseLongStrict(strList[3], 0, 23, hour) ||
		!ParseLongStrict(strList[4], 0, 59, minute))
	{
		ToLogService("lua", "SetMapEntryTime_raw failed: start time value out of range");
		lua_pushnumber(pLS, 0);
		return 1;
	}

	time_set.tm_year = static_cast<int>(year - 1900);
	time_set.tm_mon = static_cast<int>(month - 1);
	time_set.tm_mday = static_cast<int>(day);
	time_set.tm_hour = static_cast<int>(hour);
	time_set.tm_min = static_cast<int>(minute);
	time_set.tm_sec = 0;
	time_set.tm_isdst = time_get.tm_isdst;
	pCMap->m_tEntryFirstTm = mktime(&time_set);
	if (pCMap->m_tEntryFirstTm == static_cast<time_t>(-1))
	{
		ToLogService("lua", "SetMapEntryTime_raw failed: mktime rejected start time");
		lua_pushnumber(pLS, 0);
		return 1;
	}

	long durationSeconds = 0;
	if (!LuaGetString(pLS, 3, szTime, "SetMapEntryTime_raw") ||
		!ParseDurationSeconds(szTime, durationSeconds, "SetMapEntryTime_raw"))
	{
		lua_pushnumber(pLS, 0);
		return 1;
	}
	pCMap->m_tEntryTmDis = durationSeconds;

	if (!LuaGetString(pLS, 4, szTime, "SetMapEntryTime_raw") ||
		!ParseDurationSeconds(szTime, durationSeconds, "SetMapEntryTime_raw"))
	{
		lua_pushnumber(pLS, 0);
		return 1;
	}
	pCMap->m_tEntryOutTmDis = durationSeconds;

	if (!LuaGetString(pLS, 5, szTime, "SetMapEntryTime_raw") ||
		!ParseDurationSeconds(szTime, durationSeconds, "SetMapEntryTime_raw"))
	{
		lua_pushnumber(pLS, 0);
		return 1;
	}
	pCMap->m_tMapClsTmDis = durationSeconds;

	lua_pushnumber(pLS, 1);
	return 1;
}

int MapCanSavePos(CMapRes* pCMap, int val) {
	if (!pCMap) return 0;
	pCMap->SetCanSavePos(val != 0);
	return 1;
}

void RepatriateDie(CMapRes* pCMap, int val) {
	if (!pCMap) return;
	pCMap->SetRepatriateDie(val != 0);
}

int MapCanPK(CMapRes* pCMap, int val) {
	if (!pCMap) return 0;
	pCMap->SetCanPK(val != 0);
	return 1;
}

int MapCanTeam(CMapRes* pCMap, int val) {
	if (!pCMap) return 0;
	pCMap->SetCanTeam(val != 0);
	return 1;
}

int MapCanStall(CMapRes* pCMap, int val) {
	if (!pCMap) return 0;
	pCMap->SetCanStall(val != 0);
	return 1;
}

int MapCanGuild(CMapRes* pCMap, int val) {
	if (!pCMap) return 0;
	pCMap->SetCanGuild(val != 0);
	return 1;
}

int KillMyMonster(CCharacter* pCha, CCharacter* pChaMonster) {
	if (!pCha || !pChaMonster) return 0;
	pChaMonster->Free();
	return 1;
}

int KillMonsterInMapByName(SubMap* pSubmap, const std::string& pMonstername) {
	if (!pSubmap) return 0;
	pSubmap->ClearAllMonsterByName(pMonstername.c_str());
	return 1;
}

int MapCopyNum(CMapRes* pCMap, int num) {
	if (!pCMap) return 0;
	if (num < 1 || num > defMAX_MAP_COPY_NUM) return 0;
	return pCMap->SetCopyNum((short)num) ? 1 : 0;
}

int MapCopyStartType(CMapRes* pCMap, int type) {
	if (!pCMap) return 0;
	if (type < enumMAPCOPY_START_NOW || type > enumMAPCOPY_START_CONDITION) return 0;
	pCMap->SetCopyStartType((char)type);
	return 1;
}

int MapType(CMapRes* pCMap, int type) {
	if (!pCMap) return 0;
	if (type < enumMAPTYPE_NORMAL || type > enumMAPTYPE_TEAM_FIGHT) return 0;
	pCMap->SetType((char)type);
	return 1;
}

int SingleMapCopyPlyNum(CMapRes* pCMap, int num) {
	if (!pCMap) return 0;
	if (num < 0 || num > SHRT_MAX) return 0;
	pCMap->SetCopyPlyNum((short)num);
	return 1;
}

int SetMapEntryMapName(CMapRes* pCMap, const std::string& name) {
	if (!pCMap) return 0;
	return pCMap->SetEntryMapName(name.c_str()) ? 1 : 0;
}

int SetMapEntryEntiID(CDynMapEntryCell* pEntry, int entiID, int eventID) {
	if (!pEntry) return 0;
	pEntry->SetEntiID(entiID);
	pEntry->SetEventID(eventID);
	return 1;
}

// GetMapEntryPosInfo returns 4 values
int GetMapEntryPosInfo_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	if (nParaNum != 1) {
		ToLogService("errors", LogLevel::Error, "\tThe parameter numbers [{}] is unlawful, transfer failed!", nParaNum);
		return 0;
	}

	auto pEntryResult = luabridge::Stack<CDynMapEntryCell*>::get(pLS, 1);
	if (!pEntryResult) { PARAM_ERROR return 0; }
	CDynMapEntryCell* pEntry = *pEntryResult;
	if (!pEntry) return 0;
	if (!HasLuaStack(pLS, 4, "GetMapEntryPosInfo_raw")) return 0;

	const char* pMapN = "";
	const char* pTMapN = "";
	long lPosX = 0, lPosY = 0;
	pEntry->GetPosInfo(&pMapN, &lPosX, &lPosY, &pTMapN);

	lua_pushstring(pLS, pMapN);
	lua_pushnumber(pLS, lPosX / 100);
	lua_pushnumber(pLS, lPosY / 100);
	lua_pushstring(pLS, pTMapN);
	return 4;
}

int SetMapEntryEventName(CDynMapEntryCell* pEntry, const std::string& name) {
	if (!pEntry) return 0;
	pEntry->SetEventName(name.c_str());
	return 1;
}

int CallMapEntry(const std::string& szMapN) {
	CMapRes* pCMap = g_pGameApp->FindMapByName(szMapN.c_str());
	if (!pCMap) return 0;
	pCMap->CreateEntry();
	return 1;
}

int GetChaSideID(CCharacter* pCCha) {
	if (!pCCha) return 0;
	return pCCha->GetSideID();
}

int SetChaSideID(CCharacter* pCCha, int lSideID) {
	if (!pCCha) return 0;
	pCCha->SetSideID(lSideID);
	return 1;
}

int GetChaGuildID(CCharacter* pCCha) {
	if (!pCCha) return 0;
	return pCCha->GetValidGuildID();
}

int GetChaTeamID(CCharacter* pCCha) {
	if (!pCCha) return 0;
	return pCCha->GetTeamID();
}

int CheckChaPKState(CCharacter* pCCha) {
	if (!pCCha) return 0;
	return pCCha->CanPK() ? 1 : 0;
}

std::string GetGuildName(int lGuildID) {
	std::string strGuildName;
	game_db.GetGuildName(lGuildID, strGuildName);
	return strGuildName;
}

int CloseMapEntry(const std::string& mapName) {
	CMapRes* pCMap = g_pGameApp->FindMapByName(mapName.c_str());
	if (!pCMap || !pCMap->CloseEntry()) return 0;
	return 1;
}

// Variable args: 1 or 2 params
int CloseMapCopy_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	if (nParaNum != 2 && nParaNum != 1) {
		lua_pushnumber(pLS, 0);
		return 1;
	}

	const char* mapName = nullptr;
	if (!LuaGetString(pLS, 1, mapName, "CloseMapCopy_raw")) {
		lua_pushnumber(pLS, 0);
		return 1;
	}
	short sCopyNO = 0;
	if (nParaNum == 2) {
		short copyArg = 0;
		if (!LuaGetShort(pLS, 2, 1, SHRT_MAX, copyArg, "CloseMapCopy_raw")) {
			lua_pushnumber(pLS, 0);
			return 1;
		}
		sCopyNO = static_cast<short>(copyArg - 1);
	}
	CMapRes* pCMap = g_pGameApp->FindMapByName(mapName);
	if (!pCMap || !pCMap->ReleaseCopy(sCopyNO)) {
		lua_pushnumber(pLS, 0);
		return 1;
	}

	lua_pushnumber(pLS, 1);
	return 1;
}

int SetChaMotto(CCharacter* pCCha, const std::string& cszMotto) {
	if (!pCCha) return 0;
	pCCha->SetMotto(cszMotto.c_str());
	return 1;
}

int IsChaInLand(CCharacter* pCCha) {
	if (!pCCha) return 0;
	if (!pCCha->GetSubMap()) return 0;
	short sAreaAttr = pCCha->GetSubMap()->GetAreaAttr(pCCha->GetPos());
	return g_IsLand(sAreaAttr) ? 1 : 0;
}

int SetTeamFightMapName(const std::string& cszMapName) {
	g_SetTeamFightMapName(cszMapName.c_str());
	return 1;
}

int GetMapCopyParam(CMapEntryCopyCell* pCCpyMgr, int paramIdx) {
	if (!pCCpyMgr) return 0;
	if (!IsValidMapCopyParamIndex(paramIdx)) return 0;
	return pCCpyMgr->GetParam((char)paramIdx - 1);
}

int GetMapCopyParam2(SubMap* pCMapCpy, int paramIdx) {
	if (!pCMapCpy) return 0;
	if (!IsValidMapCopyParamIndex(paramIdx)) return 0;
	return pCMapCpy->GetInfoParam((char)paramIdx - 1);
}

int GetMapCopyID(CMapEntryCopyCell* pCCpyMgr) {
	if (!pCCpyMgr) return 0;
	return pCCpyMgr->GetPosID() + 1;
}

int GetMapCopyID2(SubMap* pCMapCopy) {
	if (!pCMapCopy) return 0;
	return pCMapCopy->GetCopyNO() + 1;
}

int SetMapCopyParam(CMapEntryCopyCell* pCCpyMgr, int paramIdx, int val) {
	if (!pCCpyMgr) return 0;
	if (!IsValidMapCopyParamIndex(paramIdx)) return 0;
	if (!pCCpyMgr->SetParam((char)paramIdx - 1, (long)val)) return 0;
	return 1;
}

int SetMapCopyParam2(SubMap* pCMapCpy, int paramIdx, int val) {
	if (!pCMapCpy) return 0;
	if (!IsValidMapCopyParamIndex(paramIdx)) return 0;
	if (!pCMapCpy->SetInfoParam((char)paramIdx - 1, (long)val)) return 0;
	return 1;
}

CMapEntryCopyCell* GetMapEntryCopyObj(CDynMapEntryCell* pCMapEntry, int sCopyID) {
	if (!pCMapEntry) return nullptr;
	if (sCopyID <= 0 || sCopyID > SHRT_MAX) return nullptr;
	short copyIdx = (short)sCopyID - 1;
	CMapEntryCopyCell* pCCopyCell = pCMapEntry->GetCopy(copyIdx);
	if (!pCCopyCell) {
		CMapEntryCopyCell CCopyCell(pCMapEntry->GetCopyPlyNum());
		CCopyCell.SetPosID(copyIdx);
		pCCopyCell = pCMapEntry->AddCopy(&CCopyCell);
	}
	return pCCopyCell;
}

int GetMapCopyPlayerNum(SubMap* pCMapCopy) {
	if (!pCMapCopy) return 0;
	return pCMapCopy->GetPlayerNum();
}

void BeginGetMapCopyPlayerCha(SubMap* pCMapCopy) {
	if (!pCMapCopy) return;
	pCMapCopy->BeginGetPlyCha();
}

CCharacter* GetMapCopyNextPlayerCha(SubMap* pCMapCopy) {
	if (!pCMapCopy) return nullptr;
	return pCMapCopy->GetNextPlyCha();
}

int GetChaMapType(CCharacter* pCCha) {
	if (!pCCha) return 0;
	char chMapType = enumMAPTYPE_NORMAL;
	CMapRes* pCMap = nullptr;
	if (pCCha->GetSubMap())
		pCMap = pCCha->GetSubMap()->GetMapRes();
	if (!pCMap)
		pCMap = g_pGameApp->FindMapByName(pCCha->GetBirthMap(), true);
	if (pCMap)
		chMapType = pCMap->GetType();
	return chMapType;
}

void SetChaKitbagChange(CCharacter* pCCha, int flag) {
	if (!pCCha) return;
	pCCha->m_CKitbag.SetChangeFlag(flag != 0);
}

void SynChaKitbag(CCharacter* pCCha, int synType) {
	if (!pCCha) return;
	pCCha->SynKitbagNew((char)synType);
}

int GetChaMapOpenScale(CCharacter* pCCha) {
	if (!pCCha) return 0;
	if (!pCCha->IsPlayerCha() || !pCCha->GetSubMap()) return 0;
	return (int)pCCha->GetPlayer()->GetMapMaskOpenScale(pCCha->GetSubMap()->GetName());
}

void FinishSetMapEntryCopy(CDynMapEntryCell* pCMapEntryCell, int copyNO) {
	if (!pCMapEntryCell) return;
	if (copyNO <= 0 || copyNO > SHRT_MAX) return;
	pCMapEntryCell->SynCopyParam((short)copyNO - 1);
}

int GetItemType(SItemGrid* pSItem) {
	if (!pSItem) {
		ToLogService("lua", "GetItemType failed: null item pointer.");
		return 0;
	}
	CItemRecord* pCItemRec = GetItemRecordInfo(pSItem->sID);
	if (!pCItemRec) {
		ToLogService("lua", "GetItemType failed: item record not found. item_id={}", pSItem->sID);
		return 0;
	}
	ToLogService("lua", "GetItemType succeeded. item_id={}, item_type={}", pSItem->sID, pCItemRec->sType);
	return pCItemRec->sType;
}

int GetItemType2(int sItemID) {
	if (sItemID <= 0 || sItemID > SHRT_MAX) return 0;
	CItemRecord* pCItemRec = GetItemRecordInfo((short)sItemID);
	if (!pCItemRec) {
		ToLogService("lua", "GetItemType2 failed: item record not found. item_id={}", sItemID);
		return 0;
	}
	ToLogService("lua", "GetItemType2 succeeded. item_id={}, item_type={}", sItemID, pCItemRec->sType);
	return pCItemRec->sType;
}

int GetItemLv(SItemGrid* pSItem) {
	if (!pSItem) {
		ToLogService("lua", "GetItemLv failed: null item pointer.");
		return 0;
	}
	ToLogService("lua", "GetItemLv succeeded. item_id={}, item_level={}", pSItem->sID, pSItem->sNeedLv);
	return pSItem->sNeedLv;
}

int GetItemOriginalLv(SItemGrid* pSItem) {
	if (!pSItem) {
		ToLogService("lua", "GetItemOriginalLv failed: null item pointer.");
		return 0;
	}
	CItemRecord* pCItemRec = GetItemRecordInfo(pSItem->sID);
	if (!pCItemRec) {
		ToLogService("lua", "GetItemOriginalLv failed: item record not found. item_id={}", pSItem->sID);
		return 0;
	}
	ToLogService("lua", "GetItemOriginalLv succeeded. item_id={}, original_level={}", pSItem->sID, pCItemRec->sNeedLv);
	return pCItemRec->sNeedLv;
}

void SetItemLv(SItemGrid* pSItem, int nItemLv) {
	if (!pSItem) {
		ToLogService("lua", "SetItemLv failed: null item pointer. item_level={}", nItemLv);
		return;
	}
	if (nItemLv < 0 || nItemLv > SHRT_MAX) {
		ToLogService("lua", "SetItemLv failed: item level out of range. item_id={}, item_level={}", pSItem->sID, nItemLv);
		return;
	}
	ToLogService("lua", "SetItemLv applying level. item_id={}, item_level={}", pSItem->sID, nItemLv);
	pSItem->sNeedLv = (short)nItemLv;
}

int GetItemLv2(int sItemID) {
	if (sItemID <= 0 || sItemID > SHRT_MAX) return 0;
	CItemRecord* pCItemRec = GetItemRecordInfo(sItemID);
	if (!pCItemRec) {
		ToLogService("lua", "GetItemLv2 failed: item record not found. item_id={}", sItemID);
		return 0;
	}
	ToLogService("lua", "GetItemLv2 succeeded. item_id={}, item_level={}", sItemID, pCItemRec->sNeedLv);
	return pCItemRec->sNeedLv;
}

int GetItemID(SItemGrid* pSItem) {
	if (!pSItem) {
		ToLogService("lua", "GetItemID failed: null item pointer.");
		return 0;
	}
	ToLogService("lua", "GetItemID succeeded. item_id={}, db_id={}", pSItem->sID, pSItem->dwDBID);
	return pSItem->sID;
}

int GetItemHoleNum(int sItemID) {
	if (sItemID <= 0 || sItemID > SHRT_MAX) return 0;
	CItemRecord* pCItemRec = GetItemRecordInfo(sItemID);
	if (!pCItemRec) {
		ToLogService("lua", "GetItemHoleNum failed: item record not found. item_id={}", sItemID);
		return 0;
	}
	ToLogService("lua", "GetItemHoleNum succeeded. item_id={}, hole_count={}", sItemID, pCItemRec->sHole);
	return pCItemRec->sHole;
}

int SetChaEquipValid(CCharacter* pCCha, int chEquipPos, int bValid) {
	if (!pCCha) {
		ToLogService("lua", "SetChaEquipValid failed: null character context. equip_pos={}, valid_flag={}", chEquipPos, bValid);
		return 0;
	}
	if (pCCha->IsReadBook()) {
		ToLogService("lua", "SetChaEquipValid failed: character is reading book. character_name={}, equip_pos={}, valid_flag={}",
			pCCha->GetName(), chEquipPos, bValid);
		return 0;
	}
	if (chEquipPos < enumEQUIP_HEAD || chEquipPos >= enumEQUIP_NUM || (bValid != 0 && bValid != 1)) {
		ToLogService("lua", "SetChaEquipValid failed: invalid arguments. character_name={}, equip_pos={}, valid_flag={}",
			pCCha->GetName(), chEquipPos, bValid);
		return 0;
	}
	const int result = pCCha->SetEquipValid((char)chEquipPos, bValid != 0) ? 1 : 0;
	ToLogService("lua", "SetChaEquipValid completed. character_name={}, equip_pos={}, valid_flag={}, result={}",
		pCCha->GetName(), chEquipPos, bValid, result);
	return result;
}

int SetChaKbItemValid(CCharacter* pCCha, int chKbPos, int bValid, int bSyn) {
	if (!pCCha) {
		ToLogService("lua", "SetChaKbItemValid failed: null character context. kb_pos={}, valid_flag={}, syn_flag={}", chKbPos, bValid, bSyn);
		return 0;
	}
	if (chKbPos < 0 || chKbPos >= pCCha->m_CKitbag.GetCapacity() || (bValid != 0 && bValid != 1) || (bSyn != 0 && bSyn != 1)) {
		ToLogService("lua", "SetChaKbItemValid failed: invalid arguments. character_name={}, kb_pos={}, valid_flag={}, syn_flag={}",
			pCCha->GetName(), chKbPos, bValid, bSyn);
		return 0;
	}
	const int result = pCCha->SetKitbagItemValid((char)chKbPos, bValid != 0, true, bSyn != 0) ? 1 : 0;
	ToLogService("lua", "SetChaKbItemValid completed. character_name={}, kb_pos={}, valid_flag={}, syn_flag={}, result={}",
		pCCha->GetName(), chKbPos, bValid, bSyn, result);
	return result;
}

int SetChaKbItemValid2(CCharacter* pCCha, SItemGrid* pSItem, int bValid, int bSyn) {
	if (!pCCha) {
		ToLogService("lua", "SetChaKbItemValid2 failed: null character context. valid_flag={}, syn_flag={}", bValid, bSyn);
		return 0;
	}
	if (!pSItem) {
		ToLogService("lua", "SetChaKbItemValid2 failed: null item pointer. character_name={}, valid_flag={}, syn_flag={}",
			pCCha->GetName(), bValid, bSyn);
		return 0;
	}
	if ((bValid != 0 && bValid != 1) || (bSyn != 0 && bSyn != 1)) {
		ToLogService("lua", "SetChaKbItemValid2 failed: invalid flags. character_name={}, item_id={}, valid_flag={}, syn_flag={}",
			pCCha->GetName(), pSItem->sID, bValid, bSyn);
		return 0;
	}
	ToLogService("lua", "SetChaKbItemValid2 applying validation. character_name={}, item_id={}, valid_flag={}, syn_flag={}",
		pCCha->GetName(), pSItem->sID, bValid, bSyn);
	return pCCha->SetKitbagItemValid(pSItem, bValid != 0, true, bSyn != 0) ? 1 : 0;
}

// GetChallengeGuildID returns 2 values
int GetChallengeGuildID_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	if (nParaNum != 1) {
		ToLogService("lua", "GetChallengeGuildID_raw failed: invalid parameter count. param_count={}", nParaNum);
		return 0;
	}

	DWORD dwHostID = 0, dwReqID = 0, dwMoney;
	int levelArg = 0;
	if (!LuaGetInt(pLS, 1, 0, UCHAR_MAX, levelArg, "GetChallengeGuildID_raw"))
		return 0;
	const BYTE level = static_cast<BYTE>(levelArg);
	if (!game_db.GetChall(level, dwHostID, dwReqID, dwMoney)) {
		ToLogService("lua", "GetChallengeGuildID_raw failed: challenge lookup rejected. level={}", level);
		return 0;
	}
	ToLogService("lua", "GetChallengeGuildID_raw succeeded. level={}, host_id={}, req_id={}, money={}", level, dwHostID, dwReqID, dwMoney);

	if (!HasLuaStack(pLS, 2, "GetChallengeGuildID_raw")) return 0;
	lua_pushnumber(pLS, dwHostID);
	lua_pushnumber(pLS, dwReqID);
	return 2;
}

void EndGuildBid(int byLevel) {
	ToLogService("lua", "EndGuildBid start. level={}", byLevel);
	if (!game_db.HasChall((BYTE)byLevel)) {
		ToLogService("lua", "EndGuildBid starting challenge. level={}", byLevel);
		game_db.StartChall((BYTE)byLevel);
	}
}

void EndGuildChallenge(unsigned int param1, unsigned int param2, unsigned int param3) {
	ToLogService("lua", "EndGuildChallenge forwarding request. param1={}, param2={}, attacker_win={}", param1, param2, param3 ? 1 : 0);
	game_db.EndChall((DWORD)param1, (DWORD)param2, param3 ? TRUE : FALSE);
}

int AddKbCap(CCharacter* pCCha, int cap) {
	if (!pCCha) {
		ToLogService("lua", "AddKbCap failed: null character context. capacity_delta={}", cap);
		return 0;
	}
	if (cap < SHRT_MIN || cap > SHRT_MAX) {
		ToLogService("lua", "AddKbCap failed: capacity delta out of range. character_name={}, capacity_delta={}", pCCha->GetName(), cap);
		return 0;
	}
	if (!pCCha->AddKitbagCapacity((short)cap)) {
		ToLogService("lua", "AddKbCap failed: AddKitbagCapacity rejected. character_name={}, capacity_delta={}", pCCha->GetName(), cap);
		return 0;
	}
	ToLogService("lua", "AddKbCap succeeded. character_name={}, capacity_delta={}", pCCha->GetName(), cap);
	return 1;
}

int GetKbCap(CCharacter* pCCha) {
	if (!pCCha) {
		ToLogService("lua", "GetKbCap failed: null character context.");
		return 0;
	}
	ToLogService("lua", "GetKbCap succeeded. character_name={}, capacity={}", pCCha->GetName(), pCCha->m_CKitbag.GetCapacity());
	return pCCha->m_CKitbag.GetCapacity();
}

int IsInSameMap(CCharacter* pCCha1, CCharacter* pCCha2) {
	if (!pCCha1 || !pCCha2) {
		ToLogService("lua", "IsInSameMap failed: null character context.");
		return 0;
	}
	if (pCCha1->GetSubMap() && pCCha2->GetSubMap()) {
		if (pCCha1->GetSubMap()->GetMapID() == pCCha2->GetSubMap()->GetMapID()) {
			ToLogService("lua", "IsInSameMap succeeded: same map. left_name={}, right_name={}, map_id={}",
				pCCha1->GetName(), pCCha2->GetName(), pCCha1->GetSubMap()->GetMapID());
			return 1;
		}
	}
	ToLogService("lua", "IsInSameMap completed: different or missing map. left_name={}, right_name={}", pCCha1->GetName(), pCCha2->GetName());
	return 0;
}

int IsInSameMapCopy(CCharacter* pCCha1, CCharacter* pCCha2) {
	if (!pCCha1 || !pCCha2) {
		ToLogService("lua", "IsInSameMapCopy failed: null character context.");
		return 0;
	}
	if (pCCha1->GetSubMap() && pCCha2->GetSubMap()) {
		if (pCCha1->GetSubMap() == pCCha2->GetSubMap()) {
			ToLogService("lua", "IsInSameMapCopy succeeded: same map copy. left_name={}, right_name={}, map_id={}",
				pCCha1->GetName(), pCCha2->GetName(), pCCha1->GetSubMap()->GetMapID());
			return 1;
		}
	}
	ToLogService("lua", "IsInSameMapCopy completed: different or missing map copy. left_name={}, right_name={}", pCCha1->GetName(), pCCha2->GetName());
	return 0;
}

int IsChaLiving(CCharacter* pCCha) {
	if (!pCCha) {
		ToLogService("lua", "IsChaLiving failed: null character context.");
		return 0;
	}
	const int result = pCCha->IsLiveing() ? 1 : 0;
	ToLogService("lua", "IsChaLiving completed. character_name={}, result={}", pCCha->GetName(), result);
	return result;
}

int SetChaParam(CCharacter* pCCha, int paramIdx, int val) {
	if (!pCCha) {
		ToLogService("lua", "SetChaParam failed: null character context. param_index={}, value={}", paramIdx, val);
		return 0;
	}
	if (!IsValidChaScriptParamIndex(paramIdx)) {
		ToLogService("lua", "SetChaParam failed: invalid parameter index. character_name={}, param_index={}, value={}",
			pCCha->GetName(), paramIdx, val);
		return 0;
	}
	if (!pCCha->SetScriptParam((char)paramIdx - 1, (long)val)) {
		ToLogService("lua", "SetChaParam failed: SetScriptParam rejected. character_name={}, param_index={}, value={}",
			pCCha->GetName(), paramIdx, val);
		return 0;
	}
	ToLogService("lua", "SetChaParam succeeded. character_name={}, param_index={}, value={}", pCCha->GetName(), paramIdx, val);
	return 1;
}

int GetChaParam(CCharacter* pCCha, int paramIdx) {
	if (!pCCha) {
		ToLogService("lua", "GetChaParam failed: null character context. param_index={}", paramIdx);
		return 0;
	}
	if (!IsValidChaScriptParamIndex(paramIdx)) {
		ToLogService("lua", "GetChaParam failed: invalid parameter index. character_name={}, param_index={}", pCCha->GetName(), paramIdx);
		return 0;
	}
	const int result = pCCha->GetScriptParam((char)paramIdx - 1);
	ToLogService("lua", "GetChaParam succeeded. character_name={}, param_index={}, value={}", pCCha->GetName(), paramIdx, result);
	return result;
}

int AddItemEffect(CCharacter* pCCha, SItemGrid* pItem, int bValid) {
	if (!pCCha) {
		ToLogService("lua", "AddItemEffect failed: null character context. valid_flag={}", bValid);
		return 0;
	}
	if (!pItem) {
		ToLogService("lua", "AddItemEffect failed: null item pointer. character_name={}, valid_flag={}", pCCha->GetName(), bValid);
		return 0;
	}
	ToLogService("lua", "AddItemEffect applying item effect. character_name={}, item_id={}, valid_flag={}",
		pCCha->GetName(), pItem->sID, bValid);
	pCCha->ChangeItem(bValid != 0, pItem, enumEQUIP_HEAD);
	ToLogService("lua", "AddItemEffect completed. character_name={}, item_id={}, valid_flag={}",
		pCCha->GetName(), pItem->sID, bValid);
	return 1;
}

// Lua needs lua_State* for luaL_dostring
int Lua_raw(lua_State* pLS) {
#if !ENABLE_LUA_BRIDGE_EVAL
	ToLogService("lua", LogLevel::Error, "Lua_raw rejected because ENABLE_LUA_BRIDGE_EVAL is disabled");
	return 0;
#else
	static thread_local int s_luaEvalDepth = 0;
	if (!lua_isstring(pLS, 1)) {
		ToLogService("lua", "Lua_raw failed: first argument is not string.");
		return 0;
	}
	if (s_luaEvalDepth >= kMaxLuaEvalDepth) {
		ToLogService("lua", LogLevel::Error, "Lua_raw rejected: eval depth exceeded");
		return 0;
	}
	const char* chunk = lua_tostring(pLS, 1);
	if (!chunk || strlen(chunk) > kMaxLuaEvalChunkBytes) {
		ToLogService("lua", LogLevel::Error, "Lua_raw rejected: invalid chunk length");
		return 0;
	}
	ToLogService("lua", "Lua_raw executing script chunk.");
	++s_luaEvalDepth;
	const int ret = luaL_dostring(pLS, chunk);
	--s_luaEvalDepth;
	if (ret != 0) {
		ToLogService("lua", LogLevel::Error, "Lua_raw failed: luaL_dostring returned {}", ret);
		return 0;
	}
	ToLogService("lua", "Lua_raw completed script chunk execution.");
	return 1;
#endif
}

// LuaAll needs lua_State* for lua_tostring
int LuaAll_raw(lua_State* pLS) {
#if !ENABLE_LUA_BRIDGE_EVAL
	ToLogService("lua", LogLevel::Error, "LuaAll_raw rejected because ENABLE_LUA_BRIDGE_EVAL is disabled");
	return 0;
#else
	if (!lua_isstring(pLS, 1)) {
		ToLogService("lua", "LuaAll_raw failed: first argument is not string.");
		return 0;
	}
	const char* chunk = lua_tostring(pLS, 1);
	if (!chunk || strlen(chunk) > kMaxLuaEvalChunkBytes) {
		ToLogService("lua", LogLevel::Error, "LuaAll_raw rejected: invalid chunk length");
		return 0;
	}

	net::WPacket WtPk = g_gmsvr->GetWPacket();
	WtPk.WriteCmd(CMD_MM_DO_STRING);
	WtPk.WriteInt64(0);
	WtPk.WriteString(chunk);
	ToLogService("lua", "LuaAll_raw prepared broadcast packet.");

	BEGINGETGATE();
	GateServer* pGateServer = NULL;
	while (pGateServer = GETNEXTGATE()) {
		pGateServer->SendData(WtPk);
		ToLogService("lua", "LuaAll_raw sent packet to first available gate.");
		break;
	}
	ToLogService("lua", "LuaAll_raw completed broadcast handoff.");
	return 1;
#endif
}

// ReloadCal needs lua_State* for luaL_dofile
int ReloadCal_raw(lua_State* L) {
	const char* pszPath = GetResPath("script\\calculate\\skilleffect.lua");
	if (!pszPath) {
		ToLogService("lua", LogLevel::Error, "ReloadCal: skilleffect.lua path resolve failed");
		return 0;
	}
	ToLogService("lua", "ReloadCal_raw loading calculate script. path={}", pszPath);
	const int ret = luaL_dofile(L, pszPath);
	if (ret != 0) {
		ToLogService("lua", LogLevel::Error, "ReloadCal_raw failed: luaL_dofile returned {}", ret);
		return 0;
	}
	ToLogService("lua", "ReloadCal_raw completed calculate script reload. path={}", pszPath);
	return 1;
}

void ReloadCal() {
	ReloadCal_raw(nullptr);
}

// GetWinLotteryItemno has dynamic return behavior
int GetWinLotteryItemno_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	if (nParaNum != 2) {
		ToLogService("lua", "GetWinLotteryItemno_raw failed: invalid parameter count. param_count={}", nParaNum);
		return 0;
	}

	int issue = 0;
	int index = 0;
	if (!LuaGetInt(pLS, 1, 0, INT_MAX, issue, "GetWinLotteryItemno_raw") ||
		!LuaGetInt(pLS, 2, 0, 6, index, "GetWinLotteryItemno_raw"))
		return 0;

	if (index >= 0 && index < 7) {
		std::string itemno;
		if (game_db.GetWinItemno(issue, itemno)) {
			if (index == 0) {
				ToLogService("lua", "GetWinLotteryItemno_raw succeeded: full item number. issue={}, index={}, itemno={}", issue, index, itemno);
				lua_pushstring(pLS, itemno.c_str());
			}
			else {
				if (itemno.size() < static_cast<size_t>(index)) {
					ToLogService("lua", "GetWinLotteryItemno_raw failed: requested digit exceeds item number length. issue={}, index={}, itemno_length={}",
						issue, index, itemno.size());
					return 0;
				}
				ToLogService("lua", "GetWinLotteryItemno_raw succeeded: single digit. issue={}, index={}, digit={}",
					issue, index, itemno.substr(index - 1, 1));
				lua_pushstring(pLS, itemno.substr(index - 1, 1).c_str());
			}
			return 1;
		}
		ToLogService("lua", "GetWinLotteryItemno_raw failed: item number lookup rejected. issue={}, index={}", issue, index);
	}
	else {
		ToLogService("lua", "GetWinLotteryItemno_raw failed: index out of range. issue={}, index={}", issue, index);
	}
	return 0;
}

// CalWinLottery has dynamic return behavior
int CalWinLottery_raw(lua_State* pLS) {
	int nParaNum = lua_gettop(pLS);
	if (nParaNum != 2) {
		ToLogService("lua", "CalWinLottery_raw failed: invalid parameter count. param_count={}", nParaNum);
		return 0;
	}

	int issue = 0;
	int index = 0;
	if (!LuaGetInt(pLS, 1, 0, INT_MAX, issue, "CalWinLottery_raw") ||
		!LuaGetInt(pLS, 2, 0, 6, index, "CalWinLottery_raw"))
		return 0;

	if (index >= 0 && index < 7) {
		size_t i = (size_t)index;
		std::string itemno;
		if (game_db.GetWinItemno(issue, itemno)) {
			if (index == 0) {
				ToLogService("lua", "CalWinLottery_raw succeeded: full item number. issue={}, index={}, itemno={}", issue, index, itemno);
				lua_pushstring(pLS, itemno.c_str());
			}
			else {
				if (itemno.size() >= i) {
					ToLogService("lua", "CalWinLottery_raw succeeded: single digit. issue={}, index={}, digit={}",
						issue, index, itemno.substr(index - 1, 1));
					lua_pushstring(pLS, itemno.substr(index - 1, 1).c_str());
				}
				else {
					ToLogService("lua", "CalWinLottery_raw failed: requested digit exceeds item number length. issue={}, index={}, itemno_length={}",
						issue, index, itemno.size());
					return 0;
				}
			}
			return 1;
		}
		ToLogService("lua", "CalWinLottery_raw failed: item number lookup rejected. issue={}, index={}", issue, index);
	}
	else {
		ToLogService("lua", "CalWinLottery_raw failed: index out of range. issue={}, index={}", issue, index);
	}
	return 0;
}

int GetLotteryIssue_raw(lua_State* pLS) {
	int issue;
	if (game_db.GetLotteryIssue(issue)) {
		ToLogService("lua", "GetLotteryIssue_raw succeeded. issue={}", issue);
		lua_pushnumber(pLS, (long)issue);
		return 1;
	}
	ToLogService("lua", "GetLotteryIssue_raw failed: lottery issue lookup rejected.");
	return 0;
}

void AddLotteryIssue(int issue) {
	ToLogService("lua", "AddLotteryIssue forwarding request. issue={}", issue);
	game_db.AddIssue(issue);
}

void DisuseLotteryIssue(int issue, int state) {
	ToLogService("lua", "DisuseLotteryIssue forwarding request. issue={}, state={}", issue, state);
	game_db.DisuseIssue(issue, state);
}

// IsValidRegTeam uses 4 userdata params
int IsValidRegTeam_raw(lua_State* pLS) {
	if (lua_gettop(pLS) != 4) {
		ToLogService("lua", "IsValidRegTeam_raw failed: invalid parameter count. param_count={}", lua_gettop(pLS));
		lua_pushnumber(pLS, (long)0);
		return 1;
	}
	int teamID = 0;
	if (!LuaGetInt(pLS, 1, 1, INT_MAX, teamID, "IsValidRegTeam_raw")) {
		lua_pushnumber(pLS, (long)0);
		return 1;
	}
	auto pCaptainResult = luabridge::Stack<CCharacter*>::get(pLS, 2);
	if (!pCaptainResult) { ToLogService("lua", "IsValidRegTeam_raw failed: unable to read captain userdata. team_id={}", teamID); PARAM_ERROR lua_pushnumber(pLS, (long)0); return 1; }
	CCharacter* pCaptain = *pCaptainResult;
	auto pMember1Result = luabridge::Stack<CCharacter*>::get(pLS, 3);
	if (!pMember1Result) { ToLogService("lua", "IsValidRegTeam_raw failed: unable to read member1 userdata. team_id={}", teamID); PARAM_ERROR lua_pushnumber(pLS, (long)0); return 1; }
	CCharacter* pMember1 = *pMember1Result;
	auto pMember2Result = luabridge::Stack<CCharacter*>::get(pLS, 4);
	if (!pMember2Result) { ToLogService("lua", "IsValidRegTeam_raw failed: unable to read member2 userdata. team_id={}", teamID); PARAM_ERROR lua_pushnumber(pLS, (long)0); return 1; }
	CCharacter* pMember2 = *pMember2Result;
	if (!pCaptain || !pMember1 || !pMember2) {
		ToLogService("lua", "IsValidRegTeam_raw failed: null team member userdata. team_id={}", teamID);
		lua_pushnumber(pLS, (long)0);
		return 1;
	}

	if (game_db.IsValidAmphitheaterTeam(teamID, pCaptain->GetID(), pMember1->GetID(), pMember2->GetID())) {
		ToLogService("lua", "IsValidRegTeam_raw succeeded. team_id={}, captain_id={}, member1_id={}, member2_id={}",
			teamID, pCaptain->GetID(), pMember1->GetID(), pMember2->GetID());
		lua_pushnumber(pLS, (long)1);
	}
	else {
		ToLogService("lua", "IsValidRegTeam_raw failed: amphitheater validation rejected. team_id={}, captain_id={}, member1_id={}, member2_id={}",
			teamID, pCaptain->GetID(), pMember1->GetID(), pMember2->GetID());
		lua_pushnumber(pLS, (long)0);
	}
	return 1;
}

// IsValidTeam has complex multi-return logic
int IsValidTeam_raw(lua_State* pLS) {
	auto pCChaResult = luabridge::Stack<CCharacter*>::get(pLS, 1);
	if (!pCChaResult) { ToLogService("lua", "IsValidTeam_raw failed: unable to read captain userdata."); PARAM_ERROR lua_pushnumber(pLS, (long)-4); return 1; }
	CCharacter* pCCha = *pCChaResult;
	CPlayer* pTeamPlayer = pCCha->GetPlayer();

	if (pTeamPlayer == NULL) {
		ToLogService("lua", "IsValidTeam_raw failed: captain has no player context. cha_id={}", pCCha->GetID());
		lua_pushnumber(pLS, (long)-4);
		return 1;
	}
	int masterID = pTeamPlayer->GetDBChaId();

	if (!pTeamPlayer->IsTeamLeader()) {
		ToLogService("lua", "IsValidTeam_raw failed: player is not team leader. master_id={}", masterID);
		lua_pushnumber(pLS, (long)-1);
		return 1;
	}

	if (pTeamPlayer->GetTeamMemberCnt() != 2) {
		ToLogService("lua", "IsValidTeam_raw failed: invalid team member count. master_id={}, member_count={}",
			masterID, pTeamPlayer->GetTeamMemberCnt());
		lua_pushnumber(pLS, (long)-2);
		return 1;
	}

	DWORD prenticeID1 = pTeamPlayer->GetTeamMemberDBID(0);
	DWORD prenticeID2 = pTeamPlayer->GetTeamMemberDBID(1);
	ToLogService("lua", "IsValidTeam_raw resolved team tuple. master_id={}, prentice1_id={}, prentice2_id={}",
		masterID, prenticeID1, prenticeID2);

	if (game_db.IsMasterRelation(masterID, prenticeID1) && game_db.IsMasterRelation(masterID, prenticeID2)) {
		ToLogService("lua", "IsValidTeam_raw succeeded: both team members satisfy master relation. master_id={}", masterID);
		lua_pushnumber(pLS, (long)1);
		return 1;
	}

	ToLogService("lua", "IsValidTeam_raw failed: team members do not satisfy master relation. master_id={}, prentice1_id={}, prentice2_id={}",
		masterID, prenticeID1, prenticeID2);
	lua_pushnumber(pLS, (long)-3);
	return 1;
}

int GetAmphitheaterSeason_raw(lua_State* pLS) {
	int season = -1;
	int round = -1;
	if (game_db.GetAmphitheaterSeasonAndRound(season, round)) {
		ToLogService("lua", "GetAmphitheaterSeason_raw succeeded. season={}, round={}", season, round);
		lua_pushnumber(pLS, (long)season);
		return 1;
	}
	else {
		ToLogService("lua", "GetAmphitheaterSeason_raw failed: season/round lookup rejected.");
		lua_pushnumber(pLS, (long)0);
		return 0;
	}
}

int GetAmphitheaterRound_raw(lua_State* pLS) {
	int season = -1;
	int round = -1;
	if (game_db.GetAmphitheaterSeasonAndRound(season, round)) {
		ToLogService("lua", "GetAmphitheaterRound_raw succeeded. season={}, round={}", season, round);
		lua_pushnumber(pLS, (long)round);
		return 1;
	}
	else {
		ToLogService("lua", "GetAmphitheaterRound_raw fallback: season/round lookup rejected, returning 0.");
		lua_pushnumber(pLS, (long)0);
		return 1;
	}
}

void AddAmphitheaterSeason(int season) {
	ToLogService("lua", "AddAmphitheaterSeason forwarding request. season={}", season);
	game_db.AddAmphitheaterSeason(season);
}

int DisuseAmphitheaterSeason(int season, int state, const std::string& winner) {
	if (game_db.DisuseAmphitheaterSeason(season, state, winner.c_str())) {
		ToLogService("lua", "DisuseAmphitheaterSeason succeeded. season={}, state={}, winner={}", season, state, winner);
		return 1;
	}
	ToLogService("lua", "DisuseAmphitheaterSeason failed: season state update rejected. season={}, state={}, winner={}", season, state, winner);
	return 0;
}

int UpdateAmphitheaterRound(int season, int round) {
	if (game_db.UpdateAmphitheaterRound(season, round)) {
		ToLogService("lua", "UpdateAmphitheaterRound succeeded. season={}, round={}", season, round);
		return 1;
	}
	ToLogService("lua", "UpdateAmphitheaterRound failed: round update rejected. season={}, round={}", season, round);
	return 0;
}

int GetAmphitheaterTeamCount_raw(lua_State* pLS) {
	int count = 0;
	if (game_db.GetAmphitheaterTeamCount(count)) {
		ToLogService("lua", "GetAmphitheaterTeamCount_raw succeeded. count={}", count);
		lua_pushnumber(pLS, (long)count);
		return 1;
	}
	ToLogService("lua", "GetAmphitheaterTeamCount_raw failed: team-count lookup rejected.");
	lua_pushnumber(pLS, (long)0);
	return 0;
}

int GetAmphitheaterNoUseTeamID_raw(lua_State* pLS) {
	int teamID = 0;
	if (game_db.GetAmphitheaterNoUseTeamID(teamID)) {
		ToLogService("lua", "GetAmphitheaterNoUseTeamID_raw succeeded. team_id={}", teamID);
		lua_pushnumber(pLS, (long)teamID);
		return 1;
	}
	ToLogService("lua", "GetAmphitheaterNoUseTeamID_raw fallback: unused team id lookup rejected, returning 0.");
	lua_pushnumber(pLS, (long)0);
	return 1;
}

// AmphitheaterTeamSignUP uses multiple userdata
int AmphitheaterTeamSignUP_raw(lua_State* pLS) {
	if (lua_gettop(pLS) != 4) {
		ToLogService("lua", "AmphitheaterTeamSignUP_raw failed: invalid parameter count. param_count={}", lua_gettop(pLS));
		return 0;
	}
	int teamID = 0;
	if (!LuaGetInt(pLS, 1, 1, INT_MAX, teamID, "AmphitheaterTeamSignUP_raw"))
		return 0;
	auto pCaptainResult = luabridge::Stack<CCharacter*>::get(pLS, 2);
	if (!pCaptainResult) { ToLogService("lua", "AmphitheaterTeamSignUP_raw failed: unable to read captain userdata. team_id={}", teamID); PARAM_ERROR return 0; }
	CCharacter* pCaptain = *pCaptainResult;
	auto pMember1Result = luabridge::Stack<CCharacter*>::get(pLS, 3);
	if (!pMember1Result) { ToLogService("lua", "AmphitheaterTeamSignUP_raw failed: unable to read member1 userdata. team_id={}", teamID); PARAM_ERROR return 0; }
	CCharacter* pMember1 = *pMember1Result;
	auto pMember2Result = luabridge::Stack<CCharacter*>::get(pLS, 4);
	if (!pMember2Result) { ToLogService("lua", "AmphitheaterTeamSignUP_raw failed: unable to read member2 userdata. team_id={}", teamID); PARAM_ERROR return 0; }
	CCharacter* pMember2 = *pMember2Result;
	if (!pCaptain || !pCaptain->GetPlayer() || !pMember1 || !pMember1->GetPlayer() || !pMember2 || !pMember2->GetPlayer()) {
		ToLogService("lua", "AmphitheaterTeamSignUP_raw failed: invalid member player context. team_id={}", teamID);
		return 0;
	}
	ToLogService("lua", "AmphitheaterTeamSignUP_raw submitting signup tuple. team_id={}, captain_dbid={}, member1_dbid={}, member2_dbid={}",
		teamID, pCaptain->GetPlayer()->GetDBChaId(), pMember1->GetPlayer()->GetDBChaId(), pMember2->GetPlayer()->GetDBChaId());

	if (game_db.AmphitheaterTeamSignUP(teamID, pCaptain->GetPlayer()->GetDBChaId(), pMember1->GetPlayer()->GetDBChaId(),
									   pMember2->GetPlayer()->GetDBChaId())) {
		ToLogService("lua", "AmphitheaterTeamSignUP_raw succeeded. team_id={}", teamID);
		return 1;
	}
	ToLogService("lua", "AmphitheaterTeamSignUP_raw failed: signup rejected. team_id={}", teamID);
	return 0;
}

int AmphitheaterTeamCancel(int teamID) {
	if (game_db.AmphitheaterTeamCancel(teamID)) {
		ToLogService("lua", "AmphitheaterTeamCancel succeeded. team_id={}", teamID);
		return 1;
	}
	ToLogService("lua", "AmphitheaterTeamCancel failed: cancel rejected. team_id={}", teamID);
	return 0;
}

int IsAmphitheaterLogin(CCharacter* pActor) {
	if (!pActor) {
		ToLogService("lua", "IsAmphitheaterLogin fallback: null actor treated as available login.");
		return 1;
	}
	if (game_db.IsAmphitheaterLogin(pActor->GetID())) {
		ToLogService("lua", "IsAmphitheaterLogin rejected: actor already registered. actor_id={}", pActor->GetID());
		return 0;
	}
	ToLogService("lua", "IsAmphitheaterLogin succeeded. actor_id={}", pActor->GetID());
	return 1;
}

int IsMapFull_raw(lua_State* pLS) {
	int PActorIDNum = -1;
	if (lua_gettop(pLS) != 1) return 0;
	int MapID = 0;
	if (!LuaGetInt(pLS, 1, 0, INT_MAX, MapID, "IsMapFull_raw"))
		return 0;
	const bool isFull = game_db.IsMapFull(MapID, PActorIDNum);
	if (PActorIDNum < 0) {
		ToLogService("lua", "IsMapFull_raw failed: map fullness lookup rejected. map_id={}", MapID);
		return 0;
	}
	if (!isFull) {
		ToLogService("lua", "IsMapFull_raw succeeded. map_id={}, actor_count={}", MapID, PActorIDNum);
		lua_pushnumber(pLS, PActorIDNum);
		return 1;
	}
	ToLogService("lua", "IsMapFull_raw rejected: map is full. map_id={}, actor_count={}", MapID, PActorIDNum);
	return 0;
}

int UpdateMapAfterEnter(CCharacter* Captain, int MapID) {
	if (!Captain) {
		ToLogService("lua", "UpdateMapAfterEnter failed: null captain. map_id={}", MapID);
		return 0;
	}
	int CaptainID = Captain->GetID();
	if (game_db.UpdateMapAfterEnter(CaptainID, MapID)) {
		ToLogService("lua", "UpdateMapAfterEnter succeeded. captain_id={}, map_id={}", CaptainID, MapID);
		return 1;
	}
	ToLogService("lua", "UpdateMapAfterEnter failed: DB update rejected. captain_id={}, map_id={}", CaptainID, MapID);
	return 0;
}

int UpdateMap(int Mapid) {
	if (game_db.UpdateMap(Mapid)) {
		ToLogService("lua", "UpdateMap succeeded. map_id={}", Mapid);
		return 1;
	}
	ToLogService("lua", "UpdateMap failed: map update rejected. map_id={}", Mapid);
	return 0;
}

int UpdateMapNum(int Teamid, int Mapid, int MapFlag) {
	if (game_db.UpdateMapNum(Teamid, Mapid, MapFlag)) {
		ToLogService("lua", "UpdateMapNum succeeded. team_id={}, map_id={}, map_flag={}", Teamid, Mapid, MapFlag);
		return 1;
	}
	ToLogService("lua", "UpdateMapNum failed: map-number update rejected. team_id={}, map_id={}, map_flag={}", Teamid, Mapid, MapFlag);
	return 0;
}

int GetMapFlag_raw(lua_State* pLS) {
	int Mapflag = 0;
	if (lua_gettop(pLS) != 1) return 0;
	int Teamid = 0;
	if (!LuaGetInt(pLS, 1, 0, INT_MAX, Teamid, "GetMapFlag_raw"))
		return 0;
	if (game_db.GetMapFlag(Teamid, Mapflag)) {
		if (Mapflag >= 2) {
			ToLogService("lua", "GetMapFlag_raw rejected: map flag unavailable. team_id={}, map_flag={}", Teamid, Mapflag);
			return 0;
		}
		ToLogService("lua", "GetMapFlag_raw succeeded. team_id={}, map_flag={}", Teamid, Mapflag);
		lua_pushnumber(pLS, Mapflag);
		return 1;
	}
	ToLogService("lua", "GetMapFlag_raw failed: map flag lookup rejected. team_id={}", Teamid);
	return 0;
}

int SetMaxBallotTeamRelive_raw(lua_State* pLS) {
	if (game_db.SetMaxBallotTeamRelive()) {
		ToLogService("lua", "SetMaxBallotTeamRelive_raw succeeded.");
		return 1;
	}
	ToLogService("lua", "SetMaxBallotTeamRelive_raw failed: relive reset rejected.");
	return 0;
}

int SetMatchResult(int Teamid1, int Teamid2, int Id1state, int Id2state) {
	if (game_db.SetMatchResult(Teamid1, Teamid2, Id1state, Id2state)) {
		ToLogService("lua", "SetMatchResult succeeded. team1_id={}, team2_id={}, team1_state={}, team2_state={}",
			Teamid1, Teamid2, Id1state, Id2state);
		return 1;
	}
	ToLogService("lua", "SetMatchResult failed: match result update rejected. team1_id={}, team2_id={}, team1_state={}, team2_state={}",
		Teamid1, Teamid2, Id1state, Id2state);
	return 0;
}

// GetCaptainByMapId returns 2 lightuserdata
int GetCaptainByMapId_raw(lua_State* pLS) {
	if (lua_gettop(pLS) != 1) {
		ToLogService("lua", "GetCaptainByMapId_raw failed: invalid parameter count. param_count={}", lua_gettop(pLS));
		return 0;
	}
	int Mapid = 0;
	if (!LuaGetInt(pLS, 1, 0, INT_MAX, Mapid, "GetCaptainByMapId_raw"))
		return 0;
	std::string Captainid1;
	std::string Captainid2;
	DWORD Capid1 = 0;
	DWORD Capid2 = 0;
	CCharacter* pCCha1 = NULL;
	CCharacter* pCCha2 = NULL;
	CPlayer* player1 = NULL;
	CPlayer* player2 = NULL;
	const char* nocaptain = "";
	if (game_db.GetCaptainByMapId(Mapid, Captainid1, Captainid2)) {
		if (strcmp(nocaptain, Captainid2.c_str()) == 0) {
			try { Capid1 = static_cast<DWORD>(std::stoi(Captainid1)); } catch (...) { Capid1 = 0; }
			Capid2 = 0;
		}
		else {
			try { Capid1 = static_cast<DWORD>(std::stoi(Captainid1)); } catch (...) { Capid1 = 0; }
			try { Capid2 = static_cast<DWORD>(std::stoi(Captainid2)); } catch (...) { Capid2 = 0; }
		}

		player1 = g_pGameApp->GetPlayerByDBID(Capid1);
		player2 = g_pGameApp->GetPlayerByDBID(Capid2);

		if (player2 == NULL) {
			if (player1 == NULL)
				return 0;
			pCCha1 = player1->GetMainCha();
			if (pCCha1 == NULL)
				return 0;
			ToLogService("lua", "GetCaptainByMapId_raw succeeded with single captain. map_id={}, captain1_dbid={}, captain2_dbid={}",
				Mapid, Capid1, Capid2);
		}
		else {
			if (player1 == NULL)
				return 0;
			pCCha1 = player1->GetMainCha();
			pCCha2 = player2->GetMainCha();
			if (pCCha1 == NULL || pCCha2 == NULL)
				return 0;
			ToLogService("lua", "GetCaptainByMapId_raw succeeded with dual captains. map_id={}, captain1_dbid={}, captain2_dbid={}",
				Mapid, Capid1, Capid2);
		}
		if (!HasLuaStack(pLS, 2, "GetCaptainByMapId_raw"))
			return 0;
		luabridge::push(pLS, static_cast<CCharacter*>(pCCha1));
		luabridge::push(pLS, static_cast<CCharacter*>(pCCha2));
		return 2;
	}
	ToLogService("lua", "GetCaptainByMapId_raw failed: captain lookup rejected. map_id={}", Mapid);
	return 0;
}

int UpdateAbsentTeamRelive_raw(lua_State* pLS) {
	if (game_db.UpdateAbsentTeamRelive()) {
		ToLogService("lua", "UpdateAbsentTeamRelive_raw succeeded.");
		return 1;
	}
	ToLogService("lua", "UpdateAbsentTeamRelive_raw failed: absent team relive update rejected.");
	return 0;
}

int UpdateWinnum(int teamid) {
	if (game_db.UpdateWinnum(teamid)) {
		ToLogService("lua", "UpdateWinnum succeeded. team_id={}", teamid);
		return 1;
	}
	ToLogService("lua", "UpdateWinnum failed: win counter update rejected. team_id={}", teamid);
	return 0;
}

int GetUniqueMaxWinnum_raw(lua_State* pLS) {
	int teamid = 0;
	if (game_db.GetUniqueMaxWinnum(teamid)) {
		ToLogService("lua", "GetUniqueMaxWinnum_raw succeeded. team_id={}", teamid);
		lua_pushnumber(pLS, teamid);
		return 1;
	}
	ToLogService("lua", "GetUniqueMaxWinnum_raw failed: max-win lookup rejected.");
	return 0;
}

int SetMatchnoState(int teamid) {
	if (game_db.SetMatchnoState(teamid)) {
		ToLogService("lua", "SetMatchnoState succeeded. team_id={}", teamid);
		return 1;
	}
	ToLogService("lua", "SetMatchnoState failed: match-number state update rejected. team_id={}", teamid);
	return 0;
}

int UpdateState_raw(lua_State* pLS) {
	if (game_db.UpdateState()) {
		ToLogService("lua", "UpdateState_raw succeeded.");
		return 1;
	}
	ToLogService("lua", "UpdateState_raw failed: state update rejected.");
	return 0;
}

int CloseReliveByState_raw(lua_State* pLS) {
	int statenum = 0;
	if (game_db.CloseReliveByState(statenum)) {
		ToLogService("lua", "CloseReliveByState_raw succeeded. state_num={}", statenum);
		lua_pushnumber(pLS, statenum);
		return 1;
	}
	ToLogService("lua", "CloseReliveByState_raw failed: relive-state close rejected.");
	return 0;
}

int CleanMapFlag(int teamid1, int teamid2) {
	if (game_db.CleanMapFlag(teamid1, teamid2)) {
		ToLogService("lua", "CleanMapFlag succeeded. team1_id={}, team2_id={}", teamid1, teamid2);
		return 1;
	}
	ToLogService("lua", "CleanMapFlag failed: cleanup rejected. team1_id={}, team2_id={}", teamid1, teamid2);
	return 0;
}

int GetStateByTeamid_raw(lua_State* pLS) {
	if (lua_gettop(pLS) != 1) return 0;
	int teamid = 0;
	if (!LuaGetInt(pLS, 1, 0, INT_MAX, teamid, "GetStateByTeamid_raw"))
		return 0;
	int state = 0;
	if (game_db.GetStateByTeamid(teamid, state)) {
		ToLogService("lua", "GetStateByTeamid_raw succeeded. team_id={}, state={}", teamid, state);
		lua_pushnumber(pLS, state);
		return 1;
	}
	ToLogService("lua", "GetStateByTeamid_raw failed: state lookup rejected. team_id={}", teamid);
	return 0;
}

void LookEnergy(CCharacter* pCCha) {
	if (!pCCha) {
		ToLogService("lua", "LookEnergy skipped: null character.");
		return;
	}
	ToLogService("lua", "LookEnergy syncing look energy. cha_id={}", pCCha->GetID());
	pCCha->SynLookEnergy();
}

// SetExpiration accepts seconds as a bounded number.
int SetExpiration_raw(lua_State* L) {
	int nParaNum = lua_gettop(L);
	if (nParaNum != 2) {
		ToLogService("lua", "SetExpiration_raw failed: invalid parameter count. param_count={}", nParaNum);
		lua_pushnumber(L, 0);
		return 1;
	}

	auto pSItemResult = luabridge::Stack<SItemGrid*>::get(L, 1);
	if (!pSItemResult) { ToLogService("lua", "SetExpiration_raw failed: unable to read item userdata."); PARAM_ERROR lua_pushnumber(L, 0); return 1; }
	SItemGrid* pSItem = *pSItemResult;
	if (!pSItem) {
		ToLogService("lua", "SetExpiration_raw failed: null item pointer.");
		lua_pushnumber(L, 0);
		return 1;
	}
	long long expirationValue = 0;
	if (!LuaGetInteger(L, 2, -1, kMaxExpirationSeconds, expirationValue, "SetExpiration_raw"))
	{
		lua_pushnumber(L, 0);
		return 1;
	}
	long expiration = static_cast<long>(expirationValue);
	if (expiration == -1 || expiration == 0) {
		ToLogService("lua", "SetExpiration_raw applying permanent expiration reset. item_id={}, db_id={}, raw_expiration={}",
			pSItem->sID, pSItem->dwDBID, expiration);
		pSItem->expiration = 0;
	}
	else {
		const time_t now = std::time(0);
		if (now == static_cast<time_t>(-1) || expiration > kMaxExpirationSeconds)
		{
			ToLogService("lua", "SetExpiration_raw failed: invalid current time or expiration range. raw_expiration={}", expiration);
			lua_pushnumber(L, 0);
			return 1;
		}
		ToLogService("lua", "SetExpiration_raw applying timed expiration. item_id={}, db_id={}, raw_expiration={}",
			pSItem->sID, pSItem->dwDBID, expiration);
		pSItem->expiration = now + expiration;
	}
	ToLogService("lua", "SetExpiration_raw completed. item_id={}, db_id={}, final_expiration={}",
		pSItem->sID, pSItem->dwDBID, pSItem->expiration);

	lua_pushnumber(L, 1);
	return 1;
}

void RegisterLuaGameLogic(lua_State* L) {
	std::optional<LuaExecutionGuard> luaGuard;
	if (!LuaExecutionGuard::IsActiveOnCurrentThread()) {
		luaGuard.emplace("RegisterLuaGameLogic");
		if (!luaGuard->Entered()) {
			return;
		}
	}
	if (!L) {
		ToLogService("lua", LogLevel::Error, "RegisterLuaGameLogic skipped because Lua state is null");
		return;
	}
	ToLogService("lua", "RegisterLuaGameLogic start.");
	lua_register(L, "GetSkillPos", GetSkillPos_raw);
	ToLogService("lua", "RegisterLuaGameLogic registered bootstrap raw function GetSkillPos.");
	ToLogService("lua", "RegisterLuaGameLogic starting LuaBridge registration block.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(SetChaAttr)
		LUABRIDGE_REGISTER_FUNC(CheckChaRole)
		LUABRIDGE_REGISTER_FUNC(SetRangeState)
		LUABRIDGE_REGISTER_FUNC(GetSkillLv)
		LUABRIDGE_REGISTER_FUNC(GetChaStateLv)
		LUABRIDGE_REGISTER_FUNC(GetObjDire)
		LUABRIDGE_REGISTER_FUNC(GetChaName)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered character attribute bridge subgroup.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(AddState)
		LUABRIDGE_REGISTER_FUNC(RemoveState)
		LUABRIDGE_REGISTER_FUNC(GetAreaStateLevel)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered character state bridge group.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(SkillMiss)
		LUABRIDGE_REGISTER_FUNC(SkillCrt)
		LUABRIDGE_REGISTER_FUNC(SkillUnable)
		LUABRIDGE_REGISTER_FUNC(UseItemFailed)
		LUABRIDGE_REGISTER_FUNC(BeatBack)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered combat outcome bridge group.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(IsInGymkhana)
		LUABRIDGE_REGISTER_FUNC(IsInPK)
		LUABRIDGE_REGISTER_FUNC(CheckBagItem)
		LUABRIDGE_REGISTER_FUNC(GetChaFreeBagGridNum)
		LUABRIDGE_REGISTER_FUNC(DelBagItem)
		LUABRIDGE_REGISTER_FUNC(DelBagItem2)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered bag and arena bridge group.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(GetChaMapName)
		LUABRIDGE_REGISTER_FUNC(GetChaMapCopyNO)
		LUABRIDGE_REGISTER_FUNC(GetChaMapCopy)
		LUABRIDGE_REGISTER_FUNC(GetMainCha)
		LUABRIDGE_REGISTER_FUNC(GetCtrlBoat)
		LUABRIDGE_REGISTER_FUNC(ChaIsBoat)
		LUABRIDGE_REGISTER_FUNC(GetChaItem)
		LUABRIDGE_REGISTER_FUNC(GetChaItem2)
		LUABRIDGE_REGISTER_FUNC(MoveToTemp)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered map, boat and item-access bridge group.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(GetItemFinalAttr)
		LUABRIDGE_REGISTER_FUNC(SetItemFinalAttr)
		LUABRIDGE_REGISTER_FUNC(AddItemFinalAttr)
		LUABRIDGE_REGISTER_FUNC(ResetItemFinalAttr)
		LUABRIDGE_REGISTER_FUNC(GetItemAttrRange)
		LUABRIDGE_REGISTER_FUNC(GetItemForgeParam)
		LUABRIDGE_REGISTER_FUNC(AddEquipEnergy)
		LUABRIDGE_REGISTER_FUNC(SetRelive)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered item attribute and relive bridge group.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(LuaPrint)
		LUABRIDGE_REGISTER_FUNC(Stop)
		LUABRIDGE_REGISTER_FUNC(Notice)
		LUABRIDGE_REGISTER_FUNC(GuildNotice)
		LUABRIDGE_REGISTER_FUNC(ChaNotice)
		LUABRIDGE_REGISTER_FUNC(MapChaLight)
		LUABRIDGE_REGISTER_FUNC(SetItemHost)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered notice and presentation bridge group.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(MapCanSavePos)
		LUABRIDGE_REGISTER_FUNC(MapCanPK)
		LUABRIDGE_REGISTER_FUNC(MapCanTeam)
		LUABRIDGE_REGISTER_FUNC(MapCopyNum)
		LUABRIDGE_REGISTER_FUNC(MapCopyStartType)
		LUABRIDGE_REGISTER_FUNC(MapType)
		LUABRIDGE_REGISTER_FUNC(SingleMapCopyPlyNum)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered map rules bridge group.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(SetMapEntryMapName)
		LUABRIDGE_REGISTER_FUNC(SetMapEntryEntiID)
		LUABRIDGE_REGISTER_FUNC(SetMapEntryEventName)
		LUABRIDGE_REGISTER_FUNC(CallMapEntry)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered map entry bridge subgroup.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(GetChaSideID)
		LUABRIDGE_REGISTER_FUNC(SetChaSideID)
		LUABRIDGE_REGISTER_FUNC(GetChaGuildID)
		LUABRIDGE_REGISTER_FUNC(GetChaTeamID)
		LUABRIDGE_REGISTER_FUNC(CheckChaPKState)
		LUABRIDGE_REGISTER_FUNC(GetChaPlayer)
		LUABRIDGE_REGISTER_FUNC(GetPlayerTeamID)
		LUABRIDGE_REGISTER_FUNC(GetPlayerID)
		LUABRIDGE_REGISTER_FUNC(GetGuildName)
		LUABRIDGE_REGISTER_FUNC(CloseMapEntry)
		LUABRIDGE_REGISTER_FUNC(SetChaMotto)
		LUABRIDGE_REGISTER_FUNC(IsChaInLand)
		LUABRIDGE_REGISTER_FUNC(SetTeamFightMapName)
		LUABRIDGE_REGISTER_FUNC(RepatriateDie)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered map entry and identity bridge group.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(GetMapCopyParam)
		LUABRIDGE_REGISTER_FUNC(GetMapCopyParam2)
		LUABRIDGE_REGISTER_FUNC(GetMapCopyID)
		LUABRIDGE_REGISTER_FUNC(GetMapCopyID2)
		LUABRIDGE_REGISTER_FUNC(GetMapEntryCopyObj)
		LUABRIDGE_REGISTER_FUNC(GetMapCopyPlayerNum)
		LUABRIDGE_REGISTER_FUNC(BeginGetMapCopyPlayerCha)
		LUABRIDGE_REGISTER_FUNC(GetMapCopyNextPlayerCha)
		LUABRIDGE_REGISTER_FUNC(GetChaMapType)
		LUABRIDGE_REGISTER_FUNC(SetChaKitbagChange)
		LUABRIDGE_REGISTER_FUNC(SynChaKitbag)
		LUABRIDGE_REGISTER_FUNC(MapCopyNotice)
		LUABRIDGE_REGISTER_FUNC(MapCopyNotice2)
		LUABRIDGE_REGISTER_FUNC(GetChaMapOpenScale)
		LUABRIDGE_REGISTER_FUNC(FinishSetMapEntryCopy)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered map copy bridge group.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(GetItemType)
		LUABRIDGE_REGISTER_FUNC(GetItemType2)
		LUABRIDGE_REGISTER_FUNC(GetItemLv)
		LUABRIDGE_REGISTER_FUNC(GetItemOriginalLv)
		LUABRIDGE_REGISTER_FUNC(SetItemLv)
		LUABRIDGE_REGISTER_FUNC(GetItemLv2)
		LUABRIDGE_REGISTER_FUNC(GetItemID)
		LUABRIDGE_REGISTER_FUNC(GetItemHoleNum)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered item metadata bridge subgroup.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(SetChaEquipValid)
		LUABRIDGE_REGISTER_FUNC(SetChaKbItemValid)
		LUABRIDGE_REGISTER_FUNC(SetChaKbItemValid2)
		LUABRIDGE_REGISTER_FUNC(AddKbCap)
		LUABRIDGE_REGISTER_FUNC(GetKbCap)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered item metadata and bag bridge group.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(IsInSameMap)
		LUABRIDGE_REGISTER_FUNC(IsInSameMapCopy)
		LUABRIDGE_REGISTER_FUNC(IsChaLiving)
		LUABRIDGE_REGISTER_FUNC(SetChaParam)
		LUABRIDGE_REGISTER_FUNC(GetChaParam)
		LUABRIDGE_REGISTER_FUNC(AddItemEffect)
		LUABRIDGE_REGISTER_FUNC(MapCanStall)
		LUABRIDGE_REGISTER_FUNC(MapCanGuild)
		LUABRIDGE_REGISTER_FUNC(KillMyMonster)
		LUABRIDGE_REGISTER_FUNC(KillMonsterInMapByName)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered map relation and monster bridge group.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(AddLotteryIssue)
		LUABRIDGE_REGISTER_FUNC(DisuseLotteryIssue)
		LUABRIDGE_REGISTER_FUNC(AddAmphitheaterSeason)
		LUABRIDGE_REGISTER_FUNC(DisuseAmphitheaterSeason)
		LUABRIDGE_REGISTER_FUNC(UpdateAmphitheaterRound)
		LUABRIDGE_REGISTER_FUNC(AmphitheaterTeamCancel)
		LUABRIDGE_REGISTER_FUNC(IsAmphitheaterLogin)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered lottery and amphitheater bridge group.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(UpdateMapAfterEnter)
		LUABRIDGE_REGISTER_FUNC(UpdateMap)
		LUABRIDGE_REGISTER_FUNC(UpdateMapNum)
		LUABRIDGE_REGISTER_FUNC(SetMatchResult)
		LUABRIDGE_REGISTER_FUNC(UpdateWinnum)
		LUABRIDGE_REGISTER_FUNC(SetMatchnoState)
		LUABRIDGE_REGISTER_FUNC(CleanMapFlag)
		;
	ToLogService("lua", "RegisterLuaGameLogic registered match and map state bridge subgroup.");

	luabridge::getGlobalNamespace(L)
		LUABRIDGE_REGISTER_FUNC(ScrollNotice)
		LUABRIDGE_REGISTER_FUNC(GMNotice)
		LUABRIDGE_REGISTER_FUNC(GetChaGuildPermission)
		LUABRIDGE_REGISTER_FUNC(GetItemStackSize)
		LUABRIDGE_REGISTER_FUNC(IsItemLocked)
		LUABRIDGE_REGISTER_FUNC(EquipItem)
		LUABRIDGE_REGISTER_FUNC(SynLook)
		LUABRIDGE_REGISTER_FUNC(EquipStringItem)
		LUABRIDGE_REGISTER_FUNC(IsAttributeEditable)
		LUABRIDGE_REGISTER_FUNC(SetAttributeEditable)
		LUABRIDGE_REGISTER_FUNC(GetChaFreeTempBagGridNum)
		LUABRIDGE_REGISTER_FUNC(GetIMP)
		LUABRIDGE_REGISTER_FUNC(LookEnergy)
		LUABRIDGE_REGISTER_FUNC(EndGuildBid)
		LUABRIDGE_REGISTER_FUNC(EndGuildChallenge);
	ToLogService("lua", "RegisterLuaGameLogic registered late map, guild and item bridge group.");

	// Raw lua_CFunction registrations (variable args / dynamic type checking / need lua_State*)
	ToLogService("lua", "RegisterLuaGameLogic starting raw lua_CFunction registration block.");
	lua_register(L, "GetChaAttr", GetChaAttr_raw);
	lua_register(L, "SetIMP", SetIMP_raw);
	lua_register(L, "SetSkillRange", SetSkillRange_raw);
	lua_register(L, "AddChaSkill", AddChaSkill_raw);
	ToLogService("lua", "RegisterLuaGameLogic registered raw attribute and skill subgroup.");
	lua_register(L, "SetItemFall", SetItemFall_raw);
	lua_register(L, "RemoveChaItem", RemoveChaItem_raw);
	ToLogService("lua", "RegisterLuaGameLogic registered raw attribute and item mutation group.");
	lua_register(L, "GetItemAttr", GetItemAttr_raw);
	lua_register(L, "SetItemAttr", SetItemAttr_raw);
	lua_register(L, "AddItemAttr", AddItemAttr_raw);
	lua_register(L, "SetItemForgeParam", SetItemForgeParam_raw);
	lua_register(L, "SetMapEntryTime", SetMapEntryTime_raw);
	lua_register(L, "GetMapEntryPosInfo", GetMapEntryPosInfo_raw);
	lua_register(L, "CloseMapCopy", CloseMapCopy_raw);
	lua_register(L, "GetChallengeGuildID", GetChallengeGuildID_raw);
	ToLogService("lua", "RegisterLuaGameLogic registered raw item/map entry/challenge group.");
	lua_register(L, "Lua", Lua_raw);
	lua_register(L, "LuaAll", LuaAll_raw);
	lua_register(L, "ReloadCal", ReloadCal_raw);
	lua_register(L, "GetLotteryIssue", GetLotteryIssue_raw);
	lua_register(L, "GetWinLotteryItemno", GetWinLotteryItemno_raw);
	lua_register(L, "CalWinLottery", CalWinLottery_raw);
	ToLogService("lua", "RegisterLuaGameLogic registered raw lua execution and lottery group.");
	lua_register(L, "IsValidRegTeam", IsValidRegTeam_raw);
	lua_register(L, "IsValidTeam", IsValidTeam_raw);
	lua_register(L, "GetAmphitheaterSeason", GetAmphitheaterSeason_raw);
	lua_register(L, "GetAmphitheaterRound", GetAmphitheaterRound_raw);
	lua_register(L, "GetAmphitheaterTeamCount", GetAmphitheaterTeamCount_raw);
	lua_register(L, "GetAmphitheaterNoUseTeamID", GetAmphitheaterNoUseTeamID_raw);
	lua_register(L, "AmphitheaterTeamSignUP", AmphitheaterTeamSignUP_raw);
	ToLogService("lua", "RegisterLuaGameLogic registered raw amphitheater validation group.");
	lua_register(L, "IsMapFull", IsMapFull_raw);
	lua_register(L, "GetMapFlag", GetMapFlag_raw);
	lua_register(L, "SetMaxBallotTeamRelive", SetMaxBallotTeamRelive_raw);
	lua_register(L, "GetCaptainByMapId", GetCaptainByMapId_raw);
	lua_register(L, "UpdateAbsentTeamRelive", UpdateAbsentTeamRelive_raw);
	ToLogService("lua", "RegisterLuaGameLogic registered raw map captain and relive subgroup.");
	lua_register(L, "GetUniqueMaxWinnum", GetUniqueMaxWinnum_raw);
	ToLogService("lua", "RegisterLuaGameLogic registered raw map and score group.");
	lua_register(L, "UpdateState", UpdateState_raw);
	lua_register(L, "CloseReliveByState", CloseReliveByState_raw);
	lua_register(L, "GetStateByTeamid", GetStateByTeamid_raw);
	lua_register(L, "SetExpiration", SetExpiration_raw);
	ToLogService("lua", "RegisterLuaGameLogic registered raw state and expiration group.");
	ToLogService("lua", "RegisterLuaGameLogic completed.");
}
