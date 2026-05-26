#include "stdafx.h"
#include "lua_gamectrl.h"

#include <limits>
#include <mutex>
#include <sstream>

#include "Birthplace.h"
#include "EventHandler.h"
#include "Expand.h"
#include "GameDB.h"
#include "HarmRec.h"
#include "LuaAPI.h"

using namespace std;

std::list<SHelpNPC> g_HelpNPCList;

namespace {
std::mutex g_HelpListMutex;
std::mutex g_HelpNPCListMutex;
std::mutex g_TLMutex;
std::mutex g_TickCountMutex;
std::mutex g_UnlockItemMutex;

constexpr int kMaxLuaDBLogRows = 10000;
constexpr int kMaxLuaCharacterLifeTimeMs = 24 * 60 * 60 * 1000;
constexpr int kMaxLuaWeatherFrequencySeconds = 24 * 60 * 60;
constexpr int kMaxLuaWeatherDurationSeconds = 8 * 60 * 60;
constexpr int kWeatherFrequencyJitterMaxSeconds = 29;
constexpr int kMaxLuaSummonedPets = 5;

ULONGLONG GetMonotonicTickCountMs() {
	std::lock_guard<std::mutex> lock(g_TickCountMutex);
	static DWORD s_LastTick = GetTickCount();
	static ULONGLONG s_HighTicks = 0;

	const DWORD currentTick = GetTickCount();
	if (currentTick < s_LastTick) {
		s_HighTicks += (1ULL << 32);
	}
	s_LastTick = currentTick;
	return s_HighTicks + currentTick;
}

bool LuaToLong(lua_State* L, int index, long& value) {
	if (!lua_isnumber(L, index)) {
		return false;
	}

	const lua_Number number = lua_tonumber(L, index);
	if (number < static_cast<lua_Number>((std::numeric_limits<long>::min)()) ||
		number > static_cast<lua_Number>((std::numeric_limits<long>::max)())) {
		return false;
	}

	value = static_cast<long>(number);
	return true;
}

bool LuaToInt(lua_State* L, int index, int& value) {
	long longValue = 0;
	if (!LuaToLong(L, index, longValue) ||
		longValue < (std::numeric_limits<int>::min)() ||
		longValue > (std::numeric_limits<int>::max)()) {
		return false;
	}

	value = static_cast<int>(longValue);
	return true;
}

void AddPetCount(CCharacter* host, int delta) {
	if (!host || !host->IsPlayerCha() || delta == 0) {
		return;
	}

	CCharacter* mainCha = host->GetPlyMainCha();
	if (!mainCha) {
		return;
	}

	int petNum = mainCha->GetPetNum();
	if (delta > 0) {
		if (petNum > (std::numeric_limits<int>::max)() - delta) {
			mainCha->SetPetNum((std::numeric_limits<int>::max)());
			return;
		}
		mainCha->SetPetNum(petNum + delta);
	}
	else {
		const int removeCount = (delta == (std::numeric_limits<int>::min)()) ? (std::numeric_limits<int>::max)() : -delta;
		if (petNum < removeCount) {
			mainCha->SetPetNum(0);
			return;
		}
		mainCha->SetPetNum(petNum + delta);
	}
}

CCharacter* ResolveLuaHostForAttach(CCharacter* host, const char* context) {
	if (!host) {
		return nullptr;
	}

	Entity* validHostEntity = g_pGameApp ? g_pGameApp->IsMapEntity(host->GetID(), host->GetHandle()) : nullptr;
	CCharacter* validHost = validHostEntity ? validHostEntity->IsCharacter() : nullptr;
	if (!validHost) {
		ToLogService("lua", LogLevel::Error, "{} rejected stale host character", context ? context : "LuaHostAttach");
		return nullptr;
	}

	return validHost;
}

bool CanAttachLuaPet(CCharacter* host, const char* context) {
	if (!host || !host->IsPlayerCha()) {
		return true;
	}

	CCharacter* mainCha = host->GetPlyMainCha();
	if (!mainCha) {
		ToLogService("lua", LogLevel::Error, "{} rejected host without main character. host={}",
			context ? context : "LuaHostAttach", host->GetLogName());
		return false;
	}

	if (mainCha->GetPetNum() >= kMaxLuaSummonedPets) {
		host->SystemNotice("Max of limit of %d pets reached. Please try again later!", kMaxLuaSummonedPets);
		ToLogService("lua", LogLevel::Warning, "{} rejected pet attach because host reached pet limit. host={}, pet_count={}, max={}",
			context ? context : "LuaHostAttach", host->GetLogName(), mainCha->GetPetNum(), kMaxLuaSummonedPets);
		return false;
	}

	return true;
}

bool AttachLuaHost(CCharacter* cha, CCharacter* host, const char* context) {
	if (!cha || !host || !CanAttachLuaPet(host, context)) {
		return false;
	}

	cha->SetHostCha(host);
	if (cha->ResolveHostCha() != host) {
		cha->ClearHostCha();
		ToLogService("lua", LogLevel::Error, "{} failed to attach host after validation. character={}, host={}",
			context ? context : "LuaHostAttach", cha ? cha->GetLogName() : "<null>", host->GetLogName());
		return false;
	}

	AddPetCount(host, 1);
	return true;
}

bool IsWeatherRegionInsideMap(SubMap* map, int sx, int sy, int w, int h) {
	if (!map || sx < 0 || sy < 0 || w <= 0 || h <= 0) {
		return false;
	}

	const Rect& mapRange = map->GetRange();
	const long long mapWeatherWidth = static_cast<long long>(mapRange.width()) / 200;
	const long long mapWeatherHeight = static_cast<long long>(mapRange.height()) / 200;
	const long long regionRight = static_cast<long long>(sx) + w;
	const long long regionBottom = static_cast<long long>(sy) + h;
	return mapWeatherWidth > 0 && mapWeatherHeight > 0 &&
		static_cast<long long>(sx) < mapWeatherWidth &&
		static_cast<long long>(sy) < mapWeatherHeight &&
		regionRight <= mapWeatherWidth &&
		regionBottom <= mapWeatherHeight;
}

bool LuaStringHasEmbeddedNul(lua_State* L, int index, const char*& value, size_t& len) {
	value = lua_tolstring(L, index, &len);
	return value && memchr(value, '\0', len) != nullptr;
}

const char* FindPercent(const char* value, size_t len, size_t offset) {
	if (!value || offset >= len) {
		return nullptr;
	}
	return static_cast<const char*>(memchr(value + offset, '%', len - offset));
}

void AppendLuaValue(std::ostringstream& str, lua_State* L, int index) {
	switch (lua_type(L, index)) {
	case LUA_TNIL:
		str << "nil";
		break;
	case LUA_TBOOLEAN:
		str << (lua_toboolean(L, index) == 0 ? "FALSE" : "TRUE");
		break;
	case LUA_TNUMBER:
		str << lua_tonumber(L, index);
		break;
	case LUA_TSTRING: {
		size_t len = 0;
		const char* value = lua_tolstring(L, index, &len);
		if (value) {
			str.write(value, static_cast<std::streamsize>(len));
		}
		else {
			str << "nil";
		}
		break;
	}
	case LUA_TLIGHTUSERDATA:
	case LUA_TUSERDATA: {
		str << "userdata:";
		const void* p = lua_touserdata(L, index);
		(p) ? str << p : str << "nil";
		break;
	}
	case LUA_TTABLE: {
		str << "table:";
		const void* p = lua_topointer(L, index);
		(p) ? str << p : str << "nil";
		break;
	}
	case LUA_TFUNCTION: {
		str << "function:";
		const void* p = lua_topointer(L, index);
		(p) ? str << p : str << "nil";
		break;
	}
	case LUA_TTHREAD:
		str << "thread:" << lua_tothread(L, index);
		break;
	default:
		str << "unknown";
		break;
	}
}
}

//
void AddBirthPoint(const std::string& location, const std::string& mapName, int x, int y) {
	g_BirthMgr.AddBirthPoint(location.c_str(), mapName.c_str(), x, y);
}

//
void ClearAllBirthPoint() {
	g_BirthMgr.ClearAll();
}

extern const char* GetResPath(const char* pszRes);

BOOL ReloadAISdk() {
	const char* pszPath = GetResPath("script/ai/ai.lua");
	if (!pszPath) {
		ToLogService("lua", LogLevel::Error, "ReloadAISdk: ai.lua path resolve failed");
		return FALSE;
	}
	if (luaL_dofile(g_pLuaState, pszPath) != 0) {
		ToLogService("lua", LogLevel::Error, "ReloadAISdk: ai.lua reload execution failed");
		return FALSE;
	}
	return TRUE;
}

const char* g_TradeName[] =
{
	RES_STRING(GM_LUA_GAMECTRL_CPP_00001),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00002),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00003),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00004),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00005),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00006),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00007),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00008),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00009),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00010),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00011),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00012),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00013),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00014),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00015),
	RES_STRING(GM_LUA_GAMECTRL_CPP_00016),
};

#define TL_TIME_ONE_HOUR			60*60*1000

