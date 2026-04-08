// EventEntity.cpp Created by knight-gongjian 2004.11.23.
//---------------------------------------------------------
#include "stdafx.h"
#include "EventEntity.h"
#include "SubMap.h"
#include "Character.h"
#include "Packet.h"
#include "GameServerApp.h"
//---------------------------------------------------------

namespace mission
{
	static void CopyEventEntityText(char* dest, size_t destSize, const char* src, const char* context)
	{
		if (dest == nullptr || destSize == 0)
		{
			ToLogService("errors", LogLevel::Error, "event entity text copy failed: invalid destination, context={}", context);
			return;
		}

		const errno_t copyResult = strncpy_s(dest, destSize, src ? src : "", _TRUNCATE);
		if (copyResult == STRUNCATE)
		{
			ToLogService("errors", LogLevel::Warning, "event entity text truncated, context={}", context);
			return;
		}

		if (copyResult != 0)
		{
			dest[0] = '\0';
			ToLogService("errors", LogLevel::Error, "event entity text copy failed, context={}", context);
		}
	}

	CEventEntity::CEventEntity()
		: CCharacter()
	{
		SetType();
		Clear();
		m_sInfoID = -1;
	}

	CEventEntity::~CEventEntity()
	{
	}

	void CEventEntity::Clear()
	{	
	}

	BOOL CEventEntity::Create( SubMap& Submap, const char szName[], USHORT sID, USHORT sInfoID, DWORD dwxPos, DWORD dwyPos, USHORT sDir )
	{
		CChaRecord* pRec = GetChaRecordInfo( sID );
		if( pRec == NULL ) 
		{
			//LG( "entity_error", "CEventEntity::Create!!ID[%d]", sID );
			ToLogService("errors", LogLevel::Error, "CEventEntity::Create !establish failed!can't find character data info!ID[{}]", sID );
			return FALSE;
		}

		SetEyeshotAbility( false );	

		if( szName )
		{
			CopyEventEntityText(m_name, 32, szName, "CEventEntity.Create.m_name.argument");
		}
		else
		{
			CopyEventEntityText(m_name, 32, pRec->szName.c_str(), "CEventEntity.Create.m_name.record");
		}

		m_ID = g_pGameApp->m_Ident.GetID();
		Char szLogName[defLOG_NAME_LEN] = "";
		if (_snprintf_s(szLogName, sizeof(szLogName), _TRUNCATE, "Cha-%s+%u", GetName(), GetID()) < 0) szLogName[0] = '\0';
		SetLogName(szLogName);

		m_pCChaRecord = pRec;
		m_cat = (short)m_pCChaRecord->lID;
		SetAngle( sDir );

		m_CChaAttr.Init( sID );
		setAttr(ATTR_CHATYPE, enumCHACTRL_NPC_EVENT);

		Square SShape = { { dwxPos, dwyPos }, m_pCChaRecord->sRadii };
		if( !Submap.Enter( &SShape, this ) )
		{
			//LG( "entity_error", "CEventEntity::Create!" );
			ToLogService("errors", LogLevel::Error, "CEventEntity::Create entity enter map failed!" );
			return FALSE; 
		}
		m_sInfoID = sInfoID;

		return TRUE;
	}

	HRESULT CEventEntity::MsgProc( CCharacter& character, net::RPacket& packet )
	{
		return 0;
	}

	//---------------------------------------------------------
	// CResourceEntity implemented
	CResourceEntity::CResourceEntity()
		: CEventEntity()
	{
		SetType();
		Clear();
	}

	CResourceEntity::~CResourceEntity()
	{
	}

	void CResourceEntity::Clear()
	{
		CEventEntity::Clear();
		m_sID = 0;		// ID
		m_sNum = 0;		// 
		m_sTime = 0;	// 
	}

	BOOL CResourceEntity::SetData( USHORT sItemID, USHORT sNum, USHORT sTime )
	{
		Clear();
		m_sID = sItemID;
		m_sNum = sNum;
		m_sTime = sTime;
		this->SetResumeTime( sTime*1000 );
		return TRUE;
	}

