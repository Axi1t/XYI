#include "stdafx.h"
#include "Config.h"
#include "IniFile.h"
#include "StringLib.h"
#include <fstream>

using namespace std;

char	szConfigFileN[defCONFIG_FILE_NAME_LEN] = "GameServer00.cfg";
CGameConfig g_Config;
CGameCommand g_Command;

namespace
{
	std::string TrimConfigValue(std::string value)
	{
		const auto comment = value.find("//");
		if (comment != std::string::npos)
			value.erase(comment);

		const auto first = value.find_first_not_of(" \t\r\n");
		if (first == std::string::npos)
			return "";

		const auto last = value.find_last_not_of(" \t\r\n");
		return value.substr(first, last - first + 1);
	}

	std::vector<std::string> LoadMapListFromConfig(const char* pszFileName)
	{
		std::vector<std::string> maps;
		std::ifstream file(pszFileName);
		if (!file.is_open())
			return maps;

		bool inMapSection = false;
		std::string line;
		while (std::getline(file, line))
		{
			auto trimmed = TrimConfigValue(line);
			if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#' || trimmed[0] == '/')
				continue;

			if (trimmed.front() == '[')
			{
				inMapSection = trimmed == "[Map]";
				continue;
			}

			if (!inMapSection)
				continue;

			const auto eq = trimmed.find('=');
			if (eq == std::string::npos)
				continue;

			auto key = TrimConfigValue(trimmed.substr(0, eq));
			auto value = TrimConfigValue(trimmed.substr(eq + 1));
			if (key == "map" && !value.empty())
			{
				maps.push_back(value);
			}
			else if (key == "maps" && !value.empty())
			{
				auto values = SplitString(value);
				maps.insert(maps.end(), values.begin(), values.end());
			}
		}

		return maps;
	}
}

CGameConfig::CGameConfig()
{
	SetDefault();
}

void CGameConfig::SetDefault()
{
	m_nGateCnt = 0;
	m_lSocketAlive = 1;
	m_mapList.clear();
	m_mapOK.clear();
	strncpy_s(m_szDBIP, sizeof(m_szDBIP), "192.168.1.233", _TRUNCATE);
	strncpy_s(m_szDBUsr, sizeof(m_szDBUsr), "usr", _TRUNCATE);
	strncpy_s(m_szDBPass, sizeof(m_szDBPass), "22222", _TRUNCATE);

	memset(m_szTradeLogDBIP, 0, sizeof(m_szTradeLogDBIP));
	memset(m_szTradeLogDBName, 0, sizeof(m_szTradeLogDBName));
	memset(m_szTradeLogDBUsr, 0, sizeof(m_szTradeLogDBUsr));
	memset(m_szTradeLogDBPass, 0, sizeof(m_szTradeLogDBPass));

	memset( m_szEqument, 0, MAX_MAPNAME_LENGTH );
	m_nMaxPly = 3000;
	m_nMaxCha = 15000;
	m_nMaxItem = 10000;
	m_nMaxTNpc = 300;

	m_lItemShowTime = 300 * 1000;
	m_lItemProtTime = 30  * 1000;
	m_lSayInterval  =  3  * 1000;

	m_chMapMask = 1;
	m_lDBSave = 20 * 60 * 1000;

	strncpy_s(m_szResDir, sizeof(m_szResDir), "", _TRUNCATE);
	strncpy_s(m_szLogDir, sizeof(m_szLogDir), "log\\", _TRUNCATE);

	m_bLogAI		= FALSE;
	m_bLogCha		= FALSE;
	m_bLogCal		= FALSE;
	m_bLogMission	= FALSE;

	m_bSuperCmd     = FALSE;

	m_vGMCmd.clear();

	m_bLogDB        = FALSE;

	m_bTradeLogIsConfig = FALSE;

	m_sGuildNum = 80;
	m_sGuildTryNum = 80;
	m_bOfflineMode = FALSE;
	m_bBlindChaos = FALSE;
	strncpy_s(m_szChaosMap, sizeof(m_szChaosMap), "NONE", _TRUNCATE);
	m_bInstantIGS = FALSE;
	m_lWeather = 120;
	m_dwStallTime = 48;
	memset(m_cSaveState, 0, sizeof(m_cSaveState));
	_assetDbPath = "gamedata.sqlite";
}