void TL(int nType, const char* pszCha1, const char* pszCha2, const char* pszTrade) {
	const int nTradeNameCount = sizeof(g_TradeName) / sizeof(g_TradeName[0]);
	if (nType < 0 || nType >= nTradeNameCount) {
		ToLogService("trade", LogLevel::Error, "TL skipped invalid trade type {}", nType);
		return;
	}

	pszCha1 = pszCha1 ? pszCha1 : "";
	pszCha2 = pszCha2 ? pszCha2 : "";
	pszTrade = pszTrade ? pszTrade : "";

	if (!g_Config.m_bLogDB) {
		std::lock_guard<std::mutex> lock(g_TLMutex);
		static short sInit = 1;
		static std::string strName;
		static ULONGLONG dwLastTime = 0;
		static DWORD dwCount = 10000;
		if (dwCount++ > 1000) {
			ULONGLONG dwTime = GetMonotonicTickCountMs();
			if (sInit == 1 || dwTime - dwLastTime >= TL_TIME_ONE_HOUR) {
				dwCount = 0;
				strName = "trade";
				dwLastTime = dwTime;
				SYSTEMTIME st;
				GetLocalTime(&st);
				char szData[128];
				if (_snprintf_s(szData, sizeof(szData), _TRUNCATE, "%d-%d-%d-%d", st.wYear, st.wMonth, st.wDay, st.wHour) < 0) szData[0] = '\0';
				strName += szData;
			}
		}

		ToLogService("trade", "{:>7} [{:>17}] [{:>17}] [{}]", g_TradeName[nType], pszCha1, pszCha2, pszTrade);
		g_pGameApp->Log(g_TradeName[nType], pszCha1, "", pszCha2, "", pszTrade);
		sInit = 0;
	}
	else {
		// Add by lark.li 20080324 begin
		// End
	}
}

map<string, string> g_HelpList;

// , 2:
void AddHelpInfo(const std::string& key, const std::string& text) {
	std::lock_guard<std::mutex> lock(g_HelpListMutex);
	g_HelpList[key] = text;
}

const char* FindHelpInfo(const char* pszKey) {
	if (!pszKey) return NULL;
	thread_local std::string s_HelpInfoResult;
	std::lock_guard<std::mutex> lock(g_HelpListMutex);
	map<string, string>::iterator it = g_HelpList.find(pszKey);
	if (it == g_HelpList.end()) {
		s_HelpInfoResult.clear();
		return NULL;
	}
	s_HelpInfoResult = (*it).second;
	return s_HelpInfoResult.c_str();
}

void AddHelpInfo(const char* pszKey, const char* pszInfo) {
	if (!pszKey || !pszInfo) return;
	if (strlen(pszKey) == 0) return;
	if (strlen(pszInfo) == 0) return;

	size_t helpListSize = 0;
	{
		std::lock_guard<std::mutex> lock(g_HelpListMutex);
		g_HelpList[pszKey] = pszInfo;
		helpListSize = g_HelpList.size();
	}

	ToLogService("common", "now helplist amount = {}", helpListSize);
}

void AddMonsterHelp(int nScriptID, int x, int y) {
	CChaRecord* pCChaRecord = GetChaRecordInfo(nScriptID);
	if (pCChaRecord == NULL) return;

	char szHelp[255];
	if (_snprintf_s(szHelp, sizeof(szHelp), _TRUNCATE, RES_STRING(GM_LUA_GAMECTRL_CPP_00019), x / 100, y / 100) < 0) szHelp[0] = '\0';

	AddHelpInfo(pCChaRecord->szDataName, szHelp);
}

void AddHelpNPC(CCharacter* pNPC) {
	if (!pNPC) return;
	ToLogService("common", "Succeed add HelpNPC[{}]", pNPC->GetName());
	SHelpNPC helpNpc;
	if (_snprintf_s(helpNpc.szName, sizeof(helpNpc.szName), _TRUNCATE, "%s", pNPC->GetName()) < 0) {
		helpNpc.szName[0] = '\0';
	}
	helpNpc.ulID = pNPC->GetID();
	helpNpc.lHandle = pNPC->GetHandle();
	std::lock_guard<std::mutex> lock(g_HelpNPCListMutex);
	g_HelpNPCList.push_back(helpNpc);
}

bool ResolveFirstHelpNPC(SHelpNPC& helpNpc) {
	std::lock_guard<std::mutex> lock(g_HelpNPCListMutex);
	for (auto it = g_HelpNPCList.begin(); it != g_HelpNPCList.end();) {
		Entity* entity = g_pGameApp ? g_pGameApp->IsMapEntity(it->ulID, it->lHandle) : nullptr;
		CCharacter* character = entity ? entity->IsCharacter() : nullptr;
		if (character) {
			helpNpc = *it;
			return true;
		}
		ToLogService("common", LogLevel::Error, "Removed stale HelpNPC reference. name={}, id={}, handle={}",
			it->szName, it->ulID, it->lHandle);
		it = g_HelpNPCList.erase(it);
	}
	helpNpc = SHelpNPC{};
	return false;
}


// NPC
void AddHelpNPC_typed(const std::string& name) {
	// NPC
	g_pGameApp->BeginGetTNpc();
	mission::CTalkNpc* pCTNpc;
	while (pCTNpc = g_pGameApp->GetNextTNpc()) {
		if (!strcmp(pCTNpc->GetName(), name.c_str()))
			AddHelpNPC(pCTNpc);
	}
}

void ClearHelpNPC() {
	std::lock_guard<std::mutex> lock(g_HelpNPCListMutex);
	g_HelpNPCList.clear();
}

// DBLog
void TestDBLog(int nCnt) {
	if (nCnt <= 0) {
		return;
	}
	if (nCnt > kMaxLuaDBLogRows) {
		ToLogService("lua", LogLevel::Error, "TestDBLog capped request count from {} to {}", nCnt, kMaxLuaDBLogRows);
		nCnt = kMaxLuaDBLogRows;
	}
	MPTimer t;
	t.Begin();
	for (int i = 0; i < nCnt; i++) {
		g_pGameApp->Log("newtest", "abcdefg", "1234567", "000000", "qqqppp", "abcdefghijklmnopqrstuvwxyz");
	}
	ToLogService("common", "Add Time = {}", t.End());
}

CMapRes* GetMapDataByName(const std::string& mpName) {
	CMapRes* pMap = g_pGameApp->FindMapByName(mpName.c_str());
	if (pMap)
		return pMap;
	return nullptr;
}

//------------------------------------------------------------------------------------------------------------
// Функции, перенесённые из lua_gamectrl.h
//------------------------------------------------------------------------------------------------------------

// lua pcall
void lua_callalert(lua_State* L, int status) {
	if (status != 0) {
		if (!lua_checkstack(L, 2)) {
			ToLogService("lua", LogLevel::Error, "lua_callalert skipped because lua stack cannot grow");
			lua_pop(L, 1);
			return;
		}
		lua_getglobal(L, "_ALERT");
		if (lua_isfunction(L, -1)) {
			lua_insert(L, -2);
			lua_call(L, 1, 0);
		}
		else {
			// no _ALERT function; print it on stderr
			const char* errorText = lua_tostring(L, -2);
			ToLogService("lua", LogLevel::Error, "{}", errorText ? errorText : "(non-string Lua error)");
			lua_pop(L, 2);
		}
	}
}

void EnableAI(int flag) {
	extern BOOL g_bEnableAI;
	g_bEnableAI = (BOOL)flag;
}

//
int SetCurMap(const std::string& name) {
	CMapRes* pMap = g_pGameApp->FindMapByName(name.c_str());
	if (pMap == NULL) {
		ToLogService("lua", "can't find pointer map[{}], keep former map!", name.c_str());
		return 0;
	}
	g_pScriptMap = pMap->GetCopy();
	return 1;
}

int GetChaID(CCharacter* pCha) {
	if (!pCha)
		return 0;
	return (int)pCha->m_CChaAttr.m_lID;
}


CCharacter* CreateChaNearPlayer(CCharacter* pCha, int nScriptID) {
	if (!g_pScriptMap) return nullptr;
	if (!pCha) return nullptr;
	SubMap* pMap = pCha->GetSubMap();
	if (!pMap) return nullptr;
	Point Pos;
	Pos.x = (int)pCha->GetPos().x;
	Pos.y = (int)pCha->GetPos().y;

	AddMonsterHelp(nScriptID, Pos.x, Pos.y);

	CCharacter* pCCha = pMap->ChaSpawn(nScriptID, enumCHACTRL_NONE, 0, &Pos);
	if (pCCha) {
		return pCCha;
	}
	else {
		ToLogService("lua", "create character near role failed");
		return nullptr;
	}
}


//
CCharacter* CreateCha(int nScriptID, int x, int y, int sAngle, int lReliveTime) {
	if (!g_pScriptMap) return nullptr;

	Point Pos;
	Pos.x = x;
	Pos.y = y;

	ToLogService("common", "create bugbear{}  pos = {} {}, angle = {}, rTime = {}", nScriptID, Pos.x, Pos.y, sAngle,
				 lReliveTime);

	AddMonsterHelp(nScriptID, Pos.x, Pos.y);

	CCharacter* pCCha = g_pScriptMap->ChaSpawn(nScriptID, enumCHACTRL_NONE, (short)sAngle, &Pos);
	if (pCCha) {
		pCCha->SetResumeTime(static_cast<long long>(lReliveTime) * 1000);
		return pCCha;
	}
	else {
		ToLogService("lua", "create character failed");
		return nullptr;
	}
}

