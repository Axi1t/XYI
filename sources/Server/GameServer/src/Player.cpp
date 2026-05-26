//=============================================================================
// FileName: Player.cpp
// Creater: ZhangXuedong
// Date: 2004.10.19
// Comment: CPlayer class
//=============================================================================
#include "stdafx.h"
#include "Player.h"
#include "GameApp.h"
#include "GameDB.h"
#include "CharStall.h"
#include "LuaAPI.h"
#include "LuaUserdataRegistry.h"

using namespace std;

_DBC_USING;

namespace {
std::string EscapeLuaSingleQuotedString(const char* value)
{
	if (!value)
		return {};

	std::string escaped;
	escaped.reserve(strlen(value) + 8);

	for (const unsigned char* p = reinterpret_cast<const unsigned char*>(value); *p != '\0'; ++p)
	{
		switch (*p)
		{
		case '\\':
			escaped += "\\\\";
			break;
		case '\'':
			escaped += "\\'";
			break;
		case '\r':
			escaped += "\\r";
			break;
		case '\n':
			escaped += "\\n";
			break;
		default:
			escaped.push_back(static_cast<char>(*p));
			break;
		}
	}

	return escaped;
}
} // namespace

bool CPlayer::SetCharacterRef(CharacterRef& ref, CCharacter* character, const char* context)
{
	ref.Clear();
	if (!character || !character->IsValid())
		return false;

	ref._id = character->GetID();
	ref._handle = character->GetHandle();
	if (!ResolveCharacterRef(ref, context))
	{
		ref.Clear();
		return false;
	}

	return true;
}

CCharacter* CPlayer::ResolveCharacterRef(CharacterRef& ref, const char* context)
{
	if (!ref.HasValue())
		return nullptr;

	if (!g_pGameApp)
	{
		ref.Clear();
		return nullptr;
	}

	Entity* entity = g_pGameApp->IsMapEntity(ref._id, ref._handle);
	CCharacter* character = entity ? entity->IsCharacter() : nullptr;
	if (!character)
	{
		ToLogService("common", LogLevel::Warning, "CPlayer stale character ref cleared: context={}, id={}, handle={}",
			context ? context : "", static_cast<int64_t>(ref._id), static_cast<int64_t>(ref._handle));
		ref.Clear();
	}

	return character;
}

void CPlayer::ClearRepairItemRef()
{
	_hasRepairItem = false;
	m_chRepairPosType = 0;
	m_chRepairPosID = 0;
	m_SRepairItem = SItemGrid{};
}

CPlayer::CPlayer():
m_sGarnerWiner(0)
{
    Init(NULL, 0);
	m_chGMLev = 0;
	m_dwValidFlag = PLAYER_INVALID_FLAG;

	m_CMapMask.AddMap("garner", defMAP_GARNER_WIDTH, defMAP_GARNER_HEIGHT);
	m_CMapMask.AddMap("magicsea", defMAP_MAGICSEA_WIDTH, defMAP_MAGICSEA_HEIGHT);
	m_CMapMask.AddMap("darkblue", defMAP_DARKBLUE_WIDTH, defMAP_DARKBLUE_HEIGHT);

	// Add by lark.li 20080812 begin
	m_CMapMask.AddMap("winterland", defMAP_DARKBLUE_WIDTH, defMAP_DARKBLUE_HEIGHT);
	// End

	//m_CMapMask.AddMap("eastgoaf", defMAP_EASTGOAF_WIDTH, defMAP_EASTGOAF_HEIGHT);
	//m_CMapMask.AddMap("lonetower", defMAP_LONETOWER_WIDTH, defMAP_LONETOWER_HEIGHT);
	m_lLightSize = g_lDeftMMaskLight;

	//
	m_lMoBean = 0;
	m_lRplMoney = 0;
	m_lVipID = 0;
	m_strLifeSkillinfo = "";
	// Modify by lark.li 20080317
	memset(this->m_szPassword, 0 , sizeof(this->m_szPassword));
	//End
}

void CPlayer::Initially()
{
	bIsValid = true;
    Init(NULL, 0);
    _nTeamMemberCnt = 0;
	m_chGMLev = 0;	
	_dwTeamLeaderID = 0;

	m_szPassword[0] = 0;
	m_dwDBActId = 0;
	m_pCtrlCha = 0;
	m_pMainCha = NULL;
	m_dwLaunchID = -1;
	m_sBerthID = -1;
	m_sxPos = 0;
	m_syPos = 0;
	m_sDir = 0;	
	m_byNumBoat = 0;
	memset( m_Boat, 0, sizeof(CCharacter*)*MAX_CHAR_BOAT );

	m_ulLoginCha[0] = enumLOGIN_CHA_MAIN;
	SetMapMaskDBID(0);
	ResetMapMaskChange();
	m_chBankNum = 0;
	_bankNpcRef.Clear();
	for (char i = 0; i < MAX_BANK_NUM; i++)
	{
		m_lBankDBID[i] = 0;
		m_bBankChange[i] = false;
		m_CBank[i].Init();
	}
	m_szMaskMapName[0] = '\0';

	m_GuildState	 = emGuildInitVal;
	m_bIsGuildLeader = false;
	memset( m_szGuildName, 0, defGUILD_NAME_LEN );
	memset( m_szGuildMotto, 0, defGUILD_MOTTO_LEN );

	CCharMission::Initially();

	m_pMakingBoat = NULL;
	m_pStallData = NULL;

	SetChallengeType(enumFIGHT_NONE);
	SetInRepair(false);
	SetInForge(false);
	ClearRepairItemRef();
	_repairmanRef.Clear();
	_forgemanRef.Clear();

	bReceiveRequests = true;
}

void CPlayer::Finally()
{
	LuaUserdataRegistry::InvalidatePlayer(this);
	GetNextPlayer() = NULL;

	if (m_pMainCha)
	{
		m_pMainCha->TradeClear( *this );
		m_pMainCha->Free();
	}
	else
	{
		ToLogService("errors", LogLevel::Error, "CPlayer::Finally called with null main character, dbid={}", GetDBChaId());
	}
	CCharMission::Finally();

	for( int i = 0; i < m_byNumBoat && i < MAX_CHAR_BOAT; i++ )
	{
		if( m_Boat[i] )
		{
			if (m_Boat[i]->GetShip())
				m_Boat[i]->GetShip()->Free();
			m_Boat[i]->SetShip(0);
			m_Boat[i]->Free();
			m_Boat[i] = 0;
		}
	}

	m_pCtrlCha = 0;
	m_pMainCha = NULL;

	// 
	if( m_pMakingBoat )
	{
		m_pMakingBoat->Free();
		m_pMakingBoat = NULL;
	}

	if( m_pStallData )
	{
		m_pStallData->Free();
		m_pStallData = NULL;
	}

	bIsValid = false;
}

