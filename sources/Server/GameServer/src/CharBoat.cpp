// CharBoat.cpp created by knight 2005.4.18
//---------------------------------------------------------
#include "stdafx.h"
#include "CharBoat.h"
#include <ShipSet.h>
#include <ShipRecordStore.h>
#include <ShipPartRecordStore.h>
#include "GameApp.h"
#include "GameDB.h"
#include "SubMap.h"
#include "lua_gamectrl.h"
#include "LuaAPI.h"
#include <random>

//---------------------------------------------------------
mission::CCharBoat g_CharBoat;

namespace mission {
	static const int kMinBoatPartRequest = -1;
	static const int64_t kMaxBoatPartRequest = 0x7fffffffLL;
	static const USHORT kInvalidPartId = USHORT(-1);
	static const char* kLogTagBuild = "[Build Boat]";
	static const char* kLogTagRollback = "[Rollback Boat]";

	static bool CopyBoatText(char* dest, size_t destSize, const char* src, const char* context, bool rejectTruncation = false)
	{
		if (dest == nullptr || destSize == 0)
		{
			ToLogService("errors", LogLevel::Error, "boat text copy failed: invalid destination, context={}", context);
			return false;
		}

		const errno_t copyResult = strncpy_s(dest, destSize, src ? src : "", _TRUNCATE);
		if (copyResult == STRUNCATE)
		{
			ToLogService("errors", LogLevel::Warning, "boat text truncated, context={}", context);
			if (rejectTruncation)
			{
				dest[0] = '\0';
				return false;
			}
			return true;
		}

		if (copyResult != 0)
		{
			dest[0] = '\0';
			ToLogService("errors", LogLevel::Error, "boat text copy failed, context={}", context);
			return false;
		}

		return true;
	}

	static bool ReadBoatPartRequest(int64_t value, int& out, const char* fieldName)
	{
		if (value < kMinBoatPartRequest || value > kMaxBoatPartRequest)
		{
			ToLogService("errors", LogLevel::Error,
						 "boat part request rejected: field={} value={} outside valid range [{}, {}]",
						 fieldName, value, kMinBoatPartRequest, kMaxBoatPartRequest);
			return false;
		}

		out = static_cast<int>(value);
		return true;
	}

	static bool SelectBoatPartIndex(int requested, USHORT count, BYTE& index, const char* partName, USHORT boatId)
	{
		if (count == 0)
		{
			ToLogService("errors", LogLevel::Error,
						 "boat part selection failed: empty {} options for boat ID[{}]", partName, boatId);
			return false;
		}

		if (count > 0xff)
		{
			ToLogService("errors", LogLevel::Error,
						 "boat part selection failed: too many {} options for BYTE index. boat ID[{}], count={}",
						 partName, boatId, count);
			return false;
		}

		// Изменено: отказ вместо неочевидного wrap-around (requested < 0 -> last)
		if (requested >= 0 && requested < count)
		{
			index = static_cast<BYTE>(requested);
			return true;
		}

		ToLogService("errors", LogLevel::Error,
					 "boat part selection failed: index {} out of range [0, {}] for boat ID[{}]",
					 requested, count - 1, boatId);
		return false;
	}

	static bool SelectBoatPart(const USHORT* parts, int requested, USHORT count, BYTE& index, USHORT& partId,
							   const char* partName, USHORT boatId)
	{
		if (parts == nullptr)
		{
			ToLogService("errors", LogLevel::Error,
						 "boat part selection failed: null {} part array for boat ID[{}]", partName, boatId);
			return false;
		}

		if (!SelectBoatPartIndex(requested, count, index, partName, boatId))
		{
			return false;
		}

		partId = parts[index];
		if (partId == kInvalidPartId)
		{
			ToLogService("errors", LogLevel::Error,
						 "boat part selection rejected: empty {} slot. boat ID[{}], index={}",
						 partName, boatId, index);
			return false;
		}

		return true;
	}

	static bool AddDwordChecked(DWORD& target, int32_t value, const char* fieldName, DWORD partId)
	{
		if (value > 0)
		{
			if (target > (DWORD(-1) - static_cast<DWORD>(value)))
			{
				ToLogService("errors", LogLevel::Error,
							 "boat attribute overflow: field={}, current={}, add={}, part_id={}",
							 fieldName, target, value, partId);
				return false;
			}
		}
		else if (value < 0)
		{
			if (target < static_cast<DWORD>(-value))
			{
				ToLogService("errors", LogLevel::Error,
							 "boat attribute underflow: field={}, current={}, add={}, part_id={}",
							 fieldName, target, value, partId);
				return false;
			}
		}

		return true;
	}

	static bool AddUshortChecked(USHORT& target, int32_t value, const char* fieldName, DWORD partId)
	{
		if (value > 0)
		{
			if (target > (USHORT(-1) - static_cast<USHORT>(value)))
			{
				ToLogService("errors", LogLevel::Error,
							 "boat attribute overflow: field={}, current={}, add={}, part_id={}",
							 fieldName, target, value, partId);
				return false;
			}
		}
		else if (value < 0)
		{
			if (target < static_cast<USHORT>(-value))
			{
				ToLogService("errors", LogLevel::Error,
							 "boat attribute underflow: field={}, current={}, add={}, part_id={}",
							 fieldName, target, value, partId);
				return false;
			}
		}

		return true;
	}

	static bool CanAccumulateShipPart(xShipBuildInfo& data, const xShipPartInfo& part, DWORD partId)
	{
		return AddDwordChecked(data.dwMoney, part.dwPrice, "dwMoney", partId) &&
			   AddDwordChecked(data.dwMinAttack, part.sMinAttack, "dwMinAttack", partId) &&
			   AddDwordChecked(data.dwMaxAttack, part.sMaxAttack, "dwMaxAttack", partId) &&
			   AddDwordChecked(data.dwCurEndure, part.sEndure, "dwCurEndure", partId) &&
			   AddDwordChecked(data.dwMaxEndure, part.sEndure, "dwMaxEndure", partId) &&
			   AddDwordChecked(data.dwSpeed, part.sSpeed, "dwSpeed", partId) &&
			   AddDwordChecked(data.dwDistance, part.sDistance, "dwDistance", partId) &&
			   AddDwordChecked(data.dwDefence, part.sDefence, "dwDefence", partId) &&
			   AddDwordChecked(data.dwCurSupply, part.sSupply, "dwCurSupply", partId) &&
			   AddDwordChecked(data.dwMaxSupply, part.sSupply, "dwMaxSupply", partId) &&
			   AddDwordChecked(data.dwConsume, part.sConsume, "dwConsume", partId) &&
			   AddDwordChecked(data.dwAttackTime, part.sTime, "dwAttackTime", partId);
	}

	static bool CanAccumulateShipPart(xShipAttrInfo& data, const xShipPartInfo& part, DWORD partId)
	{
		return AddDwordChecked(data.dwMoney, part.dwPrice, "dwMoney", partId) &&
			   AddDwordChecked(data.dwMinAttack, part.sMinAttack, "dwMinAttack", partId) &&
			   AddDwordChecked(data.dwMaxAttack, part.sMaxAttack, "dwMaxAttack", partId) &&
			   AddDwordChecked(data.dwCurEndure, part.sEndure, "dwCurEndure", partId) &&
			   AddDwordChecked(data.dwMaxEndure, part.sEndure, "dwMaxEndure", partId) &&
			   AddDwordChecked(data.dwSpeed, part.sSpeed, "dwSpeed", partId) &&
			   AddDwordChecked(data.dwDistance, part.sDistance, "dwDistance", partId) &&
			   AddDwordChecked(data.dwDefence, part.sDefence, "dwDefence", partId) &&
			   AddDwordChecked(data.dwCurSupply, part.sSupply, "dwCurSupply", partId) &&
			   AddDwordChecked(data.dwMaxSupply, part.sSupply, "dwMaxSupply", partId) &&
			   AddDwordChecked(data.dwAttackTime, part.sTime, "dwAttackTime", partId) &&
			   AddUshortChecked(data.sCapacity, part.sCapacity, "sCapacity", partId) &&
			   AddDwordChecked(data.dwResume, part.sResume, "dwResume", partId) &&
			   AddDwordChecked(data.dwConsume, part.sConsume, "dwConsume", partId) &&
			   AddDwordChecked(data.dwResist, part.sResist, "dwResist", partId) &&
			   AddDwordChecked(data.dwScope, part.sScope, "dwScope", partId) &&
			   AddDwordChecked(data.dwCannonSpeed, part.sCannonSpeed, "dwCannonSpeed", partId);
	}

