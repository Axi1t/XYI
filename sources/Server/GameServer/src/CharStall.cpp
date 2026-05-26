// CharStall.cpp Created by knight-gongjian 2005.8.29.
//---------------------------------------------------------
#include "stdafx.h"
#include "CharStall.h"
#include "GameApp.h"
#include "GameAppNet.h"
#include "SubMap.h"
#include "lua_gamectrl.h"
#include "GameDB.h"
#include <climits>
#include <fstream>
#include <iostream>
#include <mutex>

using namespace std;
//---------------------------------------------------------
mission::CStallSystem g_StallSystem;

namespace mission
{
	#define MAX_STALL_MONEY 1000000000 // 1
	static constexpr DWORD kMaxStallCharacterMoney = 2000000000UL;
	static constexpr int kBarterPriceBase = 2000000000;
	static constexpr int kBarterPriceScale = 100000;

	static bool DecodeBarterPrice(DWORD encodedPrice, int& quantity, int& itemID, CItemRecord*& itemInfo)
	{
		if (encodedPrice <= kBarterPriceBase)
		{
			return false;
		}
		if (encodedPrice > 2147483647UL)
		{
			return false;
		}

		const int price = static_cast<int>(encodedPrice - kBarterPriceBase);
		quantity = price / kBarterPriceScale;
		itemID = price - (quantity * kBarterPriceScale);
		itemInfo = GetItemRecordInfo(itemID);
		if (!itemInfo || itemInfo->sType == 43 || !itemInfo->chIsTrade)
		{
			return false;
		}

		return quantity > 0 && quantity <= itemInfo->nPileMax;
	}

	static bool ReadStallMoney(CCharacter& character, DWORD& money, const char* context)
	{
		const Long rawMoney = character.getAttr(ATTR_GD);
		if (rawMoney < 0 || static_cast<unsigned long long>(rawMoney) > kMaxStallCharacterMoney)
		{
			ToLogService("store", LogLevel::Error, "{} invalid money valuecharacter{}money{}",
				context ? context : "stall", character.GetName(), rawMoney);
			return false;
		}

		money = static_cast<DWORD>(rawMoney);
		return true;
	}

	static bool AddStallMoney(DWORD currentMoney, DWORD deltaMoney, DWORD& resultMoney, const char* characterName)
	{
		const unsigned long long total = static_cast<unsigned long long>(currentMoney) + static_cast<unsigned long long>(deltaMoney);
		if (total > kMaxStallCharacterMoney)
		{
			ToLogService("store", LogLevel::Error, "stall money cap exceededcharacter{}current{}delta{}total{}",
				characterName ? characterName : "", currentMoney, deltaMoney, total);
			return false;
		}

		resultMoney = static_cast<DWORD>(total);
		return true;
	}

	class StallCommandLockPair
	{
	public:
		StallCommandLockPair(CPlayer* buyer, CPlayer* seller)
		{
			if (!buyer || !seller)
				return;

			m_BuyerLock = std::unique_lock<std::recursive_mutex>(buyer->GetCommandMutex(), std::try_to_lock);
			if (!m_BuyerLock.owns_lock())
				return;
			if (buyer == seller)
			{
				m_Locked = true;
				return;
			}

			m_SellerLock = std::unique_lock<std::recursive_mutex>(seller->GetCommandMutex(), std::try_to_lock);
			if (!m_SellerLock.owns_lock())
				return;
			m_Locked = true;
		}

		bool Locked() const { return m_Locked; }

	private:
		std::unique_lock<std::recursive_mutex> m_BuyerLock;
		std::unique_lock<std::recursive_mutex> m_SellerLock;
		bool m_Locked = false;
	};

	static Short StageKitbagMove(CCharacter* pTargetCha, CKitbag& srcBag, Short sSrcGridID, Short sSrcNum,
		CKitbag& tarBag, Short sTarGridID, Short sExpectedItemID, SItemGrid* pMovedItem = nullptr)
	{
		if (sSrcNum <= 0)
			return enumKBACT_ERROR_POPNUM;

		SItemGrid movedItem;
		movedItem.sNum = sSrcNum;
		Short sOpRet = srcBag.Pop(&movedItem, sSrcGridID);
		if (sOpRet != enumKBACT_SUCCESS)
			return sOpRet;
		if (sExpectedItemID > 0 && movedItem.sID != sExpectedItemID)
			return enumKBACT_ERROR_PUSHITEMID;

		if (pMovedItem)
			*pMovedItem = movedItem;

		if (pTargetCha)
			pTargetCha->CheckItemValid(&movedItem);

		Short sPushPos = sTarGridID;
		sOpRet = tarBag.Push(&movedItem, sPushPos);
		if (sOpRet != enumKBACT_SUCCESS)
			return sOpRet;
		if (movedItem.sNum != 0)
			return enumKBACT_ERROR_FULL;

		return enumKBACT_SUCCESS;
	}

	static bool PersistStallAssetsTransaction(CCharacter& buyer, CCharacter& seller, DWORD transferredBoatID = 0, DWORD transferredBoatOwnerID = 0)
	{
		if (!game_db.BeginTran())
			return false;

		bool saved = seller.SaveAssets() && buyer.SaveAssets();
		if (saved && transferredBoatID != 0)
			saved = game_db.SaveBoatTempData(transferredBoatID, transferredBoatOwnerID, 0) != FALSE;

		if (!saved)
		{
			game_db.RollBack();
			return false;
		}

		if (!game_db.CommitTran())
		{
			game_db.RollBack();
			return false;
		}

		return true;
	}

	static void CopyStallText(char* dest, size_t destSize, const char* src, const char* context)
	{
		if (dest == nullptr || destSize == 0)
		{
			ToLogService("errors", LogLevel::Error, "stall text copy failed: invalid destination, context={}", context);
			return;
		}

		const errno_t copyResult = strncpy_s(dest, destSize, src ? src : "", _TRUNCATE);
		if (copyResult == STRUNCATE)
		{
			ToLogService("errors", LogLevel::Warning, "stall text truncated, context={}", context);
			return;
		}

		if (copyResult != 0)
		{
			dest[0] = '\0';
			ToLogService("errors", LogLevel::Error, "stall text copy failed, context={}", context);
		}
	}

	CStallData::CStallData(dbc::uLong lSize)
		: PreAllocStru(1)
	{
		Clear();
	}

	CStallData::~CStallData()
	{
	}

