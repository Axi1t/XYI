//=============================================================================
// FileName: EyeshotCell.h
// Creater: ZhangXuedong
// Date: 2005.04.29
// Comment: Map Eyeshot Cell
//=============================================================================

#ifndef EYESHOTCELL_H
#define EYESHOTCELL_H

#include "Character.h"
#include "Entity.h"
#include "Item.h"
#include "StateCell.h"
#include <algorithm>
#include <cstddef>
#include <unordered_set>
#include <vector>

// 
class CEyeshotCell
{
public:
	CEyeshotCell();
	~CEyeshotCell();

	void	AddEntity(CCharacter *pCCha);
	void	AddEntity(CItem *pCItem);
	void	DelEntity(Entity *pCEnt);
	long	GetEntityNum(void) {return m_lChaCount + m_lItemCount;}
	long	GetChaNum(void) {return m_lChaCount;}
	long	GetItemNum(void) {return m_lItemCount;}

	void	EnterEyeshot(Entity *pCEnt);
	void	OutEyeshot(Entity *pCEnt);
	void	RefreshEyeshot(Entity *pCEnt, bool bToEyeshot, bool bToNoHide, bool bToNoShow);
	void	RepairCharacterList(long lMaxCount = 100000);

	void	BeginGetCha(void) {m_pCChaSearch = m_pCChaL;} // .
	CCharacter*	GetNextCha(void); // 

public:
	short			m_sPosX;	// 
	short			m_sPosY;
	long	 	    m_lActNum;	// 
	CCharacter		*m_pCChaL;	// 
	CItem			*m_pCItemL;	// 

	CEyeshotCell	*m_pCNext;	// 
	CEyeshotCell	*m_pCLast;

	CStateCell		***m_pCStateCell;	// 
	short			m_sStateCellNum;

private:
	long			m_lChaCount;
	long			m_lItemCount;

	CCharacter		*m_pCChaSearch;

};

inline void CEyeshotCell::AddEntity(CCharacter *pCCha)
{
	if (!pCCha)
		return;
	if (pCCha->m_pCEyeshotCellLast || pCCha->m_pCEyeshotCellNext)
	{
		//LG("", " %s ", pCCha->GetLogName());
		ToLogService("errors", LogLevel::Error, "when add character entity to eyeshot cell {} ,find it is not break away foregone manage cell", pCCha->GetLogName());
		return;
	}

	pCCha->m_pCEyeshotCellLast = 0;
	pCCha->m_pCEyeshotCellNext = m_pCChaL;
	if(pCCha->m_pCEyeshotCellNext)
	{
		pCCha->m_pCEyeshotCellNext->m_pCEyeshotCellLast = pCCha;
	}
	m_pCChaL = pCCha;

	m_lChaCount++;
}

inline void CEyeshotCell::AddEntity(CItem *pCItem)
{
	if (!pCItem)
		return;
	if (pCItem->m_pCEyeshotCellLast || pCItem->m_pCEyeshotCellNext)
	{
		//LG("", " %s ", pCItem->GetLogName());
		ToLogService("errors", LogLevel::Error, "when add item entity to {}, find it is not break away foregone manage cell", pCItem->GetLogName());
		return;
	}

	pCItem->m_pCEyeshotCellLast = 0;
	pCItem->m_pCEyeshotCellNext = m_pCItemL;
	if(pCItem->m_pCEyeshotCellNext)
	{
		pCItem->m_pCEyeshotCellNext->m_pCEyeshotCellLast = pCItem;
	}
	m_pCItemL = pCItem;

	m_lItemCount++;
}

inline void CEyeshotCell::DelEntity(Entity *pCEnt)
{
	if (!pCEnt)
		return;
	if (pCEnt->IsCharacter())
	{
		if (m_pCChaSearch == pCEnt)
			m_pCChaSearch = pCEnt->m_pCEyeshotCellNext ? pCEnt->m_pCEyeshotCellNext->IsCharacter() : NULL;
	}

	if(pCEnt->m_pCEyeshotCellLast)
		pCEnt->m_pCEyeshotCellLast->m_pCEyeshotCellNext = pCEnt->m_pCEyeshotCellNext;
	if(pCEnt->m_pCEyeshotCellNext)
		pCEnt->m_pCEyeshotCellNext->m_pCEyeshotCellLast = pCEnt->m_pCEyeshotCellLast;

	if(m_pCChaL == pCEnt)
	{
		if (pCEnt->m_pCEyeshotCellNext)
		{
			m_pCChaL = pCEnt->m_pCEyeshotCellNext->IsCharacter();
			m_pCChaL->m_pCEyeshotCellLast = 0;
		}
		else
			m_pCChaL = 0;
	}
	else if (m_pCItemL == pCEnt)
	{
		if (pCEnt->m_pCEyeshotCellNext)
		{
			m_pCItemL = pCEnt->m_pCEyeshotCellNext->IsItem();
			m_pCItemL->m_pCEyeshotCellLast = 0;
		}
		else
			m_pCItemL = 0;
	}

	pCEnt->m_pCEyeshotCellLast = 0;
	pCEnt->m_pCEyeshotCellNext = 0;

	if (pCEnt->IsCharacter())
		m_lChaCount--;
	else
		m_lItemCount--;
}