void CPlayer::Free()
{
	g_pGameApp->m_pCPlySpace->ReturnPly(m_lHandle);
}

void CPlayer::SetIMP(long imp,bool sync) {
	m_lIMP = imp<2000000000 ? imp : 2000000000; 
	if (sync){
		CCharacter* pMainCha = GetMainCha();
		if (!pMainCha)
		{
			ToLogService("errors", LogLevel::Error, "CPlayer::SetIMP sync requested with null main character, dbid={}", GetDBChaId());
			return;
		}
		std::string cmd = "SetIMPAcc('";
		cmd += EscapeLuaSingleQuotedString(GetActName());
		cmd += "',";
		cmd += std::to_string(GetIMP());
		cmd += ")";
		//  :  IMP  Lua
		auto WtPk = net::msg::serialize(net::msg::MmDoStringMessage{(int64_t)GetID(), cmd});
		pMainCha->ReflectINFof(pMainCha, WtPk);
	}
}

BOOL CPlayer::HasAllBoatInBerth( USHORT sBerthID )
{
	ToLogService("common", "HasAllBoatInBerth request berth_id={}", sBerthID);
	for( int i = 0; i < m_byNumBoat && i < MAX_CHAR_BOAT; i++ )
	{
		if( m_Boat[i] && m_Boat[i]->getAttr( ATTR_BOAT_BERTH ) == sBerthID )
		{
			return TRUE;
		}
	}
	return FALSE;
}

BOOL CPlayer::HasBoatInBerth( USHORT sBerthID )
{
	ToLogService("common", "HasBoatInBerth request berth_id={}", sBerthID);
	for( int i = 0; i < m_byNumBoat && i < MAX_CHAR_BOAT; i++ )
	{
		if( m_Boat[i] && m_Boat[i]->getAttr( ATTR_BOAT_BERTH ) == sBerthID && m_Boat[i]->getAttr( ATTR_BOAT_ISDEAD ) == 0 )
		{
			return TRUE;
		}
	}
	return FALSE;
}

BOOL CPlayer::HasDeadBoatInBerth( USHORT sBerthID )
{
	ToLogService("common", "HasDeadBoatInBerth request berth_id={}", sBerthID);
	for( int i = 0; i < m_byNumBoat && i < MAX_CHAR_BOAT; i++ )
	{
		if( m_Boat[i] && m_Boat[i]->getAttr( ATTR_BOAT_BERTH ) == sBerthID && m_Boat[i]->getAttr( ATTR_BOAT_ISDEAD ) != 0 )
		{
			return TRUE;
		}
	}
	return FALSE;
}

void CPlayer::GetAllBerthBoat( USHORT sBerthID, BYTE& byNumBoat, BOAT_BERTH_DATA& Data )
{
	ToLogService("common", "GetAllBerthBoat request berth_id={}", sBerthID);
	BYTE byIndex = 0;
	for( BYTE i = 0; i < m_byNumBoat && i < MAX_CHAR_BOAT; i++ )
	{
		if( m_Boat[i] && m_Boat[i]->getAttr( ATTR_BOAT_BERTH ) == sBerthID )
		{
			if (byIndex >= MAX_CHAR_BOAT)
				break;
			Data.byID[byIndex] = i;
			Data.byState[byIndex] = (BYTE)m_Boat[i]->getAttr( ATTR_BOAT_ISDEAD );
			strncpy_s( Data.szName[byIndex], sizeof(Data.szName[byIndex]), m_Boat[i]->GetName(), BOAT_MAXSIZE_BOATNAME - 1 );
			if( Data.byState[byIndex] != 0 )
			{
				// strcat removed
				strncat_s( Data.szName[byIndex], sizeof(Data.szName[byIndex]), RES_STRING(GM_PLAYER_CPP_00001), _TRUNCATE );
				Data.byState[byIndex] = BS_DEAD;
			}
			else
			{
				if( m_Boat[i]->getAttr( ATTR_HP ) < (m_Boat[i]->getAttr( ATTR_MXHP )/2) )
				{
					// strcat removed
					strncat_s( Data.szName[byIndex], sizeof(Data.szName[byIndex]), RES_STRING(GM_PLAYER_CPP_00002), _TRUNCATE );
					Data.byState[byIndex] = BS_NOHP;
				}
				else if( m_Boat[i]->getAttr( ATTR_SP ) < (m_Boat[i]->getAttr( ATTR_MXSP )/2) )
				{
					// strcat removed
					strncat_s( Data.szName[byIndex], sizeof(Data.szName[byIndex]), RES_STRING(GM_PLAYER_CPP_00003), _TRUNCATE );
					Data.byState[byIndex] = BS_NOSP;
				}
				else
				{
					// strcat removed
					strncat_s( Data.szName[byIndex], sizeof(Data.szName[byIndex]), RES_STRING(GM_PLAYER_CPP_00004), _TRUNCATE );
					Data.byState[byIndex] = BS_GOOD;
				}
			}

			byIndex++;
		}
	}
	byNumBoat = byIndex;
}

void CPlayer::GetBerthBoat( USHORT sBerthID, BYTE& byNumBoat, BOAT_BERTH_DATA& Data )
{
	ToLogService("common", "GetBerthBoat request berth_id={}", sBerthID);
	BYTE byIndex = 0;
	for( BYTE i = 0; i < m_byNumBoat && i < MAX_CHAR_BOAT; i++ )
	{
		if( m_Boat[i] && m_Boat[i]->getAttr( ATTR_BOAT_BERTH ) == sBerthID && m_Boat[i]->getAttr( ATTR_BOAT_ISDEAD ) == 0 )
		{
			if (byIndex >= MAX_CHAR_BOAT)
				break;
			Data.byID[byIndex] = i;
			Data.byState[byIndex] = 0;
			strncpy_s( Data.szName[byIndex], sizeof(Data.szName[byIndex]), m_Boat[i]->GetName(), BOAT_MAXSIZE_BOATNAME - 1 );
			byIndex++;
		}
	}
	byNumBoat = byIndex;
}

