// npc.cpp Created by knight-gongjian 2004.11.19.
//---------------------------------------------------------
#include "stdafx.h"
#include "NPC.h"
#include "SubMap.h"
#include "GameApp.h"
#include "GameAppNet.h"
#include <NpcRecord.h>
#include <CharacterRecord.h>
#include <assert.h>
#include "Script.h"
#include "lua_gamectrl.h"
//---------------------------------------------------------

// #define ROLE_DEBUG_INFO

namespace mission
{
	CTalkNpc* g_pTalkNpc = NULL;

	//-----------------------------------------------------
	// class CNpc implemented

	CNpc::CNpc()
	: CCharacter()
	{
		SetType();
	}

	CNpc::~CNpc()
	{

	}

	void CNpc::Clear()
	{
		m_sScriptID = INVALID_SCRIPT_NPCHANDLE;
		m_bHasMission = FALSE;
		m_sNpcID = 0;
		m_byShowType = 0;
		memset( m_szMsgProc, 0, ROLE_MAXSIZE_MSGPROC );
		memset( m_szName, 0, sizeof(m_szName) );
	}

	BOOL CNpc::Load( const CNpcRecord& recNpc, const CChaRecord& recChar )
	{
		return FALSE;
	}

	BOOL CNpc::IsMapNpc( const char szMap[], USHORT sID )
	{
		return FALSE;
	}

	HRESULT CNpc::MsgProc( CCharacter& character, net::RPacket& pk )
	{
		return EN_OK;
	}

	BOOL CNpc::MissionProc( CCharacter& character, BYTE& byState )
	{
		byState = 0;
		return TRUE;
	}

	BOOL CNpc::AddNpcTrigger( WORD wID, mission::TRIGGER_EVENT e, WORD wParam1, WORD wParam2, WORD wParam3, WORD wParam4 )
	{
		return TRUE;
	}

	BOOL CNpc::EventProc( TRIGGER_EVENT e, WPARAM wParam, LPARAM lParam )
	{
		return TRUE;
	}

	//-----------------------------------------------------
	// class CTalkNpc implemented

	CTalkNpc::CTalkNpc()
	: CNpc()
	{
		SetType();
		Clear();
	}

	CTalkNpc::~CTalkNpc()
	{

	}

	void CTalkNpc::Clear()
	{
		m_sTime = 0;
		m_bSummoned = FALSE;
		m_byNumTrigger = 0;
		memset(m_Trigger, 0, sizeof(m_Trigger));
	}

	BOOL CTalkNpc::InitScript( const char szFunc[], const char szName[] )
	{
		if( !szFunc || szFunc[0] == '\0' || szFunc[0] == '0' ) return TRUE;

		const char* safeName = szName ? szName : "";

		if( !g_luaAPI.Call("ResetNpcInfo", static_cast<mission::CNpc*>(this), safeName) )
		{
			//LG( "NpcInit", "npc[%s][ResetNpcInfo]!", szName );
			ToLogService("common", "npc[{}]'s script init dispose function[ResetNpcInfo]transfer failed!", safeName );
			//  printf    snprintf + InternalLog
		{ char _buf[512]; if (_snprintf_s(_buf, sizeof(_buf), _TRUNCATE, RES_STRING(GM_NPC_CPP_00001), safeName) < 0) _buf[0] = '\0'; g_logManager.InternalLog(LogLevel::Debug, "common", _buf); }
			return FALSE;
		}

		if( !g_luaAPI.Call(szFunc) )
		{
			//LG( "NpcInit", "npc[%s][%s]!", safeName, szFunc );
			ToLogService("common", "npc[{}]'s script data dispose function[{}]transfer failed!", safeName, szFunc );
			//  printf    snprintf + InternalLog
		{ char _buf[512]; if (_snprintf_s(_buf, sizeof(_buf), _TRUNCATE, RES_STRING(GM_NPC_CPP_00002), safeName, szFunc) < 0) _buf[0] = '\0'; g_logManager.InternalLog(LogLevel::Debug, "common", _buf); }
			return FALSE;
		}

		if( !g_luaAPI.Call("GetNpcInfo", static_cast<mission::CNpc*>(this), safeName) )
		{
			//LG( "NpcInit", "npc[%s][GetNpcInfo]!", szName );
			ToLogService("common", "npc[{}]'s script init dispose function[GetNpcInfo]transfer failed!", safeName );
			//  printf    snprintf + InternalLog
		{ char _buf[512]; if (_snprintf_s(_buf, sizeof(_buf), _TRUNCATE, RES_STRING(GM_NPC_CPP_00003), safeName) < 0) _buf[0] = '\0'; g_logManager.InternalLog(LogLevel::Debug, "common", _buf); }
			return FALSE;
		}

		strncpy_s(m_szName, sizeof(m_szName), safeName, _TRUNCATE);
		return TRUE;
	}

