//=============================================================================
// FileName: GameApp.cpp
// Creater: ZhangXuedong
// Date: 2004.11.04
// Comment: CGameApp class
//=============================================================================

#include "stdafx.h"
#include "GameApp.h"
#include "GameAppNet.h"
#include "SystemDialog.h"
#include "lua_gamectrl.h"
#include "GameDB.h"

#include "TradeLogDB.h" //Add by lark.li 20080324

#include "EntityAlloc.h"
#include "Character.h"
#include "Player.h"
#include "AttachManage.h"
#include "Item.h"
#include "CharTrade.h"
#include "Config.h"
#include "JobInitEquip.h"

#include "CharacterRecord.h"
#include "SkillRecord.h"
#include "SkillStateRecord.h"
#include "ItemRecord.h"
#include "ItemRecordStore.h"
#include "LevelRecordStore.h"
#include "SailLvRecordStore.h"
#include "LifeLvRecordStore.h"
#include "ChaRecordStore.h"
#include "SkillRecordStore.h"
#include "SkillStateRecordStore.h"
#include "HairRecordStore.h"
#include "ForgeRecordStore.h"
#include "JobEquipRecordStore.h"
#include "AreaRecordStore.h"
#include "ShipRecordStore.h"
#include "ShipPartRecordStore.h"
#include "AssetDatabase.h"
#include "ItemAttr.h"
#include "CharForge.h"
#include "HairRecord.h"

#include "LuaAPI.h"
#include "WorldEudemon.h"
#include "Birthplace.h"
#include "CharBoat.h"
#include "MapEntry.h"

#include <algorithm>
#include <mutex>

using namespace std;
_DBC_USING;

namespace
{
	constexpr DWORD kPendingPlayerSaveRetryIntervalMs = 10 * 1000;
	constexpr DWORD kPendingPlayerSaveShutdownRetryDelayMs = 5 * 1000;
	constexpr std::size_t kChaStateScratchCount = 2;

	thread_local std::string g_chaStateScratch[kChaStateScratchCount];

	std::size_t ToChaStateScratchIndex(EChaStateScratchSlot slot)
	{
		switch (slot)
		{
		case EChaStateScratchSlot::Main:
			return 0;
		case EChaStateScratchSlot::Boat:
			return 1;
		}

		ToLogService("errors", LogLevel::Error, "invalid character state scratch slot {}", static_cast<int>(slot));
		return 0;
	}
}

bool		g_bLogEntity = false;

std::unordered_map<int, CItemRecordAttr> g_itemAttrMap;
CCharacter*	g_pCSystemCha = NULL;
SubMap*		g_pScriptMap = NULL;		// 
long		g_lDeftMMaskLight = 21;


// cha
thread_local SCurrentEntityContext g_defaultCurrentEntityContext;
thread_local SCurrentEntityContext* g_currentEntityContext = &g_defaultCurrentEntityContext;
//


extern BOOL g_bGameEnd;
extern std::string g_strLogName;

char		szChaInfoName[256]			= "CharacterInfo";
char		szSkillInfoName[256]		= "skillinfo";
char		szSkillStateInfoName[256]	= "skilleff";
char		szChaLvUpName[256]			= "character_lvup";
char		szChaSailLvUpName[256]		= "saillvup";
char		szChaLifeLvUpName[256]		= "lifelvup";
char		szItemInfoName[256]			= "ItemInfo";
char		szHairInfoName[64]			= "Hairs";		//

std::string& GetChaStateScratch(EChaStateScratchSlot slot)
{
	return g_chaStateScratch[ToChaStateScratchIndex(slot)];
}

void SetChaStateScratch(EChaStateScratchSlot slot, std::string value)
{
	g_chaStateScratch[ToChaStateScratchIndex(slot)] = std::move(value);
}

void ClearChaStateScratch(EChaStateScratchSlot slot)
{
	g_chaStateScratch[ToChaStateScratchIndex(slot)].clear();
}

CCurrentEntityScope::CCurrentEntityScope(uLong id, Long handle)
{
	_previous = g_currentEntityContext ? g_currentEntityContext : &g_defaultCurrentEntityContext;
	_context._id = id;
	_context._handle = handle;
	g_currentEntityContext = &_context;
}

CCurrentEntityScope::~CCurrentEntityScope()
{
	g_currentEntityContext = _previous ? _previous : &g_defaultCurrentEntityContext;
}

SCurrentEntityContext GetCurrentEntityContext()
{
	if (!g_currentEntityContext)
		g_currentEntityContext = &g_defaultCurrentEntityContext;
	return *g_currentEntityContext;
}

bool HasCurrentEntityContext()
{
	const SCurrentEntityContext context = GetCurrentEntityContext();
	return context._id != defINVALID_CHA_ID && context._handle != defINVALID_CHA_HANDLE;
}

void ChaException(uLong ulCurID, Long lCurHandle)
{
	if (!HasCurrentEntityContext())
	{
		ToLogService("errors", LogLevel::Error, "unknown (ID:{}, Handle:{})occur abnormity", ulCurID, lCurHandle);
		return ;
	}

	Entity	*pCEnti = g_pGameApp->IsValidEntity(ulCurID, lCurHandle);
	if (!pCEnti)
	{
		//LG("exception3", "ID:%u, Handle:%d\n", ulCurID, lCurHandle);
		ToLogService("errors", LogLevel::Error, "unknown entity(ID:{}, Handle:{})occur abnormity", ulCurID, lCurHandle);
		return;
	}
	CCharacter *pCurCha = pCEnti->IsCharacter();
	if (!pCurCha)
	{
		//LG("exception3", "ID:%u, Handle:%d\n", ulCurID, lCurHandle);
		ToLogService("errors", LogLevel::Error, "unknown character(ID:{}, Handle:{})occur abnormity", ulCurID, lCurHandle);
		return;
	}

	try
	{
		CCharacter* pMainCha = pCurCha->GetPlyMainCha();
		const char* pszMainLogName = pMainCha ? pMainCha->GetLogName() : "<null-main-cha>";
		//LG("exception3", "[%s] [%s], \n", pCurCha->GetLogName(), pszMainLogName);
		ToLogService("errors", LogLevel::Error, "character[{}] [{}]occur abnormity, will be kick out game", pCurCha->GetLogName(), pszMainLogName);
		// ....
		CPlayer	*pCPlayer = pCurCha->GetPlayer();
		if (pCPlayer)
		{
			//LG("exception3", "[%s] [%s], [GoOutGame]\n", pCurCha->GetLogName(), pszMainLogName);
			ToLogService("errors", LogLevel::Error, "player character[{}] [{}]occur abnormity, [GoOutGame]", pCurCha->GetLogName(), pszMainLogName);
			KICKPLAYER(pCPlayer, 0);
			ToLogService("errors", LogLevel::Error, "End [KICKPLAYER], Begin[GoOutGame]");
			g_pGameApp->GoOutGame(pCPlayer, true);
			ToLogService("errors", LogLevel::Error, "End [GoOutGame]");
			return;
		}
		else
		{
			//LG("exception3", "[%s], Begin\n", pCurCha->GetName());
			ToLogService("errors", LogLevel::Error, "release bugbear character[{}], Begin", pCurCha->GetName());
			pCurCha->Free();
			//LG("exception3", "End \n");
			ToLogService("errors", LogLevel::Error, "End release bugbear character");
		}
	}
	catch (...)
	{
		//LG("exception3", ", , [%s]\n", pCurCha->GetName());
		ToLogService("errors", LogLevel::Error, "when character loop occur abnormity, the process kick character occur abnormity again, [{}]", pCurCha ? pCurCha->GetName() : "<null-character>");
	}
}

// 
DWORD WINAPI g_GameLogicProcess(LPVOID lpParameter)
{
#ifdef __CATCH
	// SEHTranslator translator;
#endif	
	DWORD dwLastTick;
	DWORD dwCurTick;
	DWORD dwRunTick;
	//SYSTEMTIME st;
	static char szLogTime[128] = {0};
	char szTemp[128] = {0};
	std::string strLogName = "GameServerLog";

	/*GetLocalTime( &st );
	if (_snprintf_s(szLogTime, sizeof(szLogTime), _TRUNCATE, "%d-%d-%d-%d", st.wYear, st.wMonth, st.wDay, st.wHour) < 0) szLogTime[0] = '\0';
	g_strLogName = strLogName + szLogTime;*/

    while (!g_bGameEnd)
	{

		DWORD	dwInterval = 50; //

		//lua_FrameMove();
#ifdef WIN32_DLG
		if(g_pGameApp->m_bExecLuaCmd)
		{
			g_luaAPI.DoFile("tmp.txt", "SystemDialog");
			g_pGameApp->m_bExecLuaCmd = FALSE;
		}
#else
		if(g_pGameApp->m_bExecLuaCmd)
		{
			ToLogService("security", LogLevel::Warning, "Ignored debug Lua execution request because SystemDialog is disabled");
			g_pGameApp->m_bExecLuaCmd = FALSE;
		}
#endif

		// Legacy logging block removed

		//
		dwLastTick = GetTickCount();
		g_pGameApp->Run(dwLastTick);
		dwCurTick = GetTickCount();
		dwRunTick = dwCurTick - dwLastTick;

		//
		dwLastTick = dwCurTick;
		PEEKPACKET(50 > dwRunTick ? 50 - dwRunTick : 0);
		dwCurTick = GetTickCount();
		dwRunTick += dwCurTick - dwLastTick;

		g_pGameApp->m_dwRunStep = 104;

	}
	//LG("init", "!\n");
	ToLogService("common", "game thread finish!");
	return 0;
}

