#include "stdafx.h"
#include "GameApp.h"
#include "Character.h"
#include "SubMap.h"
#include "NPC.h"
#include "Item.h"
#include "Script.h"
#include "CommFunc.h"
#include "Player.h"
#include "ItemAttr.h"
#include "HarmRec.h"
#include "JobInitEquip.h"
#include "GameAppNet.h"
#include "SkillStateRecord.h"
#include "lua_gamectrl.h"
#include "LuaAPI.h"
#include <algorithm>
#include <cctype>
#include <climits>
#include <fstream>
#include <iostream>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <vector>

using namespace std;

static void CopySuperCommandText(char* dest, size_t destSize, const char* src, const char* context)
{
	if (dest == nullptr || destSize == 0)
	{
		ToLogService("errors", LogLevel::Error, "super command text copy failed: invalid destination, context={}", context);
		return;
	}

	const errno_t copyResult = strncpy_s(dest, destSize, src ? src : "", _TRUNCATE);
	if (copyResult == STRUNCATE)
	{
		ToLogService("errors", LogLevel::Warning, "super command text truncated, context={}", context);
	}
	else if (copyResult != 0)
	{
		dest[0] = '\0';
		ToLogService("errors", LogLevel::Error, "super command text copy failed, context={}", context);
	}
}

namespace
{
	constexpr unsigned long kMaxServerStopDelaySeconds = 24UL * 60UL * 60UL;
	// Caps GM-spawn bursts so one command cannot flood the map update loop.
	constexpr long kMaxSummonBatchCount = 100;
	// Diagnostic packet commands are intentionally bounded to avoid GM-triggered network pressure.
	constexpr unsigned long kMinDiagnosticPacketIntervalMs = 1000;
	constexpr unsigned long kMaxDiagnosticPacketIntervalMs = 60000;
	constexpr unsigned long kMaxDiagnosticPayloadBytes = 4096;
	// Keeps command spam from overwhelming game logic and audit logs.
	constexpr DWORD kMinGmCommandIntervalMs = 250;

#ifndef ENABLE_GM_LUA_COMMANDS
#define ENABLE_GM_LUA_COMMANDS 0
#endif

	constexpr bool kGmLuaCommandsEnabled = ENABLE_GM_LUA_COMMANDS != 0;

	enum class GmCommandAuditClass
	{
		Standard,
		LuaExecution,
		CharacterAttrMutation,
		ItemMutation,
		CharacterBagExport,
		ServerControl,
	};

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

		if (parsed != text.size())
			return false;
		if (value < minValue || value > maxValue)
			return false;

		out = static_cast<long>(value);
		return true;
	}

	bool ParseUnsignedLongStrict(const std::string& text, unsigned long minValue, unsigned long maxValue, unsigned long& out)
	{
		long value = 0;
		// ParseLongStrict rejects signs and junk consistently; clamp here because long may be narrower than unsigned long.
		const long boundedMax = maxValue > static_cast<unsigned long>((std::numeric_limits<long>::max)())
			? (std::numeric_limits<long>::max)()
			: static_cast<long>(maxValue);
		if (!ParseLongStrict(text, static_cast<long>(minValue), boundedMax, value))
			return false;

		out = static_cast<unsigned long>(value);
		return true;
	}

	bool ParseUnsignedLongLongStrict(const std::string& text, unsigned long long minValue, unsigned long long maxValue, unsigned long long& out)
	{
		if (text.empty() || text[0] == '+' || text[0] == '-')
			return false;

		size_t parsed = 0;
		unsigned long long value = 0;
		try
		{
			value = std::stoull(text, &parsed, 10);
		}
		catch (...)
		{
			return false;
		}

		if (parsed != text.size())
			return false;
		if (value < minValue || value > maxValue)
			return false;

		out = value;
		return true;
	}

	bool ParseShortStrict(const std::string& text, short minValue, short maxValue, short& out)
	{
		long value = 0;
		if (!ParseLongStrict(text, minValue, maxValue, value))
			return false;

		out = static_cast<short>(value);
		return true;
	}

	bool ParseUShortStrict(const std::string& text, USHORT& out)
	{
		long value = 0;
		if (!ParseLongStrict(text, 0, USHRT_MAX, value))
			return false;

		out = static_cast<USHORT>(value);
		return true;
	}

	bool ParseByteStrict(const std::string& text, BYTE& out)
	{
		long value = 0;
		if (!ParseLongStrict(text, 0, UCHAR_MAX, value))
			return false;

		out = static_cast<BYTE>(value);
		return true;
	}

	bool ParseCharStrict(const std::string& text, int minValue, int maxValue, char& out)
	{
		if (minValue < SCHAR_MIN || maxValue > SCHAR_MAX || minValue > maxValue)
			return false;

		long value = 0;
		if (!ParseLongStrict(text, minValue, maxValue, value))
			return false;

		out = static_cast<char>(value);
		return true;
	}

	bool IsValidItemInstanceType(long value)
	{
		switch (value)
		{
		case enumITEM_INST_BUY:
		case enumITEM_INST_MONS:
		case enumITEM_INST_COMP:
		case enumITEM_INST_TASK:
			return true;
		default:
			return false;
		}
	}

	bool IsValidChaAttrId(long attrId)
	{
		return attrId >= 0 && attrId < ATTR_MAX_NUM;
	}

	bool CommandEquals(const char* commandHead, const char* commandName)
	{
		return commandHead && commandName && strcmp(commandHead, commandName) == 0;
	}

	GmCommandAuditClass ClassifyGmCommand(const char* commandHead)
	{
		if (CommandEquals(commandHead, g_Command.m_cLua) || CommandEquals(commandHead, g_Command.m_cLuaall))
			return GmCommandAuditClass::LuaExecution;
		if (CommandEquals(commandHead, g_Command.m_cAttr))
			return GmCommandAuditClass::CharacterAttrMutation;
		if (CommandEquals(commandHead, g_Command.m_cItemattr) || CommandEquals(commandHead, "editcharbag"))
			return GmCommandAuditClass::ItemMutation;
		if (CommandEquals(commandHead, "generatecharbag"))
			return GmCommandAuditClass::CharacterBagExport;
		if (CommandEquals(commandHead, g_Command.m_cGamesvrstop) ||
			CommandEquals(commandHead, g_Command.m_cReload) ||
			CommandEquals(commandHead, g_Command.m_cUpdateall) ||
			CommandEquals(commandHead, g_Command.m_cMisreload) ||
			CommandEquals(commandHead, "reloadcfg") ||
			CommandEquals(commandHead, "senddata") ||
			CommandEquals(commandHead, "setpinginfo"))
			return GmCommandAuditClass::ServerControl;

		return GmCommandAuditClass::Standard;
	}

	const char* GetGmCommandAuditClassName(GmCommandAuditClass auditClass)
	{
		switch (auditClass)
		{
		case GmCommandAuditClass::LuaExecution:
			return "lua_execution";
		case GmCommandAuditClass::CharacterAttrMutation:
			return "character_attr_mutation";
		case GmCommandAuditClass::ItemMutation:
			return "item_mutation";
		case GmCommandAuditClass::CharacterBagExport:
			return "character_bag_export";
		case GmCommandAuditClass::ServerControl:
			return "server_control";
		default:
			return "standard";
		}
	}

	bool IsSensitiveGmCommandParam(GmCommandAuditClass auditClass)
	{
		switch (auditClass)
		{
		case GmCommandAuditClass::LuaExecution:
		case GmCommandAuditClass::CharacterAttrMutation:
		case GmCommandAuditClass::ItemMutation:
			return true;
		default:
			return false;
		}
	}

	const char* GetGmAttrMutationDenyReason(long attrId)
	{
		if (!IsValidChaAttrId(attrId))
			return "invalid_attr_id";
		if (attrId == ATTR_CHATYPE || attrId == ATTR_BOAT_BERTH)
			return "server_owned_identity_attr";
		if (attrId == ATTR_GD)
			return "economy_attr";
		if (attrId >= ATTR_CEXP && attrId <= ATTR_NLV_LIFEEXP)
			return "progression_attr";
		if (attrId >= ATTR_BSTR && attrId <= ATTR_BOAT_BCSPD)
			return "derived_base_attr";
		if (attrId >= ATTR_ITEMC_STR && attrId <= ATTR_LHAND_ITEMV)
			return "item_or_state_derived_attr";
		if (attrId >= ATTR_BOAT_SHIP && attrId <= ATTR_BOAT_ISDEAD)
			return "boat_identity_attr";
		if (attrId >= ATTR_BOAT_SKILLC_MNATK && attrId <= ATTR_BOAT_SKILLV_MXSPLY)
			return "boat_skill_derived_attr";

		switch (attrId)
		{
		case ATTR_LV:
		case ATTR_HP:
		case ATTR_SP:
		case ATTR_TITLE:
		case ATTR_JOB:
		case ATTR_FAME:
		case ATTR_AP:
		case ATTR_TP:
		case ATTR_SPRI:
		case ATTR_SAILLV:
		case ATTR_LIFELV:
		case ATTR_LIFETP:
			return nullptr;
		default:
			break;
		}

		if (attrId >= ATTR_STR && attrId <= ATTR_PDEF)
			return nullptr;

		return "attr_not_in_gm_allowlist";
	}

	bool CanMutateGmCharacterAttr(long attrId)
	{
		return GetGmAttrMutationDenyReason(attrId) == nullptr;
	}

	bool CanExecuteGmLuaCommand(uChar gmLevel)
	{
		return kGmLuaCommandsEnabled && gmLevel == 99;
	}

	bool IsGmCommandRateLimited(uLong characterId)
	{
		static std::mutex s_rateMutex;
		static std::unordered_map<uLong, DWORD> s_lastCommandTickByCharacter;

		const DWORD now = GetTickCount();
		std::lock_guard<std::mutex> guard(s_rateMutex);
		const auto it = s_lastCommandTickByCharacter.find(characterId);
		// Unsigned subtraction intentionally handles GetTickCount wraparound.
		if (it != s_lastCommandTickByCharacter.end() && now - it->second < kMinGmCommandIntervalMs)
			return true;

		s_lastCommandTickByCharacter[characterId] = now;
		return false;
	}

	bool BuildSafeCharacterExportFileName(const char* characterName, uLong characterId, char* dest, size_t destSize)
	{
		if (!characterName || characterName[0] == '\0' || !dest || destSize == 0)
			return false;

		std::string safeName;
		for (const unsigned char ch : std::string(characterName))
		{
			if (std::isalnum(ch) || ch == '_' || ch == '-')
				safeName.push_back(static_cast<char>(ch));
			else
				safeName.push_back('_');
		}

		if (safeName.empty())
			return false;
		if (safeName.size() > 40)
			safeName.resize(40);

		return _snprintf_s(dest, destSize, _TRUNCATE, "charbag_%lu_%s.txt", characterId, safeName.c_str()) >= 0;
	}

	std::string SanitizeLogText(const char* text, size_t maxLen = 512)
	{
		if (!text)
			return {};

		std::string result;
		const size_t reserveLen = strlen(text) < maxLen ? strlen(text) : maxLen;
		result.reserve(reserveLen);
		for (const unsigned char ch : std::string(text))
		{
			if (result.size() >= maxLen)
				break;
			if (ch < 0x20 || ch == 0x7f)
				result.push_back(' ');
			else
				result.push_back(static_cast<char>(ch));
		}

		return result;
	}

	std::string BuildSafeCommandParamLogText(const char* commandHead, const char* commandParam);

	std::string BuildSafeCommandLogText(const char* commandHead, const char* commandParam)
	{
		std::string safe = SanitizeLogText(commandHead, 128);
		if (commandParam && commandParam[0] != '\0')
		{
			safe += " ";
			safe += BuildSafeCommandParamLogText(commandHead, commandParam);
		}
		return safe;
	}

	std::string BuildSafeCommandParamLogText(const char* commandHead, const char* commandParam)
	{
		const GmCommandAuditClass auditClass = ClassifyGmCommand(commandHead);
		if (auditClass == GmCommandAuditClass::LuaExecution)
			return std::string("<redacted lua script length=") + std::to_string(commandParam ? strlen(commandParam) : 0) + ">";
		if (IsSensitiveGmCommandParam(auditClass))
		{
			return std::string("<redacted ") + GetGmCommandAuditClassName(auditClass) +
				" param length=" + std::to_string(commandParam ? strlen(commandParam) : 0) + ">";
		}

		return SanitizeLogText(commandParam);
	}

	bool IsSafeConfigReloadTarget(const char* target)
	{
		if (!target || target[0] == '\0')
			return false;

		for (const unsigned char ch : std::string(target))
		{
			if (!(std::isalnum(ch) || ch == '_' || ch == '.' || ch == '-'))
				return false;
		}

		return true;
	}

	template<typename... Args>
	bool WriteGenerateCharBagHeader(std::ostream& output, bool& dumpFailed, const char* characterName,
		char* target, size_t targetSize, bool equipmentHeader, const char* format, Args... args)
	{
		target[0] = '\0';
		if (_snprintf_s(target, targetSize, _TRUNCATE, format, args...) < 0)
		{
			target[0] = '\0';
			dumpFailed = true;
			if (equipmentHeader)
				ToLogService("errors", "generatecharbag equipment header format overflow for target={}", characterName);
			else
				ToLogService("errors", "generatecharbag inventory item header format overflow for target={}", characterName);
			return false;
		}
		output << target;
		return true;
	}

	template<typename... Args>
	bool WriteGenerateCharBagStat(std::ostream& output, bool& dumpFailed, const char* characterName,
		bool equipmentStat, const char* format, Args... args)
	{
		char target[300];
		target[0] = '\0';
		if (_snprintf_s(target, sizeof(target), _TRUNCATE, format, args...) < 0)
		{
			target[0] = '\0';
			dumpFailed = true;
			if (equipmentStat)
				ToLogService("errors", "generatecharbag equipment stat format overflow for target={}", characterName);
			else
				ToLogService("errors", "generatecharbag inventory stat format overflow for target={}", characterName);
			return false;
		}
		output << target;
		return true;
	}
}