	BOOL CTalkNpc::Load( const CNpcRecord& recNpc, const CChaRecord& recChar )
	{
		Clear();
		// npc
		SetEyeshotAbility( false );

		// npc
		InitScript( recNpc.szMsgProc, recNpc.szName );
		
		// npc
		m_sNpcID = recNpc.nID;

		// 
		strncpy_s(m_name, sizeof(m_name), recNpc.szName, _TRUNCATE);
		strncpy_s(m_szMsgProc, sizeof(m_szMsgProc), recNpc.szMsgProc, _TRUNCATE);

		m_ID = g_pGameApp->m_Ident.GetID();
		Char szLogName[defLOG_NAME_LEN] = "";
		if (_snprintf_s(szLogName, sizeof(szLogName), _TRUNCATE, "Cha-%s+%u", GetName(), GetID()) < 0) szLogName[0] = '\0';
		SetLogName(szLogName);

		m_pCChaRecord = (CChaRecord*)&recChar;
		m_cat = (short)m_pCChaRecord->lID;
		m_byShowType = recNpc.byShowType;
		SetAngle( recNpc.sDir );

		m_CChaAttr.Init( recNpc.sCharID );
		setAttr(ATTR_CHATYPE, enumCHACTRL_NPC);
		
		return TRUE;
	}

	BOOL CTalkNpc::Load( const char szNpcScript[] )
	{		
		return TRUE;
	}

	BOOL CTalkNpc::IsMapNpc( const char szMap[], USHORT sID )
	{
		if( !szMap || !GetSubMap() )
			return FALSE;
		return strcmp( szMap, GetSubMap()->GetName() ) == 0 && m_sNpcID == sID;
	}

	HRESULT CTalkNpc::MsgProc( CCharacter& character, net::RPacket& packet )
	{
		ToLogService("common", LogLevel::Debug, "CTalkNpc::MsgProc called for npcId={}", GetID());

		//if( m_sScriptID == INVALID_SCRIPT_NPCHANDLE )
		//	return EN_OK;

		if( IsHide() )
			return EN_FAILER;

		//
		if( character.GetTradeData() )
		{
			//character.SystemNotice( "npc!" );
			character.SystemNotice( RES_STRING(GM_NPC_CPP_00004) );
			return EN_FAILER;
		}

		if( character.GetBoat() )
		{
			//character.SystemNotice( "npc!" );
			character.SystemNotice( RES_STRING(GM_NPC_CPP_00005));
			return EN_FAILER;
		}

		if( character.GetStallData() )
		{
			//character.SystemNotice( "npc!" );
			character.SystemNotice( RES_STRING(GM_NPC_CPP_00006) );
			return EN_FAILER;
		}

		if( !GetActControl(enumACTCONTROL_TALKTO_NPC) )
		{
			//character.SystemNotice( "npc!" );
			character.SystemNotice( RES_STRING(GM_NPC_CPP_00007) );
			return EN_FAILER;
		}

		// 
		if( character.m_CKitbag.IsLock() || !character.GetActControl(enumACTCONTROL_ITEM_OPT) )
		{
			//character.SystemNotice( "npc!" );
			character.SystemNotice( RES_STRING(GM_NPC_CPP_00008) );
			return EN_FAILER;
		}

		// npc20
		//if( !IsDist( GetShape().centre.x, GetShape().centre.y, character.GetShape().centre.x, 
		//	character.GetShape().centre.y, 20 ) )
		//{
		//	return EN_FAILER;
		//}

		ToLogService("common", LogLevel::Debug, "CTalkNpc::MsgProc: calling NpcProc Lua function, scriptID={}, packet={}", m_sScriptID, packet.PrintCommand());
		if( !g_luaAPI.Call("NpcProc", &character, static_cast<mission::CNpc*>(this), &packet, static_cast<int>(m_sScriptID)) )
		{
			//character.SystemNotice( "npc[%s][NpcProc]!", m_name );
			character.SystemNotice( RES_STRING(GM_NPC_CPP_00009), m_name );
			ToLogService("common", LogLevel::Error, "CTalkNpc::MsgProc: NpcProc Lua call failed");
			return EN_FAILER;
		}

		return EN_OK;
	}

