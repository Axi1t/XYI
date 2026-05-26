//=============================================================================
// FileName: Character.cpp
// Creater: ZhangXuedong
// Date: 2004.10.19
// Comment: CCharacter class 
//=============================================================================

#include "stdafx.h"
#include "GameApp.h"
#include "Character.h"
#include "SubMap.h"
#include "NPC.h"
#include "Item.h"
#include "Script.h"
#include "CharTrade.h"
#include "GameDB.h"
#include "CommFunc.h"
#include "Player.h"
#include "ItemAttr.h"
#include "JobInitEquip.h"
#include "JobEquipRecordStore.h"  
#include "GameAppNet.h"
#include "SkillStateRecord.h"
#include "EventHandler.h"
#include "Birthplace.h"
#include "CharBoat.h"
#include "HarmRec.h"
#include "lua_gamectrl.h"
#include "MapEntry.h"
#include "lua_gamectrl.h"
#include "CharStall.h"
#include "CommandMessages.h"
#include "LuaAPI.h"
#include <bcrypt.h>
#include <cctype>
#include <climits>

#pragma comment(lib, "bcrypt.lib")

using namespace std;

static constexpr DWORD kMaxCharacterMoney = 2000000000UL;
static constexpr int kMaxImpValue = 2000000;
static constexpr int kMillisecondsPerSecond = 1000;
static constexpr int kMillisecondsPerMinute = 60 * kMillisecondsPerSecond;
static constexpr int kDefaultChaseRange = 1000;
static constexpr DWORD kBoatSalvageCost = 1000;
static constexpr size_t kKitbagLogBufferLen = 8192;
static constexpr long kPartyExpShareRange = 4000;
static constexpr long kPartyExpOutOfRange = kPartyExpShareRange + 1;

template <typename T, size_t N>
constexpr size_t ArraySize(const T (&)[N])
{
	return N;
}

static void CopyCharacterText(char* dest, size_t destSize, const char* src, const char* context)
{
	if (dest == nullptr || destSize == 0)
	{
		ToLogService("errors", LogLevel::Error, "character text copy failed: invalid destination, context={}", context);
		return;
	}

	const errno_t copyResult = strncpy_s(dest, destSize, src ? src : "", _TRUNCATE);
	if (copyResult == STRUNCATE)
	{
		ToLogService("errors", LogLevel::Warning, "character text truncated, context={}", context);
	}
	else if (copyResult != 0)
	{
		dest[0] = '\0';
		ToLogService("errors", LogLevel::Error, "character text copy failed, context={}", context);
	}
}

static bool IsValidSwitchMapName(const char* mapName)
{
	if (!mapName)
		return false;

	const size_t len = strnlen_s(mapName, MAX_MAPNAME_LENGTH);
	if (len == 0 || len >= MAX_MAPNAME_LENGTH)
		return false;

	for (size_t i = 0; i < len; i++)
	{
		const unsigned char ch = static_cast<unsigned char>(mapName[i]);
		if (!std::isalnum(ch) && ch != '_' && ch != '-')
			return false;
	}

	return true;
}

static bool ConstantTimeEquals(std::string_view left, const char* right)
{
	if (!right)
		return false;

	const size_t rightLen = std::strlen(right);
	const size_t maxLen = (std::max)(left.size(), rightLen);
	size_t diff = left.size() ^ rightLen;

	for (size_t i = 0; i < maxLen; i++)
	{
		const unsigned char leftCh = (i < left.size()) ? static_cast<unsigned char>(left[i]) : 0;
		const unsigned char rightCh = (i < rightLen) ? static_cast<unsigned char>(right[i]) : 0;
		diff |= static_cast<size_t>(leftCh ^ rightCh);
	}

	return diff == 0;
}

static bool SecureRandomIntInclusive(int minValue, int maxValue, int& result)
{
	if (minValue > maxValue)
		return false;

	const unsigned int range = static_cast<unsigned int>(maxValue - minValue) + 1U;
	const unsigned int limit = UINT_MAX - (UINT_MAX % range);
	unsigned int randomValue = 0;

	do
	{
		if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&randomValue),
			sizeof(randomValue), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
		{
			return false;
		}
	} while (randomValue >= limit);

	result = minValue + static_cast<int>(randomValue % range);
	return true;
}

static int SecureRandomIntOrMin(int minValue, int maxValue, const char* context)
{
	int result = minValue;
	if (!SecureRandomIntInclusive(minValue, maxValue, result))
	{
		ToLogService("errors", LogLevel::Error, "secure random failed, context={}", context ? context : "");
	}
	return result;
}

static bool TryReadLuaLongResult(lua_State* state, const char* context, dbc::Long& value)
{
	if (!state || !lua_isnumber(state, -1))
	{
		ToLogService("lua", LogLevel::Error, "{} returned non-numeric result", context ? context : "<null>");
		return false;
	}

	value = static_cast<dbc::Long>(lua_tonumber(state, -1));
	return true;
}

static bool TryComputeMoneyTotal(long unitPrice, unsigned int count, DWORD& total, const char* context, unsigned int itemId = 0)
{
	if (count == 0 || unitPrice < 0)
	{
		ToLogService("trade", LogLevel::Error, "{} rejected invalid money input: item_id={}, unit_price={}, count={}",
			context ? context : "", itemId, unitPrice, count);
		return false;
	}

	const unsigned long long total64 = static_cast<unsigned long long>(unitPrice) * static_cast<unsigned long long>(count);
	if (total64 > kMaxCharacterMoney)
	{
		ToLogService("trade", LogLevel::Error, "{} money total exceeds cap: item_id={}, unit_price={}, count={}, total={}",
			context ? context : "", itemId, unitPrice, count, total64);
		return false;
	}

	total = static_cast<DWORD>(total64);
	return true;
}

static bool ValidateForgeItemShape(const SForgeItem* item, const char* context)
{
	if (!item)
	{
		ToLogService("errors", LogLevel::Error, "forge validation failed: null item, context={}", context);
		return false;
	}

	for (int i = 0; i < defMAX_ITEM_FORGE_GROUP; i++)
	{
		const short gridNum = item->SGroup[i].sGridNum;
		if (gridNum < 0 || gridNum > defMAX_KBITEM_NUM_PER_TYPE)
		{
			ToLogService("errors", LogLevel::Error, "forge validation failed: invalid group size {}, group={}, context={}", gridNum, i, context);
			return false;
		}

		for (short j = 0; j < gridNum; j++)
		{
			if (item->SGroup[i].SGrid[j].sItemNum <= 0)
			{
				ToLogService("errors", LogLevel::Error, "forge validation failed: invalid item count {}, group={}, index={}, context={}", item->SGroup[i].SGrid[j].sItemNum, i, j, context);
				return false;
			}
		}
	}

	return true;
}

static bool ValidateLifeSkillItemShape(const SLifeSkillItem* item, const char* context)
{
	if (!item)
	{
		ToLogService("errors", LogLevel::Error, "life skill validation failed: null item, context={}", context);
		return false;
	}

	if (item->sbagCount < 0 || item->sbagCount > defMAX_ITEM_LIFESKILL_GROUP)
	{
		ToLogService("errors", LogLevel::Error, "life skill validation failed: invalid bag count {}, context={}", item->sbagCount, context);
		return false;
	}

	return true;
}

static bool TryParseIntToken(std::string_view token, int& value)
{
	if (token.empty())
		return false;

	int parsed = 0;
	const auto result = std::from_chars(token.data(), token.data() + token.size(), parsed);
	if (result.ec != std::errc() || result.ptr != token.data() + token.size())
		return false;

	value = parsed;
	return true;
}

#pragma warning(disable: 4355)

// 

_DBC_USING

struct TakeItemEntry
{
	Short pos;
	Short count;
};

struct ForgeGridCheck
{
	SItemGrid* grid;
	int count;
};

static bool TryReadCharacterMoney(CCharacter* character, DWORD& money, const char* context)
{
	if (!character)
	{
		ToLogService("trade", LogLevel::Error, "{} failed: null character", context ? context : "");
		return false;
	}

	const Long rawMoney = character->getAttr(ATTR_GD);
	if (rawMoney < 0 || static_cast<unsigned long long>(rawMoney) > kMaxCharacterMoney)
	{
		ToLogService("trade", LogLevel::Error, "{} failed: invalid money value, character={}, money={}",
			context ? context : "", character->GetName(), rawMoney);
		return false;
	}

	money = static_cast<DWORD>(rawMoney);
	return true;
}

static bool TryAddMoneyValues(DWORD currentMoney, DWORD deltaMoney, DWORD& resultMoney, const char* context, const char* characterName)
{
	const unsigned long long total = static_cast<unsigned long long>(currentMoney) + static_cast<unsigned long long>(deltaMoney);
	if (total > kMaxCharacterMoney)
	{
		ToLogService("trade", LogLevel::Error, "{} money cap exceeded: character={}, current={}, delta={}, total={}",
			context ? context : "", characterName ? characterName : "", currentMoney, deltaMoney, total);
		return false;
	}

	resultMoney = static_cast<DWORD>(total);
	return true;
}

static bool TryComputeAddedMoney(CCharacter* character, DWORD deltaMoney, DWORD& resultMoney, const char* context)
{
	DWORD currentMoney = 0;
	if (!TryReadCharacterMoney(character, currentMoney, context))
		return false;

	return TryAddMoneyValues(currentMoney, deltaMoney, resultMoney, context, character->GetName());
}

static Short StagePopKitbagItem(CKitbag& bag, SItemGrid& grid, Short pos, Short expectedItemID = 0)
{
	const Short ret = bag.Pop(&grid, pos);
	if (ret != enumKBACT_SUCCESS)
		return ret;
	if (expectedItemID > 0 && grid.sID != expectedItemID)
		return enumKBACT_ERROR_PUSHITEMID;
	return enumKBACT_SUCCESS;
}

static Short StagePushKitbagItem(CCharacter& target, CKitbag& bag, SItemGrid& grid, Short& pos)
{
	target.CheckItemValid(&grid);
	const Short ret = bag.Push(&grid, pos);
	if (ret == enumKBACT_SUCCESS && grid.sNum != 0)
		return enumKBACT_ERROR_FULL;
	return ret;
}

static bool StageTakeItemByID(CKitbag& bag, USHORT itemID, USHORT count, const char* context)
{
	if (count == 0)
		return true;

	int collected = 0;
	const USHORT usedSlots = bag.GetUseGridNum();
	std::vector<TakeItemEntry> entries;
	entries.reserve(usedSlots);
	for (int i = 0; i < usedSlots; i++)
	{
		SItemGrid* grid = bag.GetGridContByNum(i);
		if (!grid || grid->sID != itemID)
			continue;

		const int needCount = static_cast<int>(count) - collected;
		const int takeCount = (std::min)(needCount, static_cast<int>(grid->sNum));
		if (takeCount <= 0)
			continue;

		const Short posId = bag.GetPosIDByNum(i);
		if (posId < 0)
			continue;

		entries.push_back({ posId, static_cast<Short>(takeCount) });
		collected += takeCount;
		if (collected >= count)
			break;
	}

	if (collected < count)
	{
		ToLogService("trade", LogLevel::Error, "{} failed: insufficient source item. item_id={}, need={}, collected={}",
			context ? context : "StageTakeItemByID", itemID, count, collected);
		return false;
	}

	for (const TakeItemEntry& entry : entries)
	{
		SItemGrid grid;
		grid.sNum = entry.count;
		const Short ret = StagePopKitbagItem(bag, grid, entry.pos, static_cast<Short>(itemID));
		if (ret != enumKBACT_SUCCESS)
		{
			ToLogService("trade", LogLevel::Error, "{} failed: staged pop rejected. item_id={}, count={}, pos={}, ret={}",
				context ? context : "StageTakeItemByID", itemID, entry.count, entry.pos, static_cast<int>(ret));
			return false;
		}
	}

	return true;
}

static bool PersistCharacterAssetsTransaction(CCharacter& first, CCharacter* second, const char* context)
{
	if (!game_db.BeginTran())
	{
		ToLogService("trade", LogLevel::Error, "{} failed: BeginTran rejected", context ? context : "assets transaction");
		return false;
	}

	bool saved = first.SaveAssets();
	if (saved && second && second != &first)
		saved = second->SaveAssets();

	if (!saved)
	{
		game_db.RollBack();
		ToLogService("trade", LogLevel::Error, "{} failed: SaveAssets rejected, transaction rolled back", context ? context : "assets transaction");
		return false;
	}

	if (!game_db.CommitTran())
	{
		game_db.RollBack();
		ToLogService("trade", LogLevel::Error, "{} failed: CommitTran rejected, transaction rolled back", context ? context : "assets transaction");
		return false;
	}

	return true;
}

static Long ClampLongFromDouble(double value, const char* context)
{
	if (!std::isfinite(value))
	{
		ToLogService("errors", LogLevel::Error, "{} produced non-finite attribute delta", context ? context : "");
		return 0;
	}

	if (value > static_cast<double>(LONG_MAX))
	{
		ToLogService("errors", LogLevel::Error, "{} attribute delta exceeds LONG_MAX: value={}", context ? context : "", value);
		return static_cast<Long>(LONG_MAX);
	}

	if (value < static_cast<double>(LONG_MIN))
	{
		ToLogService("errors", LogLevel::Error, "{} attribute delta below LONG_MIN: value={}", context ? context : "", value);
		return static_cast<Long>(LONG_MIN);
	}

	return static_cast<Long>(value);
}

static bool TrySpawnOverflowItem(CCharacter* pCCtrlCha, CCharacter* pCMainCha, SItemGrid* pGrid, const char* context)
{
	if (!pCCtrlCha || !pCMainCha || !pGrid)
	{
		ToLogService("errors", LogLevel::Error, "overflow item spawn failed: invalid character or item, context={}", context ? context : "");
		return false;
	}

	SubMap* pSubMap = pCCtrlCha->GetSubMap();
	if (!pSubMap)
	{
		ToLogService("errors", LogLevel::Error, "overflow item spawn failed: null submap, character={}, context={}", pCCtrlCha->GetLogName(), context ? context : "");
		return false;
	}

	Long lPosX = 0;
	Long lPosY = 0;
	pCCtrlCha->GetTrowItemPos(&lPosX, &lPosY);
	pSubMap->ItemSpawn(pGrid, lPosX, lPosY, enumITEM_APPE_THROW, pCCtrlCha->GetID(), pCMainCha->GetID(), pCMainCha->GetHandle());
	return true;
}

CCharacter::CCharacter()
: m_CAction(this),
m_CActCache(this),
_dwLastAreaTick(0),
m_AIType(0),
m_AITarget(0),
m_HostCha(0),
m_lHostChaID(0),
m_lHostChaHandle(0),
_btBlockCnt(0),
m_sChaseRange(kDefaultChaseRange),
m_btPatrolState(0),
m_pHate(NULL),
m_dwBoatCtrlTick(0),
m_bRelive(false),
m_bVol(false),
m_bInvited(false),
m_ExpScale(100),
m_dwLastUseExpendItemTick(0),
_dwStallTick(NULL),
chatColour(0xFFFFFFFF),
appCheck(),
requestType(0)
{
    m_sPoseState = enumPoseStand;

	memset(&m_SChaPart, 0, sizeof(m_SChaPart));
	memset(&m_STempChaPart, 0, sizeof(m_STempChaPart));
	for (int i = 0; i < enumACTCONTROL_MAX; i++)
		SetActControl(i);

	m_pTradeData = NULL;
	m_lSideID = 0;

	m_pHate = new CHateMgr;

	m_pCKitbagTmp = 0;

}

CCharacter::~CCharacter()
{
	delete m_pHate;
	if(m_pCKitbagTmp)
	{
		delete m_pCKitbagTmp;
		m_pCKitbagTmp = 0;
	}
}

void CCharacter::SetHostCha(CCharacter* pHost)
{
	if (!pHost || pHost == this)
	{
		ClearHostCha();
		return;
	}

	Entity* pValidHost = g_pGameApp ? g_pGameApp->IsMapEntity(pHost->GetID(), pHost->GetHandle()) : nullptr;
	CCharacter* pHostCha = pValidHost ? pValidHost->IsCharacter() : nullptr;
	if (!pHostCha)
	{
		ClearHostCha();
		return;
	}

	m_HostCha = pHostCha;
	m_lHostChaID = pHostCha->GetID();
	m_lHostChaHandle = pHostCha->GetHandle();
}

void CCharacter::ClearHostCha()
{
	m_HostCha = nullptr;
	m_lHostChaID = 0;
	m_lHostChaHandle = 0;
}

CCharacter* CCharacter::ResolveHostCha()
{
	if (!m_HostCha && (m_lHostChaID == 0 || m_lHostChaHandle == 0))
		return nullptr;

	Entity* pValidHost = g_pGameApp ? g_pGameApp->IsMapEntity(m_lHostChaID, m_lHostChaHandle) : nullptr;
	CCharacter* pHostCha = pValidHost ? pValidHost->IsCharacter() : nullptr;
	if (!pHostCha)
	{
		ClearHostCha();
		return nullptr;
	}

	m_HostCha = pHostCha;
	return m_HostCha;
}

bool CCharacter::IsHostedBy(CCharacter* pHost) const
{
	return pHost && m_lHostChaID == pHost->GetID() && m_lHostChaHandle == pHost->GetHandle();
}


void CCharacter::Initially()
{
	CMoveAble::Initially();

	m_AIType = 0;
	m_AITarget = 0;
	ClearHostCha();
	m_nPatrolX = 0;
	m_nPatrolY = 0;
	m_sChaseRange = 0;
	m_btPatrolState = 0;
	m_sPoseState = enumPoseStand;
	m_CKitbag.Init(defDEF_KBITEM_NUM_PER_TYPE);
	memset(&m_CShortcut, 0, sizeof(m_CShortcut));
	memset(&m_SChaPart, 0, sizeof(m_SChaPart));
	for (int i = 0; i < enumACTCONTROL_MAX; i++)
		SetActControl(i);
	m_pHate->ClearHarmRec();
	m_chSelRelive = enumEPLAYER_RELIVE_NONE;
	m_chReliveLv = 0;
	m_szMotto[0] = '\0';
	m_usIcon = 0;
	m_SLean.chState = 1;
	m_SSeat.chIsSeat = 0;
	m_CAction.Interrupt();
	_btBlockCnt = 0;
	memset(&m_STempChaPart, 0, sizeof(m_STempChaPart));

	m_pTradeData = NULL;
	if (m_pCKitbagTmp)
	{
		delete m_pCKitbagTmp;
		m_pCKitbagTmp = 0;
	}
	SetKitbagRecDBID(0);
    SetKitbagTmpRecDBID(0);
	SetStoreItemID(0);
	SetStoreBuy(false);
	SetPetNum(0);
	m_dwStoreTime = 0;
	m_dwLastUseExpendItemTick = 0;

    m_timerAI.Begin(500);
    m_timerAreaCheck.Begin(2000);
	m_timerDBUpdate.Begin(g_Config.m_lDBSave);
	m_timerDie.Begin(kMillisecondsPerSecond);
	m_timerMission.Begin(60 * kMillisecondsPerSecond);
	m_timerSkillState.Begin(kMillisecondsPerSecond);
	m_timerTeam.Begin(kMillisecondsPerSecond);
	m_timerScripts.Begin(defCHA_SCRIPT_TIMER);
	m_timerPing.Begin(defPING_INTERVAL);
	m_ulPingDataLen = 0;
	m_timerExit.Reset();
	m_byExit = CHAEXIT_NONE;

	m_chPKCtrl = 0;
	m_lSideID = 0;

	m_dwPing = defDEFAULT_PING_VAL;
	memset(m_dwPingRec, 0, sizeof(DWORD) * defPING_RECORD_NUM);
	m_dwPingSendTick = 0;

	_dwLastSayTick = 0;
	SetInOutMapQueue(false);

	m_ulNetSendLen = 0;
	m_timerNetSendFreq.Begin(kMillisecondsPerSecond);

	_dwLifeTime = 0;

	ResetScriptParam();

	m_pCKitbagTmp = 0;

	memset(m_sTigerItemID, 0, sizeof(m_sTigerItemID));
	memset(m_sTigerSel, 0, sizeof(m_sTigerSel));

    m_ExpScale = 100;

    m_noticeState = 0;//0
	m_retry3 = 0;
	m_retry4 = 0;
	m_retry5 = 0;
    m_retry6 = 0;

	InitCheatX();

	//m_pSkillGridTemp = 0;

	//add by jilinlee 2007/4/20
	SetReadBookState(false);
	m_SReadBook.dwLastReadCallTick=0;

	m_bRelive = false;
	m_bVol = false;
	m_bInvited = false;
	m_bStoreEnable = false;
	//showrank cooldown @mothannakh
	ShowRankColD = 0;
	GuildBankCD =0;     //guild bank cooldown
	_dwStallTick = 0;




}

void CCharacter::Finally()
{
	try
	{
		m_timerExit.Reset();
		m_byExit = CHAEXIT_NONE;

		if(m_pCKitbagTmp)
		{
			delete m_pCKitbagTmp;
			m_pCKitbagTmp = 0;
		}

		SetPetNum(0);

		m_bRelive = false;
		m_bVol = false;
		m_bInvited = false;
		/*if(m_pSkillGridTemp)
		{
			delete [] m_pSkillGridTemp;
			m_pSkillGridTemp = 0;
		}*/

        m_ExpScale = 100;

		BreakAction();
		m_AITarget = 0;
		ClearHostCha();
		if (m_submap)
			m_submap->GoOut(this);
		CMoveAble::Finally();
	}
	catch (...)
	{
		if (!GetPlayer())
			//LG("exception3", "[%s], [CCharacter::Finally]\n", GetLogName());
			ToLogService("errors", LogLevel::Error, "when character[{}]release occured abnormity, [CCharacter::Finally]", GetLogName());
		else
			//LG("exception3", "[ %sID %u], [CCharacter::Finally]\n", GetLogName(), GetPlayer()->GetDBActId());
			ToLogService("errors", LogLevel::Error, "character player[name {}DatabaseID {}]release occured abnormity, [CCharacter::Finally]", GetLogName(), GetPlayer()->GetDBActId());
	}
}

void CCharacter::TradeClear( CPlayer& player )
{
	// 
	if( m_pTradeData )
	{
		g_TradeSystem.Clear( mission::TRADE_CHAR, *this );
	}

	BYTE byNumBoat = player.GetNumBoat();
	for( BYTE i = 0; i < byNumBoat; i++ )
	{
		CCharacter* pBoat = player.GetBoat( i );
		if( pBoat )
		{
			if( pBoat->m_pTradeData )
			{
				g_TradeSystem.Clear( mission::TRADE_BOAT, *pBoat );
			}
		}
	}
}


bool CCharacter::IsPlayerCha(void)
{
	return m_pCPlayer && m_pCPlayer->IsPlayer();
}

bool CCharacter::IsPlayerMainCha(void)
{
	return m_pCPlayer && (m_pCPlayer->GetMainCha() == this);
}

bool CCharacter::IsPlayerCtrlCha(void)
{
	return m_pCPlayer && (m_pCPlayer->GetCtrlCha() == this);
}

CCharacter* CCharacter::GetPlyCtrlCha(void)
{
	if (m_pCPlayer)
		return m_pCPlayer->GetCtrlCha();
	else
		return this;
}

CCharacter* CCharacter::GetPlyMainCha(void)
{
	if (m_pCPlayer)
		return m_pCPlayer->GetMainCha();
	else
		return this;
}

bool CCharacter::IsGMCha()
{
	if(m_pCPlayer && m_pCPlayer->GetGMLev() > 0 && m_pCPlayer->GetGMLev() < 10) return true;
	//if(m_pCPlayer && m_pCPlayer->GetGMLev() > 0) return true;
	
	return false;
}

bool CCharacter::IsGMCha2()
{
	if(m_pCPlayer && m_pCPlayer->GetGMLev() > 0) return true;
	
	return false;
}

inline bool CCharacter::IsPlayerFocusCha(void)
{
	return IsPlayerCha() && (m_pCPlayer->GetCtrlCha() == this);
}

bool CCharacter::IsPlayerOwnCha(void)
{
	return IsPlayerCha() && (getAttr(ATTR_CHATYPE) == enumCHACTRL_PLAYER);
}

void CCharacter::WriteInt64PartInfo(net::WPacket& packet)
{
	packet.WriteSequence((cChar*)&this->m_SChaPart, sizeof(this->m_SChaPart));
	packet.WriteInt64(m_pCChaRecord->lID);
}

//=============================================================================
// pCSrcMapszTarMapName[lTarX,lTarY]()
// bNeedOutSrcMap GoOut
//=============================================================================
void CCharacter::SwitchMap(SubMap *pCSrcMap, cChar *szTarMapName, Long lTarX, Long lTarY, bool bNeedOutSrcMap, Char chSwitchType, Long lTMapCpyNO)
{
	if (!pCSrcMap)
	{
		ToLogService("map", LogLevel::Error, "SwitchMap rejected: null source map, character={}", GetLogName());
		return;
	}

	if (!IsValidSwitchMapName(szTarMapName))
	{
		ToLogService("map", LogLevel::Error, "SwitchMap rejected: invalid target map name, character={}", GetLogName());
		return;
	}

	const char* sourceMapName = pCSrcMap->GetName();
	if (!sourceMapName)
	{
		ToLogService("map", LogLevel::Error, "SwitchMap rejected: source map has null name, character={}", GetLogName());
		return;
	}

	BreakAction();
	
	if( IsPlayerCha() ) 
	{
		CPlayer* pPlayer = GetPlayer();
		if (!pPlayer)
		{
			ToLogService("map", LogLevel::Error, "SwitchMap rejected: player character has null player, character={}", GetLogName());
			return;
		}
		SetSubMap( pCSrcMap );
		pPlayer->MisGooutMap();
		SetSubMap( NULL );
	}

	if (bNeedOutSrcMap && pCSrcMap)
		pCSrcMap->GoOut(this);

	

	if (!strcmp(sourceMapName, szTarMapName)) // 
	{
		if (GetPlayer())
			//LG("enter_map", "SwitchMap( %s[ %s] %s)--------\n", GetLogName(), GetPlyMainCha()->GetLogName(), szTarMapName);
			ToLogService("map", "SwitchMap(the same map switchcontrol player name {}[mainplayer {}]mapname {})--------", GetLogName(), GetPlyMainCha()->GetLogName(), szTarMapName);
		if (m_SMoveRedu.ulStartTick == 0xffffffff)
			m_SMoveRedu.ulStartTick = GetTickCount();
		if(!IsPlayerCha()) // 
		{
			m_SFightInit.chTarType = 0;
			m_CChaAttr.Init(GetCat());
			Square	SSrcShape = GetShape();
			Square	STarShape = {{lTarX, lTarY}, GetRadius()};
			if (!pCSrcMap->Enter(&STarShape, this))
				pCSrcMap->Enter(&SSrcShape, this);
		}
		else
		{
			char skillState[1024] = {};
			SStateData2String(this, skillState, sizeof(skillState), enumSAVE_TYPE_SWITCH);
			if (IsBoat())
				SetChaStateScratch(EChaStateScratchSlot::Boat, skillState);
			else
				SetChaStateScratch(EChaStateScratchSlot::Main, skillState);
			Square SSrcShape = GetShape();
			Square STarShape = {{lTarX, lTarY}, SSrcShape.radius};
			if (!pCSrcMap->EnsurePos(&STarShape, this)) // 
			{
				lTarX = SSrcShape.centre.x;
				lTarY = SSrcShape.centre.y;
			}

			GetPlayer()->GetMainCha()->Cmd_EnterMap(szTarMapName, lTMapCpyNO, lTarX, lTarY);

			// NPC			
			GetPlayer()->MisEnterMap();
		}

		SetExistState(enumEXISTS_WAITING);
		return;
	}
	else
	{
		bool bVolunteer = false;
		CPlayer	*pPlayer = GetPlayer();
		if(!pPlayer)
			return;

		SubMap	*pCBackM = GetSubMap();
		SetSubMap(pCSrcMap);
		pCSrcMap->BeforePlyOutMap(this);
		//LG("enter_map", "SwitchMap(Server %s[ %s] %s %s)--------\n", GetLogName(), GetPlyMainCha()->GetLogName(), pCSrcMap->GetName(), szTarMapName);
		ToLogService("map", "SwitchMap(differ Server map switchcontrol player name {}[mainplayer {}]formerly map {}aimmap {})--------", GetLogName(), GetPlyMainCha()->GetLogName(), sourceMapName, szTarMapName);
		if (GetSubMap())
			//LG("enter_map", " %s\n", GetSubMap()->GetName());
			ToLogService("map", "character map name {}", GetSubMap()->GetName());
		// 
		//
		if(GetPlyMainCha()->IsVolunteer())
		{
			bVolunteer = true;
			GetPlyMainCha()->Cmd_DelVolunteer();
		}

		game_db.SavePlayer(pPlayer, enumSAVE_TYPE_SWITCH);
		//LG("enter_map", "\n");
		ToLogService("map", "save data succeed");

		// NPC
		pPlayer->MisLogout();

		SetSubMap(pCBackM);

		// 
		// Typed: map switch
		{
			net::msg::MtSwitchMapMessage msg;
			msg.currentMapName = sourceMapName;
			msg.currentCopyNo = pCSrcMap->GetCopyNO();
			msg.posX = GetShape().centre.x;
			msg.posY = GetShape().centre.y;
			msg.targetMapName = szTarMapName;
			msg.targetCopyNo = lTMapCpyNO;
			msg.targetX = lTarX;
			msg.targetY = lTarY;
			msg.switchType = (chSwitchType == enumSWITCHMAP_DIE) ? 1 : 0;
			msg.playerDBID = GetPlayer()->GetDBChaId();
			msg.gateAddr = GetPlayer()->GetGateAddr();
			msg.aimNum = 1;
			auto l_wpk = net::msg::serialize(msg);
			SENDTOSINGLE(l_wpk, m_pCPlayer);
		}

        g_pGameApp->DelPlayerIdx(pPlayer->GetDBChaId());
        g_pGameApp->m_dwPlayerCnt--;

		pPlayer->Free();
		// gate server
		pPlayer->OnLogoff();
        DELPLAYER(pPlayer);
		//LG("enter_map", "\n\n");
		ToLogService("map", "finish enter map");
	}
}

void CCharacter::OnBeginSee(Entity *obj)
{
	if(!IsPlayerFocusCha()) // 
		return;

	obj->OnBeginSeen(this);	//ToDo:
}

void CCharacter::OnEndSee(Entity *obj)
{
	if(!IsPlayerFocusCha()) // 
		return;

	obj->OnEndSeen(this);	//ToDo:
}

void CCharacter::ReflectINFof(Entity *srcent, net::WPacket chginf)
{
	if (!IsPlayerCha()) // 
		return;

	if(srcent ==this)
	{
	}
	chginf.WriteInt64(GetPlayer()->GetDBChaId());
	chginf.WriteInt64(GetPlayer()->GetGateAddr());
	chginf.WriteInt64(1);

	SENDTOSINGLE(chginf, m_pCPlayer);
}

bool CCharacter::IsPKSilver()
{
	if (!GetSubMap())
		return false;

	return (0 == strcmp(GetSubMap()->GetName(), g_Config.m_szChaosMap));
}

void CCharacter::OnBeginSeen(CCharacter *pCCha)
{
	if (!pCCha)
		return;
	if (!pCCha->IsPlayerCha()) // 
		return;

	MPTimer tt;
	tt.Begin();

	net::msg::McChaBeginSeeMessage msg;
	if (GetPlayer() && GetPlayer() == pCCha->GetPlayer())
		msg.seeType = enumENTITY_SEEN_SWITCH;
	else
		msg.seeType = enumENTITY_SEEN_NEW;

	mission::CEventEntity* pEntity = IsEvent();
	if( pEntity )
	{
		uShort	usEventID = pEntity->GetInfoID();
		BYTE byData;
		pEntity->GetState( *pCCha, byData );
		usEventID |= byData<<12;
		GetEvent().SetID(usEventID);
	}

	FillBaseInfo(msg.base, LOOK_OTHER);

	BYTE byState = 0, byShowType = 0;
	mission::CNpc* pNpc = IsNpc();
	if( pNpc )
	{
		if( pNpc->GetType() == mission::CNpc::TALK )
		{
			mission::CTalkNpc* pTalk = (mission::CTalkNpc*)pNpc;
			pTalk->MissionProc( *pCCha, byState );
		}
		byShowType = pNpc->GetShowType();
	}

	msg.npcType = byShowType;
	msg.npcState = byState;
	msg.poseType = m_sPoseState;
	switch (m_sPoseState)
	{
	case	enumPoseLean:
		msg.pose = net::msg::LeanInfo{
			m_SLean.chState, m_SLean.lPose, m_SLean.lAngle,
			m_SLean.lPosX, m_SLean.lPosY, m_SLean.lHeight
		};
		break;
	case	enumPoseSeat:
		msg.pose = net::msg::SeatInfo{ m_SSeat.sAngle, m_SSeat.sPose };
		break;
	default:
		msg.pose = std::monostate{};
		break;
	}

	if (IsPlayerCha())
		FillAttrAll(msg.attr, enumATTRSYN_INIT);
	else
		FillMonsAttr(msg.attr, enumATTRSYN_INIT);
	FillSkillState(msg.skillState);

	auto pk = net::msg::serialize(msg);
	pCCha->ReflectINFof(this,pk);

}

void CCharacter::OnEndSeen(CCharacter *pCCha)
{
	if (!pCCha)
		return;
	if (!pCCha->IsPlayerCha()) // 
		return;

	if (m_pCPlayer && pCCha->m_pCPlayer && (GetID() == pCCha->GetID()))
		//LG("", " %s socket%p%p.\n", pCCha->GetLogName(), m_pCPlayer->GetGate(), pCCha->m_pCPlayer->GetGate());
		ToLogService("errors", LogLevel::Error, "the homonymy player {} out of eyeshot, their socket: {}, {}.", pCCha->GetLogName(), static_cast<void*>(m_pCPlayer->GetGate()), static_cast<void*>(pCCha->m_pCPlayer->GetGate()));

	//  :    
	auto pk = net::msg::serialize(net::msg::McChaEndSeeMessage{
		(GetPlayer() && GetPlayer() == pCCha->GetPlayer() && getAttr(ATTR_CHATYPE) == enumCHACTRL_PLAYER)
			? enumENTITY_SEEN_SWITCH : enumENTITY_SEEN_NEW,
		m_ID
	});
	pCCha->ReflectINFof(this,pk);

	// npc
	mission::CNpc* pNpc = IsNpc();
	if( pNpc )
	{
		if( pNpc->GetType() == mission::CNpc::TALK )
		{
			// NPC
			mission::CTalkNpc* pTalk = (mission::CTalkNpc*)pNpc;
			pCCha->ClearMissionState( GetID() );
		}
	}
}

bool CCharacter::CanSeen(CCharacter *pCCha)
{
	if (!pCCha)
		return false;

	if (pCCha == this)
		return true;

	if (pCCha->GetActControl(enumACTCONTROL_EYESHOT) && (GetActControl(enumACTCONTROL_NOHIDE) || !GetActControl(enumACTCONTROL_NOSHOW)))
		return true;

	if (IsFriend(pCCha) && !IsGMCha2())
		return true;

	return false;
}

bool CCharacter::CanSeen(CCharacter *pCCha, bool bThisEyeshot, bool bThisNoHide, bool bThisNoShow)
{
	if (!pCCha)
		return false;

	if (pCCha == this)
		return true;

	if (pCCha->GetActControl(enumACTCONTROL_EYESHOT) && (bThisNoHide || !bThisNoShow))
		return true;

	if (IsFriend(pCCha) && !IsGMCha2())
		return true;

	return false;
}

void CCharacter::SetRelive(Char chType, Char chLv, const Char *szInfo)
{
	if (chType == enumEPLAYER_RELIVE_ORIGIN)
	{
		m_chReliveLv = chLv;
		if (m_chReliveLv == 0)
			return;

		if (IsBoat()) // 
			return;

		GetPlyMainCha()->SetChaRelive();
	}

	//  :  
	auto pk = net::msg::serialize(net::msg::McQueryReliveMessage{
		GetID(), szInfo ? szInfo : "", static_cast<int64_t>(chType)
	});
	ReflectINFof(this,pk);
}

SItemGrid* CCharacter::GetEquipItem(dbc::Char chPart)
{
	if (chPart >= enumEQUIP_NUM || chPart < 0)
	{
		return nullptr;
	}

	if (!g_IsRealItemID(m_SChaPart.SLink[chPart].sID))
	{
		return nullptr;
	}

	return &m_SChaPart.SLink[chPart];
}

DWORD CCharacter::GetTeamID()
{
	if (!GetPlayer()) return 0;
	return GetPlayer()->getTeamLeaderID();
}

bool CCharacter::IsTeamLeader()
{
	Long	lTeamID = GetTeamID();

	if (lTeamID == GetPlyMainCha()->GetID())
		return true;

	return false;
}

void CCharacter::SetSideID(Long lSideID)
{
	 if (m_lSideID != lSideID)
	 {
		 m_lSideID = lSideID;
		 SynSideInfo();
	 }
}

// chPosType 1.2
SItemGrid* CCharacter::GetItem(Char chPosType, Long lItemID)
{
	SItemGrid	*pSItemCont = 0;

	if (chPosType == 1)
	{
		for (Char i = enumEQUIP_HEAD; i < enumEQUIP_NUM; i++)
		{
			if (m_SChaPart.SLink[i].sID == (Short)lItemID)
			{
				pSItemCont = &m_SChaPart.SLink[i];
				break;
			}
		}
	}
	else if (chPosType == 2)
	{
		Short	sUseGNum = m_CKitbag.GetUseGridNum();
		for (Short i = sUseGNum - 1; i >= 0; i--)
		{
			pSItemCont = m_CKitbag.GetGridContByNum(i);
			if (pSItemCont && pSItemCont->sID == (Short)lItemID)
				break;
			else
				pSItemCont = 0;
		}
	}

	return pSItemCont;
}

// chPosType 1.2
SItemGrid* CCharacter::GetItem2(Char chPosType, Long lPosID)
{
	SItemGrid	*pSItemCont = 0;

	if (chPosType == 1)
	{
		pSItemCont = GetEquipItem((Char)lPosID);
	}
	else if (chPosType == 2)
	{
		pSItemCont = m_CKitbag.GetGridContByID((Short)lPosID);
	}

	return pSItemCont;
}