	void CStallData::Clear()
	{
		m_byNum = 0;
		memset( &m_Goods, 0, sizeof(STALL_GOODS)*ROLE_MAXNUM_STALL_GOODS );
	}

	// CStallSystem implemented

	CStallSystem::CStallSystem()
	{
	}

	CStallSystem::~CStallSystem()
	{
	}

	void CStallSystem::StartStall( CCharacter& staller, const net::msg::CmStallInfoMessage& msg )
	{
		if (!staller.IsLiveing()){
			return;
		}
		if( staller.GetPlayer()->IsLuanchOut() )
		{
			//staller.SystemNotice( "" );
			staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00001) );
			return;
		}

		if( staller.GetTradeData() )
		{
			//staller.SystemNotice( "" );
			staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00001) );
			return;
		}

        if(staller.HasTradeAction())
        {
            staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00002) );
			return;
        }

		if( staller.GetBoat() )
		{
			//staller.SystemNotice( "" );
			staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00003));
			return;
		}

		if( staller.m_CKitbag.IsLock() || !staller.GetActControl(enumACTCONTROL_ITEM_OPT) )
		{
			//staller.SystemNotice( "" );
			staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00004));
			return;
		}

        if( staller.m_CKitbag.IsPwdLocked() )
        {
            //staller.SystemNotice( "" );
			staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00005));
			return;
        }

		//add by ALLEN 2007-10-16
		if( staller.IsReadBook() )
        {
           // staller.SystemNotice( "" );
			 staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00006) );
			return;
        }

		BYTE byStallNum = staller.GetStallNum();
		if( byStallNum == 0 || byStallNum > ROLE_MAXNUM_STALL_GOODS )
		{
			//staller.SystemNotice( "" );
			staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00007) );
			return;
		}

		char szLog[2046] = "";
		char szTemp[128] = "";
		const std::string& pszName = msg.name;
		if( pszName.empty() )
		{
			//staller.SystemNotice( "" );
			staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00008) );
			return;
		}

		if (msg.num <= 0 || msg.num > byStallNum || msg.num > ROLE_MAXNUM_STALL_GOODS ||
			msg.items.size() < static_cast<size_t>(msg.num))
		{
			staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00014), staller.GetName(), static_cast<int>(msg.num) );
			ToLogService("store", LogLevel::Error, "start to stallcharacter{}submit goods data over range[{}]", staller.GetName(), msg.num );
			return;
		}

		// NPC add by ryan wang 2006 03 23----------------
		SubMap *pMap = staller.GetSubMap(); 

		if(!pMap)
		{
			//staller.SystemNotice( "" );
			staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00010) );
			return;
		}
		else
		{
			if(!(pMap->GetMapRes()->CanStall()))
			{
				//staller.SystemNotice( "" );
				staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00011) );
				return;

			}
			if (g_Config.m_bBlindChaos && staller.IsPKSilver())
			{
				staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00011) );
				return;
			}
		}
	
		int r = 150; // 3
		int x = staller.GetPos().x;
		int y = staller.GetPos().y;
		unsigned long	ulMinDist2 = r * r;
		CCharacter	*pCTempCha = NULL;
		Long	lRangeB[] = {x, y, 0};
		Long	lRangeE[] = {enumRANGE_TYPE_CIRCLE, r};
		SubMap::RangeSearchContext rangeContext;
		pMap->BeginSearchInRange(rangeContext, lRangeB, lRangeE);


		 /*
		while (pCTempCha = pMap->GetNextCharacterInRange(rangeContext))
		{
			if(pCTempCha->IsNpc())
			{
				//staller.SystemNotice( "" );
				staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00012) );
				return;
			}
			if(pCTempCha->IsPlayerCha())
			{
				if (pCTempCha->GetStallData())
				{
					if (pCTempCha->m_CSkillBag.GetSkillContByID(241)->chLv == 3) {
						staller.SystemNotice("You are stalling too close to a Stall Level 3!");
						return;
					}
					else {
						break;
					}
				}
			}
		}
		
		x = staller.GetPos().x;
		y = staller.GetPos().y;
		pMap = NULL;
		pMap = staller.GetSubMap();
		lRangeE[0] = enumRANGE_TYPE_CIRCLE;
		lRangeE[1] = 200;
		lRangeB[0] = x;
		lRangeB[1] = y;
		lRangeB[2] = 0;
		pCTempCha = NULL;
		*/
		while (pCTempCha = pMap->GetNextCharacterInRange(rangeContext))
		{
			if (pCTempCha->IsNpc())
			{
				//staller.SystemNotice( "" );
				staller.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00012));
				return;
			}
			if (pCTempCha->IsPlayerCha())
			{
				if (pCTempCha->GetStallData())
				{
					staller.SystemNotice("You are stalling too close to other player's stall!");
					return;
				}
			}
		}

		CStallData* pData = g_pGameApp->m_StallDataHeap.Get();
		if (!pData)
		{
			staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00009) );
			return;
		}






		//-------------------------------------------------------------

		CopyStallText(pData->m_szName, sizeof(pData->m_szName), pszName.c_str(), "StartStall.m_szName");
		if (_snprintf_s(szLog, sizeof(szLog), _TRUNCATE, RES_STRING(GM_CHARSTALL_CPP_00013), staller.GetName()) < 0) szLog[0] = '\0';
		pData->m_byNum = static_cast<BYTE>(msg.num);
		if( pData->m_byNum == 0 || pData->m_byNum > byStallNum )
		{
			pData->Free();
			//staller.SystemNotice( "%s[%d]", staller.GetName(), pData->m_byNum );
			staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00014), staller.GetName(), pData->m_byNum );
			//LG( "stall_error", "%s[%d]", staller.GetName(), pData->m_byNum );
			ToLogService("store", LogLevel::Error, "start to stallcharacter{}submit goods data over range[{}]", staller.GetName(), pData->m_byNum );
			return;
		}

		if (_snprintf_s(szTemp, sizeof(szTemp), _TRUNCATE, RES_STRING(GM_CHARSTALL_CPP_00015), pData->m_byNum) < 0) szTemp[0] = '\0';
		if (strncat_s(szLog, sizeof(szLog), szTemp, _TRUNCATE) != 0)
		{
			ToLogService("errors", "stall log header append overflow");
		}

		for( BYTE i = 0;i < pData->m_byNum; i++ )
		{

			if (msg.items[i].grid < 0 || msg.items[i].grid > 255 ||
				msg.items[i].index < 0 || msg.items[i].index > 255 ||
				msg.items[i].count < 0 || msg.items[i].count > 255 ||
				msg.items[i].money < 0 || static_cast<unsigned long long>(msg.items[i].money) > 0xFFFFFFFFULL)
			{
				pData->Free();
				staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00014), staller.GetName(), pData->m_byNum );
				ToLogService("store", LogLevel::Error, "start to stallcharacter{}submit invalid raw goods data", staller.GetName());
				return;
			}

			int grid = static_cast<short>(msg.items[i].grid);
			DWORD gold = static_cast<DWORD>(msg.items[i].money);
			int count = static_cast<BYTE>(msg.items[i].count);
			int index = static_cast<short>(msg.items[i].index);

			//validation for item stall.
			if (gold > kBarterPriceBase){
				int barterQuantity = 0;
				int barterItemID = 0;
				CItemRecord* pInfo = nullptr;
				if (!DecodeBarterPrice(gold, barterQuantity, barterItemID, pInfo))
				{
					pData->Free();
					staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00017) );
					ToLogService("store", LogLevel::Error, "start to stallcharacter{}submit invalid barter price[{}]", staller.GetName(), gold);
					return;
				}
			}

			pData->m_Goods[i].byGrid  = grid;
			pData->m_Goods[i].dwMoney = gold;
			pData->m_Goods[i].byCount = count;
			pData->m_Goods[i].byIndex = index;

			if( pData->m_Goods[i].byGrid >= byStallNum )
			{
				pData->Free();
				//staller.SystemNotice( "%sGRID[%d]", staller.GetName(), pData->m_Goods[i].byGrid );
				staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00016), staller.GetName(), pData->m_Goods[i].byGrid );
				//LG( "stall_error", "%sGRID[%d]", staller.GetName(), pData->m_Goods[i].byGrid );
				ToLogService("store", LogLevel::Error, "start to stallcharacter{}submit goods data index over rangeGRID[{}]", staller.GetName(), pData->m_Goods[i].byGrid );
				return;
			}

			__int64 n64Temp = (__int64)(pData->m_Goods[i].dwMoney) * pData->m_Goods[i].byCount;
			if (n64Temp > MAX_STALL_MONEY && pData->m_Goods[i].dwMoney <= 2000000000)
			{
				pData->Free();
				//staller.SystemNotice( "" );
				staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00017) );
				return;
			}

			//
			if( staller.m_CKitbag.HasItem( pData->m_Goods[i].byIndex ) )
			{
				pData->m_Goods[i].sItemID = staller.m_CKitbag.GetID( pData->m_Goods[i].byIndex );
			}
			else
			{
				/*staller.SystemNotice( "%sID[%d]", staller.GetName(), pData->m_Goods[i].byIndex );
				ToLogService("common", "{}ID[{}]", staller.GetName(), pData->m_Goods[i].byIndex);
				pData->Free();*/
				staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00018), staller.GetName(), pData->m_Goods[i].byIndex );
				ToLogService("store", LogLevel::Error, "start to stallcharacter{}submit data inexistence of stall goodsID[{}]", staller.GetName(), pData->m_Goods[i].byIndex );
				pData->Free();
				return;
			}
			
			pData->m_Goods[i].sItemID = staller.m_CKitbag.GetID( pData->m_Goods[i].byIndex );
			CItemRecord* pItem = (CItemRecord*)GetItemRecordInfo( pData->m_Goods[i].sItemID );
			if( pItem == NULL )
			{
				pData->Free();
				/*staller.SystemNotice( "IDID = %d", pData->m_Goods[i].sItemID );
				ToLogService("common", "IDID = {}", pData->m_Goods[i].sItemID);*/
				staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00019), pData->m_Goods[i].sItemID );
				ToLogService("store", LogLevel::Error, "start to stallres ID errorcannot find this res informationID = {}", pData->m_Goods[i].sItemID );
				return;
			}
			::SItemGrid*	grid2	=	staller.m_CKitbag.GetGridContByID(	pData->m_Goods[i].byIndex	);

			if(	grid2	&&	grid2->dwDBID	)
			{
				pData->Free();
				staller.SystemNotice(	"Item %s is bind, cannot be sold!",	pItem->szName.c_str()	);
				return;
			}
			if( !pItem->chIsTrade || !staller.m_CKitbag.GetGridContByID(pData->m_Goods[i].byIndex)->GetInstAttr(ITEMATTR_TRADABLE))
			{
				pData->Free();
				/*staller.SystemNotice( "%s", pItem->szName );
				ToLogService("common", "{}", pItem->szName);*/
				staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00020), pItem->szName.c_str() );
				ToLogService("store", LogLevel::Error, "start to stallres{}cannot trade", pItem->szName );
				return;
			}

			if( pData->m_Goods[i].byCount == 0 )
			{
				pData->m_Goods[i].byCount = 1;
			}

			if( staller.m_CKitbag.GetNum( pData->m_Goods[i].byIndex ) < pData->m_Goods[i].byCount )
			{
				/*staller.SystemNotice( "%sID[%d]", staller.GetName(), pData->m_Goods[i].byIndex );
				ToLogService("common", "{}ID[{}]", staller.GetName(), pData->m_Goods[i].byIndex);
				pData->Free();*/
				staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00021), staller.GetName(), pData->m_Goods[i].byIndex );
				ToLogService("store", LogLevel::Error, "start to stallcharacter{}submit res of staller number errorID[{}]", staller.GetName(), pData->m_Goods[i].byIndex );
				pData->Free();
				return;
			}

			//
			for( BYTE j = 0; j < i + 1; j++ )
			{
				if( i == j ) continue;
				if( pData->m_Goods[j].byGrid == pData->m_Goods[i].byGrid || 
					pData->m_Goods[j].byIndex == pData->m_Goods[i].byIndex )
				{
					pData->Free();
					/*staller.SystemNotice( "%sID[%d]", staller.GetName(), pData->m_Goods[i].byGrid );
					ToLogService("common", "{}ID[{}]", staller.GetName(), pData->m_Goods[i].byGrid);*/
					staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00022), staller.GetName(), pData->m_Goods[i].byGrid );
					ToLogService("store", LogLevel::Error, "start to stallcharacter{}repeat submit res of staller data indexID[{}]", staller.GetName(), pData->m_Goods[i].byGrid );
					return;
				}
			}

			if( pItem->sType == enumItemTypeBoat )
			{
				DWORD dwBoatID = staller.m_CKitbag.GetDBParam( enumITEMDBP_INST_ID, pData->m_Goods[i].byIndex );
				CCharacter* pBoat = staller.GetPlayer()->GetBoat( dwBoatID );
				if( !pBoat )
				{
					/*staller.SystemNotice( "ID[0x%X]", dwBoatID );
					ToLogService("common", "ID[0x{:X}]", dwBoatID);*/
staller.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00023), dwBoatID);
ToLogService("store", LogLevel::Error, "start to stallit cannot find the information of the boat that captain to confirm in this tradeID[0x{:X}]", dwBoatID);
pData->Free();
return;
				}
				else
				{
					if (_snprintf_s(szTemp, sizeof(szTemp), _TRUNCATE, RES_STRING(GM_CHARSTALL_CPP_00024), pData->m_Goods[i].byCount, pBoat->GetName(), pData->m_Goods[i].byCount, dwBoatID) < 0) szTemp[0] = '\0';
				}
			}
			else
			{
				if (_snprintf_s(szTemp, sizeof(szTemp), _TRUNCATE, RES_STRING(GM_CHARSTALL_CPP_00025), pData->m_Goods[i].byCount, pItem->szName.c_str(), pData->m_Goods[i].dwMoney) < 0) szTemp[0] = '\0';
			}
			if (strncat_s(szLog, sizeof(szLog), szTemp, _TRUNCATE) != 0)
			{
				ToLogService("errors", "stall log item append overflow");
			}
		}

		ToLogService("trade", "[CHA_VENDOR] {} : {}", staller.GetName(), szLog);
		staller.SetStallData(pData);
		staller.StallAction();
		staller.SetStallName(pData->m_szName);
		staller.SynStallName();
		staller.m_CKitbag.Lock();
		//staller.SystemNotice( "" );
		staller.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00026));

		//  :   
		auto wpk = net::msg::serialize(net::msg::McStallSuccessMessage{staller.GetID()});
		staller.ReflectINFof(&staller, wpk);
	}

	void CStallSystem::CloseStall(CCharacter& staller)
	{
		if (!staller.GetStallData()) return;

		staller.StallAction(false);
		staller.SetStallName("");
		staller.m_CKitbag.UnLock();
		staller.GetStallData()->Free();
		staller.SetStallData(NULL);
		//staller.SystemNotice( "" );
		staller.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00027));

		//  :   
		auto packet = net::msg::serialize(net::msg::McStallCloseMessage{staller.GetID()});
		staller.NotiChgToEyeshot( packet );
	}

	void CStallSystem::OpenStall(CCharacter& character, const net::msg::CmStallOpenMessage& msg)
	{
		if (character.GetBoat())
		{
			//character.SystemNotice( "" );
			character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00028));
			return;
		}

		if (character.GetTradeData())
		{
			//character.SystemNotice( "" );
			character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00029));
			return;
		}

		if (character.GetPlayer()->IsLuanchOut())
		{
			//character.SystemNotice( "" );
			character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00030));
			return;
		}

		SubMap* pMap = character.GetSubMap();
		if (!pMap)
		{
			return;
		}

		DWORD dwCharID = static_cast<DWORD>(msg.charId);
		CCharacter* pStaller = pMap->FindCharacter(dwCharID, character.GetShape().centre);
		if (!pStaller)
		{
			return;
		}

		if (pStaller->GetStallData())
		{
			SyncData(character, *pStaller);
		}
		else
		{
			//character.SystemNotice( "%s", pStaller->GetName() );
			character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00031), pStaller->GetName());
		}
	}
	
	void CStallSystem::SearchItem(CCharacter& ply, int itemID){
		//    ,    (count  )
		struct StallResult {
			const char* name;
			const char* stallName;
			char location[32];
			DWORD count;
			DWORD cost;
		};
		std::vector<StallResult> results;

		CCharacter * pCha;
		SubMap* map = ply.GetSubMap();
		if (!map)
		{
			return;
		}
		map->BeginGetPlyCha();
		while ((pCha = map->GetNextPlyCha())){
			if (results.size() >= 255){
				break;
			}

			if (pCha->IsPlayerCha() && pCha->IsLiveing()){
				CStallData* pData = pCha->GetStallData();
				if (pData){
					for (BYTE i = 0; i < pData->m_byNum; ++i){
						if (pData->m_Goods[i].sItemID == itemID){
							StallResult r;
							r.name = pCha->GetName();
							r.stallName = pCha->GetStallName();
							if (_snprintf_s(r.location, sizeof(r.location), _TRUNCATE, "%d,%d", (int)pCha->GetPos().x/100, (int)pCha->GetPos().y/100) < 0) r.location[0] = '\0';
							r.count = pData->m_Goods[i].byCount;
							r.cost = pData->m_Goods[i].dwMoney;
							results.push_back(r);

							if (results.size() >= 255){
								break;
							}
						}
					}
				}

			}
		}

		net::msg::McShowStallSearchMessage stallMsg;
		for (auto& r : results) {
			stallMsg.entries.push_back({r.name, r.stallName, r.location,
				static_cast<int64_t>(r.count), static_cast<int64_t>(r.cost)});
		}
		auto WtPk = net::msg::serialize(stallMsg);
		ply.ReflectINFof(&ply, WtPk);
	}

	void CStallSystem::BuyGoods( CCharacter& character, const net::msg::CmStallBuyMessage& msg )
	{
		CPlayer* pBuyerPlayer = character.GetPlayer();
		if (!pBuyerPlayer || !pBuyerPlayer->IsValid())
		{
			return;
		}

		if( character.m_CKitbag.IsPwdLocked())
		{
			//character.SystemNotice( "," );
			character.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00032) );
			return;
		}

		//add by ALLEN 2007-10-16
		if( character.IsReadBook())
		{
			//character.SystemNotice( "," );
			character.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00033) );
			return;
		}

		if( character.GetBoat() )
		{
			//character.SystemNotice( "" );
			character.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00028) );
			return;
		}

		if( character.GetTradeData() )
		{
			//character.SystemNotice( "" );
			character.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00029) );
			return;
		}

		if( pBuyerPlayer->IsLuanchOut() )
		{
			//character.SystemNotice( "" );
			character.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00030) );
			return;
		}

		if( character.m_CKitbag.IsFull() )
		{
			//character.SystemNotice( "" );
			character.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00034) );
			return;
		}

		SubMap* pMap = character.GetSubMap();
		if (!pMap)
		{
			return;
		}

		DWORD dwCharID = static_cast<DWORD>(msg.charId);
		CCharacter* pStaller = pMap->FindCharacter( dwCharID, character.GetShape().centre );
		if( !pStaller || !pStaller->GetStallData() )
		{
			return;
		}
		if (pStaller == &character)
		{
			return;
		}

		CPlayer* pSellerPlayer = pStaller->GetPlayer();
		if (!pSellerPlayer || !pSellerPlayer->IsValid())
		{
			return;
		}

		StallCommandLockPair commandLocks(pBuyerPlayer, pSellerPlayer);
		if (!commandLocks.Locked())
		{
			return;
		}

		if (!pBuyerPlayer->IsValid() || !pSellerPlayer->IsValid() || pStaller->GetPlayer() != pSellerPlayer || !pStaller->GetStallData())
		{
			return;
		}

		BYTE byGrid = static_cast<BYTE>(msg.index);
		BYTE byCount = static_cast<BYTE>(msg.count);
		if( byCount == 0 )
		{
			return;
		}

		CStallData* pData = pStaller->GetStallData();
		BYTE byIndex = -1;
		for( BYTE i = 0; i < pData->m_byNum; ++i )
		{
			if( pData->m_Goods[i].byGrid == byGrid )
			{
				byIndex = i;
				break;
			}
		}

		if( byIndex == BYTE(-1) )
		{
			//character.SystemNotice( "" );
			character.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00035));
			return;
		}

		if( byCount > pData->m_Goods[byIndex].byCount )
		{
			byCount = pData->m_Goods[byIndex].byCount;
		}
		if (byCount == 0)
		{
			return;
		}

		if (pData->m_Goods[byIndex].dwMoney > kBarterPriceBase){
			int quantity = 0;
			int itemID = 0;
			CItemRecord* pInfo = nullptr;
			if (!DecodeBarterPrice(pData->m_Goods[byIndex].dwMoney, quantity, itemID, pInfo))
			{
				character.SystemNotice("Invalid Item.");
				return;
			}
			if (itemID <= 0 || itemID > SHRT_MAX)
			{
				character.SystemNotice("Invalid Item.");
				return;
			}
			if (!pInfo->chIsTrade || pInfo->sType == 43){
				character.SystemNotice("Invalid Item.");
				return;
			}

			if (msg.gridId < 0 || msg.gridId >= character.m_CKitbag.GetCapacity())
			{
				character.SystemNotice("Please drag over the item you are using to trade.");
				return;
			}
			Short paymentSlot = static_cast<Short>(msg.gridId);
			SItemGrid* pSItem = character.GetItem2(2, paymentSlot);
			const int totalPayment = quantity * static_cast<int>(byCount);
			if (!pSItem || pSItem->sID != itemID || pSItem->sNum < totalPayment)
			{
				character.SystemNotice("Please drag over the item you are using to trade.");
				return;
			}
			if (!pSItem->GetInstAttr(ITEMATTR_TRADABLE)) {
				character.SystemNotice("Item is untradable!");
				return;
			}

			CKitbag originalBuyerBag = character.m_CKitbag;
			CKitbag originalSellerBag = pStaller->m_CKitbag;
			CKitbag stagedBuyerBag = originalBuyerBag;
			CKitbag stagedSellerBag = originalSellerBag;
			stagedSellerBag.UnLock();
			stagedBuyerBag.SetChangeFlag(false);
			stagedSellerBag.SetChangeFlag(false);

			SItemGrid lastSellerItem;
			for (int i = 0; i < byCount; i++)
			{
				Short sStageRet = StageKitbagMove(&character, stagedSellerBag,
					pData->m_Goods[byIndex].byIndex, 1, stagedBuyerBag, defKITBAG_DEFPUSH_POS,
					pData->m_Goods[byIndex].sItemID, &lastSellerItem);
				if (sStageRet != enumKBACT_SUCCESS)
				{
					character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00044), pStaller->GetName(), pData->m_Goods[byIndex].byIndex);
					ToLogService("store", LogLevel::Error, "stall barter staging failed: seller item move rejected. seller={}, buyer={}, item_id={}, count={}, ret={}",
						pStaller->GetName(), character.GetName(), pData->m_Goods[byIndex].sItemID, static_cast<int>(byCount), static_cast<int>(sStageRet));
					return;
				}

				SItemGrid movedPayment;
				sStageRet = StageKitbagMove(pStaller, stagedBuyerBag,
					paymentSlot, static_cast<Short>(quantity), stagedSellerBag, defKITBAG_DEFPUSH_POS,
					static_cast<Short>(itemID), &movedPayment);
				if (sStageRet != enumKBACT_SUCCESS)
				{
					if (sStageRet == enumKBACT_ERROR_FULL)
						character.SystemNotice("The sellers inventory is full.");
					else
						character.SystemNotice("Please drag over the item you are using to trade.");
					ToLogService("store", LogLevel::Error, "stall barter staging failed: buyer payment move rejected. seller={}, buyer={}, payment_item_id={}, quantity={}, count={}, ret={}",
						pStaller->GetName(), character.GetName(), itemID, quantity, static_cast<int>(byCount), static_cast<int>(sStageRet));
					return;
				}
			}

			stagedSellerBag.Lock();
			character.m_CKitbag = stagedBuyerBag;
			pStaller->m_CKitbag = stagedSellerBag;

			if (!PersistStallAssetsTransaction(character, *pStaller))
			{
				character.m_CKitbag = originalBuyerBag;
				pStaller->m_CKitbag = originalSellerBag;
				character.SynKitbagNew(enumSYN_KITBAG_TRADE);
				pStaller->SynKitbagNew(enumSYN_KITBAG_TRADE);
				character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00045));
				ToLogService("store", LogLevel::Error, "stall barter persistence failed; memory rolled back. seller={}, buyer={}, item_id={}, payment_item_id={}, count={}",
					pStaller->GetName(), character.GetName(), pData->m_Goods[byIndex].sItemID, itemID, static_cast<int>(byCount));
				return;
			}

			pData->m_Goods[byIndex].byCount -= byCount;
			character.SynAttr(enumATTRSYN_TRADE);
			character.SyncBoatAttr(enumATTRSYN_TRADE);
			character.SynKitbagNew(enumSYN_KITBAG_TRADE);
			pStaller->SynAttr(enumATTRSYN_TRADE);
			pStaller->SyncBoatAttr(enumATTRSYN_TRADE);
			pStaller->SynKitbagNew(enumSYN_KITBAG_TRADE);
			DelGoods(*pStaller, pData->m_Goods[byIndex].byGrid, byCount);
			pStaller->RefreshNeedItem(lastSellerItem.sID);
			character.RefreshNeedItem(lastSellerItem.sID);
		}
		else{


			__int64 n64Temp = (__int64)(pData->m_Goods[byIndex].dwMoney) * byCount;
			if (n64Temp > MAX_STALL_MONEY)
			{
				//character.SystemNotice( "" );
				character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00036));
				return;
			}

			DWORD buyerMoney = 0;
			DWORD sellerMoney = 0;
			if (!ReadStallMoney(character, buyerMoney, "stall buy buyer") ||
				!ReadStallMoney(*pStaller, sellerMoney, "stall buy seller"))
			{
				return;
			}
			const DWORD totalPrice = static_cast<DWORD>(n64Temp);
			DWORD sellerMoneyAfter = 0;
			if (!AddStallMoney(sellerMoney, totalPrice, sellerMoneyAfter, pStaller->GetName()))
			{
				character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00036));
				return;
			}

			if (totalPrice > buyerMoney)
			{
				//character.SystemNotice( "" );
				character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00037));
				return;
			}

			CKitbag& Bag = pStaller->m_CKitbag;
			if (!Bag.HasItem(pData->m_Goods[byIndex].byIndex))
			{
				/*character.SystemNotice( "ID[%d]", pData->m_Goods[byIndex].byIndex );
				ToLogService("common", "ID[{}]", pData->m_Goods[byIndex].byIndex);*/
				character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00038), pData->m_Goods[byIndex].byIndex);
				ToLogService("store", LogLevel::Error, "errorthe res is inexistent that you want to buyID[{}]", pData->m_Goods[byIndex].byIndex);
				return;
			}

			if (Bag.GetNum(pData->m_Goods[byIndex].byIndex) < byCount)
			{
				/*character.SystemNotice( "ID[%d]", pData->m_Goods[byIndex].byIndex );
				ToLogService("common", "ID[{}]", pData->m_Goods[byIndex].byIndex);*/
				character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00039), pData->m_Goods[byIndex].byIndex);
				ToLogService("store", LogLevel::Error, "inside errorthe res number error that you want to buyID[{}]", pData->m_Goods[byIndex].byIndex);
				return;
			}

			if (Bag.GetID(pData->m_Goods[byIndex].byIndex) != pData->m_Goods[byIndex].sItemID)
			{
				/*character.SystemNotice( "IDIDID0[%d], ID1[%d]",
					Bag.GetID( pData->m_Goods[byIndex].byIndex ), pData->m_Goods[byIndex].sItemID );
					ToLogService("common", "IDIDID0[{}], ID1[{}]", Bag.GetID( pData->m_Goods[byIndex].byIndex ), pData->m_Goods[byIndex].sItemID);*/
				character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00040),
					Bag.GetID(pData->m_Goods[byIndex].byIndex), pData->m_Goods[byIndex].sItemID);
				ToLogService("store", LogLevel::Error, "inside errorthe res ID in backpack differ with stall information IDID0[{}], ID1[{}]",
					Bag.GetID(pData->m_Goods[byIndex].byIndex), pData->m_Goods[byIndex].sItemID);
				return;
			}

			CItemRecord* pItem = (CItemRecord*)GetItemRecordInfo(pData->m_Goods[byIndex].sItemID);
			if (pItem == NULL)
			{
				//character.SystemNotice( "IDID = %d", pData->m_Goods[byIndex].sItemID );
				character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00041), pData->m_Goods[byIndex].sItemID);
				return;
			}

			if (pItem->sType == enumItemTypeBoat && character.GetPlayer()->GetNumBoat() >= MAX_CHAR_BOAT)
			{
				//character.SystemNotice( "" );
				character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00042));
				return;
			}
			if (pItem->sType == enumItemTypeBoat && byCount != 1)
			{
				character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00042));
				return;
			}

			CCharacter* pBoat = NULL;
			if (pItem->sType == enumItemTypeBoat)
			{
				const DWORD dwBoatID = static_cast<DWORD>(Bag.GetDBParam(enumITEMDBP_INST_ID, pData->m_Goods[byIndex].byIndex));
				pBoat = pStaller->GetPlayer()->GetBoat(dwBoatID);
				if (!pBoat)
				{
					pStaller->SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00046), dwBoatID);
					character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00046), dwBoatID);
					ToLogService("store", LogLevel::Error, "Stall:it cannot find boat information that captain confirm in tradeID[0x{:X}]", dwBoatID);
					return;
				}

				if (!game_db.SaveBoat(*pBoat, enumSAVE_TYPE_OFFLINE))
				{
					pStaller->SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00049), pBoat->GetName(), dwBoatID);
					ToLogService("store", LogLevel::Error, "BuyGoods:boat data save failedboat{}ID[0x{:X}]", pBoat->GetName(), dwBoatID);
					return;
				}
			}

			CKitbag originalBuyerBag = character.m_CKitbag;
			CKitbag originalSellerBag = pStaller->m_CKitbag;
			const Long originalBuyerMoney = character.getAttr(ATTR_GD);
			const Long originalSellerMoney = pStaller->getAttr(ATTR_GD);
			auto restoreStallState = [&]() {
				character.m_CKitbag = originalBuyerBag;
				pStaller->m_CKitbag = originalSellerBag;
				character.setAttr(ATTR_GD, originalBuyerMoney);
				pStaller->setAttr(ATTR_GD, originalSellerMoney);
			};

			CKitbag stagedBuyerBag = originalBuyerBag;
			CKitbag stagedSellerBag = originalSellerBag;
			stagedSellerBag.UnLock();
			stagedBuyerBag.SetChangeFlag(false);
			stagedSellerBag.SetChangeFlag(false);

			SItemGrid movedSellerItem;
			Short sStageRet = StageKitbagMove(&character, stagedSellerBag,
				pData->m_Goods[byIndex].byIndex, byCount, stagedBuyerBag, defKITBAG_DEFPUSH_POS,
				pData->m_Goods[byIndex].sItemID, &movedSellerItem);
			if (sStageRet != enumKBACT_SUCCESS)
			{
				if (sStageRet == enumKBACT_ERROR_FULL)
					character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00043));
				else
					character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00044), pStaller->GetName(), pData->m_Goods[byIndex].byIndex);
				ToLogService("store", LogLevel::Error, "stall gold staging failed. seller={}, buyer={}, item_id={}, count={}, ret={}",
					pStaller->GetName(), character.GetName(), pData->m_Goods[byIndex].sItemID, static_cast<int>(byCount), static_cast<int>(sStageRet));
				return;
			}

			pStaller->m_CChaAttr.ResetChangeFlag();
			pStaller->SetBoatAttrChangeFlag(false);
			character.m_CChaAttr.ResetChangeFlag();
			character.SetBoatAttrChangeFlag(false);

			stagedSellerBag.Lock();
			character.m_CKitbag = stagedBuyerBag;
			pStaller->m_CKitbag = stagedSellerBag;
			character.setAttr(ATTR_GD, buyerMoney - totalPrice);
			pStaller->setAttr(ATTR_GD, sellerMoneyAfter);

			char szLog[128] = "";
			char szNotice[255] = "";
			DWORD transferredBoatID = 0;
			bool boatTransferred = false;

			if (pItem->sType == enumItemTypeBoat)
			{
				transferredBoatID = static_cast<DWORD>(movedSellerItem.GetDBParam(enumITEMDBP_INST_ID));
				if (_snprintf_s(szLog, sizeof(szLog), _TRUNCATE, RES_STRING(GM_CHARSTALL_CPP_00048), pBoat->GetName(), transferredBoatID) < 0) szLog[0] = '\0';

				if (!pStaller->BoatTransferTo(character, transferredBoatID))
				{
					/*pStaller->SystemNotice( "%sID[0x%X]", pStaller->GetName(), (DWORD)Grid.GetDBParam( enumITEMDBP_INST_ID ) );
					character.SystemNotice( "%sID[0x%X]", pStaller->GetName(), (DWORD)Grid.GetDBParam( enumITEMDBP_INST_ID ) );
					ToLogService("common", "{}ID[0x{:X}]", pStaller->GetName(), (DWORD)Grid.GetDBParam( enumITEMDBP_INST_ID ));*/
					pStaller->SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00050), pStaller->GetName(), transferredBoatID);
					character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00050), pStaller->GetName(), transferredBoatID);
					ToLogService("store", LogLevel::Error, "stall boat ownership transfer failed from {} to {} ID[0x{:X}]",
						pStaller->GetName(), character.GetName(), transferredBoatID);
					restoreStallState();
					return;
				}
				boatTransferred = true;
			}
			else
			{
				if (_snprintf_s(szLog, sizeof(szLog), _TRUNCATE, RES_STRING(GM_CHARSTALL_CPP_00051), pItem->szName.c_str()) < 0) szLog[0] = '\0';
			}

			if (!PersistStallAssetsTransaction(character, *pStaller, transferredBoatID, pBuyerPlayer->GetDBChaId()))
			{
				if (boatTransferred)
					character.BoatTransferTo(*pStaller, transferredBoatID);
				restoreStallState();
				character.SynKitbagNew(enumSYN_KITBAG_TRADE);
				pStaller->SynKitbagNew(enumSYN_KITBAG_TRADE);
				character.SynAttr(enumATTRSYN_TRADE);
				pStaller->SynAttr(enumATTRSYN_TRADE);
				if (transferredBoatID != 0)
				{
					pStaller->SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00053), character.GetName(), transferredBoatID);
					character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00053), character.GetName(), transferredBoatID);
				}
				else
				{
					character.SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00045));
				}
				ToLogService("store", LogLevel::Error, "stall gold persistence failed; memory rolled back. seller={}, buyer={}, item_id={}, count={}, boat_id={}",
					pStaller->GetName(), character.GetName(), pData->m_Goods[byIndex].sItemID, static_cast<int>(byCount), transferredBoatID);
				return;
			}

			//
			pData->m_Goods[byIndex].byCount -= byCount;
			character.SynAttr(enumATTRSYN_TRADE);
			character.SyncBoatAttr(enumATTRSYN_TRADE);
			/*pStaller->SystemNotice( "%s%d%s%d%d%d", character.GetName(), byCount, pItem->szName,
				byCount * pData->m_Goods[byIndex].dwMoney, pData->m_Goods[byIndex].dwMoney, pStaller->getAttr( ATTR_GD ) );*/

			CFormatParameter param(6);
			param.setString(0, character.GetName());
			param.setLong(1, byCount);
			param.setString(2, pItem->szName.c_str());
			param.setLong(3, totalPrice);
			param.setLong(4, pData->m_Goods[byIndex].dwMoney);
			param.setLong(5, (long)pStaller->getAttr(ATTR_GD));

			RES_FORMAT_STRING(GM_CHARSTALL_CPP_00052, param, szNotice);



			pStaller->SystemNotice(szNotice);

			pStaller->SynAttr(enumATTRSYN_TRADE);
			pStaller->SyncBoatAttr(enumATTRSYN_TRADE);
			pStaller->SynKitbagNew(enumSYN_KITBAG_TRADE);
			DelGoods(*pStaller, pData->m_Goods[byIndex].byGrid, byCount);

			//
			pStaller->RefreshNeedItem(movedSellerItem.sID);
			character.RefreshNeedItem(movedSellerItem.sID);

			// The two parameters are different
			param.setString(0, pStaller->GetName());
			param.setLong(5, (long)character.getAttr(ATTR_GD));
			RES_FORMAT_STRING(GM_CHARSTALL_CPP_00054, param, szNotice);
			character.SystemNotice(szNotice);

			character.SynKitbagNew(enumSYN_KITBAG_TRADE);

			char szTemp[1024] = "";
			if (_snprintf_s(szTemp, sizeof(szTemp), _TRUNCATE, RES_STRING(GM_CHARSTALL_CPP_00055),
				szLog, pData->m_Goods[byIndex].dwMoney, byCount, totalPrice,
				pStaller->getAttr(ATTR_GD), character.getAttr(ATTR_GD)) < 0) szTemp[0] = '\0';
			ToLogService("trade", "[CHA_VENDOR] {} -> {} : {}", pStaller->GetName(), character.GetName(), szTemp);
		}
		// Update the stall items information
		if( pData->m_Goods[byIndex].byCount == 0 )
		{
			STALL_GOODS Goods[ROLE_MAXNUM_STALL_GOODS];
			memcpy( Goods, pData->m_Goods, sizeof(STALL_GOODS)*ROLE_MAXNUM_STALL_GOODS );
			memcpy( pData->m_Goods + byIndex, Goods + byIndex + 1, sizeof(STALL_GOODS)*(ROLE_MAXNUM_STALL_GOODS - byIndex - 1) );
			pData->m_byNum--;
		}

		// check if disconnect flag is true
		if (g_Config.m_bDiscStall)
		{
			if (pData->m_byNum == 0)
			{
				// check if player is in offline mode state
				Long pStallerId = pStaller->GetID();
				CPlayer* pStallPly = pStaller->GetPlayer();
				if (!pStallPly || !pStallPly->IsValid()) {
					return;
				}

				if (pStaller->IsOfflineMode()) {
					pStallPly->GetCtrlCha()->BreakAction();
					pStallPly->MisLogout();
					pStallPly->MisGooutMap();
					g_pGameApp->ReleaseGamePlayer(pStallPly);
				}
			}
		}
	}

	void CStallSystem::DelGoods( CCharacter& staller, BYTE byGrid, BYTE byCount )
	{
		//  :    
		auto packet = net::msg::serialize(net::msg::McStallDelGoodsMessage{staller.GetID(), (int64_t)byGrid, (int64_t)byCount});
		staller.NotiChgToEyeshot( packet );
	}

	void CStallSystem::SyncData( CCharacter& character, CCharacter& staller )
	{
		//  :   
		mission::CStallData* pData = staller.GetStallData();
		if( pData == NULL ) return;
		CKitbag& Bag = staller.m_CKitbag;

		net::msg::McStallSyncDataMessage stallMsg;
		stallMsg.stallerId = staller.GetID();
		stallMsg.num = pData->m_byNum;
		stallMsg.name = pData->m_szName;

		for( BYTE i = 0; i < pData->m_byNum; ++i )
		{
			net::msg::StallSyncGoodsEntry entry{};
			entry.grid = pData->m_Goods[i].byGrid;
			entry.itemId = pData->m_Goods[i].sItemID;
			entry.count = pData->m_Goods[i].byCount;
			entry.money = pData->m_Goods[i].dwMoney;

			CItemRecord* pItem = (CItemRecord*)GetItemRecordInfo( Bag.GetID( pData->m_Goods[i].byIndex ) );
			if( pItem == NULL )
			{
				staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00056),
					Bag.GetID( pData->m_Goods[i].byIndex ), pData->m_Goods[i].byIndex );
				character.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00056),
					Bag.GetID( pData->m_Goods[i].byIndex ), pData->m_Goods[i].byIndex );
				return;
			}

			entry.itemType = pItem->sType;
			entry.isBoat = (pItem->sType == enumItemTypeBoat);

			if( entry.isBoat )
			{
				CCharacter* pBoat = staller.GetPlayer()->GetBoat( (DWORD)Bag.GetDBParam( enumITEMDBP_INST_ID, pData->m_Goods[i].byIndex ) );
				if( pBoat )
				{
					entry.hasBoat = true;
					entry.boat = {
						std::string(pBoat->GetName()),
						static_cast<int64_t>((USHORT)pBoat->getAttr(ATTR_BOAT_SHIP)),
						static_cast<int64_t>((USHORT)pBoat->getAttr(ATTR_LV)),
						static_cast<int64_t>((long)pBoat->getAttr(ATTR_CEXP)),
						static_cast<int64_t>((long)pBoat->getAttr(ATTR_HP)),
						static_cast<int64_t>((long)pBoat->getAttr(ATTR_BMXHP)),
						static_cast<int64_t>((long)pBoat->getAttr(ATTR_SP)),
						static_cast<int64_t>((long)pBoat->getAttr(ATTR_BMXSP)),
						static_cast<int64_t>((long)pBoat->getAttr(ATTR_BMNATK)),
						static_cast<int64_t>((long)pBoat->getAttr(ATTR_BMXATK)),
						static_cast<int64_t>((long)pBoat->getAttr(ATTR_BDEF)),
						static_cast<int64_t>((long)pBoat->getAttr(ATTR_BMSPD)),
						static_cast<int64_t>((long)pBoat->getAttr(ATTR_BASPD)),
						static_cast<int64_t>((BYTE)pBoat->m_CKitbag.GetUseGridNum()),
						static_cast<int64_t>((BYTE)pBoat->m_CKitbag.GetCapacity()),
						static_cast<int64_t>((long)pBoat->getAttr(ATTR_BOAT_PRICE))
					};
				}
			}
			else
			{
				SItemGrid* pGridCont = Bag.GetGridContByID( pData->m_Goods[i].byIndex );
				if( !pGridCont )
				{
					staller.SystemNotice( RES_STRING(GM_CHARSTALL_CPP_00057), pData->m_Goods[i].byIndex );
					return;
				}
				entry.item.endure0 = pGridCont->sEndure[0];
				entry.item.endure1 = pGridCont->sEndure[1];
				entry.item.energy0 = pGridCont->sEnergy[0];
				entry.item.energy1 = pGridCont->sEnergy[1];
				entry.item.forgeLv = pGridCont->chForgeLv;
				entry.item.valid = pGridCont->IsValid() ? 1 : 0;
				entry.item.tradable = pGridCont->bItemTradable;
				entry.item.expiration = pGridCont->expiration;
				entry.item.forgeParam = pGridCont->GetDBParam(enumITEMDBP_FORGE);
				entry.item.instId = pGridCont->GetDBParam(enumITEMDBP_INST_ID);
				if( pGridCont->IsInstAttrValid() )
				{
					entry.item.hasInstAttr = true;
					for (int j = 0; j < defITEM_INSTANCE_ATTR_NUM; j++)
					{
						entry.item.instAttr[j][0] = pGridCont->sInstAttr[j][0];
						entry.item.instAttr[j][1] = pGridCont->sInstAttr[j][1];
					}
				}
			}
			stallMsg.goods.push_back(std::move(entry));
		}
		auto packet = net::msg::serialize(stallMsg);
		character.ReflectINFof( &staller, packet );
	}
}