// Add by lark.li 20080324 begin
void CDBLogMgr::TradeLog(const char* action, const char *pszChaFrom, const char *pszChaTo, const char *pszTrade)
{
	if( g_Config.m_bTradeLogIsConfig )
	{
		tradeLog_db.ExecLogSQL(g_Config.m_szName, action, pszChaFrom, pszChaTo, pszTrade);
	}
	else
	{
		game_db.ExecTradeLogSQL(g_Config.m_szName, action, pszChaFrom, pszChaTo, pszTrade);
	}
}

// End

// Log 5, 8000
void CDBLogMgr::Log(const char *type, const char *c1, const char *c2, const char *c3, const char *c4, const char *p, BOOL bAddToList)
{
	return;

	if(bAddToList)
	{
		SDBLogData *pData = &_LogPool[_nPoolUseLoc];
		_nPoolUseLoc++;
		if(_nPoolUseLoc >= MAX_DBLOG_POOL)
		{
			_nPoolUseLoc = 0;
		}
		if (_snprintf_s(pData->szLog, sizeof(pData->szLog), _TRUNCATE, "insert gamelog (action, c1, c2, c3, c4, content) \
			   values('%s', '%s', '%s', '%s', '%s', '%s')", type, c1, c2, c3, c4, p) < 0) {
			g_logManager.InternalLog(LogLevel::Error, "errors", "DBLog: sprintf buffer overflow for log entry");
			return;
		}
		_LogList.push_back(pData);
	}
	else
	{
		char szLog[8192];
		if (_snprintf_s(szLog, sizeof(szLog), _TRUNCATE, "insert gamelog (action, c1, c2, c3, c4, content) \
			   values('%s', '%s', '%s', '%s', '%s', '%s')", type, c1, c2, c3, c4, p) < 0) {
			g_logManager.InternalLog(LogLevel::Error, "errors", "DBLog: sprintf buffer overflow for log entry");
			return;
		}
		game_db.ExecLogSQL(szLog);
	}
}


// , logDB
void CDBLogMgr::HandleLogList() 
{
	if(_LogList.empty()) 
	{
		_nLogLeft = 0;
		return;
	}
		
	_nLogLeft = (int)(_LogList.size());
		
	
	MPTimer t; t.Begin();
	
	
	BOOL bFlush = FALSE;
	// 
	for(int i = 0; i < _nPerLogCnt; i++)
	{
		if(_LogList.empty()) break;
		SDBLogData *pData = _LogList.front();
		game_db.ExecLogSQL(pData->szLog);
		_LogList.pop_front();

		// pool
		if(pData->nLoc > _nPoolUseLoc)
		{
			if(pData->nLoc - _nPoolUseLoc < 10) // , , 
			{
				bFlush = TRUE;
				//LG("dblog_error", "DBLogPoolHandleLoc=[%d], PoolUseLoc=[%d]DBLog, Flushlog!\n", pData->nLoc, _nPoolUseLoc);
				ToLogService("errors", LogLevel::Error, "DBLogPool position will superpose HandleLoc=[{}], PoolUseLoc=[{}]deal with DBLog speed abnormity, carry out Flush all leavings log!", pData->nLoc, _nPoolUseLoc);
				break;
			}
		}
	}

	if(bFlush)
	{
		FlushLogList();
	}

	ToLogService("common", "dblog exec sql use time = {}", t.End());
}

// GameServer, logDB
void CDBLogMgr::FlushLogList()  
{
	for(list<SDBLogData*>::iterator it = _LogList.begin(); it!=_LogList.end(); it++)
	{
		SDBLogData *pData = (*it);
		game_db.ExecLogSQL(pData->szLog);
	}

	_LogList.clear();
}




CGameApp::CGameApp()
:_dwLastTick(0),
 _dwTempRunCnt(0),
 m_dwRunCnt(0),
 m_dwFPS(0),
 m_bExecLuaCmd(0),
 m_dwChaCnt(0),
 m_dwPlayerCnt(0),
 m_dwRunStep(0),
 m_CabinHeap(1, 1000),
 m_MapStateCellHeap(1, 2000),
 m_ChaListHeap(1, 2000),
 m_StateCellNodeHeap(1, 1000),
 m_SkillTDataHeap(1, defMAX_SKILL_NO),
 m_TradeDataHeap(1, ROLE_MAXSIZE_TRADEDATA),
 m_StallDataHeap(1, ROLE_MAXSIZE_STALLDATA),
 m_mapnum(0),
 m_ulLeftSec(0)
{
	extern CGameApp *g_pGameApp;
	g_pGameApp = this;
	for (int i = 0; i < MAX_GATE; i++)
		m_GatePlayer[i].pCPlayerL = 0;
	for (int i = 0; i <= defMAX_SKILL_NO; i++)
		for (int j = 0; j <= defMAX_SKILL_LV; j++)
			m_pCSkillTData[i][j] = 0;

	m_lCabinHeapNum = 0;
	m_lTradeDataHeapNum = 0;
	m_lSkillTDataHeapNum = 0;
	m_lMapMgrUnitHeapNum = 0;
	m_lEntityListHeapNum = 0;
	m_lMgrNodeHeapNum = 0;
	m_pCEntSpace = 0;
	m_pCPlySpace = 0;
	m_PicSet = NULL;
	m_fGlobalDropRate = 1.0f;
	m_fGlobalExpRate = 1.0f;
	ChaAttrMaxValInit(false);
}


CGameApp::~CGameApp()
{
	
	//Log("", "haha", "", "" ,"", "");
	Log("close", "haha", "", "" ,"", "");
	FlushLogList();

	for(short i=0; i< m_mapnum; i++)
	{
		SAFE_DELETE(m_MapList[i]);
	}
	
	CloseLuaScript();
	//g_CParser.Free();
	
	SAFE_DELETE(m_pCEntSpace);
	SAFE_DELETE(m_pCPlySpace);

	SAFE_DELETE(m_PicSet);

	m_vecVolunteerList.clear();
}


const char* GetResPath(const char *pszRes)
{
	static char g_szTableName[255];
	if (!pszRes)
	{
		ToLogService("errors", LogLevel::Error, "GetResPath received null resource name");
		return NULL;
	}
	string str = g_Config.m_szResDir;
	if(str.size() > 0)
	{
		str+="/";
	}
	str+=pszRes;
	strncpy_s(g_szTableName, sizeof(g_szTableName), str.c_str(), _TRUNCATE);
	return g_szTableName;
}

BOOL LoadTable(CRawDataSet *pTable, const char *pszTableName)
{
	if (!pTable || !pszTableName)
	{
		ToLogService("errors", LogLevel::Error, "LoadTable received invalid arguments: pTable={}, pszTableName={}",
			static_cast<const void*>(pTable), static_cast<const void*>(pszTableName));
		return FALSE;
	}
	g_bBinaryTable = FALSE;
	const char* pszResPath = GetResPath(pszTableName);
	if (!pszResPath)
	{
		return FALSE;
	}
	string str = pszResPath;
	if(pTable->LoadRawDataInfo(str.c_str())==FALSE)
	{
		//LG("error", "msg[%s]\n", str.c_str());
		{ char _buf[256]; if (_snprintf_s(_buf, sizeof(_buf), _TRUNCATE, RES_STRING(GM_GAMEAPP_CPP_00003), str.c_str()) >= 0) g_logManager.InternalLog(LogLevel::Error, "errors", _buf); }
		return FALSE;
	}
	return TRUE;
}