CCharacter* CreateChaX(int nScriptID, int x, int y, int sAngle, int lReliveTime, CCharacter* pMainCha) {
	if (!pMainCha) return nullptr;
	SubMap* pMap = pMainCha->GetSubMap();
	if (!pMap) return nullptr;
	Point Pos;
	Pos.x = x;
	Pos.y = y;

	ToLogService("common", "create bugbearX{}  pos = {} {}, angle = {}, rTime = {}", nScriptID, Pos.x, Pos.y, sAngle,
				 lReliveTime);

	AddMonsterHelp(nScriptID, Pos.x, Pos.y);

	CCharacter* pCCha = pMap->ChaSpawn(nScriptID, enumCHACTRL_NONE, (short)sAngle, &Pos);
	if (pCCha) {
		pCCha->SetResumeTime(static_cast<long long>(lReliveTime) * 1000);
		return pCCha;
	}
	else {
		ToLogService("lua", "create character failed");
		return nullptr;
	}
}

CCharacter* CreateChaEx(int nScriptID, int x, int y, int sAngle, int lReliveTime, SubMap* pMap) {
	if (!g_pScriptMap) return nullptr;
	if (!pMap) return nullptr;

	Point Pos;
	Pos.x = x;
	Pos.y = y;

	ToLogService("common", "create bugbearEx{}  pos = {} {}, angle = {}, rTime = {}", nScriptID, Pos.x, Pos.y, sAngle,
				 lReliveTime);

	AddMonsterHelp(nScriptID, Pos.x, Pos.y);

	CCharacter* pCCha = pMap->ChaSpawn(nScriptID, enumCHACTRL_NONE, (short)sAngle, &Pos);
	if (pCCha) {
		pCCha->SetResumeTime(static_cast<long long>(lReliveTime) * 1000);
		return pCCha;
	}
	else {
		ToLogService("lua", "create character failed");
		return nullptr;
	}
}

//
void ChaMove(CCharacter* pCCha, int x, int y) {
	if (pCCha) {
		Point Path[2] = {pCCha->GetPos(), {x, y}};
		pCCha->m_CActCache.AddCommand(enumCACHEACTION_MOVE);
		short sPing = 0;
		char chPointNum = 2;
		pCCha->m_CActCache.PushParam(&sPing, sizeof(short));
		pCCha->m_CActCache.PushParam(&chPointNum, sizeof(char));
		pCCha->m_CActCache.PushParam(Path, sizeof(Point) * 2);
	}
}

//
void ChaMoveToSleep(CCharacter* pCCha, int x, int y) {
	if (pCCha) {
		Point Path[2] = {pCCha->GetPos(), {x, y}};
		pCCha->m_CActCache.AddCommand(enumCACHEACTION_MOVE);
		short sPing = 0;
		char chPointNum = 2;
		char chStopState = enumEXISTS_SLEEPING;
		pCCha->m_CActCache.PushParam(&sPing, sizeof(short));
		pCCha->m_CActCache.PushParam(&chPointNum, sizeof(char));
		pCCha->m_CActCache.PushParam(Path, sizeof(Point) * 2);
		pCCha->m_CActCache.PushParam(&chStopState, sizeof(char));
	}
}

//
int GetChaSpawnPos_raw(lua_State* L) {
	auto pChaResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pChaResult) {
		PARAM_ERROR
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 2;
	}
	CCharacter* pCha = *pChaResult;
	if (!pCha) {
		PARAM_ERROR
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 2;
	}
	lua_pushinteger(L, pCha->GetTerritory().centre.x);
	lua_pushinteger(L, pCha->GetTerritory().centre.y);
	return 2;
}

int GetChaPatrolPos_raw(lua_State* L) {
	auto pChaResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pChaResult) {
		PARAM_ERROR
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 2;
	}
	CCharacter* pCha = *pChaResult;
	if (!pCha) {
		PARAM_ERROR
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 2;
	}
	lua_pushinteger(L, pCha->m_nPatrolX);
	lua_pushinteger(L, pCha->m_nPatrolY);
	return 2;
}

// , AI
void SetChaPatrolState(CCharacter* pCha, int state) {
	if (pCha)
		pCha->m_btPatrolState = (BYTE)state;
}

// , AI
int GetChaPatrolState(CCharacter* pCha) {
	if (!pCha) return 0;
	return (int)(BYTE)(pCha->m_btPatrolState);
}


//
// []
//
// Varargs: optional 4th param for immediate execution
int ChaUseSkill_raw(lua_State* L) {
	BOOL bValid = (lua_isuserdata(L, 1) && lua_isuserdata(L, 2) && lua_isnumber(L, 3));
	if (!bValid) {
		PARAM_ERROR
		return 0;
	}
	int nParamNum = lua_gettop(L);
	if (nParamNum != 3 && !(nParamNum == 4 && lua_isnumber(L, 4))) {
		PARAM_ERROR
		return 0;
	}
	bool bExecNow = false;
	long lExecNow = 0;
	if (nParamNum == 4 && !LuaToLong(L, 4, lExecNow)) {
		PARAM_ERROR
		return 0;
	}
	if (nParamNum == 4 && lExecNow != 0)
		bExecNow = true;

	auto pChaResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pChaResult) {
		PARAM_ERROR
		return 0;
	}
	CCharacter* pCha = *pChaResult;

	auto pTargetResult = luabridge::Stack<CCharacter*>::get(L, 2);
	if (!pTargetResult) {
		PARAM_ERROR
		return 0;
	}
	CCharacter* pTarget = *pTargetResult;

	if (pCha && pTarget) {
		long lSkillID = 0;
		if (!LuaToLong(L, 3, lSkillID)) {
			PARAM_ERROR
			return 0;
		}
		Long lTargetID = pTarget->GetID();
		Long lTargetHandle = pTarget->GetHandle();
		if (bExecNow) {
			pCha->Cmd_BeginSkillByEntity(lSkillID, lTargetID, lTargetHandle);
		}
		else {
			pCha->m_CActCache.AddCommand(enumCACHEACTION_SKILL);
			pCha->m_CActCache.PushParam(&lSkillID, sizeof(long));
			pCha->m_CActCache.PushParam(&lTargetID, sizeof(Long));
			pCha->m_CActCache.PushParam(&lTargetHandle, sizeof(Long));
		}
	}

	return 0;
}

//
// [x,y][]
//
// Varargs: optional 6th param for immediate execution
int ChaUseSkill2_raw(lua_State* L) {
	BOOL bValid = (lua_isuserdata(L, 1) && lua_isnumber(L, 2) && lua_isnumber(L, 3) && lua_isnumber(L, 4) &&
		lua_isnumber(L, 5));
	if (!bValid) {
		PARAM_ERROR
		return 0;
	}
	int nParamNum = lua_gettop(L);
	if (nParamNum != 5 && !(nParamNum == 6 && lua_isnumber(L, 6))) {
		PARAM_ERROR
		return 0;
	}
	bool bExecNow = false;
	long lExecNow = 0;
	if (nParamNum == 6 && !LuaToLong(L, 6, lExecNow)) {
		PARAM_ERROR
		return 0;
	}
	if (nParamNum == 6 && lExecNow != 0)
		bExecNow = true;

	auto pChaResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pChaResult) {
		PARAM_ERROR
		return 0;
	}
	CCharacter* pCha = *pChaResult;

	if (pCha) {
		long lSkillID = 0;
		long lSkillLv = 0;
		long lPosX = 0;
		long lPosY = 0;
		if (!LuaToLong(L, 2, lSkillID) || !LuaToLong(L, 3, lSkillLv) ||
			!LuaToLong(L, 4, lPosX) || !LuaToLong(L, 5, lPosY)) {
			PARAM_ERROR
			return 0;
		}
		if (bExecNow) {
			pCha->Cmd_BeginSkillDirect2(lSkillID, lSkillLv, lPosX, lPosY);
		}
		else {
			pCha->m_CActCache.AddCommand(enumCACHEACTION_SKILL2);
			pCha->m_CActCache.PushParam(&lSkillID, sizeof(long));
			pCha->m_CActCache.PushParam(&lSkillLv, sizeof(long));
			pCha->m_CActCache.PushParam(&lPosX, sizeof(long));
			pCha->m_CActCache.PushParam(&lPosY, sizeof(long));
		}
	}

	return 0;
}

//
int QueryChaAttr(CCharacter* pCha, int nAttr) {
	if (pCha)
		return (int)(LONG64)pCha->getAttr(nAttr);
	return 0;
}

// ID
int GetChaType(CCharacter* pCha) {
	if (pCha && pCha->m_pCChaRecord)
		return pCha->m_pCChaRecord->nID;
	return 0;
}

// , AI
int GetChaBlockCnt(CCharacter* pCha) {
	if (pCha)
		return pCha->GetBlockCnt();
	return 0;
}

// , AI
void SetChaBlockCnt(CCharacter* pCha, int cnt) {
	if (pCha)
		pCha->SetBlockCnt((BYTE)cnt);
}

// AI
int GetChaAIType(CCharacter* pCha) {
	if (pCha)
		return pCha->m_AIType;
	return 0;
}

//
int GetChaChaseRange(CCharacter* pCha) {
	if (pCha)
		return pCha->m_sChaseRange;
	return 0;
}

//
void SetChaChaseRange(CCharacter* pCha, int range) {
	if (pCha)
		pCha->m_sChaseRange = (short)range;
}


// AI
void SetChaAIType(CCharacter* pCha, int nType) {
	if (pCha) {
		pCha->m_AIType = nType;
		ToLogService("lua", "character[{}] be set ai type is {}", pCha->GetName(), nType);
	}
}

//
//
int GetChaTypeID(CCharacter* pCha) {
	if (pCha && pCha->m_pCChaRecord)
		return (int)pCha->m_pCChaRecord->lID;
	return 0;
}

// ()
int GetChaVision(CCharacter* pCha) {
	if (pCha && pCha->m_pCChaRecord)
		return (int)pCha->m_pCChaRecord->lVision;
	return 0;
}