bool CGameConfig::Load(char *pszFileName)
{
	if (!pszFileName || pszFileName[0] == '\0') {
		ToLogService("common", LogLevel::Error, "Config file name is null or empty");
		return false;
	}

	ToLogService("common", "Load Game Config File [{}]", pszFileName);

	try {
		auto cfg = dbc::IniFile(pszFileName);

		auto& id = cfg["ID"];
		strncpy_s(m_szName, sizeof(m_szName), id.GetString("name", m_szName).c_str(), _TRUNCATE);
		strncpy_s(m_szEqument, sizeof(m_szEqument), id.GetString("equment").c_str(), _TRUNCATE);

		// [Gate]
		auto gateParts = SplitString(cfg["Gate"].GetString("gate"));
		if (gateParts.size() >= 2 && m_nGateCnt < MAX_GATE) {
			strncpy_s(m_szGateIP[m_nGateCnt], sizeof(m_szGateIP[0]), gateParts[0].c_str(), _TRUNCATE);
			try {
				int port = std::stoi(gateParts[1]);
				if (port < 1 || port > 65535) {
					ToLogService("common", LogLevel::Error, "Gate port {} out of valid range [1..65535]", port);
				} else {
					m_nGatePort[m_nGateCnt] = port;
					m_nGateCnt++;
				}
			} catch (const std::exception& e) {
				ToLogService("common", LogLevel::Error, "Invalid gate port '{}': {}", gateParts[1], e.what());
			}
		}

		m_mapList = LoadMapListFromConfig(pszFileName);
		if (m_mapList.empty())
			m_mapList = SplitString(cfg["Map"].GetString("maps"));
		m_mapOK.resize(m_mapList.size(), 0);

		// [Database]
		auto& db = cfg["Database"];
		strncpy_s(m_szDBName, sizeof(m_szDBName), db.GetString("db_name", m_szDBName).c_str(), _TRUNCATE);
		strncpy_s(m_szDBIP, sizeof(m_szDBIP), db.GetString("db_ip", m_szDBIP).c_str(), _TRUNCATE);
		strncpy_s(m_szDBUsr, sizeof(m_szDBUsr), db.GetString("db_usr", m_szDBUsr).c_str(), _TRUNCATE);
		strncpy_s(m_szDBPass, sizeof(m_szDBPass), db.GetString("db_pass", m_szDBPass).c_str(), _TRUNCATE);

		// AUD-001: Environment variable overrides for secrets (allow cfg files to omit credentials)
		const char* envDbPass = std::getenv("GS_DB_PASS");
		if (envDbPass && envDbPass[0] != '\0')
			strncpy_s(m_szDBPass, sizeof(m_szDBPass), envDbPass, _TRUNCATE);
		const char* envDbUsr = std::getenv("GS_DB_USR");
		if (envDbUsr && envDbUsr[0] != '\0')
			strncpy_s(m_szDBUsr, sizeof(m_szDBUsr), envDbUsr, _TRUNCATE);

		_assetDbPath = cfg["Assets"].GetString("StringAssetPack", "gamedata.sqlite");

		// [Socket]
		m_lSocketAlive = static_cast<long>(cfg["Socket"].GetInt64("keep_alive", m_lSocketAlive));

		// [BaseID]
		auto baseIdStr = cfg["BaseID"].GetString("BaseID");
		if (!baseIdStr.empty()) {
			try {
				m_ulBaseID = std::stoul(baseIdStr, nullptr, 0);
			} catch (const std::exception& e) {
				ToLogService("common", LogLevel::Error, "Invalid BaseID '{}': {}", baseIdStr, e.what());
				m_ulBaseID = 0;
			}
		}

		// [Entity]
		auto& entity = cfg["Entity"];
		m_nMaxPly  = static_cast<int>(entity.GetInt64("max_ply", m_nMaxPly));
		m_nMaxCha  = static_cast<int>(entity.GetInt64("max_cha", m_nMaxCha));
		m_nMaxItem = static_cast<int>(entity.GetInt64("max_item", m_nMaxItem));
		m_nMaxTNpc = static_cast<int>(entity.GetInt64("max_tnpc", m_nMaxTNpc));

		// [Guild]
		auto& guild = cfg["Guild"];
		m_sGuildNum    = static_cast<short>(guild.GetInt64("guild_num", m_sGuildNum));
		m_sGuildTryNum = static_cast<short>(guild.GetInt64("guild_try_num", m_sGuildTryNum));

		// [Item]
		auto& item = cfg["Item"];
		m_lItemShowTime = static_cast<long>(item.GetInt64("item_show_time", m_lItemShowTime / 1000)) * 1000;
		m_lItemProtTime = static_cast<long>(item.GetInt64("item_prot_time", m_lItemProtTime / 1000)) * 1000;

		// [Interval]
		auto& interval = cfg["Interval"];
		m_lSayInterval = static_cast<long>(interval.GetInt64("say_interval", m_lSayInterval / 1000)) * 1000;
		m_lWeather     = static_cast<long>(interval.GetInt64("weather_interval", m_lWeather));

		// [LOG]
		auto& log = cfg["LOG"];
		m_bLogCha     = static_cast<BOOL>(log.GetInt64("log_cha", m_bLogCha));
		m_bLogCal     = static_cast<BOOL>(log.GetInt64("log_cal", m_bLogCal));
		m_bLogAI      = static_cast<BOOL>(log.GetInt64("log_ai", m_bLogAI));
		m_bLogMission = static_cast<BOOL>(log.GetInt64("log_mission", m_bLogMission));

		// [Debug]
		auto& debug = cfg["Debug"];
		m_bSuperCmd = static_cast<BOOL>(debug.GetInt64("supercmd", m_bSuperCmd));
		auto gmcmdStr = debug.GetString("gmcmd");
		if (!gmcmdStr.empty())
			m_vGMCmd = SplitStringInt(gmcmdStr);

		// [Res]
		auto& res = cfg["Res"];
		strncpy_s(m_szResDir, sizeof(m_szResDir), res.GetString("res_dir", m_szResDir).c_str(), _TRUNCATE);
		strncpy_s(m_szLogDir, sizeof(m_szLogDir), res.GetString("log_dir", m_szLogDir).c_str(), _TRUNCATE);

		// [Large map switch]
		m_chMapMask = static_cast<unsigned char>(cfg["Large map switch"].GetInt64("db_mapmask", m_chMapMask));

		// [Corsairs]
		auto& corsairs = cfg["Corsairs"];
		m_bOfflineMode = static_cast<BOOL>(corsairs.GetInt64("stall_offline", m_bOfflineMode));
		m_bDiscStall   = static_cast<BOOL>(corsairs.GetInt64("stall_empty_dc", m_bDiscStall));
		m_dwStallTime  = static_cast<DWORD>(corsairs.GetInt64("stall_interval", m_dwStallTime));
		m_bInstantIGS  = static_cast<BOOL>(corsairs.GetInt64("igs_instant", m_bInstantIGS));
		strncpy_s(m_szChaosMap, sizeof(m_szChaosMap), corsairs.GetString("chaos_map", m_szChaosMap).c_str(), _TRUNCATE);
		m_bBlindChaos  = static_cast<BOOL>(corsairs.GetInt64("chaos_blind", m_bBlindChaos));

		auto persistStr = corsairs.GetString("persist_state");
		if (!persistStr.empty()) {
			auto states = SplitStringInt(persistStr);
			for (size_t i = 0; i < states.size() && i < 32; i++) {
				if (states[i] < 0 || states[i] > 255) {
					ToLogService("common", LogLevel::Warning, "persist_state value {} out of range [0..255], skipped", states[i]);
					continue;
				}
				m_cSaveState[i] = static_cast<unsigned char>(states[i]);
			}
		}

		// Trade log DB
		auto& tradeLog = cfg["TradeLog"];
		strncpy_s(m_szTradeLogDBIP, sizeof(m_szTradeLogDBIP), tradeLog.GetString("tradelog_db_ip").c_str(), _TRUNCATE);
		strncpy_s(m_szTradeLogDBName, sizeof(m_szTradeLogDBName), tradeLog.GetString("tradelog_db_name").c_str(), _TRUNCATE);
		strncpy_s(m_szTradeLogDBUsr, sizeof(m_szTradeLogDBUsr), tradeLog.GetString("tradelog_db_usr").c_str(), _TRUNCATE);
		strncpy_s(m_szTradeLogDBPass, sizeof(m_szTradeLogDBPass), tradeLog.GetString("tradelog_db_pass").c_str(), _TRUNCATE);

		// AUD-001: Environment variable overrides for trade log DB secrets
		const char* envTradeLogPass = std::getenv("GS_TRADELOG_DB_PASS");
		if (envTradeLogPass && envTradeLogPass[0] != '\0')
			strncpy_s(m_szTradeLogDBPass, sizeof(m_szTradeLogDBPass), envTradeLogPass, _TRUNCATE);
		const char* envTradeLogUsr = std::getenv("GS_TRADELOG_DB_USR");
		if (envTradeLogUsr && envTradeLogUsr[0] != '\0')
			strncpy_s(m_szTradeLogDBUsr, sizeof(m_szTradeLogDBUsr), envTradeLogUsr, _TRUNCATE);

		if (strlen(m_szTradeLogDBIP) > 0 && strlen(m_szTradeLogDBName) > 0 &&
			strlen(m_szTradeLogDBUsr) > 0 && strlen(m_szTradeLogDBPass) > 0)
			m_bTradeLogIsConfig = TRUE;
		else if (strlen(m_szTradeLogDBIP) > 0 || strlen(m_szTradeLogDBName) > 0)
			ToLogService("common", LogLevel::Warning, "TradeLog DB partially configured but missing fields; trade logging disabled");

		// Validate critical fields
		if (strlen(m_szDBIP) == 0) {
			ToLogService("common", LogLevel::Error, "Critical config missing: Database IP is empty");
			return false;
		}
		if (strlen(m_szDBName) == 0) {
			ToLogService("common", LogLevel::Error, "Critical config missing: Database name is empty");
			return false;
		}

		return true;
	} catch (const std::exception& e) {
		ToLogService("common", LogLevel::Error, "Config load error: {}", e.what());
		return false;
	}
}