	HRESULT CResourceEntity::MsgProc( CCharacter& character, net::RPacket& packet )
	{
		if( this->GetExistState() == enumEXISTS_WITHERING )
		{
			return 0;
		}

		if( character.IsMisNeedItem( m_sID ) )
		{
			//char szItem[32] = "";
			char szItem[32];
			CopyEventEntityText(szItem, sizeof(szItem), RES_STRING(GM_EVENTENTITY_CPP_00001), "CResourceEntity.MsgProc.szItem.default");

			CItemRecord* pItem = GetItemRecordInfo( m_sID );
			if( pItem == NULL )
			{
				//character.SystemNotice( ":!ID = %d", m_sID );
				character.SystemNotice( RES_STRING(GM_EVENTENTITY_CPP_00002), m_sID );
				return FALSE;
			}
			strncpy_s(szItem, sizeof(szItem), pItem->szName.c_str(), _TRUNCATE);
			if( character.GiveItem( m_sID, m_sNum, enumITEM_INST_TASK, enumSYN_KITBAG_FROM_NPC ) )
			{
				//character.SystemNotice( "%d%s!", m_sNum, szItem );
				character.SystemNotice( RES_STRING(GM_EVENTENTITY_CPP_00003), m_sNum, szItem );
			}
			else
			{
				//character.SystemNotice( "%d%s!", m_sNum, szItem );
				character.SystemNotice( RES_STRING(GM_EVENTENTITY_CPP_00004), m_sNum, szItem );
				return 0;
			}

			// 
			this->SetExistState( enumEXISTS_WITHERING );
			this->Die();
		}
		else
		{
			//character.SystemNotice( "!" );
			character.SystemNotice( RES_STRING(GM_EVENTENTITY_CPP_00005) );
		}

		return 0;
	}
	
	void CResourceEntity::GetState( CCharacter& character, BYTE& byState )
	{
		if( !character.IsMisNeedItem( m_sID ) )
		{
			byState = ENTITY_DISABLE;
		}
		else
		{
			byState = ENTITY_ENABLE;
		}
	}

	//---------------------------------------------------------
	// CTransitEntity implemented 
	CTransitEntity::CTransitEntity()
		: CEventEntity()
	{
		SetType();
		Clear();
	}

	CTransitEntity::~CTransitEntity()
	{

	}

	void CTransitEntity::Clear()
	{
		CEventEntity::Clear();
		memset( m_szMapName, 0, sizeof(char)*MAX_MAPNAME_LENGTH );
		m_sxPos = 0;
		m_syPos = 0;
	}

	BOOL CTransitEntity::SetData( const char szMap[], USHORT sxPos, USHORT syPos )
	{
		Clear();
		CopyEventEntityText(m_szMapName, sizeof(m_szMapName), szMap, "CTransitEntity.SetData.m_szMapName");
		m_sxPos = sxPos;
		m_syPos = syPos;
		return TRUE;
	}

	HRESULT CTransitEntity::MsgProc( CCharacter& character, net::RPacket& packet )
	{	
		return 0;
	}

	void CTransitEntity::GetState( CCharacter& character, BYTE& byState )
	{
		byState = ENTITY_ENABLE;
	}

	//---------------------------------------------------------
	// CBerthEntity implemented 
	CBerthEntity::CBerthEntity()
		: CEventEntity()
	{
		SetType();
		Clear();	
	}

	CBerthEntity::~CBerthEntity()
	{
	}

	void CBerthEntity::Clear()
	{
		CEventEntity::Clear();
		m_sxPos = 0;
		m_syPos = 0;
		m_sDir = 0;
		m_sBerthID = 0;
	}

	BOOL CBerthEntity::SetData( USHORT sBerthID, USHORT sxPos, USHORT syPos, USHORT sDir )
	{
		Clear();
		m_sxPos = sxPos;
		m_syPos = syPos;
		m_sDir = sDir;
		m_sBerthID = sBerthID;
		return TRUE;
	}

	HRESULT CBerthEntity::MsgProc( CCharacter& character, net::RPacket& packet )
	{
		character.BoatBerth( m_sBerthID, m_sxPos, m_syPos, m_sDir );
		return 0;
	}

	void CBerthEntity::GetState( CCharacter& character, BYTE& byState )
	{
		byState = ENTITY_ENABLE;
	}

	//---------------------------------------------------------

	//---------------------------------------------------------

}