// , AI
int GetChaSkillNum(CCharacter* pCha) {
	if (pCha)
		return pCha->m_CSkillBag.GetSkillNum();
	return 0;
}

// ID
int GetChaSkillInfo_raw(lua_State* L) {
	auto pChaResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pChaResult) {
		PARAM_ERROR
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 2;
	}
	CCharacter* pCha = *pChaResult;
	int nLoc = 0;
	if (!LuaToInt(L, 2, nLoc)) {
		PARAM_ERROR
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 2;
	}
	if (!pCha || !pCha->m_pCChaRecord || nLoc < 0 || nLoc >= defCHA_INIT_SKILL_NUM) {
		PARAM_ERROR
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 2;
	}
	lua_pushinteger(L, pCha->m_pCChaRecord->lSkill[nLoc][0]);
	lua_pushinteger(L, pCha->m_pCChaRecord->lSkill[nLoc][1]);
	return 2;
}


//
// Dynamic type checking on arg 2 (number = clear target, lightuserdata = set target)
int SetChaTarget_raw(lua_State* L) {
	BOOL bValid = (lua_gettop(L) == 2 && lua_isuserdata(L, 1));
	if (!bValid) {
		PARAM_ERROR
		return 0;
	}

	auto pChaResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pChaResult) {
		PARAM_ERROR
		return 0;
	}
	CCharacter* pCha = *pChaResult;

	CCharacter* pTarget = nullptr;
	if (lua_isnumber(L, 2)) {
		pTarget = nullptr;
	}
	else {
		auto pTargetResult = luabridge::Stack<CCharacter*>::get(L, 2);
		if (!pTargetResult) {
			PARAM_ERROR
			return 0;
		}
		pTarget = *pTargetResult;
	}
	if (pCha) {
		if (pTarget) {
			Entity* pValidTarget = g_pGameApp ? g_pGameApp->IsMapEntity(pTarget->GetID(), pTarget->GetHandle()) : nullptr;
			if (!pValidTarget || !pValidTarget->IsCharacter()) {
				pCha->m_AITarget = nullptr;
				pCha->m_SFightInit.chTarType = 0;
				pCha->m_SMoveInit.STargetInfo.chType = 0;
				return 0;
			}
			pCha->m_AITarget = pTarget;
			pCha->m_SFightInit.chTarType = 1;
			pCha->m_SFightInit.lTarInfo1 = pTarget->GetID();
			pCha->m_SFightInit.lTarInfo2 = pTarget->GetHandle();
			pCha->m_SMoveInit.STargetInfo.chType = 1;
			pCha->m_SMoveInit.STargetInfo.lInfo1 = pTarget->GetID();
			pCha->m_SMoveInit.STargetInfo.lInfo2 = pTarget->GetHandle();
		}
		else {
			pCha->m_AITarget = nullptr;
			pCha->m_SFightInit.chTarType = 0;
			pCha->m_SMoveInit.STargetInfo.chType = 0;
		}
	}

	return 0;
}

//
CCharacter* GetChaTarget(CCharacter* pCha) {
	if (pCha && pCha->m_AITarget) {
		Entity* pValidTarget = g_pGameApp ? g_pGameApp->IsMapEntity(pCha->m_SFightInit.lTarInfo1, pCha->m_SFightInit.lTarInfo2) : nullptr;
		CCharacter* pTargetCha = pValidTarget ? pValidTarget->IsCharacter() : nullptr;
		if (pTargetCha == pCha->m_AITarget) {
			return pCha->m_AITarget;
		}
		pCha->m_AITarget = nullptr;
		pCha->m_SFightInit.chTarType = 0;
		pCha->m_SMoveInit.STargetInfo.chType = 0;
	}
	return nullptr;
}

//
CCharacter* GetChaHost(CCharacter* pCha) {
	return pCha ? pCha->ResolveHostCha() : nullptr;
}

//
// Dynamic type checking on arg 2 (number = clear host, lightuserdata = set host)
int SetChaHost_raw(lua_State* L) {
	BOOL bValid = (lua_gettop(L) == 2 && lua_isuserdata(L, 1));
	if (!bValid) {
		PARAM_ERROR
		return 0;
	}

	auto pChaResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pChaResult) {
		PARAM_ERROR
		return 0;
	}
	CCharacter* pCha = *pChaResult;
	if (!pCha) {
		PARAM_ERROR
		return 0;
	}

	CCharacter* pHost = nullptr;
	if (lua_isnumber(L, 2)) {
		pHost = nullptr;
	}
	else {
		auto pHostResult = luabridge::Stack<CCharacter*>::get(L, 2);
		if (!pHostResult) {
			PARAM_ERROR
			return 0;
		}
		pHost = *pHostResult;
	}
	CCharacter* pOldHost = pCha->ResolveHostCha();
	if (pHost) {
		pHost = ResolveLuaHostForAttach(pHost, "SetChaHost");
	}
	if (pOldHost != pHost) {
		AddPetCount(pOldHost, -1);
		if (pHost) {
			if (!AttachLuaHost(pCha, pHost, "SetChaHost")) {
				AddPetCount(pOldHost, 1);
				if (pOldHost) {
					pCha->SetHostCha(pOldHost);
				}
				return 0;
			}
		}
		else {
			pCha->ClearHostCha();
		}
	}
	return 0;
}

int GetPetNum(CCharacter* pCha) {
	if (pCha && pCha->GetPlyMainCha())
		return pCha->GetPlyMainCha()->GetPetNum();
	return 0;
}

//
CCharacter* GetChaFirstTarget(CCharacter* pCha) {
	if (pCha && pCha->m_pHate) {
		CCharacter* pTarget = pCha->m_pHate->GetCurTarget();
		if (pTarget)
			return pTarget;
	}
	return nullptr;
}

//
CCharacter* GetFirstAtker(CCharacter* pCha) {
	if (pCha && pCha->m_pHate) {
		CCharacter* pFirst = nullptr;
		DWORD dwMinTime = 0xFFFFFFFF;
		for (int i = 0; i < MAX_HARM_REC; i++) {
			SHarmRec* pHarm = pCha->m_pHate->GetHarmRec(i);
			if (pHarm->btValid) {
				if (pHarm->IsChaValid()) {
					if (pHarm->dwTime < dwMinTime) {
						dwMinTime = pHarm->dwTime;
						pFirst = pHarm->pAtk;
					}
				}
			}
		}
		if (pFirst)
			return pFirst;
	}
	return nullptr;
}

// ,
// Dynamic return: first value is either lightuserdata or number 0
int GetChaHarmByNo_raw(lua_State* L) {
	BOOL bValid = (lua_gettop(L) == 2 && lua_isuserdata(L, 1) && lua_isnumber(L, 2));
	if (!bValid) {
		PARAM_ERROR
		return 0;
	}

	auto pChaResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pChaResult) {
		PARAM_ERROR
		lua_pushnumber(L, 0);
		lua_pushnumber(L, 0);
		return 2;
	}
	CCharacter* pCha = *pChaResult;
	int nNo = 0;
	if (!LuaToInt(L, 2, nNo)) {
		PARAM_ERROR
		lua_pushnumber(L, 0);
		lua_pushnumber(L, 0);
		return 2;
	}
	if (!pCha || !pCha->m_pHate || nNo < 0 || nNo >= MAX_HARM_REC) {
		PARAM_ERROR
		lua_pushnumber(L, 0);
		lua_pushnumber(L, 0);
		return 2;
	}
	SHarmRec* pHarm = pCha->m_pHate->GetHarmRec(nNo);
	if (pHarm->btValid > 0) {
		if (pHarm->IsChaValid()) {
			luabridge::push(L, static_cast<CCharacter*>(pHarm->pAtk));
		}
		else {
			lua_pushnumber(L, 0);
		}
		lua_pushnumber(L, pHarm->sHarm);
		return 2;
	}
	lua_pushnumber(L, 0);
	lua_pushnumber(L, 0);
	return 2;
}

//
// Dynamic return: first value is either lightuserdata or number 0
int GetChaHateByNo_raw(lua_State* L) {
	BOOL bValid = (lua_gettop(L) == 2 && lua_isuserdata(L, 1) && lua_isnumber(L, 2));
	if (!bValid) {
		PARAM_ERROR
		return 0;
	}

	auto pChaResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pChaResult) {
		PARAM_ERROR
		lua_pushnumber(L, 0);
		lua_pushnumber(L, 0);
		return 2;
	}
	CCharacter* pCha = *pChaResult;
	int nNo = 0;
	if (!LuaToInt(L, 2, nNo)) {
		PARAM_ERROR
		lua_pushnumber(L, 0);
		lua_pushnumber(L, 0);
		return 2;
	}
	if (!pCha || !pCha->m_pHate || nNo < 0 || nNo >= MAX_HARM_REC) {
		PARAM_ERROR
		lua_pushnumber(L, 0);
		lua_pushnumber(L, 0);
		return 2;
	}
	SHarmRec* pHarm = pCha->m_pHate->GetHarmRec(nNo);
	if (pHarm->btValid > 0) {
		if (pHarm->IsChaValid()) {
			luabridge::push(L, static_cast<CCharacter*>(pHarm->pAtk));
		}
		else {
			lua_pushnumber(L, 0);
		}
		lua_pushnumber(L, pHarm->sHate);
		return 2;
	}
	lua_pushnumber(L, 0);
	lua_pushnumber(L, 0);
	return 2;
}