// 
bool CCharacter::SetEquipValid(dbc::Char chEquipPos, bool bValid, bool bSyn)
{
	if (!GetPlayer() || IsBoat())
		return false;
	if (chEquipPos < 0 || chEquipPos >= enumEQUIP_NUM)
		return false;
	SItemGrid	*pSEquipIt = &m_SChaPart.SLink[ chEquipPos];
	if (!g_IsRealItemID(pSEquipIt->sID))
		return false;

	CCharacter	*pCMainCha = GetPlyMainCha();
	CCharacter	*pCCtrlCha = GetPlyCtrlCha();
	if (!pCMainCha || !pCCtrlCha)
	{
		ToLogService("errors", LogLevel::Error, "SetEquipValid rejected: missing main/control character, character={}", GetName());
		return false;
	}
	if (bSyn)
	{
		pCMainCha->m_CSkillBag.SetChangeFlag(false);
		m_CChaAttr.ResetChangeFlag();
		SetBoatAttrChangeFlag(false);
		m_CSkillState.ResetChangeFlag();
		pCMainCha->SetLookChangeFlag();
	}

	if (bValid)
		CheckItemValid(pSEquipIt);
	ChangeItem(bValid, pSEquipIt, chEquipPos);
	if (!bValid)
		CheckItemValid(pSEquipIt);
	pCCtrlCha->SkillRefresh();

	if (bSyn)
	{
		pCMainCha->SynSkillBag(enumSYN_SKILLBAG_MODI);
		SynSkillStateToEyeshot();
		g_luaAPI.Call("AttrRecheck", static_cast<CCharacter*>(this));
		GetPlayer()->RefreshBoatAttr();
		SyncBoatAttr(enumATTRSYN_ITEM_EQUIP);
		SynAttrToSelf(enumATTRSYN_ITEM_EQUIP);
		// check this [garner2]
		pCMainCha->SynLook(enumSYN_LOOK_CHANGE);
	}

	return true;
}

// 
bool CCharacter::SetKitbagItemValid(dbc::Short sPosID, bool bValid, bool bRecheckAttr, bool bSyn)
{
	SItemGrid *pSEspeGrid = m_CKitbag.GetGridContByID(sPosID);
	if (!pSEspeGrid)
		return false;
	if (pSEspeGrid->IsValid() == bValid)
		return true;

	if (bSyn)
		m_CKitbag.SetChangeFlag(false);

	/* //disabled pet slot
	Short sEspeGridID = 1;
	
	if (sPosID == sEspeGridID)
	{
		CItemRecord* pItem = GetItemRecordInfo(pSEspeGrid->sID);
		if(pItem == NULL)
			return false;
		if (pItem->sType == enumItemTypePet) // 
		{
			if (bSyn)
			{
				m_CChaAttr.ResetChangeFlag();
				SetBoatAttrChangeFlag(false);
			}
			pSEspeGrid->SetValid();
			ChangeItem(bValid, pSEspeGrid, enumEQUIP_HEAD);
			if (bRecheckAttr || bSyn)
			{
				g_luaAPI.Call("AttrRecheck", static_cast<CCharacter*>(this));
				if (GetPlayer())
					GetPlayer()->RefreshBoatAttr();
			}
			if (bSyn)
			{
				if (GetPlayer())
					SyncBoatAttr(enumATTRSYN_ITEM_EQUIP);
				SynAttrToSelf(enumATTRSYN_ITEM_EQUIP);
			}
		}
	}*/
	pSEspeGrid->SetValid(bValid);
	if (bSyn)
		SynKitbagNew(enumSYN_KITBAG_ATTR);

	return true;
}

// 
bool CCharacter::SetKitbagItemValid(SItemGrid* pSItem, bool bValid, bool bRecheckAttr, bool bSyn)
{
	Short	sPosID;
	if (!m_CKitbag.GetPosIDByGrid(pSItem, &sPosID))
		return false;
	return SetKitbagItemValid(sPosID, bValid, bRecheckAttr, bSyn);
}

// .
bool CCharacter::ItemIsAppendLook(SItemGrid* pSItem)
{
	if (!pSItem)
		return false;
	CItemRecord* pItemRec = GetItemRecordInfo( pSItem->sID );
	if (!pItemRec)
		return false;
	return pItemRec->IsFaceItem();
}

void CCharacter::SetLookChangeFlag(bool bChange)
{
	for (Char i = enumEQUIP_HEAD; i < enumEQUIP_NUM; i++)
		m_SChaPart.SLink[i].SetChange(bChange);
}

void CCharacter::SetEspeItemChangeFlag(bool bChange)
{
	Short	sEspeGridID = 1;
	SItemGrid *pGrid = m_CKitbag.GetGridContByID(sEspeGridID);
	if (pGrid)
	{
		CItemRecord* pItem = GetItemRecordInfo(pGrid->sID);
		if(pItem && pItem->sType == enumItemTypePet) // 
			m_CKitbag.SetSingleChangeFlag(sEspeGridID);
	}
}

Char CCharacter::GetLookChangeNum(void)
{
	Char	chNum = 0;
	for (Char i = enumEQUIP_HEAD; i < enumEQUIP_NUM; i++)
		if (m_SChaPart.SLink[i].IsChange())
			chNum++;

	return chNum;
}

bool CCharacter::AddKitbagCapacity(dbc::Short sAddVal)
{
	if (m_CKitbag.AddCapacity(sAddVal))
	{
		SynKitbagCapacity();
		return true;
	}
	else
		return false;
}

// 
bool CCharacter::CheckForgeItem(SForgeItem *pSItem)
{
	CPlayer	*pCPly = GetPlayer();
	if (!pCPly)
		return false;
	if (!pSItem)
		pSItem = pCPly->GetForgeItem();
	if (!ValidateForgeItemShape(pSItem, "CheckForgeItem"))
		return false;
	SItemGrid	*pSGridCont;
	std::vector<ForgeGridCheck> checkedGrids;
	checkedGrids.reserve(defMAX_ITEM_FORGE_GROUP * defMAX_KBITEM_NUM_PER_TYPE);
	for (int i = 0; i < defMAX_ITEM_FORGE_GROUP; i++)
	{
		for (short j = 0; j < pSItem->SGroup[i].sGridNum; j++)
		{
			const short gridId = pSItem->SGroup[i].SGrid[j].sGridID;
			const short itemNum = pSItem->SGroup[i].SGrid[j].sItemNum;
			if (gridId < 0 || itemNum <= 0)
				return false;

			pSGridCont = m_CKitbag.GetGridContByID(gridId);
			if (!pSGridCont || pSGridCont->sNum < itemNum)
				return false;

			auto checked = std::find_if(checkedGrids.begin(), checkedGrids.end(),
				[pSGridCont](const ForgeGridCheck& entry) { return entry.grid == pSGridCont; });
			if (checked == checkedGrids.end())
			{
				checkedGrids.push_back({pSGridCont, itemNum});
				continue;
			}

			const unsigned long long combinedCount =
				static_cast<unsigned long long>(checked->count) + static_cast<unsigned long long>(itemNum);
			if (combinedCount > static_cast<unsigned long long>(pSGridCont->sNum))
				return false;
			checked->count = static_cast<int>(combinedCount);
		}
	}

	return true;
}

// 
void CCharacter::CheckItemValid(SItemGrid* pCItem)
{
	if (!pCItem)
		return;
	pCItem->CheckValid();
	if (pCItem->IsValid())
	{
		auto checkResult = g_luaAPI.CallR<int>("check_item_valid", static_cast<CCharacter*>(this), pCItem);
		pCItem->SetValid(checkResult.value_or(0) != 0);
	}
}

// 
void CCharacter::CheckEspeItemGrid(void)
{
	Short	sEspeGridID = 1;
	SItemGrid *pGrid = m_CKitbag.GetGridContByID(sEspeGridID);
	if (pGrid)
	{
		CItemRecord* pItem = GetItemRecordInfo(pGrid->sID);
		if(pItem && pItem->sType == enumItemTypePet) // 
			ChangeItem(true, pGrid, enumEQUIP_HEAD);
	}
}

// 
Short CCharacter::KbPushItem(bool bRecheckAttr, bool bSynAttr, SItemGrid *pGrid, Short &sPosID, Short sType, bool bCommit, bool bSureOpr)
{
	if (!pGrid)
		return enumKBACT_ERROR_PUSHITEMID;
	CheckItemValid(pGrid);
	Short	sEspeGridID = 1;
	bool b2HasItem = m_CKitbag.GetGridContByID(sEspeGridID) ? true : false;
	Short sPushRet = m_CKitbag.Push(pGrid, sPosID, sType, bCommit, bSureOpr);
	if (sPushRet == enumKBACT_SUCCESS || sPushRet == enumKBACT_ERROR_FULL)
	{
		if (!b2HasItem && sPosID == sEspeGridID) // .
		{
			CItemRecord* pItem = GetItemRecordInfo(pGrid->sID);
			if(pItem == NULL)
				return enumKBACT_ERROR_PUSHITEMID;

			/*//disabled pet slot
			if (pItem->sType == enumItemTypePet)
			{
				if (bSynAttr)
				{
					m_CChaAttr.ResetChangeFlag();
					SetBoatAttrChangeFlag(false);
				}
				//ChangeItem(true, pGrid, enumEQUIP_HEAD);
				if (bRecheckAttr || bSynAttr)
				{
					g_luaAPI.Call("AttrRecheck", static_cast<CCharacter*>(this));
					if (GetPlayer())
						GetPlayer()->RefreshBoatAttr();
				}
				if (bSynAttr)
				{
					if (GetPlayer())
						SyncBoatAttr(enumATTRSYN_ITEM_EQUIP);
					SynAttrToSelf(enumATTRSYN_ITEM_EQUIP);
				}
			}*/
		}
	}

	return sPushRet;
}

Short CCharacter::KbPopItem(bool bRecheckAttr, bool bSynAttr, SItemGrid *pGrid, Short sPosID, Short sType, bool bCommit)
{
	if (!pGrid)
		return enumKBACT_ERROR_PUSHITEMID;
	Short	sEspeGridID = 1;
	Short sPushRet = m_CKitbag.Pop(pGrid, sPosID, sType, bCommit);
	if (sPosID == sEspeGridID && sPushRet == enumKBACT_SUCCESS) // 
	{
		bool b2HasItem = m_CKitbag.GetGridContByID(sEspeGridID) ? true : false;
		if (!b2HasItem) // .
		{
			CItemRecord* pItem = GetItemRecordInfo(pGrid->sID);
			if(pItem == NULL)
				return enumKBACT_ERROR_PUSHITEMID;
			/*//disabled pet slot
			if (pItem->sType == enumItemTypePet)
			{
				if (bSynAttr)
				{
					m_CChaAttr.ResetChangeFlag();
					SetBoatAttrChangeFlag(false);
				}
				ChangeItem(false, pGrid, enumEQUIP_HEAD);
				if (bRecheckAttr || bSynAttr)
				{
					g_luaAPI.Call("AttrRecheck", static_cast<CCharacter*>(this));
					if (GetPlayer())
						GetPlayer()->RefreshBoatAttr();
				}
				if (bSynAttr)
				{
					if (GetPlayer())
						SyncBoatAttr(enumATTRSYN_ITEM_EQUIP);
					SynAttrToSelf(enumATTRSYN_ITEM_EQUIP);
				}
			}*/
		}
	}

	return sPushRet;
}

Short CCharacter::KbClearItem(bool bRecheckAttr, bool bSynAttr, Short sPosID, Short sType)
{
	Short	sEspeGridID = 1;
	if (sPosID == sEspeGridID) // 
	{
		SItemGrid SGrid;
		SItemGrid *pGrid = m_CKitbag.GetGridContByID(sEspeGridID, sType);
		if (!pGrid)
			return enumKBACT_ERROR_NULLGRID;
		CItemRecord* pItem = GetItemRecordInfo(pGrid->sID);
		if(pItem == NULL)
			return enumKBACT_ERROR_PUSHITEMID;
		if (pItem->sType == enumItemTypePet)
			SGrid = *pGrid;
		Short sRet = m_CKitbag.Clear(sPosID, sType);
		/* //disabled pet slot
		if (sRet == enumKBACT_SUCCESS)
		{
			if (pItem->sType == enumItemTypePet) // 
			{
				if (bSynAttr)
				{
					m_CChaAttr.ResetChangeFlag();
					SetBoatAttrChangeFlag(false);
				}
				ChangeItem(false, &SGrid, enumEQUIP_HEAD);
				if (bRecheckAttr || bSynAttr)
				{
					g_luaAPI.Call("AttrRecheck", static_cast<CCharacter*>(this));
					if (GetPlayer())
						GetPlayer()->RefreshBoatAttr();
				}
				if (bSynAttr)
				{
					if (GetPlayer())
						SyncBoatAttr(enumATTRSYN_ITEM_EQUIP);
					SynAttrToSelf(enumATTRSYN_ITEM_EQUIP);
				}
			}
		}*/
		return sRet;
	}
	else
		return m_CKitbag.Clear(sPosID, sType);
}

Short CCharacter::KbClearItem(bool bRecheckAttr, bool bSynAttr, SItemGrid *pGrid, Short sNum)
{
	if (!pGrid)
		return enumKBACT_ERROR_PUSHITEMID;
	CItemRecord* pItem = GetItemRecordInfo(pGrid->sID);
	if(pItem == NULL)
		return enumKBACT_ERROR_PUSHITEMID;
	
	if (pItem->sType == enumItemTypePet) // 
	{
		
		Short sEspeGridID = 1;
		SItemGrid SGrid = *pGrid;
		Short sPosID;
		Short sRet = m_CKitbag.Clear(pGrid, sNum, &sPosID);
		/* disabled pet slot
		if (sRet == enumKBACT_SUCCESS)
		{
			if (sPosID == sEspeGridID) // 
			{
				if (m_CKitbag.GetNum(sEspeGridID) <= 0)
				{
					if (bSynAttr)
					{
						m_CChaAttr.ResetChangeFlag();
						SetBoatAttrChangeFlag(false);
					}
					ChangeItem(false, &SGrid, enumEQUIP_HEAD);
					if (bRecheckAttr || bSynAttr)
					{
						g_luaAPI.Call("AttrRecheck", static_cast<CCharacter*>(this));
						if (GetPlayer())
							GetPlayer()->RefreshBoatAttr();
					}
					if (bSynAttr)
					{
						if (GetPlayer())
							SyncBoatAttr(enumATTRSYN_ITEM_EQUIP);
						SynAttrToSelf(enumATTRSYN_ITEM_EQUIP);
					}
				}
			}
		}*/

	
		return sRet;
		
	}
	else
		return m_CKitbag.Clear(pGrid, sNum);
}

Short CCharacter::KbRegroupItem(bool bRecheckAttr, bool bSynAttr, Short sSrcPosID, Short sSrcNum, Short sTarPosID, Short sType)
{
	/*//disabled pet slot
	Short sEspeGridID = 1;
	if (sSrcPosID == sEspeGridID || sTarPosID == sEspeGridID)
	{
		if (bSynAttr)
		{
			m_CChaAttr.ResetChangeFlag();
			SetBoatAttrChangeFlag(false);
		}

		SItemGrid SEspeGridOld, *pSEspeGridOld = m_CKitbag.GetGridContByID(sEspeGridID);
		if (pSEspeGridOld) SEspeGridOld = *pSEspeGridOld;
		Short sRet = m_CKitbag.Regroup(sSrcPosID, sSrcNum, sTarPosID, sType);
		SItemGrid *pSEspeGridNew = m_CKitbag.GetGridContByID(sEspeGridID);
		if (SEspeGridOld.sID != 0)
		{
			CItemRecord* pItem = GetItemRecordInfo(SEspeGridOld.sID);
			if(pItem == NULL)
				return enumKBACT_ERROR_PUSHITEMID;
			if (pItem->sType == enumItemTypePet) // 
				ChangeItem(false, &SEspeGridOld, enumEQUIP_HEAD);
		}
		if (pSEspeGridNew)
		{
			CItemRecord* pItem = GetItemRecordInfo(pSEspeGridNew->sID);
			if(pItem == NULL)
				return enumKBACT_ERROR_PUSHITEMID;
			if (pItem->sType == enumItemTypePet) // 
				ChangeItem(true, pSEspeGridNew, enumEQUIP_HEAD);
		}

		if (bRecheckAttr || bSynAttr)
		{
			g_luaAPI.Call("AttrRecheck", static_cast<CCharacter*>(this));
			if (GetPlayer())
				GetPlayer()->RefreshBoatAttr();
		}
		if (bSynAttr)
		{
			if (GetPlayer())
				SyncBoatAttr(enumATTRSYN_ITEM_EQUIP);
			SynAttrToSelf(enumATTRSYN_ITEM_EQUIP);
		}

		return sRet;
	}
	else*/
		return m_CKitbag.Regroup(sSrcPosID, sSrcNum, sTarPosID, sType);
}

void CCharacter::CheckBagItemValid(CKitbag* pCBag)
{
	if (!pCBag)
		return;
	SItemGrid	*pGridCont;
	Short sUsedNum = pCBag->GetUseGridNum();
	for (int i = 0; i < sUsedNum; i++)
	{
		pGridCont = pCBag->GetGridContByNum(i);
		CheckItemValid(pGridCont);
	}
}

void CCharacter::CheckLookItemValid(void)
{
	for (int i = 0; i < enumEQUIP_NUM; i++)
		CheckItemValid(&m_SChaPart.SLink[ i]);
}

bool CCharacter::String2LookDate(std::string &strData)
{
	if (::String2LookData(m_SChaPart, strData))
	{
		CheckLookItemValid();
		return true;
	}

	return false;
}

bool CCharacter::String2KitbagData(std::string &strData)
{
	if (::String2KitbagData(&m_CKitbag, strData))
	{
		CheckBagItemValid(&m_CKitbag);
		return true;
	}

	return false;
}

bool CCharacter::String2KitbagTmpData(std::string &strData)
{
	if(m_pCKitbagTmp != NULL)
	{
		delete m_pCKitbagTmp;
		m_pCKitbagTmp = 0;
	}
	m_pCKitbagTmp = new CKitbag;
	m_pCKitbagTmp->Init(32);

	if (::String2KitbagData(m_pCKitbagTmp, strData))
	{
		CheckBagItemValid(m_pCKitbagTmp);
		return true;
	}

	delete m_pCKitbagTmp;
	m_pCKitbagTmp = 0;
	return false;
}

// 
bool CCharacter::DoForgeLikeScript(dbc::cChar *cszFunc, dbc::Long &lRet)
{
	if (!cszFunc || cszFunc[0] == '\0')
		return false;

	CPlayer	*pCPly = GetPlayer();
	if (!pCPly)
		return false;
	SForgeItem *pSItem = pCPly->GetForgeItem();
	if (!CheckForgeItem(pSItem))
		return false;

	LuaExecutionGuard luaExec(cszFunc);
	if (!luaExec.Entered())
		return false;
	if (!g_pLuaState)
	{
		ToLogService("lua", LogLevel::Error, "DoForgeLikeScript skipped because Lua state is null. function={}", cszFunc);
		return false;
	}

	LuaStackGuard luaStack(g_pLuaState);

	int	nParamNum = 0;
	int nRetNum = 1;
	lua_getglobal(g_pLuaState, cszFunc);
	if (!lua_isfunction(g_pLuaState, -1)) // 
	{
		lua_pop(g_pLuaState, 1);
		return false;
	}
	luabridge::push(g_pLuaState, static_cast<CCharacter*>(this));
	nParamNum++;
	for (int i = 0; i < defMAX_ITEM_FORGE_GROUP; i++)
	{
		lua_pushnumber(g_pLuaState, pSItem->SGroup[i].sGridNum);
		nParamNum++;
		for (short j = 0; j < pSItem->SGroup[i].sGridNum; j++)
		{
			lua_pushnumber(g_pLuaState, pSItem->SGroup[i].SGrid[j].sGridID);
			lua_pushnumber(g_pLuaState, pSItem->SGroup[i].SGrid[j].sItemNum);
			nParamNum += 2;
		}
	}
	int nState = lua_pcall(g_pLuaState, nParamNum, LUA_MULTRET, 0);
	if (nState != 0)
	{
		ToLogService("lua", LogLevel::Error, "DoString {}", cszFunc);
		lua_callalert(g_pLuaState, nState);
		luaStack.Restore();
		return false;
	}
	if (!TryReadLuaLongResult(g_pLuaState, cszFunc, lRet))
	{
		luaStack.Restore();
		return false;
	}
	luaStack.Restore();

	return true;
}

bool CCharacter::DoLifeSkillcript(dbc::cChar *cszFunc, dbc::Long &lRet)
{
	if (!cszFunc || cszFunc[0] == '\0')
		return false;

	CPlayer	*pCPly = GetPlayer();
	if (!pCPly)
		return false;
	SLifeSkillItem *pSItem = pCPly->GetLifeSkillItem();
	if(!ValidateLifeSkillItemShape(pSItem, "DoLifeSkillcript"))
		return false;
	for (int i = 0; i < pSItem->sbagCount; i++)
	{
		if (!m_CKitbag.GetGridContByID(pSItem->sGridID[i]))
			return false;
	}

	LuaExecutionGuard luaExec(cszFunc);
	if (!luaExec.Entered())
		return false;
	if (!g_pLuaState)
	{
		ToLogService("lua", LogLevel::Error, "DoLifeSkillcript skipped because Lua state is null. function={}", cszFunc);
		return false;
	}

	LuaStackGuard luaStack(g_pLuaState);
	int	nParamNum = 0;
	int nRetNum = 1;
	lua_getglobal(g_pLuaState, cszFunc);
	if (!lua_isfunction(g_pLuaState, -1)) // 
	{
		lua_pop(g_pLuaState, 1);
		return false;
	}

	luabridge::push(g_pLuaState, static_cast<CCharacter*>(this));
	nParamNum++;
	lua_pushnumber(g_pLuaState,pSItem->sbagCount);
	nParamNum++;

	for (int i = 0; i < pSItem->sbagCount; i++)
	{
		lua_pushnumber(g_pLuaState, pSItem->sGridID[i]);
		nParamNum ++;
	}
	
	lua_pushnumber(g_pLuaState,pSItem->sReturn);
	nParamNum++;
	int nState = lua_pcall(g_pLuaState, nParamNum, LUA_MULTRET, 0);
	if (nState != 0)
	{
		ToLogService("lua", LogLevel::Error, "DoString {}", cszFunc);
		lua_callalert(g_pLuaState, nState);
		luaStack.Restore();
		return false;
	}
	if (!TryReadLuaLongResult(g_pLuaState, cszFunc, lRet))
	{
		luaStack.Restore();
		return false;
	}
	luaStack.Restore();
	return true;
}

bool CCharacter::DoTigerScript(dbc::cChar *cszFunc)
{
	if (!cszFunc || cszFunc[0] == '\0')
		return false;

	CPlayer	*pCPly = GetPlayer();
	if (!pCPly)
		return false;

	LuaExecutionGuard luaExec(cszFunc ? cszFunc : "DoTigerScript");
	if (!luaExec.Entered())
		return false;
	if (!g_pLuaState)
	{
		ToLogService("lua", LogLevel::Error, "DoTigerScript skipped because Lua state is null. function={}", cszFunc ? cszFunc : "");
		return false;
	}

	LuaStackGuard luaStack(g_pLuaState);

	if(!strcmp(cszFunc, "TigerStart"))
	{
		int	nParamNum = 0;
		short sRet = 0;
		lua_getglobal(g_pLuaState, cszFunc);
		if (!lua_isfunction(g_pLuaState, -1)) // 
		{
			lua_pop(g_pLuaState, 1);
			return false;
		}
		luabridge::push(g_pLuaState, static_cast<CCharacter*>(this));
		nParamNum++;
		for(int i = 0; i < 3; i++)
		{
			lua_pushnumber(g_pLuaState, m_sTigerSel[i]);
			nParamNum++;
		}
		int nState = lua_pcall(g_pLuaState, nParamNum, LUA_MULTRET, 0);
		if (nState != 0)
		{
			ToLogService("lua", LogLevel::Error, "DoString {}", cszFunc);
			lua_callalert(g_pLuaState, nState);
			luaStack.Restore();
			return false;
		}

		for(int i = 0; i < 9; i++)
		{
			sRet = (short)lua_tonumber(g_pLuaState, i+1);
			if(sRet <= 0)
			{
				memset(m_sTigerItemID, 0, sizeof(m_sTigerItemID));
				memset(m_sTigerSel, 0, sizeof(m_sTigerSel));
				ToLogService("lua", LogLevel::Error, "DoString {}", cszFunc);
				lua_callalert(g_pLuaState, nState);
				luaStack.Restore();
				return false;
			}
			m_sTigerItemID[i] = sRet;
		}
		
		luaStack.Restore();
	}
	else if(!strcmp(cszFunc, "TigerStop"))
	{
		int	nParamNum = 0;
		lua_getglobal(g_pLuaState, cszFunc);
		if (!lua_isfunction(g_pLuaState, -1)) // 
		{
			lua_pop(g_pLuaState, 1);
			return false;
		}
		luabridge::push(g_pLuaState, static_cast<CCharacter*>(this));
		nParamNum++;
		for(int i = 0; i < 9; i++)
		{
			lua_pushnumber(g_pLuaState, m_sTigerItemID[i]);
			nParamNum++;
		}
		for(int i = 0; i < 3; i++)
		{
			lua_pushnumber(g_pLuaState, m_sTigerSel[i]);
			nParamNum++;
		}
		int nState = lua_pcall(g_pLuaState, nParamNum, LUA_MULTRET, 0);
		if (nState != 0)
		{
			ToLogService("lua", LogLevel::Error, "DoString {}", cszFunc);
			lua_callalert(g_pLuaState, nState);
			luaStack.Restore();
			return false;
		}

		luaStack.Restore();
	}

	return true;
}

void CCharacter::Reset()
{
	BreakAction();
	m_CSkillState.Reset();
	for (int i = 0; i < enumACTCONTROL_MAX; i++)
		SetActControl(i);
	m_SSeat.chIsSeat = 0;

	setAttr(ATTR_HP, m_CChaAttr.GetAttr(ATTR_MXHP));	// HP
	setAttr(ATTR_SP, m_CChaAttr.GetAttr(ATTR_MXSP));	// SP
}

void CCharacter::OnDie(DWORD dwCurTime)
{
	if (GetExistState() >= enumEXISTS_WITHERING) // 
	{
		if (m_SExistCtrl.lWitherTime == -1)
		{
			return;
		}
		else if (dwCurTime - m_SExistCtrl.ulTick >= (uLong)m_SExistCtrl.lWitherTime)
		{
			if (IsPlayerCha()) // 
			{
				if (m_chSelRelive != enumEPLAYER_RELIVE_NONE)
				{
					if (m_chSelRelive == enumEPLAYER_RELIVE_CITY) // 
					{
						if (IsBoat()) // 
						{
							BackToCity(true);

							g_luaAPI.Call("Relive", static_cast<CCharacter*>(this));
							if (getAttr(ATTR_HP) <= 0)
								//LG("", " %s(%d)HP\n", GetLogName(), getAttr(ATTR_JOB));
								ToLogService("errors", LogLevel::Error, "character {}({})after renascence compute HP is unlawful", GetLogName(), getAttr(ATTR_JOB));

							m_chSelRelive = enumEPLAYER_RELIVE_NONE;
							m_chReliveLv = 0;

						}
						else
						{
							BackToCity(true);

							g_luaAPI.Call("Relive", static_cast<CCharacter*>(this));
							if (getAttr(ATTR_HP) <= 0)
								//LG("", " %s(%d)HP\n", GetLogName(), getAttr(ATTR_JOB));
								ToLogService("errors", LogLevel::Error, "character {}({})after renascence compute HP is unlawful", GetLogName(), getAttr(ATTR_JOB));

							m_chSelRelive = enumEPLAYER_RELIVE_NONE;
							m_chReliveLv = 0;

						}
					}
					else if (m_chSelRelive == enumEPLAYER_RELIVE_ORIGIN)
					{
						if (m_chReliveLv > 0)
						{
							SubMap	*pCMap = GetSubMap();
							if (!pCMap)
							{
								ToLogService("errors", LogLevel::Error, "OnDie origin relive failed: null submap, character={}", GetLogName());
								return;
							}
							pCMap->GoOut(this);
							SetExistState(enumEXISTS_NATALITY);
							//m_timerScripts.Reset();

							m_chSelRelive = enumEPLAYER_RELIVE_NONE;
							m_chReliveLv = 0;

							g_luaAPI.Call("Relive_now", static_cast<CCharacter*>(this), (int)m_chReliveLv);
							if (getAttr(ATTR_HP) <= 0)
								//LG("", " %s(%d)HP\n", GetLogName(), getAttr(ATTR_JOB));
								ToLogService("errors", LogLevel::Error, "character {}({})after renascence compute HP is unlawful", GetLogName(), getAttr(ATTR_JOB));
							SwitchMap(pCMap, pCMap->GetName(), GetPos().x, GetPos().y, false, enumSWITCHMAP_DIE, pCMap->GetCopyNO());
						}
					}
					else if (m_chSelRelive == enumEPLAYER_RELIVE_MAP)
					{
						if (GetSubMap() && !GetSubMap()->GetMapRes()->IsRepatriateDie())
						{
							std::string	strScript = "get_repatriate_city_";
							strScript += GetSubMap()->GetName();
							auto repatCity = g_luaAPI.CallR<std::string>(strScript.c_str(), static_cast<CCharacter*>(this));
							if (repatCity)
								BackToCity(true, repatCity.value().c_str());
						}
					}
				}
			}
		}
	}
}


void CCharacter::AfterStepMove(void)
{
	// 
	if (IsBoat())
	{
		const long	clSwitchDist = 50 * 100;
		const long	clTarDist = 60 * 100;

		bool	bSwitch = false;
		Char	szTarMapName[MAX_MAPNAME_LENGTH];
		Long	lTarX, lTarY = GetPos().y;
		Point	SrcPos = {0, lTarY};

		SubMap	*pMap = GetSubMap();
		const Rect	&area = pMap->GetRange();
		if (!strcmp(pMap->GetName(), "garner"))
		{
			if (GetPos().x >= area.rbtm.x - clSwitchDist)
			{
				bSwitch = true;
				strncpy_s(szTarMapName, sizeof(szTarMapName), "magicsea", _TRUNCATE);
				lTarX = clTarDist;
				SrcPos.x = area.rbtm.x - clTarDist;
				pMap->MoveTo(this, SrcPos);
				//LG("enter_map", "garnermagicsea\n");
				ToLogService("map", "character boat will switch garner to magicsea");
			}
		}
		else if (!strcmp(pMap->GetName(), "magicsea"))
		{
			if (GetPos().x >= area.rbtm.x - clSwitchDist)
			{
				bSwitch = true;
				strncpy_s(szTarMapName, sizeof(szTarMapName), "darkblue", _TRUNCATE);
				lTarX = clTarDist;
				SrcPos.x = area.rbtm.x - clTarDist;
				pMap->MoveTo(this, SrcPos);
				//LG("enter_map", "magicseadarkblue\n");
				ToLogService("map", "character boat will switch magicsea to darkblue");
			}
			else if (GetPos().x <= area.ltop.x + clSwitchDist)
			{
				bSwitch = true;
				strncpy_s(szTarMapName, sizeof(szTarMapName), "garner", _TRUNCATE);
				lTarX = area.rbtm.x - clTarDist;
				SrcPos.x = area.ltop.x + clTarDist;
				pMap->MoveTo(this, SrcPos);
				//LG("enter_map", "magicseagarner\n");
				ToLogService("map", "character boat will switch magicsea to garner");
			}
		}
		else if (!strcmp(pMap->GetName(), "darkblue"))
		{
			if (GetPos().x <= area.ltop.x + clSwitchDist)
			{
				bSwitch = true;
				strncpy_s(szTarMapName, sizeof(szTarMapName), "magicsea", _TRUNCATE);
				lTarX = area.rbtm.x - clTarDist;
				SrcPos.x = area.ltop.x + clTarDist;
				pMap->MoveTo(this, SrcPos);
				//LG("enter_map", "darkbluemagicsea\n");
				ToLogService("map", "character boat will switch darkblue to magicsea");
			}
		}

		if (bSwitch) SwitchMap(pMap, szTarMapName, lTarX, lTarY);
	}
	//
}

void CCharacter::SubsequenceMove()
{
	if (!IsLiveing())
	{
		m_SMoveRedu.ulStartTick = GetTickCount();
		return; // 
	}

	if (GetMoveState() != enumMSTATE_ON)
	{
		SetExistState(GetMoveStopState());
		if (GetMoveStopState() == enumEXISTS_SLEEPING && m_pCChaRecord->sDormancy == 0)
		{
			// LG("host", "[%s] move to sleep end, set waiting\n", GetName());
			SetExistState(enumEXISTS_WAITING);
		}
	}

	if (GetMoveState() & enumMSTATE_BLOCK)
		AddBlockCnt();

	if (GetMoveState() & enumMSTATE_CANCEL || !(GetMoveState() & enumMSTATE_INRANGE))
		m_SMoveRedu.ulStartTick = GetTickCount();

	m_SMoveInit.STargetInfo.chType = 0;
	if(!m_CAction.DoNext(enumACTION_MOVE, m_SMoveProc.sState))
		m_SMoveRedu.ulStartTick = GetTickCount();
}

void CCharacter::SubsequenceFight()
{
	m_SMoveRedu.ulStartTick = GetTickCount();

	if (!IsLiveing())
	{
		return; // 
	}
	else if (GetFightState() != enumFSTATE_ON)
	{
		SetExistState(GetFightStopState());
	}

	m_CAction.DoNext(enumACTION_SKILL, m_SFightProc.sState);
}

//=============================================================================
// 
// chType 
// chReason .\client\scripts\table\NotifySet.txt
//=============================================================================
void CCharacter::FailedActionNoti(Char chType, Char chReason)
{
	//  :  
	auto pk = net::msg::serialize(net::msg::McFailedActionMessage{GetID(), chType, chReason});
	ReflectINFof(this, pk);
}

void CCharacter::EndAction(net::RPacket* pk)
{
	if (!IsLiveing())
	{
		return;
	}

	m_CAction.End();

	// log
	//
}

void CCharacter::BreakAction(net::RPacket* pk)
{
	m_CAction.Interrupt();
	ResetMove();
	ResetFight();
}

void CCharacter::AfterAttrChange(int nIdx, dbc::Long lOldVal, dbc::Long lNewVal)
{
}

void CCharacter::Die()
{
	SubMap	*pCMap = GetSubMap();

	BreakAction();
	m_CSkillState.Reset();
	for (int i = 0; i < enumACTCONTROL_MAX; i++)
		SetActControl(i);
	m_SSeat.chIsSeat = 0;
	m_chSelRelive = enumEPLAYER_RELIVE_NONE;
	m_chReliveLv = 0;
	if (IsPlayerOwnCha() && pCMap && !pCMap->GetMapRes()->IsRepatriateDie())
	{
		std::string	strScript = "check_repatriate_";
		strScript += pCMap->GetName();
		auto checkRepat = g_luaAPI.CallR<int>(strScript.c_str(), static_cast<CCharacter*>(this));
		if (checkRepat)
		{
			if (!checkRepat.value())
			{
				std::string	strScript = "get_repatriate_hint_";
				strScript += pCMap->GetName();
				auto hintResult = g_luaAPI.CallR<std::string>(strScript.c_str(), static_cast<CCharacter*>(this));
				if (hintResult)
					SetRelive(enumEPLAYER_RELIVE_MAP, 0, hintResult.value().c_str());
			}
		}
	}

	//if(IsPlayerCha() && pCMap)//2006.10.12wsj
	//{
	//	pCMap->OnPlayerDie(this);
	//}

	if(IsPlayerCha())
	{
		GetPlyMainCha()->ResetChaRelive();
	}

	if(IsPlayerFocusCha()) // 
	{
		SetWitherTime(0);
		if (IsBoat())
			SetResumeTime(0);
		else
			SetResumeTime(-1);
	}

	// 

	g_StallSystem.CloseStall(*this);

	if( GetPlayer() && (this == GetPlyMainCha() || IsBoat()) )
	{
		if( GetPlyMainCha()->m_pTradeData )
		{
			DWORD dwCharID = ( GetPlyMainCha() == GetPlyMainCha()->m_pTradeData->pRequest ) ? GetPlyMainCha()->m_pTradeData->pAccept->GetID():
					GetPlyMainCha()->m_pTradeData->pRequest->GetID();
			g_TradeSystem.Cancel( mission::TRADE_CHAR, *GetPlyMainCha(), dwCharID );
		}

		BYTE byNumBoat = GetPlayer()->GetNumBoat();
		for( BYTE i = 0; i < byNumBoat; i++ )
		{
			CCharacter* pBoat = GetPlayer()->GetBoat( i );
			if( pBoat )
			{
				if( pBoat->m_pTradeData )
				{
					DWORD dwCharID = ( pBoat == pBoat->m_pTradeData->pRequest ) ? pBoat->m_pTradeData->pAccept->GetID():
						pBoat->m_pTradeData->pRequest->GetID();
					g_TradeSystem.Cancel( mission::TRADE_BOAT, *pBoat, dwCharID );
				}
			}
		}
	}

	if (!IsPlayerCha() && pCMap)
	{
		if (this->InOutMapQueue())
		{
			//LG("", "%s!\n", GetLogName());
		}
		else
		{
			this->SetInOutMapQueue();
			SSwitchMapInfo	SwitchInfo;

			SwitchInfo.pSrcMap = pCMap;
			strncpy_s(SwitchInfo.szSrcMapName, sizeof(SwitchInfo.szSrcMapName), pCMap->GetName(), _TRUNCATE);
			SwitchInfo.SSrcPos = GetShape().centre;
			m_SFightProc.sState = enumFSTATE_TARGET_NO;
			strncpy_s(SwitchInfo.szTarMapName, sizeof(SwitchInfo.szTarMapName), SwitchInfo.szSrcMapName, _TRUNCATE);
			Point SPos;
			SPos = m_STerritory.centre;
			SPos.move(SecureRandomIntOrMin(0, 359, "JustDie.move"), 3 * 100);
			if (!pCMap->IsValidPos(SPos.x, SPos.y))
				SPos = m_STerritory.centre;
			SwitchInfo.STarPos = SPos;
			//m_SExistCtrl.lResumeTime = rand() % 4000 + m_SExistCtrl.lResumeTime - 2000;   <-- Maybe use this in the future for random spawn times.
			pCMap->m_COutMapCha.Add(this, GetID(), &SwitchInfo, enumCHA_TIMEER_ENTERMAP, m_SExistCtrl.lWitherTime, m_SExistCtrl.lResumeTime);
		}
	}
}