BOOL CGameApp::Init()
{
	//LG("init", "GameApp\n");
	ToLogService("common", "start initialization GameApp");

	//LG("init", "...\n");
	ToLogService("common", "initialization DB...");
	if(game_db.Init())
	{	// 
		ToLogService("common", "database init...ok");
	}
	else
	{
		ToLogService("common", "database init...Fail!");
		return FALSE;
	}

	// Add by lark.li 20080324 begin
	if(tradeLog_db.Init())
	{	// 
		ToLogService("common", "database init...ok");
	}
	else
	{
		ToLogService("common", "database init...Fail!");
		return FALSE;
	}
	// End

	ChaAttrMaxValInit(false);
	const char* pszChaNameFilterPath = GetResPath("ChaNameFilter.txt");
	if (!pszChaNameFilterPath)
	{
		ToLogService("common", "character name filter path resolve failed!");
		return FALSE;
	}
	if( !CTextFilter::LoadFile( pszChaNameFilterPath ) )
	{
		//LG( "init", "msg!\n" );
		g_logManager.InternalLog(LogLevel::Debug, "common", RES_STRING(GM_GAMEAPP_CPP_00004) );
		return FALSE;		
	}

	//m_Ident.m_maxID = g_Config.m_ulBaseID; //ID
	m_Ident.m_maxID = 0xafffffff; //ID
	if(!m_Ident.m_maxID)
		//LG("init", "ID!!!\n");
		ToLogService("common", "error ID base!!!");
	m_ItemIdent.m_maxID = 1;

	m_pCPlySpace = new CPlayerAlloc(g_Config.m_nMaxPly);
	if (!m_pCPlySpace)
	{
		//LG("init", "msg!, !\n");
		g_logManager.InternalLog(LogLevel::Debug, "common", RES_STRING(GM_GAMEAPP_CPP_00005));
		return FALSE;
	}
	m_pCEntSpace = new CEntityAlloc(g_Config.m_nMaxCha + g_Config.m_nMaxPly * 3, g_Config.m_nMaxItem, g_Config.m_nMaxTNpc);
	if (!m_pCEntSpace)
	{
		//LG("init", "msg!, !\n");
		g_logManager.InternalLog(LogLevel::Debug, "common", RES_STRING(GM_GAMEAPP_CPP_00017));
		return FALSE;
	}
	g_pCSystemCha = GetNewCharacter();
	if (!g_pCSystemCha)
	{
		ToLogService("common", "failed to allocate system character during GameApp init");
		return FALSE;
	}
	g_pCSystemCha->SetID(m_Ident.GetID());
	//g_pCSystemCha->SetName("");
	g_pCSystemCha->SetName(RES_STRING(GM_GAMEAPP_CPP_00018));
	g_pCSystemCha->setAttr(ATTR_CHATYPE, enumCHACTRL_NONE, 1);

    //LG("init", "Entity\n");
	ToLogService("common", "start to assign every Entity memory");
	m_CabinHeap.Init();
	m_TradeDataHeap.Init();
	m_MapStateCellHeap.Init();
	m_ChaListHeap.Init();
	m_SkillTDataHeap.Init();
	m_StateCellNodeHeap.Init();

	//LG("init", "...\n");
	ToLogService("common", "initialization every form...");
	AssetDatabase::Instance()->Open(g_Config._assetDbPath);
	auto& db = AssetDatabase::Instance()->GetDb();

	ItemRecordStore::Instance()->Load(db);
	LevelRecordStore::Instance()->Load(db);
	SailLvRecordStore::Instance()->Load(db);
	LifeLvRecordStore::Instance()->Load(db);
	ChaRecordStore::Instance()->Load(db);
	SkillRecordStore::Instance()->Load(db);
	SkillStateRecordStore::Instance()->Load(db);
	HairRecordStore::Instance()->Load(db);
	ForgeRecordStore::Instance()->Load(db);
	JobEquipRecordStore::Instance()->Load(db);
	AreaRecordStore::Instance()->Load(db);
	ShipRecordStore::Instance()->Load(db);
	ShipPartRecordStore::Instance()->Load(db);

	ItemRecordStore::Instance()->ForEach([](CItemRecord& item) {
		g_itemAttrMap[static_cast<int>(item.lID)].Init(item);
	});

	ToLogService("common", "Loading LuaJIT {}", LUAJIT_VERSION);

	if (!InitLuaScript())
	{
		ToLogService("common", "Lua script initialization failed!");
		return FALSE;
	}
	ToLogService("common", "Lua script initialization succeeded.");

	if(InitMap()==FALSE)
	{
		//LG("init", "!, !\n");
		ToLogService("common", "initialization map failed!, exit!");
		return FALSE;
	}

	InitSStateTraOnTime();

	if (!IsChaAttrMaxValInit())
	{
		//LG("init", "...Fail!\n");
		ToLogService("common", "character attribute max...Fail!");
		return FALSE;
	}

	//LG("init", "GameApp!\n");
	ToLogService("common", "GameApp initialization finish!");

	ToLogService("common", "sizeof(Entity) = {},  sizeof(Character) = {}", sizeof(Entity), sizeof(CCharacter));
	
	m_CTimerItem.Begin(3 * 1000);

	return TRUE;
}
    

void CGameApp::Run(DWORD dwCurTime)
{
	m_dwRunStep = 0;

	DWORD	dwChaCnt, dwPlayerCnt, dwActiveMgrUnit;
	dwChaCnt = m_dwChaCnt;
	dwPlayerCnt = m_dwPlayerCnt;
	dwActiveMgrUnit = m_dwActiveMgrUnit;

	static DWORD	dwRunTick = GetTickCount();
	static Long		lLogTime = 0;
	MPTimer t, t1;

	t1.Begin();
	m_dwRunStep = 1;

	t.Begin();
    MgrUnitRun(dwCurTime);
	DWORD	dwMgrUnitRunTime = t.End();

	t.Begin();
	GameItemRun(dwCurTime);
	DWORD	dwItemRunTime = t.End();

	t.Begin();
	MapMgrRun(dwCurTime);
	DWORD	dwMapMgrRunTime = t.End();

	t.Begin();
	//if (dwChaCnt != m_dwChaCnt || dwPlayerCnt != m_dwPlayerCnt || dwActiveMgrUnit != m_dwActiveMgrUnit)
	//	LG("PanelData", "ChaNum=%5d,\tPlayerNum=%4d,\tActMgrUnit=%6d\n", m_dwChaCnt, m_dwPlayerCnt, m_dwActiveMgrUnit);
	// 
	//DataStatistic();
	DWORD	dwDataStatisticTime = t.End();

	t.Begin();
	m_dwRunStep = 100;
    g_CTimeSkillMgr.Run(dwCurTime);
	DWORD	dwSkillMgrRunTime = t.End();

	t.Begin();
	m_dwRunStep = 103;
	CTableMapMask* pMapMaskTable = game_db.GetMapMaskTable();
	if (!pMapMaskTable)
	{
		ToLogService("errors", LogLevel::Error, "Run skipped map-mask save list flush because map-mask table is null");
	}
	else
	{
		pMapMaskTable->HandleSaveList();
	}
	DWORD	dwMapMaskSaveTime = t.End();

	ProcessPendingPlayerSaves(dwCurTime, false);

	DWORD	dwGameRunTime = t1.End();

	// 
    if(dwCurTime - _dwLastTick >= 1000)
    {
        m_dwFPS       = _dwTempRunCnt;
        _dwTempRunCnt = 0;
        _dwLastTick   = dwCurTime;
    }
    m_dwRunCnt++;     // , 
    _dwTempRunCnt++;  // 
    m_dwRunStep = 104;

	if (m_ulLeftSec > 0 && m_CTimerReset.IsOK(dwCurTime))
	{
		NotiGameReset(m_ulLeftSec);
	    m_dwRunStep = 501;
		m_ulLeftSec--;
		if (m_ulLeftSec == 0) // 
		{
			if (!SaveAllPlayer())
			{
				ToLogService("errors", LogLevel::Error, "Game reset delayed because one or more player saves failed; retrying before shutdown");
				m_ulLeftSec = 1;
				m_CTimerReset.Begin(kPendingPlayerSaveShutdownRetryDelayMs);
				return;
			}
		    m_dwRunStep = 502;
			g_bGameEnd = true;
			return;
		}
	}
    m_dwRunStep = 503;

	// 
	DWORD	dwRunTimeKey = 100;
	bool	bLogRunTime = false;
    if (dwCurTime - dwRunTick >= 30 * 1000)
		bLogRunTime = true;
	if (dwGameRunTime >= dwRunTimeKey)
	{
		if (lLogTime >= 0)
		{
			lLogTime++;
			if (lLogTime <= 6) bLogRunTime = true;
			else lLogTime = -1;
		}
		else
		{
			lLogTime--;
			if (lLogTime < -1000) lLogTime = 0;
		}
	}
	else
	{
		if (lLogTime > 0)
			lLogTime = 0;
	}
	if (bLogRunTime)
	{
		dwRunTick = dwCurTime;

		if (dwGameRunTime >= dwRunTimeKey)
			ToLogService("common", "!!!GameRunTime = {}\t\tMgrUnitRunTime = {}\tItemRunTime = {}\tMapMgrRunTime = {}\tDataStatisticTime = {}\tSkillMgrRunTime = {}\tMapMaskSaveTime = {}",
				dwGameRunTime, dwMgrUnitRunTime, dwItemRunTime, dwMapMgrRunTime, dwDataStatisticTime, dwSkillMgrRunTime, dwMapMaskSaveTime);
		else
			ToLogService("common", "...GameRunTime = {}\t\tMgrUnitRunTime = {}\tItemRunTime = {}\tMapMgrRunTime = {}\tDataStatisticTime = {}\tSkillMgrRunTime = {}\tMapMaskSaveTime = {}",
				dwGameRunTime, dwMgrUnitRunTime, dwItemRunTime, dwMapMgrRunTime, dwDataStatisticTime, dwSkillMgrRunTime, dwMapMaskSaveTime);
	}
	//
}