inline void CEyeshotCell::RepairCharacterList(long lMaxCount)
{
	long lCount = 0;
	CCharacter *pCur = m_pCChaL;
	CCharacter *pLast = 0;
	while (pCur && lCount < lMaxCount)
	{
		lCount++;
		pLast = pCur;
		Entity *pNext = pCur->m_pCEyeshotCellNext;
		if (!pNext)
		{
			pCur = 0;
			break;
		}
		CCharacter *pNextCha = pNext->IsCharacter();
		if (!pNextCha)
		{
			pCur->m_pCEyeshotCellNext = 0;
			pCur = 0;
			break;
		}
		pCur = pNextCha;
	}
	if (pCur && pLast)
	{
		pLast->m_pCEyeshotCellNext = 0;
	}
	m_lChaCount = lCount;
	m_pCChaSearch = m_pCChaL;
}

//=============================================================================
// 
class CActEyeshotCell
{
public:
	void			Add(CEyeshotCell *pObj);
	void			Del(CEyeshotCell *pObj);

	void			BeginGet(void); // .
	CEyeshotCell*	GetNext(void); // .
	CEyeshotCell*	GetCurrent(void);

	long			GetActiveNum(void) {return m_lCount;}
protected:

private:
	enum { MAX_ACTIVE_CELL_SNAPSHOT = 100000 };

	CEyeshotCell* m_pHead{};

	CEyeshotCell* m_pCur{};

	long			m_lCount{};

	std::vector<CEyeshotCell*> m_snapshot;
	std::size_t m_snapshotIndex{};

};

inline void CActEyeshotCell::Add(CEyeshotCell *pObj)
{
	if (!pObj)
		return;
	if (m_pHead == pObj || pObj->m_pCLast || pObj->m_pCNext)
	{
		ToLogService("errors", LogLevel::Error, "when add eyeshot cell[{},{}] to active list, find it is not break away foregone active list", pObj->m_sPosX, pObj->m_sPosY);
		return;
	}
	pObj->m_pCLast = 0;
	if (pObj->m_pCNext = m_pHead)
		m_pHead->m_pCLast = pObj;
	m_pHead = pObj;

	m_lCount++;
}

inline void CActEyeshotCell::Del(CEyeshotCell *pObj)
{
	if (!pObj)
		return;
	CEyeshotCell* pNext = pObj->m_pCNext;
	std::vector<CEyeshotCell*>::iterator snapshotIt = std::find(m_snapshot.begin(), m_snapshot.end(), pObj);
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
	{
		if (m_pHead = pObj->m_pCNext)
			m_pHead->m_pCLast = 0;
	}
	pObj->m_pCNext = 0;
	pObj->m_pCLast = 0;

	if (m_lCount > 0)
		m_lCount--;
	else
		m_lCount = 0;
}

inline void CActEyeshotCell::BeginGet()
{
	m_snapshot.clear();
	m_snapshotIndex = 0;
	m_pCur = 0;

	if (m_lCount > 0 && m_lCount < MAX_ACTIVE_CELL_SNAPSHOT)
		m_snapshot.reserve(static_cast<std::size_t>(m_lCount));

	CEyeshotCell* pCur = m_pHead;
	long lScanCount = 0;
	bool bCountMismatchLogged = false;
	std::unordered_set<CEyeshotCell*> seen;
	if (m_lCount > 0 && m_lCount < MAX_ACTIVE_CELL_SNAPSHOT)
		seen.reserve(static_cast<std::size_t>(m_lCount));
	while (pCur)
	{
		if (++lScanCount > MAX_ACTIVE_CELL_SNAPSHOT)
		{
			ToLogService("errors", LogLevel::Error, "eyeshot active cell snapshot exceeded max count {}", static_cast<long>(MAX_ACTIVE_CELL_SNAPSHOT));
			break;
		}
		if (!seen.insert(pCur).second)
		{
			ToLogService("errors", LogLevel::Error, "eyeshot active cell snapshot detected loop at cell[{},{}]", pCur->m_sPosX, pCur->m_sPosY);
			break;
		}
		if (!bCountMismatchLogged && m_lCount > 0 && lScanCount > m_lCount)
		{
			bCountMismatchLogged = true;
			ToLogService("errors", LogLevel::Error, "eyeshot active cell count mismatch expected {}, snapshot scan exceeds it", m_lCount);
		}
		m_snapshot.push_back(pCur);
		pCur = pCur->m_pCNext;
	}

	if (!m_snapshot.empty())
		m_pCur = m_snapshot[0];
}

inline CEyeshotCell* CActEyeshotCell::GetNext()
{
	if (m_snapshotIndex >= m_snapshot.size())
	{
		m_pCur = 0;
		return 0;
	}

	CEyeshotCell* pRet = m_snapshot[m_snapshotIndex++];
	m_pCur = (m_snapshotIndex < m_snapshot.size()) ? m_snapshot[m_snapshotIndex] : 0;
	return pRet;
}

inline CEyeshotCell* CActEyeshotCell::GetCurrent()
{
	return m_pCur;
}

#endif // EYESHOTCELL_H