void CCharacter::JustDie(CCharacter *pCSrcCha)
{
	if (!pCSrcCha)
		return;
	g_EventHandler.Event_ChaDie(this, pCSrcCha);
}

//=============================================================================
// 
//=============================================================================
void CCharacter::MoveCity(cChar *szCityName, Long lMapCopyNO, Char chSwitchType)
{
	MPTimer t; t.Begin();

	SBirthPoint	*pSBirthP;
	if (!szCityName || szCityName[0] == '\0')
		pSBirthP = GetRandBirthPoint(GetLogName(), GetBirthCity());
	else
		pSBirthP = GetRandBirthPoint(GetLogName(), szCityName);
	if (!pSBirthP)
	{
		ToLogService("errors", LogLevel::Error, "MoveCity failed: no birth point, character={}", GetLogName());
		return;
	}

	SwitchMap(GetSubMap(), pSBirthP->szMapName,
		(pSBirthP->x + 2 - SecureRandomIntOrMin(0, 3, "MoveCity.x")) * 100,
		(pSBirthP->y + 2 - SecureRandomIntOrMin(0, 3, "MoveCity.y")) * 100,
		true, chSwitchType, lMapCopyNO);

	// temp...
	DWORD dwEndTime = t.End();
	if(dwEndTime > 20)
	{
		if (GetSubMap())
			//LG("script_time", "\t %s %s-->%s time = %d\n", GetLogName(), GetSubMap()->GetName(), pSBirthP->szMapName, dwEndTime);
			ToLogService("lua", LogLevel::Trace, "\tcharacter {} map switch({}-->{}) expend much time:time = {}", GetLogName(), GetSubMap()->GetName(), pSBirthP->szMapName, dwEndTime);
		else
			//LG("script_time", "\t %s ""-->%s time = %d\n", GetLogName(), pSBirthP->szMapName, dwEndTime);
			ToLogService("lua", LogLevel::Trace, "\tcharacter {} map switch(\"\"-->{}) expend much time:time = {}", GetLogName(), pSBirthP->szMapName, dwEndTime);
	}
}

//=============================================================================
// 
//=============================================================================

/*
void CCharacter::BackToCity(bool bDie, cChar *szCityName, Long lMapCpyNO, Char chSwitchType)
{
	SubMap    *pCMap = GetSubMap();
	if (!pCMap)
	{
		ToLogService("errors", LogLevel::Error, "BackToCity failed: null submap, character={}", GetLogName());
		return;
	}
	const char* currentMapName = pCMap->GetName();
	if (!currentMapName)
	{
		ToLogService("errors", LogLevel::Error, "BackToCity failed: source map name is null, character={}", GetLogName());
		return;
	}
	pCMap->GoOut(this);
	SetToMainCha(bDie);
	CCharacter    *pCMainCha = GetPlyMainCha();
	if (!pCMainCha)
	{
		ToLogService("errors", LogLevel::Error, "BackToCity failed: null main character, character={}", GetLogName());
		return;
	}
	pCMainCha->SetExistState(enumEXISTS_NATALITY);
	//pCMainCha->m_timerScripts.Reset();

	if (bDie && (!strcmp(pCMap->GetName(), "guildwar")))
	{
		if (GetGuildType() == emGldTypePirate)
		{
			szCityName = "guildwarpirateside";
		}
		else
		{
			szCityName = "guildwarnavyside";
		}
	}
	else if (bDie && (!strcmp(pCMap->GetName(), "guildwar2")))
	{
		if (GetGuildType() == emGldTypePirate)
		{
			szCityName = "guildwarpirateside2";
		}
		else
		{
			szCityName = "guildwarnavyside2";
		}
	}
	std::string city;
	if (g_luaAPI.HasFunction("RespawnAtPortal"))
	{
		auto respawnResult = g_luaAPI.CallR<std::string>("RespawnAtPortal", pCMainCha);
		if (respawnResult)
			city = respawnResult.value();
		else
			ToLogService("errors", LogLevel::Error, "Error : RespawnAtPortal failed to execute");
	}
	//szCityName = g_CParser.GetReturnString(0);

	if (city == "")
		pCMainCha->ResetBirthInfo();
	else
	{
		SBirthPoint    *pSBirthP;
		pSBirthP = GetRandBirthPoint(pCMainCha->GetName(), pCMainCha->GetSubMap()->GetName());
		SetBirthMap(pSBirthP->szMapName);
		SetPos(pSBirthP->x * 100, pSBirthP->y * 100);
	}
	pCMainCha->SwitchMap(pCMap, pCMainCha->GetBirthMap(), pCMainCha->GetPos().x, pCMainCha->GetPos().y, false, chSwitchType, lMapCpyNO);
}
*/
void CCharacter::BackToCity(bool bDie, cChar *szCityName, Long lMapCpyNO, Char chSwitchType)
{
	SubMap    *pCMap = GetSubMap();
	if (!pCMap)
	{
		ToLogService("errors", LogLevel::Error, "BackToCity failed: null submap, character={}", GetLogName());
		return;
	}
	const char* currentMapName = pCMap->GetName();
	if (!currentMapName)
	{
		ToLogService("errors", LogLevel::Error, "BackToCity failed: source map name is null, character={}", GetLogName());
		return;
	}
	pCMap->GoOut(this);
	SetToMainCha(bDie);
	CCharacter    *pCMainCha = GetPlyMainCha();
	if (!pCMainCha)
	{
		ToLogService("errors", LogLevel::Error, "BackToCity failed: null main character, character={}", GetLogName());
		return;
	}
	pCMainCha->SetExistState(enumEXISTS_NATALITY);
	//pCMainCha->m_timerScripts.Reset();

	// angelix@pkodev.net 7/31/2019
	auto respawnResult = g_luaAPI.CallR<std::string>("MapRespawnOnDeath", static_cast<CCharacter*>(pCMainCha), currentMapName);
	if (respawnResult)
		szCityName = respawnResult.value().c_str();
	//
	if (!szCityName || !strcmp(szCityName, ""))
		pCMainCha->ResetBirthInfo();
	else
	{
		SBirthPoint    *pSBirthP;
		pSBirthP = GetRandBirthPoint(GetLogName(), szCityName);
		if (!pSBirthP)
		{
			ToLogService("errors", LogLevel::Error, "BackToCity failed: no birth point, character={}, city={}", GetLogName(), szCityName);
			return;
		}
		SetBirthMap(pSBirthP->szMapName);
		SetPos(pSBirthP->x * 100, pSBirthP->y * 100);
	}
	pCMainCha->SwitchMap(pCMap, pCMainCha->GetBirthMap(), pCMainCha->GetPos().x, pCMainCha->GetPos().y, false, chSwitchType, lMapCpyNO);
}
void CCharacter::BackToCityEx(bool bDie, cChar *szCityName, Long lMapCpyNO, Char chSwitchType)
{
	SubMap	*pCMap = GetSubMap();
	if (!pCMap)
	{
		ToLogService("errors", LogLevel::Error, "BackToCityEx failed: null submap, character={}", GetLogName());
		return;
	}
	if (!pCMap->GetName())
	{
		ToLogService("errors", LogLevel::Error, "BackToCityEx failed: source map name is null, character={}", GetLogName());
		return;
	}
	pCMap->GoOut(this);
	SetToMainCha(bDie);
	CCharacter	*pCMainCha = GetPlyMainCha();
	if (!pCMainCha)
	{
		ToLogService("errors", LogLevel::Error, "BackToCityEx failed: null main character, character={}", GetLogName());
		return;
	}
	pCMainCha->SetExistState(enumEXISTS_NATALITY);
	//pCMainCha->m_timerScripts.Reset();

	if (!szCityName || !strcmp(szCityName, ""))
		pCMainCha->ResetBirthInfo();
	else
	{
		SBirthPoint	*pSBirthP;
		pSBirthP = GetRandBirthPoint(GetLogName(), szCityName);
		if (!pSBirthP)
		{
			ToLogService("errors", LogLevel::Error, "BackToCityEx failed: no birth point, character={}, city={}", GetLogName(), szCityName);
			return;
		}
		SetBirthMap(pSBirthP->szMapName);
		SetPos(pSBirthP->x * 100, pSBirthP->y * 100);
	}
	pCMainCha->SwitchMap(pCMap, pCMainCha->GetBirthMap(), pCMainCha->GetPos().x, pCMainCha->GetPos().y, false, chSwitchType, lMapCpyNO);
}

void CCharacter::SetToMainCha(bool bDie)
{
	if (!IsPlayerCha())
		return;
	CCharacter	*pCMainC = GetPlyMainCha();
	m_pCPlayer->SetLoginCha(enumLOGIN_CHA_MAIN, 0);
	m_pCPlayer->SetCtrlCha(pCMainC);
	if (IsBoat())
	{
		if (bDie)
			pCMainC->BoatDie(*this, *this);
		SetBirthMap("");
		SetPos(-1, -1);
	}
}

void CCharacter::BickerNotice( const char szData[], ... )
{
	// Modify by lark.li 20080801 begin
	char szTemp[250];
	memset(szTemp, 0, sizeof(szTemp));
	va_list list;
	va_start( list, szData );
	if (_vsnprintf_s(szTemp, sizeof(szTemp), _TRUNCATE, szData, list) < 0) szTemp[0] = '\0';
	// End
	va_end( list );

	//  : -
	auto packet = net::msg::serialize(net::msg::McBickerNoticeMessage{szTemp});
	this->ReflectINFof( this, packet );
}

void CCharacter::ColourNotice( DWORD rgb, const char szData[], ... )
{
	char szTemp[250];
	memset(szTemp, 0, sizeof(szTemp));
	va_list list;
	va_start( list, szData );
	if (_vsnprintf_s(szTemp, sizeof(szTemp), _TRUNCATE, szData, list) < 0) szTemp[0] = '\0';
	va_end( list );

	//  :  
	auto packet = net::msg::serialize(net::msg::McColourNoticeMessage{static_cast<int64_t>(rgb), szTemp});
	this->ReflectINFof( this, packet );
}

void CCharacter::SystemNotice( const char szData[], ... )
{
	// Modify by lark.li 20080801 begin
	char szTemp[250];
	memset(szTemp, 0, sizeof(szTemp));
	va_list list;
	va_start( list, szData );
	if (_vsnprintf_s(szTemp, sizeof(szTemp), _TRUNCATE, szData, list) < 0) szTemp[0] = '\0';
	// End
	va_end( list );

	//  :  
	auto packet = net::msg::serialize(net::msg::McSysInfoMessage{szTemp});
	this->ReflectINFof( this, packet );
}

void CCharacter::PopupNotice( const char szData[], ... )
{
	// Modify by lark.li 20080801 begin
	char szTemp[250];
	memset(szTemp, 0, sizeof(szTemp));
	va_list list;
	va_start( list, szData );
	if (_vsnprintf_s(szTemp, sizeof(szTemp), _TRUNCATE, szData, list) < 0) szTemp[0] = '\0';
	// End
	va_end( list );

	//  :  
	auto packet = net::msg::serialize(net::msg::McPopupNoticeMessage{szTemp});
	this->ReflectINFof( this, packet );
}

BOOL CCharacter::SetMissionPage( DWORD dwNpcID, BYTE byPrev, BYTE byNext, BYTE byState )
{
	if( GetPlayer() )
	{
		GetPlayer()->MisSetMissionPage( dwNpcID, byPrev, byNext, byState );
		return TRUE;
	}
	return FALSE;
}

BOOL CCharacter::GetMissionPage( DWORD dwNpcID, BYTE& byPrev, BYTE& byNext, BYTE& byState )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisGetMissionPage( dwNpcID, byPrev, byNext, byState );
	}
	return FALSE;
}

BOOL CCharacter::SetTempData( DWORD dwNpcID, WORD wID, BYTE byState, BYTE byType )
{
	if( GetPlayer() )
	{
		GetPlayer()->MisSetTempData( dwNpcID, wID, byState, byType );
		return TRUE;
	}
	return FALSE;
}

BOOL CCharacter::GetTempData( DWORD dwNpcID, WORD& wID, BYTE& byState, BYTE& byType )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisGetTempData( dwNpcID, wID, byState, byType );
	}
	return FALSE;
}

BOOL CCharacter::GetNumMission( DWORD dwNpcID, BYTE& byNum )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisGetNumMission( dwNpcID, byNum );
	}
	return FALSE;
}

BOOL CCharacter::GetNextMission( DWORD dwNpcID, BYTE& byIndex, WORD& wID, BYTE& byState )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisGetNextMission( dwNpcID, byIndex, wID, byState );
	}
	return FALSE;
}

BOOL CCharacter::GetMissionInfo( DWORD dwNpcID, BYTE byIndex, WORD& wID, BYTE& byState )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisGetMissionInfo( dwNpcID, byIndex, wID, byState );
	}
	return FALSE;
}

BOOL CCharacter::GetCharMission( DWORD dwNpcID, WORD wID, BYTE& byState )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisGetCharMission( dwNpcID, wID, byState );
	}
	return FALSE;
}

BOOL CCharacter::GetMissionState( DWORD dwNpcID, BYTE& byState )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisGetMissionState( dwNpcID, byState );
	}
	return FALSE;
}

BOOL CCharacter::AddMissionState( DWORD dwNpcID, WORD wID, BYTE byState )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisAddMissionState( dwNpcID, wID, byState );
	}
	return FALSE;
}

void CCharacter::SetEntityTime( DWORD dwTime )
{
	if( GetPlayer() == NULL )
		return;
	GetPlayer()->SetEntityTime( dwTime );
}

DWORD CCharacter::GetEntityTime()
{
	if( GetPlayer() == NULL )
		return 0;
	
	DWORD dwTime;
	if( !GetPlayer()->GetEntityTime( dwTime ) )
		return 0;

	return GetTickCount() - dwTime;
}

BOOL CCharacter::SetEntityState( DWORD dwEntityID, BYTE byState )
{
	if( GetPlayer() == NULL )
		return FALSE;
	//  :   
	auto packet = net::msg::serialize(net::msg::McEntityStateChangeMessage{
		static_cast<int64_t>(dwEntityID), static_cast<int64_t>(byState)
	});
	ReflectINFof( this, packet );
	return TRUE;
}

BOOL CCharacter::ResetMissionState( mission::CTalkNpc& npc )
{
	if( GetPlayer() == NULL )
		return FALSE;
	DWORD dwNpcID = npc.GetID();
	GetPlayer()->MisClearMissionState( dwNpcID );

	BYTE byState = 0;
	npc.MissionProc( *this, byState );

	//  :   NPC
	auto packet = net::msg::serialize(net::msg::McNpcStateChangeMessage{
		static_cast<int64_t>(npc.GetID()), static_cast<int64_t>(byState)
	});
	ReflectINFof( this, packet );
	return TRUE;
}

BOOL CCharacter::ClearMissionState( DWORD dwNpcID )
{	
	if( GetPlayer() )
	{
		return GetPlayer()->MisClearMissionState( dwNpcID );
	}
	return FALSE;
}

void CCharacter::MisLog()
{
	if( GetPlayer() )
	{
		GetPlayer()->MisGetMisLog();
	}
}

void CCharacter::MisLogInfo( WORD wMisID )
{
	if( GetPlayer() )
	{
		GetPlayer()->MisGetMisLogInfo( wMisID );
	}
}

void CCharacter::MisLogClear( WORD wMisID )
{
	if( GetPlayer() )
	{
		if( GetPlayer()->IsLuanchOut() )
		{
			if( GetPlayer()->GetLuanchOut()->m_pTradeData ) 
			{
				//SystemNotice( ",!" );
				SystemNotice( RES_STRING(GM_CHARACTER_CPP_00001) );
				return;
			}
		}

		if( m_pTradeData )
		{
			//SystemNotice( ",!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00001) );
			return;
		}
		GetPlayer()->MisCancelRole( wMisID );
	}
}

BOOL CCharacter::ConvoyNpc( WORD wRoleID, BYTE byIndex, WORD wNpcCharID, BYTE byAiType )
{
	if( GetPlayer() )
	{
		Point pos;
		pos = GetPos();
		pos.x += SecureRandomIntOrMin(0, 99, "ConvoyNpc.x");
		pos.y += SecureRandomIntOrMin(0, 99, "ConvoyNpc.y");
		SubMap* pSubMap = GetSubMap();
		if (!pSubMap)
			return FALSE;
		CCharacter* pNpc = pSubMap->ChaSpawn( wNpcCharID, enumCHACTRL_NPC, SecureRandomIntOrMin(0, 359, "ConvoyNpc.angle"), &pos, TRUE );
		if( !pNpc )
		{
			return FALSE;
		}

		// 
		pNpc->m_AIType = byAiType;
		pNpc->m_AITarget = this;
		pNpc->m_SFightInit.chTarType = 1;
		pNpc->m_SFightInit.lTarInfo1 = GetID();
		pNpc->m_SFightInit.lTarInfo2 = GetHandle();
		pNpc->m_SMoveInit.STargetInfo.chType = 1;
		pNpc->m_SMoveInit.STargetInfo.lInfo1 = GetID();
		pNpc->m_SMoveInit.STargetInfo.lInfo2 = GetHandle();

		if( !GetPlayer()->MisAddFollowNpc( wRoleID, byIndex, wNpcCharID, pNpc, byAiType ) )
		{
			pNpc->Free();
			return FALSE;
		}
		return TRUE;
	}
	return FALSE;
}

BOOL CCharacter::ClearConvoyNpc( WORD wRoleID, BYTE byIndex )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisClearFollowNpc( wRoleID, byIndex );
	}
	return FALSE;
}

BOOL CCharacter::ClearAllConvoyNpc( WORD wRoleID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisClearAllFollowNpc( wRoleID );
	}
	return FALSE;	
}

BOOL CCharacter::HasConvoyNpc( WORD wRoleID, BYTE byIndex )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisHasFollowNpc( wRoleID, byIndex );
	}
	return FALSE;
}

BOOL CCharacter::IsConvoyNpc( WORD wRoleID, BYTE byIndex, WORD wNpcCharID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisIsFollowNpc( wRoleID, byIndex, wNpcCharID );
	}
	return FALSE;
}

BOOL CCharacter::AddTrigger( const mission::TRIGGER_DATA& Data )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisAddTrigger( Data );
	}
	return FALSE;
}

BOOL CCharacter::ClearTrigger( WORD wTriggerID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisClearTrigger( wTriggerID );
	}
	return FALSE;
}

BOOL CCharacter::DeleteTrigger( WORD wTriggerID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisDelTrigger( wTriggerID );
	}

	return FALSE;
}

BOOL CCharacter::AddRole( WORD wID, WORD wParam )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisAddRole( wID, wParam );
	}
	return FALSE;
}

BOOL CCharacter::HasRole( WORD wID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisHasRole( wID );
	}
	return FALSE;
}

BOOL CCharacter::ClearRole( WORD wID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisClearRole( wID );
	}
	return FALSE;
}

BOOL CCharacter::GetMisScriptID( WORD wID, WORD& wScriptID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisGetMisScript( wID, wScriptID );
	}
	return FALSE;	
}

BOOL CCharacter::SetMissionComplete( WORD wRoleID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisSetMissionComplete( wRoleID );
	}
	return FALSE;
}

BOOL CCharacter::SetMissionFailure( WORD wRoleID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisSetMissionFailure( wRoleID );
	}
	return FALSE;
}

BOOL CCharacter::HasMissionFailure( WORD wRoleID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisHasMissionFailure( wRoleID );
	}
	return FALSE;
}

BOOL CCharacter::IsRoleFull()
{
	if( GetPlayer() ) 
	{
		return GetPlayer()->MisIsRoleFull(); 
	}
	return TRUE; 
}

BOOL CCharacter::SetFlag( WORD wID, WORD wFlag )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisSetFlag( wID, wFlag );
	}
	return FALSE;
}

BOOL CCharacter::ClearFlag( WORD wID, WORD wFlag )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisClearFlag( wID, wFlag );
	}
	return FALSE;
}

BOOL CCharacter::IsFlag( WORD wID, WORD wFlag )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisIsSet( wID, wFlag );
	}
	return FALSE;
}

BOOL CCharacter::IsValidFlag( WORD wFlag )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisIsValid( wFlag );
	}
	return FALSE;
}

BOOL CCharacter::SetRecord( WORD wRec )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisSetRecord( wRec );
	}
	return FALSE;
}

BOOL CCharacter::ClearRecord( WORD wRec )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisClearRecord( wRec );
	}
	return FALSE;
}

BOOL CCharacter::IsRecord( WORD wRec )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisIsRecord( wRec );
	}
	return FALSE;
}

BOOL CCharacter::IsValidRecord( WORD wRec )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisIsValidRecord( wRec );
	}
	return FALSE;
}

BOOL CCharacter::HasRandMission( WORD wRoleID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisHasRandMission( wRoleID );
	}
	return FALSE;
}

BOOL CCharacter::AddRandMission( WORD wRoleID, WORD wScriptID, BYTE byType, BYTE byLevel, DWORD dwExp, DWORD dwMoney, USHORT sPrizeData, USHORT sPrizeType, BYTE byNumData )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisAddRandMission( wRoleID, wScriptID, byType, byLevel, dwExp, dwMoney, sPrizeData, sPrizeType, byNumData );
	}
	return FALSE;
}

BOOL CCharacter::SetRandMissionData( WORD wRoleID, BYTE byIndex, const mission::MISSION_DATA& RandData )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisSetRandMissionData( wRoleID, byIndex, RandData );
	}
	return FALSE;
}

BOOL CCharacter::GetRandMission( WORD wRoleID, BYTE& byType, BYTE& byLevel, DWORD& dwExp, DWORD& dwMoney, USHORT& sPrizeData, USHORT& sPrizeType, BYTE& byNumData )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisGetRandMission( wRoleID, byType, byLevel, dwExp, dwMoney, sPrizeData, sPrizeType, byNumData );
	}
	return FALSE;
}

BOOL CCharacter::GetRandMissionData( WORD wRoleID, BYTE byIndex, mission::MISSION_DATA& RandData )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisGetRandMissionData( wRoleID, byIndex, RandData );
	}
	return FALSE;
}

BOOL CCharacter::HasSendNpcItemFlag( WORD wRoleID, WORD wNpcID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisHasSendNpcItemFlag( wRoleID, wNpcID );
	}
	return FALSE;
}

BOOL CCharacter::NoSendNpcItemFlag( WORD wRoleID, WORD wNpcID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisNoSendNpcItemFlag( wRoleID, wNpcID );
	}
	return FALSE;
}

BOOL CCharacter::HasRandMissionNpc( WORD wRoleID, WORD wNpcID, WORD wAreaID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisHasRandMissionNpc( wRoleID, wNpcID, wAreaID );
	}
	return FALSE;
}

BOOL CCharacter::CompleteRandMission( WORD wRoleID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisCompleteRandMission( wRoleID );
	}
	return FALSE;
}

BOOL CCharacter::FailureRandMission( WORD wRoleID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisFailureRandMission( wRoleID );
	}
	return FALSE;
}

BOOL CCharacter::AddRandMissionNum( WORD wRoleID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisAddRandMissionNum( wRoleID );
	}
	return FALSE;
}

BOOL CCharacter::ResetRandMission( WORD wRoleID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisResetRandMission( wRoleID );
	}
	return FALSE;
}

BOOL CCharacter::ResetRandMissionNum( WORD wRoleID )
{
	return ( GetPlayer() ) ? GetPlayer()->MisResetRandMissionNum( wRoleID ) : FALSE;
}

BOOL CCharacter::HasRandMissionCount( WORD wRoleID, WORD wCount )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisGetRandMissionCount( wRoleID ) >= wCount;
	}
	return FALSE;
}

BOOL CCharacter::GetRandMissionCount( WORD wRoleID, WORD& wCount )
{
	if( GetPlayer() )
	{
		wCount = GetPlayer()->MisGetRandMissionCount( wRoleID );
		return TRUE;
	}
	return FALSE;
}

BOOL CCharacter::GetRandMissionNum( WORD wRoleID, WORD& wNum )
{
	if( GetPlayer() ) 
	{
		wNum = GetPlayer()->MisGetRandMissionNum( wRoleID );
		return TRUE;
	}
	return FALSE;
}

BOOL CCharacter::SafeSale( BYTE byIndex, BYTE byCount, WORD& wItemID, DWORD& dwMoney )
{
	CCharacter* pMainCha = GetPlyMainCha();
	CPlayer* pPlayer = GetPlayer();
	if (!pMainCha || !pPlayer)
	{
		ToLogService("trade", LogLevel::Error, "SafeSale rejected: missing player/main character, character={}", GetName());
		return FALSE;
	}

	if(byCount == 0)
	{
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
		return FALSE;
	}

	if(pMainCha->m_CKitbag.IsPwdLocked())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00002));
		return FALSE;
	}
	///stall/trade dupe fix [ mothannakh 15/8/2019]/
	//check if trade mode
	if (GetTradeData())
	{
		SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00029));
		return FALSE;
	}
			//check if player stalling
	if (GetStallData())
	{
		//character.SystemNotice( "" );
		SystemNotice(RES_STRING(GM_CHARTRADE_CPP_00003));
		return FALSE;
	}

	////fix end end 
	//add by ALLEN 2007-10-16
		if(pMainCha->IsReadBook())
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00003));
		return FALSE;
	}

	USHORT sSize = m_CKitbag.GetCapacity();
	if( byIndex >= sSize )
	{
		//SystemNotice( "!ID = %d", byIndex );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00004), byIndex );
		return FALSE;
	}

	SItemGrid* pSaleGrid = m_CKitbag.GetGridContByID(byIndex);
	if (!pSaleGrid)
	{
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00007), byIndex );
		return FALSE;
	}

	wItemID = (WORD)m_CKitbag.GetID(byIndex);
	CItemRecord* pItem = GetItemRecordInfo( wItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "ID!ID = %d", wItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00005), wItemID );
		return FALSE;
	}

	if( !pItem->chIsTrade || !pSaleGrid->GetInstAttr(ITEMATTR_TRADABLE))
	{
		//SystemNotice( "%s!", pItem->szName.c_str() );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00006), pItem->szName.c_str() );
		return FALSE;
	}

	if(	pSaleGrid	)
	{
		if(	pSaleGrid->dwDBID )
		{
			SystemNotice(	"This item cannot be traded!"	);
			return	FALSE;
		}
	};

	if( !m_CKitbag.HasItem( byIndex ) )
	{
		//SystemNotice( "(%d)!", byIndex );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00007), byIndex );
		return FALSE;
	}

	if( m_CKitbag.GetNum(byIndex) < byCount )
	{
		//SystemNotice( "%s(%d)(%d)!", pItem->szName.c_str(), byCount, wItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00008), pItem->szName.c_str(), byCount, wItemID );
		return FALSE;
	}
	
	// 
	long unitPrice = pItem->lPrice;
	DWORD dwBoatID = 0;
	CCharacter* pBoatForSale = nullptr;
	if( pItem->sType == enumItemTypeBoat )
	{
		if (byCount != 1)
		{
			SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
			return FALSE;
		}
		dwBoatID = (DWORD)m_CKitbag.GetDBParam( enumITEMDBP_INST_ID, byIndex );
		pBoatForSale = pPlayer->GetBoat( dwBoatID );
		if( !pBoatForSale )
		{
			//SystemNotice( "!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00009) );
			return FALSE;
		}
		unitPrice = (long)pBoatForSale->getAttr( ATTR_BOAT_PRICE );
	}
	if (unitPrice < 0)
	{
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
		return FALSE;
	}

	DWORD saleMoney = 0;
	if (!TryComputeMoneyTotal(unitPrice / 2, byCount, saleMoney, "SafeSale", wItemID))
	{
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
		return FALSE;
	}

	DWORD dwCharMoney = 0;
	if (!TryComputeAddedMoney(this, saleMoney, dwCharMoney, "SafeSale"))
	{
		BickerNotice("Total money cannot exceed 2b...");
		return FALSE;
	}

	CKitbag originalBag = m_CKitbag;
	const Long originalMoney = getAttr(ATTR_GD);
	CKitbag stagedBag = originalBag;
	stagedBag.SetChangeFlag(false);

	SItemGrid Grid;
	Grid.sNum = byCount;
	Short sStageRet = StagePopKitbagItem(stagedBag, Grid, byIndex, static_cast<Short>(wItemID));
	if (sStageRet != enumKBACT_SUCCESS)
	{
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00007), byIndex );
		ToLogService("trade", LogLevel::Error, "SafeSale staging pop failed: character={}, item_id={}, count={}, pos={}, ret={}",
			GetName(), wItemID, static_cast<int>(byCount), static_cast<int>(byIndex), static_cast<int>(sStageRet));
		return FALSE;
	}

	m_CChaAttr.ResetChangeFlag();
	SetBoatAttrChangeFlag(false);

	m_CKitbag = stagedBag;
	dwMoney = saleMoney;
	setAttr( ATTR_GD, dwCharMoney );

	CCharacter* pDetachedBoat = nullptr;
	if (pBoatForSale)
	{
		pDetachedBoat = pPlayer->DetachBoat(dwBoatID, true);
		if (!pDetachedBoat)
		{
			m_CKitbag = originalBag;
			setAttr(ATTR_GD, originalMoney);
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00010), pItem->szName.c_str() );
			ToLogService("trade", LogLevel::Error, "SafeSale boat detach failed: character={}, boat_id={}", GetName(), dwBoatID);
			return enumITEMOPT_ERROR_UNUSE;
		}
	}

	if (!PersistCharacterAssetsTransaction(*this, nullptr, "SafeSale"))
	{
		if (pDetachedBoat && !pPlayer->AttachBoat(*pDetachedBoat, true))
		{
			ToLogService("errors", LogLevel::Error, "SafeSale rollback failed to reattach boat: character={}, boat_id={}", GetName(), dwBoatID);
		}
		m_CKitbag = originalBag;
		setAttr(ATTR_GD, originalMoney);
		SynKitbagNew( enumSYN_KITBAG_FROM_NPC );
		SynAttr( enumATTRSYN_TRADE );
		SyncBoatAttr(enumATTRSYN_TRADE);
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
		return FALSE;
	}
	if (pDetachedBoat)
		pDetachedBoat->Free();

	SynAttr( enumATTRSYN_TRADE );
	SyncBoatAttr(enumATTRSYN_TRADE);

	//SystemNotice( "%d%s(%d)(%d)!", byCount, pItem->szName.c_str(), dwMoney, dwCharMoney );
	SystemNotice( RES_STRING(GM_CHARACTER_CPP_00011), byCount, pItem->szName.c_str(), dwMoney, dwCharMoney );
	char szLog[128] = "";
	if (_snprintf_s(szLog, sizeof(szLog), _TRUNCATE, "%d%s", byCount, pItem->szName.c_str()) < 0)
	{
		szLog[0] = '\0';
		ToLogService("trade", "sell item log format overflow: item_id {}, count {}", pItem->lID, byCount);
	}
	ToLogService("trade", "[CHA_SELL] {} : {}", GetName(), szLog);

	// 
	RefreshNeedItem( wItemID );

	// 
	SynKitbagNew( enumSYN_KITBAG_FROM_NPC );

	// 
	LogAssets(enumLASSETS_TRADE);

	return TRUE;
}

BOOL CCharacter::ExchangeReq(short sSrcID, short sSrcNum, short sTarID, short sTarNum)
{
	//char szNpc[128] = "";
	char szNpc[128];
	CopyCharacterText(szNpc, sizeof(szNpc), RES_STRING(GM_CHARACTER_CPP_00012), "ExchangeReq.szNpc");
	CCharacter* pMainCha = GetPlyMainCha();
	if (!pMainCha || sSrcID <= 0 || sSrcNum <= 0 || sTarID <= 0 || sTarNum <= 0)
	{
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00013));
		return FALSE;
	}

	if (!pMainCha->HasItem( sSrcID, sSrcNum ))
	{
		//SystemNotice("!");
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00013));

		//  :      ()
		auto packet = net::msg::serialize(net::msg::McBlackMarketExchangeAsrMessage{0, 0, 0, 0, 0});
		this->ReflectINFof( this, packet );

		return FALSE;
	}

	//add by jilinlee 2007.8.3  0
	auto canExchange = g_luaAPI.CallR<int>("Can_Exchange", (int)sSrcID, (int)sSrcNum, (int)sTarID, (int)sTarNum);
	if (canExchange)
	{
		if(!canExchange.value())
		{
			//SystemNotice("!");
			SystemNotice(RES_STRING(GM_CHARACTER_CPP_00014));
			return FALSE;
		}
	}
	else
	{
		return FALSE;
	}
	//~~

	CKitbag originalBag = pMainCha->m_CKitbag;
	CKitbag stagedBag = originalBag;
	stagedBag.SetChangeFlag(false);
	if (!StageTakeItemByID(stagedBag, static_cast<USHORT>(sSrcID), static_cast<USHORT>(sSrcNum), "ExchangeReq"))
	{
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00013));
		return FALSE;
	}

	SItemGrid targetGrid;
	targetGrid.sID = sTarID;
	targetGrid.sNum = sTarNum;
	pMainCha->ItemInstance(enumITEM_INST_TASK, &targetGrid);
	Short sPushPos = defKITBAG_DEFPUSH_POS;
	const Short sPushRet = StagePushKitbagItem(*pMainCha, stagedBag, targetGrid, sPushPos);
	if (sPushRet != enumKBACT_SUCCESS)
	{
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00014));
		ToLogService("trade", LogLevel::Error, "ExchangeReq staging target push failed: character={}, src_id={}, src_num={}, tar_id={}, tar_num={}, ret={}",
			pMainCha->GetName(), sSrcID, sSrcNum, sTarID, sTarNum, static_cast<int>(sPushRet));
		return FALSE;
	}

	pMainCha->m_CKitbag = stagedBag;
	if (!PersistCharacterAssetsTransaction(*pMainCha, nullptr, "ExchangeReq"))
	{
		pMainCha->m_CKitbag = originalBag;
		pMainCha->SynKitbagNew(enumSYN_KITBAG_SYSTEM);
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00014));
		return FALSE;
	}

	pMainCha->AfterPeekItem(static_cast<USHORT>(sTarID), static_cast<USHORT>(sTarNum));
	pMainCha->RefreshNeedItem(static_cast<USHORT>(sSrcID));
	pMainCha->SynKitbagNew(enumSYN_KITBAG_SYSTEM);
	//SystemNotice("!");

	//  :      ()
	auto packet = net::msg::serialize(net::msg::McBlackMarketExchangeAsrMessage{
		1, static_cast<int64_t>(sSrcID), static_cast<int64_t>(sSrcNum),
		static_cast<int64_t>(sTarID), static_cast<int64_t>(sTarNum)
	});
	this->ReflectINFof( this, packet );

	return TRUE;
}

BOOL CCharacter::SafeBuy( WORD wItemID, BYTE byCount, BYTE byIndex, DWORD& dwMoney )
{
	CCharacter* pMainCha = GetPlyMainCha();
	if (!pMainCha)
	{
		ToLogService("trade", LogLevel::Error, "SafeBuy rejected: missing main character, character={}", GetName());
		return FALSE;
	}

	if(pMainCha->m_CKitbag.IsPwdLocked())
	{
		//SystemNotice("Item bar is locked!");
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00002));
		return FALSE;
	}
	///stall/trade dupe fix [ mothannakh 15/8/2019]/
	//check if trade mode
	if (pMainCha->GetTradeData())
	{
		SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00029));
		return FALSE;
	}
	//check if player stalling
	if (pMainCha->GetStallData())
	{
		//character.SystemNotice( "Stalling, not trading" );
		SystemNotice(RES_STRING(GM_CHARTRADE_CPP_00003));
		return FALSE;
	}

	//add by ALLEN 2007-10-16
		if(pMainCha->IsReadBook())
	{
		//SystemNotice("Reading, not trading!");
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00003));
		return FALSE;
	}

	CItemRecord* pItem = GetItemRecordInfo( wItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "The item ID is wrong, the item information cannot be found!ID = %d", wItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00005), wItemID );
		return FALSE;
	}

	if(byCount <= 0)
	{
		//SystemNotice("Data error, purchase failed!");
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
		return FALSE;
	}
	//mothannakh fix the npc exploit in src , 
	if (byCount > pItem->nPileMax)
	{

		BickerNotice("%s comes in Stacks of %d Only", pItem->szName.c_str(), pItem->nPileMax);
		return FALSE;
	}
	
	if (pItem->lPrice < 0)
	{
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
		return FALSE;
	}

	const unsigned long long totalCost = static_cast<unsigned long long>(pItem->lPrice) * static_cast<unsigned long long>(byCount);
	if (totalCost > kMaxCharacterMoney)
	{
		BickerNotice("Total cost cannot exceed 2b...");
		return FALSE;
	}
	dwMoney = static_cast<DWORD>(totalCost);
	USHORT sSize = m_CKitbag.GetCapacity();
	if( byIndex >= sSize )
	{
		//SystemNotice( "Item field index (% d) is invalid!", By Index );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00016), byIndex );
		return FALSE;
	}

	if( m_CKitbag.GetID( byIndex ) == wItemID )
	{
		if( !pItem->GetIsPile() )
		{
			//SystemNotice( "This item"% s "cannot be stacked!", pItem->szName.c_str() );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00017), pItem->szName.c_str() );
			return FALSE;
		}
	}

	DWORD dwCharMoney = 0;
	if (!TryReadCharacterMoney(this, dwCharMoney, "SafeBuy"))
		return FALSE;
	if( dwCharMoney < dwMoney )
	{
		//SystemNotice( "Your money (% d) is not enough to purchase% d items "% s"! Unit price (% d)", dwCharMoney,byCount, pItem->szName.c_str(), pItem->lPrice );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00018), dwCharMoney,byCount, pItem->szName.c_str(), pItem->lPrice );
		return FALSE;
	}
	USHORT sNum = byCount;

	CKitbag originalBag = m_CKitbag;
	const Long originalMoney = getAttr(ATTR_GD);
	CKitbag stagedBag = originalBag;
	stagedBag.SetChangeFlag(false);

	SItemGrid SGridCont;
	SGridCont.sID = wItemID;
	SGridCont.sNum = byCount;
	ItemInstance( enumITEM_INST_BUY, &SGridCont );
	
	// Deposit instantiated items
	Short sPushPos = defKITBAG_DEFPUSH_POS;
	Short sPushRet = StagePushKitbagItem(*this, stagedBag, SGridCont, sPushPos);
	if( sPushRet == enumKBACT_ERROR_LOCK ) // Item bar is locked
	{
		ItemOprateFailed( enumITEMOPT_ERROR_KBLOCK );
		return FALSE;
	}
	else if( sPushRet == enumKBACT_ERROR_PUSHITEMID ) // Item does not exist
	{
		ItemOprateFailed( enumITEMOPT_ERROR_NONE );
		return FALSE;
	}
	else if( sPushRet == enumKBACT_ERROR_FULL ) // Item bar is full, reducing purchases
	{
		// Get item trigger event
		sNum = sNum - SGridCont.sNum;
		if( sNum == 0 ) 
		{
			//SystemNotice( "Your inventory is full and you cannot buy items!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00019) );
			return TRUE;
		}
	}
	else if( sPushRet == enumKBACT_SUCCESS )
	{
		sNum = byCount;
	}
	else
	{
		ItemOprateFailed( enumITEMOPT_ERROR_NONE );
		return FALSE;
	}

	DWORD finalCost = 0;
	if (!TryComputeMoneyTotal(pItem->lPrice, sNum, finalCost, "SafeBuy.final", wItemID))
		return FALSE;
	if (dwCharMoney < finalCost)
		return FALSE;
	dwMoney = finalCost;
	dwCharMoney -= dwMoney;

	m_CChaAttr.ResetChangeFlag();
	SetBoatAttrChangeFlag(false);
	m_CKitbag = stagedBag;
	setAttr( ATTR_GD, dwCharMoney );
	if (!PersistCharacterAssetsTransaction(*this, nullptr, "SafeBuy"))
	{
		m_CKitbag = originalBag;
		setAttr(ATTR_GD, originalMoney);
		SynKitbagNew( enumSYN_KITBAG_FROM_NPC );
		SynAttr( enumATTRSYN_TRADE );
		SyncBoatAttr(enumATTRSYN_TRADE);
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
		return FALSE;
	}

	// Get item trigger event
	AfterPeekItem( wItemID, sNum );
	SynAttr( enumATTRSYN_TRADE );
	SyncBoatAttr(enumATTRSYN_TRADE);
	SynKitbagNew( enumSYN_KITBAG_FROM_NPC );

	//SystemNotice( "You have purchased% d "% s" and spent (% d) money! Balance (%d)", sNum, pItem->szName.c_str(), dwMoney, dwCharMoney );
	SystemNotice( RES_STRING(GM_CHARACTER_CPP_00020), sNum, pItem->szName.c_str(), dwMoney, dwCharMoney );
	char szLog[128] = "";
	if (_snprintf_s(szLog, sizeof(szLog), _TRUNCATE, "%d??%s", sNum, pItem->szName.c_str()) < 0)
	{
		szLog[0] = '\0';
		ToLogService("trade", "buy item log format overflow: item_id {}, count {}", pItem->lID, sNum);
	}
	ToLogService("trade", "[CHA_BUY] {} : {}", GetName(), szLog);

	// Database save
	LogAssets(enumLASSETS_TRADE);

	return TRUE;
}