void CGameApp::MgrUnitRun(DWORD dwCurTime)
{
	if (!m_pCPlySpace || !m_pCEntSpace)
	{
		ToLogService("errors", LogLevel::Error, "MgrUnitRun skipped due to missing runtime allocators: player={}, entity={}",
			static_cast<const void*>(m_pCPlySpace), static_cast<const void*>(m_pCEntSpace));
		return;
	}

	SubMap		*pCSubMap;

	m_dwChaCnt = m_dwPlayerCnt;
	m_dwActiveMgrUnit = 0;

	static DWORD	dwTick = 0;
	if (dwCurTime - dwTick >= 1 * 60 * 1000)
	{
		dwTick = dwCurTime;
		ToLogService("common", "Ply[%5d %5d %5d],\tCha[%5d %5d %5d],\tItem[%5d %5d %5d],\tTNpc[%5d %5d %5d]",
			m_pCPlySpace->GetHoldPlyNum(), m_pCPlySpace->GetMaxHoldPlyNum(), m_pCPlySpace->GetAllocPlyNum(),
			m_pCEntSpace->GetHoldChaNum(), m_pCEntSpace->GetMaxHoldChaNum(), m_pCEntSpace->GetAllocChaNum(),
			m_pCEntSpace->GetHoldItemNum(), m_pCEntSpace->GetMaxHoldItemNum(), m_pCEntSpace->GetAllocItemNum(),
			m_pCEntSpace->GetHoldTNpcNum(), m_pCEntSpace->GetMaxHoldTNpcNum(), m_pCEntSpace->GetAllocTNpcNum());
	}

	Short			sMapCpyNum;
	DWORD			dwActMgrCellNum;

	MPTimer			t, t1;
	DWORD			dwPartRunTime[8]{};
	Char			chPartCount;
	CCharacter		*pCLongTimeCha;
	DWORD			dwTempTick1;
	static std::vector<DWORD> dwMapRunTick(m_mapnum, 0);
	static std::vector<Long> lMapLogTime(m_mapnum, 0);
	bool			bLogRun;
	DWORD			dwRTimeKey = 60;

	for (short i = 0; i < m_mapnum; i++)
	{
		CMapRes* pMap = m_MapList[i];
		if (!pMap || !pMap->IsOpen()) continue;

		t1.Begin();
		dwActMgrCellNum = 0;
		pCLongTimeCha = 0;
		dwTempTick1 = 0;
		chPartCount = 0;

		sMapCpyNum = pMap->GetCopyNum();
		for (short j = 0; j < sMapCpyNum; j++)
		{
			pCSubMap = pMap->GetCopy(j);
			if (!pCSubMap)
				continue;
			pCSubMap->CheckRun();
			if (!pCSubMap->IsRun())
				continue;

			extern SubMap *g_pScriptMap;
			g_pScriptMap = pCSubMap; // AI, 

			m_dwChaCnt += pCSubMap->GetMonsterNum();
			dwActMgrCellNum += pCSubMap->GetActiveEyeshotCellNum();

			chPartCount = 0;

			t.Begin();
			pCSubMap->m_WeatherMgr.Run(pCSubMap);
			dwPartRunTime[chPartCount++] = t.End();
			
			m_dwRunStep++;
			
			t.Begin();
			pCSubMap->RunActiveCharacters(dwCurTime, pCLongTimeCha, dwTempTick1);
			dwPartRunTime[chPartCount++] = t.End();

			t.Begin();
			pCSubMap->RunActiveStateCells(dwCurTime);
			dwPartRunTime[chPartCount++] = t.End();
		}
		m_dwActiveMgrUnit += dwActMgrCellNum;

		DWORD dwMMgrRunTime = t1.End();
		bLogRun = false;
		if (dwCurTime - dwMapRunTick[i] >= 30 * 1000)
			bLogRun = true;
		if (dwMMgrRunTime >= dwRTimeKey)
		{
			if (lMapLogTime[i] >= 0)
			{
				lMapLogTime[i]++;
				if (lMapLogTime[i] <= 6) bLogRun = true;
				else lMapLogTime[i] = -1;
			}
			else
			{
				lMapLogTime[i]--;
				if (lMapLogTime[i] < -1000) lMapLogTime[i] = 0;
			}
		}
		else
		{
			if (lMapLogTime[i] > 0)
				lMapLogTime[i] = 0;
		}
		if(bLogRun)
		{
			dwMapRunTick[i] = dwCurTime;

			if (chPartCount > 0)
			{
				if (dwMMgrRunTime >= dwRTimeKey)
					ToLogService("common", "!!!{}({}) expend = {} ms, WeatherRun = {}, CharacterRun = {}, StateRun = {}, ActiveMgrUnitNum = {}",
						pMap->GetName(), static_cast<int>(sMapCpyNum), dwMMgrRunTime, dwPartRunTime[0], dwPartRunTime[1], dwPartRunTime[2], dwActMgrCellNum);
				else
					ToLogService("common", "...{}({})expend = {} ms, WeatherRun = {}, CharacterRun = {}, StateRun = {}, ActiveMgrUnitNum = {}",
						pMap->GetName(), static_cast<int>(sMapCpyNum), dwMMgrRunTime, dwPartRunTime[0], dwPartRunTime[1], dwPartRunTime[2], dwActMgrCellNum);

				if (pCLongTimeCha)
				{
					ToLogService("common", "\t\"{}\" Check = {}, ActCache = {}, Resume = {}, Player = {}, AI = {}, Area = {}, Die = {}, Mission = {}, Team = {}, SkillState = {}, Move = {}, Fight = {}, DB = {}, Ping = {}",
						pCLongTimeCha->GetLogName(),
						pCLongTimeCha->m_dwCellRunTime[0], pCLongTimeCha->m_dwCellRunTime[1],
						pCLongTimeCha->m_dwCellRunTime[2], pCLongTimeCha->m_dwCellRunTime[3],
						pCLongTimeCha->m_dwCellRunTime[4], pCLongTimeCha->m_dwCellRunTime[5],
						pCLongTimeCha->m_dwCellRunTime[6], pCLongTimeCha->m_dwCellRunTime[7],
						pCLongTimeCha->m_dwCellRunTime[8], pCLongTimeCha->m_dwCellRunTime[9],
						pCLongTimeCha->m_dwCellRunTime[10], pCLongTimeCha->m_dwCellRunTime[11],
						pCLongTimeCha->m_dwCellRunTime[12], pCLongTimeCha->m_dwCellRunTime[13]);
				}
			}
		}
	}
}

void CGameApp::GameItemRun(DWORD dwCurTime)
{
	if (!m_CTimerItem.IsOK(dwCurTime))
		return;

	if (!m_pCEntSpace)
	{
		ToLogService("errors", LogLevel::Error, "GameItemRun skipped due to missing entity allocator");
		return;
	}

	m_pCEntSpace->BeginGetItem();
	CItem	*pCCur;
	while (pCCur = m_pCEntSpace->GetNextItem())
		pCCur->Run(dwCurTime);
}

void CGameApp::MapMgrRun(DWORD dwCurTime)
{
	CMapRes	*pCMap;

	for (short i = 0; i < m_mapnum; i++)
	{
		pCMap = m_MapList[i];
		if (!pCMap)
			continue;
		if (!pCMap->IsValid()) continue;

		pCMap->Run(dwCurTime);
	}
}

void CGameApp::SetEntityEnableLog(bool bValid)
{
	if (g_bLogEntity == bValid)
		return;

	g_bLogEntity = bValid;
}

// 
CPlayer* CGameApp::GetNewPlayer()
{
	if (!m_pCPlySpace)
		return 0;
	return m_pCPlySpace->GetNewPly();
}

// 
CPlayer* CGameApp::GetPlayer(long lHandle)
{
	if (!m_pCPlySpace)
		return 0;
	return m_pCPlySpace->GetPly(lHandle);
}

CPlayer* CGameApp::IsValidPlayer(long lID, long lHandle)
{
	if (!m_pCPlySpace)
		return 0;
	CPlayer	*pCPly = m_pCPlySpace->GetPly(lHandle);
	if (!pCPly)
		return 0;
	if (pCPly->GetID() != lID)
		return 0;

	return pCPly;
}

