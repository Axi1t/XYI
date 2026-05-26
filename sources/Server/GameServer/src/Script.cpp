// Script.cpp Created by knight-gongjian 2004.12.1.
//---------------------------------------------------------
#include "stdafx.h"
#include "Script.h"
#include "LuaAPI.h"
#include "NpcScript.h"
#include "CharScript.h"
#include "EntityScript.h"

//---------------------------------------------------------
extern const char* GetResPath(const char *pszRes);

#include "Npc.h"
#include "WorldEudemon.h"
#include "SubMap.h"
#include "GameAppNet.h"
#include "Player.h"
#include "MapEntry.h"
namespace mission { class CEventEntity; }

CCharacter* g_pNoticeChar = NULL;
lua_State* g_pLuaState = NULL;

void print_error(lua_State* state) {
	const char* message = lua_tostring(state, -1);
	ToLogService("lua_error", LogLevel::Error, "Lua error: {}", message ? message : "unknown");
	lua_pop(state, 1);
}

BOOL InitLuaScript()
{
	g_pLuaState = luaL_newstate(); //lua_open();
	if (!g_pLuaState)
		return FALSE;

	luaL_openlibs(g_pLuaState);

	// Register C++ class stubs for LuaBridge pointer passing
	// Order matters: base classes first, then derived
	luabridge::getGlobalNamespace(g_pLuaState)
		.beginClass<CCharacter>("CCharacter").endClass()
		.beginClass<SubMap>("SubMap").endClass()
		.deriveClass<mission::CEventEntity, CCharacter>("CEventEntity").endClass()
		.deriveClass<mission::CNpc, CCharacter>("CNpc").endClass()
		.deriveClass<mission::CTalkNpc, mission::CNpc>("CTalkNpc").endClass()
		.deriveClass<mission::CWorldEudemon, mission::CNpc>("CWorldEudemon").endClass()
		.beginClass<net::RPacket>("RPacket").endClass()
		.beginClass<net::WPacket>("WPacket").endClass()
		.beginClass<CMapRes>("CMapRes").endClass()
		.beginClass<SItemGrid>("SItemGrid").endClass()
		.beginClass<CItem>("CItem").endClass()
		.beginClass<CPlayer>("CPlayer").endClass()
		.beginClass<CDynMapEntryCell>("CDynMapEntryCell").endClass()
		.beginClass<CMapEntryCopyCell>("CMapEntryCopyCell").endClass();

	g_luaAPI.Init(g_pLuaState);

	if( !RegisterScript() )
		return FALSE;
	
	if( !LoadScript() )
		return FALSE;

	return TRUE;
}

BOOL CloseLuaScript()
{
	LuaExecutionGuard luaGuard("CloseLuaScript");
	if (!luaGuard.Entered())
	{
		ToLogService("lua", LogLevel::Error, "CloseLuaScript skipped by Lua execution guard");
		return FALSE;
	}

	lua_State* L = g_pLuaState;
	g_pLuaState = NULL;
	g_luaAPI.Init(nullptr);
	LuaUserdataRegistry::Reset();
	if( L ) lua_close( L );
	return TRUE;
}

BOOL RegisterScript()
{
	if( !RegisterCharScript() || !RegisterNpcScript() )
		return FALSE;

	if( !RegisterEntityScript() )
		return FALSE;

	return TRUE;
}

void ReloadLuaInit()
{
	const char* pszPath = GetResPath("script/initial.lua");
	if (!pszPath)
	{
		ToLogService("lua", LogLevel::Error, "ReloadLuaInit: script/initial.lua path resolve failed");
		return;
	}
	luaL_dofile(g_pLuaState, pszPath);
}