BOOL CCharacter::GetSaleGoodsItem( DWORD dwBoatID, BYTE byIndex, WORD& wItemID )
{
	if( m_pCPlayer )
	{
		USHORT sBerthID, sxPos, syPos, sDir;
		m_pCPlayer->GetBerth( sBerthID, sxPos, syPos, sDir );

		BYTE byNumBoat = m_pCPlayer->GetNumBoat();
		for( BYTE i = 0; i < byNumBoat; i++ )
		{
			CCharacter* pBoat = m_pCPlayer->GetBoat( i );
			if( pBoat && pBoat->GetID() == dwBoatID && sBerthID == pBoat->getAttr( ATTR_BOAT_BERTH ) )
			{
				CKitbag& Bag = pBoat->m_CKitbag;
				USHORT sSize = Bag.GetCapacity();
				if( byIndex >= sSize )
				{
        			//SystemNotice( "!ID = %d", byIndex );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00004), byIndex );
					return FALSE;
				}

				wItemID = (WORD)Bag.GetID( byIndex );
				return TRUE;
			}
		}
	}
	return FALSE;
}

BOOL CCharacter::SafeSaleGoods( DWORD dwBoatID, BYTE byIndex, BYTE byCount, WORD& wItemID, DWORD& dwMoney )
{
	if( m_pCPlayer )
	{
		CCharacter* pMainCha = GetPlyMainCha();
		if (!pMainCha)
		{
			ToLogService("trade", LogLevel::Error, "SafeSaleGoods rejected: missing main character, character={}", GetName());
			return FALSE;
		}
		if (byCount == 0)
		{
			SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
			return FALSE;
		}

		USHORT sBerthID, sxPos, syPos, sDir;
		m_pCPlayer->GetBerth( sBerthID, sxPos, syPos, sDir );

		BYTE byNumBoat = m_pCPlayer->GetNumBoat();
		for( BYTE i = 0; i < byNumBoat; i++ )
		{
			CCharacter* pBoat = m_pCPlayer->GetBoat( i );
			if( pBoat && pBoat->GetID() == dwBoatID && sBerthID == pBoat->getAttr( ATTR_BOAT_BERTH ) )
			{
				CKitbag& Bag = pBoat->m_CKitbag;
				USHORT sSize = Bag.GetCapacity();

				if(pMainCha->m_CKitbag.IsPwdLocked())
				{
					//SystemNotice( "Item bar is locked!" );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00002) );
					return FALSE;
				}
				//stall/trade dupe fix [ mothannakh 15/8/2019]/
				//check if trade mode
				if (pMainCha->GetTradeData())
				{
					SystemNotice(RES_STRING(GM_CHARSTALL_CPP_00029));
					return FALSE;
				}
				//check if player stalling
				if (pMainCha->GetStallData())
				{
					//character.SystemNotice( "Stalling, not trading" );
					SystemNotice(RES_STRING(GM_CHARTRADE_CPP_00003));
					return FALSE;
				}

				//add by ALLEN 2007-10-16
				if(pMainCha->IsReadBook())
				{
					//SystemNotice( "Reading, not trading!" );
					SystemNotice(RES_STRING(GM_CHARACTER_CPP_00003));
					return FALSE;
				}
				if( byIndex >= sSize )
				{
					//SystemNotice( "Item field index error!ID = %d", byIndex );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00004), byIndex );
					return FALSE;
				}

				wItemID = (WORD)Bag.GetID(byIndex);
				CItemRecord* pItem = GetItemRecordInfo( wItemID );
				if( pItem == NULL )
				{
					//SystemNotice( "The item ID is wrong, the item information cannot be found!ID = %d", wItemID );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00005), wItemID );
					return FALSE;
				}

				if( pItem->sType == enumItemTypeMission )
				{
					//SystemNotice( "Quest prop "% s" cannot be traded!", pItem->szName.c_str() );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00021), pItem->szName.c_str() );
					return FALSE;
				}

				if( !Bag.HasItem( byIndex ) )
				{
					//SystemNotice( "No item information was found for the item index field (% d)!", byIndex );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00007), byIndex );
					return FALSE;
				}

				if( Bag.GetNum(byIndex) < byCount )
				{
					//SystemNotice( "The quantity (% d) of the sale item "% s" is insufficient, the total number (%d)!", pItem->szName.c_str(), byCount, wItemID );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00008), pItem->szName.c_str(), byCount, wItemID );
					return FALSE;
				}

				if (pItem->lPrice < 0)
				{
					SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
					return FALSE;
				}

				DWORD saleMoney = 0;
				if (!TryComputeMoneyTotal(pItem->lPrice / 2, byCount, saleMoney, "SafeSaleGoods", wItemID))
				{
					SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
					return FALSE;
				}
				DWORD dwCharMoney = 0;
				if (!TryComputeAddedMoney(this, saleMoney, dwCharMoney, "SafeSaleGoods"))
				{
					BickerNotice("Total money cannot exceed 2b...");
					return FALSE;
				}

				// Judge discarded captain's certificate
				DWORD soldBoatID = 0;
				CCharacter* pSoldBoat = nullptr;
				if( pItem->sType == enumItemTypeBoat )
				{
					if (byCount != 1)
					{
						SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
						return FALSE;
					}
					soldBoatID = (DWORD)Bag.GetDBParam( enumITEMDBP_INST_ID, byIndex );
					pSoldBoat = m_pCPlayer->GetBoat(soldBoatID);
					if( !pSoldBoat || pSoldBoat == pBoat )
					{
						SystemNotice( RES_STRING(GM_CHARACTER_CPP_00010), pItem->szName.c_str() );
						return enumITEMOPT_ERROR_UNUSE;
					}
				}

				CKitbag originalBoatBag = Bag;
				const Long originalMoney = getAttr(ATTR_GD);
				CKitbag stagedBoatBag = originalBoatBag;
				stagedBoatBag.SetChangeFlag(false);

				SItemGrid Grid;
				Grid.sNum = byCount;
				Short sStageRet = StagePopKitbagItem(stagedBoatBag, Grid, byIndex, static_cast<Short>(wItemID));
				if( sStageRet != enumKBACT_SUCCESS )
				{
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00022), pBoat->GetName() );
					ToLogService("trade", LogLevel::Error, "SafeSaleGoods staging pop failed: character={}, boat={}, item_id={}, count={}, pos={}, ret={}",
						GetName(), pBoat->GetName(), wItemID, static_cast<int>(byCount), static_cast<int>(byIndex), static_cast<int>(sStageRet));
					return FALSE;
				}

				m_CChaAttr.ResetChangeFlag();
				SetBoatAttrChangeFlag(false);

				pBoat->m_CKitbag = stagedBoatBag;
				dwMoney = saleMoney;
				setAttr( ATTR_GD, dwCharMoney );

				CCharacter* pDetachedBoat = nullptr;
				if (pSoldBoat)
				{
					pDetachedBoat = m_pCPlayer->DetachBoat(soldBoatID, true);
					if (!pDetachedBoat)
					{
						pBoat->m_CKitbag = originalBoatBag;
						setAttr(ATTR_GD, originalMoney);
						SystemNotice( RES_STRING(GM_CHARACTER_CPP_00010), pItem->szName.c_str() );
						ToLogService("trade", LogLevel::Error, "SafeSaleGoods boat detach failed: character={}, sold_boat_id={}", GetName(), soldBoatID);
						return enumITEMOPT_ERROR_UNUSE;
					}
				}

				if (!PersistCharacterAssetsTransaction(*this, pBoat, "SafeSaleGoods"))
				{
					if (pDetachedBoat && !m_pCPlayer->AttachBoat(*pDetachedBoat, true))
					{
						ToLogService("errors", LogLevel::Error, "SafeSaleGoods rollback failed to reattach boat: character={}, sold_boat_id={}", GetName(), soldBoatID);
					}
					pBoat->m_CKitbag = originalBoatBag;
					setAttr(ATTR_GD, originalMoney);
					pBoat->SynKitbagNew( enumSYN_KITBAG_FROM_NPC );
					SynAttr( enumATTRSYN_TRADE );
					SyncBoatAttr(enumATTRSYN_TRADE);
					SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
					return FALSE;
				}
				if (pDetachedBoat)
					pDetachedBoat->Free();

				pBoat->SynKitbagNew( enumSYN_KITBAG_FROM_NPC );
				SynAttr( enumATTRSYN_TRADE );
				SyncBoatAttr(enumATTRSYN_TRADE);

				// Database save
				pBoat->LogAssets(enumLASSETS_TRADE);

				//SystemNotice( "You sold% d "% s" items and got (% d) money, total(%d)!", byCount, pItem->szName.c_str(), dwMoney, dwCharMoney );				
				SystemNotice( RES_STRING(GM_CHARACTER_CPP_00011), byCount, pItem->szName.c_str(), dwMoney, dwCharMoney );				
				
				char szLog[128] = "";
				if (_snprintf_s(szLog, sizeof(szLog), _TRUNCATE, "%d??%s", byCount, pItem->szName.c_str()) < 0)
				{
					szLog[0] = '\0';
					ToLogService("trade", "boat sell item log format overflow: item_id {}, count {}", pItem->lID, byCount);
				}
				ToLogService("trade", "[BOAT_SYS] {} : {}", GetName(), szLog);
				return TRUE;
			}
		}
	}
	
	return FALSE;
}

BOOL CCharacter::SafeBuyGoods( DWORD dwBoatID, WORD wItemID, BYTE byCount, BYTE byIndex, DWORD& dwMoney )
{
	if( m_pCPlayer )
	{
		CCharacter* pMainCha = GetPlyMainCha();
		if (!pMainCha)
		{
			ToLogService("trade", LogLevel::Error, "SafeBuyGoods rejected: missing main character, character={}", GetName());
			return FALSE;
		}
		if (byCount == 0)
		{
			SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
			return FALSE;
		}

		USHORT sBerthID, sxPos, syPos, sDir;
		m_pCPlayer->GetBerth( sBerthID, sxPos, syPos, sDir );

		BYTE byNumBoat = m_pCPlayer->GetNumBoat();
		for( BYTE i = 0; i < byNumBoat; i++ )
		{
			CCharacter* pBoat = m_pCPlayer->GetBoat( i );
			if( pBoat && pBoat->GetID() == dwBoatID && sBerthID == pBoat->getAttr( ATTR_BOAT_BERTH ) )
			{
				CItemRecord* pItem = GetItemRecordInfo( wItemID );
				if( pItem == NULL )
				{
					//SystemNotice( "Item ID is wrong, the item information cannot be found!ID = %d", wItemID );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00005), wItemID );
					return FALSE;
				}
				if (pItem->lPrice < 0)
				{
					SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
					return FALSE;
				}

				CKitbag& Bag = pBoat->m_CKitbag;
				USHORT sSize = Bag.GetCapacity();
				if(pMainCha->m_CKitbag.IsPwdLocked())
				{
					//SystemNotice( "Item bar is locked!" );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00002) );
					return FALSE;
				}

				//add by ALLEN 2007-10-16
				if(pMainCha->IsReadBook())
				{
					//SystemNotice( "Reading, not trading!" );
					SystemNotice(RES_STRING(GM_CHARACTER_CPP_00003));
					return FALSE;
				}
				//mothannakh fix the npc exploit in src , 
				if (byCount > pItem->nPileMax)
				{

					BickerNotice("%s comes in Stacks of %d Only", pItem->szName.c_str(), pItem->nPileMax);
					return FALSE;
				}
				//
				if( byIndex >= sSize )
				{
					//SystemNotice( "Item field index (% d) is invalid! ", byIndex );
					SystemNotice(RES_STRING(GM_CHARACTER_CPP_00016), byIndex );
					return FALSE;
				}

				if( Bag.GetID( byIndex ) == wItemID )
				{
					if( !pItem->GetIsPile() )
					{
						//SystemNotice( "The item "% s" cannot be stacked!", pItem->szName.c_str() );
						SystemNotice( RES_STRING(GM_CHARACTER_CPP_00017), pItem->szName.c_str() );
						return FALSE;
					}
				}

				// Calculate the total price of an item
				USHORT sNum = byCount;
				DWORD initialCost = 0;
				if (!TryComputeMoneyTotal(pItem->lPrice, byCount, initialCost, "SafeBuyGoods", wItemID))
					return FALSE;

				DWORD dwCharMoney = 0;
				if (!TryReadCharacterMoney(this, dwCharMoney, "SafeBuyGoods"))
					return FALSE;
				if( dwCharMoney < initialCost )
				{
					//SystemNotice( "Your money (% d) is not enough to purchase% d items "% s"!??(%d)", dwCharMoney,byCount, pItem->szName.c_str(), dwPrice );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00018), dwCharMoney,byCount, pItem->szName.c_str(), pItem->lPrice );
					return FALSE;
				}				

				CKitbag originalBoatBag = Bag;
				const Long originalMoney = getAttr(ATTR_GD);
				CKitbag stagedBoatBag = originalBoatBag;
				stagedBoatBag.SetChangeFlag(false);

				SItemGrid SGridCont;
				SGridCont.sID = wItemID;
				SGridCont.sNum = byCount;
				pBoat->ItemInstance( enumITEM_INST_BUY, &SGridCont );

				Short sPushPos = defKITBAG_DEFPUSH_POS;
				Short sPushRet = StagePushKitbagItem(*pBoat, stagedBoatBag, SGridCont, sPushPos);
				if( sPushRet == enumKBACT_ERROR_LOCK ) // Item bar is locked
				{
					ItemOprateFailed( enumITEMOPT_ERROR_KBLOCK );
					return FALSE;
				}
				else if( sPushRet == enumKBACT_ERROR_PUSHITEMID ) // Item does not exist
				{
					ItemOprateFailed( enumITEMOPT_ERROR_NONE );
					return FALSE;
				}
				else if( sPushRet == enumKBACT_ERROR_FULL ) // Item bar is full, reducing purchases
				{
					// Get item trigger event
					sNum = sNum - SGridCont.sNum;
					if( sNum == 0 ) 
					{
						//SystemNotice( "Your inventory is full and you cannot buy items!" );
						SystemNotice( RES_STRING(GM_CHARACTER_CPP_00019) );
						return TRUE;
					}
				}
				else if( sPushRet == enumKBACT_SUCCESS )
				{
					sNum = byCount;
				}
				else
				{
					ItemOprateFailed( enumITEMOPT_ERROR_NONE );
					return FALSE;
				}

				DWORD finalCost = 0;
				if (!TryComputeMoneyTotal(pItem->lPrice, sNum, finalCost, "SafeBuyGoods.final", wItemID))
					return FALSE;
				if (dwCharMoney < finalCost)
					return FALSE;
				dwMoney = finalCost;
				dwCharMoney -= dwMoney;

				m_CChaAttr.ResetChangeFlag();
				SetBoatAttrChangeFlag(false);
				pBoat->m_CKitbag = stagedBoatBag;
				setAttr( ATTR_GD, dwCharMoney );
				if (!PersistCharacterAssetsTransaction(*this, pBoat, "SafeBuyGoods"))
				{
					pBoat->m_CKitbag = originalBoatBag;
					setAttr(ATTR_GD, originalMoney);
					pBoat->SynKitbagNew( enumSYN_KITBAG_FROM_NPC );
					SynAttr( enumATTRSYN_TRADE );
					SyncBoatAttr(enumATTRSYN_TRADE);
					SystemNotice(RES_STRING(GM_CHARACTER_CPP_00015));
					return FALSE;
				}

				// Get item trigger event
				AfterPeekItem( wItemID, sNum );
				pBoat->SynKitbagNew( enumSYN_KITBAG_FROM_NPC );
				SynAttr( enumATTRSYN_TRADE );
				SyncBoatAttr(enumATTRSYN_TRADE);

				// Database save
				pBoat->LogAssets(enumLASSETS_TRADE);

				//SystemNotice( "You have purchased% d "% s" and spent (% d) money! Balance (% d)", sNum, pItem->szName.c_str(), dwMoney, dwCharMoney );
				SystemNotice( RES_STRING(GM_CHARACTER_CPP_00020), sNum, pItem->szName.c_str(), dwMoney, dwCharMoney );
				
				char szLog[128] = "";
				if (_snprintf_s(szLog, sizeof(szLog), _TRUNCATE, "%d??%s", sNum, pItem->szName.c_str()) < 0)
				{
					szLog[0] = '\0';
					ToLogService("trade", "system boat buy item log format overflow: item_id {}, count {}", pItem->lID, sNum);
				}
				ToLogService("trade", "[SYS_BOAT] {} : {}", GetName(), szLog);

				return TRUE;
			}
		}
	}
	
	return FALSE;
}

bool CCharacter::SetNarmalSkillState(bool bAdd, uChar uchStateID, uChar uchStateLv)
{
	if (bAdd)
		return AddSkillState(0, GetID(), GetHandle(), enumSKILL_TYPE_SELF, enumSKILL_TAR_LORS, enumSKILL_EFF_HELPFUL, uchStateID, uchStateLv, -1);
	else
		return DelSkillState(uchStateID);
}

bool CCharacter::StallAction(bool bLock)
{
	SSkillGrid	*pSSkillCont = m_CSkillBag.GetSkillContByID(241);
	if (pSSkillCont)
		return SetNarmalSkillState(bLock, SSTATE_STALL, pSSkillCont->chLv);
	else
		return false;
}

void CCharacter::AddMoney( const char szName[], DWORD dwMoney )
{
	m_CChaAttr.ResetChangeFlag();
	DWORD currentMoney = 0;
	if (!TryReadCharacterMoney(this, currentMoney, "AddMoney"))
		return;

	const unsigned long long totalMoney = static_cast<unsigned long long>(currentMoney) + static_cast<unsigned long long>(dwMoney);
	DWORD dwCharMoney = 0;
	if (totalMoney > kMaxCharacterMoney)
	{
		ToLogService("trade", LogLevel::Error, "AddMoney capped at max: character={}, current={}, delta={}, total={}",
			GetName(), currentMoney, dwMoney, totalMoney);
		dwCharMoney = kMaxCharacterMoney;
	}
	else
	{
		dwCharMoney = static_cast<DWORD>(totalMoney);
	}
	setAttr( ATTR_GD, dwCharMoney );

	// 
	SynAttr( enumATTRSYN_TASK );
	//SystemNotice( "%s%d(%d)!", szName, dwMoney, dwCharMoney );
	//ColourNotice(0xb5eb8e, "Received %dg (Total: %dg)", dwMoney, dwCharMoney );
	SystemNotice( RES_STRING(GM_CHARACTER_CPP_00023), szName, dwMoney, dwCharMoney );
}

BOOL CCharacter::TakeMoney( const char szName[], DWORD dwMoney )
{
	m_CChaAttr.ResetChangeFlag();
	DWORD dwCharMoney = 0;
	if (!TryReadCharacterMoney(this, dwCharMoney, "TakeMoney"))
		return FALSE;
	if( dwCharMoney < dwMoney )
		return FALSE;
	dwCharMoney -= dwMoney;
	setAttr( ATTR_GD, dwCharMoney );

	// 
	SynAttr( enumATTRSYN_TASK );
	//SystemNotice( "%s%d(%d)!", szName, dwMoney, dwCharMoney );
	SystemNotice( RES_STRING(GM_CHARACTER_CPP_00024), szName, dwMoney, dwCharMoney );
	return TRUE;
}

BOOL CCharacter::HasMoney( DWORD dwMoney )
{
	DWORD currentMoney = 0;
	return TryReadCharacterMoney(this, currentMoney, "HasMoney") && currentMoney >= dwMoney;
}

BOOL CCharacter::MakeItem( USHORT sItemID, USHORT sCount, USHORT& sItemPos, BYTE byAddType, BYTE bySoundType )
{
	if( sCount <= 0 ) return FALSE;
	CItemRecord* pItem = GetItemRecordInfo( sItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "MakeItem:!ID = %d", sItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00025), sItemID );
		return FALSE;
	}

	SItemGrid SGridCont;
	SGridCont.sID = sItemID;
	SGridCont.sNum = sCount;
	ItemInstance( byAddType, &SGridCont );
	
	// 
	m_CKitbag.SetChangeFlag(false);
	Short sPushPos = defKITBAG_DEFPUSH_POS;
	Short sPushRet = KbPushItem( true, true, &SGridCont, sPushPos );
	if( sPushRet == enumKBACT_ERROR_LOCK ) // 
	{
		ItemOprateFailed( enumITEMOPT_ERROR_KBLOCK );
		return FALSE;
	}
	else if( sPushRet == enumKBACT_ERROR_PUSHITEMID ) // 
	{
		ItemOprateFailed( enumITEMOPT_ERROR_NONE );
		return FALSE;
	}
	else if( sPushRet == enumKBACT_ERROR_FULL ) // 
	{
		ItemOprateFailed( enumKBACT_ERROR_FULL );
		return FALSE;
	}
	else if( sPushRet == enumKBACT_SUCCESS )
	{
		// 
		AfterPeekItem( sItemID, sCount );
	}

	sItemPos = sPushPos;
	SynKitbagNew( enumSYN_KITBAG_SYSTEM );
	//SystemNotice( "%s%d%s!", "", sCount, pItem->szName.c_str() );
	SystemNotice( RES_STRING(GM_CHARACTER_CPP_00026), RES_STRING(GM_CHARACTER_CPP_00012), sCount, pItem->szName.c_str() );
	char szLog[128] = "";
	if (_snprintf_s(szLog, sizeof(szLog), _TRUNCATE, "%d%s", sCount, pItem->szName.c_str()) < 0)
	{
		szLog[0] = '\0';
		ToLogService("trade", "mission item log format overflow: item_id {}, count {}", sItemID, sCount);
	}
	ToLogService("trade", "[CHA_MIS] {} : {}", GetName(), szLog);

	return TRUE;
}

BOOL CCharacter::GiveItem( USHORT sItemID, USHORT sCount, BYTE byAddType, BYTE bySoundType, BOOL isTradable, LONG expiration, Short* posID )
{
	if( sCount <= 0 ) return TRUE;
	CItemRecord* pItem = GetItemRecordInfo( sItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "GiveItem:!ID = %d", sItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00027), sItemID );
		return FALSE;
	}

	SItemGrid SGridCont;
	SGridCont.sID = sItemID;
	SGridCont.sNum = sCount;

	ItemInstance( byAddType, &SGridCont , isTradable, expiration );
	

	// 
	m_CKitbag.SetChangeFlag(false);

	Short sPushPos;
	Short sPushRet;
	if (posID) {
		// Return final item position to the caller (posID must be -1 before calling!)
		*posID = defKITBAG_DEFPUSH_POS;
		sPushRet = KbPushItem(true, true, &SGridCont, *posID);
	}
	else{
		sPushPos = defKITBAG_DEFPUSH_POS;
		sPushRet = KbPushItem(true, true, &SGridCont, sPushPos);
	}
	

	if( sPushRet == enumKBACT_ERROR_LOCK ) // 
	{
		ItemOprateFailed( enumITEMOPT_ERROR_KBLOCK );
		return FALSE;
	}
	else if( sPushRet == enumKBACT_ERROR_PUSHITEMID ) // 
	{
		ItemOprateFailed( enumITEMOPT_ERROR_NONE );
		return FALSE;
	}
	else if( sPushRet == enumKBACT_ERROR_FULL ) // 
	{
		// 
		
		USHORT sNum = sCount - SGridCont.sNum;
		if( sNum > 0 ) AfterPeekItem( sItemID, sNum );
		
		CCharacter	*pCCtrlCha = GetPlyCtrlCha(), *pCMainCha = GetPlyMainCha();
		TrySpawnOverflowItem(pCCtrlCha, pCMainCha, &SGridCont, "GiveItem");
		ItemOprateFailed(enumITEMOPT_ERROR_KBFULL);
		
	}
	else if( sPushRet == enumKBACT_SUCCESS )
	{
		// 
		AfterPeekItem( sItemID, sCount );
	}

	SynKitbagNew( enumSYN_KITBAG_SYSTEM );

	return TRUE;
}


BOOL CCharacter::GiveItem2KitbagTemp( USHORT sItemID, USHORT sCount, ItemInfo *pItemAttr, BYTE bySoundType )
{
	if( sCount <= 0 ) return TRUE;
	CItemRecord* pItem = GetItemRecordInfo( sItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "GiveItem2KitbagTemp:!ID = %d", sItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00028), sItemID );
		return FALSE;
	}

	SItemGrid SGridCont;
	SGridCont.sID = sItemID;
	SGridCont.sNum = sCount;
	if(pItemAttr == NULL)
	{
		ItemInstance( enumITEM_INST_BUY, &SGridCont );
	}
	else
	{
		ItemInstance( enumITEM_INST_BUY, &SGridCont );

		int i;
		for(i = 0; i < defITEM_INSTANCE_ATTR_NUM; i++)
		{
			SGridCont.sInstAttr[i][0] = (short)pItemAttr->itemAttrID[i];
			SGridCont.sInstAttr[i][1] = (short)pItemAttr->itemAttrVal[i];
		}

		//
		unsigned long ulForgeP = SGridCont.GetDBParam(enumITEMDBP_FORGE);
		short sHole = static_cast<short>(ulForgeP / 1000000000);
		ulForgeP = ulForgeP + (pItemAttr->itemFlute - sHole) * 1000000000;
		SGridCont.SetDBParam(enumITEMDBP_FORGE, static_cast<long>(ulForgeP));
	}

	// 
	m_pCKitbagTmp->SetChangeFlag(false);
	Short sPushPos = defKITBAG_DEFPUSH_POS;
	Short sPushRet = m_pCKitbagTmp->Push(&SGridCont, sPushPos);
	if( sPushRet == enumKBACT_ERROR_LOCK ) // 
	{
		ItemOprateFailed( enumITEMOPT_ERROR_KBLOCK );
		return FALSE;
	}
	else if( sPushRet == enumKBACT_ERROR_PUSHITEMID ) // 
	{
		ItemOprateFailed( enumITEMOPT_ERROR_NONE );
		return FALSE;
	}
	else if( sPushRet == enumKBACT_ERROR_FULL ) // 
	{
		// 
		USHORT sNum = sCount - SGridCont.sNum;
		if( sNum > 0 ) AfterPeekItem( sItemID, sNum );

		CCharacter	*pCCtrlCha = GetPlyCtrlCha(), *pCMainCha = GetPlyMainCha();
		TrySpawnOverflowItem(pCCtrlCha, pCMainCha, &SGridCont, "GiveItem2KitbagTempAttr");
		ItemOprateFailed( enumITEMOPT_ERROR_KBFULL );
	}
	else if( sPushRet == enumKBACT_SUCCESS )
	{
		// 
		AfterPeekItem( sItemID, sCount );
	}

	SynKitbagTmpNew( enumSYN_KITBAG_SYSTEM );

	return TRUE;
}

BOOL CCharacter::AddItem( USHORT sItemID, USHORT sCount, const char szName[], BYTE byAddType, BYTE bySoundType, BOOL isTradable, LONG expiration, short* posID )
{
	//char szItem[128] = "";
	char szItem[128] = "";

	CItemRecord* pItem = GetItemRecordInfo( sItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "AddItem:!ID = %d", sItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00029), sItemID );
		return FALSE;
	}
	CopyCharacterText(szItem, sizeof(szItem), pItem->szName.c_str(), "AddItem.szItem");

	if( GiveItem( sItemID, sCount, byAddType, bySoundType, isTradable, expiration, posID ) )
	{
		//SystemNotice( "%s%d%s!", szName, sCount, szItem );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00026), szName, sCount, szItem );
		char szLog[128] = "";
		if (_snprintf_s(szLog, sizeof(szLog), _TRUNCATE, RES_STRING(GM_CHARACTER_CPP_00096), sCount, szItem) < 0)
		{
			szLog[0] = '\0';
			ToLogService("trade", "mission item RES_STRING log format overflow: item_id {}, count {}", sItemID, sCount);
		}
		ToLogService("trade", "[CHA_MIS] {} : {}", GetName(), szLog);

		return TRUE;
	}
	else
	{
		//SystemNotice( "%s%d%s!", szName, sCount, szItem );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00030), szName, sCount, szItem );
	}

	return FALSE;
}

BOOL CCharacter::AddItem2KitbagTemp(USHORT sItemID, USHORT sCount, ItemInfo* pItemAttr, BYTE bySoundType)
{

	std::string szItem(RES_STRING(GM_CHARACTER_CPP_00031));

	CItemRecord* pItem = GetItemRecordInfo( sItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "AddItem2KitbagTemp:!ID = %d", sItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00032), sItemID );
		return FALSE;
	}
	szItem = pItem->szName;

	if( GiveItem2KitbagTemp( sItemID, sCount, pItemAttr, bySoundType ) )
	{
		//SystemNotice( "%d%s!", sCount, szItem );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00033), sCount, szItem.c_str() );		

		return TRUE;
	}
	else
	{
		//SystemNotice( "%d%s!", sCount, szItem );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00034), sCount, szItem.c_str() );
	}

	return FALSE;
}

BOOL CCharacter::AddItem2KitbagTemp(USHORT sItemID, USHORT sCount, const char szName[], BYTE byAddType, BYTE bySoundType)
{
		std::string szItem{ RES_STRING(GM_CHARACTER_CPP_00031) };

	CItemRecord* pItem = GetItemRecordInfo( sItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "AddItem2KitbagTemp:!ID = %d", sItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00032), sItemID );
		return FALSE;
	}

	szItem = pItem->szName;

	if( GiveItem2KitbagTemp( sItemID, sCount, byAddType, bySoundType ) )
	{
		//SystemNotice( "%s%d%s!", szName, sCount, szItem );
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00026), szName, sCount, szItem.c_str());
		char szLog[255] = "";
		if (_snprintf_s(szLog, sizeof(szLog), _TRUNCATE, "%d %s", sCount, szItem.c_str()) < 0)
		{
			szLog[0] = '\0';
			ToLogService("trade", "kitbag temp item log format overflow: item_id {}, count {}", sItemID, sCount);
		}
		ToLogService("trade", "[CHA_MIS] {} : {}", GetName(), szLog);
		return TRUE;
	}
	else
	{
		//SystemNotice( "%s%d%s!", szName, sCount, szItem );
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00030), szName, sCount, szItem.c_str());
	}

	return FALSE;
}

BOOL CCharacter::GiveItem2KitbagTemp( USHORT sItemID, USHORT sCount, BYTE byAddType, BYTE bySoundType )
{
	if( sCount <= 0 ) return TRUE;
	CItemRecord* pItem = GetItemRecordInfo( sItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "GiveItem2KitbagTemp:!ID = %d", sItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00028), sItemID );
		return FALSE;
	}
	
	SItemGrid SGridCont;
	SGridCont.sID = sItemID;
	SGridCont.sNum = sCount;
	ItemInstance( byAddType, &SGridCont );

	// 
	m_pCKitbagTmp->SetChangeFlag(false);
	Short sPushPos = defKITBAG_DEFPUSH_POS;
	Short sPushRet = m_pCKitbagTmp->Push(&SGridCont, sPushPos);
	if( sPushRet == enumKBACT_ERROR_LOCK ) // 
	{
		ItemOprateFailed( enumITEMOPT_ERROR_KBLOCK );
		return FALSE;
	}
	else if( sPushRet == enumKBACT_ERROR_PUSHITEMID ) // 
	{
		ItemOprateFailed( enumITEMOPT_ERROR_NONE );
		return FALSE;
	}
	else if( sPushRet == enumKBACT_ERROR_FULL ) // 
	{
		// 
		USHORT sNum = sCount - SGridCont.sNum;
		if( sNum > 0 ) AfterPeekItem( sItemID, sNum );

		CCharacter	*pCCtrlCha = GetPlyCtrlCha(), *pCMainCha = GetPlyMainCha();
		TrySpawnOverflowItem(pCCtrlCha, pCMainCha, &SGridCont, "GiveItem2KitbagTemp");
		ItemOprateFailed( enumITEMOPT_ERROR_KBFULL );
	}
	else if( sPushRet == enumKBACT_SUCCESS )
	{
		// 
		AfterPeekItem( sItemID, sCount );
	}

	SynKitbagTmpNew( enumSYN_KITBAG_SYSTEM );
	return TRUE;
}

BOOL CCharacter::TakeItemBagTemp(USHORT sItemID, USHORT sCount, const char szName[])
{
	int nCount = 0;
	//char szItem[32] = "";
	char szItem[128];
	CopyCharacterText(szItem, sizeof(szItem), RES_STRING(GM_CHARACTER_CPP_00031), "TakeItemBagTemp.szItem.default");
	if (!m_pCKitbagTmp)
	{
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00043) );
		return FALSE;
	}

	CItemRecord* pItem = GetItemRecordInfo( sItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "TakeItem:!ID = %d", sItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00035), sItemID );
		return FALSE;
	}
	CopyCharacterText(szItem, sizeof(szItem), pItem->szName.c_str(), "TakeItemBagTemp.szItem");
	USHORT sSize = m_pCKitbagTmp->GetUseGridNum();
	std::vector<TakeItemEntry> entries;
	entries.reserve(sSize);
	SItemGrid	*pGrid;
	SItemGrid SGridCont;
	for( int i = 0; i < sSize; i++ )
	{
		pGrid = m_pCKitbagTmp->GetGridContByNum(i);
		if (!pGrid)
			continue;
		if( pGrid->sID == sItemID )
		{
			const int needCount = static_cast<int>(sCount) - nCount;
			const int takeCount = (std::min)(needCount, static_cast<int>(pGrid->sNum));
			if (takeCount <= 0)
				continue;
			const Short posId = m_pCKitbagTmp->GetPosIDByNum(i);
			if (posId < 0)
				continue;
			entries.push_back({posId, static_cast<Short>(takeCount)});
			nCount += takeCount;
			if( nCount >= sCount )
			{
				nCount = sCount;
				break;
			}
		}
	}

	if( nCount < sCount )
	{
		//SystemNotice( "%d%s(%d)!", sCount, szItem, nCount );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00036), sCount, szItem, nCount );
		return FALSE;
	}

	m_pCKitbagTmp->SetChangeFlag(false);
	for( const TakeItemEntry& entry : entries )
	{
		SGridCont.sNum = entry.count;
		m_pCKitbagTmp->Pop(&SGridCont, entry.pos);
		/*if( KbPopItem(true, true, &SGridCont, sIndex[i][0]) != enumKBACT_SUCCESS )
		{
			SystemNotice( "%s%d%s!GridID = %d, NumItem = %d", szName, sCount, szItem, sIndex[i][0], sIndex[i][1] );
			return FALSE;
		}*/
	}

	// 
	SynKitbagTmpNew( enumSYN_KITBAG_SYSTEM );
	//SystemNotice( "%s%d%s!", szName, sCount, szItem );
	SystemNotice( RES_STRING(GM_CHARACTER_CPP_00038), szName, sCount, szItem );
	char szLog[128] = "";
	if (_snprintf_s(szLog, sizeof(szLog), _TRUNCATE, "%d%s", sCount, szItem) < 0)
	{
		szLog[0] = '\0';
		ToLogService("trade", "mission character kitbag temp log format overflow: item_id {}, count {}", sItemID, sCount);
	}
	ToLogService("trade", "[MIS_CHA] {} : {}", GetName(), szLog);

	//
	RefreshNeedItem( sItemID );
	return TRUE;
}