//
void AddHate(CCharacter* pTarget, CCharacter* pAtk, int sHate) {
	if (pTarget && pTarget->m_pHate && pAtk)
		pTarget->m_pHate->AddHate(pAtk, (short)sHate, pAtk->GetID());
}


int GetChaPos_raw(lua_State* L) {
	auto pChaResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pChaResult) {
		PARAM_ERROR
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 2;
	}

	CCharacter* pCha = *pChaResult;
	if (!pCha) {
		PARAM_ERROR
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 2;
	}
	lua_pushinteger(L, pCha->GetShape().centre.x);
	lua_pushinteger(L, pCha->GetShape().centre.y);
	return 2;
}

//
int IsChaFighting(CCharacter* pCha) {
	if (pCha && pCha->GetFightState() == enumFSTATE_ON)
		return 1;
	return 0;
}

//
int IsChaSleeping(CCharacter* pCha) {
	if (pCha && pCha->GetExistState() == enumEXISTS_SLEEPING)
		return 1;
	return 0;
}


//
// 10
void ChaActEyeshot(CCharacter* pCha, int bActive) {
	if (pCha)
		pCha->ActiveEyeshot((bool)bActive);
}

//
// First arg can be nil (pSelf=nullptr), uses global map fallback + complex search logic
int GetChaByRange_raw(lua_State* L) {
	BOOL bValid = (lua_gettop(L) == 5 && lua_isnumber(L, 2) && lua_isnumber(L, 3) && lua_isnumber(L, 4) &&
		lua_isnumber(L, 5));
	if (!bValid) {
		PARAM_ERROR
		return 0;
	}

	auto pSelfResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pSelfResult) {
		PARAM_ERROR
		return 0;
	}
	CCharacter* pSelf = *pSelfResult;

	SubMap* pMap = nullptr;

	int x = 0;
	int y = 0;
	int r = 0;
	int flag = 0;
	if (!LuaToInt(L, 2, x) || !LuaToInt(L, 3, y) || !LuaToInt(L, 4, r) || !LuaToInt(L, 5, flag) || r < 0) {
		PARAM_ERROR
		return 0;
	}
	if (pSelf) {
		x = pSelf->GetShape().centre.x;
		y = pSelf->GetShape().centre.y;
		pMap = pSelf->GetSubMap();
	}
	else {
		CHECK_MAP
		pMap = g_pScriptMap;
	}
	if (!pMap) {
		MAP_NULL_ERROR
		return 0;
	}


	CCharacter* pCTarget = nullptr;

	long long ulMinDist2 = static_cast<long long>(r) * r, ulTempDist2;
	long lDistX, lDistY;
	CCharacter* pCTempCha;
	Long lRangeB[] = {x, y, 0};
	Long lRangeE[] = {enumRANGE_TYPE_CIRCLE, r};
	SubMap::RangeSearchContext rangeContext;
	pMap->BeginSearchInRange(rangeContext, lRangeB, lRangeE);
	while (pCTempCha = pMap->GetNextCharacterInRange(rangeContext)) {
		if (pCTempCha == pSelf) continue;

		if (flag == 0) {
			if (!pCTempCha->IsPlayerCha()) continue;
			if (pCTempCha->IsGMCha()) continue;
			if (!pCTempCha->IsLiveing()) continue;
			if (!pCTempCha->GetActControl(enumACTCONTROL_BEUSE_SKILL)) continue;
		}

		if (flag == 1 && pCTempCha->IsPlayerCha()) continue;

		if (pSelf && pCTempCha->IsFriend(pSelf)) {
			continue;
		}

		lDistX = pCTempCha->GetShape().centre.x - x;
		lDistY = pCTempCha->GetShape().centre.y - y;
		ulTempDist2 = static_cast<long long>(lDistX) * lDistX + static_cast<long long>(lDistY) * lDistY;
		if (ulTempDist2 <= ulMinDist2) {
			pCTarget = pCTempCha;
			ulMinDist2 = ulTempDist2;
		}
	}
	if (pCTarget) {
		luabridge::push(L, static_cast<CCharacter*>(pCTarget));
		return 1;
	}

	return 0;
}

//
// First arg can be nil (pSelf=nullptr), uses global map fallback
int ClearHideChaByRange_raw(lua_State* L) {
	BOOL bValid = (lua_gettop(L) == 5 && lua_isnumber(L, 2) && lua_isnumber(L, 3) && lua_isnumber(L, 4) &&
		lua_isnumber(L, 5));
	if (!bValid) {
		PARAM_ERROR
		return 0;
	}

	auto pSelfResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pSelfResult) {
		PARAM_ERROR
		return 0;
	}
	CCharacter* pSelf = *pSelfResult;

	SubMap* pMap = nullptr;

	int x = 0;
	int y = 0;
	int r = 0;
	int flag = 0;
	if (!LuaToInt(L, 2, x) || !LuaToInt(L, 3, y) || !LuaToInt(L, 4, r) || !LuaToInt(L, 5, flag) || r < 0) {
		PARAM_ERROR
		return 0;
	}
	if (pSelf) {
		x = pSelf->GetShape().centre.x;
		y = pSelf->GetShape().centre.y;
		pMap = pSelf->GetSubMap();
	}
	else {
		CHECK_MAP
		pMap = g_pScriptMap;
	}
	if (!pMap) {
		MAP_NULL_ERROR
		return 0;
	}


	CCharacter* pCTarget = nullptr;

	long long ulMinDist2 = static_cast<long long>(r) * r, ulTempDist2;
	long lDistX, lDistY;
	CCharacter* pCTempCha;
	Long lRangeB[] = {x, y, 0};
	Long lRangeE[] = {enumRANGE_TYPE_CIRCLE, r};
	SubMap::RangeSearchContext rangeContext;
	pMap->BeginSearchInRange(rangeContext, lRangeB, lRangeE, true);
	while (pCTempCha = pMap->GetNextCharacterInRange(rangeContext)) {
		if (pCTempCha == pSelf) continue;

		if (flag == 0) {
			if (!pCTempCha->IsPlayerCha()) continue;
			if (pCTempCha->IsGMCha()) continue;
			if (!pCTempCha->IsLiveing()) continue;
		}

		if (flag == 1 && pCTempCha->IsPlayerCha()) continue;

		lDistX = pCTempCha->GetShape().centre.x - x;
		lDistY = pCTempCha->GetShape().centre.y - y;
		ulTempDist2 = static_cast<long long>(lDistX) * lDistX + static_cast<long long>(lDistY) * lDistY;
		if (ulTempDist2 <= ulMinDist2) {
			pCTarget = pCTempCha;
			if (pCTarget->m_CSkillState.HasState(SSTATE_HIDE)) {
				pCTarget->SystemNotice(RES_STRING(GM_LUA_GAMECTRL_H_00002));
				pCTarget->Show();
			}
		}
	}
	return 0;
}


//
// Variable number of returns (up to 12)
int GetChaSetByRange_raw(lua_State* L) {
	BOOL bValid = (lua_gettop(L) == 5 && lua_isnumber(L, 2) && lua_isnumber(L, 3) && lua_isnumber(L, 4) &&
		lua_isnumber(L, 5));
	if (!bValid) {
		PARAM_ERROR
		return 0;
	}

	auto pSelfResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pSelfResult) {
		PARAM_ERROR
		return 0;
	}
	CCharacter* pSelf = *pSelfResult;
	if (!pSelf) {
		PARAM_ERROR
		return 0;
	}
	SubMap* pMap = pSelf->GetSubMap();
	if (!pMap) {
		MAP_NULL_ERROR
		return 0;
	}
	int x = pSelf->GetShape().centre.x;
	int y = pSelf->GetShape().centre.y;
	int r = 0;
	int nMonsterType = 0;
	if (!LuaToInt(L, 4, r) || !LuaToInt(L, 5, nMonsterType) || r < 0) {
		PARAM_ERROR
		return 0;
	}

	CCharacter* pCTarget = nullptr;

	long long ulMinDist2 = static_cast<long long>(r) * r, ulTempDist2;
	long lDistX, lDistY;
	CCharacter* pCTempCha = nullptr;
	CCharacter* ChaList[12];
	Long lRangeB[] = {x, y, 0};
	Long lRangeE[] = {enumRANGE_TYPE_CIRCLE, r};
	SubMap::RangeSearchContext rangeContext;
	pMap->BeginSearchInRange(rangeContext, lRangeB, lRangeE);
	int n = 0;
	while (pCTempCha = pMap->GetNextCharacterInRange(rangeContext)) {
		if (pCTempCha == pSelf) continue;
		if (pCTempCha->IsPlayerCha()) continue;

		if (nMonsterType != 0 && nMonsterType != pCTempCha->GetCat()) continue;

		lDistX = pCTempCha->GetShape().centre.x - x;
		lDistY = pCTempCha->GetShape().centre.y - y;
		ulTempDist2 = static_cast<long long>(lDistX) * lDistX + static_cast<long long>(lDistY) * lDistY;
		if (ulTempDist2 <= ulMinDist2) {
			ChaList[n] = pCTempCha;
			n++;
			if (n >= 12) break;
		}
	}

	for (int i = 0; i < n; i++) {
		luabridge::push(L, static_cast<CCharacter*>(ChaList[i]));
	}
	return n;
}


//
int FindItem(int x, int y, int r) {
	static bool s_loggedFindItemStub = false;
	if (!s_loggedFindItemStub) {
		ToLogService("lua", LogLevel::Error, "FindItem is registered in Lua but is not implemented");
		s_loggedFindItemStub = true;
	}
	return 0;
}

