// CharScript.cpp Created by knight-gongjian 2004.12.13.
//---------------------------------------------------------
#include "stdafx.h"//add by alfred.shi 20080202
#include "CharScript.h"
#include "SubMap.h"
#include "GameAppNet.h"
#include "Character.h"
#include <assert.h>
#include "lua_gamectrl.h"
#include "Expand.h"
#include "LuaAPI.h"
#include "CharBoat.h"
#include "Guild.h"
#include "Auction.h"

using namespace std;


//---------------------------------------------------------
_DBC_USING
using namespace mission;

namespace
{
	constexpr int kMaxScriptMoney = 2000000000;
	constexpr int kMaxScriptExp = 2000000000;
	constexpr int kMaxScriptRate = 1000000;
	constexpr int kMaxUShortValue = 0xFFFF;
	constexpr int kMaxByteValue = 0xFF;
	constexpr long kMaxLongValue = 2147483647L;
	constexpr short kReorderTokenID = 3849;

	CCharacter* GetRequiredMainCha(CCharacter* pChar, const char* functionName)
	{
		if (!pChar)
		{
			ToLogService("lua", "{} failed: null character.", functionName);
			return nullptr;
		}

		CCharacter* pMainCha = pChar->GetPlyMainCha();
		if (!pMainCha && pChar->GetPlayer())
		{
			pMainCha = pChar->GetPlayer()->GetMainCha();
		}

		if (!pMainCha)
		{
			ToLogService("lua", "{} failed: main character context missing. cha_id={}", functionName, pChar->GetID());
			return nullptr;
		}

		return pMainCha;
	}

	CPlayer* GetRequiredPlayer(CCharacter* pChar, const char* functionName)
	{
		if (!pChar)
		{
			ToLogService("lua", "{} failed: null character.", functionName);
			return nullptr;
		}

		CPlayer* pPlayer = pChar->GetPlayer();
		if (!pPlayer)
		{
			ToLogService("lua", "{} failed: player context missing. cha_id={}", functionName, pChar->GetID());
			return nullptr;
		}

		return pPlayer;
	}

	bool ValidatePositiveRange(const char* functionName, const char* fieldName, int value, int maxValue)
	{
		if (value <= 0 || value > maxValue)
		{
			ToLogService("lua", "{} failed: invalid {}. value={}, max={}", functionName, fieldName, value, maxValue);
			return false;
		}

		return true;
	}

	bool ValidateNonNegativeRange(const char* functionName, const char* fieldName, int value, int maxValue)
	{
		if (value < 0 || value > maxValue)
		{
			ToLogService("lua", "{} failed: invalid {}. value={}, max={}", functionName, fieldName, value, maxValue);
			return false;
		}

		return true;
	}

	bool TryToUShort(const char* functionName, const char* fieldName, int value, USHORT& outValue, bool allowZero = false)
	{
		if ((allowZero ? value < 0 : value <= 0) || value > kMaxUShortValue)
		{
			ToLogService("lua", "{} failed: invalid {}. value={}", functionName, fieldName, value);
			return false;
		}

		outValue = static_cast<USHORT>(value);
		return true;
	}

	bool TryToByte(const char* functionName, const char* fieldName, int value, BYTE& outValue)
	{
		if (value < 0 || value > kMaxByteValue)
		{
			ToLogService("lua", "{} failed: invalid {}. value={}", functionName, fieldName, value);
			return false;
		}

		outValue = static_cast<BYTE>(value);
		return true;
	}

	bool ValidateItemArgs(const char* functionName, int itemID, int count, int type, USHORT& outItemID, USHORT& outCount, BYTE& outType)
	{
		if (!TryToUShort(functionName, "item_id", itemID, outItemID))
		{
			return false;
		}

		if (!GetItemRecordInfo(itemID))
		{
			ToLogService("lua", "{} failed: item record not found. item_id={}", functionName, itemID);
			return false;
		}

		if (!TryToUShort(functionName, "item_count", count, outCount))
		{
			return false;
		}

		if (!TryToByte(functionName, "item_type", type, outType))
		{
			return false;
		}

		return true;
	}

	mission::CNpc* GetOptionalNpcArg(lua_State* L, int index, const char* functionName)
	{
		if (lua_gettop(L) < index || lua_isnil(L, index))
		{
			return nullptr;
		}

		if (lua_isnumber(L, index) && lua_tonumber(L, index) == 0)
		{
			return nullptr;
		}

		if (!lua_isuserdata(L, index) && !lua_islightuserdata(L, index))
		{
			ToLogService("lua", "{} received non-NPC talker argument, using default source name. arg_type={}",
				functionName, lua_typename(L, lua_type(L, index)));
			return nullptr;
		}

		auto pTalkResult = luabridge::Stack<mission::CNpc*>::get(L, index);
		return pTalkResult ? *pTalkResult : nullptr;
	}
}

static void CopyCharScriptText(char* dest, size_t destSize, const char* src, const char* context)
{
	if (dest == nullptr || destSize == 0)
	{
		ToLogService("errors", LogLevel::Error, "char script text copy failed: invalid destination, context={}", context);
		return;
	}

	if (src == nullptr)
	{
		ToLogService("lua", "CopyCharScriptText fallback: null source, context={}", context);
	}

	const errno_t copyResult = strncpy_s(dest, destSize, src ? src : "", _TRUNCATE);
	if (copyResult == STRUNCATE)
	{
		ToLogService("errors", LogLevel::Warning, "char script text truncated, context={}", context);
		return;
	}

	if (copyResult != 0)
	{
		dest[0] = '\0';
		ToLogService("errors", LogLevel::Error, "char script text copy failed, context={}", context);
		return;
	}

	ToLogService("lua", "CopyCharScriptText completed. context={}, text_present={}", context, dest[0] == '\0' ? 0 : 1);
}

// Add by lark.li 20080310 begin
std::string GetResString(const std::string& pszID)
{
	if (pszID.empty())
	{
		ToLogService("lua", "GetResString requested with empty resource id.");
	}
	const char* text = const_cast<char*>(g_ResourceBundleManage.LoadResString(pszID.c_str()));
	const std::string result = std::string(text ? text : "");
	ToLogService("lua", "GetResString completed. resource_id={}, text_present={}", pszID, result.empty() ? 0 : 1);
	return result;
}
// End