BOOL CCharacter::TakeItem( USHORT sItemID, USHORT sCount, const char szName[] )
{
	int nCount = 0;
	//char szItem[32] = "";
	char szItem[128];	
	//char szItem[100] = { 0 };
	//strncpy(szItem, RES_STRING(GM_CHARACTER_CPP_00031), 46 - 1);
	CopyCharacterText(szItem, sizeof(szItem), RES_STRING(GM_CHARACTER_CPP_00031), "TakeItem.szItem.default");

	////
	CItemRecord* pItem = GetItemRecordInfo( sItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "TakeItem:!ID = %d", sItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00035), sItemID );
		return FALSE;
	}
	///mothannakh fix// item name long string return false  ///
	if (pItem->szName.size() > 128)
	{
		SystemNotice("Item Name too Long Pm GM !");
		return false;
	}
	// exploit fix end --
	CopyCharacterText(szItem, sizeof(szItem), pItem->szName.c_str(), "TakeItem.szItem");
	USHORT sSize = m_CKitbag.GetUseGridNum();
	std::vector<TakeItemEntry> entries;
	entries.reserve(sSize);
	SItemGrid	*pGrid;
	SItemGrid SGridCont;
	for( int i = 0; i < sSize; i++ )
	{
		pGrid = m_CKitbag.GetGridContByNum(i);
		if (!pGrid)
			continue;
		if( pGrid->sID == sItemID )
		{
			const int needCount = static_cast<int>(sCount) - nCount;
			const int takeCount = (std::min)(needCount, static_cast<int>(pGrid->sNum));
			if (takeCount <= 0)
				continue;
			const Short posId = m_CKitbag.GetPosIDByNum(i);
			if (posId < 0)
				continue;
			entries.push_back({posId, static_cast<Short>(takeCount)});
			nCount += takeCount;
			if( nCount >= sCount )
			{
				nCount = sCount;
				break;
			}
		}
	}

	if( nCount < sCount )
	{
		//SystemNotice( "%d%s(%d)!", sCount, szItem, nCount );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00036), sCount, szItem, nCount );
        		return FALSE;
	}

	m_CKitbag.SetChangeFlag(false);
	for( const TakeItemEntry& entry : entries )
	{
		SGridCont.sNum = entry.count;
		if( KbPopItem(true, true, &SGridCont, entry.pos) != enumKBACT_SUCCESS )
		{
			//SystemNotice( "%s%d%s!GridID = %d, NumItem = %d", szName, sCount, szItem, sIndex[i][0], sIndex[i][1] );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00037), szName, sCount, szItem, entry.pos, entry.count );
			return FALSE;
		}
	}

	// 
	SynKitbagNew( enumSYN_KITBAG_SYSTEM );
	//SystemNotice( "%s%d%s!", szName, sCount, szItem );
	SystemNotice( RES_STRING(GM_CHARACTER_CPP_00038), szName, sCount, szItem );
	char szLog[128] = "";
	if (_snprintf_s(szLog, sizeof(szLog), _TRUNCATE, "%d%s", sCount, szItem) < 0)
	{
		szLog[0] = '\0';
		ToLogService("trade", "mission character kitbag log format overflow: item_id {}, count {}", sItemID, sCount);
	}
	ToLogService("trade", "[MIS_CHA] {} : {}", GetName(), szLog);

	//
	RefreshNeedItem( sItemID );
	return TRUE;
}

BOOL CCharacter::TakeAllRandItem( WORD wRoleID )
{
	if( GetPlayer() )
	{
		return GetPlayer()->MisTakeAllRandNpcItem( wRoleID );
	}
	return FALSE;
}

BOOL CCharacter::TakeRandNpcItem( WORD wRoleID, WORD wNpcID, const char szNpc[] )
{
	if( GetPlayer() )
	{
		USHORT sItemID;
		if( !GetPlayer()->MisTakeRandMissionNpcItem( wRoleID, wNpcID, sItemID ) )
		{
			//SystemNotice( "TakeRandItem:!RoleID = %d, NpcID = %d", wRoleID, wNpcID );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00039), wRoleID, wNpcID );
			return FALSE;
		}

		//char szNpc[NPC_MAXSIZE_NAME] = "";
		//if( this->m_submap )
		//{
		//	CNpcRecord* pRec = m_submap->GetNpcInfo( wNpcID );
		//	if( pRec )
		//	{
		//		strncpy( szNpc, pRec->szName, NPC_MAXSIZE_NAME - 1 );
		//	}
		//}

		if( !GetPlyMainCha()->TakeItem( sItemID, 1, szNpc ) )
		{
			//SystemNotice( "TakeRandItem:%s!sItemID = %d", szNpc, sItemID );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00040), szNpc, sItemID );
			return FALSE;
		}
		return TRUE;
	}

	return FALSE;
}

BOOL CCharacter::IsMisNeedItem( USHORT sItemID )
{
	return ( GetPlayer() ) ? GetPlayer()->MisNeedItem( sItemID ) : FALSE;
}

BOOL CCharacter::GetMisNeedItemCount( WORD wRoleID, USHORT sItemID, USHORT& sCount )
{
	return ( GetPlayer() ) ? GetPlayer()->MisGetItemCount( wRoleID, sItemID, sCount ) : FALSE;
}

void CCharacter::RefreshNeedItem( USHORT sItemID )
{
	if( GetPlayer() ) {
		GetPlayer()->MisRefreshItemCount( sItemID );
	}
}

BOOL CCharacter::HasItem( USHORT sItemID, USHORT sCount )
{
	int nCount = 0;
	CItemRecord* pItem = GetItemRecordInfo( sItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "HasItem:!ID = %d", sItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00041), sItemID );
		return FALSE;
	}

	USHORT sNum = m_CKitbag.GetUseGridNum();
	SItemGrid *pGridCont;
	if( !pItem->GetIsPile() )
	{
		for( int i = 0; i < sNum; i++ )
		{
			pGridCont = m_CKitbag.GetGridContByNum( i );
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
			pGridCont = m_CKitbag.GetGridContByNum( i );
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

BOOL CCharacter::HasItemBagTemp(USHORT sItemID, USHORT sCount)
{
	int nCount = 0;
	CItemRecord* pItem = GetItemRecordInfo( sItemID );
	if( pItem == NULL )
	{
		//SystemNotice( "HasItemBagTemp:!ID = %d", sItemID );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00042), sItemID );
		return FALSE;
	}

	if(!m_pCKitbagTmp)
	{
		//SystemNotice( "HasItemBagTemp: !" );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00043) );
		return FALSE;
	}

	USHORT sNum = m_pCKitbagTmp->GetUseGridNum();
	SItemGrid *pGridCont;
	if( !pItem->GetIsPile() )
	{
		for( int i = 0; i < sNum; i++ )
		{
			pGridCont = m_pCKitbagTmp->GetGridContByNum( i );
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
			pGridCont = m_pCKitbagTmp->GetGridContByNum( i );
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

BOOL CCharacter::GetNumItem( USHORT sItemID, USHORT& sCount )
{
	USHORT sNum = m_CKitbag.GetUseGridNum();
	SItemGrid *pGridCont;
	for( int i = 0; i < sNum; i++ )
	{
		pGridCont = m_CKitbag.GetGridContByNum( i );
		if( pGridCont )
		{
			if( sItemID == pGridCont->sID )
			{
				sCount += (USHORT)pGridCont->sNum;
			}
		}
	}
	return TRUE;
}

BOOL CCharacter::HasTradeItemLevel( BYTE byLevel )
{
	USHORT sNum = m_CKitbag.GetUseGridNum();
	SItemGrid *pGridCont;
	for( int i = 0; i < sNum; i++ )
	{
		pGridCont = m_CKitbag.GetGridContByNum( i );
		if( pGridCont )
		{
			CItemRecord* pItem = GetItemRecordInfo( pGridCont->sID );
			if( pItem && pItem->sType == enumItemTypeTrade )
			{
				return pGridCont->sEnergy[0] >= byLevel;
			}
		}
	}

	return FALSE;
}

BOOL CCharacter::SetTradeItemLevel( BYTE byLevel )
{
	USHORT sNum = m_CKitbag.GetUseGridNum();
	SItemGrid *pGridCont;
	Short	sPosID;
	for( int i = 0; i < sNum; i++ )
	{
		pGridCont = m_CKitbag.GetGridContByNum( i );
		if( pGridCont )
		{
			CItemRecord* pItem = GetItemRecordInfo( pGridCont->sID );
			if( pItem && pItem->sType == enumItemTypeTrade )
			{				
				sPosID = m_CKitbag.GetPosIDByNum( i );
				//LG( "TradeCess", "%sLevel = %d, CurLevel = %d.", GetName(), byLevel, m_CKitbag.GetEnergy( false, sPosID ) );
				ToLogService("common", "character {} add trade level:Level = {}, CurLevel = {}.", GetName(), byLevel, m_CKitbag.GetEnergy( false, sPosID ) );
				m_CKitbag.SetChangeFlag(false);
				m_CKitbag.SetEnergy(false, byLevel, sPosID);
				m_CKitbag.SetSingleChangeFlag( sPosID );
				SynKitbagNew( enumSYN_KITBAG_FROM_NPC );
				return TRUE;
			}
		}
	}

	return FALSE;
}

BOOL CCharacter::GetTradeItemLevel( BYTE& byLevel )
{
	USHORT sNum = m_CKitbag.GetUseGridNum();
	SItemGrid *pGridCont;
	for( int i = 0; i < sNum; i++ )
	{
		pGridCont = m_CKitbag.GetGridContByNum( i );
		if( pGridCont )
		{
			CItemRecord* pItem = GetItemRecordInfo( pGridCont->sID );
			if( pItem && pItem->sType == enumItemTypeTrade )
			{
				byLevel = (BYTE)pGridCont->sEnergy[0];
				return TRUE;
			}
		}
	}

	return FALSE;
}
BOOL CCharacter::AdjustTradeItemCess( USHORT sLowCess, USHORT sData )
{	
	USHORT sNum = m_CKitbag.GetUseGridNum();
	SItemGrid *pGridCont;
	Short	sPosID;
	for( int i = 0; i < sNum; i++ )
	{
		pGridCont = m_CKitbag.GetGridContByNum( i );
		if( pGridCont )
		{
			CItemRecord* pItem = GetItemRecordInfo( pGridCont->sID );
			if( pItem && pItem->sType == enumItemTypeTrade )
			{
				sPosID = m_CKitbag.GetPosIDByNum( i );
				m_CKitbag.SetChangeFlag(false);
				//LG( "TradeCess", "%sLowCess = %d, sData = %d, CurData = %d.", GetName(), sLowCess, sData, m_CKitbag.GetEnergy( true, sPosID ) );
				ToLogService("common", "character {} add trade lowCess:LowCess = {}, sData = {}, CurData = {}.", GetName(), sLowCess, sData, m_CKitbag.GetEnergy( true, sPosID ) );
				if( pGridCont->sEnergy[1] + sData >= sLowCess )
				{
					m_CKitbag.SetEnergy(true, sLowCess, sPosID);
				}
				else
				{
					m_CKitbag.SetEnergy(true, pGridCont->sEnergy[1] + sData, sPosID);
				}
				m_CKitbag.SetSingleChangeFlag( sPosID );
				SynKitbagNew( enumSYN_KITBAG_FROM_NPC );
				return TRUE;
			}
		}
	}

	return FALSE;
}

BOOL CCharacter::GetTradeItemData( BYTE& byLevel, USHORT& sCess )
{
	USHORT sNum = m_CKitbag.GetUseGridNum();
	SItemGrid *pGridCont;
	for( int i = 0; i < sNum; i++ )
	{
		pGridCont = m_CKitbag.GetGridContByNum( i );
		if( pGridCont )
		{
			CItemRecord* pItem = GetItemRecordInfo( pGridCont->sID );
			if( pItem && pItem->sType == enumItemTypeTrade )
			{
				sCess  = (USHORT)pGridCont->sEnergy[1];
				byLevel = (BYTE)pGridCont->sEnergy[0];
				return TRUE;
			}
		}
	}

	return FALSE;
}

BOOL CCharacter::HasLeaveBagGrid( USHORT sNum )
{
	return sNum <= m_CKitbag.GetCapacity() - m_CKitbag.GetUseGridNum();
}

BOOL CCharacter::HasLeaveBagTempGrid( USHORT sNum )
{
	return sNum <= m_pCKitbagTmp->GetCapacity() - m_pCKitbagTmp->GetUseGridNum();
}

// 
// sSkillID.chLv.bSetLvtrue false.bUsePoint
// 
bool CCharacter::LearnSkill(Short sSkillID, Char chLv, bool bSetLv, bool bUsePoint, bool bLimit)
{
	if (sSkillID > defMAX_SKILL_NO)
	{
		SystemNotice(".%d", sSkillID);
		return false;
	}

	CSkillRecord *pCSkill = GetSkillRecordInfo(sSkillID);
	if (!pCSkill)
	{
		//SystemNotice("");
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00044));
		return false;
	}
	if (chLv < 0)
	{
		//SystemNotice("[%d]", chLv);
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00045), chLv);
		return false;
	}

	SSkillGrid	*pSkillGrid, SAddSkill;
	Char		chOldLv, chNewLv;
	bool		bIsNewSkill = false;
	pSkillGrid = m_CSkillBag.GetSkillContByID(sSkillID);
	if (!pSkillGrid) // 
	{
		bIsNewSkill = true;
		chOldLv = 0;
		chNewLv = chLv;
	}
	else
	{
		chOldLv = pSkillGrid->chLv;
		if (bSetLv) // 
		{
			chNewLv = chLv;
			if (chNewLv <= chOldLv)
			{
				//SystemNotice("");
				SystemNotice(RES_STRING(GM_CHARACTER_CPP_00046));
				return false;
			}
		}
		else // 
		{
			chNewLv = chOldLv + chLv;
		}
		SAddSkill.chState = pSkillGrid->chState;
	}

	if (bLimit && !CanLearnSkill(pCSkill, chNewLv)) // 
	{
		return false;
	}

	m_CSkillBag.SetChangeFlag(false);
	m_CChaAttr.ResetChangeFlag();
	SetBoatAttrChangeFlag(false);

	if (bUsePoint)
	{
		Long	lPExpend = pCSkill->chPointExpend * (chNewLv - chOldLv);
		if (pCSkill->chFightType == enumSKILL_LAND_LIVE || pCSkill->chFightType == enumSKILL_SEE_LIVE) // .
		{
			Long	lCurLP = (long)m_CChaAttr.GetAttr(ATTR_LIFETP);
			if (lPExpend > lCurLP) // 
			{
				//SystemNotice(" %d %d.", lCurLP, lPExpend);
				SystemNotice(RES_STRING(GM_CHARACTER_CPP_00047), lCurLP, lPExpend);
				return false;
			}
			setAttr(ATTR_LIFETP, lCurLP - lPExpend);
		}
		else
		{
			Long	lCurTP = (long)m_CChaAttr.GetAttr(ATTR_TP);
			if (lPExpend > lCurTP) // 
			{
				//SystemNotice(" %d %d.", lCurTP, lPExpend);
				SystemNotice(RES_STRING(GM_CHARACTER_CPP_00048), lCurTP, lPExpend);
				return false;
			}
			setAttr(ATTR_TP, lCurTP - lPExpend);
		}
	}

	Long	lLastSkillTick = 0;
	if (pSkillGrid)
		lLastSkillTick = pSkillGrid->lColdDownT;
	SAddSkill.chLv = chNewLv;
	SAddSkill.sID = sSkillID;
	bool	bAddResult = m_CSkillBag.Add(&SAddSkill);
	if (pSkillGrid)
		pSkillGrid->lColdDownT = lLastSkillTick;
	if (!bAddResult)
	{
		//SystemNotice("");
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00049));
		return false;
	}

	ChangeItem(false, &m_SChaPart.SLink[enumEQUIP_LHAND], enumEQUIP_LHAND);
	if (bIsNewSkill)
	{
		CCharacter* pCtrlCha = GetPlyCtrlCha();
		CCharacter* pMainCha = GetPlyMainCha();
		if (!pCtrlCha || !pMainCha)
		{
			ToLogService("errors", LogLevel::Error, "skill add rejected: missing main/control character, character={}", GetName());
			return false;
		}
		pCtrlCha->SkillRefresh();
		pMainCha->SynSkillBag(enumSYN_SKILLBAG_ADD);
	}
	else
	{
		if (SAddSkill.chState == enumSUSTATE_ACTIVE) // 
		{
			g_luaAPI.Call(pCSkill->szInactive.c_str(), static_cast<CCharacter*>(this), (int)chOldLv);
			g_luaAPI.Call(pCSkill->szActive.c_str(), static_cast<CCharacter*>(this), (int)chNewLv);
		}
		GetPlyMainCha()->SynSkillBag(enumSYN_SKILLBAG_MODI);
	}

	ChangeItem(true,&m_SChaPart.SLink[ enumEQUIP_LHAND], enumEQUIP_LHAND);

	g_luaAPI.Call("AttrRecheck", static_cast<CCharacter*>(this));
	if (GetPlayer())
	{
		GetPlayer()->RefreshBoatAttr();
		SyncBoatAttr(enumATTRSYN_REASSIGN);
	}
	SynAttrToSelf(enumATTRSYN_REASSIGN);

	return true;
}

// 
bool CCharacter::CanLearnSkill(CSkillRecord *pCSkill, Char chToLv)
{
	bool	bJobOk = false;
	char	chJob = (char)m_CChaAttr.GetAttr(ATTR_JOB);
	for (int i = 0; i < defSKILL_JOB_SELECT_NUM; i++)
	{
		if (pCSkill->chJobSelect[i][0] == cchSkillRecordKeyValue)
			break;
		if (pCSkill->chJobSelect[i][0] == -1)
		{
			if (chToLv <= pCSkill->chJobSelect[i][1])
				bJobOk = true;
			break;
		}
		if (pCSkill->chJobSelect[i][0] == chJob)
		{
			if (chToLv <= pCSkill->chJobSelect[i][1])
				bJobOk = true;
			break;
		}
	}
	if (!bJobOk) // 
	{
		//SystemNotice("");
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00050));
		return false;
	}

	if (pCSkill->sLevelDemand > m_CChaAttr.GetAttr(ATTR_LV)) // 
	{
		//SystemNotice(" %d %d.", m_CChaAttr.GetAttr(ATTR_LV), pCSkill->sLevelDemand);
		SystemNotice("RES_STRING(GM_CHARACTER_CPP_00051)", m_CChaAttr.GetAttr(ATTR_LV), pCSkill->sLevelDemand);
		return false;
	}

	bool	bNeedSkill = true;
	SSkillGrid	*pSkillGrid;
	for (int i = 0; i < defSKILL_PRE_SKILL_NUM; i++)
	{
		if (pCSkill->sPremissSkill[i][0] == cchSkillRecordKeyValue)
			break;
		if (pCSkill->sPremissSkill[i][0] == -1)
			break;
		pSkillGrid = m_CSkillBag.GetSkillContByID(pCSkill->sPremissSkill[i][0]);
		if (!pSkillGrid || pSkillGrid->chLv < pCSkill->sPremissSkill[i][1])
		{
			bNeedSkill = false;
			break;
		}
	}
	if (!bNeedSkill) // 
	{

		//SystemNotice("");
		SystemNotice(RES_STRING(GM_CHARACTER_CPP_00052));
		return false;
	}

	return true;
}

// 
dbc::Short CCharacter::CanEquipItemNew(dbc::Short sItemID1, dbc::Short sItemID2 )
{
	CItemRecord* pItem1 = GetItemRecordInfo( sItemID1 );
	CItemRecord* pItem2 = ( sItemID2 > 0 ) ? GetItemRecordInfo( sItemID2 ) : NULL;

	if( !pItem1 ) return enumITEMOPT_ERROR_NONE;
	if( !pItem1->IsAllowEquip( m_pCChaRecord->lID ) ) {
		return enumITEMOPT_ERROR_BODY;
	}
	if( pItem2 && !pItem2->IsAllowEquip( m_pCChaRecord->lID ) )	{
		return enumITEMOPT_ERROR_BODY;
	}

	if( pItem2 )
	{
		if( pItem1->sNeedLv > pItem2->sNeedLv )
		{
			if( m_CChaAttr.GetAttr(ATTR_LV) < pItem1->sNeedLv )
			{
				return enumITEMOPT_ERROR_EQUIPLV;
			}
		}
		else
		{
			if( m_CChaAttr.GetAttr(ATTR_LV) < pItem2->sNeedLv )
			{
				return enumITEMOPT_ERROR_EQUIPLV;
			}
		}
	}
	else if( m_CChaAttr.GetAttr(ATTR_LV) < pItem1->sNeedLv )
	{
		return enumITEMOPT_ERROR_EQUIPLV;
	}

	char chJob = (char)m_CChaAttr.GetAttr( ATTR_JOB );
	for( char i = 0; i < MAX_JOB_TYPE; ++i )
	{
		if( pItem1->szWork[i] == cchItemRecordKeyValue ) 
		{
			break;
		}
		else if( pItem1->szWork[i] == char(-1) || pItem1->szWork[i] == chJob )
		{
			if( !pItem2 ) {
				return enumITEMOPT_SUCCESS;
			}

			for( char j = 0; j < MAX_JOB_TYPE; ++j )
			{
				if( pItem2->szWork[j] == char(-1) || pItem2->szWork[j] == chJob ) {
					return enumITEMOPT_SUCCESS;
				}
				else if( pItem2->szWork[j] == cchItemRecordKeyValue ) {
					break;
				}
			}
			break;
		}
	}

	return enumITEMOPT_ERROR_EQUIPJOB;
}

dbc::Short CCharacter::IsItemExpired(SItemGrid* pSEquipIt) {
	if ((pSEquipIt->expiration - std::time(0)) <= 0 && pSEquipIt->expiration != 0 && pSEquipIt->sID) {
		return enumITEMOPT_ERROR_EXPIRATION;
	}
	else {
		return enumITEMOPT_SUCCESS;
	}
}

dbc::Short CCharacter::CanEquipItem(SItemGrid* pSEquipIt)
{
	if (!pSEquipIt)
		return enumITEMOPT_ERROR_NONE;

	CItemRecord	*pCItemRec = GetItemRecordInfo(pSEquipIt->sID);
	if (!pCItemRec)
		return enumITEMOPT_ERROR_NONE;
	if (!pCItemRec->IsAllowEquip(m_pCChaRecord->lID))
		return enumITEMOPT_ERROR_BODY;

	if (m_CChaAttr.GetAttr(ATTR_LV) < pCItemRec->sNeedLv) {
		return enumITEMOPT_ERROR_EQUIPLV;
	}
	for (char i = 0; i < MAX_JOB_TYPE; i++)
	{
		if (pCItemRec->szWork[i] == cchItemRecordKeyValue)
			break;
		if (pCItemRec->szWork[i] == 0xFF)
			return enumITEMOPT_SUCCESS;
		if (m_CChaAttr.GetAttr(ATTR_JOB) == pCItemRec->szWork[i])
			return enumITEMOPT_SUCCESS;
	}
	ToLogService("common", LogLevel::Warning, "CanEquipItem: job check failed. cha_job={}, item_szWork[0]={}, item_name={}", m_CChaAttr.GetAttr(ATTR_JOB), pCItemRec->szWork[0], pCItemRec->szName);
	return enumITEMOPT_ERROR_EQUIPJOB;
}

Short CCharacter::CanEquipItem(dbc::Short sItemID)
{
	CItemRecord	*pCItemRec = GetItemRecordInfo(sItemID);
	if (!pCItemRec)
	{
		return enumITEMOPT_ERROR_NONE;
	}
	if (!pCItemRec->IsAllowEquip(m_pCChaRecord->lID))
	{
		//ColourNotice(0xBC0000, "Unable to equip %s", pCItemRec->szName);
		return enumITEMOPT_ERROR_BODY;
	}

	if (m_CChaAttr.GetAttr(ATTR_LV) < pCItemRec->sNeedLv) {
		return enumITEMOPT_ERROR_EQUIPLV;
	}

	for (char i = 0; i < MAX_JOB_TYPE; i++)
	{
		if (pCItemRec->szWork[i] == cchItemRecordKeyValue)
			break;
		if (pCItemRec->szWork[i] == 0xFF)
			return enumITEMOPT_SUCCESS;
		if (m_CChaAttr.GetAttr(ATTR_JOB) == pCItemRec->szWork[i])
			return enumITEMOPT_SUCCESS;
	}

	return enumITEMOPT_ERROR_EQUIPJOB;
}

// 
bool CCharacter::AddSkillState(uChar uchFightID, uLong ulSrcWorldID, Long lSrcHandle, Char chObjType, Char chObjHabitat, Char chEffType,
							   uChar uchStateID, uChar uchStateLv, Long lOnTick, dbc::Char chType, bool bNotice)
{
	if (uchStateID > SKILL_STATE_MAXID || uchStateLv > SKILL_STATE_LEVEL)
		return false;

	CCharacter	*pCCha = 0;
	Entity	*pCEnt = g_pGameApp->IsValidEntity(ulSrcWorldID, lSrcHandle);
	if (!pCEnt)
		return false;
	pCCha = pCEnt->IsCharacter();

	if (bNotice)
	{
		GetPlyMainCha()->SetLookChangeFlag();
		m_CChaAttr.ResetChangeFlag();
		m_CSkillState.ResetChangeFlag();
		if (pCCha != g_pCSystemCha)
		{
			pCCha->GetPlyMainCha()->SetLookChangeFlag();
			pCCha->m_CChaAttr.ResetChangeFlag();
			pCCha->m_CSkillState.ResetChangeFlag();
		}
	}

	CSkillStateRecord	*pSSkillState = GetCSkillStateRecordInfo(uchStateID);
	if (!pSSkillState)
		return false;

	SSkillStateUnit	*pState = m_CSkillState.GetSStateByID(uchStateID);
	bool	bAlreadyHas = false;
	uChar	uchOldLv = 0;
	if (pState)
	{
		bAlreadyHas = true;
		uchOldLv = pState->GetStateLv();
	}
	Char chAddType = pSSkillState->chAddType;
	if (chType != enumSSTATE_ADD_UNDEFINED)
		chAddType = chType;
	if (!m_CSkillState.Add(uchFightID, ulSrcWorldID, lSrcHandle, chObjType, chObjHabitat, chEffType, uchStateID, uchStateLv, GetTickCount(), lOnTick, chAddType))
		return false;
	if (!bAlreadyHas)
	{
		if (!pSSkillState->bCanMove)
			SetActControl(enumACTCONTROL_MOVE, false);
		if (!pSSkillState->bCanGSkill)
			SetActControl(enumACTCONTROL_USE_GSKILL, false);
		if (!pSSkillState->bCanMSkill)
			SetActControl(enumACTCONTROL_USE_MSKILL, false);
		if (!pSSkillState->bCanTrade)
			SetActControl(enumACTCONTROL_TRADE, false);
		if (!pSSkillState->bCanItem)
			SetActControl(enumACTCONTROL_USE_ITEM, false);
		if (!pSSkillState->bCanUnbeatable)
			SetActControl(enumACTCONTROL_INVINCIBLE, false);
		if (!pSSkillState->bCanItemmed)
			SetActControl(enumACTCONTROL_BEUSE_ITEM, false);
		if (!pSSkillState->bCanSkilled)
			SetActControl(enumACTCONTROL_BEUSE_SKILL, false);
		if (!pSSkillState->bOptItem)
			SetActControl(enumACTCONTROL_ITEM_OPT, false);
		if (!pSSkillState->bTalkToNPC)
			SetActControl(enumACTCONTROL_TALKTO_NPC, false);
		if (!pSSkillState->bNoHide)
		{
			if (GetSubMap())
				GetSubMap()->RefreshEyeshot(this, GetActControl(enumACTCONTROL_EYESHOT), false, GetActControl(enumACTCONTROL_NOSHOW));
			SetActControl(enumACTCONTROL_NOHIDE, false);
		}
		if (!pSSkillState->bNoShow)
		{
			if (GetSubMap())
				GetSubMap()->RefreshEyeshot(this, GetActControl(enumACTCONTROL_EYESHOT), GetActControl(enumACTCONTROL_NOHIDE), false);
			SetActControl(enumACTCONTROL_NOSHOW, false);
		}
	}

	Long	lOldHP = (long)m_CChaAttr.GetAttr(ATTR_HP);
	bool	bDie = false;
	if (bAlreadyHas)
	{
		if (uchOldLv != uchStateLv)
		{
			g_luaAPI.Call(pSSkillState->szSubState.c_str(), static_cast<CCharacter*>(this), (int)uchOldLv);
			g_luaAPI.Call(pSSkillState->szAddState.c_str(), static_cast<CCharacter*>(this), (int)uchStateLv);
		}
		else
			return false;
	}
	else
		g_luaAPI.Call(pSSkillState->szAddState.c_str(), static_cast<CCharacter*>(this), (int)uchStateLv);
	BeUseSkill(lOldHP, (long)m_CChaAttr.GetAttr(ATTR_HP), pCCha, chEffType);

	if (lOldHP > 0 && m_CChaAttr.GetAttr(ATTR_HP) <= 0) // 
	{
		SetDie(pCCha);
		bDie = true;
	}

	if (bNotice)
	{
		// check this [garner2]
		GetPlyMainCha()->SynLook(enumSYN_LOOK_CHANGE);
		SynSkillStateToEyeshot();
		SynAttr(enumATTRSYN_SKILL_STATE);
		if (pCCha != g_pCSystemCha)
		{
			// check this [garner2]
			pCCha->GetPlyMainCha()->SynLook(enumSYN_LOOK_CHANGE);
			pCCha->SynSkillStateToEyeshot();
			pCCha->SynAttr(enumATTRSYN_ATTACK);
		}
	}

	if (bDie) // 
	{
		Die();
		return true;
	}

	return true;
}

// 
bool CCharacter::DelSkillState(dbc::uChar uchStateID, bool bNotice)
{
	if (bNotice)
	{
		m_CChaAttr.ResetChangeFlag();
		m_CSkillState.ResetChangeFlag();
	}

	CSkillStateRecord	*pSSkillState = GetCSkillStateRecordInfo(uchStateID);
	if (!pSSkillState)
		return false;
	SSkillStateUnit	*pState = m_CSkillState.GetSStateByID(uchStateID);
	if (!pState)
		return false;
	uChar	uchStateLv = pState->GetStateLv();
	bool	bDie = false;
	if (pState)
	{
		CCharacter	*pCCha = 0;
		Entity	*pCEnt = g_pGameApp->IsValidEntity(pState->ulSrcWorldID, pState->lSrcHandle);
		if (pCEnt)
			pCCha = pCEnt->IsCharacter();
		char	chEffType = pState->chEffType;

		if (!m_CSkillState.Del(uchStateID))
			return false;
		bool	bNoHide = GetActControl(enumACTCONTROL_NOHIDE);
		bool	bNoShow = GetActControl(enumACTCONTROL_NOSHOW);
		bool	bToNoHide = true, bToNoShow = true;
		for (int i = 0; i < enumACTCONTROL_MAX; i++)
			SetActControl(i);
		SetActControl(enumACTCONTROL_NOHIDE, bNoHide);
		SetActControl(enumACTCONTROL_NOSHOW, bNoShow);
		CSkillStateRecord	*pSTempSkillState;
		SSkillStateUnit		*pTempState;
		for (int i = 0; i < m_CSkillState.GetStateNum(); i++)
		{
			pTempState = m_CSkillState.GetSStateByNum(i);
			if (!pTempState)
				continue;
			pSTempSkillState = GetCSkillStateRecordInfo(pTempState->GetStateID());
			if (!pSTempSkillState)
				continue;
			if (!pSTempSkillState->bCanMove)
				SetActControl(enumACTCONTROL_MOVE, false);
			if (!pSTempSkillState->bCanGSkill)
				SetActControl(enumACTCONTROL_USE_GSKILL, false);
			if (!pSTempSkillState->bCanMSkill)
				SetActControl(enumACTCONTROL_USE_MSKILL, false);
			if (!pSTempSkillState->bCanTrade)
				SetActControl(enumACTCONTROL_TRADE, false);
			if (!pSTempSkillState->bCanItem)
				SetActControl(enumACTCONTROL_USE_ITEM, false);
			if (!pSTempSkillState->bCanUnbeatable)
				SetActControl(enumACTCONTROL_INVINCIBLE, false);
			if (!pSTempSkillState->bCanItemmed)
				SetActControl(enumACTCONTROL_BEUSE_ITEM, false);
			if (!pSTempSkillState->bCanSkilled)
				SetActControl(enumACTCONTROL_BEUSE_SKILL, false);
			if (!pSTempSkillState->bOptItem)
				SetActControl(enumACTCONTROL_ITEM_OPT, false);
			if (!pSTempSkillState->bTalkToNPC)
				SetActControl(enumACTCONTROL_TALKTO_NPC, false);
			if (!pSTempSkillState->bNoHide)
				bToNoHide = false;
			if (!pSTempSkillState->bNoShow)
				bToNoShow = false;
		}
		if (bToNoHide != bNoHide || bToNoShow != bNoShow)
			if (GetSubMap())
				GetSubMap()->RefreshEyeshot(this, true, bToNoHide, bToNoShow);
		SetActControl(enumACTCONTROL_NOHIDE, bToNoHide);
		SetActControl(enumACTCONTROL_NOSHOW, bToNoShow);

		Long	lOldHP = (long)m_CChaAttr.GetAttr(ATTR_HP);

		g_luaAPI.Call(pSSkillState->szSubState.c_str(), static_cast<CCharacter*>(this), (int)uchStateLv);

		BeUseSkill(lOldHP, (long)m_CChaAttr.GetAttr(ATTR_HP), pCCha, chEffType);
		if (lOldHP > 0 && m_CChaAttr.GetAttr(ATTR_HP) <= 0) // 
		{
			SetDie(pCCha);
			bDie = true;
		}
	}

	if (bNotice)
	{
		SynSkillStateToEyeshot();
		SynAttr(enumATTRSYN_SKILL_STATE);
	}

	if (bDie) // 
	{
		Die();
		return true;
	}

	return true;
}

void CCharacter::RestoreHp( BYTE byHpRate )
{
	m_CChaAttr.ResetChangeFlag();
	DWORD dwCharHp = (long)this->getAttr( ATTR_HP );
	dwCharHp += byHpRate*(long)getAttr( ATTR_MXHP )/100;
	if( dwCharHp > (DWORD)getAttr( ATTR_MXHP ) )
	{
		dwCharHp = (long)getAttr( ATTR_MXHP );
	}
	DWORD dwHp = dwCharHp - (long)getAttr( ATTR_HP );
	setAttr( ATTR_HP, dwCharHp );
	SynAttr( enumATTRSYN_TASK );
	//SystemNotice( "HP(%d)HP(%d).", dwHp, dwCharHp );
	SystemNotice( RES_STRING(GM_CHARACTER_CPP_00053), dwHp, dwCharHp );
}

void CCharacter::RestoreSp( BYTE bySpRate )
{
	m_CChaAttr.ResetChangeFlag();
	DWORD dwCharSp = (long)this->getAttr( ATTR_SP );
	dwCharSp += bySpRate*(long)getAttr( ATTR_MXSP )/100;
	if( dwCharSp > (DWORD)getAttr( ATTR_MXSP ) )
	{
		dwCharSp = (long)getAttr( ATTR_MXSP );
	}
	DWORD dwSp = dwCharSp - (DWORD)getAttr( ATTR_SP );
	setAttr( ATTR_SP, dwCharSp );
	SynAttr( enumATTRSYN_TASK );
	//SystemNotice( "SP(%d)SP(%d).", dwSp, dwCharSp );
	SystemNotice( RES_STRING(GM_CHARACTER_CPP_00054), dwSp, dwCharSp );
}

void CCharacter::RestoreAllHp()
{
	m_CChaAttr.ResetChangeFlag();
	setAttr( ATTR_HP, (long)getAttr( ATTR_MXHP ) );
	SynAttr( enumATTRSYN_TASK );
	//SystemNotice( "HPHP(%d).", getAttr( ATTR_HP ) );
	SystemNotice( RES_STRING(GM_CHARACTER_CPP_00055), getAttr( ATTR_HP ) );
}

void CCharacter::RestoreAllSp()
{
	m_CChaAttr.ResetChangeFlag();
	setAttr( ATTR_SP, (long)getAttr( ATTR_MXSP ) );
	SynAttr( enumATTRSYN_TASK ); 
	//SystemNotice( "SPSP(%d).", getAttr( ATTR_SP ) );
	SystemNotice( RES_STRING(GM_CHARACTER_CPP_00056), getAttr( ATTR_SP ) );
}

void CCharacter::RestoreAll()
{
	m_CChaAttr.ResetChangeFlag();
	setAttr( ATTR_HP, (long)getAttr( ATTR_MXHP ) );
	setAttr( ATTR_SP, (long)getAttr( ATTR_MXSP ) );
	SynAttr( enumATTRSYN_TASK );
	//SystemNotice( "HPHP(%d).", getAttr( ATTR_HP ) );
	SystemNotice( RES_STRING(GM_CHARACTER_CPP_00055), getAttr( ATTR_HP ) );
	//SystemNotice( "SPSP(%d).", getAttr( ATTR_SP ) );
	SystemNotice(RES_STRING(GM_CHARACTER_CPP_00056), getAttr( ATTR_SP ) );
}

long CCharacter::ExecuteEvent(Entity *pCObj, dbc::uShort usEventID)
{
	if (!pCObj)
		return 0;

	long	lRet = 1;

	switch (pCObj->GetEvent().GetTouchType())
	{
	case	enumEVENTT_RANGE:
		{
			if (!IsRangePoint(pCObj->GetPos(), defRANGE_TOUCH_DIS))
				break;

			uShort	usEventEType = pCObj->GetEvent().GetExecType();
			void	*pTableRec = pCObj->GetEvent().GetTableRec();
			if (usEventEType == enumEVENTE_SMAP_ENTRY)
			{
				CSwitchMapRecord *pCSwitchMapRecord = (CSwitchMapRecord *)pTableRec;
				if (!pCSwitchMapRecord)
					break;

				SwitchMap(GetSubMap(), pCSwitchMapRecord->szTarMapName, pCSwitchMapRecord->STarPos.x, pCSwitchMapRecord->STarPos.y);
			}
			else if (usEventEType == enumEVENTE_DMAP_ENTRY)
			{
				CDynMapEntryCell	*pCEntry = (CDynMapEntryCell*)pTableRec;
				if (!pCEntry)
					break;
				CMapEntryCopyCell	*pCCopyInfo = pCEntry->GetCopy(0);
				if (!pCCopyInfo)
				{
					//SystemNotice("");
					SystemNotice(RES_STRING(GM_CHARACTER_CPP_00057));
					break;
				}
				if (!pCCopyInfo->HasFreePlyCount(1)) // 
				{
					//SystemNotice("");
					SystemNotice(RES_STRING(GM_CHARACTER_CPP_00058));
					break;
				}
				string	strScript = "check_can_enter_";
				strScript += pCEntry->GetTMapName();
				if (g_luaAPI.HasFunction(strScript.c_str()))
				{
					auto canEnter = g_luaAPI.CallR<int>(strScript.c_str(), static_cast<CCharacter*>(this), pCCopyInfo);
					if (canEnter)
					{
						if (!canEnter.value())
							break;
					}
				}
				if (!pCCopyInfo->AddCurPlyNum(1))
					break;

				string	strScript1 = "begin_enter_";
				strScript1 += pCEntry->GetTMapName();

				if (!g_luaAPI.Call(strScript1.c_str(), static_cast<CCharacter*>(this), pCCopyInfo))
				{
					pCCopyInfo->AddCurPlyNum(-1);
					break;
				}
			}
		}
		break;
	default:
		break;
	}

	return lRet;
}