//
void PickItem(CCharacter* pCha, CItem* pItem) {
	if (pCha && pItem)
		pCha->Cmd_PickupItem(pItem->GetID(), pItem->GetHandle());
}

//
int GetItemPos_raw(lua_State* L) {
	auto pItemResult = luabridge::Stack<CItem*>::get(L, 1);
	if (!pItemResult) {
		PARAM_ERROR
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 2;
	}
	CItem* pItem = *pItemResult;
	if (!pItem) {
		PARAM_ERROR
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 2;
	}
	const Point& p = pItem->GetPos();
	lua_pushinteger(L, p.x);
	lua_pushinteger(L, p.y);
	return 2;
}

//
int IsPosValid(CCharacter* pCha, int x, int y) {
	bool bCanMove = false;
	if (pCha) {
		SubMap* pMap = pCha->GetSubMap();
		if (pMap) {
			bCanMove = pMap->IsMoveAble(pCha, x, y);
		}
	}
	return bCanMove ? 1 : 0;
}


int GetChaFacePos_raw(lua_State* L) {
	auto pChaResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pChaResult) {
		PARAM_ERROR
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 2;
	}
	CCharacter* pCha = *pChaResult;
	if (!pCha) {
		PARAM_ERROR
		lua_pushinteger(L, 0);
		lua_pushinteger(L, 0);
		return 2;
	}
	int x = pCha->GetShape().centre.x;
	int y = pCha->GetShape().centre.y;
	short sAngle = pCha->GetAngle();
	const float kAngleUnitToRadians = 53.3f;
	const double kFaceOffsetDistance = 600.0;
	float fAngle = static_cast<float>(sAngle) / kAngleUnitToRadians;
	int xOff = static_cast<int>(kFaceOffsetDistance * cos(PI / 2 - fAngle));
	int yOff = static_cast<int>(kFaceOffsetDistance * sin(PI / 2 - fAngle));
	lua_pushinteger(L, x + xOff);
	lua_pushinteger(L, y - yOff);
	return 2;
}

//
void SetChaFaceAngle(CCharacter* pCha, int angle) {
	if (pCha)
		pCha->SetAngle((short)angle);
}

//
void SetChaPatrolPos(CCharacter* pCha, int x, int y) {
	if (pCha) {
		pCha->m_nPatrolX = x;
		pCha->m_nPatrolY = y;
	}
}


//
void SetChaEmotion(CCharacter* pCha, int emotion) {
	if (pCha)
		g_EventHandler.Event_ChaEmotion(pCha, emotion);
}

void SetChaLifeTime(CCharacter* pCha, int time) {
	if (!pCha) {
		return;
	}
	if (time < 0) {
		ToLogService("lua", LogLevel::Error, "SetChaLifeTime rejected negative lifetime. character={}, time={}", pCha->GetLogName(), time);
		return;
	}
	if (time > kMaxLuaCharacterLifeTimeMs) {
		ToLogService("lua", LogLevel::Error, "SetChaLifeTime rejected lifetime above policy limit. character={}, time={}, max={}",
			pCha->GetLogName(), time, kMaxLuaCharacterLifeTimeMs);
		return;
	}
	pCha->ResetLifeTime(static_cast<DWORD>(time));
}

//
void HarmLog(int log) {
	g_bLogHarmRec.store(log != 0, std::memory_order_relaxed);
}

std::string GetResPath_typed(const std::string& path) {
	const char* pszPath = GetResPath(path.c_str());
	if (!pszPath)
		return std::string();
	return std::string(pszPath);
}

// FrameMove
void lua_FrameMove() {
	if (!g_luaAPI.HasFunction("RunTimer"))
		return;
	g_luaAPI.Call("RunTimer");
}

//
void view(int x, int y) {
	extern long g_lViewAtMapX;
	extern long g_lViewAtMapY;
	static std::mutex s_ViewMutex;
	std::lock_guard<std::mutex> lock(s_ViewMutex);
	g_lViewAtMapX = (long)x;
	g_lViewAtMapY = (long)y;
}

void lua_AIRun(CCharacter* pCha, DWORD dwResumeExecTime) {
	if (!g_luaAPI.HasFunction("ai_timer"))
		return;
	g_luaAPI.Call("ai_timer",
		static_cast<CCharacter*>(pCha),
		static_cast<int>(defCHA_SCRIPT_TIMER / 1000),
		static_cast<int>(dwResumeExecTime));
}

void lua_NPCRun(CCharacter* pCha) {
	if (!g_luaAPI.HasFunction("npc_timer"))
		return;
	g_luaAPI.Call("npc_timer", static_cast<CCharacter*>(pCha));
}

int GetTickCount_typed() {
	const ULONGLONG tick = GetMonotonicTickCountMs();
	return tick > static_cast<ULONGLONG>((std::numeric_limits<int>::max)())
		? (std::numeric_limits<int>::max)()
		: static_cast<int>(tick);
}

void Msg(const std::string& content) {
	ToLogService("lua", "Msg: {}", content);
}


int Exit_typed() {
	extern BOOL g_bGameEnd;
	g_bGameEnd = TRUE;
	return 1;
}

// Varargs: variable number of params with dynamic type checking
int PRINT_raw(lua_State* L) {
	if (g_Config.m_bLogMission == FALSE) {
		return 0;
	}

	int count = lua_gettop(L);
	if (count < 1) {
		return 0;
	}

	std::ostringstream str;
	for (int i = 1; i <= count; i++) {
		AppendLuaValue(str, L, i);
		str << "  ";
	}

	str << "\r\n";
	std::print("{}", str.str());
	return 0;
}

// Varargs: variable number of params with dynamic type checking
int LG_raw(lua_State* L) {
	int count = lua_gettop(L);
	if (count <= 1) {
		PARAM_ERROR;
		return 0;
	}
	if (lua_type(L, 1) != LUA_TSTRING || lua_type(L, 2) != LUA_TSTRING) {
		PARAM_ERROR;
		return 0;
	}
	const char* pszFile = nullptr;
	const char* pszMsg = nullptr;
	size_t fileLen = 0;
	size_t msgLen = 0;
	if (LuaStringHasEmbeddedNul(L, 1, pszFile, fileLen) || LuaStringHasEmbeddedNul(L, 2, pszMsg, msgLen)) {
		ToLogService("lua", LogLevel::Error, "LG rejected string argument with embedded NUL");
		return 0;
	}
	if (!pszFile || !pszMsg) {
		PARAM_ERROR;
		return 0;
	}
	if (g_Config.m_bLogAI == FALSE) {
		if (fileLen == 6 && memcmp(pszFile, "lua_ai", 6) == 0) {
			return 0;
		}
	}
	if (fileLen == 3 && memcmp(pszFile, "exp", 3) == 0) {
		return 0;
	}
	if (g_Config.m_bLogMission == FALSE) {
		std::string_view fileName(pszFile, fileLen);
		if (fileName == "mission" || fileName == "mission_error" ||
			fileName == "trigger" || fileName == "trigger_error" ||
			fileName == "randmission_init" || fileName == "randmission_init2" ||
			fileName == "randmission_error") {
			return 0;
		}
	}
	std::ostringstream str;
	str.write(pszMsg, static_cast<std::streamsize>(msgLen));
	str << " ";
	for (int i = 3; i <= count; i++) {
		AppendLuaValue(str, L, i);
		str << "  ";
	}
	str << "\n";
	ToLogService("lua", "{}", str.str());
	return 0;
}

// Varargs: format string + dynamic params
int EXLG_raw(lua_State* L) {
	int nNumParam = lua_gettop(L);
	if (nNumParam <= 1) {
		PARAM_ERROR;
		return 0;
	}

	if (lua_type(L, 1) != LUA_TSTRING || lua_type(L, 2) != LUA_TSTRING) {
		PARAM_ERROR;
		return 0;
	}
	const char* pszFile = nullptr;
	const char* pszTemp = nullptr;
	size_t fileLen = 0;
	size_t templateLen = 0;
	if (LuaStringHasEmbeddedNul(L, 1, pszFile, fileLen) || LuaStringHasEmbeddedNul(L, 2, pszTemp, templateLen)) {
		ToLogService("lua", LogLevel::Error, "EXLG rejected string argument with embedded NUL");
		return 0;
	}
	if (!pszFile || !pszTemp) {
		PARAM_ERROR;
		return 0;
	}
	std::ostringstream str;
	size_t sPos1 = 0;
	int i = 3;
	while (sPos1 < templateLen) {
		const char* pszPos = FindPercent(pszTemp, templateLen, sPos1);
		if (pszPos == nullptr) {
			str.write(pszTemp + sPos1, static_cast<std::streamsize>(templateLen - sPos1));
			break;
		}
		size_t percentOffset = static_cast<size_t>(pszPos - pszTemp);
		if (percentOffset + 1 >= templateLen) {
			str.write(pszTemp + sPos1, static_cast<std::streamsize>(templateLen - sPos1));
			sPos1 = templateLen;
			break;
		}

		size_t sNum = percentOffset - sPos1;
		str.write(pszTemp + sPos1, static_cast<std::streamsize>(sNum));
		if (*(pszPos + 1) == '%') {
			str << '%';
			sPos1 += sNum + 2;
			continue;
		}
		if (i > nNumParam) {
			str.write(pszPos, static_cast<std::streamsize>(templateLen - percentOffset));
			break;
		}
		switch (*(pszPos + 1)) {
		case 'd':
		case 's': {
			AppendLuaValue(str, L, i);
		}
		break;
		case 'b': {
			(lua_toboolean(L, i) == 0) ? str << "FALSE" : str << "TRUE";
		}
		break;
		case 'u': {
			str << "userdata:";
			const void* p = lua_touserdata(L, i);
			(p) ? str << p : str << "nil";
		}
		break;
		case 'f': {
			str << "function:";
			const void* p = lua_topointer(L, i);
			(p) ? str << p : str << "nil";
		}
		break;
		case 't': {
			str << "table:";
			const void* p = lua_topointer(L, i);
			(p) ? str << p : str << "nil";
		}
		break;
		default: {
			str << "[noneffective signal(" << *(pszPos + 1) << ")]";
		}
		break;
		}
		i++;
		sPos1 += sNum + 2;
	}

	str << "\r\n";
	ToLogService("lua", "{}", str.str());
	return 0;
}