#pragma warning(disable: 4355)


void CCharacter::DoCommand(cChar *cszCommand, uLong ulLen)
{
	if (!cszCommand || ulLen == 0 || cszCommand[0] == '\0')
	{
		ToLogService("errors", "DoCommand received empty command buffer");
		return;
	}

	Char	szComHead[256], szComParam[2048];
	char	szCommandBuffer[2048] = {};
	std::string	strList[10];
	const size_t boundedCommandLength = strnlen_s(cszCommand, ulLen);
	if (boundedCommandLength >= sizeof(szCommandBuffer))
	{
		ToLogService("errors", "DoCommand command text truncated before parsing");
		return;
	}
	if (strncpy_s(szCommandBuffer, sizeof(szCommandBuffer), cszCommand, boundedCommandLength) != 0)
	{
		ToLogService("errors", "DoCommand command text copy failed");
		return;
	}

	Char	*szCom = szCommandBuffer;
	size_t	tStart = strspn(szCommandBuffer, " ");
	if (tStart >= boundedCommandLength)
	{
		ToLogService("errors", "DoCommand received whitespace-only command buffer");
		return;
	}
	szCom += tStart;
	Char	*szParam = strstr(szCom, " ");
	if (szParam)
	{
		*szParam = '\0';
		if (strlen(szCom) >= sizeof(szComHead))
		{
			ToLogService("errors", "DoCommand command head truncated before dispatch");
			return;
		}
		CopySuperCommandText(szComHead, sizeof(szComHead), szCom, "DoCommand.szComHead");
		if (szComHead[0] == '\0')
		{
			ToLogService("errors", "DoCommand command head copy failed");
			return;
		}
		if (szParam[1] != '\0')
		{
			if (strlen(szParam + 1) >= sizeof(szComParam))
			{
				ToLogService("errors", "DoCommand command parameter truncated before dispatch");
				return;
			}
			CopySuperCommandText(szComParam, sizeof(szComParam), szParam + 1, "DoCommand.szComParam");
			if (szComParam[0] == '\0')
			{
				ToLogService("errors", "DoCommand command parameter copy failed");
				return;
			}
		}
		else
			szComParam[0] = '\0';
	}
	else
	{
		if (strlen(szCom) >= sizeof(szComHead))
		{
			ToLogService("errors", "DoCommand command head truncated before dispatch");
			return;
		}
		CopySuperCommandText(szComHead, sizeof(szComHead), szCom, "DoCommand.szComHead");
		if (szComHead[0] == '\0')
		{
			ToLogService("errors", "DoCommand command head copy failed");
			return;
		}
		szComParam[0] = '\0';
	}

	
	// GM
	const std::string strPrintForLog = BuildSafeCommandLogText(szComHead, szComParam);
	if(DoGMCommand(szComHead, szComParam))
		//LG("DoCommand", "[]%s%s\n", GetLogName(), strPrint.c_str());
		ToLogService("commands", "[operator succeed]{}{}", GetLogName(), strPrintForLog.c_str());
	else
		//LG("DoCommand", "[]%s%s\n", GetLogName(), strPrint.c_str());
		ToLogService("commands", "[operator failed]{}{}", GetLogName(), strPrintForLog.c_str());
	
}