bool CGameApp::SaveReleasedPlayerState(CPlayer* pPlayer, SubMap* pSaveMap, bool bSavePositionSeparately, const Point& SSavePos)
{
	if (!pPlayer || !pPlayer->IsValid())
	{
		ToLogService("errors", LogLevel::Error, "SaveReleasedPlayerState rejected invalid player context");
		return false;
	}

	CCharacter* pSaveCha = pPlayer->GetCtrlCha();
	if (!pSaveCha)
		pSaveCha = pPlayer->GetMainCha();
	if (!pSaveCha)
	{
		ToLogService("errors", LogLevel::Error, "SaveReleasedPlayerState rejected player with no character, dbid={}", pPlayer->GetDBChaId());
		return false;
	}

	SubMap* pOriginalMap = pSaveCha->GetSubMap();
	Point SOriginalPos = pSaveCha->GetPos();

	if (pSaveMap)
		pSaveCha->SetSubMap(pSaveMap);
	if (bSavePositionSeparately)
		pSaveCha->SetPos(SSavePos);

	const bool bSavedPlayer = game_db.SavePlayer(pPlayer, enumSAVE_TYPE_OFFLINE);
	bool bSavedPosition = true;
	if (bSavedPlayer && bSavePositionSeparately)
		bSavedPosition = game_db.SavePlayerPos(pPlayer);

	pSaveCha->SetSubMap(pOriginalMap);
	pSaveCha->SetPos(SOriginalPos);

	if (!bSavedPlayer || !bSavedPosition)
	{
		ToLogService("map", "SaveReleasedPlayerState failed. dbid={}, player_saved={}, position_saved={}",
			pPlayer->GetDBChaId(), bSavedPlayer, bSavedPosition);
		return false;
	}

	return true;
}

void CGameApp::DetachReleasedPlayerSession(CPlayer* pPlayer, bool bRemoveIndex)
{
	if (!pPlayer)
		return;

	const auto dbChaId = pPlayer->GetDBChaId();
	if (bRemoveIndex)
	{
		DelPlayerIdx(dbChaId);
		if (g_pGameApp->m_dwPlayerCnt > 0)
			g_pGameApp->m_dwPlayerCnt--;
		else
			ToLogService("errors", LogLevel::Error, "DetachReleasedPlayerSession found player count already zero, dbid={}", dbChaId);
	}

	pPlayer->SetCanReceiveRequests(false);
	pPlayer->OnLogoff();
	DELPLAYER(pPlayer);
}

void CGameApp::DetachReleasedPlayerFromWorld(CPlayer* pPlayer)
{
	if (!pPlayer)
		return;

	auto detachCharacter = [](CCharacter* pCha)
	{
		if (!pCha)
			return;
		SubMap* pMap = pCha->GetSubMap();
		if (pMap)
			pMap->GoOut(pCha);
	};

	CCharacter* pCtrlCha = pPlayer->GetCtrlCha();
	CCharacter* pMainCha = pPlayer->GetMainCha();
	detachCharacter(pCtrlCha);
	if (pMainCha != pCtrlCha)
		detachCharacter(pMainCha);

	const BYTE byBoatCount = pPlayer->GetNumBoat();
	for (BYTE byBoat = 0; byBoat < byBoatCount; ++byBoat)
	{
		CCharacter* pBoat = pPlayer->GetBoat(byBoat);
		if (pBoat != pCtrlCha && pBoat != pMainCha)
			detachCharacter(pBoat);
	}
}

void CGameApp::QueuePendingPlayerSave(CPlayer* pPlayer, DWORD dwDBChaId, SubMap* pSaveMap, const Point& SRuntimePos, const Point& SSavePos, bool bSavePositionSeparately)
{
	if (!pPlayer || !pPlayer->IsValid() || dwDBChaId == 0)
		return;

	auto existing = std::find_if(m_PendingPlayerSaves.begin(), m_PendingPlayerSaves.end(),
		[dwDBChaId](const SPendingPlayerSave& pending)
		{
			return pending.dwDBChaId == dwDBChaId;
		});
	if (existing != m_PendingPlayerSaves.end())
	{
		ToLogService("errors", LogLevel::Error, "QueuePendingPlayerSave found duplicate pending save, dbid={}", dwDBChaId);
		existing->pPlayer = pPlayer;
		existing->pSaveMap = pSaveMap;
		existing->SRuntimePos = SRuntimePos;
		existing->SSavePos = SSavePos;
		existing->bSavePositionSeparately = bSavePositionSeparately;
		return;
	}

	SPendingPlayerSave pending;
	pending.pPlayer = pPlayer;
	pending.dwDBChaId = dwDBChaId;
	pending.dwFirstTryTick = GetTickCount();
	pending.dwLastTryTick = pending.dwFirstTryTick;
	pending.dwAttemptCount = 1;
	pending.pSaveMap = pSaveMap;
	pending.SRuntimePos = SRuntimePos;
	pending.SSavePos = SSavePos;
	pending.bSavePositionSeparately = bSavePositionSeparately;
	m_PendingPlayerSaves.push_back(pending);

	ToLogService("errors", LogLevel::Error, "Player save queued for retry/quarantine. dbid={}, pending_count={}",
		dwDBChaId, m_PendingPlayerSaves.size());
}

bool CGameApp::TryFlushPendingPlayerSave(DWORD dwDBChaId, const char* pszContext)
{
	if (dwDBChaId == 0)
		return true;

	for (auto it = m_PendingPlayerSaves.begin(); it != m_PendingPlayerSaves.end(); ++it)
	{
		if (it->dwDBChaId != dwDBChaId)
			continue;

		CPlayer* pPlayer = it->pPlayer;
		if (!pPlayer || !pPlayer->IsValid())
		{
			ToLogService("errors", LogLevel::Error, "Pending player save discarded invalid player. dbid={}, context={}",
				dwDBChaId, pszContext ? pszContext : "");
			m_PendingPlayerSaves.erase(it);
			return true;
		}

		it->dwAttemptCount++;
		it->dwLastTryTick = GetTickCount();
		if (SaveReleasedPlayerState(pPlayer, it->pSaveMap, it->bSavePositionSeparately, it->SSavePos))
		{
			ToLogService("map", "Pending player save flushed. dbid={}, attempts={}, context={}",
				dwDBChaId, it->dwAttemptCount, pszContext ? pszContext : "");
			m_PendingPlayerSaves.erase(it);
			pPlayer->Free();
			return true;
		}

		ToLogService("errors", LogLevel::Error, "Pending player save still failing. dbid={}, attempts={}, context={}",
			dwDBChaId, it->dwAttemptCount, pszContext ? pszContext : "");
		return false;
	}

	return true;
}

void CGameApp::ProcessPendingPlayerSaves(DWORD dwCurTime, bool bForceAll)
{
	for (size_t i = 0; i < m_PendingPlayerSaves.size();)
	{
		SPendingPlayerSave& pending = m_PendingPlayerSaves[i];
		CPlayer* pPlayer = pending.pPlayer;
		if (!pPlayer || !pPlayer->IsValid())
		{
			ToLogService("errors", LogLevel::Error, "Removing invalid pending player save. dbid={}", pending.dwDBChaId);
			m_PendingPlayerSaves.erase(m_PendingPlayerSaves.begin() + i);
			continue;
		}

		if (!bForceAll && (dwCurTime - pending.dwLastTryTick) < kPendingPlayerSaveRetryIntervalMs)
		{
			++i;
			continue;
		}

		pending.dwAttemptCount++;
		pending.dwLastTryTick = dwCurTime;
		if (SaveReleasedPlayerState(pPlayer, pending.pSaveMap, pending.bSavePositionSeparately, pending.SSavePos))
		{
			const DWORD dwDBChaId = pending.dwDBChaId;
			const DWORD dwAttemptCount = pending.dwAttemptCount;
			m_PendingPlayerSaves.erase(m_PendingPlayerSaves.begin() + i);
			pPlayer->Free();
			ToLogService("map", "Pending player save flushed by retry loop. dbid={}, attempts={}, remaining={}",
				dwDBChaId, dwAttemptCount, m_PendingPlayerSaves.size());
			continue;
		}

		ToLogService("errors", LogLevel::Error, "Pending player save retry failed. dbid={}, attempts={}",
			pending.dwDBChaId, pending.dwAttemptCount);
		++i;
	}
}

