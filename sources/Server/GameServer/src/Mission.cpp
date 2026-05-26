// Mission.cpp Created by knight-gongjian 2004.12.13.
//---------------------------------------------------------
#include "stdafx.h"   //add by alfred.shi 20080312



#include "Mission.h"
#include "Character.h"
#include "Script.h"
#include "RoleCommon.h"
#include "GameAppNet.h"
#include "Player.h"
#include "lua_gamectrl.h"
#include "CommandMessages.h"
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>

//---------------------------------------------------------
namespace mission
{
	namespace
	{
		const DWORD TRIGGER_PROC_CHAR_BORN_ID = 88888;
		const int LUA_ARG_UNUSED = 0;

		BOOL ReadIntToken(char*& pszBuf, int& nValue)
		{
			if(!pszBuf)
				return FALSE;

			char* pszStart = pszBuf;
			while(*pszStart && isspace(static_cast<unsigned char>(*pszStart)))
				pszStart++;

			char* pszEnd = NULL;
			errno = 0;
			long lValue = strtol(pszStart, &pszEnd, 10);
			if(pszEnd == pszStart || errno == ERANGE)
				return FALSE;

			while(*pszEnd && isspace(static_cast<unsigned char>(*pszEnd)))
				pszEnd++;
			if(*pszEnd != ',' && *pszEnd != '\0')
				return FALSE;

			nValue = static_cast<int>(lValue);
			pszBuf = (*pszEnd == ',') ? pszEnd + 1 : pszEnd;
			return TRUE;
		}

		BOOL ReadUnsignedToken(char*& pszBuf, unsigned long& ulValue)
		{
			if(!pszBuf)
				return FALSE;

			char* pszStart = pszBuf;
			while(*pszStart && isspace(static_cast<unsigned char>(*pszStart)))
				pszStart++;
			if(*pszStart == '-')
				return FALSE;

			char* pszEnd = NULL;
			errno = 0;
			ulValue = strtoul(pszStart, &pszEnd, 10);
			if(pszEnd == pszStart || errno == ERANGE)
				return FALSE;

			while(*pszEnd && isspace(static_cast<unsigned char>(*pszEnd)))
				pszEnd++;
			if(*pszEnd != ',' && *pszEnd != '\0')
				return FALSE;

			pszBuf = (*pszEnd == ',') ? pszEnd + 1 : pszEnd;
			return TRUE;
		}

		BOOL ReadByteToken(char*& pszBuf, BYTE& byValue)
		{
			unsigned long ulValue = 0;
			if(!ReadUnsignedToken(pszBuf, ulValue) || ulValue > UCHAR_MAX)
				return FALSE;

			byValue = static_cast<BYTE>(ulValue);
			return TRUE;
		}

		BOOL ReadWordToken(char*& pszBuf, WORD& wValue)
		{
			unsigned long ulValue = 0;
			if(!ReadUnsignedToken(pszBuf, ulValue) || ulValue > USHRT_MAX)
				return FALSE;

			wValue = static_cast<WORD>(ulValue);
			return TRUE;
		}

		BOOL ReadDwordToken(char*& pszBuf, DWORD& dwValue)
		{
			unsigned long ulValue = 0;
			if(!ReadUnsignedToken(pszBuf, ulValue) || ulValue > static_cast<unsigned long>(DWORD(-1)))
				return FALSE;

			dwValue = static_cast<DWORD>(ulValue);
			return TRUE;
		}

		BOOL IsValidRandDataCount(BYTE byNumData)
		{
			return byNumData <= ROLE_MAXNUM_RAND_DATA;
		}

		template <typename... Args>
		BOOL CallLuaDwordResult(const char* pszFunction, DWORD& dwResult, Args... args)
		{
			auto result = g_luaAPI.CallR<int>(pszFunction, args...);
			if(!result)
				return FALSE;

			dwResult = static_cast<DWORD>(*result);
			return TRUE;
		}

		void FreeFollowNpc(mission::MISSION_DATA& Data)
		{
			if(Data.pData && Data.wParam1 > 0)
			{
				Data.pData->Free();
				Data.pData = NULL;
				Data.wParam1 = 0;
			}
		}
	}

	//#define ROLE_DEBUG_INFO

	CCharMission::CCharMission()
	{
	}

	CCharMission::~CCharMission()
	{

	}

	void CCharMission::Initially()
	{
		m_byNumTrigger = 0;
		m_byNumMission = 0;
		memset( m_Trigger, 0, sizeof(TRIGGER_DATA)*ROLE_MAXNUM_CHARTRIGGER );
		memset( m_Mission, 0, sizeof(MISSION_INFO)*ROLE_MAXNUM_MISSION );
		m_RoleRecord.Clear();

		memset( m_MissionState, 0, sizeof(MISSION_STATE)*ROLE_MAXNUM_INSIDE_NPCCOUNT );
		m_byStateIndex = 0;
		m_byNumState = 0;
		m_byNumGotoMap = 0;

		memset( m_MissionCount, 0, sizeof(RAND_MISSION_COUNT)*ROLE_MAXNUM_MISSIONCOUNT );
		m_byNumMisCount = 0;

		// 
		m_byOnline = 1;
	}

	void CCharMission::Finally()
	{
	}

	BOOL CCharMission::MisInit( char* pszBuf )
	{
		int nEdition(-1);
		char* pTemp = pszBuf;
		if(!ReadIntToken(pTemp, nEdition))
			return FALSE;
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nCCharMission:Init: Misinfo edition code = {}", nEdition );
#endif

		if( nEdition != ROLE_MIS_MISINFO_EDITION )
		{
#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "\nCCharMission:Init: Convert to new misinfo edition! editon code = {}", nEdition );
#endif
			return ConvertMissionInfo( pTemp, nEdition );
		}

		unsigned long ulNumMission = 0;
		if(!ReadUnsignedToken(pTemp, ulNumMission) || ulNumMission > ROLE_MAXNUM_MISSION)
			return FALSE;

		MISSION_INFO Mission[ROLE_MAXNUM_MISSION];
		memset( Mission, 0, sizeof(Mission) );
		BYTE byNumMission = static_cast<BYTE>(ulNumMission);
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "CCharMission:Init: m_byNumMission = {}", byNumMission );
#endif
		for( int i = 0; i < byNumMission; i++ )
		{
			WORD wRoleID = 0, wItem = 0, wParam1 = 0, wParam2 = 0;
			BYTE byState = 0, byMisType = 0, byType = 0, byLevel = 0, byNumData = 0;
			DWORD dwExp = 0, dwMoney = 0;
			if(!ReadWordToken(pTemp, wRoleID) ||
				!ReadByteToken(pTemp, byState) ||
				!ReadByteToken(pTemp, byMisType) ||
				!ReadByteToken(pTemp, byType) ||
				!ReadByteToken(pTemp, byLevel) ||
				!ReadWordToken(pTemp, wItem) ||
				!ReadWordToken(pTemp, wParam1) ||
				!ReadWordToken(pTemp, wParam2) ||
				!ReadDwordToken(pTemp, dwExp) ||
				!ReadDwordToken(pTemp, dwMoney) ||
				!ReadByteToken(pTemp, byNumData) ||
				!IsValidRandDataCount(byNumData))
			{
				return FALSE;
			}

			Mission[i].wRoleID = wRoleID;
			Mission[i].byState = byState;
			Mission[i].byMisType = byMisType;
			Mission[i].byType = byType;
			Mission[i].byLevel = byLevel;
			Mission[i].wItem = wItem;
			Mission[i].wParam1 = wParam1;
			Mission[i].wParam2 = wParam2;
			Mission[i].dwExp = dwExp;
			Mission[i].dwMoney = dwMoney;
			Mission[i].byNumData = byNumData;
#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "\nRole:ID[{}],State[{}], MisType[{}], Type[{}], Level[{}], Item[{}], Param[{}], Param[{}], Exp[{}], Money[{}], NumData[{}]",
				Mission[i].wRoleID, Mission[i].byState, Mission[i].byMisType, Mission[i].byType, Mission[i].byLevel, Mission[i].wItem, 
				Mission[i].wParam1, Mission[i].wParam2, Mission[i].dwExp, Mission[i].dwMoney, Mission[i].byNumData );
#endif

			// 
			for( int j = 0; j < ROLE_MAXNUM_RAND_DATA; j++ )
			{
				if(!ReadWordToken(pTemp, Mission[i].RandData[j].wParam1) ||
					!ReadWordToken(pTemp, Mission[i].RandData[j].wParam2) ||
					!ReadWordToken(pTemp, Mission[i].RandData[j].wParam3) ||
					!ReadWordToken(pTemp, Mission[i].RandData[j].wParam4) ||
					!ReadWordToken(pTemp, Mission[i].RandData[j].wParam5) ||
					!ReadWordToken(pTemp, Mission[i].RandData[j].wParam6))
				{
					return FALSE;
				}

#ifdef ROLE_DEBUG_INFO
				ToLogService("common", "\n[RandData{}] {} {} {} {} {} {}", j,
					Mission[i].RandData[j].wParam1, 
					Mission[i].RandData[j].wParam2,
					Mission[i].RandData[j].wParam3,
					Mission[i].RandData[j].wParam4,
					Mission[i].RandData[j].wParam5,
					Mission[i].RandData[j].wParam6 );
#endif
			}

#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "" );
#endif

			// 
			for( int j = 0; j < ROLE_MAXNUM_FLAGSIZE; j++ )
			{
				BYTE byFlag = 0;
				if(!ReadByteToken(pTemp, byFlag))
					return FALSE;

				Mission[i].RoleInfo.szFlag[j] = static_cast<char>(byFlag);
#ifdef ROLE_DEBUG_INFO
				ToLogService("common", "{} ", Mission[i].RoleInfo.szFlag[j] );
#endif
			}
		}

