//=============================================================================
// FileName: Action.cpp
// Creater: ZhangXuedong
// Date: 2004.10.08
// Comment: CAction class
//=============================================================================
#include "stdafx.h"
#include "Action.h"
#include "GameCommon.h"
#include "GameApp.h"
#include "MoveAble.h"
#include "Character.h"

_DBC_USING;

CAction::CAction(Entity *pCEntity)
{
	m_pCEntity = pCEntity;
	memset(m_SAction, 0, sizeof(m_SAction));
	m_sActionNum = 0;
	m_sCurAction = -1;
}

bool CAction::Add(dbc::Short sActionType, void *pActionData)
{
	if (m_sCurAction != -1 || m_sActionNum >= defMAX_ACTION_NUM)
	{
		return false;
	}

	m_SAction[m_sActionNum].sType = sActionType;
	switch (m_SAction[m_sActionNum].sType)
	{
	case	enumACTION_MOVE:
		{
			if (!pActionData)
			{
				return false;
			}
			memcpy(&m_SMoveInit, pActionData, sizeof(m_SMoveInit));
			m_SAction[m_sActionNum].pInit = &m_SMoveInit;
			m_sActionNum ++;

			break;
		}
	case	enumACTION_SKILL:
		{
			if (!pActionData)
			{
				return false;
			}
			memcpy(&m_SFightInit, pActionData, sizeof(m_SFightInit));
			m_SAction[m_sActionNum].pInit = &m_SFightInit;
			m_sActionNum ++;

			break;
		}
	default:
		{
			return false;
		}
	}

	return true;
}

//=============================================================================
// sActionType .0
// sActionState 
//=============================================================================
bool CAction::DoNext(Short sActionType, Short sActionState)
{
	if (m_sActionNum == 0 || m_pCEntity == NULL)
	{
		return false;
	}
	if (m_sCurAction >= m_sActionNum - 1)
	{
		m_sCurAction = -1;
		m_sActionNum = 0;
		return false;
	}

	switch (m_SAction[m_sCurAction + 1].sType)
	{
	case	enumACTION_MOVE:
		{
			CMoveAble *pCMoveAble = m_pCEntity->IsMoveAble();
			if (pCMoveAble)
			{
				m_sCurAction ++;

				if (pCMoveAble->DesireMoveBegin((CMoveAble::SMoveInit *)m_SAction[m_sCurAction].pInit) == false)
				{
					m_sCurAction = -1;
					m_sActionNum = 0;
				}
			}

			break;
		}
	case	enumACTION_SKILL:
		{
			if (sActionType == enumACTION_MOVE && sActionState & enumMSTATE_INRANGE)
			{
				CFightAble *pCFightAble = m_pCEntity->IsFightAble();
				if (pCFightAble)
				{
					m_sCurAction ++;

					if (pCFightAble->DesireFightBegin((SFightInit *)m_SAction[m_sCurAction].pInit) == false)
					{
						m_sCurAction = -1;
						m_sActionNum = 0;
					}
				}
			}
			else
				Interrupt();

			break;
		}
	default:
		{
			return false;

			break;
		}
	}

	return true;
}

void CAction::End()
{
	if (m_sActionNum == 0 || m_sCurAction == -1 || m_pCEntity == NULL)
	{
		return;
	}

	switch (m_SAction[m_sCurAction].sType)
	{
	case	enumACTION_MOVE:
		{
			CMoveAble *pCMoveAble = m_pCEntity->IsMoveAble();
			if (pCMoveAble)
			{
				pCMoveAble->DesireMoveStop();
			}

			break;
		}
	case	enumACTION_SKILL:
		{
			CFightAble *pCFightAble = m_pCEntity->IsFightAble();
			if (pCFightAble)
			{
				pCFightAble->DesireFightEnd();
			}

			break;
		}
	default:
		{
			break;
		}
	}

	m_sCurAction = -1;
	m_sActionNum = 0;

	return;
}

void CAction::Interrupt()
{
	m_sCurAction = -1;
	m_sActionNum = 0;

	return;
}

bool CAction::Has(Short sActionType, void *pActionData)
{
	//if (m_sActionNum == 0 || m_pCEntity == NULL)
	//	return false;
	//if (m_sCurAction >= m_sActionNum - 1)
	//	return false;

	//for (Short i = m_sCurAction + 1; i < m_sActionNum; i++)
	//{
	//	if (m_SAction[i].sType == sActionType)
	//	{
	//	}
	//}

	return false;
}

//=============================================================================
CActionCache::CActionCache(CCharacter *pCOwn)
{
	m_pCOwn = pCOwn;
	m_pSExecQueue = NULL;
	m_pSFreeQueue = NULL;
}

CActionCache::~CActionCache()
{
	SAction	*pSCarrier;

	pSCarrier = m_pSExecQueue;
	while (pSCarrier)
	{
		m_pSExecQueue = pSCarrier->pSNext;
		delete pSCarrier;
		pSCarrier = m_pSExecQueue;
	}

	pSCarrier = m_pSFreeQueue;
	while (pSCarrier)
	{
		m_pSFreeQueue = pSCarrier->pSNext;
		delete pSCarrier;
		pSCarrier = m_pSFreeQueue;
	}
}