	BOOL CTalkNpc::MissionProc( CCharacter& character, BYTE& byState )
	{
		if( !m_bHasMission )
			return TRUE;

		auto result = g_luaAPI.CallR<int>("NpcState", &character, static_cast<int>(GetID()), static_cast<int>(m_sScriptID));
		if( !result )
		{
			//character.SystemNotice( "npc[%s][NpcState]!", m_name );
			character.SystemNotice( RES_STRING(GM_NPC_CPP_00010), m_name );
			return FALSE;
		}

		if( *result != LUA_TRUE )
		{
			//character.SystemNotice( "npc[%s][NpcState]!", m_name );
			character.SystemNotice( RES_STRING(GM_NPC_CPP_00011), m_name );
			return FALSE;
		}

		return character.GetMissionState( m_ID, byState );
	}

	BOOL CTalkNpc::AddNpcTrigger( WORD wID, mission::TRIGGER_EVENT e, WORD wParam1, WORD wParam2, WORD wParam3, WORD wParam4 )
	{
		if( m_byNumTrigger >= ROLE_MAXNUM_NPCTRIGGER )
			return FALSE;

		m_Trigger[m_byNumTrigger].wTID = wID;
		m_Trigger[m_byNumTrigger].byType = e;
		m_Trigger[m_byNumTrigger].wParam1 = wParam1;
		m_Trigger[m_byNumTrigger].wParam2 = wParam2;
		m_Trigger[m_byNumTrigger].wParam3 = wParam3;
		m_Trigger[m_byNumTrigger].wParam4 = wParam4;
		m_byNumTrigger++;

		return TRUE;
	}

	void CTalkNpc::ClearTrigger( WORD wIndex )
	{
		if( wIndex >= m_byNumTrigger )
			return;

		for( WORD j = wIndex; j < m_byNumTrigger - 1; j++ )
		{
			m_Trigger[j] = m_Trigger[j + 1];
		}
		m_byNumTrigger--;
	}

	BOOL CTalkNpc::EventProc( TRIGGER_EVENT e, WPARAM wParam, LPARAM lParam )
	{
		switch( e )
		{
		case TE_GAME_TIME:
			{
				TimeOut( (USHORT)wParam );
			}
			break;
		case TE_MAP_INIT:
		case TE_NPC:
		case TE_KILL:
		case TE_CHAT:
		case TE_GET_ITEM:
		case TE_EQUIP_ITEM:
		case TE_GOTO_MAP:
		case TE_LEVEL_UP:
		default:
			break;
		}
		return TRUE;
	}