#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "" );
#endif
		memcpy( m_Mission, Mission, sizeof(Mission) );
		m_byNumMission = byNumMission;
		return TRUE;
	}

	BOOL CCharMission::MisGetData( char* pszBuf, DWORD dwSize )
	{
		if (_snprintf_s(pszBuf, dwSize, _TRUNCATE, "%d,", ROLE_MIS_MISINFO_EDITION) < 0) return FALSE;
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nCCharMission:GetData: MisInfo edition code = {}", ROLE_MIS_TRIGGER_EDITION );
#endif

		{
			const size_t usedLen = strnlen_s(pszBuf, dwSize);
			if (usedLen >= dwSize ||
				_snprintf_s(pszBuf + usedLen, dwSize - usedLen, _TRUNCATE, "%d,", m_byNumMission) < 0)
			{
				if (usedLen < dwSize) pszBuf[usedLen] = '\0';
				return FALSE;
			}
		}
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nCCharMission:GetData: m_byNumMission = {}\nMission start!", m_byNumMission );
#endif
		for( int i = 0; i < m_byNumMission; i++ )
		{
			{
				const size_t usedLen = strnlen_s(pszBuf, dwSize);
				if (usedLen >= dwSize ||
					_snprintf_s(pszBuf + usedLen, dwSize - usedLen, _TRUNCATE, "%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,",
						m_Mission[i].wRoleID,
						m_Mission[i].byState,
						m_Mission[i].byMisType,
						m_Mission[i].byType,
						m_Mission[i].byLevel,
						m_Mission[i].wItem,
						m_Mission[i].wParam1,
						m_Mission[i].wParam2,
						m_Mission[i].dwExp,
						m_Mission[i].dwMoney,
						m_Mission[i].byNumData) < 0)
				{
					if (usedLen < dwSize) pszBuf[usedLen] = '\0';
					return FALSE;
				}
			}
#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "\nRole:ID[{}],State[{}], MisType[{}], Type[{}], Level[{}], Item[{}], Param[{}], Param[{}], Exp[{}], Money[{}], NumData[{}]",
				m_Mission[i].wRoleID, m_Mission[i].byState, m_Mission[i].byMisType, m_Mission[i].byType, m_Mission[i].byLevel, m_Mission[i].wItem,
				m_Mission[i].wParam1, m_Mission[i].wParam2, m_Mission[i].dwExp, m_Mission[i].dwMoney,	m_Mission[i].byNumData );
#endif

			//
			for( int j = 0; j < ROLE_MAXNUM_RAND_DATA; j++ )
			{
				{
					const size_t usedLen = strnlen_s(pszBuf, dwSize);
					if (usedLen >= dwSize ||
						_snprintf_s(pszBuf + usedLen, dwSize - usedLen, _TRUNCATE, "%d,%d,%d,%d,%d,%d,",
							m_Mission[i].RandData[j].wParam1,
							m_Mission[i].RandData[j].wParam2,
							m_Mission[i].RandData[j].wParam3,
							m_Mission[i].RandData[j].wParam4,
							m_Mission[i].RandData[j].wParam5,
							m_Mission[i].RandData[j].wParam6) < 0)
					{
						if (usedLen < dwSize) pszBuf[usedLen] = '\0';
						return FALSE;
					}
				}
#ifdef ROLE_DEBUG_INFO
				ToLogService("common", "\n[RandData{}] {} {} {} {} {} {}", j,
					m_Mission[i].RandData[j].wParam1,
					m_Mission[i].RandData[j].wParam2,
					m_Mission[i].RandData[j].wParam3,
					m_Mission[i].RandData[j].wParam4,
					m_Mission[i].RandData[j].wParam5,
					m_Mission[i].RandData[j].wParam6 );
#endif
			}
#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "" );
#endif
			for( int j = 0; j < ROLE_MAXNUM_FLAGSIZE; j++ )
			{
				{
					const size_t usedLen = strnlen_s(pszBuf, dwSize);
					if (usedLen >= dwSize ||
						_snprintf_s(pszBuf + usedLen, dwSize - usedLen, _TRUNCATE, "%d,", m_Mission[i].RoleInfo.szFlag[j]) < 0)
					{
						if (usedLen < dwSize) pszBuf[usedLen] = '\0';
						return FALSE;
					}
				}
#ifdef ROLE_DEBUG_INFO
				ToLogService("common", "{} ", m_Mission[i].RoleInfo.szFlag[j] );
#endif
			}
		}

//#ifdef ROLE_DEBUG_INFO
//#endif
//		for( int i = 0; i < ROLE_MAXNUM_RECORDSIZE; i++ )
//		{
//#ifdef ROLE_DEBUG_INFO
//#endif
//		}
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "" );
#endif
		const size_t finalLen = strnlen_s(pszBuf, dwSize);
		if( finalLen >= dwSize )
			return FALSE;

		pszBuf[finalLen] = '\0';

		return TRUE;
	}

	BOOL CCharMission::MisInitRecord( char* pszBuf )
	{
		int nEdition(-1);
		char* pTemp = pszBuf;
		if(!ReadIntToken(pTemp, nEdition))
			return FALSE;
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nCCharMission:MisInitRecord: Misinfo record edition code = {}", nEdition );
#endif

		if( nEdition != ROLE_MIS_RECORD_EDITION )
		{
#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "\nCCharMission:Init: Convert to new misinfo record edition! editon code = {}", nEdition );
#endif
			return ConvertMissionRecord( pTemp, nEdition );
		}

#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nRecord start!" );
#endif
		ROLE_RECORDINFO RoleRecord;
		RoleRecord.Clear();
		for( int i = 0; i < ROLE_MAXNUM_RECORDSIZE; i++ )
		{
			BYTE byID = 0;
			if(!ReadByteToken(pTemp, byID))
				return FALSE;

			RoleRecord.szID[i] = static_cast<char>(byID);
#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "{} ", RoleRecord.szID[i] );
#endif
		}
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "" );
#endif
		m_RoleRecord = RoleRecord;
		return TRUE;
	}

	BOOL CCharMission::MisGetRecord( char* pszBuf, DWORD dwSize )
	{
		if (_snprintf_s(pszBuf, dwSize, _TRUNCATE, "%d,", ROLE_MIS_RECORD_EDITION) < 0) return FALSE;
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nCCharMission:MisGetRecord: MisInfo record edition code = {}", ROLE_MIS_RECORD_EDITION );
#endif

#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nRecord start!" );
#endif
		for( int i = 0; i < ROLE_MAXNUM_RECORDSIZE; i++ )
		{
			{
				const size_t usedLen = strnlen_s(pszBuf, dwSize);
				if (usedLen >= dwSize ||
					_snprintf_s(pszBuf + usedLen, dwSize - usedLen, _TRUNCATE, "%d,", m_RoleRecord.szID[i]) < 0)
				{
					if (usedLen < dwSize) pszBuf[usedLen] = '\0';
					return FALSE;
				}
			}
#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "{} ", m_RoleRecord.szID[i] );
#endif
		}
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "" );
#endif
		const size_t finalLen = strnlen_s(pszBuf, dwSize);
		if( finalLen >= dwSize )
			return FALSE;

		pszBuf[finalLen] = '\0';

		return TRUE;
	}

	BOOL CCharMission::MisInitTrigger( char* pszBuf )
	{
		int nEdition(-1);

		char* pTemp = pszBuf;
		if(!ReadIntToken(pTemp, nEdition))
			return FALSE;
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nCCharMission:InitTrigger: Trigger edition code = {}", nEdition );
#endif

		if( nEdition != ROLE_MIS_TRIGGER_EDITION )
		{
#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "\nCCharMission:InitTrigger: Convert to new trigger edition! editon code = {}", nEdition );
#endif
			return ConvertTriggerInfo( pTemp, nEdition );
		}

		unsigned long ulNumTrigger = 0;
		if(!ReadUnsignedToken(pTemp, ulNumTrigger) || ulNumTrigger > ROLE_MAXNUM_CHARTRIGGER)
			return FALSE;

		TRIGGER_DATA Trigger[ROLE_MAXNUM_CHARTRIGGER];
		memset( Trigger, 0, sizeof(Trigger) );
		BYTE byNumTrigger = static_cast<BYTE>(ulNumTrigger);
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nCCharMission:InitTrigger: m_byNumTrigger = {}", byNumTrigger );
#endif

		for( int i = 0; i < byNumTrigger; i++ )
		{			
			if(!ReadWordToken(pTemp, Trigger[i].wTriggerID) ||
				!ReadWordToken(pTemp, Trigger[i].wMissionID) ||
				!ReadByteToken(pTemp, Trigger[i].byType) ||
				!ReadWordToken(pTemp, Trigger[i].wParam1) ||
				!ReadWordToken(pTemp, Trigger[i].wParam2) ||
				!ReadWordToken(pTemp, Trigger[i].wParam3) ||
				!ReadWordToken(pTemp, Trigger[i].wParam4) ||
				!ReadWordToken(pTemp, Trigger[i].wParam5) ||
				!ReadWordToken(pTemp, Trigger[i].wParam6))
			{
				return FALSE;
			}

#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "\nTriggerID[{}], MisID[{}], Type[{}], p1[{}], p2[{}], p3[{}], p4[{}], p5[{}], p6[{}]", 
				Trigger[i].wTriggerID, Trigger[i].wMissionID, Trigger[i].byType, 
				Trigger[i].wParam1, Trigger[i].wParam2, Trigger[i].wParam3, Trigger[i].wParam4,
				Trigger[i].wParam5, Trigger[i].wParam6 );
#endif
		}
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "" );
#endif
		m_byNumGotoMap = 0;
		for( int t = 0; t < byNumTrigger; t++ )
		{
			if( Trigger[t].byType == mission::TE_GOTO_MAP )
			{
				m_byNumGotoMap++;
			}
		}
		memcpy( m_Trigger, Trigger, sizeof(Trigger) );
		m_byNumTrigger = byNumTrigger;
		return TRUE;		
	}

	BOOL CCharMission::MisGetTrigger( char* pszBuf, DWORD dwSize )
	{
		if (_snprintf_s(pszBuf, dwSize, _TRUNCATE, "%d,", ROLE_MIS_TRIGGER_EDITION) < 0) return FALSE;
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nCCharMission:GetTrigger: Trigger edition code = {}", ROLE_MIS_TRIGGER_EDITION );
#endif

		{
			const size_t usedLen = strnlen_s(pszBuf, dwSize);
			if (usedLen >= dwSize ||
				_snprintf_s(pszBuf + usedLen, dwSize - usedLen, _TRUNCATE, "%d,", m_byNumTrigger) < 0)
			{
				if (usedLen < dwSize) pszBuf[usedLen] = '\0';
				return FALSE;
			}
		}
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nCCharMission:GetTrigger: m_byNumTrigger = {}", m_byNumTrigger );
#endif
		for( int i = 0; i < m_byNumTrigger; i++ )
		{
			{
				const size_t usedLen = strnlen_s(pszBuf, dwSize);
				if (usedLen >= dwSize ||
					_snprintf_s(pszBuf + usedLen, dwSize - usedLen, _TRUNCATE, "%d,%d,%d,%d,%d,%d,%d,%d,%d,", m_Trigger[i].wTriggerID,
						m_Trigger[i].wMissionID, m_Trigger[i].byType, m_Trigger[i].wParam1, m_Trigger[i].wParam2,
						m_Trigger[i].wParam3, m_Trigger[i].wParam4, m_Trigger[i].wParam5, m_Trigger[i].wParam6) < 0)
				{
					if (usedLen < dwSize) pszBuf[usedLen] = '\0';
					return FALSE;
				}
			}
#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "\nTriggerID[{}], MisID[{}], Type[{}], p1[{}], p2[{}], p3[{}], p4[{}], p5[{}], p6[{}]", 
				m_Trigger[i].wTriggerID, m_Trigger[i].wMissionID, m_Trigger[i].byType, 
				m_Trigger[i].wParam1, m_Trigger[i].wParam2, m_Trigger[i].wParam3, m_Trigger[i].wParam4,
				m_Trigger[i].wParam5, m_Trigger[i].wParam6 );
#endif
		}
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "" );
#endif
		const size_t finalLen = strnlen_s(pszBuf, dwSize);
		if( finalLen >= dwSize )
			return FALSE;

		pszBuf[finalLen] = '\0';
		return TRUE;
		
	}

	BOOL CCharMission::MisInitMissionCount( char* pszBuf )
	{
		// 
		//if( m_byOnline == 0 )
		//	return TRUE;

		int nEdition(-1);
		char* pTemp = pszBuf;
		if(!ReadIntToken(pTemp, nEdition))
			return FALSE;
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nCCharMission:InitMissionCount: MisCount edition code = {}", nEdition );
#endif

		if( nEdition != ROLE_MIS_MISCOUNT_EDITION )
		{
#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "\nCCharMission:InitMissionCount: Convert to new miscount edition! editon code = {}", nEdition );
#endif
			return ConvertMisCountInfo( pTemp, nEdition );
		}

		unsigned long ulNumMisCount = 0;
		if(!ReadUnsignedToken(pTemp, ulNumMisCount) || ulNumMisCount > ROLE_MAXNUM_MISSIONCOUNT)
			return FALSE;

		RAND_MISSION_COUNT MissionCount[ROLE_MAXNUM_MISSIONCOUNT];
		memset( MissionCount, 0, sizeof(MissionCount) );
		BYTE byNumMisCount = static_cast<BYTE>(ulNumMisCount);
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nCCharMission:InitMissionCount: m_byNumMisCount = {}", byNumMisCount );
#endif

		for( int i = 0; i < byNumMisCount; i++ )
		{
			if(!ReadWordToken(pTemp, MissionCount[i].wRoleID) ||
				!ReadWordToken(pTemp, MissionCount[i].wCount) ||
				!ReadWordToken(pTemp, MissionCount[i].wNum))
			{
				return FALSE;
			}

#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "\nCCharMission:InitMissionCount: wRoleID[{}], wCount[{}], wNum[{}]", MissionCount[i].wRoleID, 
				MissionCount[i].wCount, MissionCount[i].wNum );
#endif
		}