void CPlayer::GetDeadBerthBoat( USHORT sBerthID, BYTE& byNumBoat, BOAT_BERTH_DATA& Data )
{
	ToLogService("common", "GetDeadBerthBoat request berth_id={}", sBerthID);
	BYTE byIndex = 0;
	for( BYTE i = 0; i < m_byNumBoat && i < MAX_CHAR_BOAT; i++ )
	{
		if( m_Boat[i] && m_Boat[i]->getAttr( ATTR_BOAT_BERTH ) == sBerthID && m_Boat[i]->getAttr( ATTR_BOAT_ISDEAD ) != 0 )
		{
			if (byIndex >= MAX_CHAR_BOAT)
				break;
			Data.byID[byIndex] = i;
			Data.byState[byIndex] = 0;
			strncpy_s( Data.szName[byIndex], sizeof(Data.szName[byIndex]), m_Boat[i]->GetName(), BOAT_MAXSIZE_BOATNAME - 1 );
			byIndex++;
		}
	}
	byNumBoat = byIndex;
}

BOOL CPlayer::AttachBoat( CCharacter& Boat, bool bNotify )
{
	const DWORD dwBoatDBID = static_cast<DWORD>(Boat.getAttr(ATTR_BOAT_DBID));
	ToLogService("common", "AttachBoat request boat_dbid={} boat_name={} notify={}", dwBoatDBID, Boat.GetName(), bNotify ? 1 : 0);
	if( IsBoatFull() ) return FALSE;
	if( m_byNumBoat >= MAX_CHAR_BOAT ) return FALSE;
	if( GetBoat(dwBoatDBID) ) return FALSE;
	
	Boat.SetPlayer( this );
	m_Boat[m_byNumBoat] = &Boat;
	m_byNumBoat++;

	if( bNotify && m_pMainCha )
	{
		Boat.SetPlayer( this );
		Boat.m_CChaAttr.SetChangeFlag();		
		m_pMainCha->SynAddItemCha( &Boat );
		// m_pMainCha->BoatAdd( Boat );
	}
	return TRUE;
}

CCharacter* CPlayer::DetachBoat( DWORD dwBoatDBID, bool bNotify )
{
	ToLogService("common", "DetachBoat request boat_dbid={} notify={}", dwBoatDBID, bNotify ? 1 : 0);
	BYTE byLiveBoatCount = m_byNumBoat > MAX_CHAR_BOAT ? MAX_CHAR_BOAT : m_byNumBoat;
	for( BYTE i = 0; i < byLiveBoatCount; i++ )
	{
		if( m_Boat[i] && m_Boat[i]->getAttr( ATTR_BOAT_DBID ) == dwBoatDBID )
		{
			CCharacter* pBoat = m_Boat[i];
			if( bNotify && m_pMainCha )
			{
				m_pMainCha->SynDelItemCha( pBoat );
				//m_pMainCha->BoatClear( *m_Boat[i] );
			}

			if (i < byLiveBoatCount - 1)
				memmove(m_Boat + i, m_Boat + i + 1, sizeof(CCharacter*) * (byLiveBoatCount - i - 1));
			m_byNumBoat = byLiveBoatCount - 1;
			m_Boat[m_byNumBoat] = 0;
			pBoat->SetPlayer(nullptr);
			return pBoat;
		}
	}
	return nullptr;
}

BOOL CPlayer::AddBoat( CCharacter& Boat )
{
	ToLogService("common", "AddBoat request boat_dbid={} boat_name={}", Boat.getAttr(ATTR_BOAT_DBID), Boat.GetName());
	return AttachBoat(Boat, true);
}

BOOL CPlayer::ClearBoat( DWORD dwBoatDBID )
{
	ToLogService("common", "ClearBoat request boat_dbid={}", dwBoatDBID);
	CCharacter* pBoat = DetachBoat(dwBoatDBID, true);
	if( pBoat )
	{
		pBoat->Free();
		return TRUE;
	}
	return FALSE;
}

void CPlayer::RefreshBoatAttr(void)
{
	ToLogService("common", "RefreshBoatAttr request boat_count={}", m_byNumBoat);
	CCharacter* pMainCha = GetMainCha();
	if (!pMainCha)
		return;
	for (BYTE i = 0; i < m_byNumBoat && i < MAX_CHAR_BOAT; i++)
	{
		if (m_Boat[i])
			g_luaAPI.Call("Ship_ExAttrCheck", pMainCha, m_Boat[i]);
	}
}

CCharacter* CPlayer::GetBoat( DWORD dwBoatDBID )
{
	ToLogService("common", "GetBoat request boat_dbid={}", dwBoatDBID);
	for( BYTE i = 0; i < m_byNumBoat && i < MAX_CHAR_BOAT; i++ )
	{
		if( m_Boat[i] && m_Boat[i]->getAttr( ATTR_BOAT_DBID ) == dwBoatDBID )
		{
			return m_Boat[i];
		}
	}
	return NULL;
}

BYTE CPlayer::GetBoatIndexByDBID(DWORD dwBoatDBID)
{
	ToLogService("common", "GetBoatIndexByDBID request boat_dbid={}", dwBoatDBID);
	for( BYTE i = 0; i < m_byNumBoat && i < MAX_CHAR_BOAT; i++ )
	{
		if( m_Boat[i] && m_Boat[i]->getAttr( ATTR_BOAT_DBID ) == dwBoatDBID )
		{
			return i;
		}
	}
	return -1;
}

CCharacter* CPlayer::GetLuanchOut()
{
	ToLogService("common", "GetLuanchOut request launch_dbid={}", m_dwLaunchID);
	if( m_dwLaunchID == -1 ) {
		return NULL;
	}

	for( int i = 0; i < m_byNumBoat && i < MAX_CHAR_BOAT; i++ )
	{
		if( m_Boat[i] && m_Boat[i]->getAttr( ATTR_BOAT_DBID ) == m_dwLaunchID )
		{
			return m_Boat[i];
		}
	}
	return NULL;
}

void CPlayer::SetBerth( USHORT sBerthID, USHORT sxPos, USHORT syPos, USHORT sDir )
{
	ToLogService("common", "SetBerth request berth_id={} x={} y={} dir={}", sBerthID, sxPos, syPos, sDir);
	m_sBerthID = sBerthID;
	m_sxPos = sxPos;
	m_syPos = syPos;
	m_sDir = sDir;
}