	static bool ApplyShipPart(xShipBuildInfo& data, const xShipPartInfo& part, DWORD partId)
	{
		if (!CanAccumulateShipPart(data, part, partId))
		{
			return false;
		}

		data.dwMoney += part.dwPrice;
		data.dwMinAttack += part.sMinAttack;
		data.dwMaxAttack += part.sMaxAttack;
		data.dwCurEndure += part.sEndure;
		data.dwMaxEndure += part.sEndure;
		data.dwSpeed += part.sSpeed;
		data.dwDistance += part.sDistance;
		data.dwDefence += part.sDefence;
		data.dwCurSupply += part.sSupply;
		data.dwMaxSupply += part.sSupply;
		data.dwConsume += part.sConsume;
		data.dwAttackTime += part.sTime;
		return true;
	}

	static bool ApplyShipPart(xShipAttrInfo& data, const xShipPartInfo& part, DWORD partId)
	{
		if (!CanAccumulateShipPart(data, part, partId))
		{
			return false;
		}

		data.dwMoney += part.dwPrice;
		data.dwMinAttack += part.sMinAttack;
		data.dwMaxAttack += part.sMaxAttack;
		data.dwCurEndure += part.sEndure;
		data.dwMaxEndure += part.sEndure;
		data.dwSpeed += part.sSpeed;
		data.dwDistance += part.sDistance;
		data.dwDefence += part.sDefence;
		data.dwCurSupply += part.sSupply;
		data.dwMaxSupply += part.sSupply;
		data.dwAttackTime += part.sTime;
		data.sCapacity += part.sCapacity;
		data.dwResume += part.sResume;
		data.dwConsume += part.sConsume;
		data.dwResist += part.sResist;
		data.dwScope += part.sScope;
		data.dwCannonSpeed += part.sCannonSpeed;
		return true;
	}

	static int RandomBoatPartRequest(USHORT count)
	{
		if (count <= 1)
		{
			return 0;
		}

		static thread_local std::mt19937 generator(std::random_device{}());
		std::uniform_int_distribution<int> distribution(0, static_cast<int>(count) - 1);
		return distribution(generator);
	}

	static std::string* GetBoatSavedState()
	{
		return &GetChaStateScratch(EChaStateScratchSlot::Boat);
	}

	static void RollbackCreatedBoat(CCharacter& owner, CCharacter* boat, DWORD boatId, DWORD money)
	{
		if (money > 0)
		{
			owner.AddMoney(kLogTagRollback, money);
		}

		if (boatId != 0)
		{
			if (!game_db.SaveBoatDelTag(boatId, 1))
			{
				ToLogService("errors", LogLevel::Error,
							 "rollback created boat failed to mark DB row deleted. boat_id={}", boatId);
			}
		}

		if (boat)
		{
			boat->Free();
		}
		owner.SetBoat(NULL);
	}

	void CCharBoat::UpdateBoat(const BOAT_DATA& Data) {
	}

	void CCharBoat::GetBerthName(USHORT sBerthID, char szBerth[], USHORT sLen) {
		if (szBerth != nullptr && sLen > 0) {
			szBerth[0] = '\0';
		}

		auto berthName = g_luaAPI.CallR<std::string>("GetBerthData", static_cast<int>(sBerthID));
		if (berthName && sLen > 0) {
			CopyBoatText(szBerth, static_cast<size_t>(sLen), berthName->c_str(), "GetBerthName.szBerth");
		}
	}

	BOOL CCharBoat::BoatLimit(CCharacter& owner, USHORT sBoatID) {
		xShipInfo* pInfo = ShipRecordStore::Instance()->Get(sBoatID);
		if (pInfo == NULL) {
			//owner.SystemNotice( "ID[%d]!", sBoatID );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00042), sBoatID);
			return TRUE;
		}

		if (pInfo->sLvLimit > (USHORT)owner.getAttr(ATTR_LV)) {
			//owner.SystemNotice( "%d", pInfo->sLvLimit );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00043), pInfo->sLvLimit);
			return TRUE;
		}

		//
		if (pInfo->sNumPfLimit == 0 || pInfo->sPfLimit[0] == kInvalidPartId) {
			return FALSE;
		}

		std::string szData = RES_STRING(GM_CHARBOAT_CPP_00044);
		BOOL bRet = TRUE;
		USHORT sPf = (USHORT)owner.getAttr(ATTR_JOB);
		// Добавлена проверка границ массива sPfLimit (обычно размер 5 в PKO)
		for (BYTE i = 0; i < pInfo->sNumPfLimit && i < 5; i++) {
			if (pInfo->sPfLimit[i] == kInvalidPartId) {
				break;
			}
			szData += g_GetJobName(pInfo->sPfLimit[i]);
			if (pInfo->sPfLimit[i] == sPf) {
				bRet = FALSE;
			}
		}

		if (bRet) {
			owner.SystemNotice("%s", szData.c_str());
		}

		return bRet;
	}

	BOOL CCharBoat::SetPartData(CCharacter& boat, USHORT sTypeID, const BOAT_DATA& AttrInfo) {
		xShipInfo* pInfo = ShipRecordStore::Instance()->Get(AttrInfo.sBoat);
		if (pInfo == NULL) {
			//LG( "boat_error", "ID[%d]!", AttrInfo.sBoat );
			ToLogService("errors", LogLevel::Error, "set boat surface informationg,error information of boat  ID[{}]!",
						 AttrInfo.sBoat);
			return FALSE;
		}

		//
		xShipPartInfo* pData = ShipPartRecordStore::Instance()->Get(pInfo->sBody);
		if (pData == NULL) {
			//LG( "boat_error", "ID[%d]!", pInfo->sBody );
			ToLogService("errors", LogLevel::Error, "set boat surface informationg,error information of boat  ID[{}]!",
						 pInfo->sBody);
			return FALSE;
		}

		stNetChangeChaPart BoatPart{}; // Использование {} вместо memset
		BoatPart.sPosID = pInfo->sPosID;
		BoatPart.sBoatID = AttrInfo.sBoat;
		BoatPart.sHeader = AttrInfo.sHeader;
		BoatPart.sBody = AttrInfo.sBody;
		BoatPart.sEngine = AttrInfo.sEngine;
		BoatPart.sCannon = AttrInfo.sCannon;
		BoatPart.sEquipment = AttrInfo.sEquipment;

		BoatPart.sTypeID = sTypeID;
		boat.SetBoatLook(BoatPart);
		return TRUE;
	}

