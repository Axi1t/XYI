// WorldEudemon.cpp Created by knight-gongjian 2005.3.9.
//---------------------------------------------------------
#include "stdafx.h"
#include "WorldEudemon.h"
#include "SubMap.h"
#include "GameApp.h"
#include "GameAppNet.h"
#include "Script.h"
#include "lua_gamectrl.h"
//---------------------------------------------------------

namespace mission
{
	CWorldEudemon g_WorldEudemon;

	CWorldEudemon::CWorldEudemon()
	: CNpc()
	{		 
	}

	CWorldEudemon::~CWorldEudemon()
	{
	}

	BOOL CWorldEudemon::InitScript( const char szFunc[], const char szName[] )
	{
		if( szFunc[0] == '0' ) return TRUE;

		if( !g_luaAPI.Call("ResetNpcInfo", static_cast<mission::CNpc*>(this), szName) )
		{
			//LG( "NpcInit", "npc[%s][ResetNpcInfo]!", szName );
			ToLogService("common", "npc[{}]'s script init dispose function[ResetNpcInfo]transfer error!", szName );
			//  printf    snprintf + InternalLog
		{ char _buf[512]; if (_snprintf_s(_buf, sizeof(_buf), _TRUNCATE, RES_STRING(GM_WORLDEUDEMON_CPP_00001), szName) < 0) _buf[0] = '\0'; g_logManager.InternalLog(LogLevel::Debug, "common", _buf); }
			return FALSE;
		}

		if( !g_luaAPI.Call(szFunc) )
		{
			//LG( "NpcInit", "npc[%s][%s]!", szName, szFunc );
			ToLogService("common", "npc[{}]'s script data dispose function[{}]transfer failed!", szName, szFunc );
			//  printf    snprintf + InternalLog
		{ char _buf[512]; if (_snprintf_s(_buf, sizeof(_buf), _TRUNCATE, RES_STRING(GM_WORLDEUDEMON_CPP_00002), szName, szFunc) < 0) _buf[0] = '\0'; g_logManager.InternalLog(LogLevel::Debug, "common", _buf); }
			return FALSE;
		}

		if( !g_luaAPI.Call("GetNpcInfo", static_cast<mission::CNpc*>(this), szName) )
		{
			//LG( "NpcInit", "npc[%s][GetNpcInfo]!", szName );
			ToLogService("common", "npc[{}]'s script init dispose fuction[GetNpcInfo]transfer failed!", szName );
			//  printf    snprintf + InternalLog
		{ char _buf[512]; if (_snprintf_s(_buf, sizeof(_buf), _TRUNCATE, RES_STRING(GM_WORLDEUDEMON_CPP_00003), szName) < 0) _buf[0] = '\0'; g_logManager.InternalLog(LogLevel::Debug, "common", _buf); }
			return FALSE;
		}

		return TRUE;
	}

	BOOL CWorldEudemon::Load( const char szMsgProc[], const char szName[], dbc::uLong ulID )
	{
		Clear();

		// npc
		InitScript( szMsgProc, szName );
		
		// npc
		m_sNpcID = 0;

		// 
		strncpy_s( m_name, sizeof(m_name), szName, _TRUNCATE );
		strncpy_s( m_szMsgProc, sizeof(m_szMsgProc), szMsgProc, _TRUNCATE );

		m_ID = ulID;
		Char szLogName[defLOG_NAME_LEN] = "";
		if (_snprintf_s(szLogName, sizeof(szLogName), _TRUNCATE, "Cha-%s+%u", GetName(), GetID()) < 0) szLogName[0] = '\0';
		SetLogName(szLogName);

		// 
		m_pCChaRecord = (CChaRecord*)GetChaRecordInfo( 1 );
		m_cat = (SHORT)m_pCChaRecord->lID;

		m_CChaAttr.Init( 1 );		
		setAttr(ATTR_CHATYPE, enumCHACTRL_NPC);

		return TRUE;
	}
    
	HRESULT CWorldEudemon::MsgProc( CCharacter& character, net::RPacket& packet )
	{
		if( !g_luaAPI.Call("NpcProc", &character, static_cast<mission::CNpc*>(this), &packet, static_cast<int>(m_sScriptID)) )
		{
			//character.SystemNotice( "npc[%s][NpcProc]!", m_name );
			character.SystemNotice( RES_STRING(GM_WORLDEUDEMON_CPP_00004), m_name );
			return EN_FAILER;
		}

		return EN_OK;
	}


}