int GetRoleID(CCharacter* pCha) {
	if (!pCha) return 0;
	CPlayer* pPlayer = pCha->GetPlayer();
	if (!pPlayer) return 0;
	return (int)pPlayer->GetID();
}

void UnlockItem(const std::string& chaName, int iItemDBID) {
	if (chaName.empty() || iItemDBID <= 0) {
		ToLogService("lua", LogLevel::Error, "lua UnlockItem rejected invalid input. character_name={}, target_db_id={}", chaName, iItemDBID);
		return;
	}
	std::lock_guard<std::mutex> unlockLock(g_UnlockItemMutex);
	ToLogService("lua", "lua UnlockItem start. character_name={}, target_db_id={}", chaName, iItemDBID);
	CPlayer* pPlayer = g_pGameApp->GetPlayerByMainChaName(chaName.c_str());
	if (pPlayer) {
		CCharacter* pMainCha = pPlayer->GetMainCha();
		if (!pMainCha) {
			ToLogService("lua", "lua UnlockItem failed: player has no main character. character_name={}, target_db_id={}", chaName, iItemDBID);
			return;
		}
		int iCapacity = pMainCha->m_CKitbag.GetCapacity();
		ToLogService("lua", "lua UnlockItem kitbag capacity resolved. character_name={}, target_db_id={}, capacity={}", chaName, iItemDBID, iCapacity);

		for (int i = 0; i < pMainCha->m_CKitbag.GetCapacity(); i++) {
			SItemGrid* sig = pMainCha->m_CKitbag.GetGridContByID(i);

			if (sig) {
				if (sig->dwDBID == iItemDBID) {
					ToLogService("lua", "lua UnlockItem matched item. character_name={}, target_db_id={}, slot_id={}", chaName, iItemDBID, i);
					CPlayer* pMainPlayer = pMainCha->GetPlayer();
					if (!pMainPlayer) {
						ToLogService("lua", LogLevel::Error, "lua UnlockItem failed: character has no player. character_name={}, target_db_id={}, slot_id={}", chaName, iItemDBID, i);
						return;
					}
					if (pMainPlayer->GetDBChaId() > static_cast<DWORD>((std::numeric_limits<int>::max)())) {
						ToLogService("lua", LogLevel::Error, "lua UnlockItem failed: character db id is out of range. character_name={}, character_db_id={}, target_db_id={}, slot_id={}",
							chaName, pMainPlayer->GetDBChaId(), iItemDBID, i);
						return;
					}
					if (!game_db.UnlockItem(sig, static_cast<int>(pMainPlayer->GetDBChaId()))) {
						ToLogService("lua", LogLevel::Error, "lua UnlockItem failed: database unlock rejected. character_name={}, target_db_id={}, slot_id={}", chaName, iItemDBID, i);
						return;
					}
					sig->SetChange(true);
					pMainCha->SynKitbagNew(enumSYN_KITBAG_ATTR);
					ToLogService("lua", "lua UnlockItem succeeded. character_name={}, target_db_id={}, slot_id={}", chaName, iItemDBID, i);
					break;
				}
			};
		};
		ToLogService("lua", "lua UnlockItem scan completed without early player failure. character_name={}, target_db_id={}", chaName, iItemDBID);
	}
	else {
		ToLogService("lua", "lua UnlockItem failed: player not found. character_name={}, target_db_id={}", chaName, iItemDBID);
	};
}

void SetMonsterAttr(CCharacter* pCha, int AttrType, int AttrVal) {
	if (!pCha) return;
	if (AttrType < 0 || AttrType >= ATTR_MAX_NUM) return;
	int bRet = pCha->setAttr(AttrType, AttrVal);
	if (bRet) {
		pCha->SynAttr(enumATTRSYN_TASK);
	}
}


//------------------------------------------------------------------------------------------------------------
// Функции, перенесённые из lua_gamectrl2.h
//------------------------------------------------------------------------------------------------------------

// , 0
int IsChaInTeam(CCharacter* pCha) {
	if (pCha) {
		CPlayer* pPlayer = pCha->GetPlayer();
		if (pPlayer)
			return pPlayer->GetTeamMemberCnt();
	}
	return 0;
}

// , 0
CCharacter* GetTeamCha(CCharacter* pCha, int nNo) {
	if (!pCha)
		return nullptr;
	CPlayer* pPlayer = pCha->GetPlayer();
	if (pPlayer == NULL) return nullptr;

	if (nNo < 0 || nNo >= pPlayer->GetTeamMemberCnt())
		return nullptr;

	CPlayer* pMember = g_pGameApp->GetPlayerByDBID(pPlayer->GetTeamMemberDBID(nNo));
	if (!pMember)
		return nullptr;

	CCharacter* pMemberCha = pMember->GetCtrlCha();
	if (!pMemberCha)
		return nullptr;

	if (pMemberCha->IsLiveing() == false)
		return nullptr;

	return pMemberCha;
}

//
int IsChaInRegion(CCharacter* pCha, int nRegionDef) {
	if (pCha) {
		if (pCha->IsInArea(nRegionDef))
			return 1;
		return 0;
	}
	return 0;
}


//
std::string GetChaDefaultName(CCharacter* pCha) {
	if (pCha)
		return std::string(pCha->GetName());
	return std::string();
}

//
// Delegates to raw GetChaAttr_raw from Expand.h
int GetChaAttrI_raw(lua_State* L) {
	return GetChaAttr_raw(L);
}

//
// Inlined version of SetChaAttr logic (original lua_SetChaAttr was removed)
int SetChaAttrI_raw(lua_State* L) {
	int nParaNum = lua_gettop(L);
	if (nParaNum != 3 || !lua_isnumber(L, 2) || !lua_isnumber(L, 3)) {
		PARAM_ERROR
		return 0;
	}

	auto pCChaResult = luabridge::Stack<CCharacter*>::get(L, 1);
	if (!pCChaResult) {
		PARAM_ERROR
		return 0;
	}
	CCharacter* pCCha = *pCChaResult;

	int nAttrIndex = 0;
	int nValue = 0;
	if (!LuaToInt(L, 2, nAttrIndex) || !LuaToInt(L, 3, nValue)) {
		PARAM_ERROR
		return 0;
	}
	LONG32 lValue = static_cast<LONG32>(nValue);

	if (!pCCha) return 0;
	if (nAttrIndex < 0 || nAttrIndex >= ATTR_MAX_NUM) return 0;

	short sAttrIndex = static_cast<short>(nAttrIndex);
	long lSetRet = pCCha->setAttr(sAttrIndex, lValue);
	if (lSetRet == 0) return 0;
	return 1;
}

//
int IsPlayer(CCharacter* pCha) {
	if (!pCha) return 0;
	if (pCha->GetPlayer())
		return 1;
	return 0;
}

// ,
void SetChaAttrMax(int nNo, unsigned int lValue) {
	if (nNo >= 0 && nNo < ATTR_MAX_NUM) {
		g_lMaxChaAttr[nNo] = (LONG32)lValue;
		g_pGameApp->ChaAttrMaxValInit(true);
	}
}

// , ,
void AddWeatherRegion(int btType, int dwFre, int dwLastTime, int sx, int sy, int w, int h) {
	if (!g_pScriptMap) {
		MAP_NULL_ERROR
		return;
	}
	if (btType < 0 || btType > (std::numeric_limits<BYTE>::max)() || dwFre < 0 || dwLastTime < 0 || w <= 0 || h <= 0 ||
		dwFre > kMaxLuaWeatherFrequencySeconds - kWeatherFrequencyJitterMaxSeconds ||
		dwLastTime > kMaxLuaWeatherDurationSeconds) {
		ToLogService("lua", LogLevel::Error, "AddWeatherRegion rejected invalid params. type={}, fre={}, last_time={}, sx={}, sy={}, w={}, h={}",
			btType, dwFre, dwLastTime, sx, sy, w, h);
		return;
	}

	sx = sx / 2;
	sy = sy / 2;

	w = w / 2 + w % 2;
	h = h / 2 + h % 2;
	if (!IsWeatherRegionInsideMap(g_pScriptMap, sx, sy, w, h)) {
		ToLogService("lua", LogLevel::Error, "AddWeatherRegion rejected out-of-map region. type={}, fre={}, last_time={}, sx={}, sy={}, w={}, h={}",
			btType, dwFre, dwLastTime, sx, sy, w, h);
		return;
	}

	CWeather* pNew = new CWeather((BYTE)btType);
	pNew->SetFrequence(static_cast<DWORD>(dwFre + 10 + rand() % 20));
	pNew->SetRange(sx, sy, w, h);
	pNew->SetStateLastTime(static_cast<DWORD>(dwLastTime));

	g_pScriptMap->m_WeatherMgr.AddWeatherRange(pNew);

	ToLogService("common", "add weather area[{}], occur time limit = {}, duration = {}, location = {} {}, {} {}",
				 btType, dwFre, dwLastTime, sx, sy, w, h);
}


