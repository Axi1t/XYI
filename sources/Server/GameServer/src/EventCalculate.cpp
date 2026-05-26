#include "StdAfx.h"
#include "EventHandler.h"
#include "Character.h"
#include "HarmRec.h"
#include "Player.h"
#include "lua_gamectrl.h"
#include "LuaAPI.h"
#include "LevelRecordStore.h"

static void AssignExpCppFallback(CCharacter* pReceiver, CCharacter* pDead, CCharacter* pAtk)
{
	if (!pReceiver || !pDead || !pAtk)
		return;

	CFightAble* pFight = static_cast<CFightAble*>(pReceiver);
	if (!pFight->GetPlayer())
		return;

	long monsterLevel = pDead->m_CChaAttr.GetAttr(ATTR_LV);
	if (monsterLevel <= 0)
		monsterLevel = 1;

	float expRate = pAtk->GetExpRate();
	if (expRate <= 0.0f)
		expRate = 1.0f;

	long baseExp = monsterLevel * 20;
	long finalExp = static_cast<long>(baseExp * expRate);

	if (finalExp <= 0)
		finalExp = 1;

	pFight->AddExpAndNotic(finalExp, enumATTRSYN_ATTACK);
}



//-------------------------------------
//  : 
// , , 
//-------------------------------------
void CEventHandler::Event_ChaDie(CCharacter *pDead, CCharacter *pAtk)
{
	ToLogService("common", LogLevel::Debug, "Event_ChaDie called: dead={}, atk={}", pDead ? pDead->GetName() : "null", pAtk ? pAtk->GetName() : "null");
	if (!pDead || !pAtk)
	{
		ToLogService("common", LogLevel::Warning, "Event_ChaDie: null character");
		return;
	}
	BOOL bTeam  = FALSE;
	
	// , 
	CCharacter *pValidCha[25] = { NULL,NULL,NULL,NULL,NULL,
								  NULL,NULL,NULL,NULL,NULL,
								  NULL,NULL,NULL,NULL,NULL,
								  NULL,NULL,NULL,NULL,NULL,
								  NULL,NULL,NULL,NULL,NULL};
	
	int nValidCha = 0;
	
	CPlayer *pPlayer = pAtk->GetPlayer();
	if(pPlayer==NULL) // 
	{
		MPTimer t;
		t.Begin();
		bool luaSuccess = g_luaAPI.Call("GetExp_New", static_cast<CCharacter*>(pDead), static_cast<CCharacter*>(pAtk));

		if (!luaSuccess)
		{
			ToLogService("common", LogLevel::Warning, "GetExp_New failed, using C++ fallback");
			AssignExpCppFallback(pAtk, pDead, pAtk);
		}

		pDead->ItemCount(pAtk); // 

		DWORD dwEndTime = t.End();
		if(dwEndTime > 10)
		{
			ToLogService("lua", LogLevel::Trace, "when player dead transfer experience assign script,account time too long! time = {}", dwEndTime);
		}
		return; // , 
	}
	
	for(int i = 0; i < MAX_HARM_REC; i++)
	{
		SHarmRec *pHarm = pDead->m_pHate->GetHarmRec(i);
		if(pHarm->btValid > 0 && pHarm->IsChaValid())
		{
			BOOL bAdd = TRUE;
			for(int j = 0; j < nValidCha; j++)
			{
				if(pHarm->pAtk==pValidCha[j])
				{
					bAdd = FALSE;
					break;
				}
			}
			if(bAdd)
			{
				pValidCha[nValidCha] = pHarm->pAtk;
				nValidCha++;
			}
			
			// 
			pPlayer = pHarm->pAtk->GetPlayer();
			if(pPlayer==NULL)
			{
				//LG("team_error", ", player!, [%s]\n", pHarm->pAtk->GetName());
				ToLogService("common", LogLevel::Error, "it appear especially error when check teammate experience assign, player finger is null!, character name[{}]", pHarm->pAtk->GetName());
				break;
			}
			
			for(int i = 0; i < pPlayer->GetTeamMemberCnt(); i++) // 
			{
				CCharacter *pOther = pPlayer->GetTeamMemberCha(i);
				if (!pOther)			 continue;
				if(!pOther->IsLiveing()) continue;

				BOOL bAdd = TRUE;
				for(int j = 0; j < nValidCha; j++)
				{
					if(pOther==pValidCha[j])
					{
						bAdd = FALSE;
						break;
					}
				}
				if(bAdd)
				{
					pValidCha[nValidCha] = pOther;
					nValidCha++;
				}
			}
		}
	}
	
	// 
	for(int i =0; i < nValidCha; i++)
	{
		CCharacter *pCur = pValidCha[i];
		if(pCur!=pAtk)	pCur->GetPlyMainCha()->m_CChaAttr.ResetChangeFlag();
	}
	
	MPTimer t;
	t.Begin();
	
	bool luaSuccess = false;
	MPTimer tLua; tLua.Begin();
	luaSuccess = g_luaAPI.Call("GetExp_New", static_cast<CCharacter*>(pDead), static_cast<CCharacter*>(pAtk));
	tLua.End();

	if (!luaSuccess)
	{
		ToLogService("common", LogLevel::Warning, "GetExp_New failed, using C++ fallback for {} valid characters", static_cast<unsigned>(nValidCha));
		for(int i = 0; i < nValidCha; i++)
		{
			CCharacter *pCur = pValidCha[i];
			if (pCur && pCur->GetPlayer())
			{
				AssignExpCppFallback(pCur, pDead, pAtk);
			}
		}
	}
	
	// 
	for(int i =0; i < nValidCha; i++)
	{
		CCharacter *pCur = pValidCha[i];
		if(pCur!=pAtk) pCur->GetPlyMainCha()->SynAttr(enumATTRSYN_ATTACK);
	}

	MPTimer tMission; tMission.Begin();
	// 
	pPlayer = pAtk->GetPlayer();
	pAtk->AfterObjDie(pAtk, pDead);
	for(int i = 0; i < pPlayer->GetTeamMemberCnt(); i++) // 
	{
		CCharacter *pOther = pPlayer->GetTeamMemberCha(i);
		if (!pOther)			 continue;
		if(!pOther->IsLiveing()) continue;
		pOther->AfterObjDie(pAtk, pDead);
	}
	tMission.End();
		
	MPTimer tItem; tItem.Begin();
	// 
	pDead->ItemCount(pAtk);

	tItem.End();
	
	DWORD dwEndTime = t.End();
	if(dwEndTime > 10)
	{
		//LG("script_time", ", , time = %d, exp = %d, upgrade = %d, item = %d!\n", dwEndTime, tLua.GetTimeCount(), tMission.GetTimeCount(), tItem.GetTimeCount());
		ToLogService("lua", LogLevel::Trace, "the flow of assign experience when bugbear dead, calculate time too long, time = {}, exp = {}, upgrade = {}, item = {}!", dwEndTime, tLua.GetTimeCount(), tMission.GetTimeCount(), tItem.GetTimeCount());
	}
}
