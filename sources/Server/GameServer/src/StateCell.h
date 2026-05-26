//=============================================================================
// FileName: StateCell.h
// Creater: ZhangXuedong
// Date: 2005.04.29
// Comment: Map State Cell
//=============================================================================

#ifndef STATECELL_H
#define STATECELL_H

#include "PreAlloc.h"
#include "Character.h"
#include <algorithm>
#include <cstddef>
#include <unordered_set>
#include <vector>

class CChaListNode : public dbc::PreAllocStru
{
public:
	CChaListNode(unsigned long ulSize = 1) : PreAllocStru(1)
	{
		m_pCCha = 0;
		m_pCNext = 0;
		m_pCLast = 0;
	}

	bool			m_bIn{ false };	// 
	CCharacter* m_pCCha{  };
	CStateCellNode* m_pCEntStateNode{  };

	CChaListNode* m_pCNext{ nullptr };
	CChaListNode* m_pCLast{ nullptr };

protected:
	void	Initially();
	void	Finally();
};

inline void CChaListNode::Initially()
{
	m_pCCha = nullptr;
	m_pCNext = nullptr;
	m_pCLast = nullptr;
}

inline void CChaListNode::Finally()
{
}

class CEyeshotCell;

// 
class CStateCell : public dbc::PreAllocStru
{
public:
	CStateCell(unsigned long ulSize = 1) : PreAllocStru(1)
	{
		m_sPosX = 0;
		m_sPosY = 0;
		m_lActNum = 0;
		m_lChaNum = 0;
		m_pCChaIn = 0;
		m_pCChaCross = 0;

		m_pCNext = 0;
		m_pCLast = 0;
	}

	long			GetChaNum(void) {return m_lChaNum;}
	long			GetStateNum(void) {return m_CSkillState.m_uchStateNum;}

	CChaListNode*	AddCharacter(CCharacter *pCCha, bool bIn);
	void			DelCharacter(CChaListNode *pCEntNode);
	void			SetCharacterIn(CChaListNode *pCEntNode, bool bIn = true);

	bool			HasState(unsigned char uchStateID) {return m_CSkillState.HasState(uchStateID);}
	bool			HasState(unsigned char uchStateID, unsigned char uchStateLv) {return m_CSkillState.HasState(uchStateID, uchStateLv);}
	bool			AddState(unsigned char uchFightID, unsigned long ulSrcWorldID, long lSrcHandle, char chObjType, char chObjHabitat, char chEffType,
						unsigned char uchStateID, unsigned char uchStateLv, unsigned long ulStartTick, long lOnTick, char chType, char chWithCenter);
	void			DelState(unsigned char uchStateID);

	bool			AddStateToCharacter(unsigned char uchStateNo, CCharacter *pCCha, long lOnTime, char chAddType, bool bNotice = true);
	bool			ResetStateToCharacter(unsigned char uchStateNo, CCharacter *pCCha, long lOnTime, char chAddType, bool bNotice = true );

	bool			AddStateToCharacter(SSkillStateUnit	*pSStateUnit, CCharacter *pCCha, long lOnTime, char chAddType, bool bNotice = true);

	void			DropState(SubMap *pCMap);
	void			StateRun(unsigned long ulCurTick, SubMap *pCMap);

	void			StateBeginSeen(Entity *pCEnt);
	void			StateEndSeen(Entity *pCEnt);

	short			m_sPosX;		// 
	short			m_sPosY;		// 
	long			m_lActNum;		// 
	long			m_lChaNum;		// 

	CChaListNode	*m_pCChaIn;		// 
	CChaListNode	*m_pCChaCross;	// 

	CSkillState		m_CSkillState;	// 

	CEyeshotCell	*m_pCEyeshotCell;	// 

	CStateCell		*m_pCNext;		// 
	CStateCell		*m_pCLast;

protected:

private:
	void	Initially();
	void	Finally();

};

inline void CStateCell::Initially()
{
	m_lActNum = 0;
	m_lChaNum = 0;
	m_pCChaIn = 0;
	m_pCChaCross = 0;
	m_CSkillState.Init();
	m_pCEyeshotCell = 0;

	m_pCNext = 0;
	m_pCLast = 0;
}

inline void CStateCell::Finally()
{
}

class CActStateCell // 
{
public:
	CActStateCell()
	{
		m_pHead  = 0;
		m_pCur = 0;
		m_lCount = 0;
		m_snapshotIndex = 0;
	}

	void		Add(CStateCell *pObj);
	void		Del(CStateCell *pObj);

	void		BeginGet(void);
	CStateCell*	GetNext(void);

	long		GetActiveNum(void) {return m_lCount;}

protected:

private:
	enum { MAX_ACTIVE_CELL_SNAPSHOT = 100000 };

	CStateCell	*m_pHead;

	CStateCell	*m_pCur;

	long		m_lCount;

	std::vector<CStateCell*> m_snapshot;
	std::size_t m_snapshotIndex;

};