void CPlayer::GetBerth( USHORT& sBerthID, USHORT& sxPos, USHORT& syPos, USHORT& sDir )
{
	ToLogService("common", "GetBerth request current_berth_id={} x={} y={} dir={}", m_sBerthID, m_sxPos, m_syPos, m_sDir);
	sBerthID = m_sBerthID;
	sxPos = m_sxPos;
	syPos = m_syPos;
	sDir = m_sDir;
}

// 
//
void CPlayer::AddTeamMember(uplayer *pUPlayer)
{
	ToLogService("common", "AddTeamMember request player_ptr={} current_team_count={}", static_cast<const void*>(pUPlayer), _nTeamMemberCnt);
	if (!pUPlayer)
		return;
	//LG("team", "[%s]: [dbid = %d] [gate_addr=%d]\n", GetCtrlCha()->GetLogName(), pUPlayer->m_dwDBChaId, pUPlayer->m_ulGateAddr);
	if(_nTeamMemberCnt>=MAX_TEAM_MEMBER)
	{
		//LG("team", "Team[%d], \n", MAX_TEAM_MEMBER);
		return;
	}
	_Team[_nTeamMemberCnt] = *pUPlayer;
	_nTeamMemberCnt++;
	//LG("team", "  %d\n", _nTeamMemberCnt);
}

// 
void CPlayer::ClearTeamMember()
{
	ToLogService("common", "ClearTeamMember request current_team_count={}", _nTeamMemberCnt);
    _dwTeamLeaderID = 0;
	NoticeTeamLeaderID();

	_nTeamMemberCnt = 0;
}

void CPlayer::LeaveTeam()
{
	ToLogService("common", "LeaveTeam request current_team_count={}", _nTeamMemberCnt);
	ClearTeamMember();
}

void CPlayer::UpdateTeam()
{
	ToLogService("common", "UpdateTeam request current_team_count={}", _nTeamMemberCnt);
}

//  : Player
void CPlayer::NoticeTeamMemberData()
{
	ToLogService("common", "NoticeTeamMemberData request team_count={}", GetTeamMemberCnt());
	int	nTMemberCnt = GetTeamMemberCnt();
	if(nTMemberCnt==0) return;

	CCharacter *pCha = GetCtrlCha();
	if (!pCha || !pCha->GetPlayer())
		return;
	CCharacter *pMainCha = pCha->GetPlayer()->GetMainCha();
	if (!pMainCha)
		return;
	
	
	//LG("team", "[%s][%d]\n", pCha->GetName(), nTMemberCnt);

	//  :      
	auto wpk = net::msg::serializeMcTeamMemberData(
		pMainCha->GetID(),
		static_cast<int64_t>((long)pCha->getAttr(ATTR_HP)),
		static_cast<int64_t>((long)pCha->getAttr(ATTR_MXHP)),
		static_cast<int64_t>((long)pCha->getAttr(ATTR_SP)),
		static_cast<int64_t>((long)pCha->getAttr(ATTR_MXSP)),
		static_cast<int64_t>(pMainCha->getAttr(ATTR_LV))
	);
	pMainCha->WriteLookData(wpk, LOOK_TEAM);

	SENDTOCLIENT2(wpk, nTMemberCnt, _Team);
}

void CPlayer::NoticeTeamLeaderID(void)
{
	ToLogService("common", "NoticeTeamLeaderID request team_count={} leader_id={}", GetTeamMemberCnt(), getTeamLeaderID());
	int	nTMemberCnt = GetTeamMemberCnt();
	if(nTMemberCnt==0) return;

	CCharacter *pCha = GetCtrlCha();
	if (!pCha)
		return;

	//  :  ID  
	auto pk = net::msg::serialize(net::msg::McSynTLeaderIdMessage{pCha->GetID(), getTeamLeaderID()});

	SENDTOCLIENT2(pk, nTMemberCnt, _Team);
	pCha->NotiChgToEyeshot(pk);
	//pCha->ReflectINFof(pCha, pk);

}

// 
CCharacter* CPlayer::GetTeamMemberCha(int nNo)
{
	ToLogService("common", "GetTeamMemberCha request index={}", nNo);
	if (nNo < 0 || nNo >= _nTeamMemberCnt || nNo >= MAX_TEAM_MEMBER)
		return 0;
	CPlayer *pOther = g_pGameApp->GetPlayerByDBID(_Team[nNo].m_dwDBChaId);
	if (!pOther)
		return 0;
	return pOther->GetCtrlCha();
}

CPlayer* CPlayer::GetNextTeamPly(void)
{
	ToLogService("common", "GetNextTeamPly request current_index={} team_count={}", m_sGetTeamPlyCount, GetTeamMemberCnt());
	Short	sMemCnt = (Short)GetTeamMemberCnt();
	if (sMemCnt < 0)
		return 0;
	if (sMemCnt > MAX_TEAM_MEMBER)
		sMemCnt = MAX_TEAM_MEMBER;
	CPlayer	*pCPly;
	while (m_sGetTeamPlyCount < sMemCnt)
	{
		pCPly = g_pGameApp->GetPlayerByDBID(_Team[m_sGetTeamPlyCount++].m_dwDBChaId);
		if (pCPly)
			return pCPly;
	}
	return 0;
}

bool CPlayer::SetChallengeParam(dbc::Char chParamID, dbc::Long lParamVal)
{
	ToLogService("common", "SetChallengeParam request param_id={} value={}", chParamID, lParamVal);
	const int nParamID = static_cast<int>(chParamID);
	const int nParamCount = sizeof(m_lChallengeParam) / sizeof(m_lChallengeParam[0]);
	if (nParamID < 0 || nParamID >= nParamCount)
	{
		ToLogService("errors", LogLevel::Error, "SetChallengeParam rejected invalid index. param_id={} value={}", nParamID, lParamVal);
		return false;
	}
	m_lChallengeParam[nParamID] = lParamVal;

	return true;
}

Long CPlayer::GetChallengeParam(dbc::Char chParamID)
{
	ToLogService("common", "GetChallengeParam request param_id={}", chParamID);
	const int nParamID = static_cast<int>(chParamID);
	const int nParamCount = sizeof(m_lChallengeParam) / sizeof(m_lChallengeParam[0]);
	if (nParamID < 0 || nParamID >= nParamCount)
	{
		ToLogService("errors", LogLevel::Error, "GetChallengeParam rejected invalid index. param_id={}", nParamID);
		return 0;
	}
	return m_lChallengeParam[nParamID];
}