void CCharacter::AfterObjDie(CCharacter *pCAtk, CCharacter *pCDead)
{
	if (!pCDead)
		return;
	if (GetPlayer())
	{
		bool	bExecProc = true;
		if (pCAtk != this)
		{
			auto expShare = g_luaAPI.CallR<int>("CheckExpShare", static_cast<CCharacter*>(this), pCAtk);
			if (expShare.value_or(0) == 0)
				bExecProc = false;
		}
		if (bExecProc)
			GetPlayer()->MisEventProc( mission::TE_KILL, (uShort)pCDead->GetCat(), pCDead->GetID() );
	}
}

void CCharacter::AfterPeekItem(dbc::Short sItemID, dbc::Short sNum) 
{
	if( GetPlayer() )
	{
		GetPlayer()->MisEventProc( mission::TE_GET_ITEM, sItemID, sNum );
	}
}

void CCharacter::AfterEquipItem(dbc::Short sItemID, dbc::uShort sTriID)
{
	if( GetPlayer() && sTriID != 0 )
	{
		GetPlayer()->MisEventProc( mission::TE_EQUIP_ITEM, sItemID, sTriID );
	}
}

void CCharacter::EntryMapUnit( BYTE byMapID, WORD wxPos, WORD wyPos )
{
	if( GetPlayer() )
	{
		GetPlayer()->MisEventProc( mission::TE_GOTO_MAP, byMapID, (wxPos<<16)|wyPos );
	}
}

void CCharacter::OnMissionTime()
{
	if( GetPlayer() )
	{
		GetPlayer()->MisEventProc( mission::TE_GAME_TIME, 0, 0 );
	}
	mission::CNpc* pNpc = this->IsNpc();
	if( pNpc )
	{
		pNpc->EventProc( mission::TE_GAME_TIME, 0, 0 );
	}
}

void CCharacter::OnLevelUp( USHORT sLevel )
{
	if( GetPlayer() )
	{
		
		//GroupServer
		if(sLevel == 41)
		{
			CCharacter *pMainCha = GetPlyMainCha();
			//  :   41    
			auto l_wpk = net::msg::serialize(net::msg::MpMasterFinishMessage{
				pMainCha->GetPlayer()->GetDBChaId()
			});
			pMainCha->ReflectINFof(pMainCha,l_wpk);
		}
		
		GetPlayer()->MisEventProc( mission::TE_LEVEL_UP, sLevel, 0 );
	}
}

void CCharacter::OnSailLvUp( USHORT sLevel )
{
}

void CCharacter::OnLifeLvUp( USHORT sLevel )
{
}

void CCharacter::OnCharBorn()
{
	if( GetPlayer() )
	{
		GetPlayer()->MisEventProc( mission::TE_MAP_INIT, 0, 0 );
	}
}

void CCharacter::Hide()
{
	SSkillStateUnit	*pCState = m_CSkillState.GetSStateByID(SSTATE_HIDE);
	if (pCState)
		return;

	AddSkillState(0, g_pCSystemCha->GetID(), g_pCSystemCha->GetHandle(), enumSKILL_TYPE_SELF, enumSKILL_TAR_LORS, enumSKILL_EFF_HELPFUL, SSTATE_HIDE, 1, 10);
}

void CCharacter::Show()
{
	SSkillStateUnit	*pCState = m_CSkillState.GetSStateByID(SSTATE_HIDE);
	if (!pCState)
		return;
	if (IsGMCha2())
	{
		return;
	}

	DelSkillState(SSTATE_HIDE);
}


bool IsFramestone(int id) {
	return (id == 1124 || id == 2530 || id == 2533 || id == 2536 || id == 2539 || id == 2542 || id == 2545);
}

bool IsClawstone(int id) {
	return (id == 1125 || id == 2531 || id == 2534 || id == 2537 || id == 2540 || id == 2543 || id == 2546);
}

bool IsPawstone(int id) {
	return (id == 1126 || id == 2532 || id == 2535 || id == 2538 || id == 2541 || id == 2544 || id == 2547);
}

bool IsCrownstone(int id) {
	return (id == 1127 || id == 2548);
}


bool RequiresApparel(int id){
	return IsFramestone(id) || IsClawstone(id) || IsPawstone(id) || IsCrownstone(id);
}

int GetEquipSlot(Char chLinkID){
	if (chLinkID >= enumEQUIP_HEADAPP && chLinkID <= enumEQUIP_SHOESAPP){
		return chLinkID - 19;
	}
	//int slot = chLinkID;
	//int id = pItemCont->sID;
	//CItemRecord* item = GetItemRecordInfo(id);
	//int itemType = item->sType;
	switch (chLinkID){
		
		case enumEQUIP_BOWAPP:
		case enumEQUIP_SHIELDAPP:
		case enumEQUIP_SWORD2APP:{
			return enumEQUIP_LHAND;
		}
		case enumEQUIP_GREATSWORDAPP:
		case enumEQUIP_STAFFAPP:
		case enumEQUIP_DAGGERAPP:
		case enumEQUIP_GUNAPP:
		case enumEQUIP_SWORD1APP:{
			return enumEQUIP_RHAND;
		}

		case enumEQUIP_FAIRYAPP:{
			return enumEQUIP_FAIRY;
		}

		default:{
			return chLinkID;
		}
		
	}
	
}

int GetApparelSlot(Char chLinkID, SItemGrid *pItemCont){
	if (chLinkID >= enumEQUIP_HEAD && chLinkID <= enumEQUIP_SHOES){
		return chLinkID + 19;
	}

	int slot = chLinkID;
	int id = pItemCont->sID;

	CItemRecord* item = GetItemRecordInfo(id);
	int itemType = item->sType;

	if (itemType == enumItemTypeSword && chLinkID == enumEQUIP_LHAND){
		slot = enumEQUIP_SWORD2APP;
	}
	else if (itemType == enumItemTypeSword && chLinkID == enumEQUIP_RHAND){
		slot = enumEQUIP_SWORD1APP;
	}
	else if (itemType == enumItemTypeGlave){
		slot = enumEQUIP_GREATSWORDAPP;
	}
	else if (itemType == enumItemTypeBow){
		slot = enumEQUIP_BOWAPP;
	}
	else if (itemType == enumItemTypeHarquebus){
		slot = enumEQUIP_GUNAPP;
	}
	else if (itemType == enumItemTypeStylet){
		slot = enumEQUIP_DAGGERAPP;
	}
	else if (itemType == enumItemTypeCosh){
		slot = enumEQUIP_STAFFAPP;
	}
	else if (itemType == enumItemTypeShield){
		slot = enumEQUIP_SHIELDAPP;
	}
	else if (chLinkID == enumEQUIP_FAIRY) {
		slot = enumEQUIP_FAIRYAPP;
	}
	return slot;
}

//=============================================================================
// 
// bEquip0.1.
// lItemID
//=============================================================================
void CCharacter::ChangeItem(bool bEquip, SItemGrid *pItemCont, Char chLinkID)
{

	//add by ALLEN 2007-10-16
	if (this->IsReadBook())
	return;
	
	if (!pItemCont)
	return;

	if (chLinkID < 0 || static_cast<size_t>(chLinkID) >= ArraySize(appCheck))
	return;

	if (!pItemCont->IsValid())
	return;


	CItemRecord	*pCItemRec = GetItemRecordInfo(pItemCont->sID);
	if (!pCItemRec) // 
		return;

	if (chLinkID >= enumEQUIP_HEADAPP && chLinkID <= enumEQUIP_SHIELDAPP){
		Char linkid = GetEquipSlot(chLinkID);// GetApparelSlot(chLinkID, pItemCont);
		short eqid = m_SChaPart.SLink[linkid].sID;
		if (RequiresApparel(eqid)){
			if (!bEquip && appCheck[linkid]){
				//remove stats if app removed.
				ChangeItem(false, &m_SChaPart.SLink[linkid], linkid);
			}else if (bEquip && !appCheck[linkid]){
				//add stats if app added.
				ChangeItem(true,&m_SChaPart.SLink[linkid], linkid);
			}
		}
		return;
	}

	if (chLinkID >= enumEQUIP_HEAD && chLinkID < enumEQUIP_HEADAPP){
		short id = pItemCont->sID;
		Char appSlot = GetApparelSlot(chLinkID, pItemCont);
		short eqid = m_SChaPart.SLink[appSlot].sID;
		if (RequiresApparel(id) && eqid == 0){
			if (!appCheck[chLinkID]){
				return;
			}
			bEquip = false;
			//no stats if no apparel.
			//appCheck[chLinkID] = false;
			//return;
		}
	}


	


	appCheck[chLinkID] = bEquip;
	char	chType = 1;
	if (!bEquip) // 
		chType = -1;

	double	fBalance;
	if (chLinkID == enumEQUIP_LHAND)
		fBalance = 1.0 - static_cast<double>(pCItemRec->sLHandValu) * static_cast<double>(100 - m_CChaAttr.GetAttr(ATTR_LHAND_ITEMV)) / 100.0;
	else
		fBalance = 1.0;

	long	lChaAttrType;
	double fLvEffect1 = 1.0;
	double fLvEffect2 = 0.0;
	double fLvEffect3 = 0.0;
	int nLv = 10;

	// modify by ning.yan  20080821  begin
	//if( pItemCont->sID >= CItemRecord::enumItemFusionStart && pItemCont->sID < CItemRecord::enumItemFusionEnd && pItemCont->GetFusionItemID() )
	CItemRecord * pItem = GetItemRecordInfo(pItemCont->sID);
	//if(CItemRecord::IsVaildFusionID(pItem) && pItemCont->GetFusionItemID() ) // ning.yan end
	//{

	//now items not checked if it is fused, just check lvel.
	//also changed from 2% to 1%
	if (pItemCont->GetItemLevel() > 0){
		fLvEffect1 = 1.0;// float(80) / 100;
		fLvEffect2 = static_cast<double>(pItemCont->GetItemLevel()) / 100.0;
		fLvEffect3 = static_cast<double>(pItemCont->GetItemLevel() - nLv) / 100.0;//remove the starting at 80%
		for (int i = ITEMATTR_COE_STR; i <= ITEMATTR_COE_COL; i++)
		{
			lChaAttrType = g_ConvItemAttrTypeToCha(i);
			long lTemp = pItemCont->GetAttr(i);
			m_CChaAttr.AddAttr(lChaAttrType, ClampLongFromDouble(static_cast<double>(chType) * static_cast<double>(lTemp) * (lTemp > 0 ? fLvEffect1 + fLvEffect2 : 1.0 - fLvEffect3), "ChangeItem.level.coe"));
		}
		for (int i = ITEMATTR_VAL_STR; i <= ITEMATTR_VAL_PDEF; i++)
		{
			lChaAttrType = g_ConvItemAttrTypeToCha(i);
			long lTemp = pItemCont->GetAttr(i);
			m_CChaAttr.AddAttr(lChaAttrType, ClampLongFromDouble(static_cast<double>(chType) * static_cast<double>(lTemp) * (lTemp > 0 ? fLvEffect1 + fLvEffect2 : 1.0 - fLvEffect3), "ChangeItem.level.val"));
		}
	}
	else
	{
		for (int i = ITEMATTR_COE_STR; i <= ITEMATTR_COE_COL; i++)
		{
			lChaAttrType = g_ConvItemAttrTypeToCha(i);
			m_CChaAttr.AddAttr(lChaAttrType, ClampLongFromDouble(static_cast<double>(chType) * static_cast<double>(pItemCont->GetAttr(i)), "ChangeItem.coe"));
		}
		for (int i = ITEMATTR_VAL_STR; i <= ITEMATTR_VAL_PDEF; i++)
		{
			lChaAttrType = g_ConvItemAttrTypeToCha(i);
			m_CChaAttr.AddAttr(lChaAttrType, ClampLongFromDouble(static_cast<double>(chType) * static_cast<double>(pItemCont->GetAttr(i)), "ChangeItem.val"));
		}
	}

	m_CChaAttr.AddAttr(ATTR_ITEMV_MNATK, ClampLongFromDouble(-1.0 * static_cast<double>(chType) * static_cast<double>(pItemCont->GetAttr(ITEMATTR_VAL_MNATK)), "ChangeItem.mnatk.reset"));
	m_CChaAttr.AddAttr(ATTR_ITEMV_MXATK, ClampLongFromDouble(-1.0 * static_cast<double>(chType) * static_cast<double>(pItemCont->GetAttr(ITEMATTR_VAL_MXATK)), "ChangeItem.mxatk.reset"));
	m_CChaAttr.AddAttr(ATTR_ITEMV_MNATK, ClampLongFromDouble(static_cast<double>(chType) * static_cast<double>(pItemCont->GetAttr(ITEMATTR_VAL_MNATK)) * fBalance, "ChangeItem.mnatk.balance"));
	m_CChaAttr.AddAttr(ATTR_ITEMV_MXATK, ClampLongFromDouble(static_cast<double>(chType) * static_cast<double>(pItemCont->GetAttr(ITEMATTR_VAL_MXATK)) * fBalance, "ChangeItem.mxatk.balance"));
}

void CCharacter::SkillRefresh()
{
	CCharacter	*pCMainCha = GetPlyMainCha();
	CCharacter	*pCCtrlCha = GetPlyCtrlCha();
	if (!pCMainCha || !pCCtrlCha)
	{
		ToLogService("errors", LogLevel::Error, "SkillRefresh rejected: missing main/control character, character={}", GetName());
		return;
	}
	CCharacter	*pCExecCha;

	bool		bIsBoat = pCCtrlCha->IsBoat();

	CSkillBag	*pCSkillBag = &pCMainCha->m_CSkillBag;
	stNetChangeChaPart	*pCLook = &pCMainCha->m_SChaPart;

	pCMainCha->m_sDefSkillNo = 0;
	SSkillGrid		*pSkillGrid;
	short sSkillNum = pCSkillBag->GetSkillNum();
	int nActive;
	CSkillRecord	*pCSkillRecord;
	for (short i = 0; i < sSkillNum; i++)
	{
		pSkillGrid = pCSkillBag->GetSkillContByNum(i);
		if (!pSkillGrid)
			continue;
		pCSkillRecord = GetSkillRecordInfo(pSkillGrid->sID);
		if (!pCSkillRecord)
			continue;
		if (pCSkillRecord->chFightType == enumSKILL_SEE_LIVE) // 
			nActive = g_IsUseSeaLiveSkill((long)getAttr(ATTR_BOAT_PART), pCSkillRecord);
		else
			nActive = g_IsUseSkill(pCLook, pCSkillRecord);

		if (pCSkillRecord->chType == enumSKILL_ACTIVE || pCSkillRecord->chType == enumSKILL_INBORN) // 
		{
			//if (IsPlayerCha()) // 
			{
				if (bIsBoat && (pCSkillRecord->chSrcType == enumSKILL_SRC_HUMAN))
					nActive = 0;
				else if (!bIsBoat && (pCSkillRecord->chSrcType == enumSKILL_SRC_BOAT))
					nActive = 0;
			}
		}

		if (nActive == 1)
		{
			if (pCSkillRecord->chType == enumSKILL_INBORN)
				pCMainCha->m_sDefSkillNo = pSkillGrid->sID;
			if (pSkillGrid->chState != enumSUSTATE_ACTIVE)
			{
				if (pCSkillRecord->szActive != "0")
				{
					if (pCSkillRecord->chType == enumSKILL_PASSIVE) // ,
						pCExecCha = pCMainCha;
					else
						pCExecCha = pCCtrlCha;
					g_luaAPI.Call(pCSkillRecord->szActive.c_str(), pCExecCha, (int)pSkillGrid->chLv);
				}
				pCSkillBag->SetState(pSkillGrid->sID, enumSUSTATE_ACTIVE);
			}
		}
		else if (nActive == 0)
		{
			if (pSkillGrid->chState != enumSUSTATE_INACTIVE)
			{
				if (pCSkillRecord->szInactive != "0")
				{
					if (pCSkillRecord->chType == enumSKILL_PASSIVE) // ,
						pCExecCha = pCMainCha;
					else
						pCExecCha = pCCtrlCha;
					g_luaAPI.Call(pCSkillRecord->szInactive.c_str(), pCExecCha, (int)pSkillGrid->chLv);
				}
				pCSkillBag->SetState(pSkillGrid->sID, enumSUSTATE_INACTIVE);
			}
		}
	}

	if (bIsBoat) // 
	{
		pSkillGrid = pCCtrlCha->m_CSkillBag.GetSkillContByNum(0);
		if (pSkillGrid)
			if (GetPlayer())
				pCMainCha->m_sDefSkillNo = pSkillGrid->sID;
	}
}

// 
BOOL CCharacter::SetProfession( BYTE byPf )
{
	m_CChaAttr.ResetChangeFlag();
	setAttr(ATTR_JOB, byPf);
	SetBoatAttrChangeFlag(false);
	g_luaAPI.Call("AttrRecheck", static_cast<CCharacter*>(this));
	if (GetPlayer())
	{
		GetPlayer()->RefreshBoatAttr();
		SyncBoatAttr(enumATTRSYN_CHANGE_JOB);
	}
	SynAttrToSelf(enumATTRSYN_CHANGE_JOB);
	return TRUE;
}

// 
void CCharacter::SynKitbagNew(Char chType)
{
	if (!m_CKitbag.IsChange())
		return;

	net::msg::McCharacterActionMessage msg;
	msg.worldId = GetID();
	msg.packetId = m_ulPacketID;
	msg.actionType = net::msg::ActionType::KITBAG;
	msg.data = BuildKitbagInfo(m_CKitbag, chType);
	auto WtPk = net::msg::serialize(msg);
	ReflectINFof(this, WtPk);

	SynAppendLook();
}

//
void CCharacter::SynKitbagTmpNew(Char chType)
{
	if (!m_pCKitbagTmp->IsChange())
		return;

	net::msg::McCharacterActionMessage msg;
	msg.worldId = GetID();
	msg.packetId = m_ulPacketID;
	msg.actionType = net::msg::ActionType::KITBAGTMP;
	msg.data = BuildKitbagInfo(*m_pCKitbagTmp, chType);
	auto WtPk = net::msg::serialize(msg);
	ReflectINFof(this, WtPk);

	//SynAppendLook();
}

// 
void CCharacter::SynShortcut()
{
	net::msg::McCharacterActionMessage msg;
	msg.worldId = GetID();
	msg.packetId = m_ulPacketID;
	msg.actionType = net::msg::ActionType::SHORTCUT;
	msg.data = net::msg::ChaShortcutInfo{};
	FillShortcut(std::get<net::msg::ChaShortcutInfo>(msg.data));
	auto WtPk = net::msg::serialize(msg);
	ReflectINFof(this, WtPk);
}

// ()
void CCharacter::SynLook(dbc::Char chSynType)
{
	if (GetLookChangeNum() == 0)
		return;

	net::msg::McCharacterActionMessage msg;
	msg.worldId = GetID();
	msg.packetId = m_ulPacketID;
	msg.actionType = net::msg::ActionType::LOOK;
	{ net::msg::ChaBaseInfo tmpBase; FillBaseInfo(tmpBase, 0); msg.data = tmpBase.look; }
	std::get<net::msg::ChaLookInfo>(msg.data).synType = chSynType;
	{
		auto WtPk = net::msg::serialize(msg);
		if (chSynType == enumSYN_LOOK_SWITCH)
			NotiChgToEyeshot(WtPk);
		else
			ReflectINFof(this, WtPk);
	}
}

// synching only to self [chaos argent]
void CCharacter::SynLook(dbc::Char chLookType, bool verbose)
{
	if (GetLookChangeNum() == 0)
		return;

	net::msg::McCharacterActionMessage msg;
	msg.worldId = GetID();
	msg.packetId = m_ulPacketID;
	msg.actionType = net::msg::ActionType::LOOK;
	{ net::msg::ChaBaseInfo tmpBase; FillBaseInfo(tmpBase, chLookType); msg.data = tmpBase.look; }
	auto WtPk = net::msg::serialize(msg);
	ReflectINFof(this, WtPk);

	if (verbose)
	{
		net::msg::McCharacterActionMessage msg2;
		msg2.worldId = GetID();
		msg2.packetId = m_ulPacketID;
		msg2.actionType = net::msg::ActionType::LOOK;
		{ net::msg::ChaBaseInfo tmpBase; FillBaseInfo(tmpBase, LOOK_OTHER); msg2.data = tmpBase.look; }
		auto WtPk = net::msg::serialize(msg2);
		NotiChgToEyeshot(WtPk, false);
	}
}

void CCharacter::ChaInitEquip(void)
{
	CJobEquipRecord	*pCInitEquip = JobEquipRecordStore::Instance()->Get((int)m_CChaAttr.GetAttr(ATTR_JOB));
	if (!pCInitEquip)
		return;

	SItemGrid	GridCont;
	for (short i = 0; i < defJOB_INIT_EQUIP_MAX; i++)
	{
		if (pCInitEquip->sItemID[i] > 0)
		{
			GridCont.sID = pCInitEquip->sItemID[i];
			GridCont.sNum = 1;
			GridCont.SetDBParam(-1, 0);
			ItemInstance(enumITEM_INST_BUY, &GridCont);
			KbPushItem(false, false, &GridCont, i);
		}
	}
}

void CCharacter::ResetBirthInfo(void)
{
	SBirthPoint	*pSBirthP = GetRandBirthPoint(GetLogName(), GetBirthCity());
	SetBirthMap(pSBirthP->szMapName);
	SetPos(pSBirthP->x * 100, pSBirthP->y * 100);
}

void CCharacter::NewChaInit(void)
{
	m_CChaAttr.Init(GetCat());
	m_CKitbag.Init(m_CKitbag.GetCapacity());
	ChaInitEquip();
	EnrichSkillBag();
}

// 
bool CCharacter::ItemForge(SItemGrid *pItem, dbc::Char chAddLv)
{
	bool	bForge = false;
	// 
	bForge = true;

	if (bForge)
	{
		//pItem->sForgeAttr[0][0] = 0;
		//pItem->chForgeLv = chAddLv;
		//g_CParser.DoString("Creat_Item", enumSCRIPT_RETURN_NUMBER, nRetNum, enumSCRIPT_PARAM_NUMBER, 3, pCItemRec->sType, pCItemRec->sNeedLv, chType);
	}

	return bForge;
}

//=============================================================================
// 
// chType .
// chType == enumSYN_SKILLBAG_MODIsModiSkillIDID(-1).
// chTypesModiSkillID
//=============================================================================
void CCharacter::SynSkillBag(Char chType)
{
	net::msg::McSynSkillBagMessage msg;
	msg.worldId = GetID();
	FillSkillBag(msg.skillBag, chType);
	auto pk = net::msg::serialize(msg);

	ReflectINFof(this, pk);
}

void CCharacter::SynAddItemCha(CCharacter *pCItemCha)
{
	if (!pCItemCha)
		return;
	net::msg::McAddItemChaMessage msg;
	msg.mainChaId = GetPlayer()->GetMainCha()->GetID();
	pCItemCha->FillBaseInfo(msg.base);
	pCItemCha->FillAttrAll(msg.attr, enumATTRSYN_INIT);
	pCItemCha->m_CKitbag.SetChangeFlag(true);
	msg.kitbag = pCItemCha->BuildKitbagInfo(pCItemCha->m_CKitbag, enumSYN_KITBAG_INIT);
	pCItemCha->FillSkillState(msg.skillState);
	auto pk = net::msg::serialize(msg);

	ReflectINFof(this, pk);
}

void CCharacter::SynDelItemCha(CCharacter *pCItemCha)
{
	if (!pCItemCha)
		return;
	//  :  -
	auto pk = net::msg::serialize(net::msg::McDelItemChaMessage{
		GetPlayer()->GetMainCha()->GetID(), pCItemCha->GetID()
	});
	ReflectINFof(this, pk);
}

void CCharacter::CheckPing(void)
{
	net::msg::McCheckPingMessage msg;
	for (uLong i = 0; i < m_ulPingDataLen; i++)
		msg.randomData.push_back(rand()/255);
	auto WtPk = net::msg::serialize(msg);
	ReflectINFof(this, WtPk);

	m_dwPingSendTick = GetTickCount();
}

void CCharacter::SendPreMoveTime(void)
{
	//  :   
	auto WtPk = net::msg::serialize(net::msg::McPreMoveTimeMessage{
		m_lSetPing >= 0 ? static_cast<int64_t>(m_lSetPing) : static_cast<int64_t>(m_dwPing)
	});
	ReflectINFof(this, WtPk);
}

void CCharacter::SynPKCtrl(void)
{
	//  : PK-  std::variant
	net::msg::McCharacterActionMessage msg;
	msg.worldId = m_ID;
	msg.packetId = m_ulPacketID;
	msg.actionType = net::msg::ActionType::PK_CTRL;
	msg.data = net::msg::ActionPkCtrlData{ static_cast<int64_t>(m_chPKCtrl.to_ulong()) };
	auto WtPk = net::msg::serialize(msg);
	NotiChgToEyeshot(WtPk);
}

void CCharacter::SynSideInfo(void)
{
	//  :   
	net::msg::McSynSideInfoMessage msg;
	msg.worldId = m_ID;
	msg.side.sideId = (Char)GetSideID();
	auto WtPk = net::msg::serialize(msg);
	NotiChgToEyeshot(WtPk);
}

void CCharacter::TerminalMessage(Long lMessageID)
{
	auto pk = net::msg::serialize(net::msg::McTerminalMessage{GetID(), static_cast<int64_t>(lMessageID)});

	ReflectINFof(this, pk);
}

void CCharacter::ItemOprateFailed(Short sFailedID)
{
	//  :      std::variant
	net::msg::McCharacterActionMessage msg;
	msg.worldId = m_ID;
	msg.packetId = m_ulPacketID;
	msg.actionType = net::msg::ActionType::ITEM_FAILED;
	msg.data = net::msg::ActionItemFailedData{ static_cast<int64_t>(sFailedID) };
	auto WtPk = net::msg::serialize(msg);
	ReflectINFof(this, WtPk);
}

void CCharacter::AreaChange(void)
{
	//if ((m_usAreaAttr[0] & enumAREA_TYPE_NOT_PK) != (m_usAreaAttr[1] & enumAREA_TYPE_NOT_PK))
	//{
	//	Cmd_SetInGymkhana(m_usAreaAttr[1] & enumAREA_TYPE_NOT_PK);
	//	SynPKCtrl();
	//}
}

void CCharacter::SetEnterGymkhana(bool bEnter)
{
	CPlayer	*pPlayer = GetPlayer();
	if(!pPlayer)
		return;
	//if (bEnter)
	//	game_db.SavePlayerPos(pPlayer);

	Cmd_SetInGymkhana(bEnter);
	SynPKCtrl();
}

// 
// ,
BOOL CCharacter::BoatCreate( const BOAT_DATA& Data )
{	

	return FALSE;
}

BOOL CCharacter::BoatUpdate( BYTE byIndex, const BOAT_DATA& Data )
{
	return FALSE;
}

// 
BOOL CCharacter::BoatLoad( const BOAT_LOAD_INFO& Info )
{
	return FALSE;
}

// 
void CCharacter::BoatDie( CCharacter& Attacker, CCharacter& Boat )
{
	CPlayer* pPlayer = GetPlayer();
	if (!pPlayer)
	{
		ToLogService("errors", LogLevel::Error, "BoatDie rejected: missing player, character={}, boat={}", GetName(), Boat.GetName());
		return;
	}

	pPlayer->SetLuanchOut( -1 );
	if( Boat.OnBoatDie( Attacker ) )
	{
		//BickerNotice( "%s!", Boat.GetName() );
		BickerNotice( RES_STRING(GM_CHARACTER_CPP_00059), Boat.GetName() );
		
		// 
		DWORD dwBoatID = (long)Boat.getAttr( ATTR_BOAT_DBID );
		USHORT sNumGird = m_CKitbag.GetUseGridNum();
		bool foundCertificate = false;
		bool clearedCertificate = false;
		for( int i = 0; i < sNumGird; i++ )
		{
			SItemGrid *pGridCont = m_CKitbag.GetGridContByNum( i );
			if( pGridCont )
			{
				CItemRecord* pItem = GetItemRecordInfo( pGridCont->sID );
				if( pItem == NULL )
				{
					//SystemNotice( "ID!ID = %d", pGridCont->sID );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00005), pGridCont->sID );
					//LG( "boat_error", "ID!ID = %d", pGridCont->sID );
					//LG( "boat_error", "ID!ID = %d", pGridCont->sID );
					ToLogService("errors", LogLevel::Error, "GridID errorcan't find the gridID = {}", pGridCont->sID );
					continue;
				}
				if( pItem->sType == enumItemTypeBoat && dwBoatID == pGridCont->GetDBParam( enumITEMDBP_INST_ID ) )
				{
					foundCertificate = true;
					short sPosID = m_CKitbag.GetPosIDByNum(i);
					if (sPosID < 0)
					{
						//SystemNotice( "ID!ID = %d", pGridCont->sID );
						SystemNotice( RES_STRING(GM_CHARACTER_CPP_00005), pGridCont->sID );
						//LG( "boat_error", "ID!ID = %d", pGridCont->sID );
						ToLogService("errors", LogLevel::Error, "GridID errorcan't find the gridID = {}", pGridCont->sID );
						continue;
					}
					if( KbClearItem(true, true, sPosID) != enumKBACT_SUCCESS )
					{
						// 
						//SystemNotice( "BoatDie:!ID[0x%X]", dwBoatID );
						SystemNotice( RES_STRING(GM_CHARACTER_CPP_00060), dwBoatID );
						//LG( "boat_error", "BoatDie:!ID[0x%X]", dwBoatID );
						ToLogService("errors", LogLevel::Error, "BoatDie:destroy captain prove failed! ID[0x{:X}]", dwBoatID );
						break;
					}
					clearedCertificate = true;
					break;
				}
			}
		}

		if (!foundCertificate || !clearedCertificate)
		{
			ToLogService("errors", LogLevel::Error, "BoatDie aborted ClearBoat because certificate cleanup did not complete: boat_id=0x{:X}, found={}, cleared={}",
				dwBoatID, foundCertificate, clearedCertificate);
			return;
		}
		
		// 
		if( !pPlayer->ClearBoat( dwBoatID ) )
		{
			char szData[128] = "";
			if (_snprintf_s(szData, sizeof(szData), _TRUNCATE, RES_STRING(GM_CHARACTER_CPP_00061), Boat.GetName(), Boat.getAttr(ATTR_BOAT_DBID)) < 0)
			{
				szData[0] = '\0';
				ToLogService("errors", "boat clear error message format overflow: boat_id {}, boat_name {}", Boat.getAttr(ATTR_BOAT_DBID), Boat.GetName());
			}
			SystemNotice(szData);
			g_logManager.InternalLog(LogLevel::Error, "errors", szData);
		}
		return;
	}

	//g_CParser.DoString( "Ship_ShipDieAttr", enumSCRIPT_RETURN_NONE, 0, enumSCRIPT_PARAM_LIGHTUSERDATA, 1, &Boat, DOSTRING_PARAM_END );
	//BickerNotice( "%sNPC!", Boat.GetName() );
	BickerNotice( RES_STRING(GM_CHARACTER_CPP_00062), Boat.GetName() );
}

BOOL CCharacter::OnBoatDie( CCharacter& Attacker )
{
	setAttr( ATTR_BOAT_ISDEAD, 1 );
	game_db.SaveBoatTempData( *this );

	return FALSE;
}

BOOL CCharacter::GetBoatID( BYTE byIndex, DWORD& dwBoatID )
{
	CPlayer* pPlayer = GetPlayer();
	if( pPlayer )
	{
		USHORT sBerthID, sxPos, syPos, sDir;
		pPlayer->GetBerth( sBerthID, sxPos, syPos, sDir );

		BOAT_BERTH_DATA Data;
		memset( &Data, 0, sizeof(BOAT_BERTH_DATA) );
		BYTE byNumBoat;
		pPlayer->GetBerthBoat( sBerthID, byNumBoat, Data );
		if( byNumBoat == 0 )
		{
			//SystemNotice( "BoatSelected:!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00063) );
			return TRUE;
		}

		if( byIndex >= byNumBoat )
		{
			//SystemNotice( "BoatSelected:ID[%d]!", byIndex );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00064), byIndex );
			return FALSE;
		}

		CCharacter* pBoat = pPlayer->GetBoat( Data.byID[byIndex] );
		if( !pBoat )
		{
			return FALSE;
		}
		dwBoatID = pBoat->GetID();
		return TRUE;
	}
	return FALSE;
}

// 
BOOL CCharacter::BoatBerth( USHORT sBerthID, USHORT sxPos, USHORT syPos, USHORT sDir )
{
	CCharacter* pBoat = GetPlayer()->GetLuanchOut();
	if( !pBoat || pBoat != this ) {
		//SystemNotice( "!" );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00065) );
		return FALSE;
	}

	// 
	this->setAttr( ATTR_BOAT_BERTH, sBerthID );

	if (!pBoat->SkillOutBoat(sxPos * 100, syPos * 100, sDir))
		return FALSE;

	g_luaAPI.Call("Ship_ExAttrCheck", pBoat->GetPlayer()->GetMainCha(), pBoat);

	//	2008-8-21	yangyinyu	add	begin!
	CCharacter*	c	=	this->GetBoat();
	this->GetPlayer()->GetMainCha()->SetBoat(	pBoat	);
	this->GetPlayer()->GetMainCha()->SetBoat(	c	);
	//	2008-8-21	yangyinyu	add	end!

	pBoat->SkillPushBoat(pBoat, false);

	// 
	m_pCPlayer->SetLuanchOut( -1 );

	return TRUE;
}

// 
BOOL CCharacter::BoatEnterMap( CCharacter& Boat, DWORD dwxPos, DWORD dwyPos, USHORT sDir )
{
	// 
	if (!SkillPopBoat(&Boat, dwxPos, dwyPos, sDir))
	{
		//SystemNotice( "!" );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00066) );
		return FALSE;
	}
	SkillInBoat(&Boat);

	// 
	DWORD dwBoatID = (DWORD)Boat.getAttr( ATTR_BOAT_DBID );
	m_pCPlayer->SetLuanchOut( dwBoatID );

	//	2008-8-21	yangyinyu	add	begin!
	CCharacter*	c	=	this->GetBoat();
	this->SetBoat(	&Boat	);
	this->SetBoat(	c	);
	//	2008-8-21	yangyinyu	add	end!

	return TRUE;
}

// 
BOOL CCharacter::BoatLaunch( BYTE byIndex, USHORT sBerthID, USHORT sxPos, USHORT syPos, USHORT sDir )
{
	// 
	if( m_pCPlayer->IsLuanchOut() )
	{
		//SystemNotice( "!" );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00067) );
		return FALSE;
	}

	CCharacter* pBoat = GetPlayer()->GetBoat( byIndex );
	if( !pBoat )
	{
		return FALSE;
	}

	if( pBoat->getAttr( ATTR_BOAT_ISDEAD ) != 0 )
	{
		//SystemNotice( "%s!", pBoat->GetName() );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00068), pBoat->GetName() );
		return TRUE;
	}

	// 
	if( g_CharBoat.BoatLimit( *GetPlayer()->GetMainCha(), (USHORT)pBoat->getAttr( ATTR_BOAT_SHIP ) ) )
	{
		return TRUE;
	}

	if( pBoat->getAttr( ATTR_HP ) <= 0 )
	{
		//SystemNotice( "!" );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00069) );
		return TRUE;
	}

	//if( pBoat->getAttr( ATTR_HP ) < pBoat->getAttr( ATTR_MXHP ) )
	//{
	//	SystemNotice( "!" );
	//}

	//if( pBoat->getAttr( ATTR_SP ) < pBoat->getAttr( ATTR_MXSP ) )
	//{
	//	SystemNotice( "!" );
	//}

	auto removeYS = g_luaAPI.CallR<int>("RemoveYS", static_cast<CCharacter*>(this));
	if(removeYS)
	{
		int ret = removeYS.value();
		if(ret != 1)
		{
			//LG("RemoveYS_error", "RemoveYS!\n");
			ToLogService("errors", LogLevel::Error, "RemoveYS failed");
		}
	}

	// 
	if( !BoatEnterMap( *pBoat, sxPos * 100, syPos * 100, sDir ) )
	{
		//SystemNotice( "!" );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00070) );
		return FALSE;
	}

	return TRUE;
}

BOOL CCharacter::BoatSelLuanch( BYTE byIndex )
{
	if( GetPlayer() )
	{
        if(m_CKitbag.IsLock())
        {
           // SystemNotice( "!" );
			 SystemNotice( RES_STRING(GM_CHARACTER_CPP_00071) );
            return FALSE;
        }
		// 
		USHORT sBerthID, sxPos, syPos, sDir;
		GetPlayer()->GetBerth( sBerthID, sxPos, syPos, sDir );
		
		// npc20
		//if( !IsDist( GetShape().centre.x, GetShape().centre.y, sxPos*100, syPos*100, 40 ) )
		//{
		//	SystemNotice( "!" );
		//	return FALSE;
		//}

		BOAT_BERTH_DATA Data;
		memset( &Data, 0, sizeof(BOAT_BERTH_DATA) );
		BYTE byNumBoat;
		GetPlayer()->GetAllBerthBoat( sBerthID, byNumBoat, Data );
		if( byNumBoat == 0 )
		{
			//SystemNotice( "!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00072) );
			return TRUE;
		}

		if( byIndex >= byNumBoat )
		{
			//SystemNotice( "BoatSelLuance:ID[%d]!", byIndex );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00073), byIndex );
			return FALSE;
		}

		return BoatLaunch( Data.byID[byIndex], sBerthID, sxPos, syPos, sDir );
	}
	return TRUE;
}

// 
BOOL CCharacter::BoatTrade( USHORT sBerthID )
{
	// 
	if( m_pCPlayer )
	{
		m_pCPlayer->SetBerth( sBerthID, 0, 0, 0 );
		return TRUE;
	}

	return FALSE;
}

BOOL CCharacter::HasAllBoatInBerth( USHORT sBerthID )
{
	return ( GetPlayer() ) ? GetPlayer()->HasAllBoatInBerth( sBerthID ) : FALSE; 
}