void ReloadLuaSdk()
{
	const char* psz;

	psz = GetResPath("script/MisSdk/NpcSdk.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: NpcSdk.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisSdk/MissionSdk.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: MissionSdk.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisSdk/scriptsdk.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: scriptsdk.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/ScriptDefine.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: ScriptDefine.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/NpcDefine.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: NpcDefine.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/templatesdk.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: templatesdk.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	// updateallai_sdk
	psz = GetResPath("script/birth/birth_conf.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: birth_conf.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/ai/ai.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: ai.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/calculate/skilleffect.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: skilleffect.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: skilleffect.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: skilleffect.lua loaded"); }

	psz = GetResPath("script/calculate/variable.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: variable.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: variable.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: variable.lua loaded"); }

	psz = GetResPath("script/calculate/functions.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: functions.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: functions.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: functions.lua loaded"); }

	psz = GetResPath("script/calculate/exp_and_level.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: exp_and_level.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: exp_and_level.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: exp_and_level.lua loaded"); }

	psz = GetResPath("script/calculate/ItemEffect.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: ItemEffect.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: ItemEffect.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: ItemEffect.lua loaded"); }

	psz = GetResPath("script/calculate/ItemGetMission.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: ItemGetMission.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: ItemGetMission.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: ItemGetMission.lua loaded"); }

	psz = GetResPath("script/calculate/ItemAttrType.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: ItemAttrType.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: ItemAttrType.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: ItemAttrType.lua loaded"); }

	psz = GetResPath("script/calculate/AttrCalculate.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: AttrCalculate.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: AttrCalculate.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: AttrCalculate.lua loaded"); }

	psz = GetResPath("script/calculate/AttrType.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: AttrType.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: AttrType.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: AttrType.lua loaded"); }

	psz = GetResPath("script/calculate/Init_Attr.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: Init_Attr.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: Init_Attr.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: Init_Attr.lua loaded"); }

	psz = GetResPath("script/calculate/JobType.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: JobType.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: JobType.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: JobType.lua loaded"); }

	psz = GetResPath("script/calculate/Look.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: Look.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: Look.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: Look.lua loaded"); }

	psz = GetResPath("script/calculate/SkillStateType.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: SkillStateType.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: SkillStateType.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: SkillStateType.lua loaded"); }

	psz = GetResPath("script/calculate/forge.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: forge.lua path resolve failed"); return; }
	if (luaL_dofile(g_pLuaState, psz)) { ToLogService("lua", LogLevel::Error, "ReloadLuaSdk: forge.lua load failed"); }
	else { ToLogService("lua", LogLevel::Debug, "ReloadLuaSdk: forge.lua loaded"); }
}

void ReloadNpcScript()
{
	const char* psz;

	// Mission scripts
	psz = GetResPath("script/MisScript/MissionScript01.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: MissionScript01.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/MissionScript02.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: MissionScript02.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/MissionScript03.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: MissionScript03.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/MissionScript04.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: MissionScript04.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/MissionScript05.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: MissionScript05.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/MissionScript06.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: MissionScript06.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/MissionScript07.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: MissionScript07.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/MissionScript08.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: MissionScript08.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/SendMission.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: SendMission.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/EudemonScript.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: EudemonScript.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/CharBornScript.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: CharBornScript.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	// Npc scripts
	psz = GetResPath("script/MisScript/NpcScript01.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: NpcScript01.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/NpcScript02.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: NpcScript02.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/NpcScript03.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: NpcScript03.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/NpcScript04.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: NpcScript04.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/NpcScript05.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: NpcScript05.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/NpcScript06.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: NpcScript06.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/NpcScript07.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: NpcScript07.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);

	psz = GetResPath("script/MisScript/NpcScript08.lua");
	if (!psz) { ToLogService("lua", LogLevel::Error, "ReloadNpcScript: NpcScript08.lua path resolve failed"); return; }
	luaL_dofile(g_pLuaState, psz);
}

void ReloadEntity( const char szFileName[] )
{
	luaL_dofile( g_pLuaState, szFileName );
}

BOOL LoadScript()
{
	if (!g_luaAPI.IsReady("LoadScript"))
	{
		ToLogService("lua", LogLevel::Error, "LoadScript skipped because g_pLuaState is null");
		return FALSE;
	}
	ReloadLuaInit();
	ReloadLuaSdk();
	ReloadNpcScript();
	return TRUE;
}