bool CPlayer::HasChallengeObj(void)
{
	ToLogService("common", "HasChallengeObj request challenge_type={}", GetChallengeType());
	return GetChallengeType() != enumFIGHT_NONE ? true : false;
}

void CPlayer::ClearChallengeObj(bool bAll)
{
	ToLogService("common", "ClearChallengeObj request clear_all={} challenge_type={}", bAll ? 1 : 0, GetChallengeType());
	if (!HasChallengeObj())
		return;

	if (bAll)
	{
		Char	chLoop = (Char)GetChallengeParam(0);
		if (chLoop < 0)
			chLoop = 0;
		if (chLoop > MAX_TEAM_MEMBER * 2)
			chLoop = MAX_TEAM_MEMBER * 2;
		CPlayer	*pCPly;
		for (Char i = 0; i < chLoop; i++)
		{
			pCPly = g_pGameApp->IsValidPlayer(GetChallengeParam(i * 2 + 2), GetChallengeParam(i * 2 + 2 + 1));
			if (!pCPly)
				continue;
			pCPly->SetChallengeType(enumFIGHT_NONE);
		}
	}

	SetChallengeType(enumFIGHT_NONE);
}

CCharacter* CPlayer::GetRepairman(void)
{
	return ResolveCharacterRef(_repairmanRef, "GetRepairman");
}

SItemGrid* CPlayer::GetRepairItem(void)
{
	if (!_hasRepairItem)
		return nullptr;

	CCharacter* pCCha = GetCtrlCha();
	if (!pCCha)
	{
		ClearRepairItemRef();
		return nullptr;
	}

	SItemGrid* pItem = nullptr;
	if (m_chRepairPosType == 1)
	{
		if (m_chRepairPosID < enumEQUIP_HEAD || m_chRepairPosID >= enumEQUIP_NUM)
		{
			ClearRepairItemRef();
			return nullptr;
		}
		pItem = &pCCha->m_SChaPart.SLink[m_chRepairPosID];
	}
	else if (m_chRepairPosType == 2)
	{
		if (m_chRepairPosID < 0)
		{
			ClearRepairItemRef();
			return nullptr;
		}
		pItem = pCCha->m_CKitbag.GetGridContByID(m_chRepairPosID);
	}
	else
	{
		ClearRepairItemRef();
		return nullptr;
	}

	if (!pItem || !(m_SRepairItem == *pItem))
	{
		ClearRepairItemRef();
		return nullptr;
	}

	return pItem;
}

bool CPlayer::CheckRepairItem(void)
{
	return GetRepairItem() != nullptr;
}

void CPlayer::SetInRepair(bool bInR)
{
	m_bInRepair = bInR;
	if (!bInR)
		ClearRepairItemRef();
}

// chPosType 1.2
bool CPlayer::SetRepairPosInfo(dbc::Char chPosType, dbc::Char chPosID)
{
	ToLogService("common", "SetRepairPosInfo request pos_type={} pos_id={}", chPosType, chPosID);
	ClearRepairItemRef();

	CCharacter	*pCCha = GetCtrlCha();
	if (!pCCha)
		return false;
	SItemGrid* pRepairItem = nullptr;
	if (chPosType == 1)
	{
		if (chPosID < enumEQUIP_HEAD || chPosID >= enumEQUIP_NUM)
			return false;
		if (!g_IsRealItemID(pCCha->m_SChaPart.SLink[chPosID].sID))
			return false;
		pRepairItem = &pCCha->m_SChaPart.SLink[chPosID];
	}
	else if (chPosType == 2)
	{
		if (chPosID < 0)
			return false;
		pRepairItem = pCCha->m_CKitbag.GetGridContByID(chPosID);
		if (!pRepairItem)
			return false;
	}
	else
	{
		return false;
	}

	m_chRepairPosType = chPosType;
	m_chRepairPosID = chPosID;
	m_SRepairItem = *pRepairItem;
	_hasRepairItem = true;

	return true;
}

bool CPlayer::OpenRepair(CCharacter *pCNpc)
{
	ToLogService("common", "OpenRepair request npc_id={}", pCNpc ? pCNpc->GetID() : 0);
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;
	if (!SetCharacterRef(_repairmanRef, pCNpc, "OpenRepair"))
		return false;
	pCtrlCha->SynBeginItemRepair();
	return true;
}

bool CPlayer::OpenForge(CCharacter *pCNpc)
{
	ToLogService("common", "OpenForge request npc_id={}", pCNpc ? pCNpc->GetID() : 0);
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;
	if (IsInForge())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_PLAYER_CPP_00005));
		return false;
	}
	if (!SetCharacterRef(_forgemanRef, pCNpc, "OpenForge"))
		return false;
	pCtrlCha->SynBeginItemForge();
	pCtrlCha->ForgeAction();
	return true;
}

// Add by lark.li 20080514 begin
bool CPlayer::OpenLottery(CCharacter *pCNpc)
{
	ToLogService("common", "OpenLottery request npc_id={}", pCNpc ? pCNpc->GetID() : 0);
	//SystemNotice("");
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;

	m_pCLotteryman = pCNpc;
	pCtrlCha->SynBeginItemLottery();
	return true;
}
// End

bool CPlayer::OpenUnite(CCharacter *pCNpc)
{
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;
	if (IsInForge())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_PLAYER_CPP_00005));
		return false;
	}
	if (!SetCharacterRef(_forgemanRef, pCNpc, "OpenUnite"))
		return false;
	pCtrlCha->SynBeginItemUnite();
	pCtrlCha->ForgeAction();
	return true;
}

bool CPlayer::OpenMilling(CCharacter *pCNpc)
{
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;
	if (IsInForge())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_PLAYER_CPP_00005));
		return false;
	}
	if (!SetCharacterRef(_forgemanRef, pCNpc, "OpenMilling"))
		return false;
	pCtrlCha->SynBeginItemMilling();
	pCtrlCha->ForgeAction();
	return true;
}

bool CPlayer::OpenFusion(CCharacter *pCNpc)
{
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;
	if (IsInForge())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_PLAYER_CPP_00005));
		return false;
	}
	if (!SetCharacterRef(_forgemanRef, pCNpc, "OpenFusion"))
		return false;
	pCtrlCha->SynBeginItemFusion();
	pCtrlCha->ForgeAction();
	return true;
}