//
void ClearMapWeather() {
	if (!g_pScriptMap) return;

	g_pScriptMap->m_WeatherMgr.ClearAll();
	ToLogService("common", "weed out map[{}] upon all weather area!", g_pScriptMap->GetName());
}

//
void SetBoatCtrlTick(CCharacter* pCha, int tick) {
	if (pCha)
		pCha->m_dwBoatCtrlTick = tick;
}

//
int GetBoatCtrlTick(CCharacter* pCha) {
	if (pCha)
		return (int)pCha->m_dwBoatCtrlTick;
	return 0;
}

// ,
//  : , (1   2),
//
CCharacter* SummonCha(CCharacter* pHost, int sType, int sChaInfoID) {
	if (!pHost) return nullptr;
	if (sType != 1 && sType != 2) return nullptr;
	if (sChaInfoID <= 0) return nullptr;
	pHost = ResolveLuaHostForAttach(pHost, "SummonCha");
	if (!pHost || !CanAttachLuaPet(pHost, "SummonCha")) return nullptr;
	SubMap* pMap = pHost->GetSubMap();
	if (!pMap) return nullptr;

	Point Pos = pHost->GetPos();

	CCharacter* pCha = NULL;

	if (sType == 1) {
		pCha = pMap->ChaSpawn(sChaInfoID, enumCHACTRL_PLAYER_PET, rand() % 360, &Pos);
		if (pCha) {
			if (!AttachLuaHost(pCha, pHost, "SummonCha")) {
				pCha->Free();
				return nullptr;
			}
			pCha->SetPlayer(pHost->GetPlayer());
			pCha->m_AIType = 0;
		}
	}
	else if (sType == 2) {
		Pos.move(rand() % 360, 3 * 100);
		pCha = pMap->ChaSpawn(sChaInfoID, enumCHACTRL_PLAYER_PET, rand() % 360, &Pos);
		if (pCha) {
			if (!AttachLuaHost(pCha, pHost, "SummonCha")) {
				pCha->Free();
				return nullptr;
			}
			pCha->SetPlayer(pHost->GetPlayer());
			pCha->m_AIType = 5;
		}
	}

	if (pCha == NULL) {
		pHost->SystemNotice("call character[%d %d]failed", sType, sChaInfoID);
		return nullptr;
	}

	return pCha;
}

//
//  :
//
void DelCha(CCharacter* pCTarCha) {
	if (!pCTarCha)
		return;
	if (pCTarCha->IsPlayerCtrlCha())
		return;
	pCTarCha->Free();
}


void RegisterLuaAI(lua_State* L) {
	std::optional<LuaExecutionGuard> luaGuard;
	if (!LuaExecutionGuard::IsActiveOnCurrentThread()) {
		luaGuard.emplace("RegisterLuaAI");
		if (!luaGuard->Entered()) {
			return;
		}
	}
	if (!L) {
		ToLogService("lua", LogLevel::Error, "RegisterLuaAI skipped because Lua state is null");
		return;
	}
	// Raw lua_CFunction registrations (varargs / dynamic type checking)
	lua_register(L, "EXLG", EXLG_raw);
	lua_register(L, "PRINT", PRINT_raw);
	lua_register(L, "ChaUseSkill", ChaUseSkill_raw);
	lua_register(L, "ChaUseSkill2", ChaUseSkill2_raw);
	lua_register(L, "GetChaByRange", GetChaByRange_raw);
	lua_register(L, "GetChaSetByRange", GetChaSetByRange_raw);
	lua_register(L, "ClearHideChaByRange", ClearHideChaByRange_raw);
	lua_register(L, "GetChaHarmByNo", GetChaHarmByNo_raw);
	lua_register(L, "GetChaHateByNo", GetChaHateByNo_raw);
	lua_register(L, "SetChaTarget", SetChaTarget_raw);
	lua_register(L, "SetChaHost", SetChaHost_raw);
	lua_register(L, "GetChaAttrI", GetChaAttrI_raw);
	lua_register(L, "SetChaAttrI", SetChaAttrI_raw);
	lua_register(L, "LG", LG_raw);
	lua_register(L, "GetChaPos", GetChaPos_raw);
	lua_register(L, "GetChaSpawnPos", GetChaSpawnPos_raw);
	lua_register(L, "GetChaPatrolPos", GetChaPatrolPos_raw);
	lua_register(L, "GetChaFacePos", GetChaFacePos_raw);
	lua_register(L, "GetChaSkillInfo", GetChaSkillInfo_raw);
	lua_register(L, "GetItemPos", GetItemPos_raw);

	// LuaBridge auto-marshaled function registrations
	luabridge::getGlobalNamespace(L)
		// Utilities
		.addFunction("GetResPath", GetResPath_typed)

		// AI
		.addFunction("SetCurMap", SetCurMap)
		.addFunction("GetChaID", GetChaID)
		.addFunction("CreateChaNearPlayer", CreateChaNearPlayer)
		.addFunction("CreateCha", CreateCha)
		.addFunction("CreateChaX", CreateChaX)
		.addFunction("CreateChaEx", CreateChaEx)
		.addFunction("QueryChaAttr", QueryChaAttr)
		.addFunction("GetChaAIType", GetChaAIType)
		.addFunction("SetChaAIType", SetChaAIType)
		.addFunction("GetChaTypeID", GetChaTypeID)
		.addFunction("GetChaVision", GetChaVision)
		.addFunction("GetChaTarget", GetChaTarget)
		// SetChaTarget registered as raw above
		.addFunction("GetChaHost", GetChaHost)
		// SetChaHost registered as raw above
		.addFunction("GetPetNum", GetPetNum)
		.addFunction("GetChaFirstTarget", GetChaFirstTarget)
		// GetChaPos registered as raw above
		.addFunction("GetChaBlockCnt", GetChaBlockCnt)
		.addFunction("SetChaBlockCnt", SetChaBlockCnt)
		.addFunction("ChaMove", ChaMove)
		.addFunction("ChaMoveToSleep", ChaMoveToSleep)
		// GetChaSpawnPos registered as raw above
		.addFunction("SetChaPatrolState", SetChaPatrolState)
		.addFunction("GetChaPatrolState", GetChaPatrolState)
		// GetChaPatrolPos registered as raw above
		.addFunction("SetChaPatrolPos", SetChaPatrolPos)
		.addFunction("SetChaFaceAngle", SetChaFaceAngle)
		.addFunction("GetChaChaseRange", GetChaChaseRange)
		.addFunction("SetChaChaseRange", SetChaChaseRange)
		// ChaUseSkill registered as raw above
		// ChaUseSkill2 registered as raw above
		// GetChaByRange registered as raw above
		// GetChaSetByRange registered as raw above
		// ClearHideChaByRange registered as raw above
		.addFunction("IsChaFighting", IsChaFighting)
		.addFunction("IsPosValid", IsPosValid)
		.addFunction("IsChaSleeping", IsChaSleeping)
		.addFunction("ChaActEyeshot", ChaActEyeshot)
		// GetChaFacePos registered as raw above
		.addFunction("SetChaEmotion", SetChaEmotion)
		.addFunction("FindItem", FindItem)
		.addFunction("PickItem", PickItem)
		// GetItemPos registered as raw above
		.addFunction("EnableAI", EnableAI)
		.addFunction("GetChaSkillNum", GetChaSkillNum)
		// GetChaSkillInfo registered as raw above
		// GetChaHarmByNo registered as raw above
		.addFunction("GetFirstAtker", GetFirstAtker)
		.addFunction("AddHate", AddHate)
		// GetChaHateByNo registered as raw above
		.addFunction("HarmLog", HarmLog)
		.addFunction("SummonCha", SummonCha)
		.addFunction("DelCha", DelCha)
		.addFunction("SetChaLifeTime", SetChaLifeTime)

		//
		.addFunction("SetChaAttrMax", SetChaAttrMax)
		.addFunction("GetChaDefaultName", GetChaDefaultName)
		// GetChaAttrI registered as raw above
		// SetChaAttrI registered as raw above
		.addFunction("IsPlayer", IsPlayer)
		.addFunction("IsChaInRegion", IsChaInRegion)

		//
		.addFunction("IsChaInTeam", IsChaInTeam)
		.addFunction("GetTeamCha", GetTeamCha)

		//
		.addFunction("AddBirthPoint", AddBirthPoint)
		.addFunction("ClearAllBirthPoint", ClearAllBirthPoint)

		//
		.addFunction("AddWeatherRegion", AddWeatherRegion)
		.addFunction("ClearMapWeather", ClearMapWeather)

		// NPC
		.addFunction("AddHelpInfo", static_cast<void(*)(const std::string&, const std::string&)>(AddHelpInfo))
		.addFunction("AddHelpNPC", AddHelpNPC_typed)
		.addFunction("ClearHelpNPC", ClearHelpNPC)

		//
		.addFunction("SetBoatCtrlTick", SetBoatCtrlTick)
		.addFunction("GetBoatCtrlTick", GetBoatCtrlTick)

		.addFunction("GetRoleID", GetRoleID)
		.addFunction("UnlockItem", UnlockItem)
		.addFunction("SetMonsterAttr", SetMonsterAttr)
		//
		.addFunction("TestDBLog", TestDBLog)

		// Utility (not in RegisterLuaAI originally but defined in gamectrl)
		.addFunction("GetMapDataByName", GetMapDataByName)
		.addFunction("view", view);
}