bool CGameConfig::Reload(char *pszFileName)
{
	if (!pszFileName || pszFileName[0] == '\0') {
		ToLogService("common", LogLevel::Error, "Config file name is null or empty");
		return false;
	}

	ToLogService("common", "Reload Game Config File [{}]", pszFileName);

	dbc::IniFile cfg;
	try {
		cfg = dbc::IniFile(pszFileName);
	} catch (const std::exception& e) {
		ToLogService("common", LogLevel::Error, "Config reload error: {}", e.what());
		return false;
	}

	auto& guild = cfg["Guild"];
	m_sGuildNum    = static_cast<short>(guild.GetInt64("guild_num", m_sGuildNum));
	m_sGuildTryNum = static_cast<short>(guild.GetInt64("guild_try_num", m_sGuildTryNum));

	auto& corsairs = cfg["Corsairs"];
	m_bOfflineMode = static_cast<BOOL>(corsairs.GetInt64("stall_offline", m_bOfflineMode));
	m_bInstantIGS  = static_cast<BOOL>(corsairs.GetInt64("igs_instant", m_bInstantIGS));
	m_bDiscStall   = static_cast<BOOL>(corsairs.GetInt64("stall_empty_dc", m_bDiscStall));
	m_bBlindChaos  = static_cast<BOOL>(corsairs.GetInt64("chaos_blind", m_bBlindChaos));

	return true;
}