	void CTalkNpc::TimeOut( USHORT sTime )
	{
		if( m_bSummoned )
		{
			if( m_sTime > 1 )
			{
				m_sTime--;
			}
			else
			{
				m_sTime = 0;
				m_bSummoned = FALSE;
				Hide();
			}
		}

		for( int i = 0; i < m_byNumTrigger; i++ )
		{
			if( m_Trigger[i].byType == TE_GAME_TIME )
			{
				// 
				if( ++m_Trigger[i].wParam4 < m_Trigger[i].wParam2 )
					continue;

				auto result = g_luaAPI.CallR<int>("TriggerProc", static_cast<mission::CNpc*>(this),
					static_cast<int>(m_Trigger[i].wTID),
					static_cast<int>(m_Trigger[i].wParam1),
					static_cast<int>(m_Trigger[i].wParam2));
				if( !result )
				{
#ifdef ROLE_DEBUG_INFO
					//  printf  
				g_logManager.InternalLog(LogLevel::Debug, "common", RES_STRING(GM_NPC_CPP_00012));
#endif
					//LG( "trigger_error", "CTalkNpc::TimeOut:[TriggerProc]!" );
					ToLogService("errors", LogLevel::Error, "CTalkNpc::TimeOut:task dispose fuction[TriggerProc]transfer failed!" );
					continue;
				}

				if( *result == LUA_TRUE )
				{
					// 
					switch( m_Trigger[i].wParam1 )
					{
					case TT_CYCLETIME:
						{
							// 
							m_Trigger[i].wParam4 = 0;
						}
						break;
					case TT_MULTITIME:
						{
							if( m_Trigger[i].wParam3 > 0 )
							{
								m_Trigger[i].wParam3--;
								
								// 
								m_Trigger[i].wParam4 = 0;
							}
							else
							{
#ifdef ROLE_DEBUG_INFO
								ToLogService("common", "CTalkNpc::TimeOut: clear trigger, ID = {}, Num = {}, param1 = {}, param2 = {}, param3 = {}, param4 = {}", 
									m_Trigger[i].wTID, m_byNumTrigger, m_Trigger[i].wParam1, m_Trigger[i].wParam2,
									m_Trigger[i].wParam3, m_Trigger[i].wParam4 );
#endif
								// 
								ClearTrigger( i-- );
							}
						}
						break;
					default:
						{
							//LG( "trigger_error", "!" );
							ToLogService("errors", LogLevel::Error, "unknown time trigger distance taye!" );
							//  printf    snprintf + InternalLog
						{ char _buf[512]; if (_snprintf_s(_buf, sizeof(_buf), _TRUNCATE, RES_STRING(GM_NPC_CPP_00013), m_Trigger[i].wTID) < 0) _buf[0] = '\0'; g_logManager.InternalLog(LogLevel::Debug, "common", _buf); }
							ClearTrigger( i-- );
						}
						break;
					}

#ifdef ROLE_DEBUG_INFO
					ToLogService("common", "CTalkNpc::TimeOut: clear trigger, ID = {}, Num = {}, param1 = {}, param2 = {}, param3 = {}, param4 = {}", 
						m_Trigger[i].wTID, m_byNumTrigger, m_Trigger[i].wParam1, m_Trigger[i].wParam2,
						m_Trigger[i].wParam3, m_Trigger[i].wParam4 );
#endif
				}
			}
		}
	}

	void CTalkNpc::Summoned( USHORT sTime )
	{
		m_sTime = sTime;
		
		// 
		if( m_bSummoned == FALSE )
		{
			m_bSummoned = TRUE;
			Show();
		}
	}

	//-----------------------------------------------------
	// class CTradeNpc implemented

	CTradeNpc::CTradeNpc()
	: CTalkNpc()
	{
		SetType();
	}

	CTradeNpc::~CTradeNpc()
	{

	}

	BOOL CTradeNpc::Sale( CCharacter& character, net::RPacket& packet )
	{
		ToLogService("errors", LogLevel::Warning, "CTradeNpc::Sale called but not implemented for npc[{}]", m_name );
		return FALSE;
	}

	BOOL CTradeNpc::Buy( CCharacter& character, net::RPacket& packet )
	{
		ToLogService("errors", LogLevel::Warning, "CTradeNpc::Buy called but not implemented for npc[{}]", m_name );
		return FALSE;
	}

	//-----------------------------------------------------
	// class CTradeNpc implemented

	CRoleNpc::CRoleNpc()
	: CTalkNpc()
	{
		SetType();
	}

	CRoleNpc::~CRoleNpc()
	{

	}
	
}