BOOL CCharacter::HasBoatInBerth( USHORT sBerthID )
{ 
	return ( GetPlayer() ) ? GetPlayer()->HasBoatInBerth( sBerthID ) : FALSE; 
}

BOOL CCharacter::HasDeadBoatInBerth( USHORT sBerthID )
{
	return ( GetPlayer() ) ? GetPlayer()->HasDeadBoatInBerth( sBerthID ) : FALSE; 
}

BOOL CCharacter::IsNeedRepair()
{
	if( GetPlayer() )
	{
		CCharacter* pBoat = GetPlayer()->GetLuanchOut();
		if( pBoat == NULL )
		{
			return FALSE;
		}
		return pBoat->getAttr( ATTR_BOAT_DIECOUNT ) > 0;
	}
	return FALSE;
}

BOOL CCharacter::IsNeedSupply()
{
	if( GetPlayer() )
	{
		CCharacter* pBoat = GetPlayer()->GetLuanchOut();
		if( pBoat == NULL )
		{
			return FALSE;
		}
		return pBoat->getAttr( ATTR_MXSP ) > pBoat->getAttr( ATTR_SP );
	}
	return FALSE;
}

void CCharacter::RepairBoat()
{
	if( GetPlayer() )
	{
		CCharacter* pChar = GetPlayer()->GetMainCha();
		CCharacter* pBoat = GetPlayer()->GetLuanchOut();
		if (!pChar)
			return;
		if (pChar->m_CKitbag.IsPwdLocked())
		{
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00002) );
			return;
		}
		if( pBoat == NULL )
		{
			//SystemNotice( "!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00074) );
			return;
		}
		DWORD dwMaxHp = (DWORD)pBoat->getAttr( ATTR_MXHP );		
		if( dwMaxHp - pBoat->getAttr( ATTR_HP ) == 0 || dwMaxHp <= (DWORD)pBoat->getAttr( ATTR_HP ) )
		{
			//SystemNotice( "%s.", pBoat->GetName() );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00075), pBoat->GetName() );
			return;
		}

		DWORD dwReHp = dwMaxHp - (long)pBoat->getAttr( ATTR_HP );
		USHORT sLv = (USHORT)pChar->getAttr( ATTR_LV );
		if( sLv > 10 )
		{
			DWORD dwCharMoney = 0;
			if (!TryReadCharacterMoney(pChar, dwCharMoney, "RepairBoat.repair"))
				return;
			const unsigned long long repairCost = static_cast<unsigned long long>(dwReHp) / 20ULL + static_cast<unsigned long long>(sLv) * 20ULL;
			if (repairCost > kMaxCharacterMoney)
			{
				ToLogService("trade", LogLevel::Error, "RepairBoat repair cost overflow: character={}, boat={}, cost={}", GetName(), pBoat->GetName(), repairCost);
				return;
			}
			DWORD dwMoney = static_cast<DWORD>(repairCost);
			//if( !pChar->TakeMoney( "", dwMoney ) )
			if( !pChar->TakeMoney( RES_STRING(GM_CHARACTER_CPP_00012), dwMoney ) )
			{
				//SystemNotice( "%s(%d)G(%d).", pBoat->GetName(), dwMoney, dwCharMoney );
				SystemNotice( RES_STRING(GM_CHARACTER_CPP_00076), pBoat->GetName(), dwMoney, dwCharMoney );
				return;
			}
		}
		
		pBoat->m_CChaAttr.ResetChangeFlag();
		pBoat->setAttr( ATTR_HP, dwMaxHp );
		pBoat->SyncBoatAttr( enumATTRSYN_TASK, FALSE );
		//SystemNotice( "%s%d!", pBoat->GetName(), dwReHp );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00077), pBoat->GetName(), dwReHp );
		g_luaAPI.Call("Ship_ExAttrCheck", pChar, pBoat);
	}
}

void CCharacter::SupplyBoat()
{
	if( GetPlayer() )
	{
		CCharacter* pChar = GetPlayer()->GetMainCha();
		CCharacter* pBoat = GetPlayer()->GetLuanchOut();
		if (!pChar)
			return;
		if (pChar->m_CKitbag.IsPwdLocked())
		{
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00002) );
			return;
		}
		if( pBoat == NULL )
		{
			//SystemNotice( "!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00078) );
			return;
		}

		DWORD dwMaxSp = (DWORD)pBoat->getAttr( ATTR_MXSP );		
		if( dwMaxSp - pBoat->getAttr( ATTR_SP ) == 0  || dwMaxSp <= (DWORD)pBoat->getAttr( ATTR_SP ) )
		{
			//SystemNotice( "%s!", pBoat->GetName() );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00079), pBoat->GetName() );
			return;
		}

		DWORD dwReSp = dwMaxSp - (long)pBoat->getAttr( ATTR_SP );
		USHORT sLv = (USHORT)pChar->getAttr( ATTR_LV );
		if( sLv > 10 )
		{
			DWORD dwCharMoney = 0;
			if (!TryReadCharacterMoney(pChar, dwCharMoney, "SupplyBoat"))
				return;
			const unsigned long long supplyCost = static_cast<unsigned long long>(dwReSp) + static_cast<unsigned long long>(sLv) * 20ULL;
			if (supplyCost > kMaxCharacterMoney)
			{
				ToLogService("trade", LogLevel::Error, "SupplyBoat supply cost overflow: character={}, boat={}, cost={}", GetName(), pBoat->GetName(), supplyCost);
				return;
			}
			DWORD dwMoney = static_cast<DWORD>(supplyCost);
			//if( !pChar->TakeMoney( "", dwMoney ) )
			if( !pChar->TakeMoney( RES_STRING(GM_CHARACTER_CPP_00012), dwMoney ) )
			{
				//SystemNotice( "%s(%d)G(%d).", pBoat->GetName(), dwMoney, dwCharMoney );
				SystemNotice( RES_STRING(GM_CHARACTER_CPP_00080), pBoat->GetName(), dwMoney, dwCharMoney );
				return;
			}
		}

		pBoat->m_CChaAttr.ResetChangeFlag();
		pBoat->setAttr( ATTR_SP, dwMaxSp );
		pBoat->SyncBoatAttr( enumATTRSYN_TASK, FALSE );
		//SystemNotice( "%s%d!", pBoat->GetName(), dwReSp );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00081), pBoat->GetName(), dwReSp );

		//
		g_luaAPI.Call("Ship_ExAttrCheck", GetPlayer()->GetMainCha(), pBoat);
	}
}

BOOL CCharacter::BoatSelected( BYTE byType, BYTE byIndex )
{
	CPlayer* pPlayer = GetPlayer();
	if( !pPlayer ) {
		return FALSE;
	}

	// 
	if( GetTradeData() )
	{
		//SystemNotice( "npc!" );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00082) );
		return FALSE;
	}

	// 
	USHORT sBerthID, sxPos, syPos, sDir;
	pPlayer->GetBerth( sBerthID, sxPos, syPos, sDir );
	CCharacter* pChar = pPlayer->GetMainCha();
	if (!pChar)
	{
		ToLogService("errors", LogLevel::Error, "BoatSelected rejected: missing main character, character={}", GetName());
		return FALSE;
	}

	const bool requiresUnlockedKitbag =
		byType == mission::BERTH_REPAIR_LIST ||
		byType == mission::BERTH_SALVAGE_LIST ||
		byType == mission::BERTH_SUPPLY_LIST;
	if (requiresUnlockedKitbag && pChar->m_CKitbag.IsPwdLocked())
	{
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00002) );
		return FALSE;
	}

	if( byType == mission::BERTH_REPAIR_LIST )
	{
		BOAT_BERTH_DATA Data;
		memset( &Data, 0, sizeof(BOAT_BERTH_DATA) );
		BYTE byNumBoat;
		GetPlayer()->GetBerthBoat( sBerthID, byNumBoat, Data );
		if( byNumBoat == 0 )
		{
			//SystemNotice( "BoatSelected:!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00083) );
			return TRUE;
		}
		
		if( byIndex >= byNumBoat )
		{
			//SystemNotice( "BoatSelected:ID[%d]!", byIndex );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00064), byIndex );
			return FALSE;
		}

		CCharacter* pBoat = GetPlayer()->GetBoat( Data.byID[byIndex] );
		if( !pBoat )
		{
			//SystemNotice( "BoatSelected:ID[%d]!", byIndex );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00084), byIndex );
			return FALSE;
		}

		DWORD dwMaxHp = (DWORD)pBoat->getAttr( ATTR_MXHP );		
		if( dwMaxHp - pBoat->getAttr( ATTR_HP ) == 0 || dwMaxHp <= (DWORD)pBoat->getAttr( ATTR_HP ) )
		{
			//SystemNotice( "%s.", pBoat->GetName() );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00075), pBoat->GetName() );
			return TRUE;
		}

		DWORD dwReHp = dwMaxHp - (long)pBoat->getAttr( ATTR_HP );
		USHORT sLv = (USHORT)pChar->getAttr( ATTR_LV );
		if( sLv > 10 )
		{
			DWORD dwCharMoney = 0;
			if (!TryReadCharacterMoney(pChar, dwCharMoney, "BoatSelected.repair"))
				return FALSE;
			const unsigned long long repairCost = static_cast<unsigned long long>(dwReHp) / 20ULL + static_cast<unsigned long long>(sLv) * 20ULL;
			if (repairCost > kMaxCharacterMoney)
			{
				ToLogService("trade", LogLevel::Error, "BoatSelected repair cost overflow: character={}, boat={}, cost={}", GetName(), pBoat->GetName(), repairCost);
				return FALSE;
			}
			DWORD dwMoney = static_cast<DWORD>(repairCost);
			//if( !pChar->TakeMoney( "", dwMoney ) )
			if( !pChar->TakeMoney( RES_STRING(GM_CHARACTER_CPP_00012), dwMoney ) )
			{
				//SystemNotice( "%s(%d)G(%d).", pBoat->GetName(), dwMoney, dwCharMoney );
				SystemNotice( RES_STRING(GM_CHARACTER_CPP_00076), pBoat->GetName(), dwMoney, dwCharMoney );
				return TRUE;
			}
		}
		
		pBoat->m_CChaAttr.ResetChangeFlag();
		pBoat->setAttr( ATTR_HP, dwMaxHp );
		pBoat->SyncBoatAttr( enumATTRSYN_TASK, FALSE );
		//SystemNotice( "%s%d!", pBoat->GetName(), dwReHp );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00077), pBoat->GetName(), dwReHp );
		g_luaAPI.Call("Ship_ExAttrCheck", pChar, pBoat);
	}
	else if( byType == mission::BERTH_SALVAGE_LIST )
	{
		BOAT_BERTH_DATA Data;
		memset( &Data, 0, sizeof(BOAT_BERTH_DATA) );
		BYTE byNumBoat;
		pPlayer->GetDeadBerthBoat( sBerthID, byNumBoat, Data );
		if( byNumBoat == 0 )
		{
			//SystemNotice( "BoatSelected:!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00085) );
			return TRUE;
		}

		if( byIndex >= byNumBoat )
		{
			//SystemNotice( "BoatSelected:ID[%d]!", byIndex );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00086), byIndex );
			return FALSE;
		}

		CCharacter* pBoat = pPlayer->GetBoat( Data.byID[byIndex] );
		if( !pBoat )
		{
			//SystemNotice( "BoatSelected:ID[%d]!", byIndex );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00087), byIndex );
			return FALSE;
		}
		
		DWORD dwCharMoney = 0;
		if (!TryReadCharacterMoney(pChar, dwCharMoney, "BoatSelected.salvage"))
			return FALSE;
		DWORD dwMoney = kBoatSalvageCost;
		//if( !pChar->TakeMoney( "", dwMoney ) )
		if( !pChar->TakeMoney( RES_STRING(GM_CHARACTER_CPP_00012), dwMoney ) )
		{
			//SystemNotice( "%s(%d)G(%d).", pBoat->GetName(), dwMoney, dwCharMoney );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00088), pBoat->GetName(), dwMoney, dwCharMoney );
			return FALSE;
		}

		pBoat->setAttr( ATTR_BOAT_ISDEAD, 0 );
		if( !game_db.SaveBoatTempData( *pBoat ) )
		{
			//SystemNotice( "BoatSelected:!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00089) );
			//LG( "boat_error", "BoatSelected:!" );
			ToLogService("errors", LogLevel::Error, "BoatSelected:salve boat deposit data operator failed!" );
		}
		else
		{
			//SystemNotice( "%s!", pBoat->GetName() );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00090), pBoat->GetName() );
		}
		g_luaAPI.Call("Ship_ExAttrCheck", pChar, pBoat);
	}
	else if( byType == mission::BERTH_SUPPLY_LIST )
	{
		BOAT_BERTH_DATA Data;
		memset( &Data, 0, sizeof(BOAT_BERTH_DATA) );
		BYTE byNumBoat;
		pPlayer->GetBerthBoat( sBerthID, byNumBoat, Data );
		if( byNumBoat == 0 )
		{
			//SystemNotice( "BoatSelected:!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00091) );
			return TRUE;
		}

		if( byIndex >= byNumBoat )
		{
			//SystemNotice( "BoatSelected:ID[%d]!", byIndex );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00092), byIndex );
			return FALSE;
		}

		CCharacter* pBoat = pPlayer->GetBoat( Data.byID[byIndex] );
		if( !pBoat )
		{
			//SystemNotice( "BoatSelected:ID[%d]!", byIndex );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00093), byIndex );
			return FALSE;
		}
		
		DWORD dwMaxSp = (DWORD)pBoat->getAttr( ATTR_MXSP );		
		if( dwMaxSp - pBoat->getAttr( ATTR_SP ) == 0  || dwMaxSp <= (DWORD)pBoat->getAttr( ATTR_SP ))
		{
			//SystemNotice( "%s!", pBoat->GetName() );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00079), pBoat->GetName() );
			return TRUE;
		}

		DWORD dwReSp = dwMaxSp - (long)pBoat->getAttr( ATTR_SP );
		USHORT sLv = (USHORT)pChar->getAttr( ATTR_LV );
		if( sLv > 10 )
		{
			DWORD dwCharMoney = 0;
			if (!TryReadCharacterMoney(pChar, dwCharMoney, "BoatSelected.supply"))
				return FALSE;
			const unsigned long long supplyCost = static_cast<unsigned long long>(dwReSp) + static_cast<unsigned long long>(sLv) * 20ULL;
			if (supplyCost > kMaxCharacterMoney)
			{
				ToLogService("trade", LogLevel::Error, "BoatSelected supply cost overflow: character={}, boat={}, cost={}", GetName(), pBoat->GetName(), supplyCost);
				return FALSE;
			}
			DWORD dwMoney = static_cast<DWORD>(supplyCost);
			//if( !pChar->TakeMoney( "", dwMoney ) )
			if( !pChar->TakeMoney( RES_STRING(GM_CHARACTER_CPP_00012), dwMoney ) )
			{
				//SystemNotice( "%s%dG(%d).", pBoat->GetName(), dwMoney, dwCharMoney );
				SystemNotice( RES_STRING(GM_CHARACTER_CPP_00080), pBoat->GetName(), dwMoney, dwCharMoney );
				return TRUE;
			}
		}
		
		pBoat->m_CChaAttr.ResetChangeFlag();
		pBoat->setAttr( ATTR_SP, dwMaxSp );
		pBoat->SyncBoatAttr( enumATTRSYN_TASK, FALSE );
		//SystemNotice( "%s%d!", pBoat->GetName(), dwReSp );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00081), pBoat->GetName(), dwReSp );
		g_luaAPI.Call("Ship_ExAttrCheck", pChar, pBoat);
	}
	else if( byType == mission::BERTH_BOATLEVEL_LIST )
	{
		BOAT_BERTH_DATA Data;
		memset( &Data, 0, sizeof(BOAT_BERTH_DATA) );
		BYTE byNumBoat;
		pPlayer->GetBerthBoat( sBerthID, byNumBoat, Data );
		if( byNumBoat == 0 )
		{
			//SystemNotice( "BoatSelected:!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00091) );
			return TRUE;
		}
		if( byIndex >= byNumBoat )
		{
			//SystemNotice( "BoatSelected:ID[%d]!", byIndex );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00092), byIndex );
			return FALSE;
		}

		CCharacter* pBoat = pPlayer->GetBoat( Data.byID[byIndex] );
		if( !pBoat )
		{
			//SystemNotice( "BoatSelected:ID[%d]!", byIndex );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00093), byIndex );
			return FALSE;
		}
		auto result = g_luaAPI.CallR<int>("BoatLevelUp",
			static_cast<CCharacter*>(this),
			static_cast<CCharacter*>(pBoat),
			static_cast<int>(pBoat->getAttr(ATTR_LV) + 1));
		if( !result )
		{
			//SystemNotice( "[%s][BoatLevelUp]!", m_name );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00094), m_name );
			return FALSE;
		}

		if( *result != LUA_TRUE )
		{
			//SystemNotice( "[%s][BoatLevelUp]!", m_name );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00095), m_name );
			return FALSE;
		}

		return TRUE;
	}
	else
	{
		//SystemNotice( "BoatSelected:Type[%d]", byType );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00096), byType );
		return FALSE;
	}
	
	return TRUE;
}

BOOL CCharacter::BoatBerthList( DWORD dwNpcID, BYTE byType, USHORT sBerthID, USHORT sxPos, USHORT syPos, USHORT sDir )
{
	if( GetPlayer() )
	{
		BOAT_BERTH_DATA Data;
		memset( &Data, 0, sizeof(BOAT_BERTH_DATA) );
		BYTE byNumBoat;
		if( byType == mission::BERTH_SALVAGE_LIST )
		{
			GetPlayer()->GetDeadBerthBoat( sBerthID, byNumBoat, Data );
		}
		else if( byType == mission::BERTH_LUANCH_LIST )
		{
			GetPlayer()->GetAllBerthBoat( sBerthID, byNumBoat, Data );
		}
		else
		{
			GetPlayer()->GetBerthBoat( sBerthID, byNumBoat, Data );
		}
		if( byNumBoat == 0 )
		{
			//SystemNotice( "!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00072) );
			return TRUE;
		}

		// 
		GetPlayer()->SetBerth( sBerthID, sxPos, syPos, sDir );

		net::msg::McBerthListMessage msg;
		msg.npcId = dwNpcID;
		msg.type = byType;
		msg.count = byNumBoat;
		for( BYTE i = 0;i < byNumBoat; i++ )
			msg.names.push_back(Data.szName[i]);
		auto packet = net::msg::serialize(msg);
		ReflectINFof( this, packet );
		return TRUE;
	}

	return FALSE;
}

BOOL CCharacter::BoatAdd( CCharacter& Boat )
{
	//  :  
	auto packet = net::msg::serialize(net::msg::McBoatAddMessage{Boat.GetID()});
	ReflectINFof( this, packet );
	return TRUE;
}

BOOL CCharacter::BoatClear( CCharacter& Boat )
{
	//  :  
	auto packet = net::msg::serialize(net::msg::McBoatClearMessage{Boat.GetID()});
	ReflectINFof( this, packet );
	return TRUE;
}

BOOL CCharacter::BoatAdd( DWORD dwDBID )
{
	if( GetPlayer()->GetBoat( dwDBID ) )
		return FALSE;
	if( g_CharBoat.CreateBoat( *this, dwDBID, 2 ) )
	{
		CCharacter* pBoat = GetPlayer()->GetBoat( dwDBID );
		if( pBoat )
		{
			g_luaAPI.Call("Ship_Tran", static_cast<CCharacter*>(this), pBoat);
		}
		return TRUE;
	}
	return FALSE;
}

BOOL CCharacter::BoatClear( DWORD dwDBID )
{
	if( GetPlayer() )
	{
		if( GetPlayer()->GetLuanchID() == dwDBID )
			return FALSE;
		return GetPlayer()->ClearBoat( dwDBID );
	}
	return FALSE;
}

BOOL CCharacter::BoatTransferTo( CCharacter& target, DWORD dwDBID )
{
	CPlayer* pSourcePlayer = GetPlayer();
	CPlayer* pTargetPlayer = target.GetPlayer();
	if( !pSourcePlayer || !pTargetPlayer || pSourcePlayer == pTargetPlayer )
		return FALSE;
	if( pSourcePlayer->GetLuanchID() == dwDBID )
		return FALSE;
	if( pTargetPlayer->GetBoat( dwDBID ) || pTargetPlayer->IsBoatFull() )
		return FALSE;

	CCharacter* pBoat = pSourcePlayer->DetachBoat( dwDBID, true );
	if( !pBoat )
		return FALSE;

	if( !pTargetPlayer->AttachBoat( *pBoat, true ) )
	{
		if( !pSourcePlayer->AttachBoat( *pBoat, true ) )
		{
			ToLogService("errors", LogLevel::Error, "BoatTransferTo rollback failed: boat_id={}, source={}, target={}",
				dwDBID, GetName(), target.GetName());
			pBoat->Free();
		}
		return FALSE;
	}

	g_luaAPI.Call("Ship_Tran", &target, pBoat);
	return TRUE;
}

BOOL CCharacter::BoatPackBagList( USHORT sBerthID, BYTE byType, BYTE byLevel )
{
	if( GetPlayer() )
	{
		BOAT_BERTH_DATA Data;
		memset( &Data, 0, sizeof(BOAT_BERTH_DATA) );
		BYTE byNumBoat;
		GetPlayer()->GetBerthBoat( sBerthID, byNumBoat, Data );
		if( byNumBoat == 0 )
		{
			//SystemNotice( "!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00072) );
			return TRUE;
		}

		// 
		GetPlayer()->SetBerth( sBerthID, byType, byLevel, 0 );

		net::msg::McBerthListMessage msg;
		msg.npcId = 0;
		msg.type = mission::BERTH_BAG_LIST;
		msg.count = byNumBoat;
		for( BYTE i = 0;i < byNumBoat; i++ )
			msg.names.push_back(Data.szName[i]);
		auto packet = net::msg::serialize(msg);
		ReflectINFof( this, packet );
		return TRUE;
	}

	return FALSE;
}

BOOL CCharacter::PackBag( CCharacter& Boat, USHORT sItemID, USHORT sCount, USHORT sPileID, USHORT& sNumPack )
{
	if (sCount == 0)
	{
		sNumPack = 0;
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00098) );
		return FALSE;
	}

	USHORT sTemp = Boat.m_CKitbag.GetCapacity() - Boat.m_CKitbag.GetUseGridNum();
	if( sTemp == 0 )
	{
		sNumPack = 0;
		//SystemNotice( "%s!", Boat.GetName() );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00097), Boat.GetName() );
		return TRUE;
	}

	struct GRID_DATA
	{
		BYTE byIndex;
		USHORT sNum;
	};
	GRID_DATA Data[100];
	memset( &Data, 0, sizeof(GRID_DATA)*100 );

	USHORT sGridID = 0;
	USHORT sNumItem = 0;
	USHORT sNumGird = m_CKitbag.GetUseGridNum();
	for( int i = 0; i < sNumGird; i++ )
	{
		SItemGrid *pGridCont = m_CKitbag.GetGridContByNum( i );
		if( pGridCont && pGridCont->sID == sItemID )
		{
			sNumItem += pGridCont->sNum;
			Data[sGridID].byIndex = (BYTE)m_CKitbag.GetPosIDByNum( i );
			Data[sGridID].sNum = pGridCont->sNum;
			if( ++sGridID >= 100 )
			{
				break;
			}
		}
	}

	m_CKitbag.SetChangeFlag( false );
	Boat.m_CKitbag.SetChangeFlag( false );

	USHORT sStartGrid = 0;
	sNumPack = sNumItem/sCount;	
	if( sNumPack > sTemp ) 
	{
		sNumPack = sTemp;
	}
	if( sNumPack == 0 )
	{
		//SystemNotice( "!" );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00098) );
		return TRUE;
	}

	CKitbag originalMainBag = m_CKitbag;
	CKitbag originalBoatBag = Boat.m_CKitbag;
	CKitbag stagedMainBag = originalMainBag;
	CKitbag stagedBoatBag = originalBoatBag;
	stagedMainBag.SetChangeFlag(false);
	stagedBoatBag.SetChangeFlag(false);

	for( int i = 0; i < sNumPack && !stagedBoatBag.IsFull(); i++ )
	{
		USHORT sNum = sCount;
		for( int n = sStartGrid; n < sGridID; n++ )
		{
			SItemGrid g;
			if( Data[n].sNum >= sNum )
			{
				// 
				g.sNum = sNum;
				Short sStageRet = StagePopKitbagItem(stagedMainBag, g, Data[n].byIndex, static_cast<Short>(sItemID));
				if( sStageRet != enumKBACT_SUCCESS )
				{
					//SystemNotice( "ID[%d]%d!" );
					//SystemNotice( "!" );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00099) );
					ToLogService("trade", LogLevel::Error, "PackBag staging source pop failed: character={}, boat={}, item_id={}, count={}, pos={}, ret={}",
						GetName(), Boat.GetName(), sItemID, sNum, static_cast<int>(Data[n].byIndex), static_cast<int>(sStageRet));
					return FALSE;
				}

				SItemGrid pileGrid;
				pileGrid.sID = sPileID;
				pileGrid.sNum = 1;
				Boat.ItemInstance(enumITEM_INST_TASK, &pileGrid);
				Short sPushPos = defKITBAG_DEFPUSH_POS;
				sStageRet = StagePushKitbagItem(Boat, stagedBoatBag, pileGrid, sPushPos);
				if( sStageRet != enumKBACT_SUCCESS )
				{
					//SystemNotice( "%d!ID[%d]", 1, sPileID );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00100), 1, sPileID );
					ToLogService("trade", LogLevel::Error, "PackBag staging boat push failed: character={}, boat={}, pile_id={}, ret={}",
						GetName(), Boat.GetName(), sPileID, static_cast<int>(sStageRet));
					return FALSE;
				}
				Data[n].sNum -= sNum;
				if( Data[n].sNum == 0 ) 
				{
					sStartGrid = n + 1;
				}
				else
				{
					sStartGrid = n;
				}
				break;
			}
			else
			{
				g.sNum = Data[n].sNum;
				Short sStageRet = StagePopKitbagItem(stagedMainBag, g, Data[n].byIndex, static_cast<Short>(sItemID));
				if( sStageRet != enumKBACT_SUCCESS )
				{
					//SystemNotice( "ID[%d]%d!" );
					//SystemNotice( "!" );
					SystemNotice( RES_STRING(GM_CHARACTER_CPP_00099) );
					ToLogService("trade", LogLevel::Error, "PackBag staging partial source pop failed: character={}, boat={}, item_id={}, count={}, pos={}, ret={}",
						GetName(), Boat.GetName(), sItemID, Data[n].sNum, static_cast<int>(Data[n].byIndex), static_cast<int>(sStageRet));
					return FALSE;
				}
				sNum -= Data[n].sNum;
				Data[n].sNum = 0;
				sStartGrid = n;
			}
		}
	}

	m_CKitbag = stagedMainBag;
	Boat.m_CKitbag = stagedBoatBag;
	if (!PersistCharacterAssetsTransaction(*this, &Boat, "PackBag"))
	{
		m_CKitbag = originalMainBag;
		Boat.m_CKitbag = originalBoatBag;
		SynKitbagNew( enumSYN_KITBAG_SYSTEM );
		Boat.SynKitbagNew( enumSYN_KITBAG_SYSTEM );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00099) );
		return FALSE;
	}

	SynKitbagNew( enumSYN_KITBAG_SYSTEM );
	Boat.SynKitbagNew( enumSYN_KITBAG_SYSTEM );
	return TRUE;
}

BOOL CCharacter::PackBag( CCharacter& boat, BYTE byType, BYTE byLevel )
{
	auto result = g_luaAPI.CallR<int>("PackBagGoods",
		static_cast<CCharacter*>(this),
		&boat,
		static_cast<int>(byType),
		static_cast<int>(byLevel));
	if( !result )
	{
		//SystemNotice( "[%s][PackBagGoods]!", m_name );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00101), m_name );
		return FALSE;
	}

	if( *result != LUA_TRUE )
	{
		//SystemNotice( "[%s][PackBagGoods]!", m_name );
		SystemNotice( RES_STRING(GM_CHARACTER_CPP_00102), m_name );
		return FALSE;
	}

	return TRUE;
}

BOOL CCharacter::BoatPackBag( BYTE byIndex )
{
	if( GetPlayer() )
	{
		CCharacter* pMainCha = GetPlyMainCha();
		if (!pMainCha)
			return FALSE;
        if(pMainCha->m_CKitbag.IsPwdLocked())
        {
            //GetPlyMainCha()->SystemNotice( "!" );
			pMainCha->SystemNotice( RES_STRING(GM_CHARACTER_CPP_00002) );
			return FALSE;
        }
        
		// 
		USHORT sBerthID, sType, sLevel, sDir;
		GetPlayer()->GetBerth( sBerthID, sType, sLevel, sDir );

		BOAT_BERTH_DATA Data;
		memset( &Data, 0, sizeof(BOAT_BERTH_DATA) );
		BYTE byNumBoat;
		GetPlayer()->GetBerthBoat( sBerthID, byNumBoat, Data );
		if( byNumBoat == 0 )
		{
			//SystemNotice( "!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00103) );
			return TRUE;
		}

		if( byIndex >= byNumBoat )
		{
			//SystemNotice( "BoatPackBag:ID[%d]!", byIndex );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00104), byIndex );
			return FALSE;
		}

		// 		
		if( m_pCPlayer->IsLuanchOut() )
		{
			//SystemNotice( "!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00067) );
			return FALSE;
		}

		CCharacter* pBoat = GetPlayer()->GetBoat( Data.byID[byIndex] );
		if( !pBoat )
		{
			return FALSE;
		}

		if( pBoat->m_CKitbag.IsFull() )
		{
			//SystemNotice( "!" );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00105) );
			return FALSE;
		}

		return PackBag( *pBoat, (BYTE)sType, (BYTE)sLevel );
	}
	return TRUE;
}

void CCharacter::SetGuildName(dbc::cChar *szGuildName) 
{
	if (GetPlayer())
	{
		CopyCharacterText(GetPlayer()->m_szGuildName, defGUILD_NAME_LEN, szGuildName, "SetGuildName.m_szGuildName");
	}
}

dbc::cChar*	CCharacter::GetGuildName(void) 
{
	if (GetPlayer())
		return GetPlayer()->m_szGuildName;
	else
		return "";
}

dbc::cChar*	CCharacter::GetValidGuildName(void) 
{
	if (GetPlayer() && GetGuildState() == emGldMembStatNormal)
		return GetPlayer()->m_szGuildName;
	else
		return "";
}

void CCharacter::SetGuildMotto(dbc::cChar *szGuildMotto) 
{
	if (GetPlayer())
	{
		CopyCharacterText(GetPlayer()->m_szGuildMotto, defGUILD_MOTTO_LEN, szGuildMotto, "SetGuildMotto.m_szGuildMotto");
	}
}

dbc::cChar*	CCharacter::GetGuildMotto(void) 
{
	if (GetPlayer())
		return GetPlayer()->m_szGuildMotto;
	else
		return "";
}

void CCharacter::SetStallName(dbc::cChar *szStallName) 
{
	if (GetPlayer())
	{
		CopyCharacterText(GetPlayer()->m_szStallName, ROLE_MAXNUM_STALL_NUM, szStallName, "SetStallName.m_szStallName");
	}
}

dbc::cChar*	CCharacter::GetStallName(void) 
{
	if (GetPlayer())
		return GetPlayer()->m_szStallName;
	else
		return "";
}

dbc::cChar*	CCharacter::GetValidGuildMotto(void) 
{
	if (GetPlayer() && GetGuildState() == emGldMembStatNormal)
		return GetPlayer()->m_szGuildMotto;
	else
		return "";
}

void CCharacter::SetGuildID( DWORD dwGuildID )
{
	if (GetPlayer())
		GetPlayer()->m_lGuildID = dwGuildID;
}

DWORD CCharacter::GetGuildID()
{
	if (GetPlayer())
		return GetPlayer()->m_lGuildID;
	else
		return 0;
}

DWORD CCharacter::GetValidGuildID()
{
	if (GetPlayer())
	{
		if (GetGuildState() == emGldMembStatNormal)
			return GetPlayer()->m_lGuildID;
		else
			return 0;
	}
	else
		return 0;
}

void CCharacter::SetGuildState( uLong lState )
{
	GetPlayer()->m_GuildStatus = lState;
}

uLong CCharacter::GetGuildState()
{
	return GetPlayer()->m_GuildStatus;
}

void CCharacter::SyncGuildInfo()
{
	//  :   
	auto packet = net::msg::serialize(net::msg::McGuildInfoMessage{
		this->GetID(),
		static_cast<int64_t>(this->GetPlayer()->m_lGuildID),
		this->GetGuildName(),
		this->GetGuildMotto(),
		static_cast<int64_t>(this->guildPermission)
	});
	this->NotiChgToEyeshot( packet );
}

void CCharacter::SynStallName()
{
	//  :  
	auto packet = net::msg::serialize(net::msg::McSynStallNameMessage{GetID(), GetStallName()});
	NotiChgToEyeshot( packet );
}

void CCharacter::SynBeginItemRepair()
{
	//  :  UI 
	auto packet = net::msg::serializeMcBeginItemRepairCmd();
	ReflectINFof(this, packet);
}

void CCharacter::SynBeginItemForge()
{
	//  :  UI 
	auto packet = net::msg::serializeMcBeginItemForgeCmd();
	ReflectINFof(this, packet);
}

// Add by lark.li 20080514 begin
void CCharacter::SynBeginItemLottery()
{
	//  :  UI 
	auto packet = net::msg::serializeMcBeginItemLotteryCmd();
	ReflectINFof(this, packet);
}
// End

void CCharacter::SynBeginItemUnite()
{
	//  :  UI 
	auto packet = net::msg::serializeMcBeginItemUniteCmd();
	ReflectINFof(this, packet);
}

void CCharacter::SynBeginItemMilling()
{
	//  :  UI 
	auto packet = net::msg::serializeMcBeginItemMillingCmd();
	ReflectINFof(this, packet);
}

void CCharacter::SynBeginItemFusion()
{
	//  :  UI 
	auto packet = net::msg::serializeMcBeginItemFusionCmd();
	ReflectINFof(this, packet);
}

void CCharacter::SynBeginItemUpgrade()
{
	//  :  UI 
	auto packet = net::msg::serializeMcBeginItemUpgradeCmd();
	ReflectINFof(this, packet);
}

void CCharacter::SynBeginItemEidolonMetempsychosis()
{
	//  :  UI  
	auto packet = net::msg::serializeMcBeginItemEidolonMetempsychosisCmd();
	ReflectINFof(this, packet);
}

void CCharacter::SynBeginItemEidolonFusion()
{
	//  :  UI  
	auto packet = net::msg::serializeMcBeginItemEidolonFusionCmd();
	ReflectINFof(this, packet);
}

void CCharacter::SynBeginItemPurify()
{
	//  :  UI 
	auto packet = net::msg::serializeMcBeginItemPurifyCmd();
	ReflectINFof(this, packet);
}

void CCharacter::SynBeginItemFix()
{
	//  :  UI 
	auto packet = net::msg::serializeMcBeginItemFixCmd();
	ReflectINFof(this, packet);
}

void CCharacter::SynBeginItemEnergy()
{
	//  :  UI 
	auto packet = net::msg::serializeMcBeginItemEnergyCmd();
	ReflectINFof(this, packet);
}

void CCharacter::SynBeginGetStone()
{
	//  :  UI  
	auto packet = net::msg::serializeMcBeginGetStoneCmd();
	ReflectINFof(this, packet);
}

void CCharacter::SynBeginTiger()
{
	//  :  UI  
	auto packet = net::msg::serializeMcBeginTigerCmd();
	ReflectINFof(this, packet);
}

void CCharacter::SynAppendLook()
{
	net::msg::McAppendLookMessage msg;
	msg.worldId = GetID();
	bool bHasData = false;
	for (int i = 0; i < defESPE_KBGRID_NUM; i++)
	{
		SItemGrid *pGridCont = m_CKitbag.GetGridContByID(i);
		if (!bHasData && m_CKitbag.IsSingleChange(i))
			bHasData = true;
		if (!pGridCont || !ItemIsAppendLook(pGridCont))
			msg.slots[i].lookId = 0;
		else
		{
			msg.slots[i].lookId = pGridCont->sID;
			msg.slots[i].valid = pGridCont->IsValid() ? 1 : 0;
		}
	}
	if (bHasData)
	{
		auto packet = net::msg::serialize(msg);
		NotiChgToEyeshot(packet);
	}
}

void CCharacter::SynItemUseSuc(Short sItemID)
{
	//  :   
	auto packet = net::msg::serialize(net::msg::McItemUseSuccMessage{GetID(), static_cast<int64_t>(sItemID)});
	NotiChgToEyeshot(packet);
}

void CCharacter::SynKitbagCapacity(void)
{
	//  :  
	auto packet = net::msg::serialize(net::msg::McKitbagCapacityMessage{GetID(), static_cast<int64_t>(m_CKitbag.GetCapacity())});
	ReflectINFof(this, packet);
}

void CCharacter::SynEspeItem(void)
{
	Short	sEspeGridID = 1;
	SItemGrid *pGrid = m_CKitbag.GetGridContByID(sEspeGridID);
	if (pGrid)
	{
		CItemRecord* pItem = GetItemRecordInfo(pGrid->sID);
		if(pItem && pItem->sType == enumItemTypePet)
			if (m_CKitbag.IsSingleChange(sEspeGridID))
			{
				//  :   
				net::msg::McEspeItemMessage msg;
				msg.worldId = GetID();
				net::msg::EspeItemEntry entry;
				entry.position = sEspeGridID;
				entry.endure = pGrid->sEndure[0];
				entry.energy = pGrid->sEnergy[0];
				entry.tradable = pGrid->bItemTradable;
				entry.expiration = pGrid->expiration;
				msg.items.push_back(entry);
				auto packet = net::msg::serialize(msg);
				ReflectINFof(this, packet);
			}
	}
}

void CCharacter::SynVolunteerState(BOOL bState)
{
	if (!GetPlayer())
		return;
	char chState = (bState ? 1 : 0);
	//  :  
	auto packet = net::msg::serialize(net::msg::McVolunteerStateMessage{static_cast<int64_t>(chState)});
	ReflectINFof(this, packet);
}

void CCharacter::SynTigerString(cChar *szString)
{
	if (!GetPlayer())
		return;
	//  :   
	auto packet = net::msg::serialize(net::msg::McTigerStopMessage{szString});
	ReflectINFof(this, packet);
}