bool CPlayer::OpenUpgrade(CCharacter *pCNpc)
{
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;
	if (IsInForge())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_PLAYER_CPP_00005));
		return false;
	}
	if (!SetCharacterRef(_forgemanRef, pCNpc, "OpenUpgrade"))
		return false;
	pCtrlCha->SynBeginItemUpgrade();
	pCtrlCha->ForgeAction();
	return true;
}

bool CPlayer::OpenEidolonMetempsychosis(CCharacter *pCNpc)
{
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;
	if (IsInForge())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_PLAYER_CPP_00005));
		return false;
	}
	if (!SetCharacterRef(_forgemanRef, pCNpc, "OpenEidolonMetempsychosis"))
		return false;
	pCtrlCha->SynBeginItemEidolonMetempsychosis();
	pCtrlCha->ForgeAction();
	return true;
}

bool CPlayer::OpenEidolonFusion(CCharacter *pCNpc)
{
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;
	if (IsInForge())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_PLAYER_CPP_00005));
		return false;
	}
	if (!SetCharacterRef(_forgemanRef, pCNpc, "OpenEidolonFusion"))
		return false;
	pCtrlCha->SynBeginItemEidolonFusion();
	pCtrlCha->ForgeAction();
	return true;
}

bool CPlayer::OpenPurify(CCharacter *pCNpc)
{
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;
	if (IsInForge())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_PLAYER_CPP_00005));
		return false;
	}
	if (!SetCharacterRef(_forgemanRef, pCNpc, "OpenPurify"))
		return false;
	pCtrlCha->SynBeginItemPurify();
	pCtrlCha->ForgeAction();
	return true;
}

bool CPlayer::OpenFix(CCharacter *pCNpc)
{
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;
	if (IsInForge())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_PLAYER_CPP_00005));
		return false;
	}
	if (!SetCharacterRef(_forgemanRef, pCNpc, "OpenFix"))
		return false;
	pCtrlCha->SynBeginItemFix();
	pCtrlCha->ForgeAction();
	return true;
}

bool CPlayer::OpenEnergy(CCharacter *pCNpc)
{
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;
	if (IsInForge())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_PLAYER_CPP_00005));
		return false;
	}
	if (!SetCharacterRef(_forgemanRef, pCNpc, "OpenEnergy"))
		return false;
	pCtrlCha->SynBeginItemEnergy();
	pCtrlCha->ForgeAction();
	return true;
}

bool CPlayer::OpenGetStone(CCharacter *pCNpc)
{
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;
	if (IsInForge())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_PLAYER_CPP_00005));
		return false;
	}
	if (!SetCharacterRef(_forgemanRef, pCNpc, "OpenGetStone"))
		return false;
	pCtrlCha->SynBeginGetStone();
	pCtrlCha->ForgeAction();
	return true;
}

bool CPlayer::OpenTiger(CCharacter *pCNpc)
{
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha || !pCNpc)
		return false;
	if (IsInForge())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_PLAYER_CPP_00005));
		return false;
	}
	if (!SetCharacterRef(_forgemanRef, pCNpc, "OpenTiger"))
		return false;
	pCtrlCha->SynBeginTiger();
	pCtrlCha->ForgeAction();
	return true;
}

CCharacter* CPlayer::GetForgeman(void)
{
	return ResolveCharacterRef(_forgemanRef, "GetForgeman");
}

void CPlayer::SetInForge(bool bInForge)
{
	m_bInForge = bInForge;
}

void CPlayer::SystemNotice( const char szData[], ... )
{
	// Modify by lark.li 20080801 begin
	char szTemp[250];
	memset(szTemp, 0, sizeof(szTemp));
	va_list list;
	va_start( list, szData );
	if (_vsnprintf_s(szTemp, sizeof(szTemp), _TRUNCATE, szData, list) < 0) szTemp[0] = '\0';
	// End
	va_end( list );

	//  :   +  trailer  
	auto packet = net::msg::serialize(net::msg::McSysInfoMessage{szTemp});
	packet.WriteInt64(GetDBChaId());
	packet.WriteInt64(GetGateAddr());
	packet.WriteInt64(1);

	SENDTOSINGLE(packet, this);
}

bool CPlayer::RefreshMapMask(const char *szMapName, long lPosX, long lPosY)
{
	if (!strcmp(szMapName, m_szMaskMapName))
	{
		if (m_CMapMask.UpdateMapMask((char *)szMapName, lPosX, lPosY, m_lLightSize))
			SetMapMaskChange();
		return true;
	}

	return false;
}

bool CPlayer::AddBank(void)
{
	return game_db.CreatePlyBank(this);
}

bool CPlayer::SaveBank(char chBankNO)
{
	return game_db.SavePlyBank(this, chBankNO);
}

bool CPlayer::SetBankChangeFlag(char chBankNO, bool bChange)
{
	if (GetCurBankNum() == 0)
		return true;

	char	chStart, chEnd;
	if (chBankNO < 0)
	{
		chStart = 0;
		chEnd = GetCurBankNum() - 1;
	}
	else
	{
		if (chBankNO >= GetCurBankNum())
			return false;
		chStart = chEnd = chBankNO;
	}

	CKitbag	*pCBank;
	for (char i = chStart; i <= chEnd; i++)
	{
		pCBank = GetBank(i);
		if (!pCBank)
			continue;
		pCBank->SetChangeFlag(bChange);
	}

	return true;
}


bool CPlayer::SynGuildBank(CKitbag * bag, char chType){
	CCharacter* pMainCha = GetMainCha();
	if (!pMainCha || !bag)
		return false;
	int canSeeBank = (pMainCha->guildPermission & emGldPermViewBank);
	
	//  :     std::variant
	net::msg::McCharacterActionMessage msg{};
	msg.worldId = pMainCha->GetID();
	msg.packetId = pMainCha->m_ulPacketID;
	msg.actionType = net::msg::ActionType::GUILDBANK;
	if (canSeeBank != emGldPermViewBank) {
		CKitbag emptyBag{};
		emptyBag.SetCapacity(0);
		msg.data = pMainCha->BuildKitbagInfo(emptyBag, chType);
	} else {
		msg.data = pMainCha->BuildKitbagInfo(*bag, chType);
	}
	auto WtPk = net::msg::serialize(msg);
	pMainCha->ReflectINFof(pMainCha, WtPk);
	return true;
}