#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "" );
#endif
		memcpy( m_MissionCount, MissionCount, sizeof(MissionCount) );
		m_byNumMisCount = byNumMisCount;
		return TRUE;		
	}

	BOOL CCharMission::MisGetMissionCount( char* pszBuf, DWORD dwSize )
	{
		//
		//if( m_byOnline == 0 )
		//	return TRUE;

		if (_snprintf_s(pszBuf, dwSize, _TRUNCATE, "%d,", ROLE_MIS_MISCOUNT_EDITION) < 0) return FALSE;
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nCCharMission:GetMissionCount: MisCount edition code = {}", ROLE_MIS_TRIGGER_EDITION );
#endif

		{
			const size_t usedLen = strnlen_s(pszBuf, dwSize);
			if (usedLen >= dwSize ||
				_snprintf_s(pszBuf + usedLen, dwSize - usedLen, _TRUNCATE, "%d,", m_byNumMisCount) < 0)
			{
				if (usedLen < dwSize) pszBuf[usedLen] = '\0';
				return FALSE;
			}
		}
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "\nCCharMission:GetMissionCount: m_byNumMisCount = {}", m_byNumMisCount );
#endif
		for( int i = 0; i < m_byNumMisCount; i++ )
		{
			{
				const size_t usedLen = strnlen_s(pszBuf, dwSize);
				if (usedLen >= dwSize ||
					_snprintf_s(pszBuf + usedLen, dwSize - usedLen, _TRUNCATE, "%d,%d,%d,", m_MissionCount[i].wRoleID, m_MissionCount[i].wCount,
						m_MissionCount[i].wNum) < 0)
				{
					if (usedLen < dwSize) pszBuf[usedLen] = '\0';
					return FALSE;
				}
			}
#ifdef ROLE_DEBUG_INFO
			ToLogService("common", "\nCCharMission:GetMissionCount: wRoleID[{}], wCount[{}], wNum[{}]", m_MissionCount[i].wRoleID, 
				m_MissionCount[i].wCount, m_MissionCount[i].wNum );
#endif
		}