void CActionCache::AddCommand(Short sCommand)
{
	if (sCommand != enumCACHEACTION_MOVE &&
		sCommand != enumCACHEACTION_SKILL &&
		sCommand != enumCACHEACTION_SKILL2)
	{
		return;
	}

	SAction	*pSCarrier = NULL;

	if (m_pSFreeQueue)
	{
		pSCarrier = m_pSFreeQueue;
		m_pSFreeQueue = pSCarrier->pSNext;
	}
	else
	{
		pSCarrier = new SAction;
		if (!pSCarrier)
		{
			//THROW_EXCP(excpMem, "");
			THROW_EXCP(excpMem, RES_STRING(GM_ACTION_CPP_00001));
		}
	}

	pSCarrier->sCommand = sCommand;
	pSCarrier->chParamPos = 0;

	pSCarrier->pSNext = m_pSExecQueue;
	m_pSExecQueue = pSCarrier;
}

void CActionCache::PushParam(void *pParam, Char chSize)
{
	if (!m_pSExecQueue || !pParam)
	{
		return;
	}

	const int curParamPos = static_cast<int>(m_pSExecQueue->chParamPos);
	const int paramSize = static_cast<int>(chSize);
	if (curParamPos < 0 || curParamPos > defMAX_CACHE_ACTION_PARAM_LEN)
	{
		return;
	}
	if (paramSize <= 0 || paramSize > (defMAX_CACHE_ACTION_PARAM_LEN - curParamPos))
	{
		return;
	}

	memcpy(m_pSExecQueue->szParam + curParamPos, pParam, static_cast<size_t>(paramSize));
	m_pSExecQueue->chParamPos = static_cast<Char>(curParamPos + paramSize);
}

void CActionCache::Run()
{
	SAction	*pSCarrier, *pSLastCarrier;
	pSCarrier = pSLastCarrier = m_pSExecQueue;
	while (pSCarrier)
	{
		ExecAction(pSCarrier);

		if (pSCarrier == m_pSExecQueue)
		{
			m_pSExecQueue = pSCarrier->pSNext;

			pSCarrier->pSNext = m_pSFreeQueue;
			m_pSFreeQueue = pSCarrier;

			pSLastCarrier = m_pSExecQueue;
			pSCarrier = pSLastCarrier;
		}
		else
		{
			pSLastCarrier->pSNext = pSCarrier->pSNext;

			pSCarrier->pSNext = m_pSFreeQueue;
			m_pSFreeQueue = pSCarrier;

			pSCarrier = pSLastCarrier->pSNext;
		}
	}
}

void CActionCache::ExecAction(SAction *pSCarrier)
{
	if (!pSCarrier || !m_pCOwn)
	{
		return;
	}
	if (pSCarrier->chParamPos < 0 || pSCarrier->chParamPos > defMAX_CACHE_ACTION_PARAM_LEN)
	{
		return;
	}

	const int payloadSize = static_cast<int>(pSCarrier->chParamPos);
	Char	chCurParamPos = 0;
	switch (pSCarrier->sCommand)
	{
	case	enumCACHEACTION_MOVE:
		{
			const int moveHeaderSize = static_cast<int>(sizeof(Short) + sizeof(Char));
			if (payloadSize < moveHeaderSize)
			{
				return;
			}
			Short sPing = *((Short *)(pSCarrier->szParam + chCurParamPos));
			chCurParamPos += sizeof(Short);
			const Char chPointNum = pSCarrier->szParam[chCurParamPos];
			chCurParamPos += sizeof(Char);
			const int pointNum = static_cast<int>(static_cast<unsigned char>(chPointNum));
			const int movePayloadSize = moveHeaderSize + static_cast<int>(sizeof(Point)) * pointNum;
			if (movePayloadSize > payloadSize)
			{
				return;
			}
			Point *pPath = (Point *)(pSCarrier->szParam + chCurParamPos);
			chCurParamPos += sizeof(Point) * chPointNum;
			if (chCurParamPos == payloadSize)
				m_pCOwn->Cmd_BeginMove(sPing, pPath, chPointNum);
			else if (chCurParamPos + static_cast<int>(sizeof(Char)) == payloadSize)
			{
				Char chStopState = pSCarrier->szParam[chCurParamPos];
				chCurParamPos += sizeof(Char);
				m_pCOwn->Cmd_BeginMove(sPing, pPath, chPointNum, chStopState);
			}
		}
		break;
	case	enumCACHEACTION_SKILL:
		{
			const int skillPayloadSize = static_cast<int>(sizeof(Long) * 3);
			if (payloadSize != skillPayloadSize)
			{
				return;
			}
			Long lSkillID = *((Long *)(pSCarrier->szParam + chCurParamPos));
			chCurParamPos += sizeof(Long);
			Long lTargetID = *((Long *)(pSCarrier->szParam + chCurParamPos));
			chCurParamPos += sizeof(Long);
			Long lTargetHandle = *((Long *)(pSCarrier->szParam + chCurParamPos));
			m_pCOwn->Cmd_BeginSkillByEntity(lSkillID, lTargetID, lTargetHandle);
		}
		break;
	case	enumCACHEACTION_SKILL2:
		{
			const int skill2PayloadSize = static_cast<int>(sizeof(Long) * 4);
			if (payloadSize != skill2PayloadSize)
			{
				return;
			}
			Long lSkillID = *((Long *)(pSCarrier->szParam + chCurParamPos));
			chCurParamPos += sizeof(Long);
			Long lSkillLv = *((Long *)(pSCarrier->szParam + chCurParamPos));
			chCurParamPos += sizeof(Long);
			Long lPosX = *((Long *)(pSCarrier->szParam + chCurParamPos));
			chCurParamPos += sizeof(Long);
			Long lPosY = *((Long *)(pSCarrier->szParam + chCurParamPos));
			chCurParamPos += sizeof(Long);
			m_pCOwn->Cmd_BeginSkillDirect2(lSkillID, lSkillLv, lPosX, lPosY);
		}
		break;
	}
}