// 
// chType01
CPlayer* CGameApp::CreateGamePlayer(const char szPassword[], uLong ulChaDBId, uLong ulWorldId, const char *cszMapName, char chType)
{
	if (!TryFlushPendingPlayerSave(static_cast<DWORD>(ulChaDBId), "CreateGamePlayer"))
	{
		ToLogService("errors", LogLevel::Error, "CreateGamePlayer rejected login until pending save succeeds. dbid={}", ulChaDBId);
		return NULL;
	}

	CPlayer	*pCOldPly = GetPlayerByDBID(ulChaDBId);
	if (pCOldPly)
	{
		CCharacter* pOldMainCha = pCOldPly->GetMainCha();
		CCharacter* pOldCtrlCha = pCOldPly->GetCtrlCha();
		//LG("", " %s[%u] \n", pCOldPly->GetMainCha()->GetName(), ulChaDBId);
		ToLogService("common", "when character {}[{}] enterfind it has exist", pOldMainCha ? pOldMainCha->GetName() : "<null-main-cha>", ulChaDBId);
		const bool oldPlayerIsOfflineMode = pOldMainCha && pOldMainCha->IsOfflineMode();
		if (pOldCtrlCha)
			pOldCtrlCha->BreakAction();
		pCOldPly->MisLogout();
		pCOldPly->MisGooutMap();

		if (oldPlayerIsOfflineMode)
		{
			pOldMainCha->_dwStallTick = 0;
			ToLogService("common", "releasing offline-mode character {}[{}] before reconnect", pOldMainCha->GetName(), ulChaDBId);
			ReleaseGamePlayer(pCOldPly);
		}
		else
		{
			ReleaseGamePlayer( pCOldPly );
			return NULL;
		}
	}

    CPlayer  *l_player  = GetNewPlayer();
    CCharacter *pCMainCha = GetNewCharacter();
    if (!l_player || !pCMainCha)
	{
		if(l_player)
			l_player->Free();

		if(pCMainCha)
			pCMainCha->Free();

        // characterfree
       // LG("enter_map", "ID = %u \n", ulChaDBId);
		ToLogService("map", "when create new player characterID = {}memory assign failed ", ulChaDBId);
        return NULL;
	}

	l_player->SetPassword( szPassword );
	l_player->SetID(ulWorldId);
    pCMainCha->SetPlayer(l_player);
    pCMainCha->SetID(ulWorldId);
	pCMainCha->_dwStallTick = 0;

    l_player->SetMisChar( *pCMainCha );
    l_player->SetMainCha(pCMainCha);
	l_player->SetCtrlCha(pCMainCha);

    l_player->SetDBChaId(ulChaDBId);
	l_player->SetMaskMapName(cszMapName);

    ToLogService("map", "atorID = {}, begin read data from database: ", ulChaDBId);
    if (!game_db.ReadPlayer(l_player, ulChaDBId)) // Gate
    {
       // LG("enter_map", "atorID = %d, GameServerGateServer\n", ulChaDBId);
		 ToLogService("map", "atorID = {},when get character dataappear errorlead to GameServer with GateServer disconnection", ulChaDBId);
        l_player->Free();
        return NULL;
    }

	CCharacter* pLoadedMainCha = l_player->GetMainCha();
	if (!pLoadedMainCha)
	{
		ToLogService("common", "Character <null-main-cha>[{}] missing main character after ReadPlayer.", ulChaDBId);
		l_player->Free();
		return NULL;
	}

	// 
	if(!g_CharBoat.LoadBoat( *pLoadedMainCha, chType ))
    {
        ToLogService("common", "Character {}[{}] Load Boat Failt.", pLoadedMainCha->GetName(), ulChaDBId);
        l_player->Free();
        return NULL;
    }

    AddPlayerIdx(ulChaDBId, l_player);
    g_pGameApp->m_dwPlayerCnt++;

    //LG("enter_map", "cha type = %d\n", pCMainCha->m_SChaPart.sTypeID); 
    //for(int i = 0; i < enumEQUIP_NUM; i++)
    //LG("enter_map", "olhe [%d] = %d\n", i, pCMainCha->m_SChaPart.SLink[i].sID);

    return l_player;

    ToLogService("map", "atorID = {} ({}) end entermap", ulChaDBId, pCMainCha->GetName());
    ToLogService("map", "atorID = {}, logname = [{}] end enter", ulChaDBId, pCMainCha->GetLogName());
}

// 
void CGameApp::ReleaseGamePlayer(CPlayer* pPlayer)
{
    // 
	if(pPlayer)
	{
		std::unique_lock<std::recursive_mutex> commandLock(pPlayer->GetCommandMutex());
		if (!pPlayer->IsValid())
			return;

		CCharacter	*pCCha = pPlayer->GetCtrlCha();
		CCharacter  *pMainCha = pPlayer->GetMainCha();
		if (!pCCha)
		{
			ToLogService("errors", LogLevel::Error, "ReleaseGamePlayer found null control character, dbid={}, main={}",
				pPlayer->GetDBChaId(), static_cast<const void*>(pMainCha));
			pCCha = pMainCha;
		}
		if (!pCCha)
		{
			const auto dbChaId = pPlayer->GetDBChaId();
			ToLogService("errors", LogLevel::Error, "ReleaseGamePlayer cleaning player with no character, dbid={}", dbChaId);
			DetachReleasedPlayerSession(pPlayer, true);
			pPlayer->Free();
			return;
		}
		bool	bIsDie = !pCCha->IsLiveing();
		bool	bSavePos = false;
		SubMap	*pSrcMap = pCCha->GetSubMap();
		Point	SSrcPos;

		if (pSrcMap)
			pSrcMap->BeforePlyOutMap(pCCha);
		if (pSrcMap)
			bSavePos = pCCha->GetSubMap()->CanSavePos();
		if (bIsDie || !bSavePos) // 
		{
			if (bIsDie)
				g_luaAPI.Call("Relive", pCCha);

			SSrcPos = pCCha->GetPos();
			if (pCCha->IsBoat()) // 
			{
				pCCha->SetToMainCha(bIsDie);

				if (pMainCha)
					pMainCha->ResetBirthInfo();
			}
			else
			{
				pCCha->ResetBirthInfo();
			}
		}
		CCharacter* pSaveCha = pPlayer->GetCtrlCha();
		if (!pSaveCha)
			pSaveCha = pMainCha ? pMainCha : pCCha;
		const Point SSavePos = pSaveCha ? pSaveCha->GetPos() : SSrcPos;

		ToLogService("map", "atorID = {}, begin goout", pPlayer->GetDBChaId());

		const bool bNeedsSeparatePosSave = (bIsDie || !bSavePos);
		const bool bSaved = SaveReleasedPlayerState(pPlayer, pSrcMap, bNeedsSeparatePosSave, SSavePos);

		if (bIsDie || !bSavePos) // 
		{
			pCCha->SetSubMap(pSrcMap);
			pCCha->SetPos(SSrcPos);
		}

		const auto dbChaId = pPlayer->GetDBChaId();
		if (!bSaved)
		{
			ToLogService("map", "SavePlayer[{}] failed; keeping player state in pending-save quarantine",
				(pMainCha ? pMainCha->GetName() : "<null-main-cha>"));
			DetachReleasedPlayerSession(pPlayer, true);
			DetachReleasedPlayerFromWorld(pPlayer);
			QueuePendingPlayerSave(pPlayer, dbChaId, pSrcMap, SSrcPos, SSavePos, bNeedsSeparatePosSave);
			ToLogService("map", "atorID = {}, goout deferred until pending save succeeds", dbChaId);
			return;
		}

		//////////////////////////////////////////////////////////////////////////
		// gate server
		DetachReleasedPlayerSession(pPlayer, true);
		//////////////////////////////////////////////////////////////////////////
		pPlayer->Free();

		ToLogService("map", "atorID = {}, goout", dbChaId);
	}
}

void CGameApp::GoOutGame(CPlayer* pPlayer, bool bOffLine, bool mOffLine)
{
    if(pPlayer)
	{
		std::unique_lock<std::recursive_mutex> commandLock(pPlayer->GetCommandMutex());
		if (!pPlayer->IsValid())
			return;

		CCharacter* pMainCha = pPlayer->GetMainCha();
		CCharacter* pCtrlCha = pPlayer->GetCtrlCha();
		//here there is a bug and this the fix , gotta test the bug first before apply the fix //
		if (g_Config.m_bOfflineMode && mOffLine) {
			pPlayer->SetCanReceiveRequests(false);
			return;
		}
		if(pMainCha && pMainCha->IsVolunteer()) {
			pMainCha->Cmd_DelVolunteer();
		}
		if (pCtrlCha)
			pCtrlCha->BreakAction();
		if (bOffLine) {
			pPlayer->MisLogout();
		}
		pPlayer->MisGooutMap();
		ReleaseGamePlayer(pPlayer);
	} else {
		ToLogService("errors", LogLevel::Error, "GoOutGame");
	}
}

void CGameApp::NoticePlayerLogin(CPlayer *pCPlayer)
{
	CCharacter* pCtrlCha = pCPlayer ? pCPlayer->GetCtrlCha() : 0;
	if (!pCPlayer || !pCtrlCha)
		return;

	//  :     +  trailer
	auto WtPk = net::msg::serialize(net::msg::MmLoginMessage{pCtrlCha->GetName()});

	BEGINGETGATE();
	GateServer	*pGateServer;
	while (pGateServer = GETNEXTGATE())
	{
		WtPk.WriteInt64(0);
		WtPk.WriteInt64(0);
		WtPk.WriteInt64(1);
		pGateServer->SendData(WtPk);
		break;
	}
}

void CGameApp::AfterPlayerLogin(const char *cszPlyName)
{
	if (!cszPlyName)
		return;

	g_CDMapEntry.AfterPlayerLogin(cszPlyName);
}

// 
CCharacter* CGameApp::GetNewCharacter()
{
	if (!m_pCEntSpace)
		return 0;
	return m_pCEntSpace->GetNewCha();
}