CGameCommand::CGameCommand()
{
	SetDefault();
}

void CGameCommand::SetDefault()
{
	strncpy_s(m_cMove, sizeof(m_cMove), "move", _TRUNCATE);
	strncpy_s(m_cMake, sizeof(m_cMake), "make", _TRUNCATE);
	strncpy_s(m_cNotice, sizeof(m_cNotice), "notice", _TRUNCATE);
	strncpy_s(m_cHide, sizeof(m_cHide), "hide", _TRUNCATE);
	strncpy_s(m_cUnhide, sizeof(m_cUnhide), "unhide", _TRUNCATE);
	strncpy_s(m_cGoto, sizeof(m_cGoto), "goto", _TRUNCATE);
	strncpy_s(m_cKick, sizeof(m_cKick), "kick", _TRUNCATE);
	strncpy_s(m_cMute, sizeof(m_cMute), "mute", _TRUNCATE);
	strncpy_s(m_cReload, sizeof(m_cReload), "reload", _TRUNCATE);
	strncpy_s(m_cRelive, sizeof(m_cRelive), "relive", _TRUNCATE);
	strncpy_s(m_cQcha, sizeof(m_cQcha), "qcha", _TRUNCATE);
	strncpy_s(m_cQitem, sizeof(m_cQitem), "qitem", _TRUNCATE);
	strncpy_s(m_cCall, sizeof(m_cCall), "call", _TRUNCATE);
	strncpy_s(m_cGamesvrstop, sizeof(m_cGamesvrstop), "gamesvrstop", _TRUNCATE);
	strncpy_s(m_cUpdateall, sizeof(m_cUpdateall), "updateall", _TRUNCATE);
	strncpy_s(m_cMisreload, sizeof(m_cMisreload), "misreload", _TRUNCATE);
	strncpy_s(m_cSummon, sizeof(m_cSummon), "summon", _TRUNCATE);
	strncpy_s(m_cSummonex, sizeof(m_cSummonex), "summonex", _TRUNCATE);
	strncpy_s(m_cKill, sizeof(m_cKill), "kill", _TRUNCATE);
	strncpy_s(m_cAddmoney, sizeof(m_cAddmoney), "addmoney", _TRUNCATE);
	strncpy_s(m_cAddexp, sizeof(m_cAddexp), "addexp", _TRUNCATE);
	strncpy_s(m_cAttr, sizeof(m_cAttr), "attr", _TRUNCATE);
	strncpy_s(m_cItemattr, sizeof(m_cItemattr), "itemattr", _TRUNCATE);
	strncpy_s(m_cSkill, sizeof(m_cSkill), "skill", _TRUNCATE);
	strncpy_s(m_cDelitem, sizeof(m_cDelitem), "delitem", _TRUNCATE);
	strncpy_s(m_cLuaall, sizeof(m_cLuaall), "lua_all", _TRUNCATE);
	strncpy_s(m_cAddkb, sizeof(m_cAddkb), "addkb", _TRUNCATE);
	strncpy_s(m_cLua, sizeof(m_cLua), "lua", _TRUNCATE);
	strncpy_s(m_cAddImp, sizeof(m_cAddImp), "addimp", _TRUNCATE);
	strncpy_s(m_cScrollNotice, sizeof(m_cScrollNotice), "scroll", _TRUNCATE);
	strncpy_s(m_cgenCharBag, sizeof(m_cgenCharBag), "gencharbag", _TRUNCATE);
	strncpy_s(m_cDistance, sizeof(m_cDistance), "distance", _TRUNCATE);
}