void CCharacter::SyncBoatAttr(Short sSynType, bool bAllBoat)
{
	if (!GetPlayer())
		return;

	if (!bAllBoat) // 
	{
		SynAttrToSelf(sSynType);
		return;
	}

	CCharacter*	pBoat;
	BYTE byNumBoat = GetPlayer()->GetNumBoat();
	for (BYTE i = 0; i < byNumBoat; i++)
	{
		pBoat = GetPlayer()->GetBoat( i );
		if( !pBoat ) continue;

		pBoat->SynAttrToSelf(sSynType);
	}
}

void CCharacter::SetBoatAttrChangeFlag(bool bSet)
{
	if (!GetPlayer())
		return;

	BYTE byNumBoat = GetPlayer()->GetNumBoat();

	for (BYTE i = 0; i < byNumBoat; i++)
	{
		CCharacter* pBoat = GetPlayer()->GetBoat( i );
		if( !pBoat ) continue;

		if (bSet)
			pBoat->m_CChaAttr.SetChangeFlag();
		else
			pBoat->m_CChaAttr.ResetChangeFlag();
	}
}

BOOL CCharacter::AddAttr( int nIndex, DWORD dwValue, dbc::Short sNotiType )
{
	m_CChaAttr.ResetChangeFlag();
	setAttr(nIndex, m_CChaAttr.GetAttr( nIndex ) + dwValue);
	SynAttr(sNotiType);
	return TRUE;
}

BOOL CCharacter::TakeAttr( int nIndex, DWORD dwValue, dbc::Short sNotiType )
{
	m_CChaAttr.ResetChangeFlag();
	DWORD dwTemp = ( (DWORD)m_CChaAttr.GetAttr( nIndex ) > dwValue ) ? (long)m_CChaAttr.GetAttr( nIndex ) - dwValue : 0;
	setAttr(nIndex, dwTemp);
	SynAttr(sNotiType);
	return TRUE;
}

void CCharacter::SetBoat( CCharacter* pBoat ) 
{ 
	GetPlayer()->SetMakingBoat( pBoat ); 
}

CCharacter* CCharacter::GetBoat() 
{ 
	return GetPlayer()->GetMakingBoat(); 
}

BOOL CCharacter::ViewItemInfo( const net::msg::CmActionViewItemData& msg )
{
	BYTE byType = static_cast<BYTE>(msg.viewType);
	if( byType == mission::VIEW_CHAR_BAG )
	{
		Short	sGridID = static_cast<Short>(msg.param);
		CItemRecord* pItem = (CItemRecord*)GetItemRecordInfo( m_CKitbag.GetID( sGridID ) );
		if( pItem == NULL )
		{
			//SystemNotice( "ViewItemInfo::ID!ID = %d, grid = %d", m_CKitbag.GetID( sGridID ), sGridID );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00106), m_CKitbag.GetID( sGridID ), sGridID );
			return FALSE;
		}

		if( pItem->sType == enumItemTypeBoat )
		{
			return g_CharBoat.GetBoatInfo( *this, m_CKitbag.GetDBParam( enumITEMDBP_INST_ID, sGridID ) );
		}
	}
	else 
	{
		BYTE byIndex = static_cast<BYTE>(msg.param);
		USHORT sItemID;
		DWORD dwBoatID;
		CCharacter* pOwner = NULL;
		if( byType == mission::VIEW_CHARTRADE_SELF )
		{

			if( this->m_pTradeData )
			{
				if( m_pTradeData->pAccept == this )
				{
					if( m_pTradeData->AcpTradeData.ItemArray[byIndex].sItemID == 0 || 
						!m_CKitbag.HasItem( m_pTradeData->AcpTradeData.ItemArray[byIndex].byIndex ) )
					{
						return FALSE;
					}

					sItemID = m_CKitbag.GetID( m_pTradeData->AcpTradeData.ItemArray[byIndex].byIndex );
					dwBoatID = m_CKitbag.GetDBParam( enumITEMDBP_INST_ID, m_pTradeData->AcpTradeData.ItemArray[byIndex].byIndex );
					pOwner = this;
				}
				else if( m_pTradeData->pRequest == this )
				{
					if( m_pTradeData->ReqTradeData.ItemArray[byIndex].sItemID == 0 || 
						!m_CKitbag.HasItem( m_pTradeData->ReqTradeData.ItemArray[byIndex].byIndex ) )
					{
						return FALSE;
					}

					sItemID = m_CKitbag.GetID( m_pTradeData->ReqTradeData.ItemArray[byIndex].byIndex );
					dwBoatID = m_CKitbag.GetDBParam( enumITEMDBP_INST_ID, m_pTradeData->ReqTradeData.ItemArray[byIndex].byIndex );
					pOwner = this;
				}
				else
				{
					return FALSE;
				}
			}
		}
		else if( byType == mission::VIEW_CHARTRADE_OTHER )
		{
			if( this->m_pTradeData )
			{
				if( m_pTradeData->pAccept == this )
				{
					if( m_pTradeData->ReqTradeData.ItemArray[byIndex].sItemID == 0 || 
						!m_pTradeData->pRequest->m_CKitbag.HasItem( m_pTradeData->ReqTradeData.ItemArray[byIndex].byIndex ) )
					{
						return FALSE;
					}

					sItemID = m_pTradeData->pRequest->m_CKitbag.GetID( m_pTradeData->ReqTradeData.ItemArray[byIndex].byIndex );
					dwBoatID = m_pTradeData->pRequest->m_CKitbag.GetDBParam( enumITEMDBP_INST_ID, m_pTradeData->ReqTradeData.ItemArray[byIndex].byIndex );
					pOwner = m_pTradeData->pRequest;
				}
				else if( m_pTradeData->pRequest == this )
				{
					if( m_pTradeData->AcpTradeData.ItemArray[byIndex].sItemID == 0 || 
						!m_pTradeData->pAccept->m_CKitbag.HasItem( m_pTradeData->AcpTradeData.ItemArray[byIndex].byIndex ) )
					{
						return FALSE;
					}

					sItemID = m_pTradeData->pAccept->m_CKitbag.GetID( m_pTradeData->AcpTradeData.ItemArray[byIndex].byIndex );
					dwBoatID = m_pTradeData->pAccept->m_CKitbag.GetDBParam( enumITEMDBP_INST_ID, m_pTradeData->AcpTradeData.ItemArray[byIndex].byIndex );
					pOwner = m_pTradeData->pAccept;
				}
				else
				{
				}
			}
		}
		else
		{
			return FALSE;
		}

		CItemRecord* pItem = (CItemRecord*)GetItemRecordInfo( sItemID );
		if( pItem == NULL )
		{
			//SystemNotice( "ViewItemInfo:ID!Index = %d, ID = %d", byIndex, sItemID );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00107), byIndex, sItemID );
			return FALSE;
		}

		if( pItem->sType == enumItemTypeBoat )
		{
			return g_CharBoat.GetTradeBoatInfo( *this, *pOwner, dwBoatID );
		}
		else
		{
			//SystemNotice( "viewiteminfo:!Index[%d], ID[%d]", byIndex, sItemID );
			SystemNotice( RES_STRING(GM_CHARACTER_CPP_00108), byIndex, sItemID );
			return FALSE;
		}
	}

	return TRUE;
}

BOOL CCharacter::HasGuild()
{
	return GetGuildID() > 0 && GetGuildState() == emGldMembStatNormal;
}

void CCharacter::SetStallData( mission::CStallData* pData )
{
	if( GetPlayer() ) GetPlayer()->SetStallData( pData );
}

mission::CStallData* CCharacter::GetStallData()
{
	return GetPlayer() ? GetPlayer()->GetStallData() : NULL;
}

BYTE CCharacter::GetStallNum()
{
	if (!GetActControl(enumACTCONTROL_USE_MSKILL)) // 
		return 0;

	Char	chLv;

	SSkillGrid	*pSSkillCont = m_CSkillBag.GetSkillContByID(241);
	if (!pSSkillCont)
		chLv = 0;
	else
		chLv = pSSkillCont->chLv;

	return chLv * 6;
}

//add by jilinlee 2007/4/20
//
BOOL CCharacter::IsReadBook()
{
	return m_SReadBook.bIsReadState;
}
void CCharacter::SetReadBookState(bool bIsReadBook)
{
	m_SReadBook.bIsReadState = bIsReadBook;
	m_SReadBook.dwLastReadCallTick = 0;
}

void CCharacter::LogAssets(Char chLType)
{
	//char	*szLTypeStr[] = {"", "", "", "", "", ""};
	const char	*szLTypeStr[] = {
		RES_STRING(GM_CHARACTER_CPP_00109), 
		RES_STRING(GM_CHARACTER_CPP_00110),
		RES_STRING(GM_CHARACTER_CPP_00111), 
		RES_STRING(GM_CHARACTER_CPP_00112),
		RES_STRING(GM_CHARACTER_CPP_00113),
		RES_STRING(GM_CHARACTER_CPP_00114)};
	if (chLType < 0 || static_cast<size_t>(chLType) >= ArraySize(szLTypeStr))
		return;

	short	sItemNum = m_CKitbag.GetUseGridNum();
    short   sItemTmpNum = m_pCKitbagTmp ? m_pCKitbagTmp->GetUseGridNum() : 0;
	char kitbagLog[kKitbagLogBufferLen] = {};
	char kitbagTmpLog[kKitbagLogBufferLen] = {};
	if (_snprintf_s(kitbagLog, sizeof(kitbagLog), _TRUNCATE, "%d@", sItemNum) < 0 ||
		_snprintf_s(kitbagTmpLog, sizeof(kitbagTmpLog), _TRUNCATE, "%d@", sItemTmpNum) < 0)
	{
		return;
	}
	SItemGrid *pGridCont;
	CItemRecord *pCItem;
	for (short i = 0; i < sItemNum; i++)
	{
		pGridCont = m_CKitbag.GetGridContByNum(i);
		if (!pGridCont)
			continue;
		pCItem = GetItemRecordInfo(pGridCont->sID);
		if (!pCItem)
			continue;
		const size_t usedLen = strnlen_s(kitbagLog, sizeof(kitbagLog));
		if (usedLen >= sizeof(kitbagLog))
		{
			break;
		}
		if (_snprintf_s(kitbagLog + usedLen, sizeof(kitbagLog) - usedLen, _TRUNCATE, "%s[%d],%d;",
				pCItem->szName.c_str(), pGridCont->sID, pGridCont->sNum) < 0)
		{
			kitbagLog[usedLen] = '\0';
			break;
		}
	}
    for (short i = 0; m_pCKitbagTmp && i < sItemTmpNum; i++)
	{
		pGridCont = m_pCKitbagTmp->GetGridContByNum(i);
		if (!pGridCont)
			continue;
		pCItem = GetItemRecordInfo(pGridCont->sID);
		if (!pCItem)
			continue;
		const size_t usedLen = strnlen_s(kitbagTmpLog, sizeof(kitbagTmpLog));
		if (usedLen >= sizeof(kitbagTmpLog))
		{
			break;
		}
		if (_snprintf_s(kitbagTmpLog + usedLen, sizeof(kitbagTmpLog) - usedLen, _TRUNCATE, "%s[%d],%d;",
				pCItem->szName.c_str(), pGridCont->sID, pGridCont->sNum) < 0)
		{
			kitbagTmpLog[usedLen] = '\0';
			break;
		}
	}
	//LG("", "%s(%s)%s %u%s, %s.\n", GetLogName(), GetPlyMainCha()->GetLogName(), szLTypeStr[chLType], GetPlyMainCha()->getAttr(ATTR_GD), kitbagLog, kitbagTmpLog);
	ToLogService("common", "player {}({}), {} operator; coin {}, kitbag {}, Tempkitbag {}.", GetLogName(), GetPlyMainCha()->GetLogName(), szLTypeStr[chLType], GetPlyMainCha()->getAttr(ATTR_GD), kitbagLog, kitbagTmpLog);
}

bool CCharacter::SaveAssets(void)
{
	return game_db.SaveChaAssets(this);
}

int CCharacter::GetLotteryIssue()
{
	int issue;

	if(game_db.GetLotteryIssue(issue))
		return issue;

	return 0;
}

bool CCharacter::IsRangePoint(dbc::Long lPosX, dbc::Long lPosY, dbc::Long lDist)
{
	if (lDist < 0)
		return false;

	CCharacter* pCtrlCha = GetPlyCtrlCha();
	if (!pCtrlCha)
		return false;
	Point	CurPos = pCtrlCha->GetPos();
	__int64	llErr = static_cast<__int64>(100) * 100;

	__int64	llDistX = lPosX - CurPos.x;
	__int64 llDistY = lPosY - CurPos.y;
	__int64 llDistXY2 = llDistX * llDistX + llDistY * llDistY;
	const __int64 llDist = static_cast<__int64>(lDist);
	if (llDistXY2 > (llDist * llDist + llErr))
		return false;

	return true;
}

bool CCharacter::IsRangePoint2(dbc::Long lPosX, dbc::Long lPosY, dbc::Long lDistSq)
{
	CCharacter* pCtrlCha = GetPlyCtrlCha();
	if (!pCtrlCha)
		return false;
	Point	CurPos = pCtrlCha->GetPos();
	__int64	llErr = 0;

	__int64	llDistX = lPosX - CurPos.x;
	__int64 llDistY = lPosY - CurPos.y;
	__int64 llDistXY2 = llDistX * llDistX + llDistY * llDistY;
	if (llDistXY2 > (lDistSq + llErr))
		return false;

	return true;
}

void CCharacter::AddMasterCredit(long lCredit)
{
	unsigned long lMasterID = GetMasterDBID();

	if(lMasterID == 0)
	{
		return;
	}

	CPlayer *pMasterPly = g_pGameApp->GetPlayerByDBID(lMasterID);
	CCharacter *pMaster = NULL;
	if(pMasterPly)
	{
		pMaster = pMasterPly->GetMainCha();
	}

	if(!pMaster)
	{
		//game_db.AddCreditByDBID(lMasterID, lCredit);
		auto WtPk = net::msg::serialize(net::msg::MmAddCreditMessage{
			static_cast<int64_t>(lMasterID), static_cast<int64_t>(lCredit)
		});
		ReflectINFof(this, WtPk);
		return;
	}

	pMaster->SetCredit((long)pMaster->GetCredit() + lCredit);
	pMaster->SynAttr(enumATTRSYN_TASK);

	return;
}

unsigned long CCharacter::GetMasterDBID()
{
	return game_db.GetPlayerMasterDBID(GetPlayer());
}

void CCharacter::InitCheatX()
{
	m_sCheatX.dwInterval =  GetCheatInterval(0);
	m_sCheatX.dwLastTime = GetTickCount();
	m_sCheatX.Xerror = 0;
	m_sCheatX.Xnum.clear();
	m_sCheatX.Xtype = 1;
	m_sCheatX.Xright = 0;
	m_sCheatX.Xcount = 0;
	m_sCheatX.Xn = 2;
}

DWORD CCharacter::GetCheatInterval(int state)
{
	DWORD ret = 0;
	
	switch(state)
	{
	case 0://
		ret = 20 * kMillisecondsPerSecond + 100 * SecureRandomIntOrMin(0, kMillisecondsPerSecond, "GetCheatInterval.state0");
		break;
	case 1://
		ret = 65 * kMillisecondsPerSecond;
		break;
	case 3://
		ret = (m_sCheatX.Xn > 3) ? (40 * kMillisecondsPerMinute) : (60 * SecureRandomIntOrMin(0, kMillisecondsPerSecond, "GetCheatInterval.state3") + 10 * m_sCheatX.Xn * kMillisecondsPerMinute);
		break;
	default:
		ret = 20 * kMillisecondsPerSecond + 100 * SecureRandomIntOrMin(0, kMillisecondsPerSecond, "GetCheatInterval.default");
		break;
	}
	return ret;
}

void CCharacter::CheatRun(DWORD dwCurTime)
{
	if(dwCurTime - m_sCheatX.dwLastTime < m_sCheatX.dwInterval)
	{
		return;
	}

	switch(m_sCheatX.Xtype)
	{
	case 1://
		{
			if(GetStallData() || IsStoreEnable())
			{
				if(m_sCheatX.Xcount > 0)
				{
					m_sCheatX.dwInterval = GetCheatInterval(3);
				}
				else
				{
					m_sCheatX.dwInterval = GetCheatInterval(0);
				}
			}
			else
			{
				m_sCheatX.Xtype = 2;
				if (!g_pGameApp || !g_pGameApp->m_PicSet)
				{
					ToLogService("errors", LogLevel::Error, "CheatRun failed: captcha picture set is unavailable");
					return;
				}
				char buf[5];
				buf[0] = g_pGameApp->m_PicSet->RandGetID();
				buf[1] = g_pGameApp->m_PicSet->RandGetID();
				buf[2] = g_pGameApp->m_PicSet->RandGetID();
				buf[3] = g_pGameApp->m_PicSet->RandGetID();
				buf[4] = '\0';
				m_sCheatX.Xnum = buf;

				net::msg::McCheatCheckMessage msg;
				msg.count = 4;
				for(int i = 0; i < 4; i++)
				{
					CPicture *pPic = g_pGameApp->m_PicSet->GetPicture(buf[i]);
					if (!pPic)
					{
						ToLogService("errors", LogLevel::Error, "CheatRun failed: captcha picture not found, id={}", buf[i]);
						return;
					}
					net::msg::CheatPicture pic;
					uInt nSize = pPic->GetSize();
					for(int j = 0; (uInt)j < nSize; j++)
						pic.bytes.push_back(pPic->GetImgByte(j));
					msg.pictures.push_back(pic);
				}
				auto WtPk = net::msg::serialize(msg);
				ReflectINFof(this, WtPk);

				m_sCheatX.dwInterval = GetCheatInterval(1);
				m_sCheatX.Xcount++;
			}

			m_sCheatX.dwLastTime = dwCurTime;
		}
		break;

	case 2://
		{
			m_sCheatX.Xn = (m_sCheatX.Xn > 0) ? (m_sCheatX.Xn - 1) : 0;
			m_sCheatX.dwInterval = GetCheatInterval(3);
			m_sCheatX.dwLastTime = dwCurTime;
			m_sCheatX.Xerror++;
			m_sCheatX.Xright = 0;
			m_sCheatX.Xtype = 1;
			m_sCheatX.Xnum.clear();

			if(m_sCheatX.Xerror >= 3)
			{
				CheatConfirm();
			}
			else
			{
				//SystemNotice(",%d!", 3 - m_sCheatX.Xerror);
				SystemNotice(RES_STRING(GM_CHARACTER_CPP_00115), 3 - m_sCheatX.Xerror);
			}
		}
		break;

	default:
		{
			InitCheatX();
		}
		break;
	}
}

void CCharacter::CheatCheck(cChar *answer)
{
	if(m_sCheatX.Xtype != 2)
		return;

	if(!m_sCheatX.Xnum.empty() && !lstrcmpi(answer, m_sCheatX.Xnum.c_str()))
	{
		m_sCheatX.dwLastTime = GetTickCount();
		m_sCheatX.Xerror = 0;
		m_sCheatX.Xright++;
		m_sCheatX.Xnum.clear();
		m_sCheatX.Xtype = 1;
		m_sCheatX.Xn++;
		m_sCheatX.dwInterval = GetCheatInterval(3);

		if(m_sCheatX.Xcount > 1)
		{
			//
			g_luaAPI.Call("WGPrizeBegin", static_cast<CCharacter*>(this), (int)m_sCheatX.Xright);
		}
	}
	else
	{
		m_sCheatX.dwLastTime = GetTickCount();
		m_sCheatX.Xerror++;
		m_sCheatX.Xright = 0;
		m_sCheatX.Xnum.clear();
		m_sCheatX.Xtype = 1;
		m_sCheatX.Xn = (m_sCheatX.Xn > 0) ? (m_sCheatX.Xn - 1) : 0;
		m_sCheatX.dwInterval = GetCheatInterval(3);

		if(m_sCheatX.Xerror >= 3)
		{
			CheatConfirm();
		}
		else
		{
			//SystemNotice(",%d!", 3 - m_sCheatX.Xerror);
			SystemNotice(RES_STRING(GM_CHARACTER_CPP_00116), 3 - m_sCheatX.Xerror);
		}
	}
}

void CCharacter::CheatConfirm()
{
	if(IsStoreEnable())
	{
		m_sCheatX.dwLastTime = GetTickCount();
		m_sCheatX.Xright = 0;
		m_sCheatX.Xtype = 1;
		m_sCheatX.Xn = 2;
		m_sCheatX.dwInterval = GetCheatInterval(0);
	}
	else
	{
		//LG("Cheat", " %s ,!\n", GetName());
		ToLogService("players", LogLevel::Warning, "character {} use waigua,kick it!", GetName());

		GatePlayer *pGatePlyer = (GatePlayer *)GetPlayer();
		g_gmsvr->KickPlayer2(pGatePlyer);
		g_pGameApp->GoOutGame(GetPlayer(), true);
	}
}

bool IsPersistStateID(unsigned char uchStateID)
{
    int nPersCount = sizeof(g_Config.m_cSaveState) / sizeof(g_Config.m_cSaveState[0]);
    bool bFound = false;
    for (int i = 0; i < nPersCount; i++)
    {
        if (g_Config.m_cSaveState[i] == 0) continue;
        if (g_Config.m_cSaveState[i] == uchStateID)
        {
            bFound = true;
            break;
        }
    }
    return bFound;
}

// 
char* SStateData2String(CCharacter *pCCha, char *szSStateBuf, int nLen, char chSaveType)
{
	if (!pCCha || !szSStateBuf || nLen <= 0) return NULL;

	CSkillState *pSState = &pCCha->m_CSkillState;
	const size_t nBufCap = static_cast<size_t>(nLen);
	szSStateBuf[0] = '\0';

	if (_snprintf_s(szSStateBuf, nBufCap, _TRUNCATE, "%d", pSState->GetStateNum()) < 0)
		return NULL;

	SSkillStateUnit *pStateUnit;
	long	lOnTick, lOverTick;

	for (unsigned char i = 0; i < pSState->GetStateNum(); i++)
	{
		pStateUnit = pSState->GetSStateByNum(i);
		if (!pStateUnit)
			continue;

		lOnTick = pStateUnit->lOnTick;
		if (lOnTick <= 0)
			continue;

		lOverTick = (pStateUnit->ulLastTick - pStateUnit->ulStartTick) / kMillisecondsPerSecond;

		if (lOnTick > lOverTick)
			lOnTick -= lOverTick;
		else // 
			continue;

		if (chSaveType == enumSAVE_TYPE_OFFLINE) {
            if (!IsPersistStateID(pStateUnit->GetStateID())) 
				continue;
        }

		const size_t usedLen = strnlen_s(szSStateBuf, nBufCap);
		if (usedLen >= nBufCap)
		{
			return NULL;
		}
		if (_snprintf_s(szSStateBuf + usedLen, nBufCap - usedLen, _TRUNCATE, ";%d,%d,%d",
				pStateUnit->GetStateID(), pStateUnit->GetStateLv(), lOnTick) < 0)
		{
			szSStateBuf[usedLen] = '\0';
			return NULL;
		}
	}

	return szSStateBuf;
}

// 
bool String2SStateData(CCharacter *pCCha, std::string &strData)
{
	if (!pCCha)
		return false;

	std::string strList[SKILL_STATE_MAXID + 1];
	const short csSubNum = 3;
	std::string strSubList[csSubNum];
	int nSegNum = Util_ResolveTextLine(strData.c_str(), strList, SKILL_STATE_MAXID + 1, ';');
	if (nSegNum < 1)
		return false;

	if (Util_ResolveTextLine(strList[0].c_str(), strSubList, 3, ',') < 1)
		return false;
	int parsedStateNum = 0;
	if (!TryParseIntToken(strSubList[0], parsedStateNum) || parsedStateNum < 0 || parsedStateNum > SKILL_STATE_MAXID)
		return false;
	uChar	uchStateNum = static_cast<uChar>(parsedStateNum);
	if (nSegNum < static_cast<int>(uchStateNum) + 1)
		return false;
	uChar	uchStateID, uchStateLv;
	Long	lOnTick;

	short	sTCount;

	int nPersCount = sizeof(g_Config.m_cSaveState) / sizeof(g_Config.m_cSaveState[0]);
	time_t seconds;

	for (uChar i = 0; i < uchStateNum; i++)
	{
		sTCount = 0;
		if (Util_ResolveTextLine(strList[i + 1].c_str(), strSubList, csSubNum, ',') < csSubNum)
			return false;
		int parsedStateID = 0;
		int parsedStateLv = 0;
		int parsedOnTick = 0;
		if (!TryParseIntToken(strSubList[sTCount++], parsedStateID) ||
			!TryParseIntToken(strSubList[sTCount++], parsedStateLv) ||
			!TryParseIntToken(strSubList[sTCount++], parsedOnTick))
		{
			return false;
		}
		if (parsedStateID < 0 || parsedStateID > SKILL_STATE_MAXID ||
			parsedStateLv < 0 || parsedStateLv > UCHAR_MAX ||
			parsedOnTick < 0)
		{
			return false;
		}
		uchStateID = static_cast<uChar>(parsedStateID);
		uchStateLv = static_cast<uChar>(parsedStateLv);
		lOnTick = static_cast<Long>(parsedOnTick);
		if (uchStateID == 83)
			//fix Energy Shield
			//lOnTick = -1;
			lOnTick = 50000;

		for (int i = 0; i < nPersCount; i++)
		{
			if (g_Config.m_cSaveState[i] == 0)
				break;

			if (g_Config.m_cSaveState[i] == uchStateID)
			{
				seconds = time(NULL);
				if (seconds >= lOnTick)
					break;

				lOnTick = lOnTick - seconds;

			}
		}
		if (!g_pCSystemCha)
			return false;
		pCCha->AddSkillState(0, g_pCSystemCha->GetID(), g_pCSystemCha->GetHandle(), 0, 0, 0, uchStateID, uchStateLv, lOnTick, enumSSTATE_ADD_EQUALORLARGER, false);
	}

	return true;
}

bool Strin2SStateData(CCharacter *pCCha, std::string &strData)
{
	return String2SStateData(pCCha, strData);
}

//
char*	ChaExtendAttr2String(CCharacter *pCCha, char *szAttrBuf, int nLen)
{
	if (!pCCha || !szAttrBuf || nLen <= 0)
		return NULL;

	if (_snprintf_s(szAttrBuf, nLen, _TRUNCATE, "%d,%d,%d,%d,%d,%d,%d,%d,%d,%d",
						(int)pCCha->getAttr(ATTR_EXTEND0), (int)pCCha->getAttr(ATTR_EXTEND1), (int)pCCha->getAttr(ATTR_EXTEND2),
						(int)pCCha->getAttr(ATTR_EXTEND3), (int)pCCha->getAttr(ATTR_EXTEND4), (int)pCCha->getAttr(ATTR_EXTEND5),
						(int)pCCha->getAttr(ATTR_EXTEND6), (int)pCCha->getAttr(ATTR_EXTEND7), (int)pCCha->getAttr(ATTR_EXTEND8),
						(int)pCCha->getAttr(ATTR_EXTEND9)) < 0)
	{
		ToLogService("errors", "extend attr string format overflow, nLen={}", nLen);
		szAttrBuf[0] = '\0';
	}
	return szAttrBuf;
}

// 
bool		Strin2ChaExtendAttr(CCharacter *pCCha, std::string &strAttr)
{
	if (!pCCha || strAttr.length() < 19)
		return false;

	int val[10] = {};
	std::string_view attrView(strAttr);
	for (int i = 0; i < 10; i++)
	{
		const size_t separator = attrView.find(',');
		std::string_view token;
		if (i < 9)
		{
			if (separator == std::string_view::npos)
				return false;
			token = attrView.substr(0, separator);
			attrView.remove_prefix(separator + 1);
		}
		else
		{
			if (separator != std::string_view::npos)
				return false;
			token = attrView;
		}

		if (!TryParseIntToken(token, val[i]))
			return false;
	}

	for(int i=0;i<10;i++)
	{
		pCCha->setAttr(ATTR_COUNT_BASE10 + i, val[i]);
	}

	return true;
}

void CCharacter::SetIMP(int impVal, bool sync) {
	chaIMP = impVal < kMaxImpValue ? impVal : kMaxImpValue;
	if (sync) {
		//  :  IMP
		auto WtPk = net::msg::serialize(net::msg::McUpdateImpMessage{static_cast<int64_t>(chaIMP)});
		ReflectINFof(this, WtPk);
	}
}

void CCharacter::ItemUnlockRequest(const net::msg::CmItemUnlockAskMessage& msg)
{
	CCharacter* pMainCha = GetPlyMainCha();
	if (!pMainCha)
	{
		return;
	}

	CPlayer* pCPly = GetPlayer();
	if (!pCPly)
	{
		return;
	}
	CCharacter* pPlayerMainCha = pCPly->GetMainCha();
	if (!pPlayerMainCha)
	{
		return;
	}

	if (pMainCha->m_CKitbag.IsLock() || pMainCha->m_CKitbag.IsPwdLocked() ||
		pCPly->GetStallData() || pPlayerMainCha->GetTradeData()) {
		SystemNotice("Bag is currently locked.");
		return;
	}

	//NOTE: Sanitize password?
	const auto& input_password = msg.password;
	if (input_password.empty())
	{
		return;
	}


	CPlayer* pCply = pMainCha->GetPlayer();
	if (!pCply)
	{
		return;
	}
	const char* database_password = pCply->GetPassword();
	if (!database_password)
	{
		auto wpk = net::msg::serialize(net::msg::McItemUnlockAsrMessage{2});
		pMainCha->ReflectINFof(pMainCha, wpk);
		return;
	}
	const auto empty_password = database_password[0] == '\0';
	if (empty_password || !ConstantTimeEquals(input_password, database_password))
	{
		auto wpk = net::msg::serialize(net::msg::McItemUnlockAsrMessage{2});
		pMainCha->PopupNotice(RES_STRING(GM_CHARACTERPRL_CPP_00010));
		return;
	}


	const auto chPosType = static_cast<dbc::Char>(msg.slot);
	if (SItemGrid* item = pMainCha->m_CKitbag.GetGridContByID(chPosType); item) {
		if (CItemRecord* pCItemRec = GetItemRecordInfo(item->sID); pCItemRec) {
			if (CPlayer* pPlayer = pMainCha->GetPlayer(); pPlayer)
			{
				item->dwDBID = 0;
				this->m_CKitbag.SetChangeFlag();
				this->SynKitbagNew(enumSYN_KITBAG_SWITCH);
				auto wpk = net::msg::serialize(net::msg::McItemUnlockAsrMessage{1});
				this->ReflectINFof(pMainCha, wpk);
				return;
			}
		}
	}

	auto wpk = net::msg::serialize(net::msg::McItemUnlockAsrMessage{0});
	pMainCha->ReflectINFof(pMainCha, wpk);
}

float CCharacter::GetDropRate() {
	CPlayer* cPly = GetPlayer();
	float partyBonus = 1.0;
	float ampBonus = 1.0;
	float fairyBonus = 1.0;
	float globalRate = g_pGameApp->GetGlobalDropRate();

	if (!globalRate) {
		return 0;
	}

	if (cPly && cPly->HasTeam()) {
		partyBonus += 0.025 * (cPly->GetTeamMemberCnt()-1);
	}

	// Fortune Lot, Charmed Berry, Amplifier of Luck, Loveless Tear
	// Special Lucky Fruit
	// Super Lucky Fruit and Hi-Amplifier of Luck
	if (m_CSkillState.GetSStateByID(49)) {
		switch (m_CSkillState.GetSStateByID(49)->GetStateLv()) {
			case 1:
				ampBonus = 2.0;
				break;
			case 2:
				ampBonus = 2.5;
				break;
			case 3:
				ampBonus = 3.25;
				break;
			default:
				ampBonus = 1.0;
				break;
		}
	}
	
	SItemGrid* fairy = GetEquipItem(enumEQUIP_FAIRY);
	CItemRecord* fairyRecord = fairy ? GetItemRecordInfo(fairy->sID) : NULL;
	if (fairy && fairyRecord && fairyRecord->sType == enumItemTypePet && (m_CSkillState.HasState(173) || m_CSkillState.HasState(174))) {
		int fairyLv = fairy->GetAttr(ITEMATTR_VAL_STR) 
		+ fairy->GetAttr(ITEMATTR_VAL_CON) 
		+ fairy->GetAttr(ITEMATTR_VAL_AGI)
		+ fairy->GetAttr(ITEMATTR_VAL_DEX) 
		+ fairy->GetAttr(ITEMATTR_VAL_STA);
		
		// Fairy of Luck
		// Mordo Jr
		// Fairy of Luck
		// Angela Jr
		switch (fairy->sID) {
		case 231: 
			fairyBonus += fairyLv * 0.025;
			break;
		case 681:
			fairyBonus += fairyLv * 0.02;
			break;
		//case 7126:
		//	fairyBonus += 1.5;
		//	break;
		}
	}
	return partyBonus * ampBonus * fairyBonus * globalRate;
}

float CCharacter::GetExpRate() {
	CPlayer* cPly = GetPlayer();
	float ampBonus =   1.0;
	float fairyBonus = 1.0;
	float globalRate = g_pGameApp->GetGlobalExpRate();
	int partyCnt = 0;
	int shareCnt = 0;
	bool isTooFar = false;

	// Lambda definitions
	auto GetDistance = [&](CCharacter* p1, CCharacter* p2) -> long {
		if (!p1 || !p2) {
			return kPartyExpOutOfRange;
		}

		long x1 = p1->GetShape().centre.x;
		long y1 = p1->GetShape().centre.y;
		long x2 = p2->GetShape().centre.x;
		long y2 = p2->GetShape().centre.y;
		long dist = (long)sqrt(double((x1 - x2) * (x1 - x2) + (y1 - y2) * (y1 - y2)));
		return dist;
	};

	auto NoticeTooFar = [&] {
		isTooFar = true;
		SystemNotice("Party members are too far away to receive bonuses from Party EXP Fruit!");
	};

	if (!globalRate) {
		return 0;
	}

	if (cPly && cPly->HasTeam()) {
		partyCnt = shareCnt = cPly->GetTeamMemberCnt();
	}

	// Career Lot, Heaven's Berry, Amplifier of Strive, Mystical Fruit, Mini Amplifier of Strive
	// Hi-Amplifier of Strive, Super Mystic Fruit
	// Level Pushing Machine, Hairy Crab
	// Super Booster, Steamed Crab, Thruster of Mystic
	if (m_CSkillState.GetSStateByID(48)) {
		switch (m_CSkillState.GetSStateByID(48)->GetStateLv()) {
			case 1:
				ampBonus = 2.0;
				break;
			case 2:
				ampBonus = 2.5;
				break;
			case 3:
				ampBonus = 5.0;
				break;
			case 4:
				ampBonus = 10.0;
				break;
			default:
				ampBonus = 1.0;
				break;
		}
	}

	// Party EXP Fruit
	// Fine Magic Token Fruit
	if (m_CSkillState.HasState(127)) {
		for (int i = 0; i < partyCnt; i++) {
			CPlayer* pMember1 = g_pGameApp->GetPlayerByDBID(cPly->GetTeamMemberDBID(i));
			if (!pMember1) continue;
			CCharacter* pMemberCha1 = pMember1->GetCtrlCha();
			if (!pMemberCha1) {
				NoticeTooFar();
				continue;
			}
			for (int k = 0; k < partyCnt; k++) {
				// Main cha is not included as TeamMember, so check if he's near another members individually here
				if (GetDistance(pMemberCha1, this) > kPartyExpShareRange) {
					NoticeTooFar();
				}
				if (i == k) continue;
				CPlayer* pMember2 = g_pGameApp->GetPlayerByDBID(cPly->GetTeamMemberDBID(k));
				if (!pMember2) continue;
				CCharacter* pMemberCha2 = pMember2->GetCtrlCha();
				if (!pMemberCha2) {
					NoticeTooFar();
					continue;
				}
				if (GetDistance(pMemberCha1, pMemberCha2) > kPartyExpShareRange) {
					NoticeTooFar();
				}
			}
		}
		ampBonus *= isTooFar == true ? 1.0 : 1.5;
	}

	SItemGrid* fairy = GetEquipItem(enumEQUIP_FAIRY);
	CItemRecord* fairyRecord = fairy ? GetItemRecordInfo(fairy->sID) : NULL;
	if (fairy && fairyRecord && fairyRecord->sType == enumItemTypePet && (m_CSkillState.HasState(173) || m_CSkillState.HasState(174))) {
		int fairyLv = fairy->GetAttr(ITEMATTR_VAL_STR) 
		+ fairy->GetAttr(ITEMATTR_VAL_CON) 
		+ fairy->GetAttr(ITEMATTR_VAL_AGI) 
		+ fairy->GetAttr(ITEMATTR_VAL_DEX) 
		+ fairy->GetAttr(ITEMATTR_VAL_STA);
		
		// Fairy of Evil
		// Mordo Jr
		// Fairy of Evil
		// Angela Jr
		switch (fairy->sID) {
		case 237: 
			fairyBonus += fairyLv * 0.025;
			break;
		case 681:
			fairyBonus += fairyLv * 0.02;
			break;
		//case 7126:
		//	fairyBonus += 1.5;
		//	break;
		}
	}
	try {
		// Check how many members are receiving the EXP, and do not share with those outside the maximum lua range (4000)
		for (int i = 0; i < partyCnt; i++) {
			CPlayer* pMember = g_pGameApp->GetPlayerByDBID(cPly->GetTeamMemberDBID(i));
			// Check if this player is too far from any other party member. If he isn't, then we should not decrease shareCnt.
			// If he is, then decrease shareCnt, because the other player is already excluded from receiving EXP (this is done is lua side, CheckExpShare)
			CCharacter* pMemberCha = pMember ? pMember->GetMainCha() : NULL;
			if (!pMemberCha || GetDistance(pMemberCha, this) > kPartyExpShareRange) {
				shareCnt--;
			}
		}
	}
	catch (...) {
		ToLogService("common", "\nException handling: pMember was invalid\n partyCnt = {}", partyCnt);
	}
	switch (shareCnt) {
	case 0: return ampBonus * fairyBonus * globalRate * 1.0;
	case 1: return ampBonus * fairyBonus * globalRate * 0.9;
	case 2: return ampBonus * fairyBonus * globalRate * 0.85;
	case 3: return ampBonus * fairyBonus * globalRate * 0.80;
	case 4: return ampBonus * fairyBonus * globalRate * 0.75;
	}
	return ampBonus * fairyBonus * globalRate * 0.75;
}