// 
CItem* CGameApp::GetNewItem()
{
	if (!m_pCEntSpace)
		return 0;
	return m_pCEntSpace->GetNewItem();
}

// NPC
mission::CTalkNpc* CGameApp::GetNewTNpc()
{
	if (!m_pCEntSpace)
		return 0;
	return m_pCEntSpace->GetNewTNpc();
}

Entity* CGameApp::GetEntity(long lHandle)
{
	if (!m_pCEntSpace)
		return 0;
	return m_pCEntSpace->GetEntity(lHandle);
}

// 
Entity* CGameApp::IsValidEntity(unsigned long ulID, long lHandle)
{
	Entity	*pEnti = g_pGameApp->GetEntity(lHandle);
	if (!pEnti)
		return 0;
	if (!pEnti->IsValid()
		|| ulID != pEnti->GetID())
		return 0;

	return pEnti;
}

// 
Entity* CGameApp::IsLiveingEntity(unsigned long ulID, long lHandle)
{
	Entity	*pEnti = IsValidEntity(ulID, lHandle);
	if (!pEnti)
		return 0;
	if (pEnti->IsCharacter() != g_pCSystemCha)
		if (!pEnti->IsLiveing() || !pEnti->GetSubMap())
			return 0;

	return pEnti;
}

// 
Entity* CGameApp::IsMapEntity(unsigned long ulID, long lHandle)
{
	Entity	*pEnti = IsValidEntity(ulID, lHandle);
	if (!pEnti)
		return 0;
	if (pEnti->IsCharacter() != g_pCSystemCha)
		if (!pEnti->GetSubMap())
			return 0;

	return pEnti;
}

// 
Entity* CGameApp::IsLifeEntity(unsigned long ulID, long lHandle)
{
	Entity	*pEnti = IsValidEntity(ulID, lHandle);
	if (!pEnti)
		return 0;
	if (pEnti->IsCharacter() != g_pCSystemCha)
		if (!pEnti->IsLiveing())
			return 0;

	return pEnti;
}

// 
BOOL CGameApp::InitMap()
{
	//LG("init", "...\n");
	ToLogService("common", "initialization map list...");
	
	mission::g_WorldEudemon.Load( "Eudemon", g_Config.m_szEqument, -1 );
	ToLogService("common", "WorldEudemon initialized for equipment [{}].", g_Config.m_szEqument);

	//Map
	m_mapnum = static_cast<short>(g_Config.m_mapList.size());
	if(m_mapnum < 1)
	{
		ToLogService("common", "collocate map number 0,no map was initialization, exit!");
		return FALSE;
	}

	m_strMapNameList = "";

	m_MapList.assign(m_mapnum, nullptr);
	for(short i=0; i< m_mapnum; i++)
	{
		m_MapList[i] = new CMapRes();
		m_MapList[i]->SetName(g_Config.m_mapList[i].c_str());
		const char* mapName = m_MapList[i]->GetName();
		const auto buildMapPath = [&](char* target, const size_t targetSize, const char* secondSegment,
			const char* suffix, const char* fieldName) -> bool
		{
			if (_snprintf_s(target, targetSize, _TRUNCATE, "%s\\%s%s", mapName, secondSegment, suffix) < 0)
			{
				target[0] = '\0';
				ToLogService("common", "map [{}] path overflow while building {}", mapName, fieldName);
				g_Config.m_mapOK[i] = 0;
				return false;
			}
			return true;
		};

		if (!buildMapPath(m_MapList[i]->m_szObstacleFile, sizeof(m_MapList[i]->m_szObstacleFile), mapName, ".blk", "ObstacleFile") ||
			!buildMapPath(m_MapList[i]->m_szSectionFile, sizeof(m_MapList[i]->m_szSectionFile), mapName, "", "SectionFile") ||
			!buildMapPath(m_MapList[i]->m_szMonsterSpawnFile, sizeof(m_MapList[i]->m_szMonsterSpawnFile), mapName, "ChaSpn", "MonsterSpawnFile") ||
			!buildMapPath(m_MapList[i]->m_szNpcSpawnFile, sizeof(m_MapList[i]->m_szNpcSpawnFile), mapName, "NPC", "NpcSpawnFile") ||
			!buildMapPath(m_MapList[i]->m_szMapSwitchFile, sizeof(m_MapList[i]->m_szMapSwitchFile), mapName, "SwhMap", "MapSwitchFile") ||
			!buildMapPath(m_MapList[i]->m_szMonsterCofFile, sizeof(m_MapList[i]->m_szMonsterCofFile), mapName, "monster_conf.lua", "MonsterCofFile") ||
			!buildMapPath(m_MapList[i]->m_szCtrlFile, sizeof(m_MapList[i]->m_szCtrlFile), "ctrl.lua", "", "CtrlFile") ||
			!buildMapPath(m_MapList[i]->m_szEntryFile, sizeof(m_MapList[i]->m_szEntryFile), "entry.lua", "", "EntryFile"))
		{
			continue;
		}

		if(m_MapList[i]->Init()==FALSE)
		{
			//LG("init", "[%s]!\n", m_MapList[i]->GetName());
			ToLogService("common", "map [{}] initialization failed!", m_MapList[i]->GetName());
			g_Config.m_mapOK[i] = 0;
			continue;
		}
		else
		{
			g_Config.m_mapOK[i] = 1;
		}
		m_strMapNameList += m_MapList[i]->GetName();
		m_strMapNameList += ";";
		//LG("init", "[%s] ok!\n", m_MapList[i]->GetName());
		ToLogService("common", "map [{}] ok!", m_MapList[i]->GetName());
	}
	ToLogService("common", "map resource loop completed. map_count={}, map_list={}", m_mapnum, m_strMapNameList);
	
	const char* pszAddHelpNpcPath = GetResPath("script/help/AddHelpNPC.lua");
	if (!pszAddHelpNpcPath)
	{
		ToLogService("common", "AddHelpNPC script path resolve failed!");
		return FALSE;
	}
	luaL_dofile(g_pLuaState, pszAddHelpNpcPath);

	const char* pszMonsterListPath = GetResPath("script/monster/mlist.lua");
	if (!pszMonsterListPath)
	{
		ToLogService("common", "monster list script path resolve failed!");
		return FALSE;
	}
	luaL_dofile(g_pLuaState, pszMonsterListPath);
	
	return TRUE;

}

BOOL CGameApp::SummonNpc( BYTE byMapID, USHORT sAreaID, const char szNpc[], USHORT sTime )
{
	if (!szNpc)
		return FALSE;

	CMapRes* pMap = g_MapID.GetMap( byMapID );
	if( pMap )
	{
		return pMap->SummonNpc( sAreaID, szNpc, sTime );
	}

	return FALSE;
}

// 
CMapRes *CGameApp::FindMapByName(const char *mapname, bool bIncUnRun)
{
	if (!mapname)
		return 0;

	short i = 0;
	for(;i < m_mapnum;i++)
	{
		CMapRes *pMap = m_MapList[i];
		if(!pMap) continue; // 
		if (!bIncUnRun)
			if (!(pMap->IsOpen())) continue;
		if(!strcmp(pMap->GetName(), mapname))
		{
			break;
		}
	}
	if(i < m_mapnum)
	{
		return m_MapList[i];
	}
	else
	{
		return 0;
	}
}

void CGameApp::LoadAllTable()
{
	LoadCharacterInfo();
	LoadSkillInfo();
	LoadItemInfo();
}

void CGameApp::LoadCharacterInfo()
{
	ChaRecordStore::Instance()->Load(AssetDatabase::Instance()->GetDb());
}

void CGameApp::LoadSkillInfo()
{
	SkillRecordStore::Instance()->Load(AssetDatabase::Instance()->GetDb());
}

void CGameApp::LoadItemInfo()
{
	ItemRecordStore::Instance()->Load(AssetDatabase::Instance()->GetDb());
}

BOOL CGameApp::ReloadNpcInfo( CCharacter& character )
{
	g_pGameApp->BeginGetTNpc();
	mission::CTalkNpc* pTalkNpc = NULL;
	while( (pTalkNpc = g_pGameApp->GetNextTNpc()) )
	{
		if( !pTalkNpc->InitScript( pTalkNpc->GetInitFunc(), pTalkNpc->GetName() ) )
		{
			//character.SystemNotice( "NPC[%s][%s]!", pTalkNpc->GetInitFunc(), pTalkNpc->GetName() );
			character.SystemNotice( RES_STRING(GM_GAMEAPP_CPP_00001), pTalkNpc->GetInitFunc(), pTalkNpc->GetName() );
		}
	}

	//mission::g_WorldEudemon.Load( "Eudemon", "", -1 );
	mission::g_WorldEudemon.Load( "Eudemon", "Eudemon", -1 );
	return TRUE;
}

mission::CNpc* CGameApp::FindNpc( const char szName[] )
{
	if( szName )
	{
		for(short i=0; i< m_mapnum; i++)
		{
			CMapRes* pMap = m_MapList[i];
			if (!pMap)
				continue;
			mission::CNpc* pNpc = pMap->FindNpc( szName );
			if( pNpc ) return pNpc;
		}
	}
	return NULL;
}