//--------------------------------------------------------------------------------
// GM , 
//--------------------------------------------------------------------------------
//TODO(Ogge): Extract method for each GM-level
BOOL CCharacter::DoGMCommand(const char *pszCmd, const char *pszParam)
{
	CPlayer *pPlayer = GetPlayer(); 
	if(!pPlayer)
	{
		ToLogService("errors", "DoGMCommand skipped because player context is null");
		return FALSE;
	}
	
	uChar uchGMLv = pPlayer->GetGMLev();
	if (uchGMLv == 0)
	{
		ToLogService("errors", "DoGMCommand rejected because GM level is 0");
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00001));
		return FALSE;
	}

	SubMap* pCurrentSubMap = GetSubMap();
	if (!pCurrentSubMap)
	{
		ToLogService("errors", "DoGMCommand rejected because submap is null");
		SystemNotice("Command unavailable while character is not in a map.");
		return FALSE;
	}

	if (IsGmCommandRateLimited(GetID()))
	{
		ToLogService("errors", "DoGMCommand rate limited command={} character_id={}", pszCmd ? pszCmd : "", GetID());
		SystemNotice("GM command rate limit exceeded.");
		return FALSE;
	}

	std::string	strList[10];
	string strCmd = pszCmd;
	const std::string safeParamForLog = BuildSafeCommandParamLogText(pszCmd, pszParam);
	const GmCommandAuditClass auditClass = ClassifyGmCommand(pszCmd);

	C_PRINT("%s: %s %s\n", GetName(), strCmd.c_str(), safeParamForLog.c_str());
	ToLogService("common", "GM command dispatch actor_id={} actor_name={} cmd={} audit_class={} param={}",
		GetPlayer()->GetID(),
		GetName(),
		SanitizeLogText(pszCmd, 128),
		GetGmCommandAuditClassName(auditClass),
		safeParamForLog);
	//-----------------------
	// GM
	//-----------------------
	if (strCmd==g_Command.m_cMove) // move x,y,
	{
		int n = Util_ResolveTextLine(pszParam, strList, 10, ',');
		if (n < 2 || strList[0].empty() || strList[1].empty() || (n >= 3 && strList[2].empty()) || (n == 4 && strList[3].empty()))
		{
			ToLogService("errors", "move requires x and y coordinates");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		Point l_aim;
		long aimX = 0;
		long aimY = 0;
		if (!ParseLongStrict(strList[0], 0, LONG_MAX / 100, aimX) ||
			!ParseLongStrict(strList[1], 0, LONG_MAX / 100, aimY))
		{
			ToLogService("errors", "move rejected invalid coordinates x={} y={}", strList[0], strList[1]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		l_aim.x = aimX * 100;
		l_aim.y = aimY * 100;
		const char	*szMapName = 0;
		short	sMapCpyNO = 0;
		if (n == 3)
			szMapName = strList[2].c_str();
		else
			szMapName = pCurrentSubMap->GetName();
		if (n == 4 && !ParseShortStrict(strList[3], 0, SHRT_MAX, sMapCpyNO))
		{
			ToLogService("errors", "move rejected invalid map copy number: {}", strList[3]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}

		SwitchMap(pCurrentSubMap, szMapName, l_aim.x, l_aim.y, true, enumSWITCHMAP_CARRY, sMapCpyNO);
		// Delete by lark.li 20080814 begin
		//LG("ServerRunLog", "ChaID: %i, ChaName: %s, CMD: %s, Param: %s\n", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		// End
		return TRUE;
	}
	else if(strCmd==g_Command.m_cNotice) // 
	{
		if (!pszParam || pszParam[0] == '\0')
		{
			ToLogService("errors", "notice requires non-empty text");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		g_pGameApp->WorldNotice(pszParam);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if(strCmd==g_Command.m_cHide) // 
	{
		AddSkillState(m_uchFightID, GetID(), GetHandle(), enumSKILL_TYPE_SELF, enumSKILL_TAR_LORS, enumSKILL_EFF_HELPFUL, SSTATE_HIDE, 1, -1, enumSSTATE_ADD);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if(strCmd==g_Command.m_cUnhide) // 
	{
		DelSkillState(SSTATE_HIDE);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if(strCmd==g_Command.m_cGoto) // 
	{
		int n = Util_ResolveTextLine(pszParam, strList, 10, ',');
		if (n < 1 || strList[0].empty())
		{
			ToLogService("errors", "goto requires target player name");
			SystemNotice("You did not input a player name!");
			return FALSE;
		}
		//  :    
		auto WtPk = net::msg::serialize(net::msg::MmGotoChaMessage{GetID(), strList[0], 1, GetName()});
		ReflectINFof(this, WtPk);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}

	if(uchGMLv <= 1)
	{
		ToLogService("errors", "DoGMCommand rejected because GM level is insufficient for advanced commands: {}", uchGMLv);
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00001));
		return FALSE;
	}

	//-----------------------
	// 1GM
	//-----------------------
	
	if (strCmd == g_Command.m_cMute)
	{
		const auto n = Util_ResolveTextLine(pszParam, strList, 10, ',');
		if (n < 2 || strList[0].empty() || strList[1].empty())
		{
			ToLogService("errors", "mute requires target player name and duration");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}

		//  :   (ReflectINFof  trailer )
		long muteDuration = 0;
		if (!ParseLongStrict(strList[1], 0, LONG_MAX, muteDuration))
		{
			ToLogService("errors", "mute rejected invalid duration: {}", strList[1]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		auto wpk = net::msg::serialize(net::msg::GmMutePlayerMessage{strList[0], static_cast<int64_t>(muteDuration)});
		ReflectINFof(this, wpk);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}

	if (strCmd==g_Command.m_cKick) // 
	{
		int n = Util_ResolveTextLine(pszParam, strList, 10, ',');
		if (n < 1 || strList[0].empty() || (n == 2 && strList[1].empty()))
		{
			ToLogService("errors", "kick requires target player name and optional delay");
			SystemNotice("You did not input a player name!");
			return FALSE;
		}
		//  :   (-)
		long kickDelay = 0;
		if (n == 2 && !ParseLongStrict(strList[1], 0, LONG_MAX, kickDelay))
		{
			ToLogService("errors", "kick rejected invalid delay: {}", strList[1]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		auto WtPk = net::msg::serialize(net::msg::MmKickChaMessage{GetID(), strList[0], (n == 2) ? static_cast<int64_t>(kickDelay) : 0LL});
		ReflectINFof(this, WtPk);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}

	// Modify by lark.li 20080731 begin
	time_t t = time(0);
	tm TM = {};
	if (localtime_s(&TM, &t) != 0)
	{
		ToLogService("errors", "DoGMCommand rejected because localtime_s failed");
		return FALSE;
	}

	bool gmOK = false;

	for(vector<int>::iterator it = g_Config.m_vGMCmd.begin(); it != g_Config.m_vGMCmd.end(); it++)
	{
		if(TM.tm_wday == *it)
		{
			gmOK = true;
			break;
		}
	}

	if(!gmOK)
	{
		ToLogService("errors", "DoGMCommand rejected because GM command execution is disabled for weekday: {}", TM.tm_wday);
		SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00047));
		return FALSE;
	}
	// End

	if(uchGMLv != 99)
	{
		ToLogService("errors", "DoGMCommand rejected because GM level is not 99 for restricted commands: {}", uchGMLv);
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00001));
		return FALSE;
	}

    ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);

	cChar	*szComHead = pszCmd;
	cChar	*szComParam = pszParam;
	//-----------------------
	// 99GM
	//-----------------------
	if (!strcmp(szComHead, g_Command.m_cReload)) // 
	{
		cChar *pszChaInfo = "characterinfo";
		cChar *pszSkillInfo = "skillinfo";
		cChar *pszItemInfo = "iteminfo";
		if (!strcmp(szComParam, pszChaInfo))
			g_pGameApp->LoadCharacterInfo();
		else if (!strcmp(szComParam, pszSkillInfo))
			g_pGameApp->LoadSkillInfo();
		else if (!strcmp(szComParam, pszItemInfo))
			g_pGameApp->LoadItemInfo();
		else
		{
			ToLogService("errors", "reload received unsupported argument: {}", szComParam);
			SystemNotice("Available argument: iteminfo, skillinfo, and characterinfo");
			return TRUE;
		}
		SystemNotice("Reloading %s.txt success!", szComParam);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
    else if(!strcmp(szComHead, g_Command.m_cRelive)) // 
	{	
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if(!strcmp(szComHead, g_Command.m_cQcha)) // (,,ID)
	{
		ToLogService("common", "qcha request target_param={}", safeParamForLog);
		int n = Util_ResolveTextLine(pszParam, strList, 10, ',');
		if (n < 1 || strList[0].empty())
		{
			ToLogService("errors", "qcha requires target player name");
			SystemNotice("You did not input a player name!");
			return FALSE;
		}
		//  :    
		auto WtPk = net::msg::serialize(net::msg::MmQueryChaMessage{GetID(), strList[0]});
		ReflectINFof(this, WtPk);
		ToLogService("common", "qcha dispatched target_name={}", strList[0]);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if(!strcmp(szComHead, g_Command.m_cQitem)) // 
	{
		ToLogService("common", "qitem request target_param={}", safeParamForLog);
		int n = Util_ResolveTextLine(pszParam, strList, 10, ',');
		if (n < 1 || strList[0].empty())
		{
			ToLogService("errors", "qitem requires target player name");
			SystemNotice("You did not input a player name!");
			return FALSE;
		}
		//  :   
		auto WtPk = net::msg::serialize(net::msg::MmQueryChaItemMessage{GetID(), strList[0]});
		ReflectINFof(this, WtPk);
		ToLogService("common", "qitem dispatched target_name={}", strList[0]);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
    if(!strcmp(szComHead, g_Command.m_cCall)) // 
	{
		ToLogService("common", "call request target_param={}", safeParamForLog);
		int n = Util_ResolveTextLine(pszParam, strList, 10, ',');
		if (n < 1 || strList[0].empty())
		{
			ToLogService("errors", "call requires target player name");
			SystemNotice("You did not input a player name!");
			return FALSE;
		}
		//  :    
		auto WtPk = net::msg::serialize(net::msg::MmCallChaMessage{GetID(), strList[0], IsBoat() ? 1LL : 0LL, pCurrentSubMap->GetName(), (int64_t)GetPos().x, (int64_t)GetPos().y, (int64_t)pCurrentSubMap->GetCopyNO()});
		ReflectINFof(this, WtPk);
		ToLogService("common", "call dispatched target_name={} is_boat={} map={} x={} y={} copy_no={}", strList[0], IsBoat() ? 1 : 0, pCurrentSubMap->GetName(), GetPos().x, GetPos().y, pCurrentSubMap->GetCopyNO());
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if (!strcmp(szComHead, g_Command.m_cGamesvrstop)) //
	{
		ToLogService("common", "gamesvrstop request countdown_param={}", safeParamForLog);
		unsigned long leftSec = 0;
		if (!ParseUnsignedLongStrict(szComParam, 1, kMaxServerStopDelaySeconds, leftSec))
		{
			ToLogService("errors", "gamesvrstop received invalid countdown parameter: {}", szComParam);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		g_pGameApp->m_CTimerReset.Begin(1000);
		g_pGameApp->m_ulLeftSec = leftSec;
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if( !strcmp(szComHead, g_Command.m_cUpdateall) ) // lua
	{
		ToLogService("common", "updateall request received");
		if (!LoadScript())
		{
			ToLogService("errors", "updateall failed because LoadScript returned false");
			SystemNotice("Lua script reload failed!");
			return FALSE;
		}
		if ( g_pGameApp->ReloadNpcInfo( *this ) )
		{
			//SystemNotice( "NPClua!" );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00002) );
		}
		else
		{
			ToLogService("errors", "updateall failed because ReloadNpcInfo returned false");
			return FALSE;
		}
		ToLogService("common", "updateall reloaded Lua scripts and NPC info successfully");
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if( !strcmp(szComHead, "reloadcfg"))
	{
		ToLogService("common", "reloadcfg request target={}", safeParamForLog);
		if (!IsSafeConfigReloadTarget(pszParam))
		{
			ToLogService("errors", "reloadcfg rejected unsafe config target: {}", safeParamForLog);
			SystemNotice("Reloading %s failed!", pszParam);
			return FALSE;
		}
		if (!g_Config.Reload((char*)pszParam))
		{
			ToLogService("errors", "reloadcfg failed for config target: {}", safeParamForLog);
			SystemNotice("Reloading %s failed!", pszParam);
		}
		else
		{
			ToLogService("common", "reloadcfg succeeded for config target: {}", safeParamForLog);
			SystemNotice("Reloading %s success!", pszParam);
		}
		return TRUE;
	}
	else if( !strcmp(szComHead, "harmlog=1") ) // Log
	{
		ToLogService("common", "harmlog=1 request received");
		g_bLogHarmRec.store(true, std::memory_order_relaxed);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if( !strcmp(szComHead, "harmlog=0") ) // Log
	{
		ToLogService("common", "harmlog=0 request received");
		g_bLogHarmRec.store(false, std::memory_order_relaxed);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if( !strcmp(szComHead, g_Command.m_cMisreload) ) // 
	{
		ToLogService("common", "misreload request received");
		if (!LoadScript())
		{
			ToLogService("errors", "misreload failed because LoadScript returned false");
			SystemNotice("Lua script reload failed!");
			return FALSE;
		}
		if( g_pGameApp->ReloadNpcInfo( *this ) )
		{
			//SystemNotice( "NPClua!" );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00002) );
		}
		else
		{
			ToLogService("errors", "misreload failed because ReloadNpcInfo returned false");
			return FALSE;
		}
		ToLogService("common", "misreload reloaded mission Lua scripts and NPC info successfully");
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if( !strcmp(szComHead, "reload_ai") )
	{
		ToLogService("common", "reload_ai request received");
		if (!ReloadAISdk())
		{
			ToLogService("errors", "reload_ai failed because ReloadAISdk returned false");
			SystemNotice("AI script reload failed!");
			return FALSE;
		}
		ToLogService("common", "reload_ai reloaded AI sdk successfully");
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if( !strcmp(szComHead, "setrecord" ) ) // 
	{
		ToLogService("common", "setrecord request args={}", szComParam);
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');		
		if (n < 1 || strList[0].empty())
		{
			ToLogService("errors", "setrecord requires mission record id");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		USHORT sID = 0;
		if (!ParseUShortStrict(strList[0], sID))
		{
			ToLogService("errors", "setrecord rejected invalid mission record id: {}", strList[0]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		if( GetPlayer()->MisSetRecord( sID ) )
		{
			//SystemNotice( "!ID[%d]", sID );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00003), sID );
			ToLogService("common", "setrecord succeeded mission_record_id={}", sID);
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
		else
		{
			ToLogService("errors", "setrecord failed because MisSetRecord returned false for mission record id={}", sID);
			//SystemNotice( "!ID[%d]", sID );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00003), sID );
			return FALSE;
		}
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if( !strcmp(szComHead, "clearrecord" ) ) // 
	{
		ToLogService("common", "clearrecord request args={}", szComParam);
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');		
		if (n < 1 || strList[0].empty())
		{
			ToLogService("errors", "clearrecord requires mission record id");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		USHORT sID = 0;
		if (!ParseUShortStrict(strList[0], sID))
		{
			ToLogService("errors", "clearrecord rejected invalid mission record id: {}", strList[0]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		if( GetPlayer()->MisClearRecord( sID ) )
		{
			//SystemNotice( "!ID[%d]", sID );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00004), sID );
			ToLogService("common", "clearrecord succeeded mission_record_id={}", sID);
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
		else
		{
			ToLogService("errors", "clearrecord failed because MisClearRecord returned false for mission record id={}", sID);
			//SystemNotice( "!ID[%d]", sID );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00005), sID );
			return FALSE;
		}
		return TRUE;
	}
	else if( !strcmp(szComHead, "setflag" ) ) // 
	{
		ToLogService("common", "setflag request args={}", szComParam);
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');		
		if (n < 2 || strList[0].empty() || strList[1].empty())
		{
			ToLogService("errors", "setflag requires mission id and flag value");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		USHORT sID = 0;
		USHORT sFlag = 0;
		if (!ParseUShortStrict(strList[0], sID) || !ParseUShortStrict(strList[1], sFlag))
		{
			ToLogService("errors", "setflag rejected invalid mission id or flag: {}, {}", strList[0], strList[1]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		if( GetPlayer()->MisSetFlag( sID, sFlag ) )
		{
			//SystemNotice( "!ID[%d], FLAG[%d]", sID, sFlag );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00006), sID, sFlag );
			ToLogService("common", "setflag succeeded mission_id={} flag={}", sID, sFlag);
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
		else
		{
			ToLogService("errors", "setflag failed because MisSetFlag returned false for mission id={} and flag={}", sID, sFlag);
			//SystemNotice( "!ID[%d], FLAG[%d]", sID, sFlag );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00007), sID, sFlag );
			return FALSE;
		}
		return TRUE;
	}
	else if( !strcmp(szComHead, "clearflag" ) ) // 
	{
		ToLogService("common", "clearflag request args={}", szComParam);
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');		
		if (n < 2 || strList[0].empty() || strList[1].empty())
		{
			ToLogService("errors", "clearflag requires mission id and flag value");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		USHORT sID = 0;
		USHORT sFlag = 0;
		if (!ParseUShortStrict(strList[0], sID) || !ParseUShortStrict(strList[1], sFlag))
		{
			ToLogService("errors", "clearflag rejected invalid mission id or flag: {}, {}", strList[0], strList[1]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		if( GetPlayer()->MisClearFlag( sID, sFlag ) )
		{
			//SystemNotice( "!ID[%d], FLAG[%d]", sID, sFlag );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00008), sID, sFlag );
			ToLogService("common", "clearflag succeeded mission_id={} flag={}", sID, sFlag);
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
		else
		{
			ToLogService("errors", "clearflag failed because MisClearFlag returned false for mission id={} and flag={}", sID, sFlag);
			//SystemNotice( "!ID[%d], FLAG[%d]", sID, sFlag );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00009), sID, sFlag );
			return FALSE;
		}
		return TRUE;
	}
	else if( !strcmp(szComHead, "addmission" ) ) // 
	{
		ToLogService("common", "addmission request args={}", szComParam);
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');		
		if (n < 2 || strList[0].empty() || strList[1].empty())
		{
			ToLogService("errors", "addmission requires mission id and step id");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		USHORT sMID = 0;
		USHORT sSID = 0;
		if (!ParseUShortStrict(strList[0], sMID) || !ParseUShortStrict(strList[1], sSID))
		{
			ToLogService("errors", "addmission rejected invalid mission id or step id: {}, {}", strList[0], strList[1]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		if( GetPlayer()->MisAddRole( sMID, sSID ) )
		{
			//SystemNotice( "!MID[%d], SID[%d]", sMID, sSID );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00010), sMID, sSID );
			ToLogService("common", "addmission succeeded mission_id={} step_id={}", sMID, sSID);
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
		else
		{
			ToLogService("errors", "addmission failed because MisAddRole returned false for mission id={} and step id={}", sMID, sSID);
			//SystemNotice( "!MID[%d], SID[%d]", sMID, sSID );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00011), sMID, sSID );
			return FALSE;
		}
		return TRUE;
	}
	else if( !strcmp(szComHead, "clearmission" ) ) // 
	{
		ToLogService("common", "clearmission request args={}", szComParam);
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n < 1 || strList[0].empty())
		{
			ToLogService("errors", "clearmission requires mission id");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		USHORT sID = 0;
		if (!ParseUShortStrict(strList[0], sID))
		{
			ToLogService("errors", "clearmission rejected invalid mission id: {}", strList[0]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		if( GetPlayer()->MisCancelRole( sID ) )
		{
			//SystemNotice( "!MID[%d]", sID );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00012), sID );
			ToLogService("common", "clearmission succeeded mission_id={}", sID);
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
		else
		{
			ToLogService("errors", "clearmission failed because MisCancelRole returned false for mission id={}", sID);
			//SystemNotice( "!MID[%d]", sID );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00013), sID );
			return FALSE;
		}
		return TRUE;
	}
	else if( !strcmp(szComHead, "delmission" ) ) // 
	{
		ToLogService("common", "delmission request args={}", szComParam);
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n < 1 || strList[0].empty())
		{
			ToLogService("errors", "delmission requires mission id");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		USHORT sID = 0;
		if (!ParseUShortStrict(strList[0], sID))
		{
			ToLogService("errors", "delmission rejected invalid mission id: {}", strList[0]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		if( GetPlayer()->MisClearRole( sID ) )
		{
			//SystemNotice( "!MID[%d]", sID );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00014), sID );
			ToLogService("common", "delmission succeeded mission_id={}", sID);
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
		else
		{
			ToLogService("errors", "delmission failed because MisClearRole returned false for mission id={}", sID);
			//SystemNotice( "!MID[%d]", sID );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00015), sID );
			return FALSE;
		}
		return TRUE;
	}
	else if( !strcmp(szComHead, "missdk" ) )	 // 
	{
		ToLogService("common", "missdk request received");
		ReloadLuaSdk();
		ToLogService("common", "missdk reloaded Lua sdk successfully");
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if( !strcmp( szComHead, "misclear") ) // 
	{
		ToLogService("common", "misclear request received");
		GetPlayer()->MisClear();
		//SystemNotice( "!" );
		SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00016) );
		ToLogService("common", "misclear cleared all mission state successfully");
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if (!strcmp(szComHead, "isblock")) // 
	{
		ToLogService("common", "isblock request map={} pos_x={} pos_y={}", pCurrentSubMap->GetName(), GetPos().x, GetPos().y);
		const long blockX = GetPos().x / pCurrentSubMap->GetBlockCellWidth();
		const long blockY = GetPos().y / pCurrentSubMap->GetBlockCellHeight();
		const bool isBlocked = pCurrentSubMap->IsBlock(blockX, blockY);
		if (isBlocked)
			//SystemNotice("");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00017));
		else
			//SystemNotice("");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00018));
		ToLogService("common", "isblock inspected block_x={} block_y={} blocked={}", blockX, blockY, isBlocked ? 1 : 0);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if (!strcmp(szComHead, "pet")) // 
	{
		ToLogService("common", "pet request args={}", szComParam);
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n < 1 || strList[0].empty())
		{
			ToLogService("errors", "pet requires creature template id");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		long lChaInfoID = 0;
		if (!ParseLongStrict(strList[0], 1, LONG_MAX, lChaInfoID))
		{
			ToLogService("errors", "pet rejected invalid creature template id: {}", strList[0]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		Point	Pos = GetPos();
		Pos.move(rand() % 360, 3 * 100);
		CCharacter *pCha = pCurrentSubMap->ChaSpawn(lChaInfoID, enumCHACTRL_PLAYER_PET, rand()%360, &Pos);
		if (pCha)
		{
			pCha->SetHostCha(this);
			pCha->SetPlayer(GetPlayer());
			pCha->m_AIType = 5;
			ToLogService("common", "pet spawned creature_template_id={} pet_id={} pet_name={}", lChaInfoID, pCha->GetID(), pCha->GetName());
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
		else
		{
			ToLogService("errors", "pet failed because ChaSpawn returned null for creature template id={}", lChaInfoID);
			//SystemNotice( "" );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00019) );
			return FALSE;
		}
		return TRUE;
	}
	else if (!strcmp(szComHead, g_Command.m_cSummon)) // 
	{
		ToLogService("common", "summon request args={}", szComParam);
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n >= 1 && !strList[0].empty())
		{
			long lChaInfoID = 0;
			if (!ParseLongStrict(strList[0], 1, LONG_MAX, lChaInfoID))
			{
				ToLogService("errors", "summon rejected invalid creature template id: {}", strList[0]);
				SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
				return FALSE;
			}
			Point	Pos = GetPos();
			Pos.move(rand() % 360, 3 * 100);
			CCharacter *pCha = pCurrentSubMap->ChaSpawn(lChaInfoID, enumCHACTRL_NONE, rand()%360, &Pos);
			if (pCha)
			{
				if(n>=2)
				{
					unsigned long parsedLifeTime = 0;
					if (!ParseUnsignedLongStrict(strList[1], 0, 24UL * 60UL * 60UL, parsedLifeTime))
					{
						ToLogService("errors", "summon rejected invalid lifetime: {}", strList[1]);
						SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
						return FALSE;
					}
					DWORD dwLifeTime = static_cast<DWORD>(parsedLifeTime);
					pCha->ResetLifeTime(dwLifeTime);	
				}
				if( n==3 )
				{
					BYTE nAIType = 0;
					if (!ParseByteStrict(strList[2], nAIType))
					{
						ToLogService("errors", "summon rejected invalid ai type: {}", strList[2]);
						SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
						return FALSE;
					}
					pCha->m_AIType  = nAIType; // AI
				}
			}
			else
			{
				ToLogService("errors", "summon failed because ChaSpawn returned null for creature template id={}", lChaInfoID);
				//SystemNotice( "!" );
				SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00020) );
				return FALSE;
			}
			ToLogService("common", "summon spawned creature_template_id={} lifetime_arg={} ai_type_arg={}", lChaInfoID, n >= 2 ? strList[1].c_str() : "", n == 3 ? strList[2].c_str() : "");
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
		ToLogService("errors", "summon requires creature template id");
		return FALSE;
	}
	else if (!strcmp(szComHead, g_Command.m_cSummonex)) // 
	{
		ToLogService("common", "summonex request args={}", szComParam);
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n >= 1 && !strList[0].empty())
		{
			long lChaInfoID = 0;
			if (!ParseLongStrict(strList[0], 1, LONG_MAX, lChaInfoID))
			{
				ToLogService("errors", "summonex rejected invalid creature template id: {}", strList[0]);
				SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
				return FALSE;
			}
			Point	Pos;
			long	lChaNum = 1;
			if (n > 1)
			{
				if (!ParseLongStrict(strList[1], 1, kMaxSummonBatchCount, lChaNum))
				{
					ToLogService("errors", "summonex rejected invalid batch count: {}", strList[1]);
					SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
					return FALSE;
				}
			}
			bool	bActEyeshot = false;
			if( n > 2 )
			{
				long actEyeshot = 0;
				if (!ParseLongStrict(strList[2], 0, 1, actEyeshot))
				{
					ToLogService("errors", "summonex rejected invalid eyeshot flag: {}", strList[2]);
					SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
					return FALSE;
				}
				bActEyeshot = actEyeshot != 0;
			}
			BYTE nAIType = 0;
			if( n > 3 && !ParseByteStrict(strList[3], nAIType))
			{
				ToLogService("errors", "summonex rejected invalid ai type: {}", strList[3]);
				SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
				return FALSE;
			}
			CCharacter *pCha;
			for (long i = 0; i < lChaNum; i++)
			{
				Pos = GetPos();
				Pos.move(rand() % 360, rand() % 20 * 100);
				pCha = pCurrentSubMap->ChaSpawn(lChaInfoID, enumCHACTRL_NONE, rand()%360, &Pos, bActEyeshot);
				if (pCha)
				{
					if( n > 3 )
						pCha->m_AIType = nAIType; // AI
				}
				else
				{
					ToLogService("errors", "summonex failed because ChaSpawn returned null for creature template id={} during batch summon", lChaInfoID);
					//SystemNotice( "!" );
					SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00021 ));
				}
			}
			ToLogService("common", "summonex dispatched creature_template_id={} batch_count={} act_eyeshot={} ai_type={}", lChaInfoID, lChaNum, bActEyeshot ? 1 : 0, nAIType);
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
		ToLogService("errors", "summonex requires creature template id");
		return FALSE;
	}
	else if (!strcmp(szComHead, g_Command.m_cKill)) // 8
	{
		ToLogService("common", "kill request args={}", szComParam);
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n >= 1 && !strList[0].empty())
		{
			const char	*szMonsName = strList[0].c_str();
			long	lRange = 8 * 100;
			long	lNum = 0;
			if (n >= 2)
			{
				long rangeCells = 0;
				if (!ParseLongStrict(strList[1], 1, 1000, rangeCells))
				{
					ToLogService("errors", "kill rejected invalid range: {}", strList[1]);
					SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
					return FALSE;
				}
				lRange = rangeCells * 100;
			}
			if (n >= 3)
			{
				if (!ParseLongStrict(strList[2], 0, 1000, lNum))
				{
					ToLogService("errors", "kill rejected invalid limit: {}", strList[2]);
					SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
					return FALSE;
				}
			}

			long	lBParam[defSKILL_RANGE_BASEP_NUM] = {GetPos().x, GetPos().y, 0};
			long	lEParam[defSKILL_RANGE_EXTEP_NUM] = {enumRANGE_TYPE_CIRCLE, lRange};
			CCharacter	*pCCha = 0;
			std::vector<CCharacter*> charactersToFree;
			long	lFindNum = 0, lKillNum = 0;
			SubMap::RangeSearchContext rangeContext;
			pCurrentSubMap->BeginSearchInRange(rangeContext, lBParam, lEParam);
			while (pCCha = pCurrentSubMap->GetNextCharacterInRange(rangeContext))
			{
				lFindNum++;
				if (pCCha->IsPlayerCha())
					continue;
				if (!strcmp(pCCha->GetName(), szMonsName))
				{
					if (lNum == 0 || lKillNum < lNum)
					{
						charactersToFree.push_back(pCCha);
						lKillNum++;
					}
				}
			}
			for (CCharacter* pFreeCha : charactersToFree)
			{
				if (pFreeCha)
					pFreeCha->Free();
			}

			//SystemNotice( "%u.!", lKillNum );
			SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00022), lKillNum );
			ToLogService("common", "kill dispatched monster_name={} range={} requested_limit={} killed_count={}", szMonsName, lRange, lNum, lKillNum);
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
		ToLogService("errors", "kill requires monster name");
		return FALSE;
	}
	
	if(g_Config.m_bSuperCmd==FALSE)
	{
		ToLogService("errors", "DoGMCommand rejected because super command mode is disabled");
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00001));
		return FALSE;
	}
	
	//-----------------------------------
	// , GM
	//-----------------------------------
	if( !strcmp( szComHead, g_Command.m_cAddmoney ) )
	{
		ToLogService("common", "addmoney request value_param={}", szComParam);
		//AddMoney( "", atol(szComParam) );
		long moneyVal = 0;
		if (!ParseLongStrict(szComParam, 0, (std::numeric_limits<long>::max)(), moneyVal))
		{
			ToLogService("errors", "addmoney rejected invalid money value: {}", szComParam);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		AddMoney( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00023), moneyVal );
		ToLogService("common", "addmoney applied money_value={}", moneyVal);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	if (!strcmp(szComHead, g_Command.m_cAddImp))
	{
		ToLogService("common", "AddImp request value_param={}", szComParam);
		const char* szItemScript = "GiveIMP";
		long impVal = 0;
		if (!ParseLongStrict(szComParam, 0, (std::numeric_limits<long>::max)(), impVal))
		{
			ToLogService("errors", "AddImp rejected invalid imp value: {}", szComParam);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		if (!g_luaAPI.Call(szItemScript, static_cast<CCharacter*>(this), impVal))
		{
			ToLogService("lua", LogLevel::Error, "AddImp command failed because Lua call {} failed", szItemScript);
			return FALSE;
		}
		ToLogService("common", "AddImp applied imp_value={}", impVal);
		return TRUE;
	}
	else if( !strcmp( szComHead, g_Command.m_cAddexp ) )
	{
		ToLogService("common", "addexp request value_param={}", szComParam);
		unsigned long long expVal = 0;
		if (!ParseUnsignedLongLongStrict(szComParam, 0, (std::numeric_limits<unsigned long long>::max)(), expVal))
		{
			ToLogService("errors", "addexp rejected invalid exp value: {}", szComParam);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		const unsigned long long curExp = static_cast<dbc::uLong>(m_CChaAttr.GetAttr(ATTR_CEXP));
		const unsigned long long maxExp = static_cast<dbc::uLong>(m_CChaAttr.GetAttrMaxVal(ATTR_CEXP));
		unsigned long long newExp = curExp;
		if (maxExp > 0 && curExp >= maxExp)
		{
			newExp = maxExp;
		}
		else if (maxExp > 0 && expVal > maxExp - curExp)
		{
			newExp = maxExp;
		}
		else
		{
			newExp = curExp + expVal;
		}

		m_CChaAttr.ResetChangeFlag();
		setAttr(ATTR_CEXP, static_cast<LONG32>(static_cast<dbc::uLong>(newExp)));
		SynAttr(enumATTRSYN_TASK);
		ToLogService("common", "addexp applied exp_value={} old_exp={} new_exp={}", expVal, curExp, newExp);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if( !strcmp( szComHead, "addlifeexp" ) )
	{
		ToLogService("common", "addlifeexp request value_param={}", szComParam);
		long lifeExpVal = 0;
		if (!ParseLongStrict(szComParam, 0, (std::numeric_limits<long>::max)(), lifeExpVal))
		{
			ToLogService("errors", "addlifeexp rejected invalid life exp value: {}", szComParam);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		AddAttr( ATTR_CLIFEEXP, lifeExpVal );
		//SystemNotice( "%ld!", lifeExpVal );
		SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00024), lifeExpVal );
		ToLogService("common", "addlifeexp applied life_exp_value={}", lifeExpVal);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if( !strcmp( szComHead, "addsailexp" ) )
	{
		ToLogService("common", "addsailexp request value_param={}", szComParam);
		long sailExpVal = 0;
		if (!ParseLongStrict(szComParam, 0, (std::numeric_limits<long>::max)(), sailExpVal))
		{
			ToLogService("errors", "addsailexp rejected invalid sail exp value: {}", szComParam);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		AddAttr( ATTR_CSAILEXP, sailExpVal );
		//SystemNotice( "%ld!", sailExpVal );
		SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00025), sailExpVal );
		ToLogService("common", "addsailexp applied sail_exp_value={}", sailExpVal);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if( !strcmp( szComHead, "addcess" ) )
	{
		ToLogService("common", "addcess request value_param={}", szComParam);
		long cessVal = 0;
		if (!ParseLongStrict(szComParam, 0, USHRT_MAX, cessVal))
		{
			ToLogService("errors", "addcess rejected invalid cess value: {}", szComParam);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		AdjustTradeItemCess( 60000, static_cast<USHORT>(cessVal) );
		//SystemNotice( "%ld!", cessVal );
		SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00026), cessVal );
		ToLogService("common", "addcess applied cess_value={}", cessVal);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if( !strcmp( szComHead, "setcesslevel" ) )
	{
		ToLogService("common", "setcesslevel request value_param={}", szComParam);
		long cessLevelVal = 0;
		if (!ParseLongStrict(szComParam, 0, UCHAR_MAX, cessLevelVal))
		{
			ToLogService("errors", "setcesslevel rejected invalid cess level value: {}", szComParam);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		SetTradeItemLevel( static_cast<BYTE>(cessLevelVal) );
		//SystemNotice( "%ld!", cessLevelVal );
		SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00027), cessLevelVal );
		ToLogService("common", "setcesslevel applied cess_level_value={}", cessLevelVal);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if (!strcmp(szComHead, g_Command.m_cMake)) // [][1.]
	{
		ToLogService("common", "make request args={}", szComParam);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "make requires item id and count");
			return FALSE;
		}
		ToLogService("commands", "begin make");
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if(n >= 2 && n <= 4 && !strList[0].empty() && !strList[1].empty() &&
			(n < 3 || !strList[2].empty()) && (n < 4 || !strList[3].empty()))
		{
			short sID = 0;
			short sNum = 0;
			if (!ParseShortStrict(strList[0], 1, SHRT_MAX, sID) ||
				!ParseShortStrict(strList[1], 1, 100, sNum))
			{
				ToLogService("errors", "make rejected invalid item id or count: {}, {}", strList[0], strList[1]);
				SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
				return FALSE;
			}
			short	sTo = 1; // 
			char	chSpawnType = enumITEM_INST_MONS;
			if (n == 3)
			{
				long spawnType = 0;
				if (!ParseLongStrict(strList[2], enumITEM_INST_BUY, enumITEM_INST_TASK, spawnType) || !IsValidItemInstanceType(spawnType))
				{
					ToLogService("errors", "make rejected invalid spawn type: {}", strList[2]);
					SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
					return FALSE;
				}
				chSpawnType = static_cast<char>(spawnType);
			}
			if (n == 4)
			{
				if (!ParseShortStrict(strList[3], 1, 2, sTo))
				{
					ToLogService("errors", "make rejected invalid target: {}", strList[3]);
					SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
					return FALSE;
				}
			}
			
			
			ToLogService("commands", "atorNome = {},sID = {},sNum = {},sTo = {},chSpawnType = {}",
				m_name,sID,sNum,sTo,chSpawnType);

			if (sTo == 1)
			{
				if (AddItem( sID, sNum, this->GetName(), chSpawnType))
				{
					ToLogService("commands", "add to kitbag successful!");
					ToLogService("common", "make added item_id={} item_num={} spawn_type={} target=kitbag", sID, sNum, chSpawnType);
					return TRUE;
				}
			}
			else
			{
				SItemGrid GridContent(sID, sNum);
				ItemInstance(chSpawnType, &GridContent);
				Long	lPosX, lPosY;
				CCharacter	*pCCtrlCha = GetPlyCtrlCha();
				if (!pCCtrlCha || !pCCtrlCha->GetSubMap())
				{
					ToLogService("errors", "make failed because controlled character or submap is null");
					return FALSE;
				}
				pCCtrlCha->GetTrowItemPos(&lPosX, &lPosY);
				if (pCCtrlCha->GetSubMap()->ItemSpawn(&GridContent, lPosX, lPosY, enumITEM_APPE_THROW, pCCtrlCha->GetID()))
				{
					ToLogService("commands", "add to ground successful!");
					ToLogService("common", "make added item_id={} item_num={} spawn_type={} target=ground x={} y={}", sID, sNum, chSpawnType, lPosX, lPosY);
					return TRUE;
				}
			}
			ToLogService("commands", "make failed!");
			return FALSE;
		}
		ToLogService("commands", "make failed! because the argument count or required arguments are invalid");
		return FALSE;
	}
	else if (!strcmp(szComHead, g_Command.m_cAttr)) // .
	{
		ToLogService("common", "attr request args={}", safeParamForLog);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "attr requires attr id, attr value, and optional world id");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n < 2 || strList[0].empty() || strList[1].empty() || (n == 3 && strList[2].empty()))
		{
			ToLogService("errors", "attr requires attr id, attr value, and optional world id");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		CCharacter	*pCCha = this;

		long lAttrID = 0;
		if (!ParseLongStrict(strList[0], 0, ATTR_MAX_NUM - 1, lAttrID))
		{
			ToLogService("errors", "attr rejected invalid attr id={}", strList[0]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		if (!IsValidChaAttrId(lAttrID))
		{
			ToLogService("errors", "attr rejected invalid attr id={}", lAttrID);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		if (!CanMutateGmCharacterAttr(lAttrID))
		{
			const char* denyReason = GetGmAttrMutationDenyReason(lAttrID);
			ToLogService("errors", "attr denied by GM attr policy attr_id={} reason={}", lAttrID, denyReason ? denyReason : "unknown");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}


		long lAttrVal = 0;
		if (!ParseLongStrict(strList[1], LONG_MIN, LONG_MAX, lAttrVal))
		{
			ToLogService("errors", "attr rejected invalid attr value={}", strList[1]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		//LONG64 lAttrVal = _atoi64(strList[1].c_str());

		if (n == 3)
		{
			unsigned long targetWorldId = 0;
			if (!ParseUnsignedLongStrict(strList[2], 0, ULONG_MAX, targetWorldId))
			{
				ToLogService("errors", "attr rejected invalid target world id={}", strList[2]);
				SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
				return FALSE;
			}
			pCCha = g_pGameApp->FindChaByID(targetWorldId);
		}
		if (!pCCha)
		{
			//SystemNotice("!");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00028));
			return FALSE;
		}
		pCCha->m_CChaAttr.ResetChangeFlag();
		pCCha->SetBoatAttrChangeFlag(false);
		pCCha->setAttr(lAttrID, lAttrVal);
		if (pCCha->IsPlayerOwnCha())
		{
			if (pCCha->IsBoat())
				g_luaAPI.Call("ShipAttrRecheck", pCCha);
			else
				g_luaAPI.Call("AttrRecheck", pCCha);
		}
		else
		{
			g_luaAPI.Call("ALLExAttrSet", pCCha);
		}
		if (pCCha->GetPlayer())
		{
			pCCha->GetPlayer()->RefreshBoatAttr();
			pCCha->SyncBoatAttr(enumATTRSYN_TASK);
		}
		pCCha->SynAttr(enumATTRSYN_TASK);
		ToLogService("common", "attr applied attr_id={} attr_value={} target_world_id={}", lAttrID, lAttrVal, pCCha->GetID());
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if (!strcmp(szComHead, g_Command.m_cItemattr)) // 1.2.
	{
		ToLogService("common", "itemattr request args={}", safeParamForLog);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "itemattr requires position type, position id, attr id, and attr value");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n != 4 || strList[0].empty() || strList[1].empty() || strList[2].empty() || strList[3].empty())
		{
			ToLogService("errors", "itemattr requires position type, position id, attr id, and attr value");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}

		char chPosType = 0;
		long lPosID = 0;
		if (!ParseCharStrict(strList[0], 0, SCHAR_MAX, chPosType) ||
			!ParseLongStrict(strList[1], 0, LONG_MAX, lPosID))
		{
			ToLogService("errors", "itemattr rejected invalid position type or id: {}, {}", strList[0], strList[1]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		SItemGrid	*pSItem = GetItem2(chPosType, lPosID);
		if (!pSItem)
        {
			ToLogService("errors", "itemattr failed because GetItem2 returned null for position_type={}, position_id={}", chPosType, lPosID);
			return FALSE;
        }
		long lAttrID = 0;
		short sAttr = 0;
		if (!ParseLongStrict(strList[2], 0, LONG_MAX, lAttrID) ||
			!ParseShortStrict(strList[3], SHRT_MIN, SHRT_MAX, sAttr))
		{
			ToLogService("errors", "itemattr rejected invalid attr id or value: {}, {}", strList[2], strList[3]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		pSItem->SetAttr(lAttrID, sAttr);
		pSItem->SetInstAttr(lAttrID, sAttr);
		ToLogService("common", "itemattr applied position_type={} position_id={} attr_id={} attr_value={}", chPosType, lPosID, lAttrID, sAttr);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	
	else if (!strcmp(szComHead, "setexpiration"))
	{
	ToLogService("common", "setexpiration request args={}", szComParam);
	if (szComParam[0] == '\0')
	{
		ToLogService("errors", "setexpiration requires position type, position id, and minutes");
		SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
		return FALSE;
	}
	int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
	if (n != 3 || strList[0].empty() || strList[1].empty() || strList[2].empty())
	{
		ToLogService("errors", "setexpiration requires position type, position id, and minutes");
		SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
		return FALSE;
	}
	char chPosType = 0;
	long lPosID = 0;
	if (!ParseCharStrict(strList[0], 0, SCHAR_MAX, chPosType) ||
		!ParseLongStrict(strList[1], 0, LONG_MAX, lPosID))
	{
		ToLogService("errors", "setexpiration rejected invalid position type or id: {}, {}", strList[0], strList[1]);
		SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
		return FALSE;
	}
	SItemGrid* pSItem = GetItem2(chPosType, lPosID);
	if (!pSItem)
    {
		ToLogService("errors", "setexpiration failed because GetItem2 returned null for position_type={}, position_id={}", chPosType, lPosID);
		return FALSE;
    }

	long parsedMinutes = 0;
	if (!ParseLongStrict(strList[2], 0, 365L * 24L * 60L, parsedMinutes))
	{
		ToLogService("errors", "setexpiration rejected invalid minutes value: {}", strList[2]);
		SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
		return FALSE;
	}
	int minutes = static_cast<int>(parsedMinutes);
	time_t expirationt;
	if (minutes == 0) expirationt = 0;
	else expirationt = std::time(0) + static_cast<time_t>(minutes) * 60;
	pSItem->expiration = expirationt;
	pSItem->SetChange(true);
	ToLogService("common", "setexpiration applied position_type={} position_id={} minutes={} expiration={}", chPosType, lPosID, minutes, static_cast<long long>(expirationt));
	ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);

	return TRUE;

	}

	else if (!strcmp(szComHead, "light")) // .
	{
		ToLogService("common", "light request args={}", szComParam);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "light requires light radius");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n != 1 || strList[0].empty())
		{
			ToLogService("errors", "light requires light radius");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}

		long lLight = 0;
		if (!ParseLongStrict(strList[0], 0, 10000, lLight))
        {
			ToLogService("errors", "light rejected invalid radius: {}", strList[0]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
        }
		GetPlayer()->SetMMaskLightSize(lLight);
		ToLogService("common", "light applied light_radius={}", lLight);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if (!strcmp(szComHead, "seeattr")) // WorldID.
	{
		ToLogService("common", "seeattr request args={}", szComParam);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "seeattr requires world id and attr id");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n != 2 || strList[0].empty() || strList[1].empty())
		{
			ToLogService("errors", "seeattr requires world id and attr id");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}

		unsigned long ulWorldID = 0;
		long lAttrID = 0;
		if (!ParseUnsignedLongStrict(strList[0], 0, ULONG_MAX, ulWorldID) ||
			!ParseLongStrict(strList[1], 0, ATTR_MAX_NUM - 1, lAttrID))
		{
			ToLogService("errors", "seeattr rejected invalid world id or attr id: {}, {}", strList[0], strList[1]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		if (!IsValidChaAttrId(lAttrID))
		{
			ToLogService("errors", "seeattr rejected invalid attr id={}", lAttrID);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		short	sAttrID = static_cast<short>(lAttrID);
		CCharacter	*pCCha = g_pGameApp->FindChaByID(ulWorldID);
		if (!pCCha)
		{
			ToLogService("errors", "seeattr failed because target world id was not found: {}", ulWorldID);
			//SystemNotice("!");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00028));
			return FALSE;
		}
		//SystemNotice("[%s]%d%d!", pCCha->GetLogName(), sAttrID, pCCha->getAttr(sAttrID));
		SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00029), pCCha->GetLogName(), sAttrID, pCCha->getAttr(sAttrID));
		ToLogService("common", "seeattr inspected target_world_id={} attr_id={} attr_value={}", ulWorldID, sAttrID, pCCha->getAttr(sAttrID));
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if (!strcmp(szComHead, "forge")) // 
	{
		ToLogService("common", "forge request args={}", szComParam);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "forge requires forge level");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n < 1 || strList[0].empty())
		{
			ToLogService("errors", "forge requires forge level");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		char chAddLv = 0;
		if (!ParseCharStrict(strList[0], 0, SCHAR_MAX, chAddLv))
		{
			ToLogService("errors", "forge rejected invalid forge level: {}", strList[0]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		short	sGridID = 0;
		if (n == 2)
		{
			if (!ParseShortStrict(strList[1], 0, SHRT_MAX, sGridID))
			{
				ToLogService("errors", "forge rejected invalid grid id: {}", strList[1]);
				SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
				return FALSE;
			}
		}

		SItemGrid *pItemCont = m_CKitbag.GetGridContByID(sGridID);
		if (pItemCont)
		{
			CItemRecord	*pCItemRec = GetItemRecordInfo(pItemCont->sID);
			if (pCItemRec && pCItemRec->chForgeLv > 0)
			{
				m_CKitbag.SetChangeFlag(false);
				pItemCont->AddForgeLv(chAddLv);
				ItemForge(pItemCont, chAddLv);
				SynKitbagNew(enumSYN_KITBAG_FORGES);
				ToLogService("common", "forge applied grid_id={} item_id={} add_level={}", sGridID, pItemCont->sID, chAddLv);
				ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
				return TRUE;
			}
		}
		ToLogService("errors", "forge failed because target item is unavailable or not forgeable for grid_id={}", sGridID);
		return FALSE;
	}
	else if (!strcmp(szComHead, g_Command.m_cSkill)) // 
	{
		ToLogService("common", "skill request args={}", szComParam);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "skill requires skill id, level, and optional limit flag");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n < 2 || strList[0].empty() || strList[1].empty() || (n == 3 && strList[2].empty()))
		{
			ToLogService("errors", "skill requires skill id, level, and optional limit flag");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		short sID = 0;
		char chLv = 0;
		if (!ParseShortStrict(strList[0], 1, SHRT_MAX, sID) ||
			!ParseCharStrict(strList[1], 1, SCHAR_MAX, chLv))
		{
			ToLogService("errors", "skill rejected invalid skill id or level: {}, {}", strList[0], strList[1]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		bool	bLimit = true;
		if (n == 3)
		{
			long parsedLimit = 0;
			if (!ParseLongStrict(strList[2], 0, 1, parsedLimit))
			{
				ToLogService("errors", "skill rejected invalid limit flag: {}", strList[2]);
				SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
				return FALSE;
			}
			if (parsedLimit == 0)
				bLimit = false;
		}

		if (!GetPlayer()->GetMainCha()->LearnSkill(sID, chLv, true, false, bLimit))
		{
			ToLogService("errors", "skill failed because LearnSkill returned false for skill_id={}, level={}, limit={}", sID, chLv, bLimit);
			//SystemNotice(" %d %d.!", sID, chLv);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00030), sID, chLv);
			return FALSE;
		}
		ToLogService("common", "skill learned skill_id={} level={} limit={}", sID, chLv, bLimit ? 1 : 0);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if (!strcmp(szComHead, g_Command.m_cDelitem))
	{
		ToLogService("common", "delitem request args={}", szComParam);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "delitem requires 6 arguments");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00031));
			return FALSE;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n == 6)
		{
			long lItemID = 0;
			long lItemNum = 0;
			char chFromType = 0;
			short sFromID = 0;
			char chToType = 0;
			char chForcible = 0;
			if (!ParseLongStrict(strList[0], 1, LONG_MAX, lItemID) ||
				!ParseLongStrict(strList[1], 1, LONG_MAX, lItemNum) ||
				!ParseCharStrict(strList[2], 0, SCHAR_MAX, chFromType) ||
				!ParseShortStrict(strList[3], 0, SHRT_MAX, sFromID) ||
				!ParseCharStrict(strList[4], 0, SCHAR_MAX, chToType) ||
				!ParseCharStrict(strList[5], 0, 1, chForcible))
			{
				ToLogService("errors", "delitem rejected invalid arguments");
				SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00031));
				return FALSE;
			}
			if (Cmd_RemoveItem(lItemID, lItemNum, chFromType, sFromID, chToType, 0, true, chForcible) != enumITEMOPT_SUCCESS)
			{
				ToLogService("errors", "delitem failed because Cmd_RemoveItem rejected item_id={}, item_num={}, from_type={}, from_id={}, to_type={}, forcible={}", lItemID, lItemNum, chFromType, sFromID, chToType, chForcible);
				//SystemNotice("!");
				SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00031));
				return FALSE;
			}
			ToLogService("common", "delitem removed item_id={} item_num={} from_type={} from_id={} to_type={} forcible={}", lItemID, lItemNum, chFromType, sFromID, chToType, chForcible);
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
		ToLogService("errors", "delitem requires exactly 6 arguments");
		return FALSE;
	}
	else if (!strcmp(szComHead, g_Command.m_cLua)) // GameServer
	{
		ToLogService("common", "lua request script_length={}", static_cast<int>(strlen(szComParam)));
		if (!CanExecuteGmLuaCommand(uchGMLv))
		{
			SystemNotice("GM Lua commands are disabled on this server build.");
			ToLogService("lua", LogLevel::Error, "GM lua command rejected by policy build_enabled={} gm_level={}", kGmLuaCommandsEnabled ? 1 : 0, static_cast<int>(uchGMLv));
			return FALSE;
		}
#if ENABLE_GM_LUA_COMMANDS
		int ret = luaL_dostring(g_pLuaState, szComParam);
		if (ret != 0)
		{
			ToLogService("lua", LogLevel::Error, "GM lua command failed because luaL_dostring returned error code {}", ret);
			return FALSE;
		}
		//C_PRINT("%s: lua %s\n", GetName(), pszParam);
		ToLogService("common", "lua executed script_length={}", static_cast<int>(strlen(szComParam)));
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
#else
		return FALSE;
#endif
	}
	else if (!strcmp(szComHead, g_Command.m_cLuaall)) // GameServer
	{
		ToLogService("common", "luaall request script_length={}", static_cast<int>(strlen(szComParam)));
		if (!CanExecuteGmLuaCommand(uchGMLv))
		{
			SystemNotice("GM Lua commands are disabled on this server build.");
			ToLogService("lua", LogLevel::Error, "GM luaall command rejected by policy build_enabled={} gm_level={}", kGmLuaCommandsEnabled ? 1 : 0, static_cast<int>(uchGMLv));
			return FALSE;
		}
#if ENABLE_GM_LUA_COMMANDS
		//  :  Lua-   GameServer
		auto WtPk = net::msg::serialize(net::msg::MmDoStringMessage{GetID(), szComParam});
		ReflectINFof(this, WtPk);
		C_PRINT("%s: lua_all %s\n", GetName(), safeParamForLog.c_str());
		ToLogService("common", "luaall broadcast script_length={}", static_cast<int>(strlen(szComParam)));
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
#else
		return FALSE;
#endif
	}
	else if (!strcmp(szComHead, "setping"))
	{
		ToLogService("common", "setping request args={}", szComParam);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "setping requires ping value");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n != 1 || strList[0].empty())
		{
			ToLogService("errors", "setping requires ping value");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		long parsedPing = 0;
		if (!ParseLongStrict(strList[0], 0, 60000, parsedPing))
		{
			ToLogService("errors", "setping rejected invalid ping value: {}", strList[0]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		Long	lPing = parsedPing;
		m_lSetPing = lPing;
		SendPreMoveTime();
		ToLogService("common", "setping applied ping override: {}", lPing);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if (!strcmp(szComHead, "getping"))
	{
		ToLogService("common", "getping request received");
		//SystemNotice("ping%d", m_SMoveInit.usPing);
		SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00033), m_SMoveInit.usPing);
		ToLogService("common", "getping inspected current_ping={}", m_SMoveInit.usPing);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if (!strcmp(szComHead, "senddata"))
	{
		ToLogService("common", "senddata request args={}", szComParam);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "senddata requires send interval and payload length");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n != 2 || strList[0].empty() || strList[1].empty())
		{
			ToLogService("errors", "senddata requires send interval and payload length");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}

		unsigned long intervalMs = 0;
		unsigned long payloadLen = 0;
		if (!ParseUnsignedLongStrict(strList[0], kMinDiagnosticPacketIntervalMs, kMaxDiagnosticPacketIntervalMs, intervalMs) ||
			!ParseUnsignedLongStrict(strList[1], 0, kMaxDiagnosticPayloadBytes, payloadLen))
		{
			ToLogService("errors", "senddata rejected interval={} payload_length={}", strList[0], strList[1]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}

		m_timerNetSendFreq.SetInterval(static_cast<DWORD>(intervalMs));
		m_ulNetSendLen = static_cast<uLong>(payloadLen);
		ToLogService("common", "senddata updated network send interval={} payload_length={}", intervalMs, payloadLen);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if (!strcmp(szComHead, "setpinginfo"))
	{
		ToLogService("common", "setpinginfo request args={}", szComParam);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "setpinginfo requires ping interval and payload length");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n != 2 || strList[0].empty() || strList[1].empty())
		{
			ToLogService("errors", "setpinginfo requires ping interval and payload length");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}

		unsigned long intervalMs = 0;
		unsigned long payloadLen = 0;
		if (!ParseUnsignedLongStrict(strList[0], kMinDiagnosticPacketIntervalMs, kMaxDiagnosticPacketIntervalMs, intervalMs) ||
			!ParseUnsignedLongStrict(strList[1], 0, kMaxDiagnosticPayloadBytes, payloadLen))
		{
			ToLogService("errors", "setpinginfo rejected interval={} payload_length={}", strList[0], strList[1]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}

		m_timerPing.SetInterval(static_cast<DWORD>(intervalMs));
		m_ulPingDataLen = static_cast<uLong>(payloadLen);
		ToLogService("common", "setpinginfo updated ping interval={} payload_length={}", intervalMs, payloadLen);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if (!strcmp(szComHead, g_Command.m_cAddkb)) // [,WorldID]
	{
		ToLogService("common", "addkb request args={}", szComParam);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "addkb requires capacity and optional world id");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n < 1 || n > 2 || strList[0].empty())
		{
			ToLogService("errors", "addkb requires capacity and optional world id");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		short sAddCap = 0;
		if (!ParseShortStrict(strList[0], 1, SHRT_MAX, sAddCap))
		{
			ToLogService("errors", "addkb rejected invalid capacity: {}", strList[0]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		CCharacter	*pCCha = this;
		unsigned long targetWorldId = 0;
		if (n == 2)
		{
			if (!ParseUnsignedLongStrict(strList[1], 0, ULONG_MAX, targetWorldId))
			{
				ToLogService("errors", "addkb rejected invalid target world id={}", strList[1]);
				SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
				return FALSE;
			}
			pCCha = g_pGameApp->FindChaByID(targetWorldId);
		}
		if (!pCCha)
		{
			ToLogService("errors", "addkb failed because target world id={} was not found for add_capacity={}", n == 2 ? targetWorldId : 0, sAddCap);
			//SystemNotice(".!");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00034));
			return FALSE;
		}

		if (!pCCha->AddKitbagCapacity(sAddCap))
		{
			ToLogService("errors", "addkb failed because AddKitbagCapacity returned false for target={}, add_capacity={}", pCCha->GetName(), sAddCap);
			//SystemNotice(" %s .!", pCCha->GetName());
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00035), pCCha->GetName());
			return FALSE;
		}
		else
		{
			//pCCha->SystemNotice(" %d.!", pCCha->m_CKitbag.GetCapacity());
			pCCha->SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00036), pCCha->m_CKitbag.GetCapacity());
			if (pCCha != this)
				//SystemNotice(" %s  %d.!", pCCha->GetName(), pCCha->m_CKitbag.GetCapacity());
				SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00037), pCCha->GetName(), pCCha->m_CKitbag.GetCapacity());
			ToLogService("common", "addkb succeeded for target={} add_capacity={} new_capacity={}", pCCha->GetName(), sAddCap, pCCha->m_CKitbag.GetCapacity());
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
	}
	else if (!strcmp(szComHead, "itemvalid")) // 
	{
		ToLogService("common", "itemvalid request args={}", szComParam);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "itemvalid requires position id and valid flag");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00038));
			return FALSE;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n != 2)
		{
			ToLogService("errors", "itemvalid requires exactly 2 arguments");
			//SystemNotice("!");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00038));
			return FALSE;
		}
		short sPosID = 0;
		long validFlag = 0;
		if (!ParseShortStrict(strList[0], 0, SHRT_MAX, sPosID) ||
			!ParseLongStrict(strList[1], 0, 1, validFlag))
		{
			ToLogService("errors", "itemvalid rejected invalid position id or valid flag: {}, {}", strList[0], strList[1]);
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00038));
			return FALSE;
		}
		bool	bValid = validFlag != 0;

		if (!SetKitbagItemValid(sPosID, bValid))
		{
			ToLogService("errors", "itemvalid failed because SetKitbagItemValid returned false for position_id={}, valid={}", sPosID, bValid);
			//SystemNotice("!");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00039));
			return FALSE;
		}
		else
		{
			ToLogService("common", "itemvalid updated position_id={} valid={}", sPosID, bValid);
			ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
			return TRUE;
		}
	}
	else if (!strcmp(szComHead, "scroll")) {
		ToLogService("common", "scroll request notice_length={}", static_cast<int>(strlen(szComParam)));
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "scroll requires notice text");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return FALSE;
		}
		g_pGameApp->ScrollNotice(szComParam, 2);
		ToLogService("common", "scroll broadcasted notice_length={}", strlen(szComParam));
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}
	else if (!strcmp(szComHead, "generatecharbag")) {					
	ToLogService("common", "generatecharbag request target_param={}", szComParam);
	const char *charname = szComParam;
	if (!charname || !charname[0])
	{
		ToLogService("errors", "generatecharbag requires target player name");
		SystemNotice("generatecharbag failed!");
		return FALSE;
	}
	CCharacter *player = g_pGameApp->FindChaByName(charname);
	if (!player)
	{
		ToLogService("errors", "generatecharbag target player not found: {}", charname);
		SystemNotice("generatecharbag failed!");
		return FALSE;
	}
	if (!player->GetPlayer() || !player->GetPlayer()->GetBank())
	{
		ToLogService("errors", "generatecharbag bank container not available for target={}", charname);
		SystemNotice("generatecharbag failed!");
		return FALSE;
	}
	CKitbag inventory[2];
	inventory[0] = player->m_CKitbag;
	inventory[1] = *player->GetPlayer()->GetBank();
	auto equipmentLinks = player->m_SChaPart.SLink;
	char buf2[50];
	char buf3[1024];
	int inventoryItemCount = 0;
	int bankItemCount = 0;
	int equipmentItemCount = 0;
	if (!BuildSafeCharacterExportFileName(charname, player->GetID(), buf2, sizeof(buf2)))
	{
		ToLogService("errors", "generatecharbag failed to build safe filename for target={}", charname);
		SystemNotice("generatecharbag failed!");
		return FALSE;
	}
	ofstream myfile;
	myfile.open(buf2, ios::out | ios::app);
	if (myfile.is_open())
	{
		bool dumpFailed = false;
		for (int p = 0; p < 2; p++) {
			if (p == 0) {
				myfile << "INVENTORY ITEMS: \n";
			}
			else {
				myfile << "BANK ITEMS: \n";
			}
			for (int i = 0; i < inventory[p].GetCapacity(); i++) {
				if (inventory[p].GetGridContByID(i)) {
					CItemRecord* pItemRecord = GetItemRecordInfo(inventory[p].GetGridContByID(i)->sID);
					if (!pItemRecord)
					{
						dumpFailed = true;
						ToLogService("errors", "generatecharbag item record not found for target={} storage={} slot={} item_id={}", charname, p == 0 ? "inventory" : "bank", i, inventory[p].GetGridContByID(i)->sID);
						break;
					}
					if (!WriteGenerateCharBagHeader(myfile, dumpFailed, charname, buf3, sizeof(buf3), false,
						"Item Name: %s; Item ID: %d; Position ID: %d\n;",
						pItemRecord->szName.c_str(),
						inventory[p].GetGridContByID(i)->sID,
						i))
						break;
					if (p == 0)
						inventoryItemCount++;
					else
						bankItemCount++;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "STR (raw): %d. STR (%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(26), inventory[p].GetGridContByID(i)->GetInstAttr(1)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "AGI (raw): %d. AGI (%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(27), inventory[p].GetGridContByID(i)->GetInstAttr(2)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "DEX (raw): %d. DEX (%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(28), inventory[p].GetGridContByID(i)->GetInstAttr(3)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "CON (raw): %d. CON (%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(29), inventory[p].GetGridContByID(i)->GetInstAttr(4)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "STA (raw): %d. STA (%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(30), inventory[p].GetGridContByID(i)->GetInstAttr(5)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "LUCK (raw): %d. LUCK (%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(31), inventory[p].GetGridContByID(i)->GetInstAttr(6)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "ASPD (raw): %d. ASPD(%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(32), inventory[p].GetGridContByID(i)->GetInstAttr(7)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "ADIS (raw): %d. ADIS (%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(33), inventory[p].GetGridContByID(i)->GetInstAttr(8)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "MNATK (raw): %d. MNATK (%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(34), inventory[p].GetGridContByID(i)->GetInstAttr(9)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "MXATK (raw): %d. MXATK (%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(35), inventory[p].GetGridContByID(i)->GetInstAttr(10)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "DEF (raw): %d. DEF(%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(36), inventory[p].GetGridContByID(i)->GetInstAttr(11)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "MXHP (raw): %d. MXHP(%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(37), inventory[p].GetGridContByID(i)->GetInstAttr(12)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "MXSP (raw): %d. MXSP(%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(38), inventory[p].GetGridContByID(i)->GetInstAttr(13)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "FLEE (raw): %d. FLEE(%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(39), inventory[p].GetGridContByID(i)->GetInstAttr(14)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "HIT (raw): %d. HIT(%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(40), inventory[p].GetGridContByID(i)->GetInstAttr(15)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "CRT (raw): %d. CRT(%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(41), inventory[p].GetGridContByID(i)->GetInstAttr(16)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "MF (raw): %d. MF(%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(42), inventory[p].GetGridContByID(i)->GetInstAttr(17)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "HREC (raw): %d. HREC(%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(43), inventory[p].GetGridContByID(i)->GetInstAttr(18)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "SREC (raw): %d. SREC(%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(44), inventory[p].GetGridContByID(i)->GetInstAttr(19)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "MSPD (raw): %d. MSPD(%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(45), inventory[p].GetGridContByID(i)->GetInstAttr(20)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "COL (raw): %d. COL(%%): %2.2f\n", inventory[p].GetGridContByID(i)->GetInstAttr(46), inventory[p].GetGridContByID(i)->GetInstAttr(21)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, false, "PDEF (raw): %d. PDEF(%%): %2.2f\n\n", inventory[p].GetGridContByID(i)->GetInstAttr(47), inventory[p].GetGridContByID(i)->GetInstAttr(22)))
						break;

				}
			}
			myfile << "=========================================\n";
			if (dumpFailed)
				break;
		}
		if (!dumpFailed)
		{
			myfile << "EQUIPMENTS: \n";
			for (int i = 0; i < 34; i++) {
				if (equipmentLinks[i].sID) {
					if (!WriteGenerateCharBagHeader(myfile, dumpFailed, charname, buf3, sizeof(buf3), true,
						"Item ID: %d; SLink (position) ID: %d\n;",
						equipmentLinks[i].sID,
						i))
						break;
					equipmentItemCount++;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "STR (raw): %d. STR (%%): %2.2f\n", equipmentLinks[i].GetInstAttr(26), equipmentLinks[i].GetInstAttr(1)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "AGI (raw): %d. AGI (%%): %2.2f\n", equipmentLinks[i].GetInstAttr(27), equipmentLinks[i].GetInstAttr(2)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "DEX (raw): %d. DEX (%%): %2.2f\n", equipmentLinks[i].GetInstAttr(28), equipmentLinks[i].GetInstAttr(3)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "CON (raw): %d. CON (%%): %2.2f\n", equipmentLinks[i].GetInstAttr(29), equipmentLinks[i].GetInstAttr(4)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "STA (raw): %d. STA (%%): %2.2f\n", equipmentLinks[i].GetInstAttr(30), equipmentLinks[i].GetInstAttr(5)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "LUCK (raw): %d. LUCK (%%): %2.2f\n", equipmentLinks[i].GetInstAttr(31), equipmentLinks[i].GetInstAttr(6)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "ASPD (raw): %d. ASPD(%%): %2.2f\n", equipmentLinks[i].GetInstAttr(32), equipmentLinks[i].GetInstAttr(7)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "ADIS (raw): %d. ADIS (%%): %2.2f\n", equipmentLinks[i].GetInstAttr(33), equipmentLinks[i].GetInstAttr(8)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "MNATK (raw): %d. MNATK (%%): %2.2f\n", equipmentLinks[i].GetInstAttr(34), equipmentLinks[i].GetInstAttr(9)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "MXATK (raw): %d. MXATK (%%): %2.2f\n", equipmentLinks[i].GetInstAttr(35), equipmentLinks[i].GetInstAttr(10)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "DEF (raw): %d. DEF(%%): %2.2f\n", equipmentLinks[i].GetInstAttr(36), equipmentLinks[i].GetInstAttr(11)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "MXHP (raw): %d. MXHP(%%): %2.2f\n", equipmentLinks[i].GetInstAttr(37), equipmentLinks[i].GetInstAttr(12)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "MXSP (raw): %d. MXSP(%%): %2.2f\n", equipmentLinks[i].GetInstAttr(38), equipmentLinks[i].GetInstAttr(13)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "FLEE (raw): %d. FLEE(%%): %2.2f\n", equipmentLinks[i].GetInstAttr(39), equipmentLinks[i].GetInstAttr(14)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "HIT (raw): %d. HIT(%%): %2.2f\n", equipmentLinks[i].GetInstAttr(40), equipmentLinks[i].GetInstAttr(15)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "CRT (raw): %d. CRT(%%): %2.2f\n", equipmentLinks[i].GetInstAttr(41), equipmentLinks[i].GetInstAttr(16)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "MF (raw): %d. MF(%%): %2.2f\n", equipmentLinks[i].GetInstAttr(42), equipmentLinks[i].GetInstAttr(17)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "HREC (raw): %d. HREC(%%): %2.2f\n", equipmentLinks[i].GetInstAttr(43), equipmentLinks[i].GetInstAttr(18)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "SREC (raw): %d. SREC(%%): %2.2f\n", equipmentLinks[i].GetInstAttr(44), equipmentLinks[i].GetInstAttr(19)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "MSPD (raw): %d. MSPD(%%): %2.2f\n", equipmentLinks[i].GetInstAttr(45), equipmentLinks[i].GetInstAttr(20)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "COL (raw): %d. COL(%%): %2.2f\n", equipmentLinks[i].GetInstAttr(46), equipmentLinks[i].GetInstAttr(21)))
						break;
					if (!WriteGenerateCharBagStat(myfile, dumpFailed, charname, true, "PDEF (raw): %d. PDEF(%%): %2.2f\n\n", equipmentLinks[i].GetInstAttr(47), equipmentLinks[i].GetInstAttr(22)))
						break;
				}
				if (dumpFailed)
					break;
			}
		}
		myfile.close();
		if (dumpFailed)
		{
			ToLogService("errors", "generatecharbag dump aborted after partial export");
			SystemNotice("generatecharbag failed!");
			return FALSE;
		}
		ToLogService("common", "generatecharbag exported target={} filename={}", charname, buf2);
		ToLogService("common", "generatecharbag inventory_item_count={}", inventoryItemCount);
		ToLogService("common", "generatecharbag bank_item_count={}", bankItemCount);
		ToLogService("common", "generatecharbag equipment_item_count={}", equipmentItemCount);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		SystemNotice(".txt created!");
		return TRUE;
	}
	ToLogService("errors", "generatecharbag file open failed for target={} filename={}", charname, buf2);
	SystemNotice("generatecharbag failed!");
	return FALSE;
	}
	else if (!strcmp(szComHead, "editcharbag")) {
		ToLogService("common", "editcharbag request args={}", safeParamForLog);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "editcharbag requires exactly 5 non-empty comma-separated arguments");
			SystemNotice("editcharbag failed!");
			return FALSE;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n != 5 || strList[0].empty() || strList[1].empty() || strList[2].empty() || strList[3].empty() || strList[4].empty())
		{
			ToLogService("errors", "editcharbag requires exactly 5 non-empty comma-separated arguments");
			SystemNotice("editcharbag failed!");
			return FALSE;
		}
		const char* charname = strList[0].c_str();
		long positionIDLong = 0;
		long attrTypeLong = 0;
		long attrValueLong = 0;
		long typeLong = 0;
		if (!ParseLongStrict(strList[1], 0, SHRT_MAX, positionIDLong) ||
			!ParseLongStrict(strList[2], 0, LONG_MAX, attrTypeLong) ||
			!ParseLongStrict(strList[3], SHRT_MIN, SHRT_MAX, attrValueLong) ||
			!ParseLongStrict(strList[4], 1, 3, typeLong))
		{
			ToLogService("errors", "editcharbag rejected invalid numeric arguments");
			SystemNotice("editcharbag failed!");
			return FALSE;
		}
		int positionID = static_cast<int>(positionIDLong);
		int ATTR_TYPE = static_cast<int>(attrTypeLong);
		int ATTR_VALUE = static_cast<int>(attrValueLong);
		int TYPE = static_cast<int>(typeLong);
		CCharacter* player = g_pGameApp->FindChaByName(charname);
		if (!player)
		{
			ToLogService("errors", "editcharbag target player not found: {}", charname);
			SystemNotice("editcharbag failed!");
			return FALSE;
		}
		SItemGrid* targetItem = NULL;
		if (TYPE == 1) {
			if (positionID >= player->m_CKitbag.GetCapacity())
			{
				ToLogService("errors", "editcharbag inventory index out of range for target={} position_id={} capacity={}", charname, positionID, player->m_CKitbag.GetCapacity());
				SystemNotice("editcharbag failed!");
				return FALSE;
			}
			targetItem = player->m_CKitbag.GetGridContByID(positionID);
			if (!targetItem)
			{
				ToLogService("errors", "editcharbag inventory slot not found for target={} position_id={}", charname, positionID);
				SystemNotice("editcharbag failed!");
				return FALSE;
			}
		}
		else if (TYPE == 2) {
			if (positionID < 0 || positionID >= enumEQUIP_NUM)
			{
				ToLogService("errors", "editcharbag equipment index out of range for target={} position_id={}", charname, positionID);
				SystemNotice("editcharbag failed!");
				return FALSE;
			}
			targetItem = &player->m_SChaPart.SLink[positionID];
			if (!targetItem->sID)
			{
				ToLogService("errors", "editcharbag equipment slot is empty for target={} position_id={}", charname, positionID);
				SystemNotice("editcharbag failed!");
				return FALSE;
			}
		}
		else if (TYPE == 3) {
			if (!player->GetPlayer() || !player->GetPlayer()->GetBank())
			{
				ToLogService("errors", "editcharbag bank container not available for target={}", charname);
				SystemNotice("editcharbag failed!");
				return FALSE;
			}
			if (positionID >= player->GetPlayer()->GetBank()->GetCapacity())
			{
				ToLogService("errors", "editcharbag bank index out of range for target={} position_id={} capacity={}", charname, positionID, player->GetPlayer()->GetBank()->GetCapacity());
				SystemNotice("editcharbag failed!");
				return FALSE;
			}
			targetItem = player->GetPlayer()->GetBank()->GetGridContByID(positionID);
			if (!targetItem)
			{
				ToLogService("errors", "editcharbag bank slot not found for target={} position_id={}", charname, positionID);
				SystemNotice("editcharbag failed!");
				return FALSE;
			}
		}
		else
		{
			ToLogService("errors", "editcharbag type must be 1 (inventory), 2 (equipment), or 3 (bank)");
			SystemNotice("editcharbag failed!");
			return FALSE;
		}
		bool p = targetItem->SetInstAttr(ATTR_TYPE, ATTR_VALUE);
		if (!p)
		{
			ToLogService("errors", "editcharbag SetInstAttr failed for target={}, position_id={}, attr_type={}, attr_value={}, type={}", charname, positionID, ATTR_TYPE, ATTR_VALUE, TYPE);
			SystemNotice("editcharbag failed!");
			return FALSE;
		}
		
		char buf_notice[128] = {};
		if (_snprintf_s(buf_notice, sizeof(buf_notice), _TRUNCATE, "Attribute updated (1 is ok, 0 is not ok) =  %d", p) < 0)
		{
			buf_notice[0] = '\0';
			ToLogService("errors", "editcharbag result format overflow for target={}, position_id={}, attr_type={}, attr_value={}, type={}", charname, positionID, ATTR_TYPE, ATTR_VALUE, TYPE);
			SystemNotice("editcharbag failed!");
			return FALSE;
		}
		SystemNotice("%s", buf_notice);
		player->SynKitbagNew(enumSYN_KITBAG_PICK);
		ToLogService("common", "editcharbag updated target={} position_id={} type={}", charname, positionID, TYPE);
		ToLogService("common", "editcharbag updated item_id={} attr_type={} attr_value={}", targetItem->sID, ATTR_TYPE, ATTR_VALUE);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), pszCmd, safeParamForLog);
		return TRUE;
	}

	


	SystemNotice("Invalid command!");
	ToLogService("errors", "DoGMCommand received unsupported command: {} {}", pszCmd, safeParamForLog);
	return FALSE;
}

// 
void CCharacter::DoCommand_CheckStatus(cChar *pszCommand, uLong ulLen)
{
	ToLogService("common", "DoCommand_CheckStatus request command_length={}", static_cast<unsigned long>(ulLen));
	if (!pszCommand || ulLen == 0 || pszCommand[0] == '\0')
	{
		ToLogService("errors", "DoCommand_CheckStatus received empty command buffer");
		return;
	}

	Char szComHead[256], szComParam[256];
	char szStatusCommand[256] = {};
	std::string	strList[10];

	const size_t boundedStatusCommandLength = strnlen_s(pszCommand, ulLen);
	if (boundedStatusCommandLength >= sizeof(szStatusCommand))
	{
		ToLogService("errors", "DoCommand_CheckStatus command text truncated before parsing");
		return;
	}
	if (strncpy_s(szStatusCommand, sizeof(szStatusCommand), pszCommand, boundedStatusCommandLength) != 0)
	{
		ToLogService("errors", "DoCommand_CheckStatus command text copy failed");
		return;
	}
	if (strspn(szStatusCommand, " ") >= boundedStatusCommandLength)
	{
		ToLogService("errors", "DoCommand_CheckStatus received whitespace-only command buffer");
		return;
	}

	int n = Util_ResolveTextLine(szStatusCommand, strList, 10, ' ');
	std::string commandHead = n > 0 ? strList[0] : "";
	_strlwr_s(commandHead.data(), commandHead.size() + 1);
	if (commandHead.size() >= sizeof(szComHead))
	{
		ToLogService("errors", "DoCommand_CheckStatus command head truncated before dispatch");
		return;
	}
	CopySuperCommandText(szComHead, sizeof(szComHead), commandHead.c_str(), "DoCommand_CheckStatus.szComHead");
	if (szComHead[0] == '\0')
	{
		ToLogService("errors", "DoCommand_CheckStatus command head copy failed");
		return;
	}
	if (n > 1 && strList[1].size() >= sizeof(szComParam))
	{
		ToLogService("errors", "DoCommand_CheckStatus command parameter truncated before dispatch");
		return;
	}
	CopySuperCommandText(szComParam, sizeof(szComParam), n > 1 ? strList[1].c_str() : "", "DoCommand_CheckStatus.szComParam");
	if (n > 1 && szComParam[0] == '\0')
	{
		ToLogService("errors", "DoCommand_CheckStatus command parameter copy failed");
		return;
	}

	string strCmd   = szComHead;
	string strParam = szComParam;

	if(strCmd=="game_status")	 // gameserver
	{
		ToLogService("common", "game_status request received");
		char szInfo[255] = {};
		if (_snprintf_s(szInfo, sizeof(szInfo), _TRUNCATE, "fps:%d tick:%d player:%d mgr:%d\n", g_pGameApp->m_dwFPS, 
			                     g_pGameApp->m_dwRunCnt, g_pGameApp->m_dwPlayerCnt,
								 g_pGameApp->m_dwActiveMgrUnit) < 0)
		{
			szInfo[0] = '\0';
			ToLogService("errors", "game_status format overflow");
			return;
		}
		SystemNotice("%s", szInfo);
		ToLogService("common", "game_status reported fps={} tick={} player={} mgr={}", g_pGameApp->m_dwFPS, g_pGameApp->m_dwRunCnt, g_pGameApp->m_dwPlayerCnt, g_pGameApp->m_dwActiveMgrUnit);
	}
	else if (strCmd=="ping_game") // GameServerping
	{
		ToLogService("common", "ping_game request args={}", szComParam);
		if (szComParam[0] == '\0')
		{
			ToLogService("errors", "ping_game requires target player name");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return;
		}
		int n = Util_ResolveTextLine(szComParam, strList, 10, ',');
		if (n < 1 || strList[0].empty())
		{
			ToLogService("errors", "ping_game requires target player name");
			SystemNotice(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00032));
			return;
		}
		//  :   
		auto WtPk = net::msg::serialize(net::msg::MmQueryChaPingMessage{GetID(), strList[0]});
		ReflectINFof(this, WtPk);
		ToLogService("common", "ping_game queried target_name={}", strList[0]);
		ToLogService("common", "ChaID: {}, ChaName: {}, CMD: {}, Param: {}", GetPlayer()->GetID(), GetName(), szComHead, szComParam);
	}
	else
	{
		ToLogService("errors", "DoCommand_CheckStatus received unsupported command: {}", strCmd);
	}
}

	
// NPC 
void NPC_PrivateTalk(CCharacter* pCha, const SHelpNPC& helpNpc, const char* pszText)
{
	if (!pCha || !pszText)
	{
		ToLogService("errors", LogLevel::Error, "NPC_PrivateTalk skipped because talk participants or text are null");
		return;
	}
	Entity* entity = g_pGameApp ? g_pGameApp->IsMapEntity(helpNpc.ulID, helpNpc.lHandle) : nullptr;
	if (!entity || !entity->IsCharacter())
	{
		ToLogService("errors", LogLevel::Warning, "NPC_PrivateTalk skipped stale help NPC. name={}, id={}, handle={}",
			helpNpc.szName, helpNpc.ulID, helpNpc.lHandle);
		return;
	}
	//  :   NPC
	auto wpk = net::msg::serialize(net::msg::McSayMessage{static_cast<int64_t>(helpNpc.ulID), pszText, 0});
	pCha->ReflectINFof(pCha, wpk);
}		

// 
void CCharacter::HandleHelp(cChar *pszCommand, uLong ulLen)
{
	ToLogService("common", "HandleHelp request command_length={}", static_cast<unsigned long>(ulLen));
	if(!pszCommand)
	{
		ToLogService("errors", "HandleHelp skipped because command buffer is null");
		return;
	}
	
	if(ulLen==0 || pszCommand[0]=='\0') 
	{
		//SystemNotice( "?" );
		ToLogService("errors", "HandleHelp rejected empty command buffer");
		SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00040) );
		return;
	}

	// npc, 
	if(GetSubMap()==NULL)
	{
		ToLogService("errors", "HandleHelp skipped because submap is null");
		return;
	}
	if(strcmp(GetSubMap()->GetName(), "garner")!=0)
	{
		ToLogService("errors", "HandleHelp skipped because map is unsupported: {}", GetSubMap()->GetName());
		return;
	}

	int x = this->GetPos().x / 100;
	int y = this->GetPos().y / 100;

	SHelpNPC helpNpc;
	if(!ResolveFirstHelpNPC(helpNpc))
	{
		ToLogService("errors", "HandleHelp skipped because help NPC list is empty");
		return;
	}

	if(! ( abs(x - 2222) < 4 && abs(y - 2888) < 4) )
	{
		//SystemNotice( "!" );
		ToLogService("errors", "HandleHelp rejected because player is outside help area: x={} y={}", x, y);
		SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00041) );
		return;
	}
	
	char szHelpCommand[256] = {};
	const size_t boundedHelpCommandLength = strnlen_s(pszCommand, ulLen);
	if (boundedHelpCommandLength >= sizeof(szHelpCommand))
	{
		ToLogService("errors", "HandleHelp command text truncated before parsing");
		SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00040) );
		return;
	}
	if (strncpy_s(szHelpCommand, sizeof(szHelpCommand), pszCommand, boundedHelpCommandLength) != 0)
	{
		ToLogService("errors", "HandleHelp command text copy failed");
		SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00040) );
		return;
	}

	std::string	strList[3];
	int n = Util_ResolveTextLine(szHelpCommand, strList, 3, ' ');
	if (n < 1 || strList[0].empty())
	{
		ToLogService("errors", "HandleHelp failed to parse command text: {}", szHelpCommand);
		SystemNotice( RES_STRING(GM_CHARACTERSUPERCMD_CPP_00040) );
		return;
	}
	ToLogService("common", "HandleHelp request keyword={}", strList[0]);
	
	const char *pszHelp = FindHelpInfo(strList[0].c_str());


	char szTip[128] = {};
	if (_snprintf_s(szTip, sizeof(szTip), _TRUNCATE, RES_STRING(GM_CHARACTERSUPERCMD_CPP_00042), strList[0].c_str()) < 0)
	{
		szTip[0] = '\0';
		ToLogService("errors", "help tip format overflow");
		return;
	}
	if(strList[0]=="time")	//
	{
		//SystemNotice( szTip );
		//GetCurrentTime()
		//SystemNotice( "force is strong with this one!");
		ToLogService("common", "HandleHelp matched time keyword without NPC reply");
	}
	//else if(strList[0]=="ryan" || strList[0]=="")
	else if(strList[0]=="ryan" || strList[0]==RES_STRING(GM_CHARACTERSUPERCMD_CPP_00043))
	{
		SystemNotice( "%s", szTip );
		NPC_PrivateTalk(this, helpNpc, "force is strong with this one!");
		ToLogService("common", "HandleHelp served special keyword={}", strList[0]);
		return;
	}
	
	if(pszHelp==NULL)
	{
		SystemNotice( "%s", szTip );
		NPC_PrivateTalk(this, helpNpc, RES_STRING(GM_CHARACTERSUPERCMD_CPP_00044));
		ToLogService("errors", "HandleHelp fallback because help keyword is missing: {}", strList[0]);
	}
	else
	{
		//if(strcmp(GetName(), "")==0) // ,
		if(strcmp(GetName(), RES_STRING(GM_CHARACTERSUPERCMD_CPP_00043))==0) // ,
		{
			SystemNotice( "%s", szTip );
			NPC_PrivateTalk(this, helpNpc, pszHelp);
			ToLogService("common", "HandleHelp delivered keyword={} payment=free", strList[0]);
		}
		//else if(TakeMoney("", 100))
		else if(TakeMoney(RES_STRING(GM_CHARACTERSUPERCMD_CPP_00045), 100))
		{
			SystemNotice( "%s", szTip );
			NPC_PrivateTalk(this, helpNpc, pszHelp);
			ToLogService("common", "HandleHelp delivered keyword={} payment=paid", strList[0]);
		}
		else
		{
			SystemNotice( "%s", szTip );
			NPC_PrivateTalk(this, helpNpc, RES_STRING(GM_CHARACTERSUPERCMD_CPP_00046) );
			ToLogService("errors", "HandleHelp rejected paid help because TakeMoney failed for keyword={}", strList[0]);
		}
	}
}