	BOOL CCharBoat::SyncAttr(CCharacter& owner, DWORD dwBoatID, USHORT sCmd, USHORT sBerthID,
							 const BOAT_SYNC_ATTR& AttrInfo) {
		xShipInfo* pInfo = ShipRecordStore::Instance()->Get(AttrInfo.sBoatID);
		if (pInfo == NULL) {
			//owner.SystemNotice( "ID[%d]!", AttrInfo.sBoatID );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00010), AttrInfo.sBoatID);
			return FALSE;
		}

		//
		xShipBuildInfo Data{}; // Использование {} вместо memset
		Data.dwMoney = 0;
		Data.dwMinAttack = pInfo->sMinAttack;
		Data.dwMaxAttack = pInfo->sMaxAttack;
		Data.dwCurEndure = pInfo->sEndure;
		Data.dwMaxEndure = pInfo->sEndure;
		Data.dwSpeed = pInfo->sSpeed;
		Data.dwDistance = pInfo->sDistance;
		Data.dwDefence = pInfo->sDefence;
		Data.dwCurSupply = pInfo->sSupply;
		Data.dwMaxSupply = pInfo->sSupply;
		Data.dwConsume = pInfo->sConsume;
		Data.dwAttackTime = pInfo->sTime;
		Data.sCapacity = pInfo->sCapacity;
		GetBerthName(sBerthID, Data.szBerth, BOAT_MAXSIZE_NAME);

		//  :
		net::msg::McBoatSyncAttrMessage boatMsg{};
		boatMsg.cmd = sCmd;
		boatMsg.boatId = dwBoatID;
		boatMsg.boatName = AttrInfo.szName;
		boatMsg.shipName = pInfo->szName;
		boatMsg.shipDesc = pInfo->szDesp;
		boatMsg.berthName = Data.szBerth;
		boatMsg.isUpdate = pInfo->byIsUpdate;

		xShipPartInfo* pData = ShipPartRecordStore::Instance()->Get(pInfo->sBody);
		if (pData == NULL) {
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00038), pInfo->sBody);
			return FALSE;
		}
		if (!ApplyShipPart(Data, *pData, pInfo->sBody)) {
			return FALSE;
		}

		boatMsg.body = {
			static_cast<int64_t>(pInfo->sPosID), static_cast<int64_t>(pData->dwModel), std::string(pData->szName)
		};

		if (pInfo->byIsUpdate) {
			boatMsg.hasUpdateParts = true;
			pData = ShipPartRecordStore::Instance()->Get(AttrInfo.sHeader);
			if (pData == NULL) {
				owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00039), AttrInfo.sHeader);
				return FALSE;
			}
			if (!ApplyShipPart(Data, *pData, AttrInfo.sHeader)) {
				return FALSE;
			}
			boatMsg.header = {
				static_cast<int64_t>(AttrInfo.byHeader), static_cast<int64_t>(pData->dwModel),
				std::string(pData->szName)
			};
			pData = ShipPartRecordStore::Instance()->Get(AttrInfo.sEngine);
			if (pData == NULL) {
				owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00040), AttrInfo.sEngine);
				return FALSE;
			}
			if (!ApplyShipPart(Data, *pData, AttrInfo.sEngine)) {
				return FALSE;
			}
			boatMsg.engine = {
				static_cast<int64_t>(AttrInfo.byEngine), static_cast<int64_t>(pData->dwModel),
				std::string(pData->szName)
			};
			for (int i = 0; i < BOAT_MAXNUM_MOTOR; i++) {
				xShipPartInfo* pMotorData = ShipPartRecordStore::Instance()->Get(pData->sMotor[i]);
				if (pMotorData == NULL) {
					boatMsg.motorModels[i] = 0;
				}
				else {
					if (!ApplyShipPart(Data, *pMotorData, pData->sMotor[i])) {
						return FALSE;
					}
					boatMsg.motorModels[i] = pMotorData->dwModel;
				}
			}
		}

		// Пушки и оборудование учитываются в характеристиках всегда, независимо от byIsUpdate
		pData = ShipPartRecordStore::Instance()->Get(AttrInfo.sCannon);
		if (pData == NULL) {
			boatMsg.cannonId = AttrInfo.byCannon;
			boatMsg.cannonName = RES_STRING(GM_CHARBOAT_CPP_00001);
		}
		else {
			if (!ApplyShipPart(Data, *pData, AttrInfo.sCannon)) {
				return FALSE;
			}
			boatMsg.cannonId = AttrInfo.byCannon;
			boatMsg.cannonName = pData->szName;
		}

		pData = ShipPartRecordStore::Instance()->Get(AttrInfo.sEquipment);
		if (pData == NULL) {
			boatMsg.equipmentId = 0;
			boatMsg.equipmentName = RES_STRING(GM_CHARBOAT_CPP_00002);
		}
		else {
			if (!ApplyShipPart(Data, *pData, AttrInfo.sEquipment)) {
				return FALSE;
			}
			boatMsg.equipmentId = AttrInfo.byEquipment;
			boatMsg.equipmentName = pData->szName;
		}

		boatMsg.money = Data.dwMoney;
		boatMsg.minAttack = Data.dwMinAttack;
		boatMsg.maxAttack = Data.dwMaxAttack;
		boatMsg.curEndure = Data.dwCurEndure;
		boatMsg.maxEndure = Data.dwMaxEndure;
		boatMsg.speed = Data.dwSpeed;
		boatMsg.distance = Data.dwDistance;
		boatMsg.defence = Data.dwDefence;
		boatMsg.curSupply = Data.dwCurSupply;
		boatMsg.maxSupply = Data.dwMaxSupply;
		boatMsg.consume = Data.dwConsume;
		boatMsg.attackTime = Data.dwAttackTime;
		boatMsg.boatCapacity = Data.sCapacity;

		auto packet = net::msg::serialize(boatMsg);
		owner.ReflectINFof(&owner, packet);
		return TRUE;
	}

	void CCharBoat::Cancel(CCharacter& owner) {
		CCharacter* pBoat = owner.GetBoat();
		if (pBoat) {
			pBoat->Free();
			owner.SetBoat(NULL);
			//owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00003));
		}
	}

	BOOL CCharBoat::Create(CCharacter& owner, USHORT sBoatID, USHORT sBerthID) {
		CPlayer* pPlayer = owner.GetPlayer();
		if (!pPlayer) {
			ToLogService("errors", LogLevel::Error, "Create boat failed: owner player is null. owner={}", owner.GetName());
			return FALSE;
		}

		if (pPlayer->IsLuanchOut()) {
			//owner.SystemNotice( "," );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00004));
			return FALSE;
		}

		if (owner.GetTradeData()) {
			//owner.SystemNotice( "," );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00005));
			return FALSE;
		}

		if (owner.GetStallData()) {
			//owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00006));
			return FALSE;
		}

		if (owner.m_CKitbag.IsLock() || !owner.GetActControl(enumACTCONTROL_ITEM_OPT)) {
			//owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00007));
			return FALSE;
		}

		if (owner.m_CKitbag.IsPwdLocked()) {
			//owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00008));
			return FALSE;
		}

		//add by ALLEN 2007-10-16
		if (owner.IsReadBook()) {
			//owner.SystemNotice("");
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00009));
			return FALSE;
		}

		xShipInfo* pInfo = ShipRecordStore::Instance()->Get(sBoatID);
		if (pInfo == NULL) {
			//owner.SystemNotice( "ID[%d]!", sBoatID );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00010), sBoatID);
			return FALSE;
		}

		if (owner.GetBoat()) {
			CCharacter* pExistingBoat = owner.GetBoat();
			if (pExistingBoat->getAttr(ATTR_BOAT_DBID) > 0) {
				ToLogService("errors", LogLevel::Error,
							 "Create boat rejected: owner already has persistent boat. owner={}, boat_dbid={}",
							 owner.GetName(), pExistingBoat->getAttr(ATTR_BOAT_DBID));
				owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00016));
				return FALSE;
			}

			pExistingBoat->Free();
			owner.SetBoat(NULL);
			//owner.SystemNotice( "ID[%d]", sBoatID );
			//return FALSE;
		}

		if (pPlayer->IsBoatFull()) {
			//owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00011));
			return FALSE;
		}

		if (owner.m_CKitbag.IsFull()) {
			//owner.BickerNotice( "" );
			owner.BickerNotice(RES_STRING(GM_CHARBOAT_CPP_00012));
			return FALSE;
		}

		CCharacter* pBoat = g_pGameApp->GetNewCharacter();
		if (pBoat == NULL) {
			//owner.SystemNotice( "!ID[%d]", sBoatID );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00013), sBoatID);
			return FALSE;
		}

		owner.SetBoat(pBoat);
		pBoat->setAttr(ATTR_BOAT_SHIP, sBoatID);
		pBoat->setAttr(ATTR_BOAT_BERTH, sBerthID);

		//
		BOAT_SYNC_ATTR AttrInfo{};
		BYTE byHeader = 0;
		BYTE byEngine = 0;
		BYTE byCannon = 0;
		BYTE byEquipment = 0;
		if (!SelectBoatPart(pInfo->sHeader, 0, pInfo->sNumHeader, byHeader, AttrInfo.sHeader, "header", sBoatID) ||
			!SelectBoatPart(pInfo->sEngine, 0, pInfo->sNumEngine, byEngine, AttrInfo.sEngine, "engine", sBoatID) ||
			!SelectBoatPart(pInfo->sCannon, 0, pInfo->sNumCannon, byCannon, AttrInfo.sCannon, "cannon", sBoatID) ||
			!SelectBoatPart(pInfo->sEquipment, 0, pInfo->sNumEquipment, byEquipment, AttrInfo.sEquipment, "equipment", sBoatID)) {
			pBoat->Free();
			owner.SetBoat(NULL);
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00014));
			return FALSE;
		}
		AttrInfo.byHeader = byHeader;
		AttrInfo.byEngine = byEngine;
		AttrInfo.byCannon = byCannon;
		AttrInfo.byEquipment = byEquipment;
		AttrInfo.sBoatID = sBoatID;

		if (!SyncAttr(owner, 0, CMD_MC_CREATEBOAT, sBerthID, AttrInfo)) {
			//
			pBoat->Free();
			owner.SetBoat(NULL);
			//owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00014));
			return FALSE;
		}
		return TRUE;
	}

	BOOL CCharBoat::GetBoatInfo(CCharacter& owner, DWORD dwBoatID) {
		CPlayer* pPlayer = owner.GetPlayer();
		if (!pPlayer) {
			return FALSE;
		}

		CCharacter* pBoat = pPlayer->GetBoat(dwBoatID);
		if (!pBoat) {
			//owner.SystemNotice( "ID[0x%X]", dwBoatID );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00015), dwBoatID);
			return FALSE;
		}

		BOAT_SYNC_ATTR AttrInfo{};
		CopyBoatText(AttrInfo.szName, sizeof(AttrInfo.szName), pBoat->GetName(), "GetBoatInfo.AttrInfo.szName");
		AttrInfo.sHeader = (USHORT)pBoat->getAttr(ATTR_BOAT_HEADER);
		AttrInfo.sEngine = (USHORT)pBoat->getAttr(ATTR_BOAT_ENGINE);
		AttrInfo.sCannon = (USHORT)pBoat->getAttr(ATTR_BOAT_CANNON);
		AttrInfo.sEquipment = (USHORT)pBoat->getAttr(ATTR_BOAT_PART);
		AttrInfo.sBoatID = (USHORT)pBoat->getAttr(ATTR_BOAT_SHIP);
		USHORT sBerthID = (USHORT)pBoat->getAttr(ATTR_BOAT_BERTH);

		return SyncAttr(owner, pBoat->GetID(), CMD_MC_BOATINFO, sBerthID, AttrInfo);
	}

	BOOL CCharBoat::GetTradeBoatInfo(CCharacter& viewer, CCharacter& owner, DWORD dwBoatID) {
		CPlayer* pPlayer = owner.GetPlayer();
		if (!pPlayer) {
			return FALSE;
		}

		CCharacter* pBoat = pPlayer->GetBoat(dwBoatID);
		if (!pBoat) {
			//owner.SystemNotice( "ID[0x%X]", dwBoatID );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00015), dwBoatID);
			return FALSE;
		}

		BOAT_SYNC_ATTR AttrInfo{};
		CopyBoatText(AttrInfo.szName, sizeof(AttrInfo.szName), pBoat->GetName(), "GetTradeBoatInfo.AttrInfo.szName");
		AttrInfo.sHeader = (USHORT)pBoat->getAttr(ATTR_BOAT_HEADER);
		AttrInfo.sEngine = (USHORT)pBoat->getAttr(ATTR_BOAT_ENGINE);
		AttrInfo.sCannon = (USHORT)pBoat->getAttr(ATTR_BOAT_CANNON);
		AttrInfo.sEquipment = (USHORT)pBoat->getAttr(ATTR_BOAT_PART);
		AttrInfo.sBoatID = (USHORT)pBoat->getAttr(ATTR_BOAT_SHIP);
		USHORT sBerthID = (USHORT)pBoat->getAttr(ATTR_BOAT_BERTH);

		return SyncAttr(viewer, pBoat->GetID(), CMD_MC_BOATINFO, sBerthID, AttrInfo);
	}

	BOOL CCharBoat::Update(CCharacter& owner, const net::msg::CmUpdateBoatMessage& msg) {
		CCharacter* pBoat = owner.GetBoat();
		if (!pBoat) {
			//owner.SystemNotice( "Update:" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00016));
			return FALSE;
		}
		int szHeader = 0;
		int szEngine = 0;
		int szCannon = 0;
		int szEquipment = 0;
		if (!ReadBoatPartRequest(msg.header, szHeader, "header") ||
			!ReadBoatPartRequest(msg.engine, szEngine, "engine") ||
			!ReadBoatPartRequest(msg.cannon, szCannon, "cannon") ||
			!ReadBoatPartRequest(msg.equipment, szEquipment, "equipment")) {
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00010), (USHORT)pBoat->getAttr(ATTR_BOAT_SHIP));
			return FALSE;
		}

		USHORT sBoatID = (USHORT)pBoat->getAttr(ATTR_BOAT_SHIP);
		USHORT sBerthID = (USHORT)pBoat->getAttr(ATTR_BOAT_BERTH);
		xShipInfo* pInfo = ShipRecordStore::Instance()->Get(sBoatID);
		if (pInfo == NULL) {
			//owner.SystemNotice( "ID[%d]!", sBoatID );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00010), sBoatID);
			return FALSE;
		}

		USHORT sHeader, sEngine, sCannon, sEquipment;
		BYTE byHeader = 0;
		BYTE byEngine = 0;
		BYTE byCannon = 0;
		BYTE byEquipment = 0;
		if (pInfo->byIsUpdate) {
			if (!SelectBoatPart(pInfo->sHeader, szHeader, pInfo->sNumHeader, byHeader, sHeader, "header", sBoatID) ||
				!SelectBoatPart(pInfo->sEngine, szEngine, pInfo->sNumEngine, byEngine, sEngine, "engine", sBoatID)) {
				owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00010), sBoatID);
				return FALSE;
			}
		}
		else {
			if (!SelectBoatPart(pInfo->sHeader, 0, pInfo->sNumHeader, byHeader, sHeader, "header", sBoatID) ||
				!SelectBoatPart(pInfo->sEngine, 0, pInfo->sNumEngine, byEngine, sEngine, "engine", sBoatID)) {
				owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00010), sBoatID);
				return FALSE;
			}
		}

		if (!SelectBoatPart(pInfo->sCannon, szCannon, pInfo->sNumCannon, byCannon, sCannon, "cannon", sBoatID) ||
			!SelectBoatPart(pInfo->sEquipment, szEquipment, pInfo->sNumEquipment, byEquipment, sEquipment, "equipment", sBoatID)) {
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00010), sBoatID);
			return FALSE;
		}

		BOAT_SYNC_ATTR AttrInfo{};
		AttrInfo.byHeader = byHeader;
		AttrInfo.sHeader = sHeader;
		AttrInfo.byEngine = byEngine;
		AttrInfo.sEngine = sEngine;
		AttrInfo.byCannon = byCannon;
		AttrInfo.sCannon = sCannon;
		AttrInfo.byEquipment = byEquipment;
		AttrInfo.sEquipment = sEquipment;
		AttrInfo.sBoatID = sBoatID;

		return SyncAttr(owner, 0, CMD_MC_UPDATEBOAT, sBerthID, AttrInfo);
	}

	BOOL CCharBoat::MakeBoat(CCharacter& owner, const net::msg::CmCreateBoatMessage& msg) {
		CPlayer* pPlayer = owner.GetPlayer();
		if (!pPlayer) {
			ToLogService("errors", LogLevel::Error, "MakeBoat failed: owner player is null. owner={}", owner.GetName());
			return FALSE;
		}

		if (pPlayer->IsLuanchOut()) {
			//owner.SystemNotice( "," );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00004));
			return FALSE;
		}

		if (owner.GetTradeData()) {
			//owner.SystemNotice( "," );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00005));
			return FALSE;
		}

		if (owner.GetStallData()) {
			//owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00006));
			return FALSE;
		}

		if (owner.m_CKitbag.IsLock() || !owner.GetActControl(enumACTCONTROL_ITEM_OPT)) {
			//owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00007));
			return FALSE;
		}

		if (owner.m_CKitbag.IsPwdLocked()) {
			//owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00008));
			return FALSE;
		}

		//add by ALLEN 2007-10-16
		if (owner.IsReadBook()) {
			// owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00009));
			return FALSE;
		}

		CCharacter* pBoat = owner.GetBoat();
		if (!pBoat) {
			//owner.SystemNotice( "MakeBoat:" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00017));
			return FALSE;
		}

		if (owner.m_CKitbag.IsFull()) {
			pBoat->Free();
			owner.SetBoat(NULL);
			//owner.BickerNotice( "" );
			owner.BickerNotice(RES_STRING(GM_CHARBOAT_CPP_00012));
			return FALSE;
		}

		//
		if (pPlayer->IsBoatFull()) {
			pBoat->Free();
			owner.SetBoat(NULL);
			//owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00019));
			return FALSE;
		}

		BOAT_DATA Data{};
		const std::string& pszData = msg.boat;
		if (!pszData.empty()) {
			if (!CopyBoatText(Data.szName, sizeof(Data.szName), pszData.c_str(), "MakeBoat.Data.szName", true)) {
				pBoat->Free();
				owner.SetBoat(NULL);
				owner.BickerNotice(RES_STRING(GM_CHARBOAT_CPP_00020), BOAT_MAXSIZE_MINNAME, BOAT_MAXSIZE_BOATNAME - 1);
				return FALSE;
			}
			size_t nLen = strlen(Data.szName);
			if (nLen < BOAT_MAXSIZE_MINNAME || nLen >= BOAT_MAXSIZE_BOATNAME) {
				pBoat->Free();
				owner.SetBoat(NULL);
				//owner.BickerNotice( "%d-%d", BOAT_MAXSIZE_MINNAME, BOAT_MAXSIZE_BOATNAME - 1 );
				owner.BickerNotice(RES_STRING(GM_CHARBOAT_CPP_00020), BOAT_MAXSIZE_MINNAME, BOAT_MAXSIZE_BOATNAME - 1);
				return FALSE;
			}

			//
			if (!IsValidName(pszData) || !CTextFilter::IsLegalText(CTextFilter::NAME_TABLE, pszData)) {
				pBoat->Free();
				owner.SetBoat(NULL);
				//owner.BickerNotice( "%s", pszData );
				owner.BickerNotice(RES_STRING(GM_CHARBOAT_CPP_00021), pszData.c_str());
				return FALSE;
			}
		}
		else {
			pBoat->Free();
			owner.SetBoat(NULL);
			//owner.SystemNotice( "%s", owner.GetName() );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00022), owner.GetName());
			//LG( "boat_error", "%s", owner.GetName() );
			ToLogService("errors", LogLevel::Error, "character{} pass unlawful character pointer", owner.GetName());
			return FALSE;
		}

		int szHeader = 0;
		int szEngine = 0;
		int szCannon = 0;
		int szEquipment = 0;
		if (!ReadBoatPartRequest(msg.header, szHeader, "header") ||
			!ReadBoatPartRequest(msg.engine, szEngine, "engine") ||
			!ReadBoatPartRequest(msg.cannon, szCannon, "cannon") ||
			!ReadBoatPartRequest(msg.equipment, szEquipment, "equipment")) {
			pBoat->Free();
			owner.SetBoat(NULL);
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00023));
			return FALSE;
		}

		Data.dwOwnerID = pPlayer->GetDBChaId();
		Data.sBoat = (USHORT)pBoat->getAttr(ATTR_BOAT_SHIP);
		Data.sBerth = (USHORT)pBoat->getAttr(ATTR_BOAT_BERTH);
		xShipInfo* pInfo = ShipRecordStore::Instance()->Get(Data.sBoat);
		if (pInfo == NULL) {
			pBoat->Free();
			owner.SetBoat(NULL);
			//owner.SystemNotice( "ID[%d]!", Data.sBoat );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00010), Data.sBoat);
			return FALSE;
		}

		Data.sCapacity = pInfo->sCapacity;
		Data.sBody = pInfo->sBody;
		BYTE byHeader = 0;
		BYTE byEngine = 0;
		BYTE byCannon = 0;
		BYTE byEquipment = 0;
		if (pInfo->byIsUpdate) {
			if (!SelectBoatPart(pInfo->sHeader, szHeader, pInfo->sNumHeader, byHeader, Data.sHeader, "header", Data.sBoat) ||
				!SelectBoatPart(pInfo->sEngine, szEngine, pInfo->sNumEngine, byEngine, Data.sEngine, "engine", Data.sBoat) ||
				!SelectBoatPart(pInfo->sCannon, szCannon, pInfo->sNumCannon, byCannon, Data.sCannon, "cannon", Data.sBoat) ||
				!SelectBoatPart(pInfo->sEquipment, szEquipment, pInfo->sNumEquipment, byEquipment, Data.sEquipment, "equipment", Data.sBoat)) {
				pBoat->Free();
				owner.SetBoat(NULL);
				owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00023));
				return FALSE;
			}
		}
		else {
			if (pInfo->sNumHeader > 0 && pInfo->sHeader[0] != kInvalidPartId) {
				Data.sHeader = pInfo->sHeader[0];
			}
			if (pInfo->sNumEngine > 0 && pInfo->sEngine[0] != kInvalidPartId) {
				Data.sEngine = pInfo->sEngine[0];
			}
			if (pInfo->sNumCannon > 0 && pInfo->sCannon[0] != kInvalidPartId) {
				Data.sCannon = pInfo->sCannon[0];
			}
			if (pInfo->sNumEquipment > 0 && pInfo->sEquipment[0] != kInvalidPartId) {
				Data.sEquipment = pInfo->sEquipment[0];
			}
		}

		//
		xShipAttrInfo Info{};
		if (!GetData(owner, pInfo->byIsUpdate, Data, Info)) {
			pBoat->Free();
			owner.SetBoat(NULL);
			//owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00023));
			return FALSE;
		}

		if (Info.dwMoney > 0 && !owner.TakeMoney(kLogTagBuild, Info.dwMoney)) {
			pBoat->Free();
			owner.SetBoat(NULL);
			//owner.SystemNotice( "%s%d", pInfo->szName, Info.dwMoney );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00024), pInfo->szName, Info.dwMoney);
			return FALSE;
		}

		DWORD dwBoatID = 0;
		if (!game_db.Create(dwBoatID, Data)) {
			if (Info.dwMoney > 0) {
				owner.AddMoney(kLogTagRollback, Info.dwMoney);
			}
			pBoat->Free();
			owner.SetBoat(NULL);
			//owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00025));
			return FALSE;
		}

		pBoat->m_CKitbag.SetCapacity(Data.sCapacity);

		// ID
		pBoat->setAttr(ATTR_CHATYPE, enumCHACTRL_PLAYER);
		pBoat->setAttr(ATTR_BOAT_DBID, dwBoatID);
		pBoat->setAttr(ATTR_BOAT_DIECOUNT, 0);
		pBoat->setAttr(ATTR_BOAT_ISDEAD, 0);

		pBoat->setAttr(ATTR_BOAT_HEADER, Data.sHeader);
		pBoat->setAttr(ATTR_BOAT_BODY, Data.sBody);
		pBoat->setAttr(ATTR_BOAT_ENGINE, Data.sEngine);
		pBoat->setAttr(ATTR_BOAT_CANNON, Data.sCannon);
		pBoat->setAttr(ATTR_BOAT_PART, Data.sEquipment);

		pBoat->SetName(Data.szName);
		pBoat->setAttr(ATTR_LV, 1);

		//
		pBoat->SetCat(pInfo->sCharID);
		CChaRecord* pRec = GetChaRecordInfo(pInfo->sCharID);
		if (pRec == NULL) {
			//owner.SystemNotice( "ID[%d]", pInfo->sCharID );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00028), pInfo->sCharID);
			RollbackCreatedBoat(owner, pBoat, dwBoatID, Info.dwMoney);
			return FALSE;
		}
		pBoat->m_pCChaRecord = pRec;
		pBoat->m_CChaAttr.Init(pInfo->sCharID, FALSE);
		pBoat->SetID(g_pGameApp->m_Ident.GetID());
		pBoat->SetRadius(pBoat->m_pCChaRecord->sRadii);
		pBoat->SetShip(g_pGameApp->m_CabinHeap.Get());
		pBoat->setAttr(ATTR_CHATYPE, enumCHACTRL_PLAYER);
		pBoat->EnrichSkillBag();

		if (!SetPartData(*pBoat, pInfo->sCharID, Data)) {
			RollbackCreatedBoat(owner, pBoat, dwBoatID, Info.dwMoney);
			//owner.SystemNotice( "!ID[%d]", Data.sBoat );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00029), Data.sBoat);
			return FALSE;
		}

		if (!SetBoatAttr(owner, *pBoat, *pInfo, Data)) {
			RollbackCreatedBoat(owner, pBoat, dwBoatID, Info.dwMoney);
			//owner.SystemNotice( "" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00030));
			return FALSE;
		}

		pBoat->SetPlayer(pPlayer);
		if (!game_db.SaveBoat(*pBoat, enumSAVE_TYPE_TIMER)) {
			//owner.SystemNotice( "%s%s", owner.GetName(), pBoat->GetName() );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00031), owner.GetName(), pBoat->GetName());
			//LG( "boat_error", "%s%s", owner.GetName(), pBoat->GetName() );
			ToLogService("errors", LogLevel::Error, "character{} boat {} temporary data memory failed", owner.GetName(),
						 pBoat->GetName());
		}

		//
		SItemGrid SGridCont;
		SGridCont.sID = pInfo->sItemID;
		SGridCont.sNum = 1;
		owner.ItemInstance(enumITEM_INST_TASK, &SGridCont);
		SGridCont.lDBParam[enumITEMDBP_INST_ID] = dwBoatID;

		//
		owner.m_CKitbag.SetChangeFlag(false);
		Short sPushPos = defKITBAG_DEFPUSH_POS;
		Short sPushRet = owner.KbPushItem(false, false, &SGridCont, sPushPos);
		if (sPushRet == enumKBACT_ERROR_LOCK) //
		{
			RollbackCreatedBoat(owner, pBoat, dwBoatID, Info.dwMoney);
			//owner.BickerNotice( "" );
			owner.BickerNotice(RES_STRING(GM_CHARBOAT_CPP_00026));
			return FALSE;
		}
		else if (sPushRet == enumKBACT_ERROR_PUSHITEMID) //
		{
			RollbackCreatedBoat(owner, pBoat, dwBoatID, Info.dwMoney);
			//owner.BickerNotice( "" );
			owner.BickerNotice(RES_STRING(GM_CHARBOAT_CPP_00027));
			return FALSE;
		}
		else if (sPushRet == enumKBACT_ERROR_FULL) //
		{
			RollbackCreatedBoat(owner, pBoat, dwBoatID, Info.dwMoney);
			//owner.BickerNotice( "" );
			owner.BickerNotice(RES_STRING(GM_CHARBOAT_CPP_00012));
			return FALSE;
		}
		else if (sPushRet != enumKBACT_SUCCESS)
		{
			RollbackCreatedBoat(owner, pBoat, dwBoatID, Info.dwMoney);
			owner.BickerNotice(RES_STRING(GM_CHARBOAT_CPP_00027));
			return FALSE;
		}

		if (!pPlayer->AddBoat(*pBoat)) {
			// Исправлено: Экономическая безопасность. Возврат денег только если предмет лодки БЫЛ удален.
			if (owner.KbPopItem(false, false, &SGridCont, sPushPos) == enumKBACT_SUCCESS) {
				RollbackCreatedBoat(owner, pBoat, dwBoatID, Info.dwMoney);
			} else {
				ToLogService("errors", LogLevel::Error,
							 "CRITICAL: MakeBoat rollback failed to remove boat item. Money not returned to prevent dupe. owner={}, boat_id={}, pos={}",
							 owner.GetName(), dwBoatID, sPushPos);
				RollbackCreatedBoat(owner, pBoat, dwBoatID, 0); // Удаляем лодку, но деньги НЕ возвращаем
			}
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00032));
			return FALSE;
		}

		owner.SynKitbagNew(enumSYN_KITBAG_SYSTEM);

		//
		owner.SetBoat(NULL);

		Char szLogName[defLOG_NAME_LEN] = "";
		if (_snprintf_s(szLogName, sizeof(szLogName), _TRUNCATE, "Cha-%s+%u", pBoat->GetName(), pBoat->GetID()) < 0)
		{
			szLogName[0] = '\0';
		}
		pBoat->SetLogName(szLogName);

		return TRUE;
	}

	BOOL CCharBoat::SetBoatAttr(CCharacter& owner, CCharacter& boat, const xShipInfo& ShipInfo, const BOAT_DATA& Data,
								bool bFromFile, bool bLoadState, const std::string* pSavedState) {
		//
		xShipAttrInfo Info{};
		Info.dwMinAttack = ShipInfo.sMinAttack;
		Info.dwMaxAttack = ShipInfo.sMaxAttack;
		Info.dwCurEndure = ShipInfo.sEndure;
		Info.dwMaxEndure = ShipInfo.sEndure;
		Info.dwSpeed = ShipInfo.sSpeed;
		Info.dwDistance = ShipInfo.sDistance;
		Info.dwDefence = ShipInfo.sDefence;
		Info.dwCurSupply = ShipInfo.sSupply;
		Info.dwMaxSupply = ShipInfo.sSupply;
		Info.dwAttackTime = ShipInfo.sTime;
		Info.sCapacity = ShipInfo.sCapacity;

		Info.dwResume = ShipInfo.sResume;
		Info.dwConsume = ShipInfo.sConsume;
		Info.dwResist = ShipInfo.sResist;
		Info.dwScope = ShipInfo.sScope;
		Info.dwCannonSpeed = ShipInfo.sCannonSpeed;

		//
		if (!GetData(owner, ShipInfo.byIsUpdate, Data, Info)) {
			return FALSE;
		}

		boat.setAttr(ATTR_BMNATK, Info.dwMinAttack);
		boat.setAttr(ATTR_BMXATK, Info.dwMaxAttack);
		if (bFromFile) {
			boat.setAttr(ATTR_HP, Info.dwCurEndure);
			boat.setAttr(ATTR_BMXHP, Info.dwMaxEndure);
			boat.setAttr(ATTR_SP, Info.dwMaxSupply);
			boat.setAttr(ATTR_BMXSP, Info.dwMaxSupply);
		}

		if (boat.getAttr(ATTR_HP) < 0) {
			//LG( "boatattr_error", "SetBoatAttr:HPHP = %d", boat.getAttr( ATTR_HP ) );
			ToLogService("errors", LogLevel::Error,
						 "SetBoatAttr: boat currently HP value errorautomatism resumeHP = {}", boat.getAttr(ATTR_HP));
			boat.setAttr(ATTR_HP, 1);
		}

		if (boat.getAttr(ATTR_SP) < 0) {
			//LG( "boatattr_error", "SetBoatAttr:SPSP = %d", boat.getAttr( ATTR_SP ) );
			ToLogService("errors", LogLevel::Error,
						 "SetBoatAttr: boat currently SP value errorautomatism resumeSP = {}", boat.getAttr(ATTR_SP));
			boat.setAttr(ATTR_SP, 1);
		}

		if (boat.getAttr(ATTR_BMXSP) <= 1 || boat.getAttr(ATTR_BMXHP) <= 1) {
			ToLogService("errors", LogLevel::Error, "SetBoatAttr: boat max HP or SP value error, MXHP = {}, MXSP = {}",
						 boat.getAttr(ATTR_BMXHP), boat.getAttr(ATTR_BMXSP));
			boat.setAttr(ATTR_BMXSP, Info.dwMaxSupply);
			boat.setAttr(ATTR_BMXHP, Info.dwMaxEndure);
		}

		boat.setAttr(ATTR_BMSPD, Info.dwSpeed);
		boat.setAttr(ATTR_BADIS, Info.dwDistance);
		boat.setAttr(ATTR_BDEF, Info.dwDefence);
		boat.setAttr(ATTR_BASPD, Info.dwAttackTime);
		boat.m_CKitbag.SetCapacity(Info.sCapacity);

		boat.setAttr(ATTR_BOAT_PRICE, Info.dwMoney);
		boat.setAttr(ATTR_BHREC, Info.dwResume);
		boat.setAttr(ATTR_BSREC, Info.dwConsume);
		boat.setAttr(ATTR_BOAT_CRANGE, Info.dwScope);
		boat.setAttr(ATTR_BOAT_CSPD, Info.dwCannonSpeed);
		boat.setAttr(ATTR_BASPD, Info.dwAttackTime);

		if (bLoadState) {
			if (pSavedState == nullptr) {
				pSavedState = GetBoatSavedState();
			}
			if (pSavedState == nullptr) {
				return FALSE;
			}
			std::string savedState = *pSavedState;
			if (!String2SStateData(&boat, savedState)) {
				ToLogService("errors", LogLevel::Error,
							 "SetBoatAttr failed to restore boat skill state. owner={}, boat={}",
							 owner.GetName(), boat.GetName());
				return FALSE;
			}
		}

		if (!g_luaAPI.IsReady("SetBoatAttr")) {
			ToLogService("errors", LogLevel::Warning,
						 "SetBoatAttr skipped Ship_ExAttrCheck: Lua API state is null. owner={}, boat={}",
						 owner.GetName(), boat.GetName());
		}
		else if (!g_luaAPI.Call("Ship_ExAttrCheck", &owner, &boat)) {
			ToLogService("errors", LogLevel::Warning,
						 "SetBoatAttr skipped failed Ship_ExAttrCheck. owner={}, boat={}",
						 owner.GetName(), boat.GetName());
		}

		return TRUE;
	}

	// chType01
	BOOL CCharBoat::LoadBoat(CCharacter& owner, char chType) {
		CPlayer* pPlayer = owner.GetPlayer();
		if (!pPlayer) {
			ToLogService("errors", LogLevel::Error, "LoadBoat failed: owner player is null. owner={}", owner.GetName());
			return FALSE;
		}

		USHORT sNum = owner.m_CKitbag.GetUseGridNum();
		SItemGrid* pGridCont;
		for (int i = 0; i < sNum; i++) {
			pGridCont = owner.m_CKitbag.GetGridContByNum(i);
			if (pGridCont) {
				CItemRecord* pItem = GetItemRecordInfo(pGridCont->sID);
				if (!pItem) {
					/*owner.SystemNotice( "%s%dID[%d]", owner.GetName(),
						pGridCont->sID );*/
					owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00033), owner.GetName(),
									   pGridCont->sID);
					continue;
				}

				if (pItem->sType == enumItemTypeBoat) {
					if (!CreateBoat(owner, pGridCont->GetDBParam(enumITEMDBP_INST_ID), chType)) {
						ToLogService("errors", LogLevel::Error,
									 "LoadBoat skipped failed boat. owner={}, boat_dbid={}",
									 owner.GetName(), pGridCont->GetDBParam(enumITEMDBP_INST_ID));
						continue;
					}
					if (pPlayer->IsBoatFull()) {
						return TRUE;
					}
				}
			}
		}
		return TRUE;
	}

	CCharacter* CCharBoat::SummonBoat(USHORT sBoatID) {
		CCharacter* pBoat = g_pGameApp->GetNewCharacter();
		if (pBoat == NULL) {
			//LG( "monsterboat_error", "!" );
			ToLogService("errors", LogLevel::Error, "when character online,loading boat and assign memory failed ");
			return NULL;
		}

		pBoat->setAttr(ATTR_BOAT_DBID, 0); // Изменено: 0 вместо -1 (sentinel для отсутствия в БД)
		pBoat->setAttr(ATTR_CHATYPE, enumCHACTRL_MONS);

		BOAT_DATA Info{};
		// Info.sBerth = (USHORT)pBoat->getAttr( ATTR_BOAT_BERTH );
		Info.sBoat = sBoatID;

		//
		xShipInfo* pInfo = ShipRecordStore::Instance()->Get(Info.sBoat);
		if (pInfo == NULL) {
			//LG( "monsterboat_error", "ID[%d]!", Info.sBoat );
			ToLogService("errors", LogLevel::Error, "craete boat failed , error information of boat ID[{}]!",
						 Info.sBoat);
			pBoat->Free();
			return NULL;
		}
		pBoat->SetName(pInfo->szName);

		BYTE byIndex = 0;
		Info.sHeader = 0;
		if (pInfo->sNumHeader > 0) {
			if (!SelectBoatPart(pInfo->sHeader, RandomBoatPartRequest(pInfo->sNumHeader),
								pInfo->sNumHeader, byIndex, Info.sHeader, "header", sBoatID)) {
				pBoat->Free();
				return NULL;
			}
		}
		Info.sBody = pInfo->sBody;

		byIndex = 0;
		Info.sEngine = 0;
		if (pInfo->sNumEngine > 0) {
			if (!SelectBoatPart(pInfo->sEngine, RandomBoatPartRequest(pInfo->sNumEngine),
								pInfo->sNumEngine, byIndex, Info.sEngine, "engine", sBoatID)) {
				pBoat->Free();
				return NULL;
			}
		}

		byIndex = 0;
		Info.sCannon = 0;
		if (pInfo->sNumCannon > 0) {
			if (!SelectBoatPart(pInfo->sCannon, RandomBoatPartRequest(pInfo->sNumCannon),
								pInfo->sNumCannon, byIndex, Info.sCannon, "cannon", sBoatID)) {
				pBoat->Free();
				return NULL;
			}
		}

		byIndex = 0;
		Info.sEquipment = 0;
		if (pInfo->sNumEquipment > 0) {
			if (!SelectBoatPart(pInfo->sEquipment, RandomBoatPartRequest(pInfo->sNumEquipment),
								pInfo->sNumEquipment, byIndex, Info.sEquipment, "equipment", sBoatID)) {
				pBoat->Free();
				return NULL;
			}
		}

		//
		CChaRecord* pRec = GetChaRecordInfo(pInfo->sCharID);
		if (pRec == NULL) {
			//LG( "monsterboat_error", "ID[%d]", pInfo->sCharID );
			ToLogService("errors", LogLevel::Error, "create boatcannot get efficiency attribute informationID[{}]",
						 pInfo->sCharID);
			pBoat->Free();
			return NULL;
		}
		pBoat->m_pCChaRecord = pRec;

		//LG( "monsterboat_init", "%s", pBoat->GetName() );
		ToLogService("common", "succeed loading boat{}", pBoat->GetName());

		//
		xShipAttrInfo Data{};
		Data.dwMinAttack = pInfo->sMinAttack;
		Data.dwMaxAttack = pInfo->sMaxAttack;
		Data.dwCurEndure = pInfo->sEndure;
		Data.dwMaxEndure = pInfo->sEndure;
		Data.dwSpeed = pInfo->sSpeed;
		Data.dwDistance = pInfo->sDistance;
		Data.dwDefence = pInfo->sDefence;
		Data.dwCurSupply = pInfo->sSupply;
		Data.dwMaxSupply = pInfo->sSupply;
		Data.dwAttackTime = pInfo->sTime;
		Data.sCapacity = pInfo->sCapacity;

		Data.dwResume = pInfo->sResume;
		Data.dwResist = pInfo->sResist;
		Data.dwScope = pInfo->sScope;
		Data.dwCannonSpeed = pInfo->sCannonSpeed;

		//
		if (!GetData(*pBoat, pInfo->byIsUpdate, Info, Data)) {
			pBoat->Free();
			return NULL;
		}

		pBoat->setAttr(ATTR_BMNATK, Data.dwMinAttack);
		pBoat->setAttr(ATTR_BMXATK, Data.dwMaxAttack);
		pBoat->setAttr(ATTR_HP, Data.dwCurEndure);
		pBoat->setAttr(ATTR_BMXHP, Data.dwMaxEndure);
		pBoat->setAttr(ATTR_BMSPD, Data.dwSpeed);
		pBoat->setAttr(ATTR_BADIS, Data.dwDistance);
		pBoat->setAttr(ATTR_BDEF, Data.dwDefence);
		pBoat->setAttr(ATTR_SP, Data.dwCurSupply);
		pBoat->setAttr(ATTR_BMXSP, Data.dwMaxSupply);
		pBoat->setAttr(ATTR_BASPD, Data.dwAttackTime);
		pBoat->m_CKitbag.SetCapacity(Data.sCapacity);

		pBoat->setAttr(ATTR_BOAT_PRICE, Data.dwMoney);
		pBoat->setAttr(ATTR_BHREC, Data.dwResume);
		pBoat->setAttr(ATTR_BSREC, Data.dwConsume);
		pBoat->setAttr(ATTR_BOAT_CRANGE, Data.dwScope);
		pBoat->setAttr(ATTR_BOAT_CSPD, Data.dwCannonSpeed);
		pBoat->setAttr(ATTR_BASPD, Data.dwAttackTime);

		return pBoat;
	}

	// chType012
	BOOL CCharBoat::CreateBoat(CCharacter& owner, DWORD dwBoatID, char chType) {
		CPlayer* pPlayer = owner.GetPlayer();
		if (!pPlayer) {
			ToLogService("errors", LogLevel::Error, "CreateBoat failed: owner player is null. owner={}", owner.GetName());
			return FALSE;
		}

		CCharacter* pBoat = g_pGameApp->GetNewCharacter();
		if (pBoat == NULL) {
			//owner.SystemNotice( "!" );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00034));
			//LG( "boat_error", "%sID[%d]!", owner.GetName(), dwBoatID );
			ToLogService("errors", LogLevel::Error,
						 "character {} go up loading boat and assign boatID[{}]memory failed!", owner.GetName(),
						 dwBoatID);
			return FALSE;
		}
		pBoat->setAttr(ATTR_BOAT_DBID, dwBoatID);
		pBoat->setAttr(ATTR_CHATYPE, enumCHACTRL_PLAYER);

		std::string boatSavedState;
		if (!game_db.GetBoat(*pBoat, pPlayer->GetDBChaId(), chType == 1 ? &boatSavedState : nullptr)) {
			pBoat->Free();
			//owner.SystemNotice( "%sID[%d]", owner.GetName(), dwBoatID );
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00035), owner.GetName(), dwBoatID);
			//LG( "boat_error", "%sID[%d]\n", owner.GetName(), dwBoatID );
			ToLogService("errors", LogLevel::Error, "get character {} boat ID[{}]DB data failed", owner.GetName(),
						 dwBoatID);
			return FALSE;
		}

		BOAT_DATA Info{};
		// Info.sBerth = (USHORT)pBoat->getAttr( ATTR_BOAT_BERTH );
		Info.sBoat = (USHORT)pBoat->getAttr(ATTR_BOAT_SHIP);
		Info.sHeader = (USHORT)pBoat->getAttr(ATTR_BOAT_HEADER);
		Info.sBody = (USHORT)pBoat->getAttr(ATTR_BOAT_BODY);
		Info.sEngine = (USHORT)pBoat->getAttr(ATTR_BOAT_ENGINE);
		Info.sCannon = (USHORT)pBoat->getAttr(ATTR_BOAT_CANNON);
		Info.sEquipment = (USHORT)pBoat->getAttr(ATTR_BOAT_PART);

		//
		xShipInfo* pInfo = ShipRecordStore::Instance()->Get(Info.sBoat);
		if (pInfo == NULL) {
			pBoat->Free();
			/*owner.SystemNotice( "ID[%d]!", Info.sBoat );
			ToLogService("common", "ID[{}]!", Info.sBoat);*/
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00010), Info.sBoat);
			ToLogService("errors", LogLevel::Error, "create boat failederror information of boat ID[{}]!", Info.sBoat);
			return FALSE;
		}

		//
		pBoat->SetCat(pInfo->sCharID);
		CChaRecord* pRec = GetChaRecordInfo(pInfo->sCharID);
		if (pRec == NULL) {
			pBoat->Free();
			/*owner.SystemNotice( "ID[%d]", pInfo->sCharID );
			ToLogService("common", "ID[{}]", pInfo->sCharID);*/
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00028), pInfo->sCharID);
			ToLogService("errors", LogLevel::Error, "create boat,cannot get efficiency attribute informationID[{}]",
						 pInfo->sCharID);
			return FALSE;
		}
		pBoat->m_pCChaRecord = pRec;
		pBoat->m_CChaAttr.Init(pInfo->sCharID, FALSE);
		pBoat->SetID(g_pGameApp->m_Ident.GetID());
		pBoat->SetRadius(pBoat->m_pCChaRecord->sRadii);
		pBoat->SetShip(g_pGameApp->m_CabinHeap.Get());
		pBoat->setAttr(ATTR_CHATYPE, enumCHACTRL_PLAYER);
		pBoat->EnrichSkillBag();

		if (!SetPartData(*pBoat, pInfo->sCharID, Info)) {
			pBoat->Free();
			/*owner.SystemNotice( "!ID[%d]", Info.sBoat );
			ToLogService("common", "!ID[{}]", Info.sBoat);*/
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00029), Info.sBoat);
			ToLogService("errors", LogLevel::Error, "create boat failed,set boat surface data failed!ID[{}]",
						 Info.sBoat);
			return FALSE;
		}

		bool bBoatState = false;
		if (chType == 1)
			bBoatState = true;
		else
			pBoat->m_CSkillState.Reset();
		if (!SetBoatAttr(owner, *pBoat, *pInfo, Info, false, bBoatState,
						 bBoatState ? &boatSavedState : nullptr)) {
			pBoat->Free();
			/*owner.SystemNotice( "" );
			ToLogService("common", "{},{}ID[{}]player", owner.GetName(), pBoat->GetName(), dwBoatID);*/
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00030));
			ToLogService("errors", LogLevel::Error,
						 "set character {} boat attribute failed,boat{}ID[{}] to character player data information failed",
						 owner.GetName(), pBoat->GetName(), dwBoatID);
			return FALSE;
		}

		if (!pPlayer->AddBoat(*pBoat)) {
			pBoat->Free();
			/*owner.SystemNotice( "%sID[%d]%splayer",
				pBoat->GetName(), dwBoatID, owner.GetName() );
			ToLogService("common", "{}ID[{}]{}player", pBoat->GetName(), dwBoatID, owner.GetName());*/
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00036),
							   pBoat->GetName(), dwBoatID, owner.GetName());
			ToLogService("errors", LogLevel::Error, "add boat{}ID[{}] to character {} player data information failed",
						 pBoat->GetName(), dwBoatID, owner.GetName());
			return FALSE;
		}

		/*owner.SystemNotice( "%d%s", owner.GetPlayer()->GetNumBoat(),
			pBoat->GetName() );*/
		owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00037), pPlayer->GetNumBoat(),
						   pBoat->GetName());

		Char szLogName[defLOG_NAME_LEN] = "";
		if (_snprintf_s(szLogName, sizeof(szLogName), _TRUNCATE, "Cha-%s+%u", pBoat->GetName(), pBoat->GetID()) < 0)
		{
			szLogName[0] = '\0';
		}
		pBoat->SetLogName(szLogName);

		return TRUE;
	}

	BOOL CCharBoat::GetData(CCharacter& owner, BYTE byIsUpdate, const BOAT_DATA& Info, xShipAttrInfo& Data) {
		xShipPartInfo* pData = ShipPartRecordStore::Instance()->Get(Info.sBody);
		if (pData == NULL) {
			owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00038), Info.sBody);
			ToLogService("errors", LogLevel::Error, "create boat failederror information of hull ID[{}]!", Info.sBody);
			return FALSE;
		}
		if (!ApplyShipPart(Data, *pData, Info.sBody)) {
			return FALSE;
		}

		if (byIsUpdate) {
			pData = ShipPartRecordStore::Instance()->Get(Info.sHeader);
			if (pData == NULL) {
				owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00039), Info.sHeader);
				ToLogService("errors", LogLevel::Error, "create boat failederror information of fore ID[{}]!",
							 Info.sHeader);
				return FALSE;
			}
			if (!ApplyShipPart(Data, *pData, Info.sHeader)) {
				return FALSE;
			}

			pData = ShipPartRecordStore::Instance()->Get(Info.sEngine);
			if (pData == NULL) {
				owner.SystemNotice(RES_STRING(GM_CHARBOAT_CPP_00040), Info.sEngine);
				ToLogService("errors", LogLevel::Error, "create boat failederror information of boat drive ID[{}]!",
							 Info.sEngine);
				return FALSE;
			}
			if (!ApplyShipPart(Data, *pData, Info.sEngine)) {
				return FALSE;
			}
			for (int i = 0; i < BOAT_MAXNUM_MOTOR; i++) {
				xShipPartInfo* pMotorData = ShipPartRecordStore::Instance()->Get(pData->sMotor[i]);
				if (pMotorData == NULL) {
					break;
				}
				if (!ApplyShipPart(Data, *pMotorData, pData->sMotor[i])) {
					return FALSE;
				}
			}
		}

		pData = ShipPartRecordStore::Instance()->Get(Info.sCannon);
		if (pData != NULL) {
			if (!ApplyShipPart(Data, *pData, Info.sCannon)) {
				return FALSE;
			}
		}

		pData = ShipPartRecordStore::Instance()->Get(Info.sEquipment);
		if (pData != NULL) {
			if (!ApplyShipPart(Data, *pData, Info.sEquipment)) {
				return FALSE;
			}
		}

		return TRUE;
	}
}