void CGameApp::NotiGameReset(unsigned long ulLeftSec)
{
	char	szNotiMsg[1024];

	if (_snprintf_s(szNotiMsg, sizeof(szNotiMsg), _TRUNCATE, RES_STRING(GM_GAMEAPP_CPP_00002), g_Config.m_szName, ulLeftSec, m_strMapNameList.c_str()) < 0)
	{
		szNotiMsg[0] = '\0';
		ToLogService("errors", LogLevel::Error, "NotiGameReset message formatting failed");
		return;
	}

	//  :
	auto wpk = net::msg::serialize(net::msg::McSysInfoMessage{szNotiMsg});
	NotiPkToWorld(wpk);
}

void CGameApp::BeginGetTNpc(void) 
{
	if (!m_pCEntSpace)
		return;
	m_pCEntSpace->BeginGetTNpc();
}

mission::CTalkNpc*	CGameApp::GetNextTNpc(void)
{
	if (!m_pCEntSpace)
		return NULL;
	return m_pCEntSpace->GetNextTNpc();
}

bool CGameApp::SaveAllPlayer(void)
{
	BEGINGETGATE();
	CPlayer	*pCPlayer;
	GateServer	*pGateServer;
	bool bAllSaved = true;
	ToLogService("map", "Begin SaveAllPlayer==============================================================");
	while (pGateServer = GETNEXTGATE())
	{
		if (!BEGINGETPLAYER(pGateServer))
			continue;
		int nCount = 0;
		while (pCPlayer = (CPlayer *)GETNEXTPLAYER(pGateServer))
		{
			if (++nCount > GETPLAYERCOUNT(pGateServer))
			{
				//LG("", ":%u, %s\n", GETPLAYERCOUNT(pGateServer), "SaveAllPlayer");
				ToLogService("errors", LogLevel::Error, "player number:{}, {}", GETPLAYERCOUNT(pGateServer), "SaveAllPlayer");
				break;
			}
			ToLogService("map", "SaveAllPlayer");
			std::unique_lock<std::recursive_mutex> commandLock(pCPlayer->GetCommandMutex());
			if (!game_db.SavePlayer(pCPlayer, enumSAVE_TYPE_OFFLINE))
			{
				bAllSaved = false;
				ToLogService("errors", LogLevel::Error, "SaveAllPlayer failed for dbid={}", pCPlayer ? pCPlayer->GetDBChaId() : 0);
			}
			ToLogService("map", "");
		}
	}
	ProcessPendingPlayerSaves(GetTickCount(), true);
	if (!m_PendingPlayerSaves.empty())
		bAllSaved = false;
	CTableMapMask* pMapMaskTable = game_db.GetMapMaskTable();
	if (!pMapMaskTable)
	{
		ToLogService("errors", LogLevel::Error, "SaveAllPlayer skipped map-mask full save because map-mask table is null");
	}
	else
	{
		pMapMaskTable->SaveAll(); // , 
	}
	ToLogService("map", "End SaveAllPlayer################################################################ result={}, pending={}", bAllSaved, m_PendingPlayerSaves.size());
	return bAllSaved;
}

void CGameApp::DataStatistic(void)
{
	Long	lCabinHeapNum = m_CabinHeap.GetUsedNum();
	Long	lTradeDataHeapNum = m_TradeDataHeap.GetUsedNum();
	Long	lSkillTDataHeapNum = m_SkillTDataHeap.GetUsedNum();
	Long	lMapMgrUnitHeapNum = m_MapStateCellHeap.GetUsedNum();
	Long	lEntityListHeapNum = m_ChaListHeap.GetUsedNum();
	Long	lMgrNodeHeapNum = m_StateCellNodeHeap.GetUsedNum();

	if (lCabinHeapNum > m_lCabinHeapNum || lTradeDataHeapNum > m_lTradeDataHeapNum || lSkillTDataHeapNum > m_lSkillTDataHeapNum
		|| lMapMgrUnitHeapNum > m_lMapMgrUnitHeapNum || lEntityListHeapNum > m_lEntityListHeapNum || lMgrNodeHeapNum > m_lMgrNodeHeapNum)
	{
		if (m_lCabinHeapNum < lCabinHeapNum)
			m_lCabinHeapNum = lCabinHeapNum;
		if (m_lTradeDataHeapNum < lTradeDataHeapNum)
			m_lTradeDataHeapNum = lTradeDataHeapNum;
		if (m_lSkillTDataHeapNum < lSkillTDataHeapNum)
			m_lSkillTDataHeapNum = lSkillTDataHeapNum;
		if (m_lMapMgrUnitHeapNum < lMapMgrUnitHeapNum)
			m_lMapMgrUnitHeapNum = lMapMgrUnitHeapNum;
		if (m_lEntityListHeapNum < lEntityListHeapNum)
			m_lEntityListHeapNum = lEntityListHeapNum;
		if (m_lMgrNodeHeapNum < lMgrNodeHeapNum)
			m_lMgrNodeHeapNum = lMgrNodeHeapNum;

		ToLogService("common", "Cabin=%4u,\tTrade=%8u,\tSkillTemp=%8u,\tMapMgrUnit=%8u,\tEntityList=%8u,\tMgrNode=%8u",
			m_lCabinHeapNum, m_lTradeDataHeapNum, m_lSkillTDataHeapNum, m_lMapMgrUnitHeapNum, m_lEntityListHeapNum, m_lMgrNodeHeapNum);
	}
}

// GameServer
void CGameApp::WorldNotice(const char *szString)
{
	if (!szString)
		return;

	ToLogService("common", "WorldNotice: len = {}", strlen(szString));
	ToLogService("common", "WorldNotice: contend = {}", szString);

	//  :   +  trailer
	auto WtPk = net::msg::serialize(net::msg::MmNoticeMessage{szString});

	BEGINGETGATE();
	GateServer	*pGateServer;
	while (pGateServer = GETNEXTGATE())
	{
		WtPk.WriteInt64(0);
		WtPk.WriteInt64(0);
		WtPk.WriteInt64(1);
		pGateServer->SendData(WtPk);
		break;
	}
}

void CGameApp::GuildNotice(unsigned long guildID, const char *szString)
{
	if (!szString)
		return;

	//  :   (GameServerGroup)
	auto WtPk = net::msg::serialize(net::msg::GmGuildNoticeMessage{(int64_t)guildID, szString});
	SENDTOGROUP(WtPk);
}

//add by sunny.sun20080804
void CGameApp::ScrollNotice(const char * szString,int SetNum, DWORD color)
{
	if(!szString)
		return;
	//  :   (GameServerGroup)
	auto WtPk = net::msg::serialize(net::msg::GmScrollNoticeMessage{szString, (int64_t)SetNum, (int64_t)color});
	SENDTOGROUP(WtPk);
}
//add by sunny.sun20080821
void CGameApp::GMNotice( const char * szString )
{
	if(!szString)
		return;
	//  : GM- (GameServerGroup)
	auto WtPk = net::msg::serialize(net::msg::GmGMNoticeMessage{szString});
	SENDTOGROUP(WtPk);
}

// GameServer
void CGameApp::LocalNotice(const char *szString)
{
	if (!szString)
		return;

	//  :  
	auto wpk = net::msg::serialize(net::msg::McSysInfoMessage{szString});
	SENDTOWORLD(wpk);
}

// szChaName == ""GameServer
void CGameApp::ChaNotice(const char *szNotiString, const char *szChaName)
{
	if (!szNotiString || !szChaName)
		return;

	//  :   (GameServerGateServer)
	auto WtPk = net::msg::serialize(net::msg::GmChaNoticeMessage{0, szNotiString, szChaName});

	BEGINGETGATE();
	GateServer	*pGateServer = NULL;
	while (pGateServer = GETNEXTGATE())
	{
		WtPk.WriteInt64(0);
		WtPk.WriteInt64(0);
		WtPk.WriteInt64(1);
		pGateServer->SendData(WtPk);
		break;
	}
}

void CGameApp::BanAccount(const char* szString)
{
	if (!szString)
		return;
	//  :   (GameServerGroup)
	auto WtPk = net::msg::serialize(net::msg::GmBanAccountMessage{szString});
	SENDTOGROUP(WtPk);
}

void CGameApp::UnbanAccount(const char* szString)
{
	if (!szString)
		return;
	//  :   (GameServerGroup)
	auto WtPk = net::msg::serialize(net::msg::GmUnbanAccountMessage{szString});
	SENDTOGROUP(WtPk);
}

void CGameApp::CanReceiveRequests(uLong chaID, bool CanSend) {
	//  :    (GameServerGroup)
	auto WtPk = net::msg::serialize(net::msg::GmCanReceiveRequestsMessage{(int64_t)chaID, (int64_t)CanSend});
	SENDTOGROUP(WtPk);
}