inline void CActStateCell::Add(CStateCell *pObj)
{
	if (!pObj)
		return;
	if (m_pHead == pObj || pObj->m_pCLast || pObj->m_pCNext)
	{
		//LG("", " [%d,%d] ", pObj->m_sPosX, pObj->m_sPosY);
		ToLogService("errors", LogLevel::Error, "when add entity[{},{}] to state cell, find it is not break away foregone manage cell", pObj->m_sPosX, pObj->m_sPosY);
		return;
	}

	pObj->m_pCLast = 0;
	if (pObj->m_pCNext = m_pHead)
		m_pHead->m_pCLast = pObj;
	m_pHead = pObj;

	m_lCount++;
}

inline void CActStateCell::Del(CStateCell *pObj)
{
	if (!pObj)
		return;
	CStateCell* pNext = pObj->m_pCNext;
	std::vector<CStateCell*>::iterator snapshotIt = std::find(m_snapshot.begin(), m_snapshot.end(), pObj);
	if (snapshotIt != m_snapshot.end())
	{
		const std::size_t erasedIndex = static_cast<std::size_t>(snapshotIt - m_snapshot.begin());
		m_snapshot.erase(snapshotIt);
		if (erasedIndex < m_snapshotIndex && m_snapshotIndex > 0)
			--m_snapshotIndex;
	}
	if (m_pCur == pObj)
		m_pCur = (m_snapshotIndex < m_snapshot.size()) ? m_snapshot[m_snapshotIndex] : pNext;

	if (pObj->m_pCLast)
		pObj->m_pCLast->m_pCNext = pObj->m_pCNext;
	if (pObj->m_pCNext)
		pObj->m_pCNext->m_pCLast = pObj->m_pCLast;
	if (m_pHead == pObj)
		if (m_pHead = pObj->m_pCNext)
			m_pHead->m_pCLast = 0;
	pObj->m_pCNext = 0;
	pObj->m_pCLast = 0;

	if (m_lCount > 0)
		m_lCount--;
	else
		m_lCount = 0;
}

inline void CActStateCell::BeginGet()
{
	m_snapshot.clear();
	m_snapshotIndex = 0;
	m_pCur = 0;

	if (m_lCount > 0 && m_lCount < MAX_ACTIVE_CELL_SNAPSHOT)
		m_snapshot.reserve(static_cast<std::size_t>(m_lCount));

	CStateCell* pCur = m_pHead;
	long lScanCount = 0;
	bool bCountMismatchLogged = false;
	std::unordered_set<CStateCell*> seen;
	if (m_lCount > 0 && m_lCount < MAX_ACTIVE_CELL_SNAPSHOT)
		seen.reserve(static_cast<std::size_t>(m_lCount));
	while (pCur)
	{
		if (++lScanCount > MAX_ACTIVE_CELL_SNAPSHOT)
		{
			ToLogService("errors", LogLevel::Error, "state active cell snapshot exceeded max count {}", static_cast<long>(MAX_ACTIVE_CELL_SNAPSHOT));
			break;
		}
		if (!seen.insert(pCur).second)
		{
			ToLogService("errors", LogLevel::Error, "state active cell snapshot detected loop at cell[{},{}]", pCur->m_sPosX, pCur->m_sPosY);
			break;
		}
		if (!bCountMismatchLogged && m_lCount > 0 && lScanCount > m_lCount)
		{
			bCountMismatchLogged = true;
			ToLogService("errors", LogLevel::Error, "state active cell count mismatch expected {}, snapshot scan exceeds it", m_lCount);
		}
		m_snapshot.push_back(pCur);
		pCur = pCur->m_pCNext;
	}

	if (!m_snapshot.empty())
		m_pCur = m_snapshot[0];
}

inline CStateCell* CActStateCell::GetNext()
{
	if (m_snapshotIndex >= m_snapshot.size())
	{
		m_pCur = 0;
		return 0;
	}

	CStateCell* pRet = m_snapshot[m_snapshotIndex++];
	m_pCur = (m_snapshotIndex < m_snapshot.size()) ? m_snapshot[m_snapshotIndex] : 0;
	return pRet;
}

class CStateCellNode : public dbc::PreAllocStru
{
public:
	CStateCellNode(unsigned long ulSize = 1) : PreAllocStru(1)
	{
		m_pCStateCell = 0;
		m_pCChaNode = 0;
		m_pCNext = 0;
		m_pCLast = 0;
	}

	CStateCell		*m_pCStateCell;
	CChaListNode	*m_pCChaNode;

	CStateCellNode	*m_pCNext;
	CStateCellNode	*m_pCLast;

protected:
	void	Initially();
	void	Finally();

};

inline void CStateCellNode::Initially()
{
	m_pCStateCell = 0;
	m_pCChaNode = 0;
	m_pCNext = 0;
	m_pCLast = 0;
}

inline void CStateCellNode::Finally()
{
}

#endif // STATECELL_H