int SetMap(const std::string& pszMap, int byID)
{
	if (pszMap.empty())
	{
		ToLogService("lua", "SetMap requested with empty map name. id={}", byID);
	}
	BOOL bRet = g_MapID.AddInfo(pszMap.c_str(), (BYTE)byID);
	ToLogService("lua", "SetMap completed. map={}, id={}, result={}", pszMap, byID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

void SetMapGuildWar(CMapRes* pCMap, int nGuildWar)
{
	if (!pCMap) {
		ToLogService("lua", "SetMapGuildWar failed: null map. guild_war={}", nGuildWar);
		return;
	}
	pCMap->SetGuildWar(nGuildWar > 0);
	ToLogService("lua", "SetMapGuildWar completed. map_name={}, guild_war={}", pCMap->GetName(), nGuildWar > 0 ? 1 : 0);
}

int AddTrigger(CCharacter* pChar, int wMissionID, int wTriggerID, int byType, int wParam1, int wParam2, int wParam3, int wParam4, int wParam5, int wParam6)
{
	if (!pChar) {
		ToLogService("lua", "AddTrigger failed: null character. mission_id={}, trigger_id={}, type={}", wMissionID, wTriggerID, byType);
		return LUA_FALSE;
	}
	ToLogService("lua", "AddTrigger requested. cha_id={}, mission_id={}, trigger_id={}, type={}, p1={}, p2={}, p3={}, p4={}, p5={}, p6={}",
		pChar->GetID(), wMissionID, wTriggerID, byType, wParam1, wParam2, wParam3, wParam4, wParam5, wParam6);

	TRIGGER_DATA Data;
	memset(&Data, 0, sizeof(TRIGGER_DATA));
	Data.wMissionID = (WORD)wMissionID;
	Data.wTriggerID = (WORD)wTriggerID;
	Data.byType     = (BYTE)byType;
	Data.wParam1    = (WORD)wParam1;
	Data.wParam2    = (WORD)wParam2;
	Data.wParam3    = (WORD)wParam3;
	Data.wParam4    = (WORD)wParam4;
	Data.wParam5    = (WORD)wParam5;
	Data.wParam6    = (WORD)wParam6;

	BOOL bRet = pChar->AddTrigger(Data);
	ToLogService("lua", "AddTrigger completed. cha_id={}, mission_id={}, trigger_id={}, type={}, result={}",
		pChar->GetID(), wMissionID, wTriggerID, byType, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int ClearTrigger(CCharacter* pChar, int wTriggerID)
{
	if (!pChar) {
		ToLogService("lua", "ClearTrigger failed: null character. trigger_id={}", wTriggerID);
		return LUA_FALSE;
	}
	ToLogService("lua", "ClearTrigger requested. cha_id={}, trigger_id={}", pChar->GetID(), wTriggerID);
	BOOL bRet = pChar->ClearTrigger((WORD)wTriggerID);
	ToLogService("lua", "ClearTrigger completed. cha_id={}, trigger_id={}, result={}", pChar->GetID(), wTriggerID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int DeleteTrigger(CCharacter* pChar, int wTriggerID)
{
	if (!pChar) {
		ToLogService("lua", "DeleteTrigger failed: null character. trigger_id={}", wTriggerID);
		return LUA_FALSE;
	}
	ToLogService("lua", "DeleteTrigger requested. cha_id={}, trigger_id={}", pChar->GetID(), wTriggerID);
	BOOL bRet = pChar->DeleteTrigger((WORD)wTriggerID);
	ToLogService("lua", "DeleteTrigger completed. cha_id={}, trigger_id={}, result={}", pChar->GetID(), wTriggerID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int AddMission(CCharacter* pChar, int wID, int wParam)
{
	if (!pChar) {
		ToLogService("lua", "AddMission failed: null character. mission_id={}, param={}", wID, wParam);
		return LUA_FALSE;
	}
	ToLogService("lua", "AddMission requested. cha_id={}, mission_id={}, param={}", pChar->GetID(), wID, wParam);
	BOOL bRet = pChar->AddRole((WORD)wID, (WORD)wParam);
	ToLogService("lua", "AddMission completed. cha_id={}, mission_id={}, param={}, result={}", pChar->GetID(), wID, wParam, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasMission(CCharacter* pChar, int wID)
{
	if (!pChar) {
		ToLogService("lua", "HasMission failed: null character. mission_id={}", wID);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasMission requested. cha_id={}, mission_id={}", pChar->GetID(), wID);
	BOOL bRet = pChar->HasRole((WORD)wID);
	ToLogService("lua", "HasMission completed. cha_id={}, mission_id={}, result={}", pChar->GetID(), wID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int ClearMission(CCharacter* pChar, int wID)
{
	if (!pChar) {
		ToLogService("lua", "ClearMission failed: null character. mission_id={}", wID);
		return LUA_FALSE;
	}
	ToLogService("lua", "ClearMission requested. cha_id={}, mission_id={}", pChar->GetID(), wID);
	BOOL bRet = pChar->ClearRole((WORD)wID);
	ToLogService("lua", "ClearMission completed. cha_id={}, mission_id={}, result={}", pChar->GetID(), wID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

std::tuple<int, int> GetMisScriptID(CCharacter* pChar, int wID)
{
	if (!pChar) {
		ToLogService("lua", "GetMisScriptID failed: null character. mission_id={}", wID);
		return std::make_tuple(LUA_FALSE, 0);
	}
	ToLogService("lua", "GetMisScriptID requested. cha_id={}, mission_id={}", pChar->GetID(), wID);
	WORD wScriptID;
	BOOL bRet = pChar->GetMisScriptID((WORD)wID, wScriptID);
	ToLogService("lua", "GetMisScriptID completed. cha_id={}, mission_id={}, script_id={}, result={}",
		pChar->GetID(), wID, (int)wScriptID, bRet ? 1 : 0);
	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)wScriptID);
}

int SetMissionComplete(CCharacter* pChar, int wID)
{
	if (!pChar) {
		ToLogService("lua", "SetMissionComplete failed: null character. mission_id={}", wID);
		return LUA_FALSE;
	}
	ToLogService("lua", "SetMissionComplete requested. cha_id={}, mission_id={}", pChar->GetID(), wID);
	BOOL bRet = pChar->SetMissionComplete((WORD)wID);
	ToLogService("lua", "SetMissionComplete completed. cha_id={}, mission_id={}, result={}", pChar->GetID(), wID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int SetMissionFailure(CCharacter* pChar, int wID)
{
	if (!pChar) {
		ToLogService("lua", "SetMissionFailure failed: null character. mission_id={}", wID);
		return LUA_FALSE;
	}
	ToLogService("lua", "SetMissionFailure requested. cha_id={}, mission_id={}", pChar->GetID(), wID);
	BOOL bRet = pChar->SetMissionFailure((WORD)wID);
	ToLogService("lua", "SetMissionFailure completed. cha_id={}, mission_id={}, result={}", pChar->GetID(), wID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasMissionFailure(CCharacter* pChar, int wID)
{
	if (!pChar) {
		ToLogService("lua", "HasMissionFailure failed: null character. mission_id={}", wID);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasMissionFailure requested. cha_id={}, mission_id={}", pChar->GetID(), wID);
	BOOL bRet = pChar->HasMissionFailure((WORD)wID);
	ToLogService("lua", "HasMissionFailure completed. cha_id={}, mission_id={}, result={}", pChar->GetID(), wID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasMisssionFailure(CCharacter* pChar, int wID)
{
	ToLogService("lua", "HasMisssionFailure alias invoked. mission_id={}", wID);
	return HasMissionFailure(pChar, wID);
}

int IsMissionFull(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "IsMissionFull failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "IsMissionFull requested. cha_id={}", pChar->GetID());
	BOOL bRet = pChar->IsRoleFull();
	ToLogService("lua", "IsMissionFull completed. cha_id={}, result={}", pChar->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int SetFlag(CCharacter* pChar, int wID, int wFlag)
{
	if (!pChar) {
		ToLogService("lua", "SetFlag failed: null character. mission_id={}, flag={}", wID, wFlag);
		return LUA_FALSE;
	}
	ToLogService("lua", "SetFlag requested. cha_id={}, mission_id={}, flag={}", pChar->GetID(), wID, wFlag);
	BOOL bRet = pChar->SetFlag((WORD)wID, (WORD)wFlag);
	ToLogService("lua", "SetFlag completed. cha_id={}, mission_id={}, flag={}, result={}", pChar->GetID(), wID, wFlag, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int ClearFlag(CCharacter* pChar, int wID, int wFlag)
{
	if (!pChar) {
		ToLogService("lua", "ClearFlag failed: null character. mission_id={}, flag={}", wID, wFlag);
		return LUA_FALSE;
	}
	ToLogService("lua", "ClearFlag requested. cha_id={}, mission_id={}, flag={}", pChar->GetID(), wID, wFlag);
	BOOL bRet = pChar->ClearFlag((WORD)wID, (WORD)wFlag);
	ToLogService("lua", "ClearFlag completed. cha_id={}, mission_id={}, flag={}, result={}", pChar->GetID(), wID, wFlag, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int IsFlag(CCharacter* pChar, int wID, int wFlag)
{
	if (!pChar) {
		ToLogService("lua", "IsFlag failed: null character. mission_id={}, flag={}", wID, wFlag);
		return LUA_FALSE;
	}
	ToLogService("lua", "IsFlag requested. cha_id={}, mission_id={}, flag={}", pChar->GetID(), wID, wFlag);
	BOOL bRet = pChar->IsFlag((WORD)wID, (WORD)wFlag);
	ToLogService("lua", "IsFlag completed. cha_id={}, mission_id={}, flag={}, result={}", pChar->GetID(), wID, wFlag, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int IsValidFlag(CCharacter* pChar, int wFlag)
{
	if (!pChar) {
		ToLogService("lua", "IsValidFlag failed: null character. flag={}", wFlag);
		return LUA_FALSE;
	}
	ToLogService("lua", "IsValidFlag requested. cha_id={}, flag={}", pChar->GetID(), wFlag);
	BOOL bRet = pChar->IsValidFlag((WORD)wFlag);
	ToLogService("lua", "IsValidFlag completed. cha_id={}, flag={}, result={}", pChar->GetID(), wFlag, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int SetRecord(CCharacter* pChar, int wRec)
{
	if (!pChar) {
		ToLogService("lua", "SetRecord failed: null character. record={}", wRec);
		return LUA_FALSE;
	}
	ToLogService("lua", "SetRecord requested. cha_id={}, record={}", pChar->GetID(), wRec);
	BOOL bRet = pChar->SetRecord((WORD)wRec);
	ToLogService("lua", "SetRecord completed. cha_id={}, record={}, result={}", pChar->GetID(), wRec, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int ClearRecord(CCharacter* pChar, int wRec)
{
	if (!pChar) {
		ToLogService("lua", "ClearRecord failed: null character. record={}", wRec);
		return LUA_FALSE;
	}
	ToLogService("lua", "ClearRecord requested. cha_id={}, record={}", pChar->GetID(), wRec);
	BOOL bRet = pChar->ClearRecord((WORD)wRec);
	ToLogService("lua", "ClearRecord completed. cha_id={}, record={}, result={}", pChar->GetID(), wRec, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int IsRecord(CCharacter* pChar, int wRec)
{
	if (!pChar) {
		ToLogService("lua", "IsRecord failed: null character. record={}", wRec);
		return LUA_FALSE;
	}
	ToLogService("lua", "IsRecord requested. cha_id={}, record={}", pChar->GetID(), wRec);
	BOOL bRet = pChar->IsRecord((WORD)wRec);
	ToLogService("lua", "IsRecord completed. cha_id={}, record={}, result={}", pChar->GetID(), wRec, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int IsValidRecord(CCharacter* pChar, int wRec)
{
	if (!pChar) {
		ToLogService("lua", "IsValidRecord failed: null character. record={}", wRec);
		return LUA_FALSE;
	}
	ToLogService("lua", "IsValidRecord requested. cha_id={}, record={}", pChar->GetID(), wRec);
	BOOL bRet = pChar->IsValidRecord((WORD)wRec);
	ToLogService("lua", "IsValidRecord completed. cha_id={}, record={}, result={}", pChar->GetID(), wRec, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int AddSkill(CCharacter* pChar, mission::CNpc* pTalk, int wSkillID, int byLevel)
{
	if (!pChar) {
		ToLogService("lua", "AddSkill failed: null character. skill_id={}, level={}", wSkillID, byLevel);
		return LUA_FALSE;
	}
	ToLogService("lua", "AddSkill requested. cha_id={}, skill_id={}, level={}, talker_present={}",
		pChar->GetID(), wSkillID, byLevel, pTalk ? 1 : 0);

	char szNpc[defENTITY_NAME_LEN];
	CopyCharScriptText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARSCRIPT_CPP_00001), "AddSkill.szNpc.default");
	if (pTalk)
	{
		CopyCharScriptText(szNpc, sizeof(szNpc), pTalk->GetName(), "AddSkill.szNpc.talker");
	}

	if (pChar->GetPlayer())
	{
		pChar = pChar->GetPlayer()->GetMainCha();
	}

	CCharacter* pMainCha = GetRequiredMainCha(pChar, "AddSkill");
	if (!pMainCha)
	{
		return LUA_FALSE;
	}

	if (!ValidatePositiveRange("AddSkill", "skill_id", wSkillID, kMaxUShortValue) ||
		!ValidatePositiveRange("AddSkill", "skill_level", byLevel, kMaxByteValue))
	{
		return LUA_FALSE;
	}

	if (!GetSkillRecordInfo((WORD)wSkillID))
	{
		ToLogService("lua", "AddSkill failed: skill record not found. cha_id={}, skill_id={}", pMainCha->GetID(), wSkillID);
		return LUA_FALSE;
	}

	BOOL bRet = pMainCha->LearnSkill((WORD)wSkillID, (BYTE)byLevel);

	if (bRet)
	{
		char szSkill[defSKILL_NAME_LEN];
		CopyCharScriptText(szSkill, sizeof(szSkill), RES_STRING(GM_CHARSCRIPT_CPP_00002), "AddSkill.szSkill.default");

		CSkillRecord* pSkill = GetSkillRecordInfo((WORD)wSkillID);
		if (pSkill)
		{
			CopyCharScriptText(szSkill, sizeof(szSkill), pSkill->szName.c_str(), "AddSkill.szSkill.record");
		}

		char szData[128];
		if (_snprintf_s(szData, sizeof(szData), _TRUNCATE, RES_STRING(GM_CHARSCRIPT_CPP_00003), szNpc, szSkill) < 0) szData[0] = '\0';
		pMainCha->SystemNotice(szData);
		ToLogService("trade", "[CHA_MIS] {} : {}", pMainCha->GetName(), szData);
	}

	ToLogService("lua", "AddSkill completed. cha_id={}, skill_id={}, level={}, result={}", pMainCha->GetID(), wSkillID, byLevel, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int AddSailExp(CCharacter* pChar, mission::CNpc* pTalk, int dwMinExp, int dwMaxExp)
{
	if (!pChar) {
		ToLogService("lua", "AddSailExp failed: null character. min_exp={}, max_exp={}", dwMinExp, dwMaxExp);
		return LUA_FALSE;
	}
	ToLogService("lua", "AddSailExp requested. cha_id={}, min_exp={}, max_exp={}, talker_present={}",
		pChar->GetID(), dwMinExp, dwMaxExp, pTalk ? 1 : 0);

	CCharacter* pMainCha = GetRequiredMainCha(pChar, "AddSailExp");
	if (!pMainCha ||
		!ValidateNonNegativeRange("AddSailExp", "min_exp", dwMinExp, kMaxScriptExp) ||
		!ValidateNonNegativeRange("AddSailExp", "max_exp", dwMaxExp, kMaxScriptExp))
	{
		return LUA_FALSE;
	}

	char szNpc[defENTITY_NAME_LEN];
	CopyCharScriptText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARSCRIPT_CPP_00001), "AddSailExp.szNpc.default");
	if (pTalk)
	{
		CopyCharScriptText(szNpc, sizeof(szNpc), pTalk->GetName(), "AddSailExp.szNpc.talker");
	}

	DWORD dwValue;
	if ((DWORD)dwMinExp >= (DWORD)dwMaxExp)
	{
		dwValue = (DWORD)dwMinExp;
	}
	else
	{
		dwValue = rand() % ((DWORD)dwMaxExp - (DWORD)dwMinExp) + (DWORD)dwMinExp;
	}

	pMainCha->AddAttr(ATTR_CSAILEXP, dwValue);
	char szData[128];
	if (_snprintf_s(szData, sizeof(szData), _TRUNCATE, RES_STRING(GM_CHARSCRIPT_CPP_00004), szNpc, dwValue) < 0) szData[0] = '\0';
	pMainCha->SystemNotice(szData);
	ToLogService("trade", "[CHA_MIS] {} : {}", pMainCha->GetName(), szData);
	ToLogService("lua", "AddSailExp completed. cha_id={}, min_exp={}, max_exp={}, applied_exp={}",
		pMainCha->GetID(), dwMinExp, dwMaxExp, (int)dwValue);

	return LUA_TRUE;
}

int AddLifeExp(CCharacter* pChar, mission::CNpc* pTalk, int dwMinExp, int dwMaxExp)
{
	if (!pChar) {
		ToLogService("lua", "AddLifeExp failed: null character. min_exp={}, max_exp={}", dwMinExp, dwMaxExp);
		return LUA_FALSE;
	}
	ToLogService("lua", "AddLifeExp requested. cha_id={}, min_exp={}, max_exp={}, talker_present={}",
		pChar->GetID(), dwMinExp, dwMaxExp, pTalk ? 1 : 0);

	CCharacter* pMainCha = GetRequiredMainCha(pChar, "AddLifeExp");
	if (!pMainCha ||
		!ValidateNonNegativeRange("AddLifeExp", "min_exp", dwMinExp, kMaxScriptExp) ||
		!ValidateNonNegativeRange("AddLifeExp", "max_exp", dwMaxExp, kMaxScriptExp))
	{
		return LUA_FALSE;
	}

	char szNpc[defENTITY_NAME_LEN];
	CopyCharScriptText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARSCRIPT_CPP_00001), "AddLifeExp.szNpc.default");
	if (pTalk)
	{
		CopyCharScriptText(szNpc, sizeof(szNpc), pTalk->GetName(), "AddLifeExp.szNpc.talker");
	}

	DWORD dwValue;
	if ((DWORD)dwMinExp >= (DWORD)dwMaxExp)
	{
		dwValue = (DWORD)dwMinExp;
	}
	else
	{
		dwValue = rand() % ((DWORD)dwMaxExp - (DWORD)dwMinExp) + (DWORD)dwMinExp;
	}

	pMainCha->AddAttr(ATTR_CLIFEEXP, dwValue);
	char szData[128];
	if (_snprintf_s(szData, sizeof(szData), _TRUNCATE, RES_STRING(GM_CHARSCRIPT_CPP_00005), szNpc, dwValue) < 0) szData[0] = '\0';
	pMainCha->SystemNotice(szData);
	ToLogService("trade", "[CHA_MIS] {} : {}", pMainCha->GetName(), szData);
	ToLogService("lua", "AddLifeExp completed. cha_id={}, min_exp={}, max_exp={}, applied_exp={}",
		pMainCha->GetID(), dwMinExp, dwMaxExp, (int)dwValue);

	return LUA_TRUE;
}

int AddExp(CCharacter* pChar, mission::CNpc* pTalk, int dwMinExp, int dwMaxExp)
{
	if (!pChar) {
		ToLogService("lua", "AddExp failed: null character. min_exp={}, max_exp={}", dwMinExp, dwMaxExp);
		return LUA_FALSE;
	}
	ToLogService("lua", "AddExp requested. cha_id={}, min_exp={}, max_exp={}, talker_present={}",
		pChar->GetID(), dwMinExp, dwMaxExp, pTalk ? 1 : 0);

	CCharacter* pMainCha = GetRequiredMainCha(pChar, "AddExp");
	if (!pMainCha ||
		!ValidateNonNegativeRange("AddExp", "min_exp", dwMinExp, kMaxScriptExp) ||
		!ValidateNonNegativeRange("AddExp", "max_exp", dwMaxExp, kMaxScriptExp))
	{
		return LUA_FALSE;
	}

	char szNpc[defENTITY_NAME_LEN];
	CopyCharScriptText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARSCRIPT_CPP_00001), "AddExp.szNpc.default");
	if (pTalk)
	{
		CopyCharScriptText(szNpc, sizeof(szNpc), pTalk->GetName(), "AddExp.szNpc.talker");
	}

	DWORD dwValue;
	if ((DWORD)dwMinExp >= (DWORD)dwMaxExp)
	{
		dwValue = (DWORD)dwMinExp;
	}
	else
	{
		dwValue = rand() % ((DWORD)dwMaxExp - (DWORD)dwMinExp) + (DWORD)dwMinExp;
	}

	BOOL bRet = pMainCha->AddExpAndNotic(dwValue);
	char szData[128];
	if (_snprintf_s(szData, sizeof(szData), _TRUNCATE, RES_STRING(GM_CHARSCRIPT_CPP_00006), szNpc, dwValue) < 0) szData[0] = '\0';
	pMainCha->SystemNotice(szData);
	ToLogService("trade", "[CHA_MIS] {} : {}", pMainCha->GetName(), szData);
	ToLogService("lua", "AddExp completed. cha_id={}, min_exp={}, max_exp={}, applied_exp={}, result={}",
		pMainCha->GetID(), dwMinExp, dwMaxExp, (int)dwValue, bRet ? 1 : 0);

	return LUA_TRUE;
}

int AddExpAndType(CCharacter* pChar, mission::CNpc* pTalk, int byType, int dwMinExp, int dwMaxExp)
{
	if (!pChar) {
		ToLogService("lua", "AddExpAndType failed: null character. type={}, min_exp={}, max_exp={}", byType, dwMinExp, dwMaxExp);
		return LUA_FALSE;
	}
	ToLogService("lua", "AddExpAndType requested. cha_id={}, type={}, min_exp={}, max_exp={}, talker_present={}",
		pChar->GetID(), byType, dwMinExp, dwMaxExp, pTalk ? 1 : 0);

	CCharacter* pMainCha = GetRequiredMainCha(pChar, "AddExpAndType");
	BYTE byExpType = 0;
	if (!pMainCha ||
		!TryToByte("AddExpAndType", "exp_type", byType, byExpType) ||
		!ValidateNonNegativeRange("AddExpAndType", "min_exp", dwMinExp, kMaxScriptExp) ||
		!ValidateNonNegativeRange("AddExpAndType", "max_exp", dwMaxExp, kMaxScriptExp))
	{
		return LUA_FALSE;
	}

	char szNpc[defENTITY_NAME_LEN];
	CopyCharScriptText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARSCRIPT_CPP_00001), "AddExpAndType.szNpc.default");
	if (pTalk)
	{
		CopyCharScriptText(szNpc, sizeof(szNpc), pTalk->GetName(), "AddExpAndType.szNpc.talker");
	}

	DWORD dwValue;
	if ((DWORD)dwMinExp >= (DWORD)dwMaxExp)
	{
		dwValue = (DWORD)dwMinExp;
	}
	else
	{
		dwValue = rand() % ((DWORD)dwMaxExp - (DWORD)dwMinExp) + (DWORD)dwMinExp;
	}

	BOOL bRet;
	if (byExpType == mission::MIS_EXP_NOMAL)
	{
		bRet = pMainCha->AddExpAndNotic(dwValue);
		char szData[128];
		if (_snprintf_s(szData, sizeof(szData), _TRUNCATE, RES_STRING(GM_CHARSCRIPT_CPP_00006), szNpc, dwValue) < 0) szData[0] = '\0';
		pMainCha->SystemNotice(szData);
		ToLogService("trade", "[CHA_MIS] {} : {}", pMainCha->GetName(), szData);
	}
	else if (byExpType == MIS_EXP_SAIL)
	{
		bRet = pMainCha->AddAttr(ATTR_CSAILEXP, dwValue);
		char szData[128];
		if (_snprintf_s(szData, sizeof(szData), _TRUNCATE, RES_STRING(GM_CHARSCRIPT_CPP_00004), szNpc, dwValue) < 0) szData[0] = '\0';
		pMainCha->SystemNotice(szData);
		ToLogService("trade", "[CHA_MIS] {} : {}", pMainCha->GetName(), szData);
	}
	else if (byExpType == MIS_EXP_LIFE)
	{
		bRet = pMainCha->AddAttr(ATTR_CLIFEEXP, dwValue);
		char szData[128];
		if (_snprintf_s(szData, sizeof(szData), _TRUNCATE, RES_STRING(GM_CHARSCRIPT_CPP_00005), szNpc, dwValue) < 0) szData[0] = '\0';
		pMainCha->SystemNotice(szData);
		ToLogService("trade", "[CHA_MIS] {} : {}", pMainCha->GetName(), szData);
	}
	else
	{
		pMainCha->SystemNotice(RES_STRING(GM_CHARSCRIPT_CPP_00007), szNpc, byExpType, dwValue);
		bRet = FALSE;
	}

	ToLogService("lua", "AddExpAndType completed. cha_id={}, type={}, min_exp={}, max_exp={}, applied_exp={}, result={}",
		pMainCha->GetID(), byType, dwMinExp, dwMaxExp, (int)dwValue, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int AddMoney(CCharacter* pChar, mission::CNpc* pTalk, int dwMoney)
{
	if (!pChar) {
		ToLogService("lua", "AddMoney failed: null character. money={}", dwMoney);
		return LUA_FALSE;
	}
	ToLogService("lua", "AddMoney requested. cha_id={}, money={}, talker_present={}",
		pChar->GetID(), dwMoney, pTalk ? 1 : 0);

	CCharacter* pMainCha = GetRequiredMainCha(pChar, "AddMoney");
	if (!pMainCha || !ValidatePositiveRange("AddMoney", "money", dwMoney, kMaxScriptMoney))
	{
		return LUA_FALSE;
	}

	char szNpc[defENTITY_NAME_LEN];
	CopyCharScriptText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARSCRIPT_CPP_00001), "AddMoney.szNpc.default");
	if (pTalk)
	{
		CopyCharScriptText(szNpc, sizeof(szNpc), pTalk->GetName(), "AddMoney.szNpc.talker");
	}

	pMainCha->AddMoney(szNpc, (DWORD)dwMoney);
	char szData[128];
	if (_snprintf_s(szData, sizeof(szData), _TRUNCATE, RES_STRING(GM_CHARSCRIPT_CPP_00008), szNpc, (DWORD)dwMoney) < 0) szData[0] = '\0';
	ToLogService("trade", "[CHA_MIS] {} : {}", pMainCha->GetName(), szData);
	ToLogService("lua", "AddMoney completed. cha_id={}, money={}, npc_name={}", pMainCha->GetID(), dwMoney, szNpc);

	return LUA_TRUE;
}

int TakeMoney(CCharacter* pChar, mission::CNpc* pTalk, int dwMoney)
{
	if (!pChar) {
		ToLogService("lua", "TakeMoney failed: null character. money={}", dwMoney);
		return LUA_FALSE;
	}
	ToLogService("lua", "TakeMoney requested. cha_id={}, money={}, talker_present={}",
		pChar->GetID(), dwMoney, pTalk ? 1 : 0);

	CCharacter* pMainCha = GetRequiredMainCha(pChar, "TakeMoney");
	if (!pMainCha || !ValidatePositiveRange("TakeMoney", "money", dwMoney, kMaxScriptMoney))
	{
		return LUA_FALSE;
	}

	char szNpc[defENTITY_NAME_LEN];
	CopyCharScriptText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARSCRIPT_CPP_00001), "TakeMoney.szNpc.default");
	if (pTalk)
	{
		CopyCharScriptText(szNpc, sizeof(szNpc), pTalk->GetName(), "TakeMoney.szNpc.talker");
	}

	BOOL bRet = pMainCha->TakeMoney(szNpc, (DWORD)dwMoney);
	char szData[128];
	if (_snprintf_s(szData, sizeof(szData), _TRUNCATE, RES_STRING(GM_CHARSCRIPT_CPP_00009), szNpc, (DWORD)dwMoney) < 0) szData[0] = '\0';
	ToLogService("trade", "[CHA_MIS] {} : {}", pMainCha->GetName(), szData);
	ToLogService("lua", "TakeMoney completed. cha_id={}, money={}, npc_name={}, result={}", pMainCha->GetID(), dwMoney, szNpc, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasMoney(CCharacter* pChar, int dwMoney)
{
	if (!pChar) {
		ToLogService("lua", "HasMoney failed: null character. money={}", dwMoney);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasMoney requested. cha_id={}, money={}", pChar->GetID(), dwMoney);
	CCharacter* pMainCha = GetRequiredMainCha(pChar, "HasMoney");
	if (!pMainCha || !ValidatePositiveRange("HasMoney", "money", dwMoney, kMaxScriptMoney))
	{
		return LUA_FALSE;
	}

	BOOL bRet = pMainCha->HasMoney((DWORD)dwMoney);
	ToLogService("lua", "HasMoney completed. cha_id={}, money={}, result={}", pMainCha->GetID(), dwMoney, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasCancelMissionMoney(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "HasCancelMissionMoney failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "HasCancelMissionMoney requested. cha_id={}, level={}",
		pChar->GetID(), (int)pChar->getAttr(ATTR_LV));
	CCharacter* pMainCha = GetRequiredMainCha(pChar, "HasCancelMissionMoney");
	if (!pMainCha)
	{
		return LUA_FALSE;
	}
	long level = (long)pChar->getAttr(ATTR_LV);
	if (level < 0 || level > 46340)
	{
		ToLogService("lua", "HasCancelMissionMoney failed: invalid level. cha_id={}, level={}", pChar->GetID(), level);
		return LUA_FALSE;
	}
	DWORD dwMoney = (DWORD)(level * level + 100);
	BOOL bRet = pMainCha->HasMoney(dwMoney);
	ToLogService("lua", "HasCancelMissionMoney completed. cha_id={}, required_money={}, result={}",
		pMainCha->GetID(), (int)dwMoney, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int TakeCancelMissionMoney(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar) {
		ToLogService("lua", "TakeCancelMissionMoney failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "TakeCancelMissionMoney requested. cha_id={}, level={}, talker_present={}",
		pChar->GetID(), (int)pChar->getAttr(ATTR_LV), pTalk ? 1 : 0);

	CCharacter* pMainCha = GetRequiredMainCha(pChar, "TakeCancelMissionMoney");
	if (!pMainCha)
	{
		return LUA_FALSE;
	}

	char szNpc[defENTITY_NAME_LEN];
	CopyCharScriptText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARSCRIPT_CPP_00001), "TakeCancelMissionMoney.szNpc.default");
	if (pTalk)
	{
		CopyCharScriptText(szNpc, sizeof(szNpc), pTalk->GetName(), "TakeCancelMissionMoney.szNpc.talker");
	}

	long level = (long)pChar->getAttr(ATTR_LV);
	if (level < 0 || level > 46340)
	{
		ToLogService("lua", "TakeCancelMissionMoney failed: invalid level. cha_id={}, level={}", pChar->GetID(), level);
		return LUA_FALSE;
	}
	DWORD dwMoney = (DWORD)(level * level + 100);
	BOOL bRet = pMainCha->TakeMoney(szNpc, dwMoney);
	ToLogService("lua", "TakeCancelMissionMoney completed. cha_id={}, required_money={}, npc_name={}, result={}",
		pMainCha->GetID(), (int)dwMoney, szNpc, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int CheckFusionItem(SItemGrid* pItem1, SItemGrid* pItem2)
{
	if (!pItem1 || !pItem2) {
		ToLogService("lua", "CheckFusionItem failed: invalid item context. left_present={}, right_present={}",
			pItem1 ? 1 : 0, pItem2 ? 1 : 0);
		return LUA_FALSE;
	}
	ToLogService("lua", "CheckFusionItem requested. left_item_id={}, right_item_id={}", (int)pItem1->sID, (int)pItem2->sID);
	BOOL bRet = pItem1->FusionCheck(*pItem2) ? TRUE : FALSE;
	ToLogService("lua", "CheckFusionItem completed. left_item_id={}, right_item_id={}, result={}",
		(int)pItem1->sID, (int)pItem2->sID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

//Add by sunny.sun 20080529
//Begin
int GetTicketIssue(SItemGrid* pItem)
{
	if (!pItem) {
		ToLogService("lua", "GetTicketIssue failed: null item.");
		return 0;
	}
	ToLogService("lua", "GetTicketIssue requested. item_id={}", (int)pItem->sID);
	int issue = pItem->sInstAttr[0][1] % 1000;
	ToLogService("lua", "GetTicketIssue completed. item_id={}, issue={}", (int)pItem->sID, issue);
	return issue;
}

// GetTicketItemno uses pushstring with variable logic -- keep as raw
int GetTicketItemno_raw(lua_State* L)
{
	BOOL bValid = (lua_gettop(L) == 2 && lua_islightuserdata(L, 1) && lua_isnumber(L, 2));
	if (!bValid)
	{
		ToLogService("lua", "GetTicketItemno_raw failed: invalid lua signature. arg_count={}", lua_gettop(L));
		E_LUAPARAM;
		return 0;
	}

	auto pItem1Result = luabridge::Stack<SItemGrid*>::get(L, 1);
	if (!pItem1Result) {
		ToLogService("lua", "GetTicketItemno_raw failed: item userdata extraction failed.");
		PARAM_ERROR
		return 0;
	}
	SItemGrid* pItem1 = *pItem1Result;
	int index = (int)lua_tonumber(L, 2);

	if (floor((float)pItem1->sInstAttr[0][1] / 1000) > 0)
	{
		if (index >= 0 && index < 7)
		{
			short c1 = (short)floor((float)pItem1->sInstAttr[2][1] / 100);
			short c2 = pItem1->sInstAttr[2][1] % 100;

			short c3 = (short)floor((float)pItem1->sInstAttr[3][1] / 100);
			short c4 = pItem1->sInstAttr[3][1] % 100;

			short c5 = (short)floor((float)pItem1->sInstAttr[4][1] / 100);
			short c6 = pItem1->sInstAttr[4][1] % 100;

			char buffer[7];
			if (_snprintf_s(buffer, sizeof(buffer), _TRUNCATE, "%c%c%c%c%c%c", c1, c2, c3, c4, c5, c6) < 0) buffer[0] = '\0';
			string Ticketno = buffer;

			if (index == 0)
			{
				lua_pushstring(L, Ticketno.c_str());
				ToLogService("lua", "GetTicketItemno_raw completed. item_id={}, issue={}, index={}, ticket_no={}, result_mode=full",
					(int)pItem1->sID, (int)(pItem1->sInstAttr[0][1] % 1000), index, Ticketno);
			}
			else
			{
				lua_pushstring(L, Ticketno.substr(index - 1, 1).c_str());
				ToLogService("lua", "GetTicketItemno_raw completed. item_id={}, issue={}, index={}, result_mode=digit",
					(int)pItem1->sID, (int)(pItem1->sInstAttr[0][1] % 1000), index);
			}
		}
		else
		{
			ToLogService("lua", "GetTicketItemno_raw failed: index out of range. item_id={}, index={}", (int)pItem1->sID, index);
		}
		return 1;
	}
	else
	{
		ToLogService("lua", "GetTicketItemno_raw failed: ticket issue marker missing. item_id={}", (int)pItem1->sID);
		return 0;
	}
}

SItemGrid* GetSItemGrid(CCharacter* pChar, int index)
{
	if (!pChar) {
		ToLogService("lua", "GetSItemGrid failed: null character. index={}", index);
		return nullptr;
	}
	SItemGrid* pItem = pChar->m_CKitbag.GetGridContByID(index);
	ToLogService("lua", "GetSItemGrid completed. cha_id={}, index={}, item_present={}", pChar->GetID(), index, pItem ? 1 : 0);
	return pItem;
}
//End

int FusionItem(SItemGrid* pItem1, SItemGrid* pItem2)
{
	if (!pItem1 || !pItem2) {
		ToLogService("lua", "FusionItem failed: invalid item context. left_present={}, right_present={}",
			pItem1 ? 1 : 0, pItem2 ? 1 : 0);
		return LUA_FALSE;
	}
	ToLogService("lua", "FusionItem requested. left_item_id={}, right_item_id={}", (int)pItem1->sID, (int)pItem2->sID);

	CItemRecord* pItem = GetItemRecordInfo(pItem2->sID);
	if (!CItemRecord::IsVaildFusionID(pItem))
	{
		ToLogService("lua", "FusionItem failed: invalid fusion item. left_item_id={}, right_item_id={}",
			(int)pItem1->sID, (int)pItem2->sID);
		return LUA_FALSE;
	}

	pItem1->lDBParam = pItem2->lDBParam;
	pItem1->CopyInstAttr(*pItem2);

	pItem1->SetItemLevel(10);
	ToLogService("lua", "FusionItem completed. left_item_id={}, right_item_id={}, fusion_valid={}, result_level={}",
		(int)pItem1->sID, (int)pItem2->sID, CItemRecord::IsVaildFusionID(pItem) ? 1 : 0, 10);

	return LUA_TRUE;
}

std::tuple<int, int> MakeItem(CCharacter* pChar, int sItemID, int sCount, int byType)
{
	if (!pChar) {
		ToLogService("lua", "MakeItem failed: null character. item_id={}, item_count={}, type={}", sItemID, sCount, byType);
		return std::make_tuple(LUA_FALSE, 0);
	}
	ToLogService("lua", "MakeItem requested. cha_id={}, item_id={}, item_count={}, type={}",
		pChar->GetID(), sItemID, sCount, byType);

	CCharacter* pMainCha = GetRequiredMainCha(pChar, "MakeItem");
	USHORT itemID = 0;
	USHORT itemCount = 0;
	BYTE itemType = 0;
	if (!pMainCha || !ValidateItemArgs("MakeItem", sItemID, sCount, byType, itemID, itemCount, itemType))
	{
		return std::make_tuple(LUA_FALSE, 0);
	}

	USHORT sItemPos = 0;
	BOOL bRet = pMainCha->MakeItem(itemID, itemCount, sItemPos, itemType);
	ToLogService("lua", "MakeItem completed. cha_id={}, item_id={}, item_count={}, type={}, item_pos={}, result={}",
		pMainCha->GetID(), sItemID, sCount, byType, (int)sItemPos, bRet ? 1 : 0);
	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)sItemPos);
}

int MakeItem_raw(lua_State* L)
{
	BOOL bValid = lua_gettop(L) == 4 &&
		lua_isnumber(L, 2) &&
		lua_isnumber(L, 3) &&
		lua_isnumber(L, 4);
	if (!bValid)
	{
		E_LUAPARAM;
		lua_pushnumber(L, LUA_FALSE);
		lua_pushnumber(L, 0);
		return 2;
	}

	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult)
	{
		PARAM_ERROR
		lua_pushnumber(L, LUA_FALSE);
		lua_pushnumber(L, 0);
		return 2;
	}

	CCharacter* pChar = *pCharResult;
	const int sItemID = static_cast<int>(lua_tonumber(L, 2));
	const int sCount = static_cast<int>(lua_tonumber(L, 3));
	const int byType = static_cast<int>(lua_tonumber(L, 4));
	if (!pChar)
	{
		ToLogService("lua", "MakeItem failed: null character. item_id={}, item_count={}, type={}", sItemID, sCount, byType);
		lua_pushnumber(L, LUA_FALSE);
		lua_pushnumber(L, 0);
		return 2;
	}
	ToLogService("lua", "MakeItem requested. cha_id={}, item_id={}, item_count={}, type={}",
		pChar->GetID(), sItemID, sCount, byType);

	CCharacter* pMainCha = GetRequiredMainCha(pChar, "MakeItem");
	USHORT itemID = 0;
	USHORT itemCount = 0;
	BYTE itemType = 0;
	if (!pMainCha || !ValidateItemArgs("MakeItem", sItemID, sCount, byType, itemID, itemCount, itemType))
	{
		lua_pushnumber(L, LUA_FALSE);
		lua_pushnumber(L, 0);
		return 2;
	}

	USHORT sItemPos = 0;
	BOOL bRet = pMainCha->MakeItem(itemID, itemCount, sItemPos, itemType);
	ToLogService("lua", "MakeItem completed. cha_id={}, item_id={}, item_count={}, type={}, item_pos={}, result={}",
		pMainCha->GetID(), sItemID, sCount, byType, (int)sItemPos, bRet ? 1 : 0);
	lua_pushnumber(L, bRet ? LUA_TRUE : LUA_FALSE);
	lua_pushnumber(L, (int)sItemPos);
	return 2;
}

// GiveItem has variable args (5-7) -- keep as raw
int GiveItem_raw(lua_State* L)
{
	BOOL bValid = ((lua_gettop(L) >= 5 && lua_gettop(L) <= 7) &&
		lua_isnumber(L, 3) && lua_isnumber(L, 4) && lua_isnumber(L, 5));
	if (!bValid)
	{
		E_LUAPARAM;
		return 0;
	}

	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult) { PARAM_ERROR return 0; }
	CCharacter* pChar = *pCharResult;
	CCharacter* pMainCha = GetRequiredMainCha(pChar, "GiveItem_raw");
	if (!pMainCha)
	{
		return 0;
	}

	char szNpc[defENTITY_NAME_LEN];
	CopyCharScriptText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARSCRIPT_CPP_00001), "GiveItem_raw.szNpc.default");
	mission::CNpc* pTalk = GetOptionalNpcArg(L, 2, "GiveItem_raw");
	if (pTalk)
	{
		CopyCharScriptText(szNpc, sizeof(szNpc), pTalk->GetName(), "GiveItem_raw.szNpc.talker");
	}

	USHORT sItemID = 0;
	USHORT sCount = 0;
	BYTE byType = 0;
	if (!ValidateItemArgs("GiveItem_raw", (int)lua_tonumber(L, 3), (int)lua_tonumber(L, 4), (int)lua_tonumber(L, 5), sItemID, sCount, byType))
	{
		lua_pushnumber(L, LUA_FALSE);
		return 1;
	}
	ToLogService("lua", "GiveItem_raw requested. cha_id={}, item_id={}, item_count={}, type={}, arg_count={}",
		pMainCha->GetID(), (int)sItemID, (int)sCount, (int)byType, lua_gettop(L));
	BOOL isTradable = 1;
	LONG expiration = 0;

	if (lua_gettop(L) >= 6 && lua_isnumber(L, 6)) {
		isTradable = static_cast<BOOL>(lua_tonumber(L, 6));
	}
	if (lua_gettop(L) == 7 && lua_isnumber(L, 7)) {
		const double expirationArg = lua_tonumber(L, 7);
		if (expirationArg < 0 || expirationArg > kMaxScriptExp)
		{
			ToLogService("lua", "GiveItem_raw failed: invalid expiration. cha_id={}, expiration_seconds={}",
				pMainCha->GetID(), expirationArg);
			lua_pushnumber(L, LUA_FALSE);
			return 1;
		}
		const LONG expirationSeconds = static_cast<LONG>(expirationArg);
		const LONG now = static_cast<LONG>(std::time(0));
		if (now > kMaxLongValue - expirationSeconds)
		{
			ToLogService("lua", "GiveItem_raw failed: invalid expiration. cha_id={}, expiration_seconds={}",
				pMainCha->GetID(), expirationSeconds);
			lua_pushnumber(L, LUA_FALSE);
			return 1;
		}
		expiration = now + expirationSeconds;
	}

	BOOL bRet = pMainCha->AddItem(sItemID, sCount, szNpc, byType, '\a', isTradable, expiration);
	ToLogService("lua", "GiveItem_raw completed. cha_id={}, item_id={}, item_count={}, type={}, tradable={}, expiration={}, npc_name={}, result={}",
		pMainCha->GetID(), (int)sItemID, (int)sCount, (int)byType, isTradable ? 1 : 0, expiration, szNpc, bRet ? 1 : 0);
	lua_pushnumber(L, (bRet) ? LUA_TRUE : LUA_FALSE);

	return 1;
}

int GiveItemX(CCharacter* pChar, mission::CNpc* pTalk, int sItemID, int sCount, int byType)
{
	if (!pChar) {
		ToLogService("lua", "GiveItemX failed: null character. item_id={}, item_count={}, type={}", sItemID, sCount, byType);
		return LUA_FALSE;
	}
	ToLogService("lua", "GiveItemX requested. cha_id={}, item_id={}, item_count={}, type={}, talker_present={}",
		pChar->GetID(), sItemID, sCount, byType, pTalk ? 1 : 0);

	CCharacter* pMainCha = GetRequiredMainCha(pChar, "GiveItemX");
	USHORT itemID = 0;
	USHORT itemCount = 0;
	BYTE itemType = 0;
	if (!pMainCha || !ValidateItemArgs("GiveItemX", sItemID, sCount, byType, itemID, itemCount, itemType))
	{
		return LUA_FALSE;
	}

	char szNpc[defENTITY_NAME_LEN];
	CopyCharScriptText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARSCRIPT_CPP_00001), "GiveItemX.szNpc.default");
	if (pTalk)
	{
		CopyCharScriptText(szNpc, sizeof(szNpc), pTalk->GetName(), "GiveItemX.szNpc.talker");
	}

	BOOL bRet = pMainCha->AddItem2KitbagTemp(itemID, itemCount, szNpc, itemType);
	ToLogService("lua", "GiveItemX completed. cha_id={}, item_id={}, item_count={}, type={}, npc_name={}, result={}",
		pMainCha->GetID(), sItemID, sCount, byType, szNpc, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int GiveItemX_raw(lua_State* L)
{
	if (lua_gettop(L) != 5 || !lua_isnumber(L, 3) || !lua_isnumber(L, 4) || !lua_isnumber(L, 5))
	{
		E_LUAPARAM;
		return 0;
	}

	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult) { PARAM_ERROR return 0; }
	CCharacter* pChar = *pCharResult;
	mission::CNpc* pTalk = GetOptionalNpcArg(L, 2, "GiveItemX_raw");
	const int ret = GiveItemX(pChar, pTalk, (int)lua_tonumber(L, 3), (int)lua_tonumber(L, 4), (int)lua_tonumber(L, 5));
	lua_pushnumber(L, ret);
	return 1;
}

// GiveItemY has variable args (5-7) and returns lightuserdata -- keep as raw
int GiveItemY_raw(lua_State* L)
{
	BOOL bValid = ((lua_gettop(L) >= 5 && lua_gettop(L) <= 7) &&
		lua_isnumber(L, 3) && lua_isnumber(L, 4) && lua_isnumber(L, 5));
	if (!bValid)
	{
		E_LUAPARAM;
		return 0;
	}

	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult) { PARAM_ERROR return 0; }
	CCharacter* pChar = *pCharResult;
	CCharacter* pMainCha = GetRequiredMainCha(pChar, "GiveItemY_raw");
	if (!pMainCha)
	{
		lua_pushnil(L);
		return 1;
	}

	char szNpc[defENTITY_NAME_LEN];
	CopyCharScriptText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARSCRIPT_CPP_00001), "GiveItemY_raw.szNpc.default");
	mission::CNpc* pTalk = GetOptionalNpcArg(L, 2, "GiveItemY_raw");
	if (pTalk)
	{
		CopyCharScriptText(szNpc, sizeof(szNpc), pTalk->GetName(), "GiveItemY_raw.szNpc.talker");
	}

	USHORT sItemID = 0;
	USHORT sCount = 0;
	BYTE byType = 0;
	if (!ValidateItemArgs("GiveItemY_raw", (int)lua_tonumber(L, 3), (int)lua_tonumber(L, 4), (int)lua_tonumber(L, 5), sItemID, sCount, byType))
	{
		lua_pushnil(L);
		return 1;
	}
	ToLogService("lua", "GiveItemY_raw requested. cha_id={}, item_id={}, item_count={}, type={}, arg_count={}",
		pMainCha->GetID(), (int)sItemID, (int)sCount, (int)byType, lua_gettop(L));
	BOOL isTradable = 1;
	LONG expiration = 0;

	if (lua_gettop(L) >= 6 && lua_isnumber(L, 6)) {
		isTradable = static_cast<BOOL>(lua_tonumber(L, 6));
	}
	if (lua_gettop(L) == 7 && lua_isnumber(L, 7)) {
		const double expirationArg = lua_tonumber(L, 7);
		if (expirationArg < 0 || expirationArg > kMaxScriptExp)
		{
			ToLogService("lua", "GiveItemY_raw failed: invalid expiration. cha_id={}, expiration_seconds={}",
				pMainCha->GetID(), expirationArg);
			lua_pushnil(L);
			return 1;
		}
		const LONG expirationSeconds = static_cast<LONG>(expirationArg);
		const LONG now = static_cast<LONG>(std::time(0));
		if (now > kMaxLongValue - expirationSeconds)
		{
			ToLogService("lua", "GiveItemY_raw failed: invalid expiration. cha_id={}, expiration_seconds={}",
				pMainCha->GetID(), expirationSeconds);
			lua_pushnil(L);
			return 1;
		}
		expiration = now + expirationSeconds;
	}
	short posID = defKITBAG_DEFPUSH_POS;
	BOOL bRet = (pMainCha->AddItem(sItemID, sCount, szNpc, byType, '\a', isTradable, expiration, &posID));
	SItemGrid* pItem = pMainCha->GetItem2(2, posID);
	ToLogService("lua", "GiveItemY_raw completed. cha_id={}, item_id={}, item_count={}, type={}, tradable={}, expiration={}, npc_name={}, pos_id={}, item_present={}, result={}",
		pMainCha->GetID(), (int)sItemID, (int)sCount, (int)byType, isTradable ? 1 : 0, expiration, szNpc, (int)posID, pItem ? 1 : 0, bRet ? 1 : 0);
	if (pItem)
	{
		luabridge::push(L, pItem);
	}
	else
	{
		lua_pushnil(L);
	}

	return 1;
}

int HasLeaveBagTempGrid(CCharacter* pChar, int sNum)
{
	if (!pChar) {
		ToLogService("lua", "HasLeaveBagTempGrid failed: null character. requested_slots={}", sNum);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasLeaveBagTempGrid requested. cha_id={}, requested_slots={}", pChar->GetID(), sNum);
	USHORT slotCount = 0;
	if (!TryToUShort("HasLeaveBagTempGrid", "requested_slots", sNum, slotCount, true))
	{
		return LUA_FALSE;
	}
	BOOL bRet = pChar->HasLeaveBagTempGrid(slotCount);
	ToLogService("lua", "HasLeaveBagTempGrid completed. cha_id={}, requested_slots={}, result={}", pChar->GetID(), sNum, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int TakeItemBagTemp(CCharacter* pChar, mission::CNpc* pNpc, int sItemID, int sCount)
{
	if (!pChar) {
		ToLogService("lua", "TakeItemBagTemp failed: null character. item_id={}, item_count={}", sItemID, sCount);
		return LUA_FALSE;
	}
	ToLogService("lua", "TakeItemBagTemp requested. cha_id={}, item_id={}, item_count={}, talker_present={}",
		pChar->GetID(), sItemID, sCount, pNpc ? 1 : 0);

	CCharacter* pMainCha = GetRequiredMainCha(pChar, "TakeItemBagTemp");
	USHORT itemID = 0;
	USHORT itemCount = 0;
	BYTE unusedType = 0;
	if (!pMainCha || !ValidateItemArgs("TakeItemBagTemp", sItemID, sCount, 0, itemID, itemCount, unusedType))
	{
		return LUA_FALSE;
	}

	char szNpc[defENTITY_NAME_LEN];
	CopyCharScriptText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARSCRIPT_CPP_00001), "TakeItemBagTemp.szNpc.default");
	if (pNpc)
	{
		CopyCharScriptText(szNpc, sizeof(szNpc), pNpc->GetName(), "TakeItemBagTemp.szNpc.talker");
	}

	BOOL bRet = pMainCha->TakeItemBagTemp(itemID, itemCount, szNpc);
	ToLogService("lua", "TakeItemBagTemp completed. cha_id={}, item_id={}, item_count={}, npc_name={}, result={}",
		pMainCha->GetID(), sItemID, sCount, szNpc, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int TakeItem(CCharacter* pChar, mission::CNpc* pNpc, int sItemID, int sCount)
{
	if (!pChar) {
		ToLogService("lua", "TakeItem failed: null character. item_id={}, item_count={}", sItemID, sCount);
		return LUA_FALSE;
	}
	ToLogService("lua", "TakeItem requested. cha_id={}, item_id={}, item_count={}, talker_present={}",
		pChar->GetID(), sItemID, sCount, pNpc ? 1 : 0);

	CCharacter* pMainCha = GetRequiredMainCha(pChar, "TakeItem");
	USHORT itemID = 0;
	USHORT itemCount = 0;
	BYTE unusedType = 0;
	if (!pMainCha || !ValidateItemArgs("TakeItem", sItemID, sCount, 0, itemID, itemCount, unusedType))
	{
		return LUA_FALSE;
	}

	char szNpc[defENTITY_NAME_LEN];
	CopyCharScriptText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARSCRIPT_CPP_00001), "TakeItem.szNpc.default");
	if (pNpc)
	{
		CopyCharScriptText(szNpc, sizeof(szNpc), pNpc->GetName(), "TakeItem.szNpc.talker");
	}

	BOOL bRet = pMainCha->TakeItem(itemID, itemCount, szNpc);
	ToLogService("lua", "TakeItem completed. cha_id={}, item_id={}, item_count={}, npc_name={}, result={}",
		pMainCha->GetID(), sItemID, sCount, szNpc, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int AddMoney_raw(lua_State* L)
{
	if (lua_gettop(L) != 3 || !lua_isnumber(L, 3))
	{
		E_LUAPARAM;
		return 0;
	}

	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult) { PARAM_ERROR return 0; }
	CCharacter* pChar = *pCharResult;
	mission::CNpc* pTalk = GetOptionalNpcArg(L, 2, "AddMoney_raw");
	lua_pushnumber(L, AddMoney(pChar, pTalk, (int)lua_tonumber(L, 3)));
	return 1;
}

int TakeMoney_raw(lua_State* L)
{
	if (lua_gettop(L) != 3 || !lua_isnumber(L, 3))
	{
		E_LUAPARAM;
		return 0;
	}

	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult) { PARAM_ERROR return 0; }
	CCharacter* pChar = *pCharResult;
	mission::CNpc* pTalk = GetOptionalNpcArg(L, 2, "TakeMoney_raw");
	lua_pushnumber(L, TakeMoney(pChar, pTalk, (int)lua_tonumber(L, 3)));
	return 1;
}

int TakeItemBagTemp_raw(lua_State* L)
{
	if (lua_gettop(L) != 4 || !lua_isnumber(L, 3) || !lua_isnumber(L, 4))
	{
		E_LUAPARAM;
		return 0;
	}

	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult) { PARAM_ERROR return 0; }
	CCharacter* pChar = *pCharResult;
	mission::CNpc* pTalk = GetOptionalNpcArg(L, 2, "TakeItemBagTemp_raw");
	lua_pushnumber(L, TakeItemBagTemp(pChar, pTalk, (int)lua_tonumber(L, 3), (int)lua_tonumber(L, 4)));
	return 1;
}

int TakeItem_raw(lua_State* L)
{
	if (lua_gettop(L) != 4 || !lua_isnumber(L, 3) || !lua_isnumber(L, 4))
	{
		E_LUAPARAM;
		return 0;
	}

	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult) { PARAM_ERROR return 0; }
	CCharacter* pChar = *pCharResult;
	mission::CNpc* pTalk = GetOptionalNpcArg(L, 2, "TakeItem_raw");
	lua_pushnumber(L, TakeItem(pChar, pTalk, (int)lua_tonumber(L, 3), (int)lua_tonumber(L, 4)));
	return 1;
}

int HasItem(CCharacter* pChar, int sItemID, int sCount)
{
	if (!pChar) {
		ToLogService("lua", "HasItem failed: null character. item_id={}, item_count={}", sItemID, sCount);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasItem requested. cha_id={}, item_id={}, item_count={}", pChar->GetID(), sItemID, sCount);
	CCharacter* pMainCha = GetRequiredMainCha(pChar, "HasItem");
	USHORT itemID = 0;
	USHORT itemCount = 0;
	BYTE unusedType = 0;
	if (!pMainCha || !ValidateItemArgs("HasItem", sItemID, sCount, 0, itemID, itemCount, unusedType))
	{
		return LUA_FALSE;
	}
	BOOL bRet = pMainCha->HasItem(itemID, itemCount);
	ToLogService("lua", "HasItem completed. cha_id={}, item_id={}, item_count={}, result={}",
		pMainCha->GetID(), sItemID, sCount, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int BagTempHasItem(CCharacter* pChar, int sItemID, int sCount)
{
	if (!pChar) {
		ToLogService("lua", "BagTempHasItem failed: null character. item_id={}, item_count={}", sItemID, sCount);
		return LUA_FALSE;
	}
	ToLogService("lua", "BagTempHasItem requested. cha_id={}, item_id={}, item_count={}", pChar->GetID(), sItemID, sCount);
	CCharacter* pMainCha = GetRequiredMainCha(pChar, "BagTempHasItem");
	USHORT itemID = 0;
	USHORT itemCount = 0;
	BYTE unusedType = 0;
	if (!pMainCha || !ValidateItemArgs("BagTempHasItem", sItemID, sCount, 0, itemID, itemCount, unusedType))
	{
		return LUA_FALSE;
	}
	BOOL bRet = pMainCha->HasItemBagTemp(itemID, itemCount);
	ToLogService("lua", "BagTempHasItem completed. cha_id={}, item_id={}, item_count={}, result={}",
		pMainCha->GetID(), sItemID, sCount, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int BankHasItem(CCharacter* pChar, int sItemID, int sCount)
{
	if (!pChar) {
		ToLogService("lua", "BankHasItem failed: null character. item_id={}, item_count={}", sItemID, sCount);
		return LUA_FALSE;
	}
	ToLogService("lua", "BankHasItem requested. cha_id={}, item_id={}, item_count={}", pChar->GetID(), sItemID, sCount);
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "BankHasItem");
	USHORT itemID = 0;
	USHORT sCountVal = 0;
	BYTE unusedType = 0;
	if (!pPlayer || !ValidateItemArgs("BankHasItem", sItemID, sCount, 0, itemID, sCountVal, unusedType))
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->BankHasItem(itemID, sCountVal);
	ToLogService("lua", "BankHasItem completed. cha_id={}, item_id={}, requested_count={}, matched_count={}, result={}",
		pChar->GetID(), sItemID, sCount, sCountVal, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int EquipHasItem(CCharacter* pChar, int sItemID, int sCount)
{
	if (!pChar) {
		ToLogService("lua", "EquipHasItem failed: null character. item_id={}, item_count={}", sItemID, sCount);
		return LUA_FALSE;
	}
	ToLogService("lua", "EquipHasItem requested. cha_id={}, item_id={}, item_count={}", pChar->GetID(), sItemID, sCount);

	USHORT itemID = 0;
	USHORT itemCount = 0;
	BYTE unusedType = 0;
	if (!ValidateItemArgs("EquipHasItem", sItemID, sCount, 0, itemID, itemCount, unusedType))
	{
		return LUA_FALSE;
	}

	short sItemCount = 0;
	for (int i = 0; i < enumEQUIP_NUM; i++)
	{
		SItemGrid* pItem = &(pChar->m_SChaPart.SLink[i]);
		if (pItem->sID == itemID && pItem->sNum > 0)
		{
			sItemCount += pItem->sNum;
		}
	}

	BOOL bRet = (sItemCount >= itemCount) ? true : false;
	ToLogService("lua", "EquipHasItem completed. cha_id={}, item_id={}, requested_count={}, equipped_count={}, result={}",
		pChar->GetID(), sItemID, sCount, sItemCount, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int IsEquip(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "IsEquip failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "IsEquip requested. cha_id={}", pChar->GetID());

	BOOL bRet = false;
	for (int i = 0; i < enumEQUIP_NUM; i++)
	{
		SItemGrid* pItem = &(pChar->m_SChaPart.SLink[i]);
		if (pItem->sID > 0 && pItem->sNum > 0)
		{
			bRet = true;
			break;
		}
	}
	ToLogService("lua", "IsEquip completed. cha_id={}, result={}", pChar->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int KitbagLock(CCharacter* pChar, int sLock)
{
	if (!pChar) {
		ToLogService("lua", "KitbagLock failed: null character. requested_lock={}", sLock);
		return LUA_FALSE;
	}
	ToLogService("lua", "KitbagLock requested. cha_id={}, requested_lock={}", pChar->GetID(), sLock);
	CCharacter* pMainCha = GetRequiredMainCha(pChar, "KitbagLock");
	if (!pMainCha)
	{
		return LUA_FALSE;
	}
	USHORT sKitbagLock = pMainCha->m_CKitbag.IsPwdLocked() ? 1 : 0;
	BOOL bRet = ((USHORT)sLock == sKitbagLock) ? true : false;
	ToLogService("lua", "KitbagLock completed. cha_id={}, requested_lock={}, current_lock={}, result={}",
		pChar->GetID(), sLock, (int)sKitbagLock, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

std::tuple<int, int> GetNumItem(CCharacter* pChar, int sItemID, int sCount)
{
	if (!pChar) {
		ToLogService("lua", "GetNumItem failed: null character. item_id={}, item_count={}", sItemID, sCount);
		return std::make_tuple(LUA_FALSE, 0);
	}
	ToLogService("lua", "GetNumItem requested. cha_id={}, item_id={}, item_count={}", pChar->GetID(), sItemID, sCount);
	CCharacter* pMainCha = GetRequiredMainCha(pChar, "GetNumItem");
	USHORT itemID = 0;
	USHORT sCountOut = 0;
	BYTE unusedType = 0;
	if (!pMainCha || !ValidateItemArgs("GetNumItem", sItemID, sCount, 0, itemID, sCountOut, unusedType))
	{
		return std::make_tuple(LUA_FALSE, 0);
	}
	BOOL bRet = pMainCha->GetNumItem(itemID, sCountOut);
	ToLogService("lua", "GetNumItem completed. cha_id={}, item_id={}, requested_count={}, matched_count={}, result={}",
		pMainCha->GetID(), sItemID, sCount, (int)sCountOut, bRet ? 1 : 0);
	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)sCountOut);
}

std::tuple<int, int> GetNeedItemCount(CCharacter* pChar, int wRoleID, int sItemID)
{
	if (!pChar) {
		ToLogService("lua", "GetNeedItemCount failed: null character. role_id={}, item_id={}", wRoleID, sItemID);
		return std::make_tuple(LUA_FALSE, 0);
	}
	ToLogService("lua", "GetNeedItemCount requested. cha_id={}, role_id={}, item_id={}", pChar->GetID(), wRoleID, sItemID);
	USHORT sCount = 0;
	BOOL bRet = pChar->GetMisNeedItemCount((WORD)wRoleID, (USHORT)sItemID, sCount);
	ToLogService("lua", "GetNeedItemCount completed. cha_id={}, role_id={}, item_id={}, required_count={}, result={}",
		pChar->GetID(), wRoleID, sItemID, (int)sCount, bRet ? 1 : 0);
	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)sCount);
}

int GetNeedItemCount_raw(lua_State* L)
{
	if (lua_gettop(L) != 3 || !lua_isnumber(L, 2) || !lua_isnumber(L, 3))
	{
		E_LUAPARAM;
		return 0;
	}

	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult) { PARAM_ERROR return 0; }
	CCharacter* pChar = *pCharResult;
	if (!pChar)
	{
		ToLogService("lua", "GetNeedItemCount_raw failed: null character.");
		lua_pushnumber(L, LUA_FALSE);
		lua_pushnumber(L, 0);
		return 2;
	}

	const int wRoleID = (int)lua_tonumber(L, 2);
	const int sItemID = (int)lua_tonumber(L, 3);
	ToLogService("lua", "GetNeedItemCount_raw requested. cha_id={}, role_id={}, item_id={}", pChar->GetID(), wRoleID, sItemID);
	USHORT sCount = 0;
	BOOL bRet = pChar->GetMisNeedItemCount((WORD)wRoleID, (USHORT)sItemID, sCount);
	ToLogService("lua", "GetNeedItemCount_raw completed. cha_id={}, role_id={}, item_id={}, required_count={}, result={}",
		pChar->GetID(), wRoleID, sItemID, (int)sCount, bRet ? 1 : 0);
	lua_pushnumber(L, bRet ? LUA_TRUE : LUA_FALSE);
	lua_pushnumber(L, (int)sCount);
	return 2;
}

static DWORD LuaNpcIdToDword(double npcId)
{
	if (npcId < 0)
		return static_cast<DWORD>(static_cast<long long>(npcId));
	if (npcId > 4294967295.0)
		return 0;
	return static_cast<DWORD>(npcId);
}

int AddMissionState(CCharacter* pChar, double dwNpcID, int byID, int byState)
{
	if (!pChar) {
		ToLogService("lua", "AddMissionState failed: null character. npc_id={}, mission_id={}, state={}", dwNpcID, byID, byState);
		return LUA_FALSE;
	}
	const DWORD npcId = LuaNpcIdToDword(dwNpcID);
	ToLogService("lua", "AddMissionState requested. cha_id={}, npc_id={}, mission_id={}, state={}",
		pChar->GetID(), npcId, byID, byState);
	BOOL bRet = pChar->AddMissionState(npcId, (WORD)byID, (BYTE)byState);
	ToLogService("lua", "AddMissionState completed. cha_id={}, npc_id={}, mission_id={}, state={}, result={}",
		pChar->GetID(), npcId, byID, byState, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int ResetMissionState(CCharacter* pChar, CNpc* pNpc)
{
	if (!pChar || !pNpc) {
		ToLogService("lua", "ResetMissionState failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "ResetMissionState requested. cha_id={}, npc_present={}", pChar->GetID(), pNpc ? 1 : 0);
	auto* pTalk = dynamic_cast<CTalkNpc*>(pNpc);
	if (!pTalk) {
		ToLogService("lua", LogLevel::Warning, "ResetMissionState: CNpc is not CTalkNpc");
		return LUA_FALSE;
	}
	BOOL bRet = pChar->ResetMissionState(*pTalk);
	ToLogService("lua", "ResetMissionState completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

std::tuple<int, int> GetMissionState(CCharacter* pChar, double dwNpcID)
{
	if (!pChar) {
		ToLogService("lua", "GetMissionState failed: null character. npc_id={}", dwNpcID);
		return std::make_tuple(LUA_FALSE, 0);
	}
	const DWORD npcId = LuaNpcIdToDword(dwNpcID);
	ToLogService("lua", "GetMissionState requested. cha_id={}, npc_id={}", pChar->GetID(), npcId);
	BYTE byState;
	BOOL bRet = pChar->GetMissionState(npcId, byState);
	ToLogService("lua", "GetMissionState completed. cha_id={}, npc_id={}, state={}, result={}",
		pChar->GetID(), npcId, (int)byState, bRet ? 1 : 0);
	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)byState);
}

std::tuple<int, int, int, int> GetNextMission(CCharacter* pChar, double dwNpcID)
{
	if (!pChar) {
		ToLogService("lua", "GetNextMission failed: null character. npc_id={}", dwNpcID);
		return std::make_tuple(LUA_FALSE, 0, 0, 0);
	}
	const DWORD npcId = LuaNpcIdToDword(dwNpcID);
	ToLogService("lua", "GetNextMission requested. cha_id={}, npc_id={}", pChar->GetID(), npcId);
	BYTE byIndex, byState;
	WORD wID;
	BOOL bRet = pChar->GetNextMission(npcId, byIndex, wID, byState);
	ToLogService("lua", "GetNextMission completed. cha_id={}, npc_id={}, index={}, mission_id={}, state={}, result={}",
		pChar->GetID(), npcId, (int)byIndex, (int)wID, (int)byState, bRet ? 1 : 0);
	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)byIndex, (int)wID, (int)byState);
}

int IsMissionState(int byState, int byFlag)
{
	ToLogService("lua", "IsMissionState requested. state={}, flag={}", byState, byFlag);
	BOOL bRet = ((BYTE)byFlag & (BYTE)byState) ? TRUE : FALSE;
	ToLogService("lua", "IsMissionState completed. state={}, flag={}, result={}", byState, byFlag, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int SetMissionPage(CCharacter* pChar, double dwNpcID, int byPrev, int byNext, int byState)
{
	if (!pChar) {
		ToLogService("lua", "SetMissionPage failed: null character. npc_id={}, prev={}, next={}, state={}", dwNpcID, byPrev, byNext, byState);
		return LUA_FALSE;
	}
	const DWORD npcId = LuaNpcIdToDword(dwNpcID);
	ToLogService("lua", "SetMissionPage requested. cha_id={}, npc_id={}, prev={}, next={}, state={}",
		pChar->GetID(), npcId, byPrev, byNext, byState);
	BOOL bRet = pChar->SetMissionPage(npcId, (BYTE)byPrev, (BYTE)byNext, (BYTE)byState);
	ToLogService("lua", "SetMissionPage completed. cha_id={}, npc_id={}, prev={}, next={}, state={}, result={}",
		pChar->GetID(), npcId, byPrev, byNext, byState, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

std::tuple<int, int, int, int> GetMissionPage(CCharacter* pChar, double dwNpcID)
{
	if (!pChar) {
		ToLogService("lua", "GetMissionPage failed: null character. npc_id={}", dwNpcID);
		return std::make_tuple(LUA_FALSE, 0, 0, 0);
	}
	const DWORD npcId = LuaNpcIdToDword(dwNpcID);
	ToLogService("lua", "GetMissionPage requested. cha_id={}, npc_id={}", pChar->GetID(), npcId);
	BYTE byPrev, byNext, byState;
	BOOL bRet = pChar->GetMissionPage(npcId, byPrev, byNext, byState);
	ToLogService("lua", "GetMissionPage completed. cha_id={}, npc_id={}, prev={}, next={}, state={}, result={}",
		pChar->GetID(), npcId, byPrev, byNext, byState, bRet ? 1 : 0);
	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)byPrev, (int)byNext, (int)byState);
}

int SetMissionTempInfo(CCharacter* pChar, double dwNpcID, int wID, int byState, int byType)
{
	if (!pChar) {
		ToLogService("lua", "SetMissionTempInfo failed: null character. npc_id={}, mission_id={}, state={}, type={}",
			dwNpcID, wID, byState, byType);
		return LUA_FALSE;
	}
	const DWORD npcId = LuaNpcIdToDword(dwNpcID);
	ToLogService("lua", "SetMissionTempInfo requested. cha_id={}, npc_id={}, mission_id={}, state={}, type={}",
		pChar->GetID(), npcId, wID, byState, byType);
	BOOL bRet = pChar->SetTempData(npcId, (WORD)wID, (BYTE)byState, (BYTE)byType);
	ToLogService("lua", "SetMissionTempInfo completed. cha_id={}, npc_id={}, mission_id={}, state={}, type={}, result={}",
		pChar->GetID(), npcId, wID, byState, byType, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int GetMissionTempInfo_raw(lua_State* L)
{
	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult || !*pCharResult) {
		ToLogService("lua", "GetMissionTempInfo_raw failed: null character.");
		lua_pushinteger(L, LUA_FALSE);
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 4;
	}
	CCharacter* pChar = *pCharResult;
	const double dwNpcID = lua_tonumber(L, 2);
	const DWORD npcId = LuaNpcIdToDword(dwNpcID);
	ToLogService("lua", "GetMissionTempInfo_raw requested. cha_id={}, npc_id={}", pChar->GetID(), npcId);
	BYTE byState, byType;
	WORD wID;
	BOOL bRet = pChar->GetTempData(npcId, wID, byState, byType);
	ToLogService("lua", "GetMissionTempInfo_raw completed. cha_id={}, npc_id={}, mission_id={}, state={}, type={}, result={}",
		pChar->GetID(), npcId, wID, byState, byType, bRet ? 1 : 0);
	lua_pushinteger(L, bRet ? LUA_TRUE : LUA_FALSE);
	lua_pushinteger(L, (int)wID);
	lua_pushinteger(L, (int)byState);
	lua_pushinteger(L, (int)byType);
	return 4;
}

int GetNumMission_raw(lua_State* L)
{
	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult || !*pCharResult) {
		ToLogService("lua", "GetNumMission_raw failed: null character.");
		lua_pushinteger(L, LUA_FALSE);
		lua_pushinteger(L, 0);
		return 2;
	}
	CCharacter* pChar = *pCharResult;
	const double dwNpcID = lua_tonumber(L, 2);
	const DWORD npcId = LuaNpcIdToDword(dwNpcID);
	ToLogService("lua", "GetNumMission_raw requested. cha_id={}, npc_id={}", pChar->GetID(), npcId);
	BYTE byNum = 0;
	BOOL bRet = pChar->GetNumMission(npcId, byNum);
	ToLogService("lua", "GetNumMission_raw completed. cha_id={}, npc_id={}, mission_count={}, result={}",
		pChar->GetID(), npcId, (int)byNum, bRet ? 1 : 0);
	lua_pushinteger(L, bRet ? LUA_TRUE : LUA_FALSE);
	lua_pushinteger(L, (int)byNum);
	return 2;
}

int GetMissionInfo_raw(lua_State* L)
{
	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult || !*pCharResult) {
		ToLogService("lua", "GetMissionInfo_raw failed: null character.");
		lua_pushinteger(L, LUA_FALSE);
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 3;
	}
	CCharacter* pChar = *pCharResult;
	const double dwNpcID = lua_tonumber(L, 2);
	const DWORD npcId = LuaNpcIdToDword(dwNpcID);
	const int top = lua_gettop(L);
	const int byIndex = (top >= 4) ? (int)lua_tointeger(L, 4) : (int)lua_tointeger(L, 3);
	ToLogService("lua", "GetMissionInfo_raw requested. cha_id={}, npc_id={}, index={}", pChar->GetID(), npcId, byIndex);
	WORD wID = 0;
	BYTE byState = 0;
	BOOL bRet = pChar->GetMissionInfo(npcId, (BYTE)byIndex, wID, byState);
	ToLogService("lua", "GetMissionInfo_raw completed. cha_id={}, npc_id={}, index={}, mission_id={}, state={}, result={}",
		pChar->GetID(), npcId, byIndex, (int)wID, (int)byState, bRet ? 1 : 0);
	lua_pushinteger(L, bRet ? LUA_TRUE : LUA_FALSE);
	lua_pushinteger(L, (int)wID);
	lua_pushinteger(L, (int)byState);
	return 3;
}

int GetCharMission_raw(lua_State* L)
{
	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult || !*pCharResult) {
		ToLogService("lua", "GetCharMission_raw failed: null character.");
		lua_pushinteger(L, LUA_FALSE);
		lua_pushinteger(L, 0);
		return 2;
	}
	CCharacter* pChar = *pCharResult;
	const double dwNpcID = lua_tonumber(L, 2);
	const DWORD npcId = LuaNpcIdToDword(dwNpcID);
	const int byID = (int)lua_tointeger(L, 3);
	ToLogService("lua", "GetCharMission_raw requested. cha_id={}, npc_id={}, mission_id={}", pChar->GetID(), npcId, byID);
	BYTE byState = 0;
	BOOL bRet = pChar->GetCharMission(npcId, (WORD)byID, byState);
	ToLogService("lua", "GetCharMission_raw completed. cha_id={}, npc_id={}, mission_id={}, state={}, result={}",
		pChar->GetID(), npcId, byID, (int)byState, bRet ? 1 : 0);
	lua_pushinteger(L, bRet ? LUA_TRUE : LUA_FALSE);
	lua_pushinteger(L, (int)byState);
	return 2;
}


void ReAllPlayEffect(CCharacter* pChar) {
	if (!pChar) {
		ToLogService("lua", "ReAllPlayEffect failed: null character.");
		return;
	}
	auto l_wpk = net::msg::serialize(net::msg::McChaPlayEffectMessage{pChar->GetID(), 114});
	pChar->NotiChgToEyeshot(l_wpk);
	ToLogService("lua", "ReAllPlayEffect completed. cha_id={}, effect_id={}", pChar->GetID(), 114);
}

int ReAll(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "ReAll failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "ReAll requested. cha_id={}", pChar->GetID());
	pChar->RestoreAll();
	ReAllPlayEffect(pChar);
	ToLogService("lua", "ReAll completed. cha_id={}", pChar->GetID());
	return LUA_TRUE;
}

int ReAllHp(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "ReAllHp failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "ReAllHp requested. cha_id={}", pChar->GetID());
	pChar->RestoreAllHp();
	ReAllPlayEffect(pChar);
	ToLogService("lua", "ReAllHp completed. cha_id={}", pChar->GetID());
	return LUA_TRUE;
}

int ReHp(CCharacter* pChar, int byRate)
{
	if (!pChar) {
		ToLogService("lua", "ReHp failed: null character. rate={}", byRate);
		return LUA_FALSE;
	}
	ToLogService("lua", "ReHp requested. cha_id={}, rate={}", pChar->GetID(), byRate);
	pChar->RestoreHp((BYTE)byRate);
	ReAllPlayEffect(pChar);
	ToLogService("lua", "ReHp completed. cha_id={}, rate={}", pChar->GetID(), byRate);
	return LUA_TRUE;
}

int ReAllSp(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "ReAllSp failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "ReAllSp requested. cha_id={}", pChar->GetID());
	pChar->RestoreAllSp();
	ReAllPlayEffect(pChar);
	ToLogService("lua", "ReAllSp completed. cha_id={}", pChar->GetID());
	return LUA_TRUE;
}

int ReSp(CCharacter* pChar, int byRate)
{
	if (!pChar) {
		ToLogService("lua", "ReSp failed: null character. rate={}", byRate);
		return LUA_FALSE;
	}
	ToLogService("lua", "ReSp requested. cha_id={}, rate={}", pChar->GetID(), byRate);
	pChar->RestoreSp((BYTE)byRate);
	ReAllPlayEffect(pChar);
	ToLogService("lua", "ReSp completed. cha_id={}, rate={}", pChar->GetID(), byRate);
	return LUA_TRUE;
}

int LvCheck(CCharacter* pChar, const std::string& pszData, int wLevel)
{
	if (!pChar) {
		ToLogService("lua", "LvCheck failed: null character. op={}, level={}", pszData, wLevel);
		return LUA_FALSE;
	}
	if (pszData.empty()) {
		ToLogService("lua", "LvCheck failed: empty comparator. cha_id={}, level={}", pChar->GetID(), wLevel);
		return LUA_FALSE;
	}
	ToLogService("lua", "LvCheck requested. cha_id={}, op={}, level={}", pChar->GetID(), pszData, wLevel);

	BOOL bRet;
	if (pszData[0] == '=')
	{
		bRet = pChar->getAttr(ATTR_LV) == (WORD)wLevel;
	}
	else if (pszData[0] == '>')
	{
		bRet = pChar->getAttr(ATTR_LV) > (WORD)wLevel;
	}
	else if (pszData[0] == '<')
	{
		bRet = pChar->getAttr(ATTR_LV) < (WORD)wLevel;
	}
	else
	{
		ToLogService("lua", "LvCheck failed: unsupported comparator. cha_id={}, op={}, level={}", pChar->GetID(), pszData, wLevel);
		return LUA_FALSE;
	}

	ToLogService("lua", "LvCheck completed. cha_id={}, op={}, level={}, current_level={}, result={}",
		pChar->GetID(), pszData, wLevel, (int)pChar->getAttr(ATTR_LV), bRet ? 1 : 0);
	return bRet;
}

int LvEqual(CCharacter* pChar, int wLevel)
{
	if (!pChar) {
		ToLogService("lua", "LvEqual failed: null character. level={}", wLevel);
		return LUA_FALSE;
	}
	ToLogService("lua", "LvEqual requested. cha_id={}, level={}", pChar->GetID(), wLevel);
	BOOL bRet = pChar->getAttr(ATTR_LV) == (WORD)wLevel;
	ToLogService("lua", "LvEqual completed. cha_id={}, level={}, current_level={}, result={}",
		pChar->GetID(), wLevel, (int)pChar->getAttr(ATTR_LV), bRet ? 1 : 0);
	return bRet;
}

int LvThan(CCharacter* pChar, int wLevel)
{
	if (!pChar) {
		ToLogService("lua", "LvThan failed: null character. level={}", wLevel);
		return LUA_FALSE;
	}
	ToLogService("lua", "LvThan requested. cha_id={}, level={}", pChar->GetID(), wLevel);
	BOOL bRet = pChar->getAttr(ATTR_LV) > (WORD)wLevel;
	ToLogService("lua", "LvThan completed. cha_id={}, level={}, current_level={}, result={}",
		pChar->GetID(), wLevel, (int)pChar->getAttr(ATTR_LV), bRet ? 1 : 0);
	return bRet;
}

int GetCharMissionLevel(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "GetCharMissionLevel failed: null character.");
		return 0;
	}
	ToLogService("lua", "GetCharMissionLevel requested. cha_id={}", pChar->GetID());
	const int level = (int)(WORD)pChar->getAttr(ATTR_LV);
	ToLogService("lua", "GetCharMissionLevel completed. cha_id={}, level={}", pChar->GetID(), level);
	return level;
}

int PfEqual(CCharacter* pChar, int byPf)
{
	if (!pChar) {
		ToLogService("lua", "PfEqual failed: null character. profession={}", byPf);
		return LUA_FALSE;
	}
	ToLogService("lua", "PfEqual requested. cha_id={}, profession={}", pChar->GetID(), byPf);
	BOOL bRet = pChar->getAttr(ATTR_JOB) == (BYTE)byPf;
	ToLogService("lua", "PfEqual completed. cha_id={}, profession={}, current_profession={}, result={}",
		pChar->GetID(), byPf, (int)pChar->getAttr(ATTR_JOB), bRet ? 1 : 0);
	return bRet;
}

int HpCheck(CCharacter* pChar, const std::string& pszData, int wHp)
{
	if (!pChar) {
		ToLogService("lua", "HpCheck failed: null character. op={}, hp={}", pszData, wHp);
		return LUA_FALSE;
	}
	if (pszData.empty()) {
		ToLogService("lua", "HpCheck failed: empty comparator. cha_id={}, hp={}", pChar->GetID(), wHp);
		return LUA_FALSE;
	}
	ToLogService("lua", "HpCheck requested. cha_id={}, op={}, hp={}", pChar->GetID(), pszData, wHp);

	BOOL bRet;
	if (pszData[0] == '=')
	{
		bRet = pChar->getAttr(ATTR_HP) == (WORD)wHp;
	}
	else if (pszData[0] == '>')
	{
		bRet = pChar->getAttr(ATTR_HP) > (WORD)wHp;
	}
	else if (pszData[0] == '<')
	{
		bRet = pChar->getAttr(ATTR_HP) < (WORD)wHp;
	}
	else
	{
		ToLogService("lua", "HpCheck failed: unsupported comparator. cha_id={}, op={}, hp={}", pChar->GetID(), pszData, wHp);
		return LUA_FALSE;
	}

	ToLogService("lua", "HpCheck completed. cha_id={}, op={}, hp={}, current_hp={}, result={}",
		pChar->GetID(), pszData, wHp, (int)pChar->getAttr(ATTR_HP), bRet ? 1 : 0);
	return bRet;
}

int HpEqual(CCharacter* pChar, int wHP)
{
	if (!pChar) {
		ToLogService("lua", "HpEqual failed: null character. hp={}", wHP);
		return LUA_FALSE;
	}
	ToLogService("lua", "HpEqual requested. cha_id={}, hp={}", pChar->GetID(), wHP);
	BOOL bRet = pChar->getAttr(ATTR_HP) == (WORD)wHP;
	ToLogService("lua", "HpEqual completed. cha_id={}, hp={}, current_hp={}, result={}",
		pChar->GetID(), wHP, (int)pChar->getAttr(ATTR_HP), bRet ? 1 : 0);
	return bRet;
}

int HpThan(CCharacter* pChar, int wHP)
{
	if (!pChar) {
		ToLogService("lua", "HpThan failed: null character. hp={}", wHP);
		return LUA_FALSE;
	}
	ToLogService("lua", "HpThan requested. cha_id={}, hp={}", pChar->GetID(), wHP);
	BOOL bRet = pChar->getAttr(ATTR_HP) > (WORD)wHP;
	ToLogService("lua", "HpThan completed. cha_id={}, hp={}, current_hp={}, result={}",
		pChar->GetID(), wHP, (int)pChar->getAttr(ATTR_HP), bRet ? 1 : 0);
	return bRet;
}

int SpCheck(CCharacter* pChar, const std::string& pszData, int wSp)
{
	if (!pChar) {
		ToLogService("lua", "SpCheck failed: null character. op={}, sp={}", pszData, wSp);
		return LUA_FALSE;
	}
	if (pszData.empty()) {
		ToLogService("lua", "SpCheck failed: empty comparator. cha_id={}, sp={}", pChar->GetID(), wSp);
		return LUA_FALSE;
	}
	ToLogService("lua", "SpCheck requested. cha_id={}, op={}, sp={}", pChar->GetID(), pszData, wSp);

	BOOL bRet;
	if (pszData[0] == '=')
	{
		bRet = pChar->getAttr(ATTR_SP) == (WORD)wSp;
	}
	else if (pszData[0] == '>')
	{
		bRet = pChar->getAttr(ATTR_SP) > (WORD)wSp;
	}
	else if (pszData[0] == '<')
	{
		bRet = pChar->getAttr(ATTR_SP) < (WORD)wSp;
	}
	else
	{
		ToLogService("lua", "SpCheck failed: unsupported comparator. cha_id={}, op={}, sp={}", pChar->GetID(), pszData, wSp);
		return LUA_FALSE;
	}

	ToLogService("lua", "SpCheck completed. cha_id={}, op={}, sp={}, current_sp={}, result={}",
		pChar->GetID(), pszData, wSp, (int)pChar->getAttr(ATTR_SP), bRet ? 1 : 0);
	return bRet;
}

int SpEqual(CCharacter* pChar, int wSP)
{
	if (!pChar) {
		ToLogService("lua", "SpEqual failed: null character. sp={}", wSP);
		return LUA_FALSE;
	}
	ToLogService("lua", "SpEqual requested. cha_id={}, sp={}", pChar->GetID(), wSP);
	BOOL bRet = pChar->getAttr(ATTR_SP) == (WORD)wSP;
	ToLogService("lua", "SpEqual completed. cha_id={}, sp={}, current_sp={}, result={}",
		pChar->GetID(), wSP, (int)pChar->getAttr(ATTR_SP), bRet ? 1 : 0);
	return bRet;
}

int SpThan(CCharacter* pChar, int wSP)
{
	if (!pChar) {
		ToLogService("lua", "SpThan failed: null character. sp={}", wSP);
		return LUA_FALSE;
	}
	ToLogService("lua", "SpThan requested. cha_id={}, sp={}", pChar->GetID(), wSP);
	BOOL bRet = pChar->getAttr(ATTR_SP) > (WORD)wSP;
	ToLogService("lua", "SpThan completed. cha_id={}, sp={}, current_sp={}, result={}",
		pChar->GetID(), wSP, (int)pChar->getAttr(ATTR_SP), bRet ? 1 : 0);
	return bRet;
}

int HasRandMission(CCharacter* pChar, int wID)
{
	if (!pChar) {
		ToLogService("lua", "HasRandMission failed: null character. mission_id={}", wID);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasRandMission requested. cha_id={}, mission_id={}", pChar->GetID(), wID);
	BOOL bRet = pChar->HasRandMission((WORD)wID);
	ToLogService("lua", "HasRandMission completed. cha_id={}, mission_id={}, result={}", pChar->GetID(), wID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int AddRandMission(CCharacter* pChar, int wID, int wScriptID, int byType, int byLevel, int dwExp, int dwMoney, int sPrizeData, int sPrizeType, int byNumData)
{
	if (!pChar) {
		ToLogService("lua", "AddRandMission failed: null character. mission_id={}, script_id={}", wID, wScriptID);
		return LUA_FALSE;
	}
	ToLogService("lua", "AddRandMission requested. cha_id={}, mission_id={}, script_id={}, type={}, level={}, exp={}, money={}, prize_data={}, prize_type={}, num_data={}",
		pChar->GetID(), wID, wScriptID, byType, byLevel, dwExp, dwMoney, sPrizeData, sPrizeType, byNumData);
	BOOL bRet = pChar->AddRandMission((WORD)wID, (WORD)wScriptID, (BYTE)byType, (BYTE)byLevel, (DWORD)dwExp, (DWORD)dwMoney, (USHORT)sPrizeData, (USHORT)sPrizeType, (BYTE)byNumData);
	ToLogService("lua", "AddRandMission completed. cha_id={}, mission_id={}, script_id={}, type={}, level={}, exp={}, money={}, prize_data={}, prize_type={}, num_data={}, result={}",
		pChar->GetID(), wID, wScriptID, byType, byLevel, dwExp, dwMoney, sPrizeData, sPrizeType, byNumData, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int SetRandMissionData(CCharacter* pChar, int wRoleID, int byIndex, int p1, int p2, int p3, int p4, int p5, int p6)
{
	if (!pChar) {
		ToLogService("lua", "SetRandMissionData failed: null character. role_id={}, index={}", wRoleID, byIndex);
		return LUA_FALSE;
	}
	ToLogService("lua", "SetRandMissionData requested. cha_id={}, role_id={}, index={}, p1={}, p2={}, p3={}, p4={}, p5={}, p6={}",
		pChar->GetID(), wRoleID, byIndex, p1, p2, p3, p4, p5, p6);

	MISSION_DATA data;
	data.wParam1 = (WORD)p1;
	data.wParam2 = (WORD)p2;
	data.wParam3 = (WORD)p3;
	data.wParam4 = (WORD)p4;
	data.wParam5 = (WORD)p5;
	data.wParam6 = (WORD)p6;

	BOOL bRet = pChar->SetRandMissionData((WORD)wRoleID, (BYTE)byIndex, data);
	ToLogService("lua", "SetRandMissionData completed. cha_id={}, role_id={}, index={}, result={}", pChar->GetID(), wRoleID, byIndex, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

std::tuple<int, int, int, int, int, int, int, int> GetRandMission(CCharacter* pChar, int wID)
{
	if (!pChar) {
		ToLogService("lua", "GetRandMission failed: null character. mission_id={}", wID);
		return std::make_tuple(LUA_FALSE, 0, 0, 0, 0, 0, 0, 0);
	}
	ToLogService("lua", "GetRandMission requested. cha_id={}, mission_id={}", pChar->GetID(), wID);

	BYTE byType, byLevel, byNumData;
	DWORD dwExp, dwMoney;
	USHORT sPrizeData, sPrizeType;
	BOOL bRet = pChar->GetRandMission((WORD)wID, byType, byLevel, dwExp, dwMoney, sPrizeData, sPrizeType, byNumData);
	ToLogService("lua", "GetRandMission completed. cha_id={}, mission_id={}, type={}, level={}, exp={}, money={}, prize_data={}, prize_type={}, num_data={}, result={}",
		pChar->GetID(), wID, byType, byLevel, dwExp, dwMoney, sPrizeData, sPrizeType, byNumData, bRet ? 1 : 0);

	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)byType, (int)byLevel, (int)dwExp, (int)dwMoney, (int)sPrizeData, (int)sPrizeType, (int)byNumData);
}

std::tuple<int, int, int, int, int, int, int> GetRandMissionData(CCharacter* pChar, int wRoleID, int byIndex)
{
	if (!pChar) {
		ToLogService("lua", "GetRandMissionData failed: null character. role_id={}, index={}", wRoleID, byIndex);
		return std::make_tuple(LUA_FALSE, 0, 0, 0, 0, 0, 0);
	}
	ToLogService("lua", "GetRandMissionData requested. cha_id={}, role_id={}, index={}", pChar->GetID(), wRoleID, byIndex);

	MISSION_DATA data;
	BOOL bRet = pChar->GetRandMissionData((WORD)wRoleID, (BYTE)byIndex, data);
	ToLogService("lua", "GetRandMissionData completed. cha_id={}, role_id={}, index={}, result={}", pChar->GetID(), wRoleID, byIndex, bRet ? 1 : 0);

	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)data.wParam1, (int)data.wParam2, (int)data.wParam3, (int)data.wParam4, (int)data.wParam5, (int)data.wParam6);
}

int TakeAllRandItem(CCharacter* pChar, int wRoleID)
{
	if (!pChar) {
		ToLogService("lua", "TakeAllRandItem failed: null character. role_id={}", wRoleID);
		return LUA_FALSE;
	}
	ToLogService("lua", "TakeAllRandItem requested. cha_id={}, role_id={}", pChar->GetID(), wRoleID);
	BOOL bRet = pChar->TakeAllRandItem((WORD)wRoleID);
	ToLogService("lua", "TakeAllRandItem completed. cha_id={}, role_id={}, result={}", pChar->GetID(), wRoleID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int TakeRandNpcItem(CCharacter* pChar, int wRoleID, int wNpcID, const std::string& pszNpc)
{
	if (!pChar) {
		ToLogService("lua", "TakeRandNpcItem failed: null character. role_id={}, npc_id={}, npc_name={}", wRoleID, wNpcID, pszNpc);
		return LUA_FALSE;
	}
	ToLogService("lua", "TakeRandNpcItem requested. cha_id={}, role_id={}, npc_id={}, npc_name={}",
		pChar->GetID(), wRoleID, wNpcID, pszNpc);
	BOOL bRet = pChar->TakeRandNpcItem((WORD)wRoleID, (WORD)wNpcID, pszNpc.c_str());
	ToLogService("lua", "TakeRandNpcItem completed. cha_id={}, role_id={}, npc_id={}, npc_name={}, result={}",
		pChar->GetID(), wRoleID, wNpcID, pszNpc, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasRandMissionNpc(CCharacter* pChar, int wRoleID, int wNpcID, int wAreaID)
{
	if (!pChar) {
		ToLogService("lua", "HasRandMissionNpc failed: null character. role_id={}, npc_id={}, area_id={}", wRoleID, wNpcID, wAreaID);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasRandMissionNpc requested. cha_id={}, role_id={}, npc_id={}, area_id={}",
		pChar->GetID(), wRoleID, wNpcID, wAreaID);
	BOOL bRet = pChar->HasRandMissionNpc((WORD)wRoleID, (WORD)wNpcID, (WORD)wAreaID);
	ToLogService("lua", "HasRandMissionNpc completed. cha_id={}, role_id={}, npc_id={}, area_id={}, result={}",
		pChar->GetID(), wRoleID, wNpcID, wAreaID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasRandNpcItemFlag(CCharacter* pChar, int wRoleID, int wNpcID)
{
	if (!pChar) {
		ToLogService("lua", "HasRandNpcItemFlag failed: null character. role_id={}, npc_id={}", wRoleID, wNpcID);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasRandNpcItemFlag requested. cha_id={}, role_id={}, npc_id={}", pChar->GetID(), wRoleID, wNpcID);
	BOOL bRet = pChar->HasSendNpcItemFlag((WORD)wRoleID, (WORD)wNpcID);
	ToLogService("lua", "HasRandNpcItemFlag completed. cha_id={}, role_id={}, npc_id={}, result={}",
		pChar->GetID(), wRoleID, wNpcID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int NoRandNpcItemFlag(CCharacter* pChar, int wRoleID, int wNpcID)
{
	if (!pChar) {
		ToLogService("lua", "NoRandNpcItemFlag failed: null character. role_id={}, npc_id={}", wRoleID, wNpcID);
		return LUA_FALSE;
	}
	ToLogService("lua", "NoRandNpcItemFlag requested. cha_id={}, role_id={}, npc_id={}", pChar->GetID(), wRoleID, wNpcID);
	BOOL bRet = pChar->NoSendNpcItemFlag((WORD)wRoleID, (WORD)wNpcID);
	ToLogService("lua", "NoRandNpcItemFlag completed. cha_id={}, role_id={}, npc_id={}, result={}",
		pChar->GetID(), wRoleID, wNpcID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int IsMisNeedItem(CCharacter* pChar, int sItemID)
{
	if (!pChar) {
		ToLogService("lua", "IsMisNeedItem failed: null character. item_id={}", sItemID);
		return LUA_FALSE;
	}
	ToLogService("lua", "IsMisNeedItem requested. cha_id={}, item_id={}", pChar->GetID(), sItemID);
	BOOL bRet = pChar->IsMisNeedItem((USHORT)sItemID);
	ToLogService("lua", "IsMisNeedItem completed. cha_id={}, item_id={}, result={}", pChar->GetID(), sItemID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int CompleteRandMissionCount(CCharacter* pChar, int wRoleID)
{
	if (!pChar) {
		ToLogService("lua", "CompleteRandMissionCount failed: null character. role_id={}", wRoleID);
		return LUA_FALSE;
	}
	ToLogService("lua", "CompleteRandMissionCount requested. cha_id={}, role_id={}", pChar->GetID(), wRoleID);
	BOOL bRet = pChar->CompleteRandMission((WORD)wRoleID);
	ToLogService("lua", "CompleteRandMissionCount completed. cha_id={}, role_id={}, result={}", pChar->GetID(), wRoleID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int FailureRandMissionCount(CCharacter* pChar, int wRoleID)
{
	if (!pChar) {
		ToLogService("lua", "FailureRandMissionCount failed: null character. role_id={}", wRoleID);
		return LUA_FALSE;
	}
	ToLogService("lua", "FailureRandMissionCount requested. cha_id={}, role_id={}", pChar->GetID(), wRoleID);
	BOOL bRet = pChar->FailureRandMission((WORD)wRoleID);
	ToLogService("lua", "FailureRandMissionCount completed. cha_id={}, role_id={}, result={}", pChar->GetID(), wRoleID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int ResetRandMissionCount(CCharacter* pChar, int wRoleID)
{
	if (!pChar) {
		ToLogService("lua", "ResetRandMissionCount failed: null character. role_id={}", wRoleID);
		return LUA_FALSE;
	}
	ToLogService("lua", "ResetRandMissionCount requested. cha_id={}, role_id={}", pChar->GetID(), wRoleID);
	BOOL bRet = pChar->ResetRandMission((WORD)wRoleID);
	ToLogService("lua", "ResetRandMissionCount completed. cha_id={}, role_id={}, result={}", pChar->GetID(), wRoleID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int ResetRandMissionNum(CCharacter* pChar, int wRoleID)
{
	if (!pChar) {
		ToLogService("lua", "ResetRandMissionNum failed: null character. role_id={}", wRoleID);
		return LUA_FALSE;
	}
	ToLogService("lua", "ResetRandMissionNum requested. cha_id={}, role_id={}", pChar->GetID(), wRoleID);
	BOOL bRet = pChar->ResetRandMissionNum((WORD)wRoleID);
	ToLogService("lua", "ResetRandMissionNum completed. cha_id={}, role_id={}, result={}", pChar->GetID(), wRoleID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasRandMissionCount(CCharacter* pChar, int wRoleID, int wCount)
{
	if (!pChar) {
		ToLogService("lua", "HasRandMissionCount failed: null character. role_id={}, expected_count={}", wRoleID, wCount);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasRandMissionCount requested. cha_id={}, role_id={}, expected_count={}",
		pChar->GetID(), wRoleID, wCount);
	BOOL bRet = pChar->HasRandMissionCount((WORD)wRoleID, (WORD)wCount);
	ToLogService("lua", "HasRandMissionCount completed. cha_id={}, role_id={}, expected_count={}, result={}",
		pChar->GetID(), wRoleID, wCount, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int AddRandMissionNum(CCharacter* pChar, int wRoleID)
{
	if (!pChar) {
		ToLogService("lua", "AddRandMissionNum failed: null character. role_id={}", wRoleID);
		return LUA_FALSE;
	}
	ToLogService("lua", "AddRandMissionNum requested. cha_id={}, role_id={}", pChar->GetID(), wRoleID);
	BOOL bRet = pChar->AddRandMissionNum((WORD)wRoleID);
	ToLogService("lua", "AddRandMissionNum completed. cha_id={}, role_id={}, result={}", pChar->GetID(), wRoleID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

std::tuple<int, int> GetRandMissionCount(CCharacter* pChar, int wRoleID)
{
	if (!pChar) {
		ToLogService("lua", "GetRandMissionCount failed: null character. role_id={}", wRoleID);
		return std::make_tuple(LUA_FALSE, 0);
	}
	ToLogService("lua", "GetRandMissionCount requested. cha_id={}, role_id={}", pChar->GetID(), wRoleID);
	WORD wCount = 0;
	BOOL bRet = pChar->GetRandMissionCount((WORD)wRoleID, wCount);
	ToLogService("lua", "GetRandMissionCount completed. cha_id={}, role_id={}, count={}, result={}",
		pChar->GetID(), wRoleID, (int)wCount, bRet ? 1 : 0);
	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)wCount);
}

std::tuple<int, int> GetRandMissionNum(CCharacter* pChar, int wRoleID)
{
	if (!pChar) {
		ToLogService("lua", "GetRandMissionNum failed: null character. role_id={}", wRoleID);
		return std::make_tuple(LUA_FALSE, 0);
	}
	ToLogService("lua", "GetRandMissionNum requested. cha_id={}, role_id={}", pChar->GetID(), wRoleID);
	WORD wNum = 0;
	BOOL bRet = pChar->GetRandMissionNum((WORD)wRoleID, wNum);
	ToLogService("lua", "GetRandMissionNum completed. cha_id={}, role_id={}, num={}, result={}",
		pChar->GetID(), wRoleID, (int)wNum, bRet ? 1 : 0);
	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)wNum);
}

int Hide(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "Hide failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "Hide requested. cha_id={}", pChar->GetID());
	pChar->Hide();
	ToLogService("lua", "Hide completed. cha_id={}", pChar->GetID());
	return LUA_TRUE;
}

int Show(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "Show failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "Show requested. cha_id={}", pChar->GetID());
	pChar->Show();
	ToLogService("lua", "Show completed. cha_id={}", pChar->GetID());
	return LUA_TRUE;
}

int ConvoyNpc(CCharacter* pChar, int wRoleID, int byIndex, int wNpcID, int byAiType)
{
	if (!pChar) {
		ToLogService("lua", "ConvoyNpc failed: null character. role_id={}, index={}, npc_id={}, ai_type={}",
			wRoleID, byIndex, wNpcID, byAiType);
		return LUA_FALSE;
	}
	ToLogService("lua", "ConvoyNpc requested. cha_id={}, role_id={}, index={}, npc_id={}, ai_type={}",
		pChar->GetID(), wRoleID, byIndex, wNpcID, byAiType);
	BOOL bRet = pChar->ConvoyNpc((WORD)wRoleID, (BYTE)byIndex, (WORD)wNpcID, (BYTE)byAiType);
	ToLogService("lua", "ConvoyNpc completed. cha_id={}, role_id={}, index={}, npc_id={}, ai_type={}, result={}",
		pChar->GetID(), wRoleID, byIndex, wNpcID, byAiType, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int ClearConvoyNpc(CCharacter* pChar, int wRoleID, int byIndex)
{
	if (!pChar) {
		ToLogService("lua", "ClearConvoyNpc failed: null character. role_id={}, index={}", wRoleID, byIndex);
		return LUA_FALSE;
	}
	ToLogService("lua", "ClearConvoyNpc requested. cha_id={}, role_id={}, index={}", pChar->GetID(), wRoleID, byIndex);
	BOOL bRet = pChar->ClearConvoyNpc((WORD)wRoleID, (BYTE)byIndex);
	ToLogService("lua", "ClearConvoyNpc completed. cha_id={}, role_id={}, index={}, result={}",
		pChar->GetID(), wRoleID, byIndex, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int ClearAllConvoyNpc(CCharacter* pChar, int wRoleID)
{
	if (!pChar) {
		ToLogService("lua", "ClearAllConvoyNpc failed: null character. role_id={}", wRoleID);
		return LUA_FALSE;
	}
	ToLogService("lua", "ClearAllConvoyNpc requested. cha_id={}, role_id={}", pChar->GetID(), wRoleID);
	BOOL bRet = pChar->ClearAllConvoyNpc((WORD)wRoleID);
	ToLogService("lua", "ClearAllConvoyNpc completed. cha_id={}, role_id={}, result={}", pChar->GetID(), wRoleID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasConvoyNpc(CCharacter* pChar, int wRoleID, int byIndex)
{
	if (!pChar) {
		ToLogService("lua", "HasConvoyNpc failed: null character. role_id={}, index={}", wRoleID, byIndex);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasConvoyNpc requested. cha_id={}, role_id={}, index={}", pChar->GetID(), wRoleID, byIndex);
	BOOL bRet = pChar->HasConvoyNpc((WORD)wRoleID, (BYTE)byIndex);
	ToLogService("lua", "HasConvoyNpc completed. cha_id={}, role_id={}, index={}, result={}",
		pChar->GetID(), wRoleID, byIndex, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int IsConvoyNpc(CCharacter* pChar, int wRoleID, int byIndex, int wNpcID)
{
	if (!pChar) {
		ToLogService("lua", "IsConvoyNpc failed: null character. role_id={}, index={}, npc_id={}", wRoleID, byIndex, wNpcID);
		return LUA_FALSE;
	}
	ToLogService("lua", "IsConvoyNpc requested. cha_id={}, role_id={}, index={}, npc_id={}",
		pChar->GetID(), wRoleID, byIndex, wNpcID);
	BOOL bRet = pChar->IsConvoyNpc((WORD)wRoleID, (BYTE)byIndex, (WORD)wNpcID);
	ToLogService("lua", "IsConvoyNpc completed. cha_id={}, role_id={}, index={}, npc_id={}, result={}",
		pChar->GetID(), wRoleID, byIndex, wNpcID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int SetSpawnPos(CCharacter* pChar, const std::string& pszCity)
{
	if (!pChar) {
		ToLogService("lua", "SetSpawnPos failed: null character. city={}", pszCity);
		return LUA_FALSE;
	}
	ToLogService("lua", "SetSpawnPos requested. cha_id={}, city={}", pChar->GetID(), pszCity);

	pChar->SetBirthCity(pszCity.c_str());
	pChar->SystemNotice(RES_STRING(GM_CHARSCRIPT_CPP_00010), pChar->GetName(), pszCity.c_str());
	ToLogService("lua", "SetSpawnPos completed. cha_id={}, city={}", pChar->GetID(), pszCity);

	return LUA_TRUE;
}

int IsSpawnPos(CCharacter* pChar, const std::string& pszCity)
{
	if (!pChar) {
		ToLogService("lua", "IsSpawnPos failed: null character. city={}", pszCity);
		return LUA_FALSE;
	}
	ToLogService("lua", "IsSpawnPos requested. cha_id={}, city={}", pChar->GetID(), pszCity);
	BOOL bRet = strcmp(pszCity.c_str(), pChar->GetBirthCity()) == 0;
	ToLogService("lua", "IsSpawnPos completed. cha_id={}, city={}, result={}", pChar->GetID(), pszCity, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int SetProfession(CCharacter* pChar, int byPf)
{
	if (!pChar) {
		ToLogService("lua", "SetProfession failed: null character. profession={}", byPf);
		return LUA_FALSE;
	}
	ToLogService("lua", "SetProfession requested. cha_id={}, profession={}", pChar->GetID(), byPf);
	BOOL bRet = pChar->SetProfession((BYTE)byPf);
	ToLogService("lua", "SetProfession completed. cha_id={}, profession={}, result={}", pChar->GetID(), byPf, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

std::tuple<int, int> GetProfession(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "GetProfession failed: null character.");
		return std::make_tuple(LUA_FALSE, 0);
	}
	ToLogService("lua", "GetProfession requested. cha_id={}", pChar->GetID());
	BYTE byPf = (BYTE)pChar->getAttr(ATTR_JOB);
	ToLogService("lua", "GetProfession completed. cha_id={}, profession={}", pChar->GetID(), (int)byPf);
	return std::make_tuple(LUA_TRUE, (int)byPf);
}

std::tuple<int, int> GetCategory(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "GetCategory failed: null character.");
		return std::make_tuple(LUA_FALSE, 0);
	}
	ToLogService("lua", "GetCategory requested. cha_id={}", pChar->GetID());
	BYTE byCat = (BYTE)pChar->GetCat();
	ToLogService("lua", "GetCategory completed. cha_id={}, category={}", pChar->GetID(), (int)byCat);
	return std::make_tuple(LUA_TRUE, (int)byCat);
}

std::tuple<int, int, int> GetCatAndPf(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "GetCatAndPf failed: null character.");
		return std::make_tuple(LUA_FALSE, 0, 0);
	}
	ToLogService("lua", "GetCatAndPf requested. cha_id={}", pChar->GetID());
	BYTE byCat = (BYTE)pChar->GetCat();
	BYTE byPf = (BYTE)pChar->getAttr(ATTR_JOB);
	ToLogService("lua", "GetCatAndPf completed. cha_id={}, category={}, profession={}", pChar->GetID(), (int)byCat, (int)byPf);
	return std::make_tuple(LUA_TRUE, (int)byCat, (int)byPf);
}

int IsCategory(CCharacter* pChar, int byCat)
{
	if (!pChar) {
		ToLogService("lua", "IsCategory failed: null character. category={}", byCat);
		return LUA_FALSE;
	}
	ToLogService("lua", "IsCategory requested. cha_id={}, category={}", pChar->GetID(), byCat);
	BOOL bRet = ((BYTE)byCat == pChar->GetCat()) ? TRUE : FALSE;
	ToLogService("lua", "IsCategory completed. cha_id={}, category={}, result={}", pChar->GetID(), byCat, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int SaveMissionData(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "SaveMissionData failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "SaveMissionData requested. cha_id={}", pChar->GetID());
	BOOL bRet = pChar->SaveMissionData();
	ToLogService("lua", "SaveMissionData completed. cha_id={}, result={}", pChar->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

//==========Begin=========================================================
int HasFame(CCharacter* pChar, int dwFame)
{
	if (!pChar) {
		ToLogService("lua", "HasFame failed: null character. fame={}", dwFame);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasFame requested. cha_id={}, fame={}", pChar->GetID(), dwFame);
	BOOL bRet = (DWORD)pChar->getAttr(ATTR_FAME) >= (DWORD)dwFame ? TRUE : FALSE;
	ToLogService("lua", "HasFame completed. cha_id={}, fame={}, result={}", pChar->GetID(), dwFame, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasGuild(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "HasGuild failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "HasGuild requested. cha_id={}", pChar->GetID());
	BOOL bRet = pChar->HasGuild() ? TRUE : FALSE;
	ToLogService("lua", "HasGuild completed. cha_id={}, result={}", pChar->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasNavyGuild(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "HasNavyGuild failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "HasNavyGuild requested. cha_id={}", pChar->GetID());
	BOOL bRet = (pChar->HasGuild() ? (pChar->GetValidGuildID() > 1 && pChar->GetValidGuildID() < 100) : FALSE) ? TRUE : FALSE;
	ToLogService("lua", "HasNavyGuild completed. cha_id={}, guild_id={}, result={}", pChar->GetID(), pChar->GetValidGuildID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int NoNavyGuild(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "NoNavyGuild failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "NoNavyGuild requested. cha_id={}", pChar->GetID());
	BOOL bRet = (pChar->HasGuild() ? (pChar->GetValidGuildID() < 1 || pChar->GetValidGuildID() >= 100) : TRUE) ? TRUE : FALSE;
	ToLogService("lua", "NoNavyGuild completed. cha_id={}, guild_id={}, result={}", pChar->GetID(), pChar->GetValidGuildID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasPirateGuild(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "HasPirateGuild failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "HasPirateGuild requested. cha_id={}", pChar->GetID());
	BOOL bRet = (pChar->HasGuild() ? (pChar->GetValidGuildID() > 99 && pChar->GetValidGuildID() < 200) : FALSE) ? TRUE : FALSE;
	ToLogService("lua", "HasPirateGuild completed. cha_id={}, guild_id={}, result={}", pChar->GetID(), pChar->GetValidGuildID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int NoPirateGuild(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "NoPirateGuild failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "NoPirateGuild requested. cha_id={}", pChar->GetID());
	BOOL bRet = (pChar->HasGuild() ? (pChar->GetValidGuildID() <= 99) : TRUE) ? TRUE : FALSE;
	ToLogService("lua", "NoPirateGuild completed. cha_id={}, guild_id={}, result={}", pChar->GetID(), pChar->GetValidGuildID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int CreateGuild(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "CreateGuild failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "CreateGuild requested. cha_id={}", pChar->GetID());
	BOOL bRet = Guild::lua_CreateGuild(pChar);
	ToLogService("lua", "CreateGuild completed. cha_id={}, result={}", pChar->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int ListAllGuild(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "ListAllGuild failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "ListAllGuild requested. cha_id={}", pChar->GetID());
	BOOL bRet = Guild::lua_ListAllGuild(pChar);
	ToLogService("lua", "ListAllGuild completed. cha_id={}, result={}", pChar->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

//===========End========================================================
int SetPkState(CCharacter* pChar, int byPk)
{
	if (!pChar) {
		ToLogService("lua", "SetPkState failed: null character. pk_state={}", byPk);
		return LUA_FALSE;
	}
	ToLogService("lua", "SetPkState requested. cha_id={}, pk_state={}", pChar->GetID(), byPk);
	pChar->SetEnterGymkhana((BOOL)(BYTE)byPk);
	ToLogService("lua", "SetPkState completed. cha_id={}, pk_state={}", pChar->GetID(), byPk);
	return LUA_TRUE;
}

int IsBoatFull(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "IsBoatFull failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "IsBoatFull requested. cha_id={}", pChar->GetID());
	BOOL bRet = (pChar->GetPlayer()) ? pChar->GetPlayer()->IsBoatFull() : FALSE;
	ToLogService("lua", "IsBoatFull completed. cha_id={}, result={}", pChar->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int CreateBoat(CCharacter* pChar, int sBoat, int sBerth)
{
	if (!pChar) {
		ToLogService("lua", "CreateBoat failed: null character. boat_id={}, berth_id={}", sBoat, sBerth);
		return LUA_FALSE;
	}
	ToLogService("lua", "CreateBoat requested. cha_id={}, boat_id={}, berth_id={}", pChar->GetID(), sBoat, sBerth);
	BOOL bRet = g_CharBoat.Create(*pChar, (USHORT)sBoat, (USHORT)sBerth);
	ToLogService("lua", "CreateBoat completed. cha_id={}, boat_id={}, berth_id={}, result={}",
		pChar->GetID(), sBoat, sBerth, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

std::tuple<int, int> GetBoatID(CCharacter* pChar, int byIndex)
{
	if (!pChar) {
		ToLogService("lua", "GetBoatID failed: null character. index={}", byIndex);
		return std::make_tuple(LUA_FALSE, 0);
	}
	ToLogService("lua", "GetBoatID requested. cha_id={}, index={}", pChar->GetID(), byIndex);
	DWORD dwBoatID;
	BOOL bRet = pChar->GetBoatID((BYTE)byIndex, dwBoatID);
	ToLogService("lua", "GetBoatID completed. cha_id={}, index={}, boat_id={}, result={}",
		pChar->GetID(), byIndex, (int)dwBoatID, bRet ? 1 : 0);
	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)dwBoatID);
}

int IsNeedRepair(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "IsNeedRepair failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "IsNeedRepair requested. cha_id={}", pChar->GetID());
	BOOL bRet = pChar->IsNeedRepair();
	ToLogService("lua", "IsNeedRepair completed. cha_id={}, result={}", pChar->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int IsNeedSupply(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "IsNeedSupply failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "IsNeedSupply requested. cha_id={}", pChar->GetID());
	BOOL bRet = pChar->IsNeedSupply();
	ToLogService("lua", "IsNeedSupply completed. cha_id={}, result={}", pChar->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int RepairBoat(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "RepairBoat failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "RepairBoat requested. cha_id={}", pChar->GetID());
	pChar->RepairBoat();
	ToLogService("lua", "RepairBoat completed. cha_id={}", pChar->GetID());
	return LUA_TRUE;
}

int SupplyBoat(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "SupplyBoat failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "SupplyBoat requested. cha_id={}", pChar->GetID());
	pChar->SupplyBoat();
	ToLogService("lua", "SupplyBoat completed. cha_id={}", pChar->GetID());
	return LUA_TRUE;
}

int BoatLuanchOut(CCharacter* pChar, int byIndex, int sBerth, int sxPos, int syPos, int sDir)
{
	if (!pChar) {
		ToLogService("lua", "BoatLuanchOut failed: null character. index={}, berth_id={}, x={}, y={}, dir={}",
			byIndex, sBerth, sxPos, syPos, sDir);
		return LUA_FALSE;
	}
	ToLogService("lua", "BoatLuanchOut requested. cha_id={}, index={}, berth_id={}, x={}, y={}, dir={}",
		pChar->GetID(), byIndex, sBerth, sxPos, syPos, sDir);
	BOOL bRet = pChar->BoatLaunch((BYTE)byIndex, (USHORT)sBerth, (USHORT)sxPos, (USHORT)syPos, (USHORT)sDir);
	ToLogService("lua", "BoatLuanchOut completed. cha_id={}, index={}, berth_id={}, x={}, y={}, dir={}, result={}",
		pChar->GetID(), byIndex, sBerth, sxPos, syPos, sDir, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int BoatBerth(CCharacter* pChar, int sBerth, int sxPos, int syPos, int sDir)
{
	if (!pChar) {
		ToLogService("lua", "BoatBerth failed: null character. berth_id={}, x={}, y={}, dir={}", sBerth, sxPos, syPos, sDir);
		return LUA_FALSE;
	}
	ToLogService("lua", "BoatBerth requested. cha_id={}, berth_id={}, x={}, y={}, dir={}",
		pChar->GetID(), sBerth, sxPos, syPos, sDir);
	BOOL bRet = pChar->BoatBerth((USHORT)sBerth, (USHORT)sxPos, (USHORT)syPos, (USHORT)sDir);
	ToLogService("lua", "BoatBerth completed. cha_id={}, berth_id={}, x={}, y={}, dir={}, result={}",
		pChar->GetID(), sBerth, sxPos, syPos, sDir, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int BoatBerthList(CCharacter* pChar, int dwNpcID, int byType, int sBerth, int sxPos, int syPos, int sDir)
{
	if (!pChar) {
		ToLogService("lua", "BoatBerthList failed: null character. npc_id={}, type={}, berth_id={}, x={}, y={}, dir={}",
			dwNpcID, byType, sBerth, sxPos, syPos, sDir);
		return LUA_FALSE;
	}
	ToLogService("lua", "BoatBerthList requested. cha_id={}, npc_id={}, type={}, berth_id={}, x={}, y={}, dir={}",
		pChar->GetID(), dwNpcID, byType, sBerth, sxPos, syPos, sDir);
	BOOL bRet;
	bRet = pChar->BoatBerthList((DWORD)dwNpcID, (BYTE)byType, (USHORT)sBerth, (USHORT)sxPos, (USHORT)syPos, (USHORT)sDir);
	ToLogService("lua", "BoatBerthList completed. cha_id={}, npc_id={}, type={}, berth_id={}, x={}, y={}, dir={}, result={}",
		pChar->GetID(), dwNpcID, byType, sBerth, sxPos, syPos, sDir, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int BoatTrade(CCharacter* pChar, int sBerth)
{
	if (!pChar) {
		ToLogService("lua", "BoatTrade failed: null character. berth_id={}", sBerth);
		return LUA_FALSE;
	}
	ToLogService("lua", "BoatTrade requested. cha_id={}, berth_id={}", pChar->GetID(), sBerth);
	BOOL bRet = pChar->BoatTrade((USHORT)sBerth);
	ToLogService("lua", "BoatTrade completed. cha_id={}, berth_id={}, result={}", pChar->GetID(), sBerth, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int BoatBuildCheck(CCharacter* pChar, int sBoatID)
{
	if (!pChar) {
		ToLogService("lua", "BoatBuildCheck failed: null character. boat_id={}", sBoatID);
		return LUA_FALSE;
	}
	ToLogService("lua", "BoatBuildCheck requested. cha_id={}, boat_id={}", pChar->GetID(), sBoatID);
	BOOL bRet = !g_CharBoat.BoatLimit(*pChar, (USHORT)sBoatID);
	ToLogService("lua", "BoatBuildCheck completed. cha_id={}, boat_id={}, result={}", pChar->GetID(), sBoatID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasAllBoatInBerth(CCharacter* pChar, int sBerthID)
{
	if (!pChar) {
		ToLogService("lua", "HasAllBoatInBerth failed: null character. berth_id={}", sBerthID);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasAllBoatInBerth requested. cha_id={}, berth_id={}", pChar->GetID(), sBerthID);
	BOOL bRet = pChar->HasAllBoatInBerth((USHORT)sBerthID);
	ToLogService("lua", "HasAllBoatInBerth completed. cha_id={}, berth_id={}, result={}", pChar->GetID(), sBerthID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasBoatInBerth(CCharacter* pChar, int sBerthID)
{
	if (!pChar) {
		ToLogService("lua", "HasBoatInBerth failed: null character. berth_id={}", sBerthID);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasBoatInBerth requested. cha_id={}, berth_id={}", pChar->GetID(), sBerthID);
	BOOL bRet = pChar->HasBoatInBerth((USHORT)sBerthID);
	ToLogService("lua", "HasBoatInBerth completed. cha_id={}, berth_id={}, result={}", pChar->GetID(), sBerthID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasDeadBoatInBerth(CCharacter* pChar, int sBerthID)
{
	if (!pChar) {
		ToLogService("lua", "HasDeadBoatInBerth failed: null character. berth_id={}", sBerthID);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasDeadBoatInBerth requested. cha_id={}, berth_id={}", pChar->GetID(), sBerthID);
	BOOL bRet = pChar->HasDeadBoatInBerth((USHORT)sBerthID);
	ToLogService("lua", "HasDeadBoatInBerth completed. cha_id={}, berth_id={}, result={}", pChar->GetID(), sBerthID, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasLuanchOut(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "HasLuanchOut failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "HasLuanchOut requested. cha_id={}", pChar->GetID());
	BOOL bRet = (pChar->GetPlayer()) ? pChar->GetPlayer()->IsLuanchOut() : LUA_FALSE;
	ToLogService("lua", "HasLuanchOut completed. cha_id={}, result={}", pChar->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int GetSection(int sData1, int sData2)
{
	ToLogService("lua", "GetSection requested. data1={}, data2={}", sData1, sData2);
	if (sData2 == 0)
	{
		ToLogService("lua", "GetSection failed: divide by zero. data1={}", sData1);
		return 0;
	}
	USHORT data1 = 0;
	USHORT data2 = 0;
	if (!TryToUShort("GetSection", "data1", sData1, data1, true) ||
		!TryToUShort("GetSection", "data2", sData2, data2))
	{
		return 0;
	}
	const int result = data1 / data2;
	ToLogService("lua", "GetSection completed. data1={}, data2={}, result={}", sData1, sData2, result);
	return result;
}

int ToDword(int dwData)
{
	ToLogService("lua", "ToDword requested. input={}", dwData);
	if (dwData < 0)
	{
		ToLogService("lua", "ToDword failed: negative input is not allowed. input={}", dwData);
		return 0;
	}
	const int result = dwData;
	ToLogService("lua", "ToDword completed. input={}, result={}", dwData, result);
	return result;
}

std::tuple<int, int> PackBag(CCharacter* pChar, CCharacter* pBoat, int sItemID, int sCount, int sPileID)
{
	if (!pChar) {
		ToLogService("lua", "PackBag failed: null character. item_id={}, count={}, pile_id={}", sItemID, sCount, sPileID);
		return std::make_tuple(LUA_FALSE, 0);
	}
	if (!pBoat) {
		ToLogService("lua", "PackBag failed: null boat. cha_id={}, item_id={}, count={}, pile_id={}",
			pChar->GetID(), sItemID, sCount, sPileID);
		return std::make_tuple(LUA_FALSE, 0);
	}
	ToLogService("lua", "PackBag requested. cha_id={}, boat_id={}, item_id={}, count={}, pile_id={}",
		pChar->GetID(), pBoat->GetID(), sItemID, sCount, sPileID);
	USHORT itemID = 0;
	USHORT itemCount = 0;
	USHORT pileID = 0;
	if (!TryToUShort("PackBag", "item_id", sItemID, itemID) ||
		!TryToUShort("PackBag", "item_count", sCount, itemCount) ||
		!TryToUShort("PackBag", "pile_id", sPileID, pileID))
	{
		return std::make_tuple(LUA_FALSE, 0);
	}
	USHORT sNumPack = 0;
	BOOL bRet = pChar->PackBag(*pBoat, itemID, itemCount, pileID, sNumPack);
	ToLogService("lua", "PackBag completed. cha_id={}, boat_id={}, item_id={}, count={}, pile_id={}, packed_num={}, result={}",
		pChar->GetID(), pBoat->GetID(), sItemID, sCount, sPileID, (int)sNumPack, bRet ? 1 : 0);
	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)sNumPack);
}

int PackBagList(CCharacter* pChar, int sBerthID, int byType, int byLevel)
{
	if (!pChar) {
		ToLogService("lua", "PackBagList failed: null character. berth_id={}, type={}, level={}", sBerthID, byType, byLevel);
		return LUA_FALSE;
	}
	ToLogService("lua", "PackBagList requested. cha_id={}, berth_id={}, type={}, level={}",
		pChar->GetID(), sBerthID, byType, byLevel);
	USHORT berthID = 0;
	BYTE packType = 0;
	BYTE packLevel = 0;
	if (!TryToUShort("PackBagList", "berth_id", sBerthID, berthID) ||
		!TryToByte("PackBagList", "type", byType, packType) ||
		!TryToByte("PackBagList", "level", byLevel, packLevel))
	{
		return LUA_FALSE;
	}
	BOOL bRet = pChar->BoatPackBagList(berthID, packType, packLevel);
	ToLogService("lua", "PackBagList completed. cha_id={}, berth_id={}, type={}, level={}, result={}",
		pChar->GetID(), sBerthID, byType, byLevel, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int HasLeaveBagGrid(CCharacter* pChar, int sNum)
{
	if (!pChar) {
		ToLogService("lua", "HasLeaveBagGrid failed: null character. requested_slots={}", sNum);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasLeaveBagGrid requested. cha_id={}, requested_slots={}", pChar->GetID(), sNum);
	USHORT slotCount = 0;
	if (!TryToUShort("HasLeaveBagGrid", "requested_slots", sNum, slotCount, true))
	{
		return LUA_FALSE;
	}
	BOOL bRet = pChar->HasLeaveBagGrid(slotCount);
	ToLogService("lua", "HasLeaveBagGrid completed. cha_id={}, requested_slots={}, result={}", pChar->GetID(), sNum, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int AdjustTradeItemCess(CCharacter* pChar, int sCess, int sData)
{
	if (!pChar) {
		ToLogService("lua", "AdjustTradeItemCess failed: null character. cess={}, data={}", sCess, sData);
		return LUA_FALSE;
	}
	ToLogService("lua", "AdjustTradeItemCess requested. cha_id={}, cess={}, data={}", pChar->GetID(), sCess, sData);
	USHORT cess = 0;
	USHORT data = 0;
	if (!TryToUShort("AdjustTradeItemCess", "cess", sCess, cess, true) ||
		!TryToUShort("AdjustTradeItemCess", "data", sData, data, true))
	{
		return LUA_FALSE;
	}
	BOOL bRet = pChar->AdjustTradeItemCess(cess, data);
	ToLogService("lua", "AdjustTradeItemCess completed. cha_id={}, cess={}, data={}, result={}",
		pChar->GetID(), sCess, sData, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int SetTradeItemLevel(CCharacter* pChar, int byData)
{
	if (!pChar) {
		ToLogService("lua", "SetTradeItemLevel failed: null character. level={}", byData);
		return LUA_FALSE;
	}
	ToLogService("lua", "SetTradeItemLevel requested. cha_id={}, level={}", pChar->GetID(), byData);
	BOOL bRet = pChar->SetTradeItemLevel((BYTE)byData);
	ToLogService("lua", "SetTradeItemLevel completed. cha_id={}, level={}, result={}", pChar->GetID(), byData, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int TradeItemLevelCheck(CCharacter* pChar, const std::string& pszData, int byData)
{
	if (!pChar) {
		ToLogService("lua", "TradeItemLevelCheck failed: null character. op={}, level={}", pszData, byData);
		return LUA_FALSE;
	}
	if (pszData.empty()) {
		ToLogService("lua", "TradeItemLevelCheck failed: empty comparator. cha_id={}, level={}", pChar->GetID(), byData);
		return LUA_FALSE;
	}
	ToLogService("lua", "TradeItemLevelCheck requested. cha_id={}, op={}, level={}", pChar->GetID(), pszData, byData);

	BOOL bRet = FALSE;
	BYTE byLevel;
	if (pChar->GetTradeItemLevel(byLevel))
	{
		if (pszData[0] == '>')
		{
			bRet = byLevel > (BYTE)byData;
		}
		else if (pszData[0] == '<')
		{
			bRet = byLevel < (BYTE)byData;
		}
		else if (pszData[0] == '=')
		{
			bRet = (BYTE)byData == byLevel;
		}
		else
		{
			return LUA_FALSE;
		}
	}

	ToLogService("lua", "TradeItemLevelCheck completed. cha_id={}, op={}, level={}, current_level={}, result={}",
		pChar->GetID(), pszData, byData, (int)byLevel, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int TradeItemDataCheck(CCharacter* pChar, const std::string& pszData, int sData)
{
	if (!pChar) {
		ToLogService("lua", "TradeItemDataCheck failed: null character. op={}, data={}", pszData, sData);
		return LUA_FALSE;
	}
	if (pszData.empty()) {
		ToLogService("lua", "TradeItemDataCheck failed: empty comparator. cha_id={}, data={}", pChar->GetID(), sData);
		return LUA_FALSE;
	}
	ToLogService("lua", "TradeItemDataCheck requested. cha_id={}, op={}, data={}", pChar->GetID(), pszData, sData);

	BYTE byLevel;
	USHORT sCess;
	BOOL bRet = pChar->GetTradeItemData(byLevel, sCess);
	if (bRet)
	{
		if (pszData[0] == '>')
		{
			bRet = sCess > (USHORT)sData;
		}
		else if (pszData[0] == '<')
		{
			bRet = sCess < (USHORT)sData;
		}
		else if (pszData[0] == '=')
		{
			bRet = sCess == (USHORT)sData;
		}
		else
		{
			return LUA_FALSE;
		}
	}

	ToLogService("lua", "TradeItemDataCheck completed. cha_id={}, op={}, data={}, current_level={}, current_cess={}, result={}",
		pChar->GetID(), pszData, sData, (int)byLevel, (int)sCess, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

std::tuple<int, int, int> GetTradeItemData(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "GetTradeItemData failed: null character.");
		return std::make_tuple(LUA_FALSE, 0, 0);
	}
	ToLogService("lua", "GetTradeItemData requested. cha_id={}", pChar->GetID());
	BYTE byLevel;
	USHORT sCess;
	BOOL bRet = pChar->GetTradeItemData(byLevel, sCess);
	ToLogService("lua", "GetTradeItemData completed. cha_id={}, level={}, cess={}, result={}",
		pChar->GetID(), (int)byLevel, (int)sCess, bRet ? 1 : 0);
	return std::make_tuple(bRet ? LUA_TRUE : LUA_FALSE, (int)byLevel, (int)sCess);
}

int SetAttrChangeFlag(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "SetAttrChangeFlag failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "SetAttrChangeFlag requested. cha_id={}", pChar->GetID());
	pChar->m_CChaAttr.ResetChangeFlag();
	ToLogService("lua", "SetAttrChangeFlag completed. cha_id={}", pChar->GetID());
	return LUA_TRUE;
}

int SyncBoat(CCharacter* pBoat, int byType)
{
	if (!pBoat) {
		ToLogService("lua", "SyncBoat failed: null boat. type={}", byType);
		return LUA_FALSE;
	}
	ToLogService("lua", "SyncBoat requested. boat_id={}, type={}", pBoat->GetID(), byType);
	pBoat->SyncBoatAttr((BYTE)byType, false);
	ToLogService("lua", "SyncBoat completed. boat_id={}, type={}", pBoat->GetID(), byType);
	return LUA_TRUE;
}

int SyncChar(CCharacter* pChar, int byType)
{
	if (!pChar) {
		ToLogService("lua", "SyncChar failed: null character. type={}", byType);
		return LUA_FALSE;
	}
	ToLogService("lua", "SyncChar requested. cha_id={}, type={}", pChar->GetID(), byType);
	pChar->SynAttr((BYTE)byType);
	ToLogService("lua", "SyncChar completed. cha_id={}, type={}", pChar->GetID(), byType);
	return LUA_TRUE;
}

int OpenGuildBank(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "OpenGuildBank failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenGuildBank requested. cha_id={}", pChar->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenGuildBank");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenGuildBank();
	ToLogService("lua", "OpenGuildBank completed. cha_id={}, result={}", pChar->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenBank(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenBank failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenBank requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenBank");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenBank((CCharacter*)pTalk);
	ToLogService("lua", "OpenBank completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenRepair(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenRepair failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenRepair requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenRepair");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenRepair((CCharacter*)pTalk);
	ToLogService("lua", "OpenRepair completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenForge(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenForge failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenForge requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenForge");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenForge((CCharacter*)pTalk);
	ToLogService("lua", "OpenForge completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

// Add by lark.li 20080514 begin
int OpenLottery(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenLottery failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenLottery requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenLottery");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenLottery((CCharacter*)pTalk);
	ToLogService("lua", "OpenLottery completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}
// End

int OpenUnite(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenUnite failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenUnite requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenUnite");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenUnite((CCharacter*)pTalk);
	ToLogService("lua", "OpenUnite completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenMilling(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenMilling failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenMilling requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenMilling");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenMilling((CCharacter*)pTalk);
	ToLogService("lua", "OpenMilling completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenFusion(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenFusion failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenFusion requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenFusion");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenFusion((CCharacter*)pTalk);
	ToLogService("lua", "OpenFusion completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenUpgrade(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenUpgrade failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenUpgrade requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenUpgrade");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenUpgrade((CCharacter*)pTalk);
	ToLogService("lua", "OpenUpgrade completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenEidolonMetempsychosis(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenEidolonMetempsychosis failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenEidolonMetempsychosis requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenEidolonMetempsychosis");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenEidolonMetempsychosis((CCharacter*)pTalk);
	ToLogService("lua", "OpenEidolonMetempsychosis completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenEidolonFusion(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenEidolonFusion failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenEidolonFusion requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenEidolonFusion");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenEidolonFusion((CCharacter*)pTalk);
	ToLogService("lua", "OpenEidolonFusion completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenItemTiChun(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenItemTiChun failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenItemTiChun requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenItemTiChun");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenPurify((CCharacter*)pTalk);
	ToLogService("lua", "OpenItemTiChun completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenItemFix(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenItemFix failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenItemFix requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenItemFix");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenFix((CCharacter*)pTalk);
	ToLogService("lua", "OpenItemFix completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenItemEnergy(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenItemEnergy failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenItemEnergy requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenItemEnergy");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenEnergy((CCharacter*)pTalk);
	ToLogService("lua", "OpenItemEnergy completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenGetStone(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenGetStone failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenGetStone requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenGetStone");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenGetStone((CCharacter*)pTalk);
	ToLogService("lua", "OpenGetStone completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenTiger(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenTiger failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenTiger requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "OpenTiger");
	if (!pPlayer)
	{
		return LUA_FALSE;
	}
	BOOL bRet = pPlayer->OpenTiger((CCharacter*)pTalk);
	ToLogService("lua", "OpenTiger completed. cha_id={}, npc_id={}, result={}", pChar->GetID(), pTalk->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int OpenHair(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "OpenHair failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "OpenHair requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());

	if (pChar->HasTradeAction())
	{
		char _buf[256];
		if (_snprintf_s(_buf, sizeof(_buf), _TRUNCATE, RES_STRING(GM_CHARSCRIPT_CPP_00011), pChar->GetName()) < 0) _buf[0] = '\0';
		g_logManager.InternalLog(LogLevel::Debug, "common", _buf);
		ToLogService("lua", "OpenHair failed: character already has trade action. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
		return LUA_FALSE;
	}

	pChar->Prl_OpenHair();
	pChar->TradeAction(true);
	ToLogService("lua", "OpenHair completed. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());

	return LUA_TRUE;
}

int Garner2GetWiner(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "Garner2GetWiner failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "Garner2GetWiner requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	auto l_wpk = net::msg::serializeGmGarner2GetOrderCmd();
	pChar->ReflectINFof(pChar, l_wpk);
	ToLogService("lua", "Garner2GetWiner dispatched garner order request. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	return LUA_TRUE;
}

int Garner2RequestReorder(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "Garner2RequestReorder failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "Garner2RequestReorder requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	if (!pChar->m_submap)
	{
		ToLogService("lua", "Garner2RequestReorder failed: null submap. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
		return LUA_FALSE;
	}

	CCharacter* pCha = pChar->m_submap->FindCharacter(pTalk->GetID(), pChar->GetShape().centre);
	if (pCha == NULL)
	{
		ToLogService("lua", "Garner2RequestReorder failed: npc not found in submap. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
		return LUA_FALSE;
	}
	ToLogService("lua", "Garner2RequestReorder resolved npc context. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());

	CCharacter* pMainCha = pChar->GetPlyMainCha();
	if (!pMainCha)
	{
		ToLogService("lua", "Garner2RequestReorder failed: main character context missing. cha_id={}", pChar->GetID());
		return LUA_FALSE;
	}

	short sItemID = kReorderTokenID;
	short pos = -1;
	USHORT sNum = pMainCha->m_CKitbag.GetCapacity();
	SItemGrid* pGridCont;
	for (short i = 0; i < sNum; i++)
	{
		pGridCont = pMainCha->m_CKitbag.GetGridContByID(i);
		if (pGridCont)
		{
			if (sItemID == pGridCont->sID)
			{
				pos = i;
				break;
			}
		}
	}
	if (-1 == pos) {
		ToLogService("lua", "Garner2RequestReorder failed: reorder token not found. cha_id={}, item_id={}", pMainCha->GetID(), sItemID);
		pMainCha->SystemNotice(RES_STRING(GM_CHARSCRIPT_CPP_00012));
	}
	else {
		ToLogService("lua", "Garner2RequestReorder issuing reorder command. cha_id={}, item_id={}, slot={}", pMainCha->GetID(), sItemID, pos);
		pMainCha->Cmd_Garner2_Reorder(pos);
	}

	ToLogService("lua", "Garner2RequestReorder completed. cha_id={}, result_slot={}", pMainCha->GetID(), pos);
	return LUA_TRUE;
}

int ListAuction(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "ListAuction failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "ListAuction requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	g_AuctionSystem.ListAuction(pChar, pTalk);
	ToLogService("lua", "ListAuction completed listing. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	return LUA_TRUE;
}

//add by ALLEN 2007-10-19
int StartAuction(int sItemID, const std::string& szName, int sCount, int lBasePrice, int lMinBid)
{
	if (szName.empty()) {
		ToLogService("lua", "StartAuction failed: empty item name. item_id={}", sItemID);
		return LUA_FALSE;
	}
	ToLogService("lua", "StartAuction requested. item_id={}, item_name={}, item_count={}, base_price={}, min_bid={}",
		sItemID, szName, sCount, lBasePrice, lMinBid);

	if (!g_AuctionSystem.StartAuction((short)sItemID, szName, (short)sCount, (uInt)lBasePrice, (uInt)lMinBid))
	{
		ToLogService("lua", "StartAuction failed: auction system rejected request. item_id={}, item_name={}", sItemID, szName);
		return LUA_FALSE;
	}
	else
	{
		ToLogService("lua", "StartAuction completed. item_id={}, item_name={}", sItemID, szName);
		return LUA_TRUE;
	}
}

//add by ALLEN 2007-10-19
int EndAuction(int sItemID)
{
	ToLogService("lua", "EndAuction requested. item_id={}", sItemID);
	if (!g_AuctionSystem.EndAuction((short)sItemID))
	{
		ToLogService("lua", "EndAuction failed: auction system rejected request. item_id={}", sItemID);
		return LUA_FALSE;
	}
	else
	{
		ToLogService("lua", "EndAuction completed. item_id={}", sItemID);
		return LUA_TRUE;
	}
}

int ListChallenge(CCharacter* pChar, mission::CNpc* pTalk)
{
	if (!pChar || !pTalk) {
		ToLogService("lua", "ListChallenge failed: invalid character or npc context.");
		return LUA_FALSE;
	}
	ToLogService("lua", "ListChallenge requested. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	game_db.ListChallenge(pChar);
	ToLogService("lua", "ListChallenge completed request. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
	return LUA_TRUE;
}

int HasGuildLevel(CCharacter* pChar, int byLevel)
{
	if (!pChar) {
		ToLogService("lua", "HasGuildLevel failed: null character. level={}", byLevel);
		return LUA_FALSE;
	}
	ToLogService("lua", "HasGuildLevel requested. cha_id={}, level={}", pChar->GetID(), byLevel);
	BOOL bRet = game_db.HasGuildLevel(pChar, (BYTE)byLevel);
	ToLogService("lua", "HasGuildLevel completed. cha_id={}, level={}, result={}", pChar->GetID(), byLevel, bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int IsTeamLeader(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "IsTeamLeader failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "IsTeamLeader requested. cha_id={}", pChar->GetID());
	BOOL bRet = pChar->IsTeamLeader() ? TRUE : FALSE;
	ToLogService("lua", "IsTeamLeader completed. cha_id={}, result={}", pChar->GetID(), bRet ? 1 : 0);
	return bRet ? LUA_TRUE : LUA_FALSE;
}

int GetChaBody(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "GetChaBody failed: null character.");
		return 0;
	}
	ToLogService("lua", "GetChaBody requested. cha_id={}", pChar->GetID());
	ToLogService("lua", "GetChaBody succeeded. cha_id={}, body_type={}", pChar->GetID(), pChar->m_SChaPart.sTypeID);
	return (int)pChar->m_SChaPart.sTypeID;
}

int GetMapActivePlayer(SubMap* pSubMap)
{
	if (!pSubMap) {
		ToLogService("lua", "GetMapActivePlayer failed: null submap.");
		return 0;
	}
	ToLogService("lua", "GetMapActivePlayer requested.");
	ToLogService("lua", "GetMapActivePlayer succeeded. active_player_count={}", pSubMap->GetActivePlayer());
	return (int)pSubMap->GetActivePlayer();
}

int DealAllActivePlayerInMap(SubMap* pSubMap, const std::string& pfunctionname)
{
	if (!pSubMap) {
		ToLogService("lua", "DealAllActivePlayerInMap failed: null submap. function_name={}", pfunctionname);
		return LUA_FALSE;
	}
	string strfun(pfunctionname);
	ToLogService("lua", "DealAllActivePlayerInMap requested. function_name={}", strfun);
	pSubMap->DealActivePlayer(strfun);
	ToLogService("lua", "DealAllActivePlayerInMap completed dispatch. function_name={}", strfun);
	return LUA_TRUE;
}

int GetMapPlayer(SubMap* pSubMap)
{
	if (!pSubMap) {
		ToLogService("lua", "GetMapPlayer failed: null submap.");
		return 0;
	}
	ToLogService("lua", "GetMapPlayer requested.");
	ToLogService("lua", "GetMapPlayer succeeded. player_count={}", pSubMap->GetPlayerNum());
	return (int)pSubMap->GetPlayerNum();
}

int DealAllPlayerInMap(SubMap* pSubMap, const std::string& pfunctionname)
{
	if (!pSubMap) {
		ToLogService("lua", "DealAllPlayerInMap failed: null submap. function_name={}", pfunctionname);
		return LUA_FALSE;
	}
	string strfun(pfunctionname);
	ToLogService("lua", "DealAllPlayerInMap requested. function_name={}", strfun);
	pSubMap->DealPlayer(strfun);
	ToLogService("lua", "DealAllPlayerInMap completed dispatch. function_name={}", strfun);
	return LUA_TRUE;
}

int IsGarnerWiner(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "IsGarnerWiner failed: null character.");
		return 0;
	}
	ToLogService("lua", "IsGarnerWiner requested. cha_id={}", pChar->GetID());
	if (pChar->IsPlayerCha())
	{
		CPlayer* pPlayer = GetRequiredPlayer(pChar, "IsGarnerWiner");
		if (!pPlayer)
		{
			return 0;
		}
		ToLogService("lua", "IsGarnerWiner succeeded for player character. cha_id={}, result={}",
			pChar->GetID(), pPlayer->IsGarnerWiner() ? 1 : 0);
		return (int)pPlayer->IsGarnerWiner();
	}
	ToLogService("lua", "IsGarnerWiner completed: target is not player character. cha_id={}", pChar->GetID());
	return 0;
}

int IsItemValid(int sItemID)
{
	ToLogService("lua", "IsItemValid requested. item_id={}", sItemID);
	CItemRecord* pItem = GetItemRecordInfo((short)sItemID);
	if (pItem == NULL)
	{
		ToLogService("lua", "IsItemValid failed: item record not found. item_id={}", sItemID);
		return LUA_FALSE;
	}
	ToLogService("lua", "IsItemValid completed. item_id={}, result=1", sItemID);
	return LUA_TRUE;
}

SItemGrid* GetItemP(CCharacter* pCha, int sPosID)
{
	if (!pCha) {
		ToLogService("lua", "GetItemP failed: null character. pos_id={}", sPosID);
		return nullptr;
	}
	ToLogService("lua", "GetItemP requested. cha_id={}, pos_id={}", pCha->GetID(), sPosID);
	SItemGrid* pItem = pCha->m_CKitbag.GetGridContByID((short)sPosID);
	ToLogService("lua", "GetItemP completed. cha_id={}, pos_id={}, has_item={}", pCha->GetID(), sPosID, pItem ? 1 : 0);
	return pItem;
}

SItemGrid* GetEquipItemP(CCharacter* pCha, int sPosID)
{
	if (!pCha) {
		ToLogService("lua", "GetEquipItemP failed: null character. pos_id={}", sPosID);
		return nullptr;
	}
	ToLogService("lua", "GetEquipItemP requested. cha_id={}, pos_id={}", pCha->GetID(), sPosID);
	SItemGrid* pItem = pCha->GetEquipItem((short)sPosID);
	ToLogService("lua", "GetEquipItemP completed. cha_id={}, pos_id={}, has_item={}", pCha->GetID(), sPosID, pItem ? 1 : 0);
	return pItem;
}

int IsInTeam(CCharacter* pChar)
{
	if (!pChar) {
		ToLogService("lua", "IsInTeam failed: null character.");
		return 0;
	}
	ToLogService("lua", "IsInTeam requested. cha_id={}", pChar->GetID());
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "IsInTeam");
	if (!pPlayer)
	{
		return 0;
	}
	int result = pPlayer->HasTeam() ? 1 : 0;
	ToLogService("lua", "IsInTeam completed. cha_id={}, result={}", pChar->GetID(), result);
	return result;
}

int HasTeammate(CCharacter* pChar, int bHigherArg, int dLevel)
{
	if (!pChar) {
		ToLogService("lua", "HasTeammate failed: null character. higher_flag={}, delta_level={}", bHigherArg, dLevel);
		return 0;
	}
	ToLogService("lua", "HasTeammate requested. cha_id={}, higher_flag={}, delta_level={}", pChar->GetID(), bHigherArg, dLevel);
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "HasTeammate");
	if (!pPlayer)
	{
		return 0;
	}
	bool bHigher = (bHigherArg == 1);

	int ret = 0;
	if (!pPlayer->HasTeam())
	{
		ret = 0;
	}
	else
	{
		CPlayer* pTeamMember = NULL;
		short sLevel = (short)(pChar->GetLevel());
		pPlayer->BeginGetTeamPly();
		while (pTeamMember = pPlayer->GetNextTeamPly())
		{
			CCharacter* pTeamMainCha = pTeamMember ? pTeamMember->GetMainCha() : nullptr;
			if (!pTeamMainCha)
			{
				continue;
			}
			if (bHigher)
			{
				if (pTeamMainCha->GetLevel() >= (sLevel + (short)dLevel))
				{
					ret = 1;
					break;
				}
			}
			else
			{
				if (pTeamMainCha->GetLevel() <= (sLevel - (short)dLevel))
				{
					ret = 1;
					break;
				}
			}
		}
	}

	ToLogService("lua", "HasTeammate completed. cha_id={}, higher_flag={}, delta_level={}, result={}",
		pChar->GetID(), bHigher ? 1 : 0, dLevel, ret);
	return ret;
}

int SetCopySpecialInter(SubMap* pSubMap, int Interal)
{
	if (!pSubMap) {
		ToLogService("lua", "SetCopySpecialInter failed: null submap. interval={}", Interal);
		return LUA_FALSE;
	}
	ToLogService("lua", "SetCopySpecialInter requested. interval={}", Interal);
	pSubMap->SetSpecialInter(Interal);
	ToLogService("lua", "SetCopySpecialInter completed. interval={}", Interal);
	return LUA_TRUE;
}

int AddCreditX(CCharacter* pCha, int lCredit)
{
	if (!pCha) {
		ToLogService("lua", "AddCreditX failed: null character. credit_delta={}", lCredit);
		return LUA_FALSE;
	}
	ToLogService("lua", "AddCreditX requested. cha_id={}, credit_delta={}", pCha->GetID(), lCredit);
	pCha->SetCredit((long)pCha->GetCredit() + (long)lCredit);
	pCha->SynAttr(enumATTRSYN_TASK);
	ToLogService("lua", "AddCreditX completed. cha_id={}, credit_delta={}, final_credit={}",
		pCha->GetID(), lCredit, pCha->GetCredit());
	return LUA_TRUE;
}

int AddMasterCredit(CCharacter* pCha, int nCredit)
{
	if (!pCha) {
		ToLogService("lua", "AddMasterCredit failed: null character. credit_delta={}", nCredit);
		return LUA_FALSE;
	}
	ToLogService("lua", "AddMasterCredit requested. cha_id={}, credit_delta={}", pCha->GetID(), nCredit);
	pCha->AddMasterCredit(nCredit);
	ToLogService("lua", "AddMasterCredit completed. cha_id={}, credit_delta={}", pCha->GetID(), nCredit);
	return LUA_TRUE;
}

int DelCredit(CCharacter* pCha, int lCredit)
{
	if (!pCha) {
		ToLogService("lua", "DelCredit failed: null character. credit_delta={}", lCredit);
		return LUA_FALSE;
	}
	ToLogService("lua", "DelCredit requested. cha_id={}, credit_delta={}", pCha->GetID(), lCredit);
	long lCreditFinal = ((long)pCha->GetCredit() - (long)lCredit >= 0) ? ((long)pCha->GetCredit() - (long)lCredit) : 0;
	pCha->SetCredit(lCreditFinal);
	pCha->SynAttr(enumATTRSYN_TASK);
	ToLogService("lua", "DelCredit completed. cha_id={}, credit_delta={}, final_credit={}", pCha->GetID(), lCredit, lCreditFinal);
	return LUA_TRUE;
}

int GetCredit(CCharacter* pCha)
{
	if (!pCha) {
		ToLogService("lua", "GetCredit failed: null character.");
		return 0;
	}
	ToLogService("lua", "GetCredit requested. cha_id={}", pCha->GetID());
	ToLogService("lua", "GetCredit succeeded. cha_id={}, credit={}", pCha->GetID(), pCha->GetCredit());
	return (int)(long)pCha->GetCredit();
}

int HasMaster(CCharacter* pCha)
{
	if (!pCha) {
		ToLogService("lua", "HasMaster failed: null character.");
		return LUA_FALSE;
	}
	ToLogService("lua", "HasMaster requested. cha_id={}", pCha->GetID());
	int result = (pCha->GetMasterDBID() == 0) ? LUA_FALSE : LUA_TRUE;
	ToLogService("lua", "HasMaster completed. cha_id={}, result={}", pCha->GetID(), result);
	return result;
}

int GetMasterID(CCharacter* pCha)
{
	if (!pCha) {
		ToLogService("lua", "GetMasterID failed: null character.");
		return 0;
	}
	ToLogService("lua", "GetMasterID requested. cha_id={}", pCha->GetID());
	ToLogService("lua", "GetMasterID succeeded. cha_id={}, master_dbid={}", pCha->GetID(), pCha->GetMasterDBID());
	return (int)pCha->GetMasterDBID();
}

// GetRoleByID returns lightuserdata -- keep as raw
int GetRoleByID_raw(lua_State* L)
{
	BOOL bValid = lua_gettop(L) == 1 && lua_isnumber(L, 1);
	if (!bValid)
	{
		ToLogService("lua", "GetRoleByID_raw failed: invalid parameter signature. param_count={}", lua_gettop(L));
		E_LUAPARAM;
		return 0;
	}
	DWORD dwChaDBID = (DWORD)lua_tonumber(L, 1);
	ToLogService("lua", "GetRoleByID_raw resolving player by dbid. cha_dbid={}", dwChaDBID);
	CPlayer* pPlayer = g_pGameApp->GetPlayerByDBID(dwChaDBID);
	if (pPlayer)
	{
		CCharacter* pCha = (CCharacter*)pPlayer->GetMainCha();
		ToLogService("lua", "GetRoleByID_raw succeeded. cha_dbid={}, cha_id={}", dwChaDBID, pCha ? pCha->GetID() : 0);
		luabridge::push(L, static_cast<CCharacter*>(pCha));
		return 1;
	}
	ToLogService("lua", "GetRoleByID_raw failed: player not found by dbid. cha_dbid={}", dwChaDBID);
	return 0;
}

int LifeSkillBegin(CCharacter* pChar, mission::CNpc* pTalk, int ltype)
{
	if (!pChar || !pTalk) return LUA_FALSE;
	ToLogService("lua", "LifeSkillBegin requested. cha_id={}, npc_id={}, life_type={}", pChar->GetID(), pTalk->GetID(), ltype);
	if (!pChar->m_submap)
	{
		ToLogService("lua", "LifeSkillBegin failed: null submap. cha_id={}, npc_id={}", pChar->GetID(), pTalk->GetID());
		return LUA_FALSE;
	}

	CCharacter* pCha = pChar->m_submap->FindCharacter(pTalk->GetID(), pChar->GetShape().centre);
	if (pCha == NULL)
	{
		return LUA_FALSE;
	}

	if (pChar->m_CKitbag.IsPwdLocked())
	{
		pChar->SystemNotice(RES_STRING(GM_CHARSCRIPT_CPP_00013));
		return LUA_TRUE;
	}

	if (pChar->IsReadBook())
	{
		pChar->SystemNotice(RES_STRING(GM_CHARSCRIPT_CPP_00014));
		return LUA_TRUE;
	}

	pChar->ForgeAction();
	auto l_wpk = net::msg::serialize(net::msg::McLifeSkillShowMessage{(long)ltype});
	pChar->ReflectINFof(pChar, l_wpk);
	return LUA_TRUE;
}

int ClearAllSubMapCha(SubMap* pSubmap)
{
	ToLogService("lua", "ClearAllSubMapCha requested. has_submap={}", pSubmap ? 1 : 0);
	if (pSubmap)
	{
		pSubmap->ClearAllCha();
	}
	return LUA_TRUE;
}

int ClearAllSubMapMonster(SubMap* pSubmap)
{
	ToLogService("lua", "ClearAllSubMapMonster requested. has_submap={}", pSubmap ? 1 : 0);
	if (pSubmap)
	{
		pSubmap->ClearAllMonster();
	}
	return LUA_TRUE;
}

int ClearFightSkill(CCharacter* pChar, int skillID)
{
	ToLogService("lua", "ClearFightSkill requested. cha_id={}, skill_id={}", pChar ? pChar->GetID() : 0, skillID);
	if (!pChar) return 0;

	pChar->m_CSkillBag.SetChangeFlag(false);
	CSkillRecord* pCSkill = GetSkillRecordInfo(skillID);
	if (!pCSkill || (pCSkill->chFightType != enumSKILL_FIGHT) || !pCSkill->IsShow())
	{
		return 0;
	}

	SSkillGrid* pSkillGrid = pChar->m_CSkillBag.GetSkillContByID(skillID);
	if (!pSkillGrid)
	{
		return 0;
	}

	const auto skillPoint = pSkillGrid->chLv;
	if (!pChar->m_CSkillBag.Del(skillID))
	{
		return 0;
	}

	pChar->SkillRefresh();
	pChar->SynSkillBag(enumSYN_SKILLBAG_MODI);
	return (int)skillPoint;
}

int ClearAllFightSkill(CCharacter* pChar)
{
	ToLogService("lua", "ClearAllFightSkill requested. cha_id={}", pChar ? pChar->GetID() : 0);
	if (!pChar) return 0;

	pChar->m_CSkillBag.SetChangeFlag(false);

	int nSkillPoint{ 0 };
	{
		for (auto i = pChar->m_CSkillBag.GetSkillNum(); i-- > 0;)
		{
			auto skill = pChar->m_CSkillBag.GetSkillContByNum(i);
			if (!skill)
			{
				continue;
			}

			auto skillrecord = GetSkillRecordInfo(skill->sID);
			if (!skillrecord || skillrecord->chFightType != enumSKILL_FIGHT || !skillrecord->IsShow())
			{
				continue;
			}

			const auto skillLv = skill->chLv;
			if (pChar->m_CSkillBag.Del(skill->sID))
			{
				nSkillPoint += skillLv;
			}
		}
	}

	pChar->SkillRefresh();
	pChar->SynSkillBag(enumSYN_SKILLBAG_MODI);
	return nSkillPoint;
}

void RefreshCha(CCharacter* pChar)
{
	ToLogService("lua", "RefreshCha requested. cha_id={}", pChar ? pChar->GetID() : 0);
	if (!pChar) {
		ToLogService("lua", "RefreshCha skipped: null character.");
		return;
	}
	ToLogService("lua", "RefreshCha syncing base state. cha_id={}", pChar->GetID());

	pChar->SynSkillStateToEyeshot();
	pChar->SynKitbagNew(enumSYN_KITBAG_EQUIP);

	g_luaAPI.Call("AttrRecheck", pChar);
	if (pChar->GetPlayer())
	{
		ToLogService("lua", "RefreshCha refreshing boat attributes. cha_id={}", pChar->GetID());
		pChar->GetPlayer()->RefreshBoatAttr();
		pChar->SyncBoatAttr(enumATTRSYN_ITEM_MEDICINE);
	}
	else {
		ToLogService("lua", "RefreshCha skipped boat refresh: missing player context. cha_id={}", pChar->GetID());
	}
	pChar->SynAttrToSelf(enumATTRSYN_ITEM_MEDICINE);
	ToLogService("lua", "RefreshCha completed. cha_id={}", pChar->GetID());
}

void ChangeJob(CCharacter* pChar, int lJob)
{
	ToLogService("lua", "ChangeJob requested. cha_id={}, job_id={}", pChar ? pChar->GetID() : 0, lJob);
	if (!pChar) {
		ToLogService("lua", "ChangeJob skipped: null character. job_id={}", lJob);
		return;
	}
	ToLogService("lua", "ChangeJob applying job change. cha_id={}, job_id={}", pChar->GetID(), lJob);

	pChar->m_CChaAttr.ResetChangeFlag();
	pChar->setAttr(ATTR_JOB, (long)lJob);
	pChar->SetBoatAttrChangeFlag(false);
	g_luaAPI.Call("AttrRecheck", pChar);
	if (pChar->GetPlayer())
	{
		ToLogService("lua", "ChangeJob refreshing boat attributes after job change. cha_id={}, job_id={}", pChar->GetID(), lJob);
		pChar->GetPlayer()->RefreshBoatAttr();
		pChar->SyncBoatAttr(enumATTRSYN_CHANGE_JOB);
	}
	else {
		ToLogService("lua", "ChangeJob skipped boat refresh: missing player context. cha_id={}, job_id={}", pChar->GetID(), lJob);
	}
	pChar->SynAttrToSelf(enumATTRSYN_CHANGE_JOB);
	ToLogService("lua", "ChangeJob completed. cha_id={}, job_id={}", pChar->GetID(), lJob);
}

int IsChaStall(CCharacter* pChar)
{
	ToLogService("lua", "IsChaStall requested. cha_id={}", pChar ? pChar->GetID() : 0);
	if (!pChar) {
		ToLogService("lua", "IsChaStall failed: null character.");
		return LUA_FALSE;
	}
	if (pChar->GetStallData()) {
		ToLogService("lua", "IsChaStall succeeded: character is in stall mode. cha_id={}", pChar->GetID());
		return LUA_TRUE;
	}
	ToLogService("lua", "IsChaStall completed: character is not in stall mode. cha_id={}", pChar->GetID());
	return LUA_FALSE;
}

std::string GetActName(CCharacter* pChar)
{
	ToLogService("lua", "GetActName requested. cha_id={}", pChar ? pChar->GetID() : 0);
	if (!pChar) {
		ToLogService("lua", "GetActName failed: null character.");
		return "";
	}
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "GetActName");
	if (!pPlayer)
	{
		return "";
	}
	const char* actName = pPlayer->GetActName();
	if (!actName)
	{
		ToLogService("lua", "GetActName failed: null account name. cha_id={}", pChar->GetID());
		return "";
	}
	ToLogService("lua", "GetActName succeeded. cha_id={}, act_name={}", pChar->GetID(), actName ? actName : "");
	return std::string(actName);
}

int GetActID(CCharacter* pChar)
{
	ToLogService("lua", "GetActID requested. cha_id={}", pChar ? pChar->GetID() : 0);
	if (!pChar) {
		ToLogService("lua", "GetActID failed: null character.");
		return 0;
	}
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "GetActID");
	if (!pPlayer)
	{
		return 0;
	}
	ToLogService("lua", "GetActID succeeded. cha_id={}, act_id={}", pChar->GetID(), pPlayer->GetDBActId());
	return (int)pPlayer->GetDBActId();
}

int GetExpState(CCharacter* pCha)
{
	ToLogService("lua", "GetExpState requested. cha_id={}", pCha ? pCha->GetID() : 0);
	if (!pCha) {
		ToLogService("lua", "GetExpState failed: null character.");
		return 0;
	}
	ToLogService("lua", "GetExpState succeeded. cha_id={}, exp_state={}", pCha->GetID(), pCha->GetExpScale());
	return (int)pCha->GetExpScale();
}

int KillCha(CCharacter* pCha)
{
	ToLogService("lua", "KillCha requested. cha_id={}", pCha ? pCha->GetID() : 0);
	if (!pCha) {
		ToLogService("lua", "KillCha failed: null character.");
		return 0;
	}
	if (pCha->IsPlayerCha())
	{
		ToLogService("lua", "KillCha skipped: target is player character. cha_id={}", pCha->GetID());
		return 0;
	}
	else
	{
		ToLogService("lua", "KillCha freeing non-player character. cha_id={}", pCha->GetID());
		pCha->Free();
		ToLogService("lua", "KillCha completed free operation. cha_id={}", pCha->GetID());
		return 1;
	}
}

// kong@pkodev.net 09.22.2017
int GetGmLv(CCharacter* pCha)
{
	ToLogService("lua", "GetGmLv requested. cha_id={}", pCha ? pCha->GetID() : 0);
	if (!pCha) {
		ToLogService("lua", "GetGmLv failed: null character.");
		return 0;
	}
	CPlayer* pPlayer = GetRequiredPlayer(pCha, "GetGmLv");
	if (!pPlayer)
	{
		return 0;
	}
	ToLogService("lua", "GetGmLv succeeded. cha_id={}, gm_level={}", pCha->GetID(), pPlayer->GetGMLev());
	return (int)pPlayer->GetGMLev();
}

void SetGmLv(CCharacter* pCha, int gmLv)
{
	ToLogService("lua", "SetGmLv requested. cha_id={}, gm_level={}", pCha ? pCha->GetID() : 0, gmLv);
	if (!pCha) {
		ToLogService("lua", "SetGmLv skipped: null character. gm_level={}", gmLv);
		return;
	}
	ToLogService("lua", "SetGmLv applying GM level. cha_id={}, gm_level={}", pCha->GetID(), gmLv);
	CPlayer* pPlayer = GetRequiredPlayer(pCha, "SetGmLv");
	if (!pPlayer)
	{
		return;
	}
	CCharacter* pMainCha = pPlayer->GetMainCha();
	if (!pMainCha)
	{
		ToLogService("lua", "SetGmLv skipped: main character context missing. cha_id={}, gm_level={}", pCha->GetID(), gmLv);
		return;
	}
	pPlayer->SetGMLev(gmLv);
	Square& chaPos = (Square&)pCha->GetShape();
	ToLogService("lua", "SetGmLv re-entering map after GM level change. cha_id={}, gm_level={}, map_id={}",
		pCha->GetID(), gmLv, pCha->GetBirthMap());
	pMainCha->Cmd_EnterMap(pCha->GetBirthMap(), -1, chaPos.centre.x, chaPos.centre.y, 0);
	game_db.SaveGmLv(pPlayer);
	ToLogService("lua", "SetGmLv persisted GM level. cha_id={}, gm_level={}", pCha->GetID(), gmLv);
}

void RequestClientPin(CCharacter* pCha, int action)
{
	ToLogService("lua", "RequestClientPin requested. cha_id={}, action={}", pCha ? pCha->GetID() : 0, action);
	if (!pCha) {
		ToLogService("lua", "RequestClientPin skipped: null character. action={}", action);
		return;
	}
	ToLogService("lua", "RequestClientPin requesting client pin. cha_id={}, action={}", pCha->GetID(), action);
	pCha->requestType = (char)action;
	pCha->requestPos.centre.x = pCha->GetShape().centre.x;
	pCha->requestPos.centre.y = pCha->GetShape().centre.y;
	auto l_wpk = net::msg::serializeMcRequestPinCmd();
	pCha->ReflectINFof(pCha, l_wpk);
	ToLogService("lua", "RequestClientPin dispatched pin packet. cha_id={}, action={}", pCha->GetID(), action);
}

// DealAllInGuild has variable args (2 or 3) with dynamic type checking -- keep as raw
int DealAllInGuild_raw(lua_State* L) {
	ToLogService("lua", "DealAllInGuild_raw requested. param_count={}", lua_gettop(L));
	BOOL bValid = ((lua_gettop(L) == 3 && lua_isstring(L, 3)) || lua_gettop(L) == 2) && lua_isstring(L, 2) && lua_isnumber(L, 1);
	if (!bValid) {
		ToLogService("lua", "DealAllInGuild_raw failed: invalid parameter signature. param_count={}", lua_gettop(L));
		PARAM_ERROR
		return 0;
	}
	int guildID = (int)lua_tonumber(L, 1);
	const char* luaFunc = lua_tostring(L, 2);
	ToLogService("lua", "DealAllInGuild_raw dispatching guild broadcast. guild_id={}, lua_func={}, has_param={}",
		guildID, luaFunc ? luaFunc : "", lua_isstring(L, 3) ? 1 : 0);

	if (lua_isstring(L, 3)) {
		const char* luaParam = lua_tostring(L, 3);
		ToLogService("lua", "DealAllInGuild_raw using explicit parameter payload. guild_id={}, lua_func={}, lua_param={}",
			guildID, luaFunc ? luaFunc : "", luaParam ? luaParam : "");
		g_pGameApp->DealAllInGuild(guildID, luaFunc, luaParam);
	}
	else {
		ToLogService("lua", "DealAllInGuild_raw using empty parameter payload. guild_id={}, lua_func={}",
			guildID, luaFunc ? luaFunc : "");
		g_pGameApp->DealAllInGuild(guildID, luaFunc, "");
	}

	ToLogService("lua", "DealAllInGuild_raw completed guild broadcast dispatch. guild_id={}, lua_func={}",
		guildID, luaFunc ? luaFunc : "");
	return 0;
}

// GetPlayerByName returns lightuserdata -- keep as raw
int GetPlayerByName_raw(lua_State* L) {
	ToLogService("lua", "GetPlayerByName_raw requested. param_count={}", lua_gettop(L));
	BOOL bValid = (lua_gettop(L) == 1 && lua_isstring(L, 1));
	if (!bValid) {
		ToLogService("lua", "GetPlayerByName_raw failed: invalid parameter signature. param_count={}", lua_gettop(L));
		PARAM_ERROR
		return 0;
	}
	const char* chaName = lua_tostring(L, 1);
	CCharacter* pCha = g_pGameApp->FindPlayerChaByNameLua(chaName);
	if (pCha) {
		ToLogService("lua", "GetPlayerByName_raw succeeded. cha_name={}, cha_id={}", chaName ? chaName : "", pCha->GetID());
		luabridge::push(L, static_cast<CCharacter*>(pCha));
		return 1;
	}
	ToLogService("lua", "GetPlayerByName_raw failed: player not found by name. cha_name={}", chaName ? chaName : "");
	return 0;
}

// GetPlayerByActName returns variable number of lightuserdata (1-3) -- keep as raw
int GetPlayerByActName_raw(lua_State* L) {
	ToLogService("lua", "GetPlayerByActName_raw requested. param_count={}", lua_gettop(L));
	BOOL bValid = (lua_gettop(L) == 1 && lua_isstring(L, 1));
	if (!bValid) {
		ToLogService("lua", "GetPlayerByActName_raw failed: invalid parameter signature. param_count={}", lua_gettop(L));
		PARAM_ERROR
		return 0;
	}
	const char* chaName = lua_tostring(L, 1);
	CCharacter* pChas[3];
	int count = g_pGameApp->FindPlayerChaByActNameLua(chaName, pChas);
	ToLogService("lua", "GetPlayerByActName_raw resolved account-name lookup. act_name={}, match_count={}",
		chaName ? chaName : "", count);
	if (count > 0) {
		for (int i = 0; i < count; i++) {
			ToLogService("lua", "GetPlayerByActName_raw pushing matched character. act_name={}, index={}, cha_id={}",
				chaName ? chaName : "", i, pChas[i] ? pChas[i]->GetID() : 0);
			luabridge::push(L, static_cast<CCharacter*>(pChas[i]));
		}
		ToLogService("lua", "GetPlayerByActName_raw succeeded. act_name={}, pushed_count={}", chaName ? chaName : "", count);
		return count;
	}
	ToLogService("lua", "GetPlayerByActName_raw failed: no characters found by account name. act_name={}", chaName ? chaName : "");
	return 0;
}

int GetItemQuantity(SItemGrid* pSItem)
{
	ToLogService("lua", "GetItemQuantity requested. item_id={}, db_id={}", pSItem ? pSItem->sID : 0, pSItem ? pSItem->dwDBID : 0);
	if (!pSItem) {
		ToLogService("lua", "GetItemQuantity failed: null item pointer.");
		return 0;
	}
	ToLogService("lua", "GetItemQuantity succeeded. item_id={}, db_id={}, quantity={}", pSItem->sID, pSItem->dwDBID, pSItem->sNum);
	return (int)pSItem->sNum;
}

int GetOriginalChaTypeID(CCharacter* pCha)
{
	ToLogService("lua", "GetOriginalChaTypeID requested. cha_id={}", pCha ? pCha->GetID() : 0);
	if (!pCha) {
		ToLogService("lua", "GetOriginalChaTypeID failed: null character.");
		return 0;
	}
	ToLogService("lua", "GetOriginalChaTypeID succeeded. cha_id={}, original_type_id={}", pCha->GetID(), pCha->GetIcon());
	return (int)pCha->GetIcon();
}

void TransformCha(CCharacter* pAtt, int mID)
{
	ToLogService("lua", "TransformCha requested. cha_id={}, target_type_id={}", pAtt ? pAtt->GetID() : 0, mID);
	if (!pAtt) {
		ToLogService("lua", "TransformCha skipped: null character. target_type_id={}", mID);
		return;
	}
	ToLogService("lua", "TransformCha applying transformation. cha_id={}, target_type_id={}", pAtt->GetID(), mID);
	CPlayer* pPlayer = GetRequiredPlayer(pAtt, "TransformCha");
	if (!pPlayer)
	{
		return;
	}
	CCharacter* pMainCha = pPlayer->GetMainCha();
	if (!pMainCha)
	{
		ToLogService("lua", "TransformCha skipped: main character context missing. cha_id={}, target_type_id={}", pAtt->GetID(), mID);
		return;
	}
	Square& chaPos = (Square&)pAtt->GetShape();
	pAtt->m_SChaPart.sTypeID = (short)mID;
	pAtt->m_cat = (short)mID;
	pMainCha->Cmd_EnterMap(pAtt->GetBirthMap(), -1, chaPos.centre.x, chaPos.centre.y, 0);
	ToLogService("lua", "TransformCha completed transformation re-enter. cha_id={}, target_type_id={}, map_id={}",
		pAtt->GetID(), mID, pAtt->GetBirthMap());
}

// GetOnlineCount uses BEGINGETGATE / GETNEXTGATE macros -- keep as raw
int GetOnlineCount_raw(lua_State* pLS) {
	ToLogService("lua", "GetOnlineCount_raw requested.");
	BEGINGETGATE();
	GateServer* pGateServer;

	int nCount = 0;
	ToLogService("lua", "GetOnlineCount_raw starting gate player count accumulation.");
	while (pGateServer = GETNEXTGATE()) {
		nCount += GETPLAYERCOUNT(pGateServer);
		ToLogService("lua", "GetOnlineCount_raw accumulated gate player count. running_total={}", nCount);
	}

	ToLogService("lua", "GetOnlineCount_raw completed. online_count={}", nCount);
	lua_pushnumber(pLS, nCount);
	return 1;
}

void PopupNotice(CCharacter* pChar, const std::string& pszData)
{
	ToLogService("lua", "PopupNotice requested. cha_id={}, message_size={}", pChar ? pChar->GetID() : 0, pszData.size());
	if (!pChar) {
		ToLogService("lua", "PopupNotice skipped: null character. message_size={}", pszData.size());
		return;
	}
	ToLogService("lua", "PopupNotice sending notice. cha_id={}, message_size={}", pChar->GetID(), pszData.size());
	pChar->PopupNotice(pszData.c_str());
}

void BanActRole(CCharacter* pChar)
{
	ToLogService("lua", "BanActRole requested. cha_id={}", pChar ? pChar->GetID() : 0);
	if (!pChar) {
		ToLogService("lua", "BanActRole skipped: null character.");
		return;
	}
	CPlayer* pPlayer = GetRequiredPlayer(pChar, "BanActRole");
	if (!pPlayer)
	{
		return;
	}
	const char* actName = pPlayer->GetActName();
	if (actName == NULL) {
		ToLogService("lua", "BanActRole skipped: account name is null. cha_id={}", pChar->GetID());
		return;
	}
	ToLogService("lua", "BanActRole banning account by character. cha_id={}, act_name={}", pChar->GetID(), actName);
	KICKPLAYER(pPlayer, 1);
	g_pGameApp->BanAccount(actName);
}

void BanActName(const std::string& actName)
{
	ToLogService("lua", "BanActName requested. act_name={}", actName);
	ToLogService("lua", "BanActName banning account by explicit name. act_name={}", actName);
	g_pGameApp->BanAccount(actName.c_str());
}

void UnbanAct(const std::string& actName)
{
	ToLogService("lua", "UnbanAct requested. act_name={}", actName);
	ToLogService("lua", "UnbanAct removing account ban. act_name={}", actName);
	g_pGameApp->UnbanAccount(actName.c_str());
}

void ColourNotice(CCharacter* pChar, int rgb, const std::string& pszData)
{
	ToLogService("lua", "ColourNotice requested. cha_id={}, rgb={}, message_size={}", pChar ? pChar->GetID() : 0, rgb, pszData.size());
	if (!pChar) {
		ToLogService("lua", "ColourNotice skipped: null character. rgb={}, message_size={}", rgb, pszData.size());
		return;
	}
	ToLogService("lua", "ColourNotice sending coloured notice. cha_id={}, rgb={}, message_size={}",
		pChar->GetID(), rgb, pszData.size());
	pChar->ColourNotice((DWORD)rgb, pszData.c_str());
}

//send daily buff packet info to client
void SendDailyBuffInfo(CCharacter* pChar, const std::string& imgName, const std::string& LabelInfo)
{
	ToLogService("lua", "SendDailyBuffInfo requested. cha_id={}, image_name={}, label_size={}",
		pChar ? pChar->GetID() : 0, imgName, LabelInfo.size());
	if (!pChar) {
		ToLogService("lua", "SendDailyBuffInfo skipped: null character. image_name={}, label_size={}",
			imgName, LabelInfo.size());
		return;
	}
	ToLogService("lua", "SendDailyBuffInfo sending daily buff info. cha_id={}, image_name={}, label_size={}",
		pChar->GetID(), imgName, LabelInfo.size());
	auto l_wpk = net::msg::serialize(net::msg::McDailyBuffInfoMessage{imgName.c_str(), LabelInfo.c_str()});
	pChar->ReflectINFof(pChar, l_wpk);
}

//force data save @mothannakh
void ForcePlayerSave(CCharacter* pChar)
{
	ToLogService("lua", "ForcePlayerSave requested. cha_id={}", pChar ? pChar->GetID() : 0);
	if (!pChar) {
		ToLogService("lua", "ForcePlayerSave skipped: null character.");
		return;
	}
	ToLogService("lua", "ForcePlayerSave saving player immediately. cha_id={}", pChar->GetID());
	game_db.SavePlayer(pChar->GetPlayer(), enumSAVE_TYPE_TIMER);
}

// String2Item has variable args (2 or 3) with different behavior -- keep as raw
int String2Item_raw(lua_State* L) {
	ToLogService("lua", "String2Item_raw requested. param_count={}", lua_gettop(L));
	if (!((lua_gettop(L) == 2 || (lua_gettop(L) == 3 && lua_isnumber(L, 3))) && lua_islightuserdata(L, 1) && lua_isstring(L, 2))) {
		ToLogService("lua", "String2Item_raw failed: invalid parameter signature. param_count={}", lua_gettop(L));
		return 0;
	}
	auto pCharResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCharResult) { ToLogService("lua", "String2Item_raw failed: unable to read character userdata."); PARAM_ERROR return 0; }
	CCharacter* pChar = *pCharResult;
	if (!pChar)
	{
		ToLogService("lua", "String2Item_raw failed: null character userdata.");
		return 0;
	}
	const char* pszData = lua_tostring(L, 2);
	SItemGrid SGridCont;
	String2Item(pszData, &SGridCont);
	short gridID = defKITBAG_DEFPUSH_POS;
	ToLogService("lua", "String2Item_raw parsed item payload. cha_id={}, item_id={}, item_count={}, db_id={}, temp_bag={}",
		pChar ? pChar->GetID() : 0, SGridCont.sID, SGridCont.sNum, SGridCont.dwDBID,
		(lua_gettop(L) == 3 && lua_tonumber(L, 3) == 1) ? 1 : 0);

	if (lua_gettop(L) == 3 && lua_tonumber(L, 3) == 1) {
		if (!pChar->m_pCKitbagTmp)
		{
			ToLogService("lua", "String2Item_raw failed: temporary kitbag missing. cha_id={}", pChar->GetID());
			return 0;
		}
		pChar->m_pCKitbagTmp->SetChangeFlag(false);
		Short sPushPos = defKITBAG_DEFPUSH_POS;
		Short sPushRet = pChar->m_pCKitbagTmp->Push(&SGridCont, sPushPos);
		ToLogService("lua", "String2Item_raw pushing item into temporary kitbag. cha_id={}, item_id={}, push_pos={}, push_ret={}",
			pChar ? pChar->GetID() : 0, SGridCont.sID, sPushPos, sPushRet);
		pChar->SynKitbagTmpNew(enumSYN_KITBAG_SYSTEM);
		ToLogService("lua", "String2Item_raw synced temporary kitbag. cha_id={}, item_id={}, push_ret={}",
			pChar ? pChar->GetID() : 0, SGridCont.sID, sPushRet);
	}
	else {
		ToLogService("lua", "String2Item_raw pushing item into main kitbag. cha_id={}, item_id={}, grid_id={}",
			pChar ? pChar->GetID() : 0, SGridCont.sID, gridID);
		pChar->KbPushItem(true, true, &SGridCont, gridID);
		pChar->SynKitbagNew(enumSYN_KITBAG_SYSTEM);
		ToLogService("lua", "String2Item_raw synced main kitbag. cha_id={}, item_id={}, grid_id={}",
			pChar ? pChar->GetID() : 0, SGridCont.sID, gridID);
	}
	ToLogService("lua", "String2Item_raw completed. cha_id={}, item_id={}, item_count={}",
		pChar ? pChar->GetID() : 0, SGridCont.sID, SGridCont.sNum);
	return 1;
}

int SetGlobalRates(int droprate, int exprate)
{
	ToLogService("lua", "SetGlobalRates requested. drop_rate={}, exp_rate={}", droprate, exprate);
	if (!ValidatePositiveRange("SetGlobalRates", "drop_rate", droprate, kMaxScriptRate) ||
		!ValidatePositiveRange("SetGlobalRates", "exp_rate", exprate, kMaxScriptRate))
	{
		return LUA_FALSE;
	}

	ToLogService("lua", "SetGlobalRates applying global rates. drop_rate={}, exp_rate={}", droprate, exprate);
	g_pGameApp->SetGlobalRates((float)droprate, (float)exprate);
	return LUA_TRUE;
}

int GetPlyDropRate(CCharacter* pCha)
{
	ToLogService("lua", "GetPlyDropRate requested. cha_id={}", pCha ? pCha->GetID() : 0);
	if (!pCha) {
		ToLogService("lua", "GetPlyDropRate failed: null character.");
		return 0;
	}
	ToLogService("lua", "GetPlyDropRate succeeded. cha_id={}, drop_rate={}", pCha->GetID(), pCha->GetDropRate());
	return (int)pCha->GetDropRate();
}

int GetPlyExpRate(CCharacter* pCha)
{
	ToLogService("lua", "GetPlyExpRate requested. cha_id={}", pCha ? pCha->GetID() : 0);
	if (!pCha) {
		ToLogService("lua", "GetPlyExpRate failed: null character.");
		return 0;
	}
	ToLogService("lua", "GetPlyExpRate succeeded. cha_id={}, exp_rate={}", pCha->GetID(), pCha->GetExpRate());
	return (int)pCha->GetExpRate();
}

int RemoveOfflineMode(CCharacter* pCha)
{
	ToLogService("lua", "RemoveOfflineMode requested. cha_id={}", pCha ? pCha->GetID() : 0);
	if (!pCha) {
		ToLogService("lua", "RemoveOfflineMode failed: null character.");
		return LUA_FALSE;
	}

	CPlayer* pPly = pCha->GetPlayer();
	if (!pPly) {
		ToLogService("lua", "RemoveOfflineMode failed: missing player context. cha_id={}", pCha->GetID());
		return LUA_FALSE;
	}

	if (!pCha->IsOfflineMode()) {
		ToLogService("lua", "RemoveOfflineMode skipped: character is not in offline mode. cha_id={}", pCha->GetID());
		return LUA_FALSE;
	}

	ToLogService("lua", "RemoveOfflineMode releasing offline-mode player. cha_id={}", pCha->GetID());
	g_pGameApp->ReleaseGamePlayer(pPly);
	return LUA_TRUE;
}

int EnableIGSStore(CCharacter* pCha)
{
	if (!pCha) {
		ToLogService("lua", "EnableIGSStore failed: null character.");
		return LUA_FALSE;
	}

	CCharacter* pMainCha = pCha->GetPlyMainCha();
	if (!pMainCha) {
		ToLogService("lua", "EnableIGSStore failed: missing main character. cha_id={}", pCha->GetID());
		return LUA_FALSE;
	}

	pMainCha->SetStoreEnable(true);
	pMainCha->ResetStoreTime();
	ToLogService("lua", "EnableIGSStore succeeded. cha_id={}", pMainCha->GetID());
	return LUA_TRUE;
}

BOOL RegisterCharScript()
{
	std::optional<LuaExecutionGuard> luaGuard;
	if (!LuaExecutionGuard::IsActiveOnCurrentThread())
	{
		luaGuard.emplace("RegisterCharScript");
		if (!luaGuard->Entered())
			return FALSE;
	}

	lua_State* L = g_pLuaState;
	if (!L)
	{
		ToLogService("lua", LogLevel::Error, "RegisterCharScript skipped because Lua state is null");
		return FALSE;
	}
	ToLogService("lua", "RegisterCharScript start.");

	// Raw lua_CFunction registrations (varargs / special return)
	// LG is defined in lua_gamectrl.h as LG_raw
	lua_register(L, "LG", LG_raw);
	lua_register(L, "GetTicketItemno", GetTicketItemno_raw);
	lua_register(L, "GiveItem", GiveItem_raw);
	lua_register(L, "GiveItemX", GiveItemX_raw);
	lua_register(L, "GiveItemY", GiveItemY_raw);
	lua_register(L, "AddMoney", AddMoney_raw);
	lua_register(L, "TakeMoney", TakeMoney_raw);
	lua_register(L, "TakeItem", TakeItem_raw);
	lua_register(L, "TakeItemBagTemp", TakeItemBagTemp_raw);
	lua_register(L, "GetRoleByID", GetRoleByID_raw);
	lua_register(L, "DealAllInGuild", DealAllInGuild_raw);
	lua_register(L, "GetPlayerByName", GetPlayerByName_raw);
	lua_register(L, "GetPlayerByActName", GetPlayerByActName_raw);
	lua_register(L, "GetOnlineCount", GetOnlineCount_raw);
	lua_register(L, "String2Item", String2Item_raw);
	lua_register(L, "MakeItem", MakeItem_raw);
	lua_register(L, "GetMissionTempInfo", GetMissionTempInfo_raw);
	lua_register(L, "GetNumMission", GetNumMission_raw);
	lua_register(L, "GetMissionInfo", GetMissionInfo_raw);
	lua_register(L, "GetCharMission", GetCharMission_raw);
	lua_register(L, "GetNeedItemCount", GetNeedItemCount_raw);
	ToLogService("lua", "RegisterCharScript registered raw helper block.");

	// LuaBridge auto-marshaled function registrations
	// GetTickCount, Msg, Exit are defined in lua_gamectrl.h
	ToLogService("lua", "RegisterCharScript starting LuaBridge registration block.");
	luabridge::getGlobalNamespace(L)
		.addFunction("GetTickCount", GetTickCount_typed)
		.addFunction("Msg", Msg)
		.addFunction("Exit", Exit_typed)

		LUABRIDGE_REGISTER_FUNC(GetResString)

		LUABRIDGE_REGISTER_FUNC(GetSection)
		LUABRIDGE_REGISTER_FUNC(ToDword)
		LUABRIDGE_REGISTER_FUNC(EnableIGSStore)

		// Map
		LUABRIDGE_REGISTER_FUNC(SetMap)
		LUABRIDGE_REGISTER_FUNC(SetMapGuildWar)
		LUABRIDGE_REGISTER_FUNC(AddTrigger)
		LUABRIDGE_REGISTER_FUNC(AddMission)
		LUABRIDGE_REGISTER_FUNC(HasMission)
		LUABRIDGE_REGISTER_FUNC(GetMisScriptID)
		LUABRIDGE_REGISTER_FUNC(SetMissionComplete)
		LUABRIDGE_REGISTER_FUNC(SetMissionFailure)
		LUABRIDGE_REGISTER_FUNC(HasMissionFailure)
		LUABRIDGE_REGISTER_FUNC(HasMisssionFailure)
		LUABRIDGE_REGISTER_FUNC(IsMissionFull)
		LUABRIDGE_REGISTER_FUNC(DeleteTrigger)
		LUABRIDGE_REGISTER_FUNC(ClearTrigger)
		LUABRIDGE_REGISTER_FUNC(ClearMission)
		LUABRIDGE_REGISTER_FUNC(SetFlag)
		LUABRIDGE_REGISTER_FUNC(ClearFlag)
		LUABRIDGE_REGISTER_FUNC(IsFlag)
		LUABRIDGE_REGISTER_FUNC(IsValidFlag)
		LUABRIDGE_REGISTER_FUNC(SetRecord)
		LUABRIDGE_REGISTER_FUNC(ClearRecord)
		LUABRIDGE_REGISTER_FUNC(IsRecord)
		LUABRIDGE_REGISTER_FUNC(IsValidRecord)

		LUABRIDGE_REGISTER_FUNC(IsMissionState)
		LUABRIDGE_REGISTER_FUNC(GetNextMission)
		LUABRIDGE_REGISTER_FUNC(AddMissionState)
		LUABRIDGE_REGISTER_FUNC(ResetMissionState)
		LUABRIDGE_REGISTER_FUNC(GetMissionState)
		LUABRIDGE_REGISTER_FUNC(SetMissionPage)
		LUABRIDGE_REGISTER_FUNC(GetMissionPage)
		LUABRIDGE_REGISTER_FUNC(SetMissionTempInfo)

		LUABRIDGE_REGISTER_FUNC(AddSkill)
		LUABRIDGE_REGISTER_FUNC(AddExp)
		LUABRIDGE_REGISTER_FUNC(AddLifeExp)
		LUABRIDGE_REGISTER_FUNC(AddSailExp)
		LUABRIDGE_REGISTER_FUNC(AddExpAndType)
		LUABRIDGE_REGISTER_FUNC(HasMoney)
		LUABRIDGE_REGISTER_FUNC(HasCancelMissionMoney)
		LUABRIDGE_REGISTER_FUNC(TakeCancelMissionMoney)
		// MakeItem registered as raw above because Lua scripts expect two return values.
		// GiveItem registered as raw above
		// GiveItemX registered as raw above
		// GiveItemY registered as raw above
		LUABRIDGE_REGISTER_FUNC(HasLeaveBagTempGrid)
		// TakeItem registered as raw above
		// TakeItemBagTemp registered as raw above
		LUABRIDGE_REGISTER_FUNC(HasItem)
		LUABRIDGE_REGISTER_FUNC(BankHasItem)
		LUABRIDGE_REGISTER_FUNC(BagTempHasItem)
		LUABRIDGE_REGISTER_FUNC(EquipHasItem)
		LUABRIDGE_REGISTER_FUNC(IsEquip)
		LUABRIDGE_REGISTER_FUNC(KitbagLock)
		LUABRIDGE_REGISTER_FUNC(GetNumItem)
		LUABRIDGE_REGISTER_FUNC(IsMisNeedItem)
		LUABRIDGE_REGISTER_FUNC(HasLeaveBagGrid)
		LUABRIDGE_REGISTER_FUNC(IsItemValid)
		LUABRIDGE_REGISTER_FUNC(GetItemP)
		LUABRIDGE_REGISTER_FUNC(GetEquipItemP)

		// Random missions
		LUABRIDGE_REGISTER_FUNC(HasRandMission)
		LUABRIDGE_REGISTER_FUNC(AddRandMission)
		LUABRIDGE_REGISTER_FUNC(SetRandMissionData)
		LUABRIDGE_REGISTER_FUNC(GetRandMission)
		LUABRIDGE_REGISTER_FUNC(GetRandMissionData)
		LUABRIDGE_REGISTER_FUNC(HasRandMissionNpc)
		LUABRIDGE_REGISTER_FUNC(HasRandNpcItemFlag)
		LUABRIDGE_REGISTER_FUNC(NoRandNpcItemFlag)
		LUABRIDGE_REGISTER_FUNC(TakeRandNpcItem)
		LUABRIDGE_REGISTER_FUNC(TakeAllRandItem)

		// Random mission counts
		LUABRIDGE_REGISTER_FUNC(CompleteRandMissionCount)
		LUABRIDGE_REGISTER_FUNC(FailureRandMissionCount)
		LUABRIDGE_REGISTER_FUNC(AddRandMissionNum)
		LUABRIDGE_REGISTER_FUNC(ResetRandMissionCount)
		LUABRIDGE_REGISTER_FUNC(ResetRandMissionNum)
		LUABRIDGE_REGISTER_FUNC(HasRandMissionCount)
		LUABRIDGE_REGISTER_FUNC(GetRandMissionCount)
		LUABRIDGE_REGISTER_FUNC(GetRandMissionNum)

		// Restore
		LUABRIDGE_REGISTER_FUNC(ReAll)
		LUABRIDGE_REGISTER_FUNC(ReAllHp)
		LUABRIDGE_REGISTER_FUNC(ReHp)
		LUABRIDGE_REGISTER_FUNC(ReAllSp)
		LUABRIDGE_REGISTER_FUNC(ReSp)

		// Spawn
		LUABRIDGE_REGISTER_FUNC(SetSpawnPos)
		LUABRIDGE_REGISTER_FUNC(IsSpawnPos)

		// Profession
		LUABRIDGE_REGISTER_FUNC(SetProfession)

		// Visibility
		LUABRIDGE_REGISTER_FUNC(Hide)
		LUABRIDGE_REGISTER_FUNC(Show)

		// Checks
		LUABRIDGE_REGISTER_FUNC(GetCharMissionLevel)
		LUABRIDGE_REGISTER_FUNC(LvEqual)
		LUABRIDGE_REGISTER_FUNC(LvThan)
		LUABRIDGE_REGISTER_FUNC(HpEqual)
		LUABRIDGE_REGISTER_FUNC(HpThan)
		LUABRIDGE_REGISTER_FUNC(SpEqual)
		LUABRIDGE_REGISTER_FUNC(SpThan)
		LUABRIDGE_REGISTER_FUNC(PfEqual)
		LUABRIDGE_REGISTER_FUNC(LvCheck)
		LUABRIDGE_REGISTER_FUNC(HpCheck)
		LUABRIDGE_REGISTER_FUNC(SpCheck)
		LUABRIDGE_REGISTER_FUNC(IsCategory)
		LUABRIDGE_REGISTER_FUNC(HasFame)

		// Info
		LUABRIDGE_REGISTER_FUNC(GetProfession)
		LUABRIDGE_REGISTER_FUNC(GetCategory)
		LUABRIDGE_REGISTER_FUNC(GetCatAndPf)
		LUABRIDGE_REGISTER_FUNC(GetChaBody)

		// NPC
		LUABRIDGE_REGISTER_FUNC(ConvoyNpc)
		LUABRIDGE_REGISTER_FUNC(ClearConvoyNpc)
		LUABRIDGE_REGISTER_FUNC(ClearAllConvoyNpc)
		LUABRIDGE_REGISTER_FUNC(HasConvoyNpc)
		LUABRIDGE_REGISTER_FUNC(IsConvoyNpc)

		LUABRIDGE_REGISTER_FUNC(SetPkState)

		// Save
		LUABRIDGE_REGISTER_FUNC(SaveMissionData)

		// Guild
		LUABRIDGE_REGISTER_FUNC(HasGuild)
		LUABRIDGE_REGISTER_FUNC(CreateGuild)
		LUABRIDGE_REGISTER_FUNC(ListAllGuild)
		LUABRIDGE_REGISTER_FUNC(ListChallenge)
		LUABRIDGE_REGISTER_FUNC(HasGuildLevel)
		LUABRIDGE_REGISTER_FUNC(HasPirateGuild)
		LUABRIDGE_REGISTER_FUNC(NoPirateGuild)
		LUABRIDGE_REGISTER_FUNC(HasNavyGuild)
		LUABRIDGE_REGISTER_FUNC(NoNavyGuild)

		// Boat
		LUABRIDGE_REGISTER_FUNC(IsBoatFull)
		LUABRIDGE_REGISTER_FUNC(CreateBoat)
		LUABRIDGE_REGISTER_FUNC(BoatLuanchOut)
		LUABRIDGE_REGISTER_FUNC(BoatBerth)
		LUABRIDGE_REGISTER_FUNC(BoatBerthList)
		LUABRIDGE_REGISTER_FUNC(BoatTrade)
		LUABRIDGE_REGISTER_FUNC(BoatBuildCheck)
		LUABRIDGE_REGISTER_FUNC(HasAllBoatInBerth)
		LUABRIDGE_REGISTER_FUNC(HasBoatInBerth)
		LUABRIDGE_REGISTER_FUNC(HasDeadBoatInBerth)
		LUABRIDGE_REGISTER_FUNC(HasLuanchOut)
		LUABRIDGE_REGISTER_FUNC(GetBoatID)
		LUABRIDGE_REGISTER_FUNC(RepairBoat)
		LUABRIDGE_REGISTER_FUNC(SupplyBoat)
		LUABRIDGE_REGISTER_FUNC(IsNeedSupply)
		LUABRIDGE_REGISTER_FUNC(IsNeedRepair)

		// Trade
		LUABRIDGE_REGISTER_FUNC(AdjustTradeItemCess)
		LUABRIDGE_REGISTER_FUNC(SetTradeItemLevel)
		LUABRIDGE_REGISTER_FUNC(TradeItemLevelCheck)
		LUABRIDGE_REGISTER_FUNC(GetTradeItemData)
		LUABRIDGE_REGISTER_FUNC(TradeItemDataCheck)

		// Pack
		LUABRIDGE_REGISTER_FUNC(PackBag)
		LUABRIDGE_REGISTER_FUNC(PackBagList)

		// Sync
		LUABRIDGE_REGISTER_FUNC(SetAttrChangeFlag)
		LUABRIDGE_REGISTER_FUNC(SyncBoat)
		LUABRIDGE_REGISTER_FUNC(SyncChar)

		// Open UI
		LUABRIDGE_REGISTER_FUNC(OpenBank)
		LUABRIDGE_REGISTER_FUNC(OpenRepair)
		LUABRIDGE_REGISTER_FUNC(OpenForge)
		LUABRIDGE_REGISTER_FUNC(OpenLottery)
		LUABRIDGE_REGISTER_FUNC(GetTicketIssue)
		// GetTicketItemno registered as raw above
		LUABRIDGE_REGISTER_FUNC(GetSItemGrid)
		LUABRIDGE_REGISTER_FUNC(OpenUnite)
		LUABRIDGE_REGISTER_FUNC(OpenMilling)
		LUABRIDGE_REGISTER_FUNC(OpenFusion)
		LUABRIDGE_REGISTER_FUNC(OpenUpgrade)
		LUABRIDGE_REGISTER_FUNC(OpenEidolonMetempsychosis)
		LUABRIDGE_REGISTER_FUNC(OpenEidolonFusion)
		LUABRIDGE_REGISTER_FUNC(OpenItemTiChun)
		LUABRIDGE_REGISTER_FUNC(OpenItemFix)
		LUABRIDGE_REGISTER_FUNC(OpenItemEnergy)
		LUABRIDGE_REGISTER_FUNC(OpenGetStone)
		LUABRIDGE_REGISTER_FUNC(OpenTiger)

		// Hair
		LUABRIDGE_REGISTER_FUNC(OpenHair)

		// Fusion
		LUABRIDGE_REGISTER_FUNC(CheckFusionItem)
		LUABRIDGE_REGISTER_FUNC(FusionItem)

		// Team
		LUABRIDGE_REGISTER_FUNC(IsTeamLeader)
		LUABRIDGE_REGISTER_FUNC(IsInTeam)
		LUABRIDGE_REGISTER_FUNC(HasTeammate)

		// Credit
		LUABRIDGE_REGISTER_FUNC(AddCreditX)
		LUABRIDGE_REGISTER_FUNC(AddMasterCredit)
		LUABRIDGE_REGISTER_FUNC(DelCredit)
		LUABRIDGE_REGISTER_FUNC(GetCredit)
		LUABRIDGE_REGISTER_FUNC(HasMaster)

		// Map player
		LUABRIDGE_REGISTER_FUNC(GetMapPlayer)
		LUABRIDGE_REGISTER_FUNC(DealAllPlayerInMap)
		LUABRIDGE_REGISTER_FUNC(GetMapActivePlayer)
		LUABRIDGE_REGISTER_FUNC(DealAllActivePlayerInMap)
		LUABRIDGE_REGISTER_FUNC(SetCopySpecialInter)

		// Garner
		LUABRIDGE_REGISTER_FUNC(Garner2GetWiner)
		LUABRIDGE_REGISTER_FUNC(Garner2RequestReorder)
		LUABRIDGE_REGISTER_FUNC(ClearAllSubMapCha)
		LUABRIDGE_REGISTER_FUNC(ClearAllSubMapMonster)
		LUABRIDGE_REGISTER_FUNC(IsGarnerWiner)

		// Skills
		LUABRIDGE_REGISTER_FUNC(LifeSkillBegin)
		LUABRIDGE_REGISTER_FUNC(ClearAllFightSkill)
		LUABRIDGE_REGISTER_FUNC(ClearFightSkill)

		LUABRIDGE_REGISTER_FUNC(RefreshCha)
		LUABRIDGE_REGISTER_FUNC(IsChaStall)
		LUABRIDGE_REGISTER_FUNC(ChangeJob)

		LUABRIDGE_REGISTER_FUNC(ListAuction)
		LUABRIDGE_REGISTER_FUNC(StartAuction)
		LUABRIDGE_REGISTER_FUNC(EndAuction)

		LUABRIDGE_REGISTER_FUNC(GetActName)
		LUABRIDGE_REGISTER_FUNC(GetActID)
		LUABRIDGE_REGISTER_FUNC(GetExpState)

		LUABRIDGE_REGISTER_FUNC(KillCha)

		LUABRIDGE_REGISTER_FUNC(GetGmLv)
		LUABRIDGE_REGISTER_FUNC(SetGmLv)
		// GetPlayerByName registered as raw above
		LUABRIDGE_REGISTER_FUNC(GetMasterID)
		// GetRoleByID registered as raw above
		// DealAllInGuild registered as raw above
		LUABRIDGE_REGISTER_FUNC(GetItemQuantity)
		LUABRIDGE_REGISTER_FUNC(GetOriginalChaTypeID)
		LUABRIDGE_REGISTER_FUNC(TransformCha)
		// GetOnlineCount registered as raw above
		LUABRIDGE_REGISTER_FUNC(PopupNotice)
		LUABRIDGE_REGISTER_FUNC(BanActRole)
		LUABRIDGE_REGISTER_FUNC(BanActName)
		LUABRIDGE_REGISTER_FUNC(UnbanAct)
		LUABRIDGE_REGISTER_FUNC(ColourNotice)
		LUABRIDGE_REGISTER_FUNC(RequestClientPin)

		LUABRIDGE_REGISTER_FUNC(OpenGuildBank)

		// String2Item registered as raw above
		// GetPlayerByActName registered as raw above
		LUABRIDGE_REGISTER_FUNC(ForcePlayerSave)
		LUABRIDGE_REGISTER_FUNC(SendDailyBuffInfo)
		LUABRIDGE_REGISTER_FUNC(SetGlobalRates)
		LUABRIDGE_REGISTER_FUNC(GetPlyDropRate)
		LUABRIDGE_REGISTER_FUNC(GetPlyExpRate)

		LUABRIDGE_REGISTER_FUNC(RemoveOfflineMode);
	ToLogService("lua", "RegisterCharScript completed LuaBridge registration block.");

	// AI
	ToLogService("lua", "RegisterCharScript handing off to RegisterLuaAI.");
	RegisterLuaAI(L);

	// Game logic
	ToLogService("lua", "RegisterCharScript handing off to RegisterLuaGameLogic.");
	RegisterLuaGameLogic(L);

	ToLogService("lua", "RegisterCharScript completed.");
	return TRUE;
}