bool CPlayer::SynBank(char chBankNO, char chType)
{
	if (GetCurBankNum() == 0)
		return true;
	CCharacter* pCtrlCha = GetCtrlCha();
	if (!pCtrlCha)
		return false;

	char chStart, chEnd;
	if (chBankNO < 0)
	{
		chStart = 0;
		chEnd = GetCurBankNum() - 1;
	}
	else
	{
		if (chBankNO >= GetCurBankNum())
			return false;
		chStart = chEnd = chBankNO;
	}

	//  :    std::variant
	net::msg::McCharacterActionMessage msg{};
	msg.worldId = pCtrlCha->GetID();
	msg.packetId = pCtrlCha->m_ulPacketID;
	msg.actionType = net::msg::ActionType::BANK;
	msg.data = net::msg::ChaKitbagInfo{};
	//    :     ,
	//      kitbag
	bool firstBank = true;
	for (char i = chStart; i <= chEnd; i++)
	{
		CKitbag* pCBank = GetBank(i);
		if (!pCBank)
			continue;
		if (firstBank) {
			msg.data = pCtrlCha->BuildKitbagInfo(*pCBank, chType);
			firstBank = false;
		} else {
			auto extra = pCtrlCha->BuildKitbagInfo(*pCBank, chType);
			auto& kitbag = std::get<net::msg::ChaKitbagInfo>(msg.data);
			kitbag.items.insert(kitbag.items.end(), extra.items.begin(), extra.items.end());
		}
	}
	auto WtPk = net::msg::serialize(msg);
	pCtrlCha->ReflectINFof(pCtrlCha, WtPk);

	return true;
}

bool CPlayer::BankCanOpen(CCharacter *pCNpc)
{
	CCharacter	*pCCtrlCha = GetCtrlCha();
	if (!pCCtrlCha || !GetMainCha())
		return false;
	if (pCCtrlCha != GetMainCha())
	{
		//pCCtrlCha->SystemNotice("");
		pCCtrlCha->SystemNotice(RES_STRING(GM_PLAYER_CPP_00006));
		return false;
	}
	if (GetBankNpc())
	{
		//pCCtrlCha->SystemNotice("");
		pCCtrlCha->SystemNotice(RES_STRING(GM_PLAYER_CPP_00007));
		return false;
	}
	if (!pCNpc)
	{
		//pCCtrlCha->SystemNotice("NPC");
		pCCtrlCha->SystemNotice(RES_STRING(GM_PLAYER_CPP_00008));
		return false;
	}
	if (pCCtrlCha->HasTradeAction())
	{
		//pCCtrlCha->SystemNotice("");
		pCCtrlCha->SystemNotice(RES_STRING(GM_PLAYER_CPP_00009));
		return false;
	}
	// Npc
	if (!pCCtrlCha->IsRangePoint(pCNpc->GetPos(), defBANK_DISTANCE))
	{
		//pCCtrlCha->SystemNotice("");
		pCCtrlCha->SystemNotice(RES_STRING(GM_PLAYER_CPP_00010));
		return false;
	}
	if (!pCCtrlCha->TradeAction(true))
	{
		//pCCtrlCha->SystemNotice("");
		pCCtrlCha->SystemNotice(RES_STRING(GM_PLAYER_CPP_00011));
		return false;
	}

	return true;
}

bool CPlayer::OpenBank(CCharacter *pCNpc)
{
	if (!BankCanOpen(pCNpc))
		return false;

	CCharacter	*pCCtrlCha = GetCtrlCha();

	if (!SetBankChangeFlag(0))
	{
		pCCtrlCha->TradeAction(false);
		pCCtrlCha->SystemNotice(RES_STRING(GM_PLAYER_CPP_00012));
		return false;
	}
	if (!SynBank(0))
	{
		pCCtrlCha->TradeAction(false);
		pCCtrlCha->SystemNotice(RES_STRING(GM_PLAYER_CPP_00012));
		return false;
	}
	if (!SetCharacterRef(_bankNpcRef, pCNpc, "OpenBank"))
	{
		pCCtrlCha->TradeAction(false);
		pCCtrlCha->SystemNotice(RES_STRING(GM_PLAYER_CPP_00008));
		return false;
	}
	return true;
}

bool CPlayer::GetGuildGold(){
	CCharacter	*pCCtrlCha = GetCtrlCha();
	if (!pCCtrlCha)
		return false;
	int guildID = pCCtrlCha->GetGuildID();
	if (guildID == 0 ){
		return false;
	}
	int canSeeBank = (pCCtrlCha->guildPermission & emGldPermViewBank);
	if (canSeeBank == emGldPermViewBank){
		unsigned long long gold = game_db.GetGuildBankGold(guildID);
		//  :    
		std::string goldText = to_string(gold);
		auto WtPk = net::msg::serialize(net::msg::McUpdateGuildGoldMessage{goldText});
		pCCtrlCha->ReflectINFof(pCCtrlCha, WtPk);
		return true;
	}
	return false;
}

bool CPlayer::OpenGuildBank()
{
	CCharacter	*pCCtrlCha = GetCtrlCha();
	CCharacter	*pMainCha = GetMainCha();
	if (!pCCtrlCha || !pMainCha)
		return false;

	if (!SetBankChangeFlag(0))
	{
		pCCtrlCha->TradeAction(false);
		pCCtrlCha->SystemNotice(RES_STRING(GM_PLAYER_CPP_00012));
		return false;
	}

	if (this->m_lGuildID == 0){
		pCCtrlCha->TradeAction(false);
		pCCtrlCha->SystemNotice("You are not in a guild.");
		return false;
	}
	
	int canOpen = (pMainCha->guildPermission&emGldPermViewBank);
	if (canOpen != emGldPermViewBank){
		pCCtrlCha->TradeAction(false);
		pCCtrlCha->SystemNotice("You do not have permission to view the guild bank.");
		return false;
	}
	CKitbag bag;
	if (!game_db.GetGuildBank(this->m_lGuildID, &bag)){
		pCCtrlCha->TradeAction(false);
		pCCtrlCha->SystemNotice("Unknown Error");
		return false;
	}
	if (!SynGuildBank(&bag,0))
	{
		pCCtrlCha->TradeAction(false);
		pCCtrlCha->SystemNotice(RES_STRING(GM_PLAYER_CPP_00012));
		return false;
	}
	return true;
}