bool CGameCommand::Load(const char *pszFileName)
{
	ToLogService("common", "Load Command Config [{}]", pszFileName);

	auto cfg = dbc::IniFile(pszFileName);

	auto& cmds = cfg["Commands"];

	auto readCmd = [&]<size_t N>(const char* key, char (&dest)[N]) {
		auto val = cmds.GetString(key);
		if (!val.empty())
			strncpy_s(dest, val.c_str(), _TRUNCATE);
	};

	readCmd("cmd_move", m_cMove);
	readCmd("cmd_make", m_cMake);
	readCmd("cmd_notice", m_cNotice);
	readCmd("cmd_hide", m_cHide);
	readCmd("cmd_unhide", m_cUnhide);
	readCmd("cmd_goto", m_cGoto);
	readCmd("cmd_kick", m_cKick);
	readCmd("cmd_mute", m_cMute);
	readCmd("cmd_reload", m_cReload);
	readCmd("cmd_relive", m_cRelive);
	readCmd("cmd_qcha", m_cQcha);
	readCmd("cmd_qitem", m_cQitem);
	readCmd("cmd_call", m_cCall);
	readCmd("cmd_gamesvrstop", m_cGamesvrstop);
	readCmd("cmd_updateall", m_cUpdateall);
	readCmd("cmd_misreload", m_cMisreload);
	readCmd("cmd_summon", m_cSummon);
	readCmd("cmd_summonex", m_cSummonex);
	readCmd("cmd_kill", m_cKill);
	readCmd("cmd_addmoney", m_cAddmoney);
	readCmd("cmd_addexp", m_cAddexp);
	readCmd("cmd_attr", m_cAttr);
	readCmd("cmd_itemattr", m_cItemattr);
	readCmd("cmd_skill", m_cSkill);
	readCmd("cmd_delitem", m_cDelitem);
	readCmd("cmd_lua_all", m_cLuaall);
	readCmd("cmd_addkb", m_cAddkb);
	readCmd("cmd_lua", m_cLua);
	readCmd("cmd_addimp", m_cAddImp);
	readCmd("cmd_scroll", m_cScrollNotice);
	readCmd("cmd_gencharbag", m_cgenCharBag);
	readCmd("cmd_distance", m_cDistance);

	return true;
}