#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "" );
#endif
		const size_t finalLen = strnlen_s(pszBuf, dwSize);
		if( finalLen >= dwSize )
			return FALSE;

		pszBuf[finalLen] = '\0';
		return TRUE;		
	}

	BOOL CCharMission::ConvertMissionRecord( const char* pszBuf, int nEdition )
	{
		ToLogService("errors", LogLevel::Error, "unsupported mission record edition: {}", nEdition);
		return FALSE;
	}

	BOOL CCharMission::ConvertMissionInfo( const char* pszBuf, int nEdition )
	{
		ToLogService("errors", LogLevel::Error, "unsupported mission info edition: {}", nEdition);
		return FALSE;
	}

	BOOL CCharMission::ConvertTriggerInfo( const char* pszBuf, int nEdition )
	{
		ToLogService("errors", LogLevel::Error, "unsupported mission trigger edition: {}", nEdition);
		return FALSE;
	}

	BOOL CCharMission::ConvertMisCountInfo( const char* pszBuf, int nEdition )
	{
		ToLogService("errors", LogLevel::Error, "unsupported mission count edition: {}", nEdition);
		return FALSE;
	}

	void CCharMission::MisClear()
	{
		m_byNumTrigger = 0;
		memset( m_Trigger, 0, sizeof(TRIGGER_DATA)*ROLE_MAXNUM_CHARTRIGGER );

		// 
		MISSION_INFO Info[ROLE_MAXNUM_MISSION];
		memset( Info, 0, sizeof(MISSION_INFO)*ROLE_MAXNUM_MISSION);
		memcpy( Info, m_Mission, sizeof(MISSION_INFO)*m_byNumMission ); 
		BYTE byNumMission = m_byNumMission;
		for( int n = 0; n < byNumMission; n++ )
		{
			MisCancelRole( Info[n].wRoleID );
		}

		// m_byNumMission = 0;
		// memset( m_Mission, 0, sizeof(MISSION_INFO)*ROLE_MAXNUM_MISSION );
		m_RoleRecord.Clear();

		memset( m_MissionState, 0, sizeof(MISSION_STATE)*ROLE_MAXNUM_INSIDE_NPCCOUNT );
		m_byStateIndex = 0;
		m_byNumState = 0;
		m_byNumGotoMap = 0;

		memset( m_MissionCount, 0, sizeof(RAND_MISSION_COUNT)*ROLE_MAXNUM_MISSIONCOUNT );
		m_byNumMisCount = 0;

		// 
		m_byOnline = 1;
	}

	void CCharMission::KillWare( USHORT sWareID )
	{
		for( int i = 0; i < m_byNumTrigger; i++ )
		{
			if( m_Trigger[i].byType == TE_KILL )
			{
				// ID
				if( sWareID == m_Trigger[i].wParam1 )
				{
					DWORD dwResult = 0;
					if(!CallLuaDwordResult("TriggerProc", dwResult,
						static_cast<CCharacter*>(m_pRoleChar),
						static_cast<int>(m_Trigger[i].wTriggerID),
						static_cast<int>(m_Trigger[i].wParam1),
						static_cast<int>(m_Trigger[i].wParam2),
						static_cast<int>(m_Trigger[i].wParam3),
						static_cast<int>(m_Trigger[i].wParam2)))
					{
						m_pRoleChar->SystemNotice( "CCharMission::KillWare:[TriggerProc]" );
						return;
					}
					if( dwResult == LUA_TRUE )
					{
						//   
						if( m_Trigger[i].wParam4 < m_Trigger[i].wParam2 )
							m_Trigger[i].wParam4++;
						else
							m_Trigger[i].wParam4 = m_Trigger[i].wParam2;
						//  :  
						auto packet = net::msg::serialize(net::msg::McTriggerActionMessage{
							m_Trigger[i].byType, m_Trigger[i].wParam1, m_Trigger[i].wParam2, m_Trigger[i].wParam4
						});
						m_pRoleChar->ReflectINFof( m_pRoleChar, packet );

						// 
						if( m_Trigger[i].wParam4 >= m_Trigger[i].wParam2 )
						{
#ifdef ROLE_DEBUG_INFO
							ToLogService("common", "KillWare Complete!, ID={}, p1={}, p2={}, p3={}, p4={}", m_Trigger[i].wTriggerID, 
								m_Trigger[i].wParam1, m_Trigger[i].wParam2, m_Trigger[i].wParam3, m_Trigger[i].wParam4 );
#endif
							ClearTrigger( i );
						}
					}
					else
					{
						//m_pRoleChar->SystemNotice( "CCharMission::KillWare:[TriggerProc]" );
						//m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00001) );
					}

					return;
				}
			}
		}
	}

	BOOL CCharMission::MisGetItemCount( WORD wRoleID, USHORT sItemID, USHORT& sCount )
	{
		for( int i = 0; i < m_byNumTrigger; i++ )
		{
			if( m_Trigger[i].wMissionID == wRoleID && m_Trigger[i].byType == TE_GET_ITEM )
			{
				// ID
				if( sItemID == m_Trigger[i].wParam1 )
				{
					sCount = m_Trigger[i].wParam4;
					return TRUE;
				}
			}
		}
		return FALSE;
	}

	void CCharMission::MisRefreshItemCount( USHORT sItemID )
	{
		USHORT sCount = 0;
		USHORT sNum = m_pRoleChar->m_CKitbag.GetUseGridNum();
		SItemGrid *pGridCont;
		for( int i = 0; i < sNum; i++ )
		{
			pGridCont = m_pRoleChar->m_CKitbag.GetGridContByNum( i );
			if( pGridCont )
			{
				if( sItemID == pGridCont->sID )
				{
					sCount += (USHORT)pGridCont->sNum;
				}
			}
		}

		for( int i = 0; i < m_byNumTrigger; i++ )
		{
			if( m_Trigger[i].byType == TE_GET_ITEM )
			{
				// ID
				if( sItemID == m_Trigger[i].wParam1 )
				{
					if( sCount >= m_Trigger[i].wParam2 )
					{
						m_Trigger[i].wParam4 = m_Trigger[i].wParam2;
					}
					else
					{
						m_Trigger[i].wParam4 = sCount;
					}

					return;
				}
			}
		}
	}

	void CCharMission::GetItem( USHORT sItemID, USHORT sCount )
	{
		for( int i = 0; i < m_byNumTrigger; i++ )
		{
			if( m_Trigger[i].byType == TE_GET_ITEM )
			{
				// ID
				if( sItemID == m_Trigger[i].wParam1 )
				{
					// 
					if( m_Trigger[i].wParam4 >= m_Trigger[i].wParam2 )
					{
						continue;
					}

					for( int n = 0; n < sCount; n++ )
					{
						DWORD dwResult = 0;
						if(!CallLuaDwordResult("TriggerProc", dwResult,
							static_cast<CCharacter*>(m_pRoleChar),
							static_cast<int>(m_Trigger[i].wTriggerID),
							static_cast<int>(m_Trigger[i].wParam1),
							static_cast<int>(m_Trigger[i].wParam2),
							static_cast<int>(m_Trigger[i].wParam3),
							static_cast<int>(m_Trigger[i].wParam2)))
						{
							//m_pRoleChar->SystemNotice( "CCharMission::GetItem:[TriggerProc]" );
							m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00002) );
							return;
						}
						if( dwResult == LUA_TRUE )
						{
							if( m_Trigger[i].wParam4 < m_Trigger[i].wParam2 )
								m_Trigger[i].wParam4++;
							if( m_Trigger[i].wParam4 >= m_Trigger[i].wParam2 )
							{
								// 
								sCount -= n;
								break;
							}
						}
						else
						{
							//m_pRoleChar->SystemNotice( "CCharMission::GetItem:[TriggerProc]" );
							m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00004) );
						}
					}

					//  :    
					auto packet = net::msg::serialize(net::msg::McTriggerActionMessage{
						m_Trigger[i].byType, m_Trigger[i].wParam1, m_Trigger[i].wParam2, m_Trigger[i].wParam4
					});
					m_pRoleChar->ReflectINFof( m_pRoleChar, packet );

					//   
					if( m_Trigger[i].wParam4 >= m_Trigger[i].wParam2 )
					{
#ifdef ROLE_DEBUG_INFO
						ToLogService("common", "GetItem Complete!, ID={}, p1={}, p2={}, p3={}, p4={}", m_Trigger[i].wTriggerID, 
							m_Trigger[i].wParam1, m_Trigger[i].wParam2, m_Trigger[i].wParam3, m_Trigger[i].wParam4 );
#endif
					}
					return;
				}
			}
		}
	}

	void CCharMission::TimeOut( USHORT sTime )
	{

		//m_pRoleChar->SystemNotice( "Time Out!" );

		for( int i = 0; i < m_byNumTrigger; )
		{
			if( m_Trigger[i].byType == TE_GAME_TIME )
			{
				// 
				if( m_Trigger[i].wParam4 < USHRT_MAX )
					m_Trigger[i].wParam4++;
				if( m_Trigger[i].wParam4 < m_Trigger[i].wParam2 )
				{
					i++;
					continue;
				}

				DWORD dwResult = 0;
				if(!CallLuaDwordResult("TriggerProc", dwResult,
					static_cast<CCharacter*>(m_pRoleChar),
					static_cast<int>(m_Trigger[i].wTriggerID),
					static_cast<int>(m_Trigger[i].wParam1),
					static_cast<int>(m_Trigger[i].wParam2)))
				{
					//m_pRoleChar->SystemNotice( "CCharMission::TimeOut:[TriggerProc]" );
					m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00003) );
					i++;
					continue;
				}
				if( dwResult == LUA_TRUE )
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
								ToLogService("common", "TimeOut Complete!, ID={}, p1={}, p2={}, p3={}, p4={}", m_Trigger[i].wTriggerID, 
									m_Trigger[i].wParam1, m_Trigger[i].wParam2, m_Trigger[i].wParam3, m_Trigger[i].wParam4 );
#endif
								// 
								ClearTrigger( i );
								continue;
							}
						}
						break;
					default:
						{
							//LG( "trigger_error", "" );
							ToLogService("errors", LogLevel::Error, "unknown time trigger time slot type" );
							//m_pRoleChar->SystemNotice( "TID = %d, Type = %d", m_Trigger[i].wTriggerID, m_Trigger[i].wParam1 );
							m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00005), m_Trigger[i].wTriggerID, m_Trigger[i].wParam1 );
							ClearTrigger( i );
							continue;
						}
						break;
					}
				}
				else
				{
					//m_pRoleChar->SystemNotice( "CCharMission::TimeOut:[TriggerProc]" );
					m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00004) );
				}
			}
			i++;
		}
	}

	void CCharMission::GotoMap( BYTE byMapID, WORD wxPos, WORD wyPos )
	{
		for( int i = 0; i < m_byNumTrigger; )
		{
			if( m_Trigger[i].byType == TE_GOTO_MAP )
			{
				// 
				if( byMapID != m_Trigger[i].wParam1 )
				{
					// 
					m_Trigger[i].wParam6 = 0;
					i++;
					continue;
				}
				// 
				const DWORD dwAreaX2 = static_cast<DWORD>(m_Trigger[i].wParam2) + static_cast<DWORD>(m_Trigger[i].wParam4);
				const DWORD dwAreaY2 = static_cast<DWORD>(m_Trigger[i].wParam3) + static_cast<DWORD>(m_Trigger[i].wParam4);
				if( static_cast<DWORD>(wxPos) > m_Trigger[i].wParam2 && static_cast<DWORD>(wyPos) > m_Trigger[i].wParam3 && 
					static_cast<DWORD>(wxPos) < dwAreaX2 && 
					static_cast<DWORD>(wyPos) < dwAreaY2 )
				{
					// 
					if( m_Trigger[i].wParam6 )
					{
						i++;
						continue;					
					}

					DWORD dwResult = 0;
					if(!CallLuaDwordResult("TriggerProc", dwResult,
						static_cast<CCharacter*>(m_pRoleChar),
						static_cast<int>(m_Trigger[i].wTriggerID),
						LUA_ARG_UNUSED,
						LUA_ARG_UNUSED))
					{
						//m_pRoleChar->SystemNotice( "CCharMission::GotoMap:[TriggerProc]" );
						m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00006) );
						i++;
						continue;
					}
					if( dwResult == LUA_TRUE )
					{
#ifdef ROLE_DEBUG_INFO
						ToLogService("common", "GotoMap Complete!, ID={}, p1={}, p2={}, p3={}, p4={}", m_Trigger[i].wTriggerID, 
							m_Trigger[i].wParam1, m_Trigger[i].wParam2, m_Trigger[i].wParam3, m_Trigger[i].wParam4 );
#endif
						//  :     
						auto packet = net::msg::serialize(net::msg::McTriggerActionMessage{
							m_Trigger[i].byType, m_Trigger[i].wParam1, m_Trigger[i].wParam2, m_Trigger[i].wParam3
						});
						m_pRoleChar->ReflectINFof( m_pRoleChar, packet );

						if( m_Trigger[i].wParam5 )
						{
							ClearTrigger( i );
							continue;
						}
					}
					else
					{
						//m_pRoleChar->SystemNotice( "CCharMission::GotoMap:[TriggerProc]" );
						m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00007) );
					}

					// 
					m_Trigger[i].wParam6 = 1;
				}
				else
				{
					// 
					m_Trigger[i].wParam6 = 0;
				}
			}
			i++;
		}
	}

	void CCharMission::LevelUp( USHORT sLevel )
	{
		for( int i = 0; i < m_byNumTrigger; )
		{
			if( m_Trigger[i].byType == TE_LEVEL_UP )
			{
				if( m_Trigger[i].wParam2 == 1 && sLevel < m_Trigger[i].wParam1 )
				{
					i++;
					continue;
				}

				DWORD dwResult = 0;
				if(!CallLuaDwordResult("TriggerProc", dwResult,
					static_cast<CCharacter*>(m_pRoleChar),
					static_cast<int>(m_Trigger[i].wTriggerID),
					static_cast<int>(m_Trigger[i].wParam1),
					static_cast<int>(m_Trigger[i].wParam2)))
				{
					//m_pRoleChar->SystemNotice( "CCharMission::LevelUp:[TriggerProc]" );
					m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00008) );
					i++;
					continue;
				}
				if( dwResult == LUA_TRUE )
				{
#ifdef ROLE_DEBUG_INFO
					ToLogService("common", "LevelUp Complete!, ID={}, p1={}, p2={}, p3={}, p4={}", m_Trigger[i].wTriggerID, 
						m_Trigger[i].wParam1, m_Trigger[i].wParam2, m_Trigger[i].wParam3, m_Trigger[i].wParam4 );
#endif
					//  :    
					auto packet = net::msg::serialize(net::msg::McTriggerActionMessage{
						m_Trigger[i].byType, m_Trigger[i].wParam1, m_Trigger[i].wParam2, 0
					});
					m_pRoleChar->ReflectINFof( m_pRoleChar, packet );

					//     
					if( m_Trigger[i].wParam2 )
					{
						ClearTrigger( i );
						continue;
					}
				}
				else
				{
					//m_pRoleChar->SystemNotice( "CCharMission::LevelUp:[TriggerProc]" );
					m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00009) );
				}
			}
			i++;
		}
	}

	void CCharMission::CharBorn()
	{
		DWORD dwResult = 0;
		if(!CallLuaDwordResult("TriggerProc", dwResult,
			static_cast<CCharacter*>(m_pRoleChar),
			static_cast<int>(TRIGGER_PROC_CHAR_BORN_ID),
			LUA_ARG_UNUSED,
			LUA_ARG_UNUSED))
		{
			//m_pRoleChar->SystemNotice( "CCharMission::CharBorn:[TriggerProc]" );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00010) );
			return;
		}
		if( dwResult == LUA_TRUE )
		{
			//  :   (CharBorn)
			auto packet = net::msg::serialize(net::msg::McTriggerActionMessage{
				TE_MAP_INIT, 0, 0, 0
			});
			m_pRoleChar->ReflectINFof( m_pRoleChar, packet );
		}
		else
		{
			//m_pRoleChar->SystemNotice( "CCharMission::CharBorn:[TriggerProc]" );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00011) );
		}
	}

	void CCharMission::EquipItem( USHORT sItemID, USHORT sTriID )
	{
		DWORD dwResult = 0;
		if(!CallLuaDwordResult("TriggerProc", dwResult,
			static_cast<CCharacter*>(m_pRoleChar),
			static_cast<int>(sTriID),
			LUA_ARG_UNUSED,
			static_cast<int>(sItemID)))
		{
			//m_pRoleChar->SystemNotice( "CCharMission::EquipItem:[TriggerProc]" );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00012) );
			return;
		}
		if( dwResult == LUA_TRUE )
		{
			//  :  
			auto packet = net::msg::serialize(net::msg::McTriggerActionMessage{
				TE_EQUIP_ITEM, 0, static_cast<int64_t>(sItemID), 0
			});
			m_pRoleChar->ReflectINFof( m_pRoleChar, packet );
		}
		else
		{
			//m_pRoleChar->SystemNotice( "CCharMission::EquipItem:[TriggerProc]" );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00013) );
		}
	}

	// 
	BOOL CCharMission::MisEventProc( TRIGGER_EVENT e, WPARAM wParam, LPARAM lParam )
	{
		switch( e )
		{
		case TE_MAP_INIT:
			{
				CharBorn();
			}
			break;
		case TE_NPC:
			break;
		case TE_KILL:
			{
				KillWare( (USHORT)wParam );
			}
			break;
		case TE_GAME_TIME:
			{
				TimeOut( (USHORT)wParam );
			}
			break;
		case TE_CHAT:
			break; 
		case TE_GET_ITEM:
			{
				GetItem( (USHORT)wParam, (USHORT)lParam );
			}
			break;
		case TE_EQUIP_ITEM:
			{
				EquipItem( (USHORT)wParam, (USHORT)lParam );
			}
			break;
		case TE_GOTO_MAP:
			{
				if( m_byNumGotoMap > 0 ) 
				{
					GotoMap( (BYTE)wParam, WORD(lParam>>16), WORD(lParam&0xffff) );
				}
			}
			break;
		case TE_LEVEL_UP:
			{
				LevelUp( USHORT(wParam) );
			}
			break;
		default:
			break;
		}

		DeleteTrigger();
		return TRUE;
	}

	BOOL CCharMission::MisNeedItem( USHORT sItemID )
	{
		for( int i = 0; i < m_byNumTrigger; i++ )
		{
			if( m_Trigger[i].byType == TE_GET_ITEM && sItemID == m_Trigger[i].wParam1)
			{
				// 
				return !(m_Trigger[i].wParam4 >= m_Trigger[i].wParam2);
			}
		}
		return FALSE;
	}

	BOOL CCharMission::MisAddMissionState( DWORD dwNpcID, WORD wID, BYTE byState )
	{
		BOOL bAdd = TRUE;
		if( m_MissionState[m_byStateIndex].dwNpcID != dwNpcID )
		{
			m_byStateIndex = m_byNumState; 
			for( int i = 0; i < m_byNumState; i++ )
			{
				if( m_MissionState[i].dwNpcID == dwNpcID )
				{
					m_byStateIndex = i;
					bAdd = FALSE;
					break;
				}
			}
		}
		else
		{
			bAdd = FALSE;
		}
		
		if( m_byStateIndex >= ROLE_MAXNUM_INSIDE_NPCCOUNT )
			return FALSE;
		if( m_MissionState[m_byStateIndex].byMisNum + 1 >= ROLE_MAXNUM_MISSIONSTATE ) 
			return FALSE;

		//if( byState & ROLE_MIS_ACCEPT )
		//{

		//}
		//else if( byState & ROLE_MIS_DELIVERY )
		//{

		//}
		//else if( byState & ROLE_MIS_PENDING )
		//{

		//}
		//else
		//{
		//	m_pRoleChar->SystemNotice( "npcid = 0x%X, state = %d", dwNpcID, byState );
		//	return FALSE;
		//}

		if( bAdd ) m_byNumState++;
		m_MissionState[m_byStateIndex].dwNpcID = dwNpcID;
		m_MissionState[m_byStateIndex].StateInfo[m_MissionState[m_byStateIndex].byMisNum].byID = wID;
		m_MissionState[m_byStateIndex].StateInfo[m_MissionState[m_byStateIndex].byMisNum].byState = byState;
		m_MissionState[m_byStateIndex].byMisNum++;
		m_MissionState[m_byStateIndex].byNpcState |= byState;
		return TRUE;
	}

	BOOL CCharMission::MisGetMissionState( DWORD dwNpcID, BYTE& byState )
	{
		int nIndex = -1;
		if( m_MissionState[m_byStateIndex].dwNpcID != dwNpcID )
		{
			for( int i = 0; i < m_byNumState; i++ )
			{
				if( m_MissionState[i].dwNpcID == dwNpcID )
				{
					nIndex = i;
					break;
				}
			}
		}
		else
		{
			nIndex = m_byStateIndex;
		}

		if( nIndex == -1 )
		{
			//m_pRoleChar->SystemNotice( "GetMissionState:NPCnpc" );
			return FALSE;
		}

		byState = m_MissionState[nIndex].byNpcState;
		return TRUE;
	}

	BOOL CCharMission::MisGetNumMission( DWORD dwNpcID, BYTE& byNum )
	{
		int nIndex = -1;
		if( m_MissionState[m_byStateIndex].dwNpcID != dwNpcID )
		{
			for( int i = 0; i < m_byNumState; i++ )
			{
				if( m_MissionState[i].dwNpcID == dwNpcID )
				{
					nIndex = i;
					break;
				}
			}
		}
		else
		{
			nIndex = m_byStateIndex;
		}

		if( nIndex == -1 )
		{
			//m_pRoleChar->SystemNotice( "GetNumMission:NPC" );
			return FALSE;
		}
		
		byNum = m_MissionState[nIndex].byMisNum;
		return TRUE;
	}

	BOOL CCharMission::MisGetMissionInfo( DWORD dwNpcID, BYTE byIndex, WORD& wID, BYTE& byState )
	{		
		int nIndex = -1;
		if( m_MissionState[m_byStateIndex].dwNpcID != dwNpcID )
		{
			for( int i = 0; i < m_byNumState; i++ )
			{
				if( m_MissionState[i].dwNpcID == dwNpcID )
				{
					nIndex = i;
					break;
				}
			}
		}
		else
		{
			nIndex = m_byStateIndex;
		}

		if( nIndex == -1 )
		{
			//m_pRoleChar->SystemNotice( "GetMissionInfo:NPC" );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00014) );
			return FALSE;
		}

		if( byIndex >= m_MissionState[nIndex].byMisNum )
		{
			//m_pRoleChar->SystemNotice( "GetMissionInfo:NPC" );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00015) );
			return FALSE;
		}

		wID	= m_MissionState[nIndex].StateInfo[byIndex].byID;
		byState = m_MissionState[nIndex].StateInfo[byIndex].byState;
		return TRUE;
	}

	BOOL CCharMission::MisGetCharMission( DWORD dwNpcID, WORD wID, BYTE& byState )
	{
		int nIndex = -1;
		if( m_MissionState[m_byStateIndex].dwNpcID != dwNpcID )
		{
			for( int i = 0; i < m_byNumState; i++ )
			{
				if( m_MissionState[i].dwNpcID == dwNpcID )
				{
					nIndex = i;
					break;
				}
			}
		}
		else
		{
			nIndex = m_byStateIndex;
		}

		if( nIndex == -1 )
		{
			//m_pRoleChar->SystemNotice( "GetMissionInfo:NPCdwNpcID = %d", dwNpcID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00016), dwNpcID );
			return FALSE;
		}

		int nID = -1;
		for( int i = 0; i < m_MissionState[nIndex].byMisNum; i++ )
		{
			if( m_MissionState[nIndex].StateInfo[i].byID == wID )
			{
				nID = i;
				break;
			}
		}
		if( nID == -1 )
			return FALSE;

		byState = m_MissionState[nIndex].StateInfo[nID].byState;
		return TRUE;
	}

	BOOL CCharMission::MisGetNextMission( DWORD dwNpcID, BYTE& byIndex, WORD& wID, BYTE& byState )
	{
		int nIndex = -1;
		if( m_MissionState[m_byStateIndex].dwNpcID != dwNpcID )
		{
			for( int i = 0; i < m_byNumState; i++ )
			{
				if( m_MissionState[i].dwNpcID == dwNpcID )
				{
					nIndex = i;
					break;
				}
			}
		}
		else
		{
			nIndex = m_byStateIndex;
		}

		if( nIndex == -1 )
		{			
			return FALSE;
		}
		
		BYTE byNumAcp = 0;
		BYTE byAccept[ROLE_MAXNUM_MISSIONSTATE];
		for( int n = 0; n < m_MissionState[nIndex].byMisNum; n++ )
		{
			if( m_MissionState[nIndex].StateInfo[n].byState == ROLE_MIS_DELIVERY )
			{
				byIndex = n;
				wID	= m_MissionState[nIndex].StateInfo[n].byID;
				byState = m_MissionState[nIndex].StateInfo[n].byState;
				return TRUE;
			}
			else if( m_MissionState[nIndex].StateInfo[n].byState == ROLE_MIS_ACCEPT )
			{
				byAccept[byNumAcp++] = n;
			}
		}

		if( byNumAcp > 0 )
		{
			byIndex = byAccept[0];
			wID	= m_MissionState[nIndex].StateInfo[byIndex].byID;
			byState = m_MissionState[nIndex].StateInfo[byIndex].byState;
			return TRUE;
		}

		return FALSE;
	}

	BOOL CCharMission::MisClearMissionState( DWORD dwNpcID )
	{
		if( m_MissionState[m_byStateIndex].dwNpcID != dwNpcID )
		{
			for( int i = 0; i < m_byNumState; i++ )
			{
				if( m_MissionState[i].dwNpcID == dwNpcID )
				{
					m_byStateIndex = i;
					break;
				}
			}
		}

		if( m_MissionState[m_byStateIndex].dwNpcID != dwNpcID )
		{
			//m_pRoleChar->SystemNotice( "ClearMissionState:NPC" );
			return FALSE;
		}

		MISSION_STATE Info[ROLE_MAXNUM_INSIDE_NPCCOUNT];
		memset( Info, 0, sizeof(MISSION_STATE)*m_byNumState );
		memcpy( Info, m_MissionState, sizeof(MISSION_STATE)*m_byNumState );
		memset( m_MissionState, 0, sizeof(MISSION_STATE)*m_byNumState );
		memcpy( m_MissionState, Info, sizeof(MISSION_STATE)*m_byStateIndex );
		memcpy( m_MissionState + m_byStateIndex, Info + m_byStateIndex + 1, sizeof(MISSION_STATE)*( m_byNumState - m_byStateIndex - 1 ) );
		m_byNumState--;
		return TRUE;
	}

	void CCharMission::MisSetMissionPage( DWORD dwNpcID, BYTE byPrev, BYTE byNext, BYTE byState )
	{
		m_dwTalkNpcID = dwNpcID;
		m_byPrev = byPrev;
		m_byNext = byNext;
		m_byState = byState;
	}

	BOOL CCharMission::MisGetMissionPage( DWORD dwNpcID, BYTE& byPrev, BYTE& byNext, BYTE& byState )
	{
		if( dwNpcID != m_dwTalkNpcID )
			return FALSE;
		byPrev = m_byPrev;
		byNext = m_byNext;
		byState = m_byState;
		return TRUE;
	}

	void CCharMission::MisSetTempData( DWORD dwNpcID, WORD wID, BYTE byState, BYTE byMisType )
	{
		m_dwTalkNpcID = dwNpcID;
		m_wIndex  = wID;
		m_byState = byState;
		m_byMisType = byMisType;
	}

	BOOL CCharMission::MisGetTempData( DWORD dwNpcID, WORD& wID, BYTE& byState, BYTE& byMisType )
	{
		if( dwNpcID != m_dwTalkNpcID )
			return FALSE;
		byState = m_byState;
		wID		= m_wIndex;
		byMisType = m_byMisType;
		return TRUE;
	}

	BOOL CCharMission::MisAddTrigger( const TRIGGER_DATA& Data )
	{
		if( m_byNumTrigger >= ROLE_MAXNUM_CHARTRIGGER )
			return FALSE;
		
		m_Trigger[m_byNumTrigger].wTriggerID = Data.wTriggerID;
		m_Trigger[m_byNumTrigger].wMissionID = Data.wMissionID;
		m_Trigger[m_byNumTrigger].byType  = Data.byType;
		m_Trigger[m_byNumTrigger].wParam1 = Data.wParam1;
		m_Trigger[m_byNumTrigger].wParam2 = Data.wParam2;
		m_Trigger[m_byNumTrigger].wParam3 = Data.wParam3;
		m_Trigger[m_byNumTrigger].wParam4 = Data.wParam4;
		m_Trigger[m_byNumTrigger].wParam5 = Data.wParam5;
		m_Trigger[m_byNumTrigger].wParam6 = Data.wParam6;
		m_byNumTrigger++;

#ifdef ROLE_DEBUG_INFO
		ToLogService("common", "AddTrigger, num={}, wID={}, wMisID={}, e={}, p1={}, p2={}, p3={}, p4={}, p5={}, p6={}", m_byNumTrigger,
			Data.wTriggerID, Data.wMissionID, Data.byType, Data.wParam1, Data.wParam2, Data.wParam3, Data.wParam4,
			Data.wParam5, Data.wParam6 );
#endif

		if( Data.byType == TE_GET_ITEM )
		{
			m_pRoleChar->RefreshNeedItem( Data.wParam1 );
		}
		else if( Data.byType == TE_GOTO_MAP )
		{
			m_byNumGotoMap++;
		}

		return TRUE;
	}

	BOOL CCharMission::MisClearTrigger( WORD wTriggerID )
	{
		for( int i = 0; i < m_byNumTrigger; i++ )
		{
			if( m_Trigger[i].wTriggerID == wTriggerID )
			{
				ClearTrigger( i );
				return TRUE;
			}
		}
		return FALSE;
	}

	BOOL CCharMission::MisDelTrigger( WORD wTriggerID )
	{
		for( int i = 0; i < m_byNumTrigger; i++ )
		{
			if( m_Trigger[i].wTriggerID == wTriggerID )
			{
				m_Trigger[i].byIsDel = TRIGGER_DELED;
				return TRUE;
			}
		}
		return FALSE;
	}

	void CCharMission::DeleteTrigger()
	{
		for( int i = 0; i < m_byNumTrigger; i++ )
		{
			if( m_Trigger[i].byIsDel == TRIGGER_DELED )
			{
				ClearTrigger( (DWORD)i );
				i--;
			}
		}
	}

	void CCharMission::ClearTrigger( DWORD dwIndex )
	{
		if( dwIndex >= m_byNumTrigger )
			return;

		// 
		if( m_Trigger[dwIndex].byType == TE_GOTO_MAP ) 
		{
			if( m_byNumGotoMap > 0 )
				m_byNumGotoMap--;
		}

		memset( m_Trigger + dwIndex, 0, sizeof(TRIGGER_DATA) );
		TRIGGER_DATA Trigger[ROLE_MAXNUM_CHARTRIGGER];
		memcpy( Trigger, m_Trigger, sizeof(TRIGGER_DATA)*m_byNumTrigger );
		memset( m_Trigger + dwIndex, 0, sizeof(TRIGGER_DATA)*(m_byNumTrigger - dwIndex) );
		memcpy( m_Trigger + dwIndex, Trigger + dwIndex + 1, sizeof(TRIGGER_DATA)*( m_byNumTrigger - dwIndex - 1 ) );
		m_byNumTrigger--;
	}

	void CCharMission::MisGetMisLog()
	{
		//  :  
		net::msg::McMisLogMessage msg;
		msg.logs.reserve(m_byNumMission);
		for( BYTE i = 0; i < m_byNumMission; i++ )
		{
			msg.logs.push_back({ m_Mission[i].wRoleID, m_Mission[i].byState });
		}
		auto packet = net::msg::serialize(msg);
		m_pRoleChar->ReflectINFof( m_pRoleChar, packet );
	}

	void CCharMission::MisGetMisLogInfo( WORD wMisID )
	{
		int nIndex = -1;
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wMisID )
			{
				nIndex = i;
				break;
			}
		}

		if( nIndex == -1 )
		{
			//m_pRoleChar->SystemNotice( "MisGetMisLogInfo:ID = %d", wMisID );
			return;
		}

		if( !g_luaAPI.Call("MissionLog", static_cast<CCharacter*>(m_pRoleChar), static_cast<int>(m_Mission[nIndex].wParam1)) )
		{
			//m_pRoleChar->SystemNotice( "CCharMission::MisGetMisLogInfo:[MissionLog]" );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00017) );
		}
	}

	void CCharMission::MisLogClear( WORD wMisID )
	{
		//  :   
		auto packet = net::msg::serialize(net::msg::McMisLogClearMcMessage{
			static_cast<int64_t>(wMisID)
		});
		m_pRoleChar->ReflectINFof( m_pRoleChar, packet );
	}

	void CCharMission::MisLogAdd( WORD wMisID, BYTE byState )
	{
		//  :   
		auto packet = net::msg::serialize(net::msg::McMisLogAddMessage{
			static_cast<int64_t>(wMisID), static_cast<int64_t>(byState)
		});
		m_pRoleChar->ReflectINFof( m_pRoleChar, packet );
	}

	void CCharMission::ClearRoleTrigger( WORD wRoleID )
	{
		for( int i = m_byNumTrigger - 1; i >= 0; i-- )
		{
			if( m_Trigger[i].wMissionID == wRoleID )
			{
				ClearTrigger( i );
			}
		}
	}

	BOOL CCharMission::MisAddRole( WORD wRoleID, WORD wScriptID )
	{
		if( m_byNumMission >= ROLE_MAXNUM_FLAG )
			return FALSE;

		m_Mission[m_byNumMission].wRoleID = wRoleID;
		m_Mission[m_byNumMission].byState = ROLE_MIS_PENDING_FLAG;
		m_Mission[m_byNumMission].byMisType = MIS_TYPE_NOMAL;
		m_Mission[m_byNumMission].wParam1 = wScriptID;
		
		// 
		MisLogAdd( wRoleID, ROLE_MIS_PENDING_FLAG );

		m_byNumMission++;

		return TRUE;
	}

	BOOL CCharMission::MisHasRole( WORD wRoleID )
	{
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID ) 
			{
				return m_Mission[i].byState != ROLE_MIS_FAILURE_FALG;
			}
		}

		return FALSE;
	}

	BOOL CCharMission::MisGetMisScript( WORD wRoleID, WORD& wScriptID )
	{
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				wScriptID = m_Mission[i].wParam1;
				return TRUE;
			}
		}

		return FALSE;
	}

	BOOL CCharMission::MisSetMissionComplete( WORD wRoleID )
	{
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				m_Mission[i].byState = ROLE_MIS_COMPLETE_FLAG;

				//  :  
				auto packet = net::msg::serialize(net::msg::McMisLogStateMessage{
					static_cast<int64_t>(i), static_cast<int64_t>(m_Mission[i].wRoleID), static_cast<int64_t>(m_Mission[i].byState)
				});
				m_pRoleChar->ReflectINFof( m_pRoleChar, packet );
				return TRUE;
			}
		}

		return FALSE;
	}

	BOOL CCharMission::MisSetMissionPending( WORD wRoleID )
	{
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				m_Mission[i].byState = ROLE_MIS_PENDING_FLAG;

				//  :   
				auto packet = net::msg::serialize(net::msg::McMisLogStateMessage{
					static_cast<int64_t>(i), static_cast<int64_t>(m_Mission[i].wRoleID), static_cast<int64_t>(m_Mission[i].byState)
				});
				m_pRoleChar->ReflectINFof( m_pRoleChar, packet );
				return TRUE;
			}
		}

		return FALSE;
	}

	BOOL CCharMission::MisSetMissionFailure( WORD wRoleID )
	{
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				m_Mission[i].byState = ROLE_MIS_FAILURE_FALG;

				//  :  
				auto packet = net::msg::serialize(net::msg::McMisLogStateMessage{
					static_cast<int64_t>(i), static_cast<int64_t>(m_Mission[i].wRoleID), static_cast<int64_t>(m_Mission[i].byState)
				});
				m_pRoleChar->ReflectINFof( m_pRoleChar, packet );
				return TRUE;
			}
		}

		return FALSE;
	}

	BOOL CCharMission::MisHasMissionFailure( WORD wRoleID )
	{
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				return m_Mission[i].byState == ROLE_MIS_FAILURE_FALG;
			}
		}

		return FALSE;
	}

	BOOL CCharMission::CancelRole( WORD wRoleID, WORD wScriptID )
	{
		DWORD dwResult = 0;
		if(!CallLuaDwordResult("CancelMission", dwResult,
			static_cast<CCharacter*>(m_pRoleChar),
			static_cast<int>(wRoleID),
			static_cast<int>(wScriptID)))
		{
			//m_pRoleChar->SystemNotice( "CCharMission::CancelRole:[CancelMission]" );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00018) );
			return FALSE;
		}
		return dwResult;
	}

	BOOL CCharMission::MisCancelRole( WORD wRoleID )
	{
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				// npc
				if( m_Mission[i].byType == MIS_RAND_CONVOY )
				{
					for( int j = 0; j < ROLE_MAXNUM_RAND_DATA; j++ )
					{
						FreeFollowNpc(m_Mission[i].RandData[j]);
					}
				}

				// 
				if( CancelRole( wRoleID, m_Mission[i].wParam1 ) == FALSE )
				{
					//m_pRoleChar->SystemNotice( "ID[%d], SID[%d]", wRoleID, m_Mission[i].wParam1 );
					m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00019), wRoleID, m_Mission[i].wParam1 );
					return FALSE;
				}

				return TRUE;
			}
		}

		//m_pRoleChar->SystemNotice( "MisCancelRole:ID[%d]", wRoleID );
		m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00020), wRoleID );
		return FALSE;
	}

	BOOL CCharMission::MisClearRole( WORD wRoleID )
	{
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				// npc
				if( m_Mission[i].byType == MIS_RAND_CONVOY )
				{
					for( int j = 0; j < ROLE_MAXNUM_RAND_DATA; j++ )
					{
						FreeFollowNpc(m_Mission[i].RandData[j]);
					}
				}

				// 
				MISSION_INFO Info[ROLE_MAXNUM_MISSION];
				memset( Info, 0, sizeof(MISSION_INFO)*ROLE_MAXNUM_MISSION);
				memcpy( Info, m_Mission, sizeof(MISSION_INFO)*m_byNumMission ); 
				memset( m_Mission + i, 0, sizeof(MISSION_INFO)*( m_byNumMission - i) );
				memcpy( m_Mission + i, Info + i + 1, sizeof(MISSION_INFO)*( m_byNumMission - i - 1 ) );
				m_byNumMission--;

				// 
				ClearRoleTrigger( wRoleID );

				// 
				MisLogClear( wRoleID );
				return TRUE;
			}
		}

		//m_pRoleChar->SystemNotice( "MisClearRole:ID[%d]", wRoleID );
		m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00021), wRoleID );
		return FALSE;
	}

	BOOL CCharMission::MisSetFlag( WORD wRoleID, WORD wFlag )
	{
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				return m_Mission[i].RoleInfo.SetFlag( wFlag, TRUE );
			}
		}
		return FALSE;
	}

	BOOL CCharMission::MisClearFlag( WORD wRoleID, WORD wFlag )
	{
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				return m_Mission[i].RoleInfo.SetFlag( wFlag, FALSE );
			}
		}
		return FALSE;
	}

	BOOL CCharMission::MisIsSet( WORD wRoleID, WORD wFlag )
	{
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				return m_Mission[i].RoleInfo.IsSet( wFlag );	
			}
		}
		return FALSE;
	}

	BOOL CCharMission::MisIsValid( WORD wFlag )
	{
		return wFlag < (ROLE_MAXNUM_FLAGSIZE << 3);
	}

	BOOL CCharMission::MisSetRecord( WORD wRec )
	{
		return m_RoleRecord.SetID( wRec, TRUE );
	}

	BOOL CCharMission::MisClearRecord( WORD wRec )
	{
		return m_RoleRecord.SetID( wRec, FALSE );
	}

	BOOL CCharMission::MisIsRecord( WORD wRec )
	{
		return m_RoleRecord.IsSet( wRec );
	}

	BOOL CCharMission::MisIsValidRecord( WORD wRec )
	{
		return m_RoleRecord.IsValid( wRec );
	}

	
	BOOL CCharMission::MisAddFollowNpc( WORD wRoleID, BYTE byIndex, WORD wNpcCharID, CCharacter* pNpc, BYTE byAiType )
	{
		if( byIndex >= ROLE_MAXNUM_RAND_DATA )
		{
			//m_pRoleChar->SystemNotice( "MisIsFollowNpc:NPCbyInex = %d", byIndex );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00022), byIndex );
			return FALSE;
		}

		int index = -1;
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				index = i;
				break;
			}
		}

		if( index == -1 )
		{
			//m_pRoleChar->SystemNotice( "MisAddFollowNpc:ID=%d", wRoleID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00023), wRoleID );
			return FALSE;
		}
		
		m_Mission[index].RandData[byIndex].pData   = pNpc;
		m_Mission[index].RandData[byIndex].wParam1 = wNpcCharID;
		m_Mission[index].RandData[byIndex].wParam2 = byAiType;
		return TRUE;
	}

	BOOL CCharMission::MisClearAllFollowNpc( WORD wRoleID )
	{
		int index = -1;
		int i = 0;
		for (; i < m_byNumMission; i++)
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				index = i;
				break;
			}
		}

		if( index == -1 )
		{
			//m_pRoleChar->SystemNotice( "MisClearFollowNpc:ID=%d", wRoleID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00024), wRoleID );
			return FALSE;
		}

		if( m_Mission[index].byType == MIS_RAND_CONVOY )
		{
			for( int j = 0; j < ROLE_MAXNUM_RAND_DATA; j++ )
			{
				FreeFollowNpc(m_Mission[index].RandData[j]);
			}
		}

		return TRUE;
	}

	BOOL CCharMission::MisClearFollowNpc( WORD wRoleID, BYTE byIndex )
	{
		if( byIndex >= ROLE_MAXNUM_RAND_DATA )
		{
			//m_pRoleChar->SystemNotice( "MisClearFollowNpc:NPCbyInex = %d", byIndex );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00025), byIndex );
			return FALSE;
		}

		int index = -1;
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				index = i;
				break;
			}
		}

		if( index == -1 )
		{
			//m_pRoleChar->SystemNotice( "MisClearFollowNpc:ID=%d", wRoleID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00024), wRoleID );
			return FALSE;
		}

		if( m_Mission[index].RandData[byIndex].wParam1 > 0 && m_Mission[index].RandData[byIndex].pData )
		{
			FreeFollowNpc(m_Mission[index].RandData[byIndex]);
			return TRUE;
		}
		return FALSE;
	}

	BOOL CCharMission::MisHasFollowNpc( WORD wRoleID, BYTE byIndex )
	{
		if( byIndex >= ROLE_MAXNUM_RAND_DATA )
		{
			//m_pRoleChar->SystemNotice( "MisHasFollowNpc:NPCbyInex = %d", byIndex );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00026), byIndex );
			return FALSE;
		}

		int index = -1;
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				index = i;
				break;
			}
		}

		if( index == -1 )
		{
			//m_pRoleChar->SystemNotice( "MisHasFollowNpc:ID=%d", wRoleID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00027), wRoleID );
			return FALSE;
		}

		if( m_Mission[index].RandData[byIndex].wParam1 > 0 && m_Mission[index].RandData[byIndex].pData )
			return TRUE;
		
		return FALSE;
	}

	BOOL CCharMission::MisIsFollowNpc( WORD wRoleID, BYTE byIndex, WORD wNpcCharID )
	{
		if( byIndex >= ROLE_MAXNUM_RAND_DATA )
		{
			//m_pRoleChar->SystemNotice( "MisIsFollowNpc:NPCbyInex = %d", byIndex );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00022), byIndex );
			return FALSE;
		}

		int index = -1;
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				index = i;
				break;
			}
		}

		if( index == -1 )
		{
			//m_pRoleChar->SystemNotice( "MisIsFollowNpc:ID=%d", wRoleID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00028), wRoleID );
			return FALSE;
		}

		return m_Mission[index].RandData[byIndex].wParam1 == wNpcCharID;
	}

	BOOL CCharMission::MisLowDistFollowNpc( WORD wRoleID, BYTE byIndex )
	{
		return FALSE;
	}

	BOOL CCharMission::MisAddRandMission( WORD wRoleID, WORD wScriptID, BYTE byType, BYTE byLevel, DWORD dwExp, DWORD dwMoney, USHORT sPrizeData, USHORT sPrizeType, BYTE byNumData )
	{
		if( m_byNumMission >= ROLE_MAXNUM_RANDMISSION )
			return FALSE;
		if( !IsValidRandDataCount(byNumData) )
			return FALSE;
		
		m_Mission[m_byNumMission].wRoleID = wRoleID;
		m_Mission[m_byNumMission].wParam1 = wScriptID;
		m_Mission[m_byNumMission].byState = ROLE_MIS_PENDING_FLAG;
		m_Mission[m_byNumMission].byMisType = MIS_TYPE_RAND;
		m_Mission[m_byNumMission].byType = byType;
		m_Mission[m_byNumMission].byLevel = byLevel;
		m_Mission[m_byNumMission].dwExp = dwExp;
		m_Mission[m_byNumMission].dwMoney = dwMoney;
		m_Mission[m_byNumMission].wItem = sPrizeData;
		m_Mission[m_byNumMission].wParam2 = sPrizeType;
		m_Mission[m_byNumMission].byNumData = byNumData;
		m_byNumMission++;

		// 
		MisLogAdd( wRoleID, ROLE_MIS_PENDING_FLAG );

		return TRUE;
	}
	
	BOOL CCharMission::MisHasRandMission( WORD wRoleID )
	{
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID && m_Mission[i].byMisType == MIS_TYPE_RAND )
				return TRUE;
		}

		return FALSE;
	}

	BOOL CCharMission::MisSetRandMissionData( WORD wRoleID, BYTE byIndex, const mission::MISSION_DATA& RandData )
	{
		if( byIndex >= ROLE_MAXNUM_RAND_DATA )
			return FALSE;
		int index = -1;
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				index = i;
				break;
			}
		}

		if( index == -1 ) 
		{
			//m_pRoleChar->SystemNotice( "SetRandMissionData:ID=%d", wRoleID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00029), wRoleID );
			return FALSE;
		}
		
		memcpy( m_Mission[index].RandData + byIndex, &RandData, sizeof(MISSION_DATA) );
		return TRUE;
	}

	BOOL CCharMission::MisGetRandMission( WORD wRoleID, BYTE& byType, BYTE& byLevel, DWORD& dwExp, DWORD& dwMoney, USHORT& sPrizeData, USHORT& sPrizeType, BYTE& byNumData )
	{
		int index = -1;
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				index = i;
				break;
			}
		}

		if( index == -1 || m_Mission[index].byMisType != MIS_TYPE_RAND ) 
		{
			//m_pRoleChar->SystemNotice( "GetRandMission:ID=%d", wRoleID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00030), wRoleID );
			return FALSE;
		}
		if( !IsValidRandDataCount(m_Mission[index].byNumData) )
			return FALSE;

		wRoleID = m_Mission[index].wRoleID;
		byType = m_Mission[index].byType; // 7
		byLevel = m_Mission[index].byLevel;
		dwExp = m_Mission[index].dwExp;
		dwMoney = m_Mission[index].dwMoney;
		sPrizeData = m_Mission[index].wItem;
		sPrizeType = m_Mission[index].wParam2;
		byNumData = m_Mission[index].byNumData;
		return TRUE;
	}

	BOOL CCharMission::MisGetRandMissionData( WORD wRoleID, BYTE byIndex, mission::MISSION_DATA& RandData )
	{
		if( byIndex >= ROLE_MAXNUM_RAND_DATA )
			return FALSE;
		int index = -1;
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				index = i;
				break;
			}
		}

		if( index == -1 || m_Mission[index].byMisType != MIS_TYPE_RAND ) 
		{
			//m_pRoleChar->SystemNotice( "GetRandMissionData:ID=%d", wRoleID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00031), wRoleID );
			return FALSE;
		}

		memcpy( &RandData, m_Mission[index].RandData + byIndex, sizeof(MISSION_DATA) );
		return TRUE;
	}

	BOOL CCharMission::MisHasSendNpcItemFlag( WORD wRoleID, WORD wNpcID )
	{
		int index = -1;
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				index = i;
				break;
			}
		}
			
		if( index == -1 || m_Mission[index].byMisType != MIS_TYPE_RAND ) 
		{
			//m_pRoleChar->SystemNotice( "SetRandMissionNpcItemFlag:ID=%d", wRoleID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00032), wRoleID );
			return FALSE;
		}
		if( !IsValidRandDataCount(m_Mission[index].byNumData) )
			return FALSE;

		for( int i = 0; i < m_Mission[index].byNumData; i++ )
		{
			if( m_Mission[index].RandData[i].wParam1 == wNpcID && m_Mission[index].RandData[i].wParam4 == 1 )
			{				
				return TRUE; // m_pRoleChar->HasItem( m_Mission[index].RandData[i].wParam2, 1 );
			}
		}
		return FALSE;
	}

	BOOL CCharMission::MisNoSendNpcItemFlag( WORD wRoleID, WORD wNpcID )
	{
		int index = -1;
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				index = i;
				break;
			}
		}
			
		if( index == -1 || m_Mission[index].byMisType != MIS_TYPE_RAND ) 
		{
			//m_pRoleChar->SystemNotice( "SetRandMissionNpcItemFlag:ID=%d", wRoleID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00032), wRoleID );
			return FALSE;
		}
		if( !IsValidRandDataCount(m_Mission[index].byNumData) )
			return FALSE;

		for( int i = 0; i < m_Mission[index].byNumData; i++ )
		{
			if( m_Mission[index].RandData[i].wParam1 == wNpcID && m_Mission[index].RandData[i].wParam4 != 1 )
			{				
				return m_pRoleChar->HasItem( m_Mission[index].RandData[i].wParam2, 1 );
			}
		}
		return FALSE;
	}

	BOOL CCharMission::MisTakeAllRandNpcItem( WORD wRoleID )
	{
		int index = -1;
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				index = i;
				break;
			}
		}
		
		if( index == -1 || m_Mission[index].byMisType != MIS_TYPE_RAND ) 
		{
			//m_pRoleChar->SystemNotice( "GetRandMissionNpcItem:ID=%d", wRoleID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00033), wRoleID );
			return FALSE;
		}
		if( !IsValidRandDataCount(m_Mission[index].byNumData) )
			return FALSE;

		CCharacter* pMainCha = m_pRoleChar ? m_pRoleChar->GetPlyMainCha() : NULL;
		if( !pMainCha )
			return FALSE;

		for( int i = 0; i < m_Mission[index].byNumData; i++ )
		{
			if( m_Mission[index].RandData[i].wParam4 != 1 )
			{
				if( !pMainCha->TakeItem( m_Mission[index].RandData[i].wParam2, 1, "" ) )
					return FALSE;
				m_Mission[index].RandData[i].wParam4 = 1; // 				
			}
		}
		return TRUE;
	}

	BOOL CCharMission::MisTakeRandMissionNpcItem( WORD wRoleID, WORD wNpcID, USHORT& sItemID )
	{
		int index = -1;
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				index = i;
				break;
			}
		}
			
		if( index == -1 || m_Mission[index].byMisType != MIS_TYPE_RAND ) 
		{
			//m_pRoleChar->SystemNotice( "GetRandMissionNpcItem:ID=%d", wRoleID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00033), wRoleID );
			return FALSE;
		}
		if( !IsValidRandDataCount(m_Mission[index].byNumData) )
			return FALSE;

		for( int i = 0; i < m_Mission[index].byNumData; i++ )
		{
			if( m_Mission[index].RandData[i].wParam1 == wNpcID )
			{
				sItemID = m_Mission[index].RandData[i].wParam2;
				m_Mission[index].RandData[i].wParam4 = 1; // 
				return TRUE;
			}
		}
		return FALSE;
	}

	BOOL CCharMission::MisHasRandMissionNpc( WORD wRoleID, WORD wNpcID, WORD wAreaID )
	{
		int index = -1;
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].wRoleID == wRoleID )
			{
				index = i;
				break;
			}
		}

		if( index == -1 || m_Mission[index].byMisType != MIS_TYPE_RAND ) 
		{
			//m_pRoleChar->SystemNotice( "HasRandMissionNpc:ID=%d", wRoleID );
			m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00034), wRoleID );
			return FALSE;
		}
		if( !IsValidRandDataCount(m_Mission[index].byNumData) )
			return FALSE;

		for( int i = 0; i < m_Mission[index].byNumData; i++ )
		{
			if( m_Mission[index].RandData[i].wParam1 == wNpcID &&
				m_Mission[index].RandData[i].wParam3 == wAreaID )
			{
				return TRUE;
			}
		}
		return FALSE;
	}

	BOOL CCharMission::MisAddRandMissionNum( WORD wRoleID )
	{
		int nIndex = -1;
		for( int i = 0; i < m_byNumMisCount; i++ )
		{
			if( m_MissionCount[i].wRoleID == wRoleID )
			{
				nIndex = i;
				break;
			}
		}

		if( nIndex == -1 )
		{
			if( m_byNumMisCount >= ROLE_MAXNUM_MISSIONCOUNT )
			{
				//LG( "randmission", "CCharMission::CompleteRandMission:" );
				ToLogService("common", "CCharMission::CompleteRandMission:random task take count of note has fullcannot add new random task note of compelete number" );
				return FALSE;
			}
			m_MissionCount[m_byNumMisCount].wRoleID = wRoleID;
			m_MissionCount[m_byNumMisCount].wCount  = 0;
			m_MissionCount[m_byNumMisCount].wNum = 1;
			m_byNumMisCount++;
			return TRUE;
		}

		m_MissionCount[nIndex].wCount = 0;
		if( m_MissionCount[nIndex].wNum < USHRT_MAX )
			m_MissionCount[nIndex].wNum++;
		return TRUE;
	}

	BOOL CCharMission::MisCompleteRandMission( WORD wRoleID )
	{
		int nIndex = -1;
		for( int i = 0; i < m_byNumMisCount; i++ )
		{
			if( m_MissionCount[i].wRoleID == wRoleID )
			{
				nIndex = i;
				break;
			}
		}

		if( nIndex == -1 )
		{
			if( m_byNumMisCount >= ROLE_MAXNUM_MISSIONCOUNT )
			{
				//LG( "randmission", "CCharMission::CompleteRandMission:" );
				ToLogService("common", "CCharMission::CompleteRandMission:random task take count of note has fullcannot add new random task compelete note " );
				return FALSE;
			}
			m_MissionCount[m_byNumMisCount].wRoleID = wRoleID;
			m_MissionCount[m_byNumMisCount].wCount  = 1;
			m_MissionCount[m_byNumMisCount].wNum = 0;
			m_byNumMisCount++;
			return TRUE;
		}

		if( m_MissionCount[nIndex].wCount < USHRT_MAX )
			m_MissionCount[nIndex].wCount++;
		return TRUE;
	}

	BOOL CCharMission::MisFailureRandMission( WORD wRoleID )
	{
		int nIndex = -1;
		for( int i = 0; i < m_byNumMisCount; i++ )
		{
			if( m_MissionCount[i].wRoleID == wRoleID )
			{
				nIndex = i;
				break;
			}
		}

		if( nIndex == -1 )
		{
			return TRUE;
		}

		m_MissionCount[nIndex].wCount = 0;
		m_MissionCount[nIndex].wNum = 0;
		return TRUE;
	}

	BOOL CCharMission::MisResetRandMission( WORD wRoleID )
	{
		int nIndex = -1;
		for( int i = 0; i < m_byNumMisCount; i++ )
		{
			if( m_MissionCount[i].wRoleID == wRoleID )
			{
				nIndex = i;
				break;
			}
		}

		if( nIndex == -1 )
		{
			return TRUE;
		}

		m_MissionCount[nIndex].wCount = 0;
		return TRUE;
	}

	BOOL CCharMission::MisResetRandMissionNum( WORD wRoleID )
	{
		int nIndex = -1;
		for( int i = 0; i < m_byNumMisCount; i++ )
		{
			if( m_MissionCount[i].wRoleID == wRoleID )
			{
				nIndex = i;
				break;
			}
		}

		if( nIndex == -1 )
		{
			return TRUE;
		}

		m_MissionCount[nIndex].wCount = 0;
		m_MissionCount[nIndex].wNum = 0;
		return TRUE;
	}

	WORD CCharMission::MisGetRandMissionCount( WORD wRoleID )
	{
		int nIndex = -1;
		for( int i = 0; i < m_byNumMisCount; i++ )
		{
			if( m_MissionCount[i].wRoleID == wRoleID )
			{
				nIndex = i;
				break;
			}
		}

		if( nIndex == -1 )
		{
			return 0;
		}

		return m_MissionCount[nIndex].wCount;
	}

	WORD CCharMission::MisGetRandMissionNum( WORD wRoleID )
	{
		int nIndex = -1;
		for( int i = 0; i < m_byNumMisCount; i++ )
		{
			if( m_MissionCount[i].wRoleID == wRoleID )
			{
				nIndex = i;
				break;
			}
		}

		if( nIndex == -1 )
		{
			return 0;
		}

		return m_MissionCount[nIndex].wNum;
	}

	void CCharMission::MisLogout()
	{
		m_byOnline = 0;
		//TL(CHA_OUT, m_pRoleChar->GetName(), "", "");
		ToLogService("trade", "[CHA_OUT] {} : {}", m_pRoleChar->GetName(), RES_STRING(GM_MISSION_CPP_00035));
	}

	void CCharMission::MisLogin()
	{
		m_byOnline = 1;
		//TL(CHA_ENTER, m_pRoleChar->GetName(), "", "");
		ToLogService("trade", "[CHA_ENTER] {} : {}", m_pRoleChar->GetName(), RES_STRING(GM_MISSION_CPP_00036));
	}

	void CCharMission::MisEnterMap() 
	{
		if(m_pRoleChar)
		{
			CCharacter* pMain = m_pRoleChar->GetPlyCtrlCha();

			if(pMain)
			{
				//const char* pszMap = (pMain->GetSubMap()) ? pMain->GetSubMap()->GetName() : "";
				const char* pszMap = (pMain->GetSubMap()) ? pMain->GetSubMap()->GetName() : RES_STRING(GM_MISSION_CPP_00037);
				char szData[128];
				if (_snprintf_s(szData, sizeof(szData), _TRUNCATE, RES_STRING(GM_MISSION_CPP_00038), pszMap, pMain->GetPos().x, pMain->GetPos().y) < 0) szData[0] = '\0';
				ToLogService("trade", "[CHA_ENTER] {} : {}", m_pRoleChar->GetName(), szData);

				// npc
				for( int i = 0; i < m_byNumMission; i++ )
				{
					if( m_Mission[i].byType == MIS_RAND_CONVOY )
					{
						for( int j = 0; j < ROLE_MAXNUM_RAND_DATA; j++ )
						{
							if( m_Mission[i].RandData[j].wParam1 > 0 )
							{
								if( !m_pRoleChar->ConvoyNpc( m_Mission[i].wRoleID, j, m_Mission[i].RandData[j].wParam1, 
									(BYTE)m_Mission[i].RandData[j].wParam2 ) )
								{
									//m_pRoleChar->SystemNotice( "NPC	MID(%d),NID(%d)", 
									m_pRoleChar->SystemNotice( RES_STRING(GM_MISSION_CPP_00039), 
										m_Mission[i].wRoleID, m_Mission[i].RandData[j].wParam1 );					
								}
							}
						}
					}
				}
				MisGetMisLog();
			}
		}
		else
		{

		}
	}
	
	void CCharMission::MisGooutMap()
	{
		if( !m_pRoleChar )
			return;

		CCharacter* pMain = m_pRoleChar->GetPlyCtrlCha();
		if( !pMain )
			return;

		const char* pszMap = (pMain->GetSubMap()) ? pMain->GetSubMap()->GetName() : "";
		char szData[128];
		if (_snprintf_s(szData, sizeof(szData), _TRUNCATE, RES_STRING(GM_MISSION_CPP_00040), pszMap, pMain->GetPos().x, pMain->GetPos().y) < 0) szData[0] = '\0';
		ToLogService("trade", "[CHA_OUT] {} : {}", m_pRoleChar->GetName(), szData);

		// npc
		for( int i = 0; i < m_byNumMission; i++ )
		{
			if( m_Mission[i].byType == MIS_RAND_CONVOY )
			{
				for( int j = 0; j < ROLE_MAXNUM_RAND_DATA; j++ )
				{
					FreeFollowNpc(m_Mission[i].RandData[j]);
				}
			}
		}
	}
}