void CPlayer::CloseBank(void)
{
	_bankNpcRef.Clear();
	CCharacter* pMainCha = GetMainCha();
	if (pMainCha)
		pMainCha->TradeAction(false);
}

CCharacter* CPlayer::GetBankNpc(void)
{
	const bool hadBankSession = _bankNpcRef.HasValue();
	CCharacter* npc = ResolveCharacterRef(_bankNpcRef, "GetBankNpc");
	if (!npc && hadBankSession)
	{
		CCharacter* pMainCha = GetMainCha();
		if (pMainCha)
			pMainCha->TradeAction(false);
	}
	return npc;
}

bool CPlayer::SetBankSaveFlag(char chBankNO, bool bChange)
{
	if (GetCurBankNum() == 0)
		return false;

	char	chStart, chEnd;
	if (chBankNO < 0)
	{
		chStart = 0;
		chEnd = GetCurBankNum() - 1;
	}
	else
	{
		if (chBankNO >= GetCurBankNum())
			return false;
		chStart = chEnd = chBankNO;
	}

	for (char i = chStart; i <= chEnd; i++)
		m_bBankChange[i] = bChange;

	return true;
}

bool CPlayer::BankWillSave(char chBankNO)
{
	if (GetCurBankNum() == 0 || chBankNO < 0 || chBankNO >= GetCurBankNum())
		return false;

	return m_bBankChange[chBankNO];
}

bool CPlayer::BankHasItem(USHORT sItemID, USHORT& sCount)
{
	int nCount = 0;
	CItemRecord* pItem = GetItemRecordInfo( sItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "BankHasItem:!ID = %d", sItemID );
		SystemNotice( RES_STRING(GM_PLAYER_CPP_00013), sItemID );
		return FALSE;
	}

	USHORT sNum = m_CBank[0].GetUseGridNum();
	SItemGrid *pGridCont;
	if( !pItem->GetIsPile() )
	{
		for( int i = 0; i < sNum; i++ )
		{
			pGridCont = m_CBank[0].GetGridContByNum( i );
			if( pGridCont )
			{
				if( sItemID == pGridCont->sID )
				{
					nCount++;
					if( nCount >= sCount )
						break;
				}
			}
		}
	}
	else
	{
		for( int i = 0; i < sNum; i++ )
		{
			pGridCont = m_CBank[0].GetGridContByNum( i );
			if( pGridCont )
			{
				if( sItemID == pGridCont->sID )
				{
					nCount += (USHORT)pGridCont->sNum;;
					if( nCount >= sCount )
						break;
				}
			}
		}
	}

	return nCount >= sCount;
}

char* CPlayer::BankDBIDData2String(char *szSStateBuf, int nLen)
{
	if (!szSStateBuf || nLen <= 0) return NULL;

	int offset = 0;
	szSStateBuf[0] = '\0';

	for (char i = 0; i < m_chBankNum; i++)
	{
		const char* fmt = (i < m_chBankNum - 1) ? "%d," : "%d";
		int rc = _snprintf_s(szSStateBuf + offset, nLen - offset, _TRUNCATE, fmt, m_lBankDBID[i]);
		if (rc < 0)
		{
			szSStateBuf[offset] = '\0';
			return NULL;
		}
		offset += rc;
		if (offset >= nLen)
			return NULL;
	}

	return szSStateBuf;
}

bool CPlayer::Strin2BankDBIDData(std::string &strData)
{
	if (!strcmp(strData.c_str(), ""))
		return true;

	std::string strList[MAX_BANK_NUM];
	int nSegNum = Util_ResolveTextLine(strData.c_str(), strList, MAX_BANK_NUM, ',');
	if (nSegNum > MAX_BANK_NUM)
		return false;

	short	sTCount = 0;
	for (int i = 0; i < nSegNum; i++)
	{
		AddBankDBID(Str2Int(strList[i]));
	}

	return true;
}

void CPlayer::CheckChaItemFinalData()
{
	// 
	cChar	*szScript = "check_item_final_data";
	CCharacter	*pCMainCha = GetMainCha();
	if (!pCMainCha)
		return;
	for (int i = 0; i < enumEQUIP_NUM; i++)
	{
		if (g_IsRealItemID(pCMainCha->m_SChaPart.SLink[i].sID))
		{
			pCMainCha->m_SChaPart.SLink[i].InitAttr();
			g_luaAPI.Call(szScript, &pCMainCha->m_SChaPart.SLink[i]);
		}
	}

	//
	SItemGrid	*pGridCont;
	Short	sUseNum = pCMainCha->m_CKitbag.GetUseGridNum();
	for (int i = 0; i < sUseNum; i++)
	{
		pGridCont = pCMainCha->m_CKitbag.GetGridContByNum(i);
		if (!pGridCont)
			continue;
		pGridCont->InitAttr();
		g_luaAPI.Call(szScript, pGridCont);
	}

	//
	for (int j = 0; j < MAX_BANK_NUM; j++)
	{
		sUseNum = m_CBank[j].GetUseGridNum();
		for (int i = 0; i < sUseNum; i++)
		{
			pGridCont = m_CBank[j].GetGridContByNum(i);
			if (!pGridCont)
				continue;
			pGridCont->InitAttr();
			g_luaAPI.Call(szScript, pGridCont);
		}
	}

	// 
	//for (int i = 0; i < m_byNumBoat; i++)
	//{
	//	if (m_Boat[i])
	//	{
	//		pGridCont = m_Boat[i]->m_CKitbag.GetGridContByNum(i);
	//		if (!pGridCont)
	//			continue;
	//		pGridCont->InitAttr();
	//		g_CParser.DoString(szScript, enumSCRIPT_RETURN_NONE, 0, enumSCRIPT_PARAM_LIGHTUSERDATA, 1, pGridCont, DOSTRING_PARAM_END);
	//	}
	//}
}

bool CPlayer::String2BankData(char chBankNO, std::string &strData)
{
	if (::String2KitbagData(GetBank(chBankNO), strData))
	{
		if (m_pMainCha)
			m_pMainCha->CheckBagItemValid(GetBank(chBankNO));
		return true;
	}

	return false;
}

void CPlayer::Run(DWORD dwCurTime)
{
	if (HasChallengeObj())
		if (m_timerChallenge.IsOK(dwCurTime))
		{
			//SystemNotice("!");
			SystemNotice(RES_STRING(GM_PLAYER_CPP_00014));
			ClearChallengeObj(false);
		}
}
