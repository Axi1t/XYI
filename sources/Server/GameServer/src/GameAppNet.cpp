#include "Stdafx.h"
#include "GameApp.h"
#include "GameAppNet.h"
#include "CommandMessages.h"
#include "SubMap.h"
#include "MapEntry.h"
#include "GameDB.h"
#include "LuaAPI.h"

#include <algorithm>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <optional>
#include <vector>

using namespace std;

extern std::string g_strLogName;

namespace {

constexpr int64_t kMaxNetworkStringLength = 4096;
constexpr int64_t kMaxNoticeStringLength = 2048;
constexpr int64_t kMaxMapEntryScriptLines = 0;
constexpr int kMaxMapEntryPacketBytes = 64 * 1024;

enum class InterServerSourceRole : int64_t {
	GameServer = INTERSERVER_SOURCE_GAMESERVER,
	GroupServer = INTERSERVER_SOURCE_GROUPSERVER,
	GateServer = INTERSERVER_SOURCE_GATESERVER,
};

struct InterServerSourceContext {
	InterServerSourceRole role;
	int64_t sourceId = 0;
};

const char* InterServerRoleName(InterServerSourceRole role) {
	switch (role) {
	case InterServerSourceRole::GameServer:
		return "GameServer";
	case InterServerSourceRole::GroupServer:
		return "GroupServer";
	case InterServerSourceRole::GateServer:
		return "GateServer";
	default:
		return "Unknown";
	}
}

std::optional<InterServerSourceRole> ParseInterServerRole(int64_t rawRole) {
	switch (rawRole) {
	case INTERSERVER_SOURCE_GAMESERVER:
		return InterServerSourceRole::GameServer;
	case INTERSERVER_SOURCE_GROUPSERVER:
		return InterServerSourceRole::GroupServer;
	case INTERSERVER_SOURCE_GATESERVER:
		return InterServerSourceRole::GateServer;
	default:
		return std::nullopt;
	}
}

std::optional<InterServerSourceContext> ReadInterServerSourceContext(
	net::RPacket& pkt,
	unsigned short cmd,
	const char* context) {
	try {
		const int64_t rawMagic = pkt.ReverseReadInt64();
		const int64_t rawRole = pkt.ReverseReadInt64();
		const int64_t rawSourceId = pkt.ReverseReadInt64();

		if (rawMagic != INTERSERVER_AUTH_MAGIC) {
			ToLogService("network", LogLevel::Warning,
				"{}: rejected cmd={} without valid inter-server auth trailer, magic={}",
				context, static_cast<int>(cmd), rawMagic);
			return std::nullopt;
		}

		auto role = ParseInterServerRole(rawRole);
		if (!role) {
			ToLogService("network", LogLevel::Warning,
				"{}: rejected cmd={} with unknown inter-server source role {}",
				context, static_cast<int>(cmd), rawRole);
			return std::nullopt;
		}

		if (rawSourceId < 0) {
			ToLogService("network", LogLevel::Warning,
				"{}: rejected cmd={} with invalid inter-server source id {}",
				context, static_cast<int>(cmd), rawSourceId);
			return std::nullopt;
		}

		return InterServerSourceContext{*role, rawSourceId};
	} catch (const std::exception& ex) {
		ToLogService("errors", LogLevel::Error,
			"{}: failed to read inter-server auth trailer, cmd={}, reason={}",
			context, static_cast<int>(cmd), ex.what());
		return std::nullopt;
	}
}

bool IsInterServerRoleAllowed(
	const InterServerSourceContext& source,
	std::initializer_list<InterServerSourceRole> allowedRoles) {
	for (InterServerSourceRole allowedRole : allowedRoles) {
		if (source.role == allowedRole)
			return true;
	}
	return false;
}

bool RequireInterServerRole(
	const InterServerSourceContext& source,
	unsigned short cmd,
	const char* context,
	std::initializer_list<InterServerSourceRole> allowedRoles) {
	if (IsInterServerRoleAllowed(source, allowedRoles))
		return true;

	ToLogService("network", LogLevel::Warning,
		"{}: rejected cmd={} from inter-server source role={}, sourceId={}",
		context, static_cast<int>(cmd), InterServerRoleName(source.role), source.sourceId);
	return false;
}

/// AUD-011: Safer alternative to ToPointer + IsPlayerBoundToGate.
/// Returns the player ONLY if playerPtr matches a node in the gate's player list.
/// This prevents blind pointer dereference from network input.
CPlayer* TryFindPlayerInGate(const GateServer* gate, std::uintptr_t playerPtr) {
	if (!gate || playerPtr == 0)
		return nullptr;
	// Quick sanity check before iterating. The final trust decision is list membership.
	if (playerPtr % alignof(void*) != 0)
		return nullptr;

	return dynamic_cast<CPlayer*>(gate->FindPlayerByAddress(playerPtr));
}

bool IsPlayerBoundToGate(const GateServer* gate, const CPlayer* candidate) {
	return gate && candidate && gate->ContainsPlayer(candidate);
}

bool RequireValidGate(const GateServer* gate, const char* context) {
	if (!gate || !const_cast<GateServer*>(gate)->IsValid()) {
		ToLogService("network", LogLevel::Warning, "{}: invalid gate", context);
		return false;
	}
	return true;
}

bool RequirePositiveDwordAmount(int64_t value, const char* context) {
	if (value <= 0 || value > static_cast<int64_t>((std::numeric_limits<DWORD>::max)())) {
		ToLogService("errors", LogLevel::Error, "{}: invalid money amount {}", context, value);
		return false;
	}
	return true;
}

bool RequirePositiveLongAmount(int64_t value, const char* context) {
	if (value <= 0 || value > static_cast<int64_t>((std::numeric_limits<long>::max)())) {
		ToLogService("errors", LogLevel::Error, "{}: invalid amount {}", context, value);
		return false;
	}
	return true;
}

bool RequireValidDbId(int64_t value, const char* context) {
	if (value <= 0 || value > static_cast<int64_t>((std::numeric_limits<DWORD>::max)())) {
		ToLogService("errors", LogLevel::Error, "{}: invalid character db id {}", context, value);
		return false;
	}
	return true;
}

bool RequireDwordRange(int64_t value, const char* context, const char* fieldName) {
	if (value < 0 || value > static_cast<int64_t>((std::numeric_limits<DWORD>::max)())) {
		ToLogService("errors", LogLevel::Error, "{}: field '{}' out of DWORD range: {}",
			context, fieldName, value);
		return false;
	}
	return true;
}

bool RequireIntRange(int64_t value, const char* context, const char* fieldName) {
	if (value < static_cast<int64_t>((std::numeric_limits<int>::min)()) ||
		value > static_cast<int64_t>((std::numeric_limits<int>::max)())) {
		ToLogService("errors", LogLevel::Error, "{}: field '{}' out of int range: {}",
			context, fieldName, value);
		return false;
	}
	return true;
}

bool RequireNetworkPointerRange(int64_t value, const char* context, const char* fieldName) {
	if (value <= 0 || static_cast<uint64_t>(value) > static_cast<uint64_t>((std::numeric_limits<std::uintptr_t>::max)())) {
		ToLogService("errors", LogLevel::Error, "{}: field '{}' is not a valid pointer-sized value",
			context, fieldName);
		return false;
	}
	return true;
}

bool IsStringWithinLimit(const std::string& value, size_t maxLen, const char* context, const char* fieldName) {
	if (value.size() > maxLen) {
		ToLogService("errors", LogLevel::Error, "{}: field '{}' too long: {} > {}",
			context, fieldName, value.size(), maxLen);
		return false;
	}
	return true;
}

bool RequireLongRange(int64_t value, const char* context, const char* fieldName) {
	if (value < static_cast<int64_t>((std::numeric_limits<Long>::min)()) ||
		value > static_cast<int64_t>((std::numeric_limits<Long>::max)())) {
		ToLogService("errors", LogLevel::Error, "{}: field '{}' out of range: {}", context, fieldName, value);
		return false;
	}
	return true;
}

bool RequireShortRange(int64_t value, const char* context, const char* fieldName) {
	if (value < static_cast<int64_t>((std::numeric_limits<Short>::min)()) ||
		value > static_cast<int64_t>((std::numeric_limits<Short>::max)())) {
		ToLogService("errors", LogLevel::Error, "{}: field '{}' out of range: {}", context, fieldName, value);
		return false;
	}
	return true;
}

bool RequireNonNegativeShortRange(int64_t value, const char* context, const char* fieldName) {
	if (value < 0 || value > static_cast<int64_t>((std::numeric_limits<Short>::max)())) {
		ToLogService("errors", LogLevel::Error, "{}: field '{}' out of range: {}", context, fieldName, value);
		return false;
	}
	return true;
}

std::unique_lock<std::recursive_mutex> LockPlayerCommand(CPlayer* player, const char* context)
{
	(void)context;
	if (!player)
		return {};

	return std::unique_lock<std::recursive_mutex>(player->GetCommandMutex());
}

std::unique_lock<std::recursive_mutex> LockCharacterCommand(CCharacter* character, const char* context)
{
	return LockPlayerCommand(character ? character->GetPlayer() : nullptr, context);
}

std::vector<std::unique_lock<std::recursive_mutex>> LockPlayerCommands(CPlayer** players, int count, const char* context)
{
	(void)context;
	std::vector<CPlayer*> orderedPlayers;
	if (players && count > 0)
	{
		orderedPlayers.reserve(static_cast<size_t>(count));
		for (int i = 0; i < count; ++i)
		{
			CPlayer* player = players[i];
			if (!player)
				continue;
			if (std::find(orderedPlayers.begin(), orderedPlayers.end(), player) == orderedPlayers.end())
				orderedPlayers.push_back(player);
		}
	}

	std::sort(orderedPlayers.begin(), orderedPlayers.end(),
		[](CPlayer* lhs, CPlayer* rhs)
		{
			const DWORD lhsDbId = lhs ? lhs->GetDBChaId() : 0;
			const DWORD rhsDbId = rhs ? rhs->GetDBChaId() : 0;
			if (lhsDbId != rhsDbId)
				return lhsDbId < rhsDbId;
			return lhs < rhs;
		});

	std::vector<std::unique_lock<std::recursive_mutex>> locks;
	locks.reserve(orderedPlayers.size());
	for (CPlayer* player : orderedPlayers)
	{
		locks.emplace_back(player->GetCommandMutex());
	}

	return locks;
}
} // namespace

void CGameApp::ProcessNetMsg(int nMsgType, GateServer* pGate, net::RPacket& pkt) {
	switch (nMsgType) {
	case NETMSG_GATE_CONNECTED: // ??????Gate
	{
		ToLogService("network", "Exec OnGateConnected()");
		OnGateConnected(pGate, pkt);
		break;
	}

	case NETMSG_GATE_DISCONNECT: // ??Gate???????
	{
		OnGateDisconnect(pGate, pkt);
		break;
	}

	case NETMSG_PACKET: // ????????
	{
		ProcessPacket(pGate, pkt);
		break;
	}
	}
}


// ??Gate??????????????
void CGameApp::OnGateConnected(GateServer* pGate, net::RPacket& pkt) {
	if (!RequireValidGate(pGate, "OnGateConnected"))
		return;

	// ??GateServer???GameServer
	//  :  GameServer  GateServer
	auto wpk = net::msg::serialize(net::msg::MtLoginMessage{GETGMSVRNAME(), g_pGameApp->m_strMapNameList.c_str()});

	ToLogService("network", "[{}]", g_pGameApp->m_strMapNameList.c_str());

	pGate->SendData(wpk);
}

// ??Gate???????????????
void CGameApp::OnGateDisconnect(GateServer* pGate, net::RPacket& pkt) {
	if (!pGate) {
		ToLogService("network", LogLevel::Warning, "OnGateDisconnect: null gate");
		return;
	}

	bool ret = static_cast<bool>(pkt);
	if (!ret) return; // ?????packet

	std::uintptr_t packetPlayerListAddr = 0;
	try {
		const int64_t rawPlayerListAddr = pkt.ReadInt64();
		if (rawPlayerListAddr > 0 &&
			RequireNetworkPointerRange(rawPlayerListAddr, "OnGateDisconnect", "playerListAddr")) {
			packetPlayerListAddr = static_cast<std::uintptr_t>(rawPlayerListAddr);
		}
	} catch (const std::exception& ex) {
		ToLogService("errors", LogLevel::Error, "OnGateDisconnect: failed to read player-list addr: {}", ex.what());
	}

	auto players = pGate->SnapshotPlayers();
	GatePlayer* gateListHead = players.empty() ? nullptr : players.front();
	if (packetPlayerListAddr != 0 && gateListHead != nullptr && packetPlayerListAddr != ToAddress(gateListHead)) {
		ToLogService("network", LogLevel::Warning,
			"OnGateDisconnect: packet player-list address mismatch, using gate state");
	}

	for (GatePlayer* current : players) {
		CPlayer* player = dynamic_cast<CPlayer*>(current);
		if (!player)
			continue;

		if (player->IsValid()) {
			GoOutGame(player, true);
		} else {
			DELPLAYER(player);
		}
	}

	pGate->ClearPlayers();
	pGate->Invalid();
}

// ?????????????
void CGameApp::ProcessPacket(GateServer* pGate, net::RPacket& pkt) {
	CPlayer* l_player = nullptr;
	uShort cmd = 0;
	try {
		cmd = pkt.ReadCmd();
	} catch (const std::exception& ex) {
		ToLogService("errors", LogLevel::Error, "ProcessPacket: failed to read cmd, reason={}", ex.what());
		return;
	}
	if (!pGate) {
		ToLogService("network", LogLevel::Warning, "ProcessPacket: null gate, cmd={}", static_cast<int>(cmd));
		return;
	}
	if (!pGate->IsValid()) {
		ToLogService("network", LogLevel::Warning, "ProcessPacket: invalid gate, cmd={}", static_cast<int>(cmd));
		return;
	}

	std::optional<InterServerSourceContext> interServerSource;
	bool interServerSourceRead = false;
	auto requireInterServerRoleForPacket =
		[&](std::initializer_list<InterServerSourceRole> allowedRoles, const char* context) -> bool {
		if (!interServerSourceRead) {
			interServerSource = ReadInterServerSourceContext(pkt, cmd, context);
			interServerSourceRead = true;
		}
		return interServerSource &&
			RequireInterServerRole(*interServerSource, cmd, context, allowedRoles);
	};

	try {
		switch (cmd) {
	case CMD_TM_LOGIN_ACK: {
		net::msg::TmLoginAckMessage loginAck;
		net::msg::deserialize(pkt, loginAck);
		const auto endpoint = pGate->GetEndpoint();
		if (loginAck.errCode) {
			/*ToLogService("network", "?? GateServer: {}:{}???[{}], ?????[{}]",
				pGate->GetIP().c_str(), pGate->GetPort(), g_GameGateConnError(loginAck.errCode),
				g_pGameApp->m_strMapNameList.c_str());*/
			ToLogService("network", "enter GateServer: {}:{} failed [{}], register map[{}]",
						 endpoint.ip.c_str(), endpoint.port, g_GameGateConnError(loginAck.errCode),
						 g_pGameApp->m_strMapNameList.c_str());
			DISCONNECT(pGate);
		}
		else {
			pGate->SetName(loginAck.gateName);
			const auto gateName = pGate->GetNameCopy();
			if (gateName.empty()) {
				/*ToLogService("network", "?? GateServer: [{}:{}]??? ????????????????????????????",
					pGate->GetName().c_str(), pGate->GetIP().c_str(), pGate->GetPort(),
					g_pGameApp->m_strMapNameList.c_str());*/
				ToLogService(
					"network",
					"entry GateServer: [{}:{}]success but do not get his name??so disconnection and entry again",
					gateName.c_str(), endpoint.ip.c_str(), endpoint.port,
					g_pGameApp->m_strMapNameList.c_str());

				DISCONNECT(pGate);
			}
			else {
				/*ToLogService("network", "?? GateServer: {} [{}:{}]??? [MapName:{}]",
					pGate->GetName().c_str(), pGate->GetIP().c_str(), pGate->GetPort(),
					g_pGameApp->m_strMapNameList.c_str());*/
				ToLogService("network", "entry GateServer: {} [{}:{}]success [MapName:{}]",
							 gateName.c_str(), endpoint.ip.c_str(), endpoint.port,
							 g_pGameApp->m_strMapNameList.c_str());
			}
		}

		break;
	}
	//	// Add by lark.li 20080921 begin
	//case CMD_TM_DELETEMAP:
	//	{
	//		int reason = pkt.ReadInt64();

	//		ToLogService("network", "Gate {} Ip {} {} deleted\r", pGate->GetName(), pGate->GetIP(), reason);

	//		pGate->Invalid();

	//		break;
	//	}
	//	//End

	case CMD_TM_ENTERMAP: {
		net::msg::TmEnterMapMessage enterMsg;
		net::msg::deserialize(pkt, enterMsg);

		if (enterMsg.password.empty())
			break;
		if (enterMsg.mapName.empty())
			break;
		if (!RequireValidDbId(enterMsg.dbCharId, "CMD_TM_ENTERMAP") ||
			!IsStringWithinLimit(enterMsg.password, static_cast<size_t>(kMaxNetworkStringLength), "CMD_TM_ENTERMAP", "password") ||
			!IsStringWithinLimit(enterMsg.mapName, static_cast<size_t>(kMaxNetworkStringLength), "CMD_TM_ENTERMAP", "mapName")) {
			break;
		}

		ToLogService("map", "start entry map atorID = {} enter--------------------------", enterMsg.dbCharId);

		l_player = CreateGamePlayer(enterMsg.password.c_str(), enterMsg.dbCharId, enterMsg.worldId,
									enterMsg.mapName.c_str(), enterMsg.loginFlag == 0 ? 0 : 1);
		if (!l_player) {
			//  :       trailer 
			auto pkret = net::msg::serializeMcEnterMapError(ERR_MC_ENTER_ERROR, enterMsg.dbCharId, enterMsg.gateAddr);
			pGate->SendData(pkret);
			ToLogService("map", LogLevel::Error, "when create new palyer ID = {} assign memory failed",
						 enterMsg.dbCharId);
			return;
		}
		auto commandLock = LockPlayerCommand(l_player, "CMD_TM_ENTERMAP");
		l_player->SetActLoginID(enterMsg.actId);
		l_player->SetGarnerWiner(enterMsg.winer);
		l_player->GetLifeSkillinfo() = "";
		l_player->SetInLifeSkill(false);

		if (!enterMsg.loginFlag)
			l_player->MisLogin();

		ADDPLAYER(l_player, pGate, enterMsg.gateAddr);
		l_player->OnLogin();

		CCharacter* pCCha = l_player->GetMainCha();
		if (!pCCha) {
			ToLogService("map", LogLevel::Error, "CMD_TM_ENTERMAP: player ID {} has no main character", enterMsg.dbCharId);
			DELPLAYER(l_player);
			auto pkret = net::msg::serializeMcEnterMapError(ERR_MC_ENTER_ERROR, enterMsg.dbCharId, enterMsg.gateAddr);
			pGate->SendData(pkret);
			break;
		}
		if (pCCha->Cmd_EnterMap(enterMsg.mapName.c_str(), enterMsg.mapCopyNo, enterMsg.posX, enterMsg.posY,
								enterMsg.loginFlag)) {
			l_player->MisEnterMap();
			if (enterMsg.loginFlag == 0) {
				NoticePlayerLogin(l_player);
			}
		} else {
			ToLogService("map", LogLevel::Error, "CMD_TM_ENTERMAP: Cmd_EnterMap failed, player ID {}", enterMsg.dbCharId);
			GoOutGame(l_player, true, false);
			auto pkret = net::msg::serializeMcEnterMapError(ERR_MC_ENTER_ERROR, enterMsg.dbCharId, enterMsg.gateAddr);
			pGate->SendData(pkret);
			break;
		}

		ToLogService("map", "end up entry map  [{}]================", pCCha->GetLogName());
		break;
	}
	case CMD_TM_GOOUTMAP: {
		net::msg::TmGoOutMapMessage goOutMsg;
		net::msg::deserialize(pkt, goOutMsg);
		if (!RequireDwordRange(goOutMsg.gateAddr, "CMD_TM_GOOUTMAP", "gateAddr"))
			break;
		if (!RequireNetworkPointerRange(goOutMsg.playerPtr, "CMD_TM_GOOUTMAP", "playerPtr"))
			break;
		DWORD l_gateaddr = static_cast<DWORD>(goOutMsg.gateAddr);

		// AUD-011: Use TryFindPlayerInGate instead of blind ToPointer
		l_player = TryFindPlayerInGate(pGate, static_cast<std::uintptr_t>(goOutMsg.playerPtr));
		if (!l_player) {
			ToLogService("errors", LogLevel::Error,
						 "CMD_TM_GOOUTMAP: player pointer not found in gate player list");
			break;
		}
		try {
			if (l_player->GetGateAddr() != l_gateaddr) {
				ToLogService("errors", LogLevel::Error,
							 "DB ID: {}, gate address mismatch, cmd={}, validity({}).",
							 l_player->GetDBChaId(), cmd, l_player->IsValidFlag());
				break;
			}
		}
		catch (const std::exception& ex) {
			//ToLogService("errors", LogLevel::Error, "===========================??Gate?????????????{},cmd ={}", l_player, cmd);
			ToLogService("errors", LogLevel::Error,
						 "CMD_TM_GOOUTMAP: gate address check failed, cmd={}, reason={}",
						 static_cast<int>(cmd), ex.what());
			break;
		}
		catch (...) {
			ToLogService("errors", LogLevel::Error,
						 "CMD_TM_GOOUTMAP: gate address check failed, cmd={}, reason=<non-std exception>",
						 static_cast<int>(cmd));
			break;
		}
		if (!l_player->IsValid()) {
			//LG("enter_map", "???????????\n");
			ToLogService("map", "this palyer already impotence");
			break;
		}
		if (!l_player->GetMainCha()) {
			ToLogService("errors", LogLevel::Error,
						 "CMD_TM_GOOUTMAP: missing main character for dbId={}, cmd={}",
						 l_player->GetDBChaId(), static_cast<int>(cmd));
			break;
		}
		auto commandLock = LockPlayerCommand(l_player, "CMD_TM_GOOUTMAP");
		if (!l_player->IsValid() || !IsPlayerBoundToGate(pGate, l_player) || l_player->GetGate() != pGate)
			break;
		if (l_player->GetMainCha()->GetPlayer() != l_player) {
			//ToLogService("errors", LogLevel::Error, "????player????????????{}??Gate???[????{}, ????{}]????cmd={}", l_player->GetMainCha()->GetLogName(), l_player->GetMainCha()->GetPlayer(), l_player, cmd);
			ToLogService("errors", LogLevel::Error,
						 "two player not matching, character name: {}, dbId={}, cmd={}",
						 l_player->GetMainCha()->GetLogName(), l_player->GetDBChaId(), static_cast<int>(cmd));
			break;
		}
		ToLogService("map", "start leave map--------");

		char chOffLine = static_cast<char>(goOutMsg.offlineFlag);
		ToLogService("map", "Delete Player [{}]", l_player->GetMainCha()->GetLogName());

		char szLogName[512];
		strncpy_s(szLogName, sizeof(szLogName), l_player->GetMainCha()->GetLogName(), _TRUNCATE);
		//LG("OutMap", "%s????????\n", szLogName);

		GoOutGame(l_player, !chOffLine, false);

		//LG("enter_map", "?????????========\n\n");
		ToLogService("map", "end and leave the map========");

		//LG("OutMap", "%s?????\n", szLogName);

		break;
	}
	case CMD_PM_SAY2ALL: {
		if (!requireInterServerRoleForPacket({InterServerSourceRole::GroupServer}, "CMD_PM_SAY2ALL"))
			break;
		net::msg::PmSay2AllMessage say2AllMsg;
		net::msg::deserialize(pkt, say2AllMsg);
		std::string szContent = say2AllMsg.content;
		if (!RequireValidDbId(say2AllMsg.chaId, "CMD_PM_SAY2ALL") ||
			!RequirePositiveLongAmount(say2AllMsg.money, "CMD_PM_SAY2ALL") ||
			!IsStringWithinLimit(szContent, static_cast<size_t>(kMaxNoticeStringLength), "CMD_PM_SAY2ALL", "content")) {
			break;
		}
		uLong ulChaID = static_cast<uLong>(say2AllMsg.chaId);
		long lChatMoney = static_cast<long>(say2AllMsg.money);

		CPlayer* pPlayer = g_pGameApp->GetPlayerByDBID(ulChaID);
		if (pPlayer) {
			auto commandLock = LockPlayerCommand(pPlayer, "CMD_PM_SAY2ALL");
			CCharacter* pCha = pPlayer->GetMainCha();
			if (!pCha)
				break;
			if (!pCha->HasMoney(lChatMoney)) {
				//pCha->SystemNotice("??????????,?????????????????!");
				pCha->SystemNotice(RES_STRING(GM_GAMEAPPNET_CPP_00007));

				//  :   (  )
				auto l_wpk = net::msg::serialize(net::msg::GmSay2AllMessage{0, {}, {}});
				pCha->ReflectINFof(pCha, l_wpk);

				break;
			}
			pCha->setAttr(ATTR_GD, (pCha->getAttr(ATTR_GD) - lChatMoney));
			pCha->SynAttr(enumATTRSYN_TASK);
			//pCha->SystemNotice("?????????????????,??????%ld?????!", lChatMoney);
			pCha->SystemNotice(RES_STRING(GM_GAMEAPPNET_CPP_00006), lChatMoney);

			//  :   (CMD_MP_SAY2ALL)
			auto l_wpk = net::msg::serialize(net::msg::GmSay2AllMessage{1, pCha->GetName(), szContent});
			pCha->ReflectINFof(pCha, l_wpk);
		}
	}
	break;
	case CMD_PM_SAY2TRADE: {
		if (!requireInterServerRoleForPacket({InterServerSourceRole::GroupServer}, "CMD_PM_SAY2TRADE"))
			break;
		net::msg::PmSay2TradeMessage say2TradeMsg;
		net::msg::deserialize(pkt, say2TradeMsg);
		std::string szContent = say2TradeMsg.content;
		if (!RequireValidDbId(say2TradeMsg.chaId, "CMD_PM_SAY2TRADE") ||
			!RequirePositiveLongAmount(say2TradeMsg.money, "CMD_PM_SAY2TRADE") ||
			!IsStringWithinLimit(szContent, static_cast<size_t>(kMaxNoticeStringLength), "CMD_PM_SAY2TRADE", "content")) {
			break;
		}
		uLong ulChaID = static_cast<uLong>(say2TradeMsg.chaId);
		long lChatMoney = static_cast<long>(say2TradeMsg.money);

		CPlayer* pPlayer = g_pGameApp->GetPlayerByDBID(ulChaID);
		if (pPlayer) {
			auto commandLock = LockPlayerCommand(pPlayer, "CMD_PM_SAY2TRADE");
			CCharacter* pCha = pPlayer->GetMainCha();
			if (!pCha)
				break;
			if (!pCha->HasMoney(lChatMoney)) {
				//pCha->SystemNotice("??????????,????????????????!");
				pCha->SystemNotice(RES_STRING(GM_GAMEAPPNET_CPP_00005));

				//  :    (  )
				auto l_wpk = net::msg::serialize(net::msg::GmSay2TradeMessage{0, {}, {}});
				pCha->ReflectINFof(pCha, l_wpk);

				break;
			}
			pCha->setAttr(ATTR_GD, (pCha->getAttr(ATTR_GD) - lChatMoney));
			pCha->SynAttr(enumATTRSYN_TASK);
			//pCha->SystemNotice("????????????????,??????%ld?????!", lChatMoney);
			pCha->SystemNotice(RES_STRING(GM_GAMEAPPNET_CPP_00004), lChatMoney);

			//  :    (CMD_MP_SAY2TRADE)
			auto l_wpk = net::msg::serialize(net::msg::GmSay2TradeMessage{1, pCha->GetName(), szContent});
			pCha->ReflectINFof(pCha, l_wpk);
		}
	}
	break;
	case CMD_PM_TEAM: // GroupServer  
	{
		if (!requireInterServerRoleForPacket({InterServerSourceRole::GroupServer}, "CMD_PM_TEAM"))
			break;
		net::msg::PmTeamMessage teamMsg;
		net::msg::deserialize(pkt, teamMsg);
		ProcessTeamMsg(pGate, teamMsg);
		break;
	}
	case CMD_PM_GUILDINFO: // GroupServer???????????
	{
		if (!requireInterServerRoleForPacket({InterServerSourceRole::GroupServer}, "CMD_PM_GUILDINFO"))
			break;
		net::msg::PmGuildInfoMessage guildInfoMsg;
		net::msg::deserialize(pkt, guildInfoMsg);
		ProcessGuildMsg(pGate, guildInfoMsg);
		break;
	}
	case CMD_PM_GUILD_CHALLMONEY: {
		if (!requireInterServerRoleForPacket({InterServerSourceRole::GroupServer}, "CMD_PM_GUILD_CHALLMONEY"))
			break;
		net::msg::PmGuildChallMoneyMessage challMoneyMsg;
		net::msg::deserialize(pkt, challMoneyMsg);
		ProcessGuildChallMoney(pGate, challMoneyMsg);
	}
	break;
	case CMD_PM_GUILD_CHALL_PRIZEMONEY: {
		if (!requireInterServerRoleForPacket({InterServerSourceRole::GroupServer}, "CMD_PM_GUILD_CHALL_PRIZEMONEY"))
			break;
		//ProcessGuildChallPrizeMoney( pGate, pkt );

		//  :    
		net::msg::PmGuildChallPrizeMoneyMessage prizeMsg;
		net::msg::deserialize(pkt, prizeMsg);
		if (!RequireValidDbId(prizeMsg.leaderId, "CMD_PM_GUILD_CHALL_PRIZEMONEY") ||
			!RequirePositiveDwordAmount(prizeMsg.money, "CMD_PM_GUILD_CHALL_PRIZEMONEY"))
			break;
		int64_t _guildId = prizeMsg.leaderId;
		int64_t _money = prizeMsg.money;
		auto WtPk = net::msg::serialize(net::msg::GmGuildChallPrizeMoneyBroadcast{0, _guildId, _money, 0, 0, 0});
		pGate->SendData(WtPk);
	}
	break;
	case CMD_TM_MAPENTRY: {
		if (!requireInterServerRoleForPacket({InterServerSourceRole::GameServer}, "CMD_TM_MAPENTRY"))
			break;
		if (pkt.GetPacketSize() > kMaxMapEntryPacketBytes) {
			ToLogService("errors", LogLevel::Error,
				"CMD_TM_MAPENTRY: packet too large: {} > {}",
				pkt.GetPacketSize(), kMaxMapEntryPacketBytes);
			break;
		}
		net::msg::MapEntryMessage mapEntryMsg;
		net::msg::deserializeMapEntry(pkt, mapEntryMsg);
		ProcessDynMapEntry(pGate, mapEntryMsg);
		break;
	}
	/*case CMD_TM_KICKCHA:
		{
			long lChaDbID = pkt.ReadInt64();
			CPlayer* pCOldPly = FindPlayerByDBChaID(lChaDbID);
			if (!pCOldPly || !pCOldPly->IsValid())
				break;

			pCOldPly->GetCtrlCha()->BreakAction();
			pCOldPly->MisLogout();
			pCOldPly->MisGooutMap();
			ReleaseGamePlayer( pCOldPly );
			break;
	}*/
	case CMD_TM_MAPENTRY_NOMAP: {
		if (!requireInterServerRoleForPacket({InterServerSourceRole::GameServer}, "CMD_TM_MAPENTRY_NOMAP"))
			break;
		break;
	}
	case CMD_PM_GARNER2_UPDATE: {
		if (!requireInterServerRoleForPacket({InterServerSourceRole::GroupServer}, "CMD_PM_GARNER2_UPDATE"))
			break;
		net::msg::PmGarner2UpdateLegacyMessage garnerMsg;
		net::msg::deserialize(pkt, garnerMsg);
		ProcessGarner2Update(garnerMsg);
		break;
	}
	case CMD_PM_EXPSCALE: {
		if (!requireInterServerRoleForPacket({InterServerSourceRole::GroupServer}, "CMD_PM_EXPSCALE"))
			break;
		//  ??????
		net::msg::PmExpScaleMessage expMsg;
		net::msg::deserialize(pkt, expMsg);
		if (!RequireValidDbId(expMsg.chaId, "CMD_PM_EXPSCALE") ||
			!RequireDwordRange(expMsg.time, "CMD_PM_EXPSCALE", "time"))
			break;
		uLong ulChaID = static_cast<uLong>(expMsg.chaId);
		uLong ulTime = static_cast<uLong>(expMsg.time);

		CPlayer* pPlayer = g_pGameApp->GetPlayerByDBID(ulChaID);

		if (pPlayer) {
			auto commandLock = LockPlayerCommand(pPlayer, "CMD_PM_EXPSCALE");
			CCharacter* pCha = pPlayer->GetMainCha();
			if (!pCha)
				break;
			if (!pCha->GetPlayer())
				break;

			if (pCha->IsScaleFlag()) {
				break;
			}

			switch (ulTime) {
			case 1: {
				if (pCha->m_noticeState != 1) {
					pCha->m_noticeState = 1;
					//pCha->BickerNotice("???????????????? %d ????", ulTime);
					pCha->BickerNotice(RES_STRING(GM_GAMEAPPNET_CPP_00001), ulTime);
					pCha->SetExpScale(100);
				}
			}
			break;
			case 2: {
				if (pCha->m_noticeState != 2) {
					pCha->m_noticeState = 2;
					//pCha->BickerNotice("???????????????? %d ????", ulTime);
					pCha->BickerNotice(RES_STRING(GM_GAMEAPPNET_CPP_00001), ulTime);
					pCha->SetExpScale(100);
				}
			}
			break;
			case 3: {
				/*	yyy	2008-3-27 change	begin!
				if(!(pCha->m_retry3 % 30))
				{
					pCha->BickerNotice("???????????????? 3 ????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????");
					pCha->SetExpScale(50);
				}

				pCha->m_retry3++;
				*/
				if (pCha->m_retry3 == 0)
					//pCha->PopupNotice("????????????????60??????????...");
					pCha->PopupNotice(RES_STRING(GM_GAMEAPPNET_CPP_00002));
				if (pCha->m_retry3 == 1) {
					KICKPLAYER(pCha->GetPlayer(), 5);
					g_pGameApp->GoOutGame(pCha->GetPlayer(), true);
					//pCha->BickerNotice("???????????????? 3 ????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????????");
					//pCha->BickerNotice(RES_STRING(GM_GAMEAPPNET_CPP_00002));
					//pCha->SetExpScale(50);
				}
				pCha->m_retry3++;
				//	yyy	change	end!
			}
			break;
			case 4: {
				/*	yyy	2008-3-27 change	begin!
				if(!(pCha->m_retry4 % 30))
				{
					//pCha->BickerNotice("?????????????????????????????????????????????????????????????????????????????????????????????");
					pCha->BickerNotice(RES_STRING(GM_GAMEAPPNET_CPP_00003));
					pCha->SetExpScale(50);
				}
				pCha->m_retry4++;
				*/
				if (pCha->m_retry4 == 0)
					//pCha->PopupNotice("????????????????60??????????...");
					pCha->PopupNotice(RES_STRING(GM_GAMEAPPNET_CPP_00003));
				if (pCha->m_retry4 == 1) {
					KICKPLAYER(pCha->GetPlayer(), 5);
					g_pGameApp->GoOutGame(pCha->GetPlayer(), true);
				}

				pCha->m_retry4++;

				//	yyy	change	end!
			}
			break;
			case 5: {
				/*	yyy	2008-3-27 change	begin!
				if(!(pCha->m_retry5 % 15))
				{
					pCha->BickerNotice("????????????????????????????????????????????????????????????????????????????????????????????????????? 5 ????????????????");
					pCha->SetExpScale(0);

				}

				pCha->m_retry5++;
				*/
				if (pCha->m_retry5 == 0)
					//pCha->PopupNotice("????????????????60??????????...");
					pCha->PopupNotice(RES_STRING(GM_GAMEAPPNET_CPP_00008));
				if (pCha->m_retry5 == 1) {
					KICKPLAYER(pCha->GetPlayer(), 5);
					g_pGameApp->GoOutGame(pCha->GetPlayer(), true);
					//pCha->BickerNotice("????????????????????????????????????????????????????????????????????????????????????????????????????? 5 ????????????????");
					//pCha->BickerNotice(RES_STRING(GM_GAMEAPPNET_CPP_00008));
					//pCha->SetExpScale(0);
				}
				pCha->m_retry5++;
			}
			break;
			case 6: {
				/*	yyy	2008-3-27 change	begin!
				if(!(pCha->m_retry6 % 15))
				{
					pCha->BickerNotice("????????????????????????????????????????????????????????????????????????????????????????????????????? 5 ????????????????");
					pCha->SetExpScale(0);
				}

				pCha->m_retry6++;
				*/
				if (pCha->m_retry6 == 0)
					//pCha->PopupNotice("????????????????60??????????...");
					pCha->PopupNotice(RES_STRING(GM_GAMEAPPNET_CPP_00008));
				if (pCha->m_retry6 == 1) {
					KICKPLAYER(pCha->GetPlayer(), 5);
					g_pGameApp->GoOutGame(pCha->GetPlayer(), true);
				}

				pCha->m_retry6++;
			}
			break;
			}
		}
	}
	break;
	default:
		if (cmd / 500 == CMD_MM_BASE / 500) {
			ProcessInterGameMsg(cmd, pGate, pkt);
		}
		else {
			if (cmd / 500 == CMD_PM_BASE / 500 &&
				!requireInterServerRoleForPacket({InterServerSourceRole::GroupServer}, "CMD_PM_*")) {
				break;
			}
			std::uintptr_t playerAddr = 0;
			try {
				const int64_t rawPlayerAddr = pkt.ReverseReadInt64();
				if (!RequireNetworkPointerRange(rawPlayerAddr, "ProcessPacket", "playerPtr"))
					break;
				playerAddr = static_cast<std::uintptr_t>(rawPlayerAddr);
			} catch (const std::exception& ex) {
				ToLogService("errors", LogLevel::Error,
					"ProcessPacket: reverse-read player address failed, cmd={}, reason={}",
					static_cast<int>(cmd), ex.what());
				break;
			}
			// AUD-011: Use TryFindPlayerInGate instead of blind ToPointer
			l_player = TryFindPlayerInGate(pGate, playerAddr);
			if (cmd / 500 == CMD_PM_BASE / 500 && !l_player) {
				ProcessGroupBroadcast(cmd, pGate, pkt);
			}
			else {
				if (!l_player) {
					ToLogService("errors", LogLevel::Error,
								 "ProcessPacket: player pointer not found in gate player list, cmd={}",
								 static_cast<int>(cmd));
					break;
				}
				try {
					const int64_t rawGateAddr = pkt.ReverseReadInt64();
					if (!RequireDwordRange(rawGateAddr, "ProcessPacket", "gateAddr"))
						break;
					DWORD l_gateaddr = static_cast<DWORD>(rawGateAddr);
					if (l_player->GetGateAddr() != l_gateaddr) {
						/*ToLogService("errors", LogLevel::Error, "?????ID:{}, ????????????:{}, gate:{},cmd={}, ?????({})", l_player->GetDBChaId(), l_player->GetGateAddr(),
							l_gateaddr,cmd, l_player->IsValidFlag() );*/
						ToLogService("errors", LogLevel::Error,
									 "DB ID:{}, gate address mismatch, cmd={}, validity ({})",
									 l_player->GetDBChaId(), cmd, l_player->IsValidFlag());
						break;
					}
					if (l_player->GetGate() != pGate) {
						ToLogService("errors", LogLevel::Error,
									 "DB ID:{}, gate pointer not matching, cmd={}",
									 l_player->GetDBChaId(),
									 static_cast<int>(cmd));
						break;
					}
				}
				catch (const std::exception& ex) {
					//ToLogService("errors", LogLevel::Error, "===========================??Gate?????????????{},cmd ={}", l_player, cmd);
					ToLogService("errors", LogLevel::Error,
								 "ProcessPacket: gate address check failed, dbId={}, cmd={}, reason={}",
								 l_player->GetDBChaId(), static_cast<int>(cmd), ex.what());
					break;
				}
				catch (...) {
					ToLogService("errors", LogLevel::Error,
								 "ProcessPacket: gate address check failed, dbId={}, cmd={}, reason=<non-std exception>",
								 l_player->GetDBChaId(), static_cast<int>(cmd));
					break;
				}
				auto commandLock = LockPlayerCommand(l_player, "ProcessPacket");
				if (!l_player->IsValid())
					break;
				if (!IsPlayerBoundToGate(pGate, l_player) || l_player->GetGate() != pGate)
					break;
				if (!l_player->GetMainCha())
					break;
				if (l_player->GetMainCha()->GetPlayer() != l_player) {
					//ToLogService("errors", LogLevel::Error, "????player????????????{}??Gate???[????{}, ????{}]????cmd={}", l_player->GetMainCha()->GetLogName(), l_player->GetMainCha()->GetPlayer(), l_player, cmd);
					ToLogService("errors", LogLevel::Error,
								 "two player not matching, character name: {}, dbId={}, cmd={}",
								 l_player->GetMainCha()->GetLogName(),
								 l_player->GetDBChaId(),
								 static_cast<int>(cmd));
					break;
				}

				CCharacter* pCCha = l_player->GetCtrlCha();
				if (!pCCha)
					break;
				if (g_pGameApp->IsValidEntity(pCCha->GetID(), pCCha->GetHandle())) {
					g_pNoticeChar = pCCha;
					{
						CCurrentEntityScope currentEntity(pCCha->GetID(), pCCha->GetHandle());
						pCCha->ProcessPacket(cmd, pkt);
					}
					g_pNoticeChar = NULL;
				}
				else {
					//ToLogService("errors", LogLevel::Error, "???CMD_CM_BASE?????[{}]?, ??????pCCha???", cmd);
					ToLogService("errors", LogLevel::Error,
								 "when receive CMD_CM_BASE message[{}], find character pCCha is null", cmd);
				}
				break;
			}
		}
		}
	} catch (const std::exception& ex) {
		ToLogService("errors", LogLevel::Error, "ProcessPacket: cmd={} failed, reason={}", static_cast<int>(cmd), ex.what());
	}
}

// ??????????????
void CGameApp::ProcessGuildChallMoney(GateServer* pGate, const net::msg::PmGuildChallMoneyMessage& msg) {
	if (!RequireValidDbId(msg.leaderId, "ProcessGuildChallMoney") ||
		!RequirePositiveDwordAmount(msg.money, "ProcessGuildChallMoney") ||
		!IsStringWithinLimit(msg.guildName1, static_cast<size_t>(kMaxNetworkStringLength), "ProcessGuildChallMoney", "guildName1") ||
		!IsStringWithinLimit(msg.guildName2, static_cast<size_t>(kMaxNetworkStringLength), "ProcessGuildChallMoney", "guildName2")) {
		return;
	}
	DWORD dwChaDBID = static_cast<DWORD>(msg.leaderId);
	DWORD dwMoney = static_cast<DWORD>(msg.money);

	//	2007-8-4	yangyinyu	change	begin!	//	?????????????????????????????????
	CPlayer* pPlayer = GetPlayerByDBID(dwChaDBID);
	if (pPlayer) {
		auto commandLock = LockPlayerCommand(pPlayer, "ProcessGuildChallMoney");
		CCharacter* pCha = pPlayer->GetMainCha();
		if (!pCha)
			return;
		//pCha->AddMoney( "??", dwMoney );
		pCha->AddMoney(RES_STRING(GM_GAMEAPPNET_CPP_00017), dwMoney);
		/*pCha->SystemNotice( "??????????%s?????????%s????????????????(%u)????????????\n", pszGuild1, pszGuild2, dwMoney );
		ToLogService("common", "??{}??????????{}?????????{}????????????????({})????????????", pCha->GetGuildName(), pszGuild1, pszGuild2, dwMoney);*/
		pCha->SystemNotice(RES_STRING(GM_GAMEAPPNET_CPP_00009), msg.guildName1.c_str(), msg.guildName2.c_str(),
						   dwMoney);
		ToLogService(
			"common",
			"bidder and consortia [{}] battle was consortia [{}] replace, your consortia gold ({}) had back to you",
			pCha->GetGuildName(), msg.guildName1.c_str(), msg.guildName2.c_str(), dwMoney);
	}
	else {
		//LG( "?????????", "?????????????????????DBID[%u],???[%u].\n", dwChaDBID, dwMoney );
		ToLogService("common", "not find deacon information finger??cannot back gold DBID[{}],how much money[{}].",
					 dwChaDBID, dwMoney);
	}
}

void CGameApp::ProcessGuildChallPrizeMoney(GateServer* pGate, const net::msg::PmGuildChallPrizeMoneyMessage& msg) {
	if (!RequireValidDbId(msg.leaderId, "ProcessGuildChallPrizeMoney") ||
		!RequirePositiveDwordAmount(msg.money, "ProcessGuildChallPrizeMoney")) {
		return;
	}
	DWORD dwChaDBID = static_cast<DWORD>(msg.leaderId);
	DWORD dwMoney = static_cast<DWORD>(msg.money);
	CPlayer* pPlayer = GetPlayerByDBID(dwChaDBID);
	if (pPlayer) {
		auto commandLock = LockPlayerCommand(pPlayer, "ProcessGuildChallPrizeMoney");
		CCharacter* pCha = pPlayer->GetMainCha();
		if (!pCha)
			return;
		pCha->AddMoney("??", dwMoney);
		/*pCha->SystemNotice( "????????????%s?????????????????????????%u????", pCha->GetGuildName(), dwMoney );
		ToLogService("common", "????????????{}?????????????????????????{}????", pCha->GetGuildName(), dwMoney);*/
		pCha->SystemNotice(RES_STRING(GM_GAMEAPPNET_CPP_00010), pCha->GetGuildName(), dwMoney);
		ToLogService(
			"common",
			"congratulate you have leading the consortia??{}??get win in consortia battle??gain bounty??{}????",
			pCha->GetGuildName(), dwMoney);
	}
	else {
		//LG( "?????????", "??????????????????????DBID[%u],???[%u]", dwChaDBID, dwMoney );
		ToLogService("common", "cannot find deacon information finger??cannot hortation DBID[{}],how much money[{}]",
					 dwChaDBID, dwMoney);
	}
}

// ???????????
void CGameApp::ProcessGuildMsg(GateServer* pGate, const net::msg::PmGuildInfoMessage& msg) {
	if (!RequireValidDbId(msg.chaId, "ProcessGuildMsg") ||
		!IsStringWithinLimit(msg.guildName, static_cast<size_t>(kMaxNetworkStringLength), "ProcessGuildMsg", "guildName") ||
		!IsStringWithinLimit(msg.guildMotto, static_cast<size_t>(kMaxNetworkStringLength), "ProcessGuildMsg", "guildMotto")) {
		return;
	}
	DWORD dwChaDBID = static_cast<DWORD>(msg.chaId);
	CPlayer* pPlayer = GetPlayerByDBID(dwChaDBID);
	if (pPlayer) {
		auto commandLock = LockPlayerCommand(pPlayer, "ProcessGuildMsg");
		CCharacter* pCha = pPlayer->GetCtrlCha();
		if (!pCha)
			return;
		pCha->SetGuildName(msg.guildName.c_str());
		pCha->SetGuildMotto(msg.guildMotto.c_str());
		pCha->SyncGuildInfo();
	}
}

// ?????????????
void CGameApp::ProcessTeamMsg(GateServer* pGate, const net::msg::PmTeamMessage& teamMsg) {
	if (teamMsg.msg != TEAM_MSG_ADD && teamMsg.msg != TEAM_MSG_LEAVE && teamMsg.msg != TEAM_MSG_UPDATE)
		return;

	char cTeamMsgType = static_cast<char>(teamMsg.msg);

	if (teamMsg.count <= 0 || teamMsg.count > MAX_TEAM_MEMBER ||
		teamMsg.members.size() < static_cast<size_t>(teamMsg.count)) {
		ToLogService("errors", LogLevel::Error,
			"ProcessTeamMsg: invalid member count {}, vector size {}",
			teamMsg.count, teamMsg.members.size());
		return;
	}

	char cMemberCnt = static_cast<char>(teamMsg.count);

	uplayer Team[MAX_TEAM_MEMBER]{};
	CPlayer* PlayerList[MAX_TEAM_MEMBER]{};
	bool CanSeenO[MAX_TEAM_MEMBER][2]{};
	bool CanSeenN[MAX_TEAM_MEMBER][2]{};

	for (char i = 0; i < cMemberCnt; i++) {
		const auto& member = teamMsg.members[i];
		if (!RequireDwordRange(member.gtAddr, "ProcessTeamMsg", "member.gateAddr") ||
			!RequireValidDbId(member.chaId, "ProcessTeamMsg")) {
			return;
		}
		Team[i].Init(member.gateName.c_str(), static_cast<DWORD>(member.gtAddr), static_cast<DWORD>(member.chaId));
		if (!Team[i].pGate) {
			ToLogService("common", "GameServer can't find matched Gate: {}, gateAddr = {}, chaid = {}.",
						 member.gateName.c_str(), member.gtAddr, member.chaId);
			ToLogService("common", "\tGameServer all Gate:");
			BEGINGETGATE();
			GateServer* pGateServer;
			while (pGateServer = GETNEXTGATE()) {
				const auto gateName = pGateServer->GetNameCopy();
				ToLogService("common", "\t{}", gateName.c_str());
			}
		}

		PlayerList[i] = GetPlayerByDBID(static_cast<DWORD>(member.chaId));
	}

	auto commandLocks = LockPlayerCommands(PlayerList, cMemberCnt, "ProcessTeamMsg");

	//RefreshTeamEyeshot(PlayerList, cMemberCnt, cTeamMsgType);
	CheckSeeWithTeamChange(CanSeenO, PlayerList, cMemberCnt);
	//if(PlayerList[0]==NULL)
	//{
	//	ToLogService("common", "????????game server????");
	//}

	int nLeftMember = cMemberCnt;
	if (cTeamMsgType == TEAM_MSG_LEAVE) // ???????????
	{
		nLeftMember -= 1;
		CPlayer* pLeave = PlayerList[cMemberCnt - 1];
		if (pLeave) {
			// Remove party fruit when leaving team
			if (pLeave->IsTeamLeader()) {
				for (auto i = 0; i < cMemberCnt - 1; ++i) {
					if (PlayerList[i] && PlayerList[i]->GetMainCha()) {
						PlayerList[i]->GetMainCha()->DelSkillState(217, true);
						PlayerList[i]->GetMainCha()->DelSkillState(218, true);
					}
				}
			}
			if (pLeave->GetMainCha()) {
				pLeave->GetMainCha()->DelSkillState(217, true);
				pLeave->GetMainCha()->DelSkillState(218, true);
			}

			pLeave->LeaveTeam();
		}
	}
	else if (cTeamMsgType == TEAM_MSG_ADD) {
		try {
			[&]() {
				CPlayer* newPly = PlayerList[cMemberCnt - 1];
				if (!newPly) {
					return;
				}

				CCharacter* newCha = newPly->GetMainCha();
				if (!newCha) {
					return;
				}

				CPlayer* leaderPly = GetPlayerByDBID(Team[0].m_dwDBChaId);
				if (!leaderPly) {
					return;
				}

				CCharacter* leaderCha = leaderPly->GetMainCha();
				if (!leaderCha) {
					return;
				}

				CSkillState& leader_states = leaderCha->m_CSkillState;
				constexpr auto kPassiveStateFightId = static_cast<dbc::uChar>(0);

				//if (ulCurTick - pSStateUnit->ulStartTick >= (unsigned long)pSStateUnit->lOnTick * 1000) // 
				if (leader_states.HasState(217)) {
					const auto& state = leader_states.GetSStateByID(217);
					const auto use_duration = state->lOnTick * 1000;
					const auto remaining = (use_duration - (GetTickCount() - state->ulStartTick)) / 1000;
					newCha->AddSkillState(kPassiveStateFightId, newCha->GetID(), newCha->GetHandle(), enumSKILL_TYPE_SELF,
										  enumSKILL_TAR_LORS, enumSKILL_EFF_HELPFUL, 217, state->GetStateLv(),
										  remaining, enumSSTATE_ADD, true);
					return;
				}

				if (leader_states.HasState(218)) {
					const auto& state = leader_states.GetSStateByID(218);
					const auto use_duration = state->lOnTick * 1000;
					const auto remaining = (use_duration - (GetTickCount() - state->ulStartTick)) / 1000;
					newCha->AddSkillState(kPassiveStateFightId, newCha->GetID(), newCha->GetHandle(), enumSKILL_TYPE_SELF,
										  enumSKILL_TAR_LORS, enumSKILL_EFF_HELPFUL, 218, state->GetStateLv(),
										  remaining, enumSSTATE_ADD, true);
					return;
				}
			}();
		}
		catch (const std::exception& ex) {
			ToLogService("errors", LogLevel::Error,
				"ProcessTeamMsg: exception while applying leader state, cMemberCnt={}, reason={}",
				cMemberCnt, ex.what());
		}
		catch (...) {
			ToLogService("errors", LogLevel::Error,
				"ProcessTeamMsg: exception while applying leader state, cMemberCnt={}, reason=<non-std exception>",
				cMemberCnt);
		}
	}

	// ?????????????, ???cMember????1, ?????????????
	for (int i = 0; i < nLeftMember; i++) {
		if (PlayerList[i] == NULL) continue;

		PlayerList[i]->ClearTeamMember();
		for (int j = 0; j < nLeftMember; j++) {
			if (i == j) continue;
			PlayerList[i]->AddTeamMember(&Team[j]);
		}
		if (nLeftMember != 1) {
			PlayerList[i]->setTeamLeaderID(Team[0].m_dwDBChaId);
			PlayerList[i]->NoticeTeamLeaderID();
		}
		else {
			// Remove party fruit to last person in party
			if (PlayerList[0]->GetMainCha()) {
				PlayerList[0]->GetMainCha()->DelSkillState(217, true);
				PlayerList[0]->GetMainCha()->DelSkillState(218, true);
			}
		}
	}

	CheckSeeWithTeamChange(CanSeenN, PlayerList, cMemberCnt);
	RefreshTeamEyeshot(CanSeenO, CanSeenN, PlayerList, cMemberCnt, cTeamMsgType);

	//add by jilinlee 2007/07/11

	for (char i = 0; i < cMemberCnt; i++) {
		if (i < 5) {
			if (PlayerList[i]) {
				CCharacter* pCtrlCha = PlayerList[i]->GetCtrlCha();
				if (pCtrlCha) {
					SubMap* pSubMap = pCtrlCha->GetSubMap();
					if (pSubMap && pSubMap->GetMapRes()) {
						if (!(pSubMap->GetMapRes()->CanTeam())) {
							// pCtrlCha ->SystemNotice("?????????????????????????");
							pCtrlCha->SystemNotice(RES_STRING(GM_GAMEAPPNET_CPP_00011));
							pCtrlCha->MoveCity("garner");
						}
					}
				}
			}
		}
	}

	//if(nLeftMember==1) ToLogService("common", "nLeftMember==1, ??????!");

	//ToLogService("common", "??????????????\n");
}

// ????????????
void CGameApp::CheckSeeWithTeamChange(bool CanSeen[][2], CPlayer** pCPlayerList, char chMemberCnt) {
	if (chMemberCnt <= 1)
		return;

	CPlayer* pCProcPly = pCPlayerList[chMemberCnt - 1];
	if (!pCProcPly)
		return;

	CPlayer* pCCurPly;
	CCharacter *pCProcCha = pCProcPly->GetCtrlCha(), *pCCurCha;
	if (!pCProcCha)
		return;
	for (char i = 0; i < chMemberCnt - 1; i++) {
		pCCurPly = pCPlayerList[i];
		if (!pCCurPly)
			continue;
		pCCurCha = pCCurPly->GetCtrlCha();
		if (!pCCurCha)
			continue;
		if (pCProcCha->IsInEyeshot(pCCurCha)) {
			pCProcCha->CanSeen(pCCurCha) ? CanSeen[i][0] = true : CanSeen[i][0] = false;
			pCCurCha->CanSeen(pCProcCha) ? CanSeen[i][1] = true : CanSeen[i][1] = false;
		}
	}
}

// ??????????????????????????????
void CGameApp::RefreshTeamEyeshot(bool CanSeenOld[][2], bool CanSeenNew[][2], CPlayer** pCPlayerList, char chMemberCnt,
								  char chRefType) {
	if (chMemberCnt <= 1)
		return;

	CPlayer* pCProcPly = pCPlayerList[chMemberCnt - 1];
	if (!pCProcPly)
		return;

	CPlayer* pCCurPly;
	CCharacter *pCProcCha = pCProcPly->GetCtrlCha(), *pCCurCha;
	if (!pCProcCha)
		return;
	for (char i = 0; i < chMemberCnt - 1; i++) {
		pCCurPly = pCPlayerList[i];
		if (!pCCurPly)
			continue;
		pCCurCha = pCCurPly->GetCtrlCha();
		if (!pCCurCha)
			continue;
		if (pCProcCha->IsInEyeshot(pCCurCha)) {
			if (chRefType == TEAM_MSG_ADD) {
				if (!CanSeenOld[i][0] && CanSeenNew[i][0])
					pCCurCha->BeginSee(pCProcCha);
				if (!CanSeenOld[i][1] && CanSeenNew[i][1])
					pCProcCha->BeginSee(pCCurCha);
			}
			else if (chRefType == TEAM_MSG_LEAVE) {
				if (CanSeenOld[i][0] && !CanSeenNew[i][0])
					pCCurCha->EndSee(pCProcCha);
				if (CanSeenOld[i][1] && !CanSeenNew[i][1])
					pCProcCha->EndSee(pCCurCha);
			}
		}
	}
}

// ???????????????????
void CGameApp::RefreshTeamEyeshot(CPlayer** pCPlayerList, char chMemberCnt, char chRefType) {
	if (chMemberCnt <= 1)
		return;

	CPlayer* pCProcPly = pCPlayerList[chMemberCnt - 1];
	if (!pCProcPly)
		return;

	CPlayer* pCCurPly;
	CCharacter *pCProcCha = pCProcPly->GetCtrlCha(), *pCCurCha;
	if (!pCProcCha)
		return;
	bool bCurChaHide;
	bool bProcChaHide = pCProcCha->IsHide();
	for (char i = 0; i < chMemberCnt - 1; i++) {
		pCCurPly = pCPlayerList[i];
		if (!pCCurPly)
			continue;
		pCCurCha = pCCurPly->GetCtrlCha();
		if (!pCCurCha)
			continue;
		bCurChaHide = pCCurCha->IsHide();
		if (bProcChaHide || bCurChaHide) // ????????
		{
			if (pCProcCha->IsInEyeshot(pCCurCha)) {
				if (chRefType == TEAM_MSG_ADD) {
					if (bProcChaHide)
						pCCurCha->BeginSee(pCProcCha);
					if (bCurChaHide)
						pCProcCha->BeginSee(pCCurCha);
				}
				else if (chRefType == TEAM_MSG_LEAVE) {
					if (bProcChaHide)
						pCCurCha->EndSee(pCProcCha);
					if (bCurChaHide)
						pCProcCha->EndSee(pCCurCha);
				}
			}
		}
	}
}

BOOL CGameApp::AddVolunteer(CCharacter* pCha) {
	if (pCha->IsVolunteer())
		return false;
	pCha->SetVolunteer(true);

	SVolunteer volNode;
	volNode.lJob = (long)pCha->getAttr(ATTR_JOB);
	volNode.lLevel = pCha->GetLevel();
	volNode.ulID = pCha->GetID();
	strncpy_s(volNode.szMapName, sizeof(volNode.szMapName), pCha->GetPlyCtrlCha()->GetSubMap()->GetName(), _TRUNCATE);
	strncpy_s(volNode.szName, sizeof(volNode.szName), pCha->GetName(), _TRUNCATE);

	m_vecVolunteerList.push_back(volNode);

	return true;
}

BOOL CGameApp::DelVolunteer(CCharacter* pCha) {
	if (!pCha->IsVolunteer())
		return false;
	pCha->SetVolunteer(false);

	vector<SVolunteer>::iterator it;
	for (it = m_vecVolunteerList.begin(); it != m_vecVolunteerList.end(); it++) {
		if (!strcmp((*it).szName, pCha->GetName())) {
			m_vecVolunteerList.erase(it);
			return true;
		}
	}

	return false;
}

int CGameApp::GetVolNum() {
	return (int)m_vecVolunteerList.size();
}

SVolunteer* CGameApp::GetVolInfo(int nIndex) {
	if (nIndex < 0 || nIndex >= (int)m_vecVolunteerList.size())
		return NULL;

	return &m_vecVolunteerList[nIndex];
}

SVolunteer* CGameApp::FindVolunteer(const char* szName) {
	vector<SVolunteer>::iterator it;
	for (it = m_vecVolunteerList.begin(); it != m_vecVolunteerList.end(); it++) {
		if (!strcmp((*it).szName, szName)) {
			return (SVolunteer*)&(*it);
		}
	}
	return NULL;
}

void CGameApp::ProcessInterGameMsg(unsigned short usCmd, GateServer* pGate, net::RPacket& pkt) {
	if (!RequireValidGate(pGate, "ProcessInterGameMsg"))
		return;
	if (pGate->GetNameCopy().empty()) {
		ToLogService("network", LogLevel::Warning,
			"ProcessInterGameMsg: rejected cmd={} from unnamed gate", static_cast<int>(usCmd));
		return;
	}
	auto sourceContext = ReadInterServerSourceContext(pkt, usCmd, "ProcessInterGameMsg");
	if (!sourceContext ||
		!RequireInterServerRole(*sourceContext, usCmd, "ProcessInterGameMsg", {InterServerSourceRole::GameServer})) {
		return;
	}

	long lSrcID = 0;
	short sNum = 0;
	long lGatePlayerAddr = 0;
	long lGatePlayerID = 0;
	try {
		const int64_t rawSrcID = pkt.ReadInt64();
		const int64_t rawNum = pkt.ReverseReadInt64();
		const int64_t rawGatePlayerAddr = pkt.ReverseReadInt64();
		const int64_t rawGatePlayerID = pkt.ReverseReadInt64();
		if (!RequireLongRange(rawSrcID, "ProcessInterGameMsg", "srcId") ||
			!RequireShortRange(rawNum, "ProcessInterGameMsg", "routeCount") ||
			!RequireLongRange(rawGatePlayerAddr, "ProcessInterGameMsg", "gatePlayerAddr") ||
			!RequireLongRange(rawGatePlayerID, "ProcessInterGameMsg", "gatePlayerID")) {
			return;
		}
		lSrcID = static_cast<long>(rawSrcID);
		sNum = static_cast<short>(rawNum);
		lGatePlayerAddr = static_cast<long>(rawGatePlayerAddr);
		lGatePlayerID = static_cast<long>(rawGatePlayerID);
	} catch (const std::exception& ex) {
		ToLogService("errors", LogLevel::Error,
			"ProcessInterGameMsg: malformed trailer, cmd={}, reason={}",
			static_cast<int>(usCmd), ex.what());
		return;
	}

	auto requireSingleTargetRoute = [&](const char* cmdName) -> bool {
		if (sNum != 1) {
			ToLogService("network", LogLevel::Warning, "{}: invalid aim count {}, expected 1", cmdName, sNum);
			return false;
		}
		if (lGatePlayerID == 0) {
			ToLogService("network", LogLevel::Warning, "{}: missing gatePlayerID in route trailer", cmdName);
			return false;
		}
		if (lGatePlayerAddr == 0) {
			ToLogService("network", LogLevel::Warning, "{}: missing gatePlayerAddr in route trailer", cmdName);
			return false;
		}
		return true;
	};
	auto requirePositiveSource = [&](const char* cmdName) -> bool {
		if (lSrcID <= 0) {
			ToLogService("network", LogLevel::Warning, "{}: invalid source id {}", cmdName, lSrcID);
			return false;
		}
		return true;
	};
	auto readStringChecked = [&](const char* cmdName, const char* fieldName, bool& ok) -> std::string {
		try {
			std::string value = pkt.ReadString();
			if (!IsStringWithinLimit(value, static_cast<size_t>(kMaxNetworkStringLength), cmdName, fieldName)) {
				ok = false;
				return {};
			}
			return value;
		} catch (const std::exception& ex) {
			ok = false;
			ToLogService("errors", LogLevel::Error, "{}: failed to read string field '{}': {}", cmdName, fieldName, ex.what());
			return {};
		}
	};

	try {
		switch (usCmd) {
	case CMD_MM_UPDATEGUILDBANK: {
		net::msg::MmUpdateGuildBankMessage m;
		net::msg::deserialize(pkt, m);
		if (!RequireIntRange(m.guildId, "CMD_MM_UPDATEGUILDBANK", "guildId"))
			break;
		int guildID = static_cast<int>(m.guildId);
		BEGINGETGATE();
		CPlayer* pCPlayer;
		CCharacter* pCha = 0;
		GateServer* pGateServer;

		CKitbag bag;
		if (!game_db.GetGuildBank(guildID, &bag)) {
			return;
		}

		while (pGateServer = GETNEXTGATE()) {
			if (!BEGINGETPLAYER(pGateServer))
				continue;
			int nCount = 0;
			while (pCPlayer = (CPlayer*)GETNEXTPLAYER(pGateServer)) {
				pCha = pCPlayer->GetMainCha();
				if (!pCha)
					continue;
				if (pCha->GetGuildID() == guildID) {
					//&& pCPlayer->GetBankType() == 2){
					pCPlayer->SynGuildBank(&bag, 0);
				}
			}
		}
		break;
	}
	case CMD_MM_UPDATEGUILDBANKGOLD: {
		net::msg::MmUpdateGuildBankGoldMessage m;
		net::msg::deserialize(pkt, m);
		if (!RequireIntRange(m.guildId, "CMD_MM_UPDATEGUILDBANKGOLD", "guildId"))
			break;
		int guildID = static_cast<int>(m.guildId);
		BEGINGETGATE();
		CPlayer* pCPlayer;
		CCharacter* pCha = 0;
		GateServer* pGateServer;

		unsigned long long gold = game_db.GetGuildBankGold(guildID);

		//  :    
		auto WtPk = net::msg::serialize(net::msg::McUpdateGuildGoldMessage{to_string(gold).c_str()});

		while (pGateServer = GETNEXTGATE()) {
			if (!BEGINGETPLAYER(pGateServer))
				continue;
			int nCount = 0;
			while (pCPlayer = (CPlayer*)GETNEXTPLAYER(pGateServer)) {
				pCha = pCPlayer->GetMainCha();
				if (!pCha)
					continue;
				pCPlayer->GetGuildGold();
				//int canSeeBank = (pCha->guildPermission & emGldPermViewBank);
				//if (pCha->GetGuildID() == guildID && canSeeBank == emGldPermViewBank){
				//	pCha->ReflectINFof(pCha, WtPk);
				//}
			}
		}
		break;
	}
	case CMD_MM_GUILD_MOTTO: {
		bool validPayload = true;
		net::msg::MmGuildMottoMessage mottoMsg;
		mottoMsg.guildId = lSrcID;
		mottoMsg.motto = readStringChecked("CMD_MM_GUILD_MOTTO", "motto", validPayload);
		if (!validPayload)
			break;
		if (!RequireDwordRange(mottoMsg.guildId, "CMD_MM_GUILD_MOTTO", "guildId"))
			break;
		uLong l_gldid = static_cast<uLong>(mottoMsg.guildId);
		const std::string& pszMotto = mottoMsg.motto;
		{
			//??????FindPlayerChaByID
			BEGINGETGATE();
			CPlayer* pCPlayer;
			CCharacter* pCha = 0;
			GateServer* pGateServer;
			while (pGateServer = GETNEXTGATE()) {
				if (!BEGINGETPLAYER(pGateServer))
					continue;
				int nCount = 0;
				while (pCPlayer = (CPlayer*)GETNEXTPLAYER(pGateServer)) {
					if (++nCount > GETPLAYERCOUNT(pGateServer)) {
						//LG("???????????", "??????:%u, %s\n", GETPLAYERCOUNT(pGateServer), "ProcessInterGameMsg::CMD_MM_GUILD_DISBAND");
						ToLogService("errors", LogLevel::Error, "player number:{}, {}", GETPLAYERCOUNT(pGateServer),
									 "ProcessInterGameMsg::CMD_MM_GUILD_DISBAND");
						break;
					}
					pCha = pCPlayer->GetMainCha();
					if (!pCha)
						continue;
					if (pCha->GetGuildID() == l_gldid) // ??????
					{
						pCha->SetGuildMotto(pszMotto.c_str());
						pCha->SyncGuildInfo();
						//pCha->SystemNotice("????????????????");
						//pCha->SystemNotice(RES_STRING(GM_GAMEAPPNET_CPP_00012));
					}
				}
			}
		}
	}
	break;
	case CMD_MM_GUILD_DISBAND: {
		if (!RequireDwordRange(lSrcID, "CMD_MM_GUILD_DISBAND", "guildId"))
			break;
		uLong l_gldid = static_cast<uLong>(lSrcID);
		{
			//??????FindPlayerChaByID
			BEGINGETGATE();
			CPlayer* pCPlayer;
			CCharacter* pCha = 0;
			GateServer* pGateServer;
			while (pGateServer = GETNEXTGATE()) {
				if (!BEGINGETPLAYER(pGateServer))
					continue;
				int nCount = 0;
				while (pCPlayer = (CPlayer*)GETNEXTPLAYER(pGateServer)) {
					if (++nCount > GETPLAYERCOUNT(pGateServer)) {
						//LG("???????????", "??????:%u, %s\n", GETPLAYERCOUNT(pGateServer), "ProcessInterGameMsg::CMD_MM_GUILD_DISBAND");
						ToLogService("errors", LogLevel::Error, "player number:{}, {}", GETPLAYERCOUNT(pGateServer),
									 "ProcessInterGameMsg::CMD_MM_GUILD_DISBAND");
						break;
					}
					pCha = pCPlayer->GetMainCha();
					if (!pCha)
						continue;
					if (pCha->GetGuildID() == l_gldid) // ??????
					{
						auto commandLock = LockPlayerCommand(pCPlayer, "CMD_MM_GUILD_DISBAND");
						pCha->m_CChaAttr.ResetChangeFlag();
						pCha->guildPermission = 0;
						pCha->SetGuildID(0);
						pCha->SetGuildState(0);
						pCha->SynAttr(enumATTRSYN_TRADE);

						pCha->SetGuildName("");
						pCha->SetGuildMotto("");
						pCha->SyncGuildInfo();
						//pCha->SystemNotice("??????????????");
						pCha->SystemNotice(RES_STRING(GM_GAMEAPPNET_CPP_00013));
					}
				}
			}
		}
	}
	break;
	case CMD_MM_GUILD_KICK: {
		bool validPayload = true;
		net::msg::MmGuildKickMessage kickMsg;
		kickMsg.srcId = lSrcID;
		kickMsg.guildName = readStringChecked("CMD_MM_GUILD_KICK", "guildName", validPayload);
		if (!validPayload)
			break;
		if (!RequireValidDbId(kickMsg.srcId, "CMD_MM_GUILD_KICK"))
			break;
		uLong l_chaid = static_cast<uLong>(kickMsg.srcId);
		CCharacter* pCha = FindMainPlayerChaByID(l_chaid);
		if (pCha) {
			auto commandLock = LockCharacterCommand(pCha, "CMD_MM_GUILD_KICK");
			pCha->SetGuildName("");
			const std::string& l_gldname = kickMsg.guildName;
			pCha->guildPermission = 0;
			pCha->SetGuildID(0); //??????ID
			pCha->SetGuildState(0);
			pCha->SetGuildName("");
			pCha->SetGuildMotto("");
			// pCha->SystemNotice("?????????????????[%s].",l_gldname);
			pCha->SystemNotice(RES_STRING(GM_GAMEAPPNET_CPP_00014), l_gldname.c_str());
			pCha->SyncGuildInfo();
		}
	}
	break;
	case CMD_MM_GUILD_APPROVE: {
		net::msg::MmGuildApproveMessage msg;
		msg.srcId = lSrcID;
		net::msg::deserializeBody(pkt, msg);
		Handle_GuildApprove(msg);
		break;
	}
	case CMD_MM_GUILD_REJECT: {
		bool validPayload = true;
		net::msg::MmGuildRejectMessage rejectMsg;
		rejectMsg.srcId = lSrcID;
		rejectMsg.guildName = readStringChecked("CMD_MM_GUILD_REJECT", "guildName", validPayload);
		if (!validPayload)
			break;
		if (!RequireValidDbId(rejectMsg.srcId, "CMD_MM_GUILD_REJECT"))
			break;
		uLong l_chaid = static_cast<uLong>(rejectMsg.srcId);
		CCharacter* pCha = FindMainPlayerChaByID(l_chaid);
		if (pCha) {
			auto commandLock = LockCharacterCommand(pCha, "CMD_MM_GUILD_REJECT");
			pCha->SetGuildID(0);
			pCha->SetGuildState(0);
			pCha->SetGuildName("");

			//pCha->SystemNotice("??????[%s]????????????.",pkt.ReadString());
			pCha->SystemNotice(RES_STRING(GM_GAMEAPPNET_CPP_00016), rejectMsg.guildName.c_str());
		}
	}
	break;
	case CMD_MM_QUERY_CHAPING: {
		if (!requirePositiveSource("CMD_MM_QUERY_CHAPING"))
			break;
		if (!requireSingleTargetRoute("CMD_MM_QUERY_CHAPING"))
			break;
		bool validPayload = true;
		net::msg::MmQueryChaPingMessage pingMsg;
		pingMsg.srcId = lSrcID;
		pingMsg.chaName = readStringChecked("CMD_MM_QUERY_CHAPING", "chaName", validPayload);
		if (!validPayload)
			break;
		const std::string& cszChaName = pingMsg.chaName;
		CCharacter* pCCha = FindPlayerChaByName(cszChaName.c_str());
		if (!pCCha)
			break;
		auto commandLock = LockCharacterCommand(pCCha, "CMD_MM_QUERY_CHAPING");
		int gateIndex = g_gmsvr ? g_gmsvr->GetGateIndex(pGate) : -1;
		if (gateIndex < 0) {
			ToLogService("network", LogLevel::Error, "CMD_MM_QUERY_CHAPING: invalid gate route for srcId={}", lSrcID);
			break;
		}

		//  :  +  trailer
		auto WtPk = net::msg::serialize(net::msg::McPingMessage{
			(int64_t)GetTickCount(), static_cast<int64_t>(gateIndex), lSrcID, lGatePlayerID, lGatePlayerAddr
		});
		WtPk.WriteInt64(1);
		pCCha->ReflectINFof(pCCha, WtPk);

		break;
	}
	case CMD_MM_QUERY_CHA: {
		if (!requirePositiveSource("CMD_MM_QUERY_CHA"))
			break;
		if (!requireSingleTargetRoute("CMD_MM_QUERY_CHA"))
			break;
		bool validPayload = true;
		net::msg::MmQueryChaMessage queryMsg;
		queryMsg.srcId = lSrcID;
		queryMsg.chaName = readStringChecked("CMD_MM_QUERY_CHA", "chaName", validPayload);
		if (!validPayload)
			break;
		const std::string& cszChaName = queryMsg.chaName;
		CCharacter* pCCha = FindPlayerChaByName(cszChaName.c_str());
		if (!pCCha || !pCCha->GetSubMap())
			break;
		auto commandLock = LockCharacterCommand(pCCha, "CMD_MM_QUERY_CHA");

		//  :      +  trailer
		auto WtPk = net::msg::serialize(net::msg::McQueryChaMessage{
			lSrcID, pCCha->GetName(), pCCha->GetSubMap()->GetName(), (int64_t)pCCha->GetPos().x,
			(int64_t)pCCha->GetPos().y, pCCha->GetID()
		});
		WtPk.WriteInt64(lGatePlayerID);
		WtPk.WriteInt64(lGatePlayerAddr);
		WtPk.WriteInt64(1);
		if (!pGate || !pGate->IsValid()) {
			ToLogService("network", LogLevel::Warning, "CMD_MM_QUERY_CHA: invalid gate route for srcId={}", lSrcID);
			break;
		}
		pGate->SendData(WtPk);

		break;
	}
	case CMD_MM_QUERY_CHAITEM: {
		if (!requirePositiveSource("CMD_MM_QUERY_CHAITEM"))
			break;
		if (!requireSingleTargetRoute("CMD_MM_QUERY_CHAITEM"))
			break;
		bool validPayload = true;
		net::msg::MmQueryChaItemMessage queryItemMsg;
		queryItemMsg.srcId = lSrcID;
		queryItemMsg.chaName = readStringChecked("CMD_MM_QUERY_CHAITEM", "chaName", validPayload);
		if (!validPayload)
			break;
		const std::string& cszChaName = queryItemMsg.chaName;
		CCharacter* pCCha = FindPlayerChaByName(cszChaName.c_str());
		if (!pCCha)
			break;
		auto commandLock = LockCharacterCommand(pCCha, "CMD_MM_QUERY_CHAITEM");
		pCCha->m_CKitbag.SetChangeFlag();

		//  :      (-)
		{
			auto kitbag = pCCha->BuildKitbagInfo(pCCha->m_CKitbag, enumSYN_KITBAG_INIT);
			auto WtPk = net::msg::serialize(net::msg::McQueryChaKitbagMessage{
				lSrcID, kitbag, lGatePlayerID, lGatePlayerAddr, 1
			});
			if (!pGate || !pGate->IsValid()) {
				ToLogService("network", LogLevel::Warning, "CMD_MM_QUERY_CHAITEM: invalid gate route for srcId={}", lSrcID);
				break;
			}
			pGate->SendData(WtPk);
		}

		break;
	}
	case CMD_MM_CALL_CHA: {
		if (!requirePositiveSource("CMD_MM_CALL_CHA"))
			break;
		net::msg::MmCallChaMessage msg;
		msg.srcId = lSrcID;
		net::msg::deserializeBody(pkt, msg);
		Handle_CallCha(msg);
		break;
	}
	case CMD_MM_GOTO_CHA: {
		if (!requirePositiveSource("CMD_MM_GOTO_CHA"))
			break;
		net::msg::MmGotoChaMessage msg;
		msg.srcId = lSrcID;
		net::msg::deserializeBody(pkt, msg);
		if (msg.mode == 1 && !requireSingleTargetRoute("CMD_MM_GOTO_CHA(mode=1)"))
			break;
		Handle_GotoCha(pGate, lGatePlayerID, lGatePlayerAddr, msg);
		break;
	}
	case CMD_MM_KICK_CHA: {
		if (!requirePositiveSource("CMD_MM_KICK_CHA"))
			break;
		net::msg::MmKickChaMessage msg;
		msg.srcId = lSrcID;
		net::msg::deserializeBody(pkt, msg);
		Handle_KickCha(msg);
		break;
	}
	case CMD_MM_NOTICE: {
		bool validPayload = true;
		net::msg::MmNoticeMessage noticeMsg;
		noticeMsg.content = readStringChecked("CMD_MM_NOTICE", "content", validPayload);
		if (!validPayload)
			break;
		if (!IsStringWithinLimit(noticeMsg.content, static_cast<size_t>(kMaxNoticeStringLength), "CMD_MM_NOTICE", "content"))
			break;
		LocalNotice(noticeMsg.content.c_str());

		break;
	}
	case CMD_MM_CHA_NOTICE: {
		bool validPayload = true;
		net::msg::MmChaNoticeMessage chaNoticeMsg;
		chaNoticeMsg.content = readStringChecked("CMD_MM_CHA_NOTICE", "content", validPayload);
		chaNoticeMsg.chaName = readStringChecked("CMD_MM_CHA_NOTICE", "chaName", validPayload);
		if (!validPayload)
			break;
		if (!IsStringWithinLimit(chaNoticeMsg.content, static_cast<size_t>(kMaxNoticeStringLength), "CMD_MM_CHA_NOTICE", "content"))
			break;
		const std::string& cszNotiCont = chaNoticeMsg.content;
		const std::string& cszChaName = chaNoticeMsg.chaName;

		if (cszChaName.empty())
			LocalNotice(cszNotiCont.c_str());
		else {
			CCharacter* pCCha = FindPlayerChaByName(cszChaName.c_str());
			if (!pCCha)
				break;
			auto commandLock = LockCharacterCommand(pCCha, "CMD_MM_CHA_NOTICE");

			//  :  
			auto wpk = net::msg::serialize(net::msg::McSysInfoMessage{cszNotiCont});
			pCCha->ReflectINFof(pCCha, wpk);
		}

		break;
	}
	case CMD_MM_DO_STRING: {
		bool validPayload = true;
		net::msg::MmDoStringMessage doStrMsg;
		doStrMsg.luaCode = readStringChecked("CMD_MM_DO_STRING", "luaCode", validPayload);
		if (!validPayload)
			break;
		ToLogService("lua", LogLevel::Warning,
			"CMD_MM_DO_STRING rejected: remote Lua execution is disabled, srcId={}", lSrcID);
		break;
	}
	case CMD_MM_LOGIN: {
		bool validPayload = true;
		net::msg::MmLoginMessage loginMsg;
		loginMsg.chaName = readStringChecked("CMD_MM_LOGIN", "chaName", validPayload);
		if (!validPayload)
			break;
		g_pGameApp->AfterPlayerLogin(loginMsg.chaName.c_str());

		break;
	}
	case CMD_MM_GUILD_CHALL_PRIZEMONEY: {
		if (!requirePositiveSource("CMD_MM_GUILD_CHALL_PRIZEMONEY"))
			break;
		net::msg::MmGuildChallPrizeMoneyMessage msg;
		net::msg::deserialize(pkt, msg);
		Handle_GuildChallPrizeMoney(msg);
		break;
	}
	case CMD_MM_ADDCREDIT: {
		if (!requirePositiveSource("CMD_MM_ADDCREDIT"))
			break;
		net::msg::MmAddCreditMessage msg;
		net::msg::deserialize(pkt, msg);
		Handle_AddCredit(msg);
		break;
	}
	case CMD_MM_STORE_BUY: {
		net::msg::MmStoreBuyMessage msg;
		net::msg::deserialize(pkt, msg);
		Handle_StoreBuy(msg);
		break;
	}
	case CMD_MM_ADDMONEY: {
		if (!requirePositiveSource("CMD_MM_ADDMONEY"))
			break;
		net::msg::MmAddMoneyMessage msg;
		net::msg::deserialize(pkt, msg);
		Handle_AddMoney(msg);
		break;
	}
	case CMD_MM_AUCTION: {
		net::msg::MmAuctionMessage msg;
		net::msg::deserialize(pkt, msg);
		if (!RequireValidDbId(msg.charDbId, "CMD_MM_AUCTION"))
			break;

		CCharacter* pCha = NULL;
		CPlayer* pPlayer = g_pGameApp->GetPlayerByDBID(static_cast<DWORD>(msg.charDbId));
		if (pPlayer) {
			auto commandLock = LockPlayerCommand(pPlayer, "CMD_MM_AUCTION");
			pCha = pPlayer->GetMainCha();
			if (pCha) {
				g_luaAPI.Call("AuctionEnd", pCha);
			}
		}

		break;
	}
		}
	} catch (const std::exception& ex) {
		ToLogService("errors", LogLevel::Error,
			"ProcessInterGameMsg: cmd={} failed, reason={}",
			static_cast<int>(usCmd), ex.what());
	}
}

void CGameApp::ProcessGroupBroadcast(unsigned short usCmd, GateServer* pGate, net::RPacket& pkt) {
	const auto gateName = pGate ? pGate->GetNameCopy() : std::string("<null>");
	ToLogService("network", LogLevel::Warning,
		"ProcessGroupBroadcast: unsupported broadcast cmd={} from gate={}",
		static_cast<int>(usCmd), gateName.c_str());
}

void CGameApp::Handle_StoreBuy(const net::msg::MmStoreBuyMessage& msg) {
	// Trade Server (InfoNet)  -- CStoreSystem
}

void CGameApp::Handle_AddMoney(const net::msg::MmAddMoneyMessage& msg) {
	if (!RequireValidDbId(msg.charDbId, "Handle_AddMoney") ||
		!RequirePositiveDwordAmount(msg.money, "Handle_AddMoney")) {
		return;
	}
	CPlayer* pPlayer = g_pGameApp->GetPlayerByDBID(static_cast<DWORD>(msg.charDbId));
	if (pPlayer) {
		auto commandLock = LockPlayerCommand(pPlayer, "Handle_AddMoney");
		CCharacter* pCha = pPlayer->GetMainCha();
		if (!pCha)
			return;
		pCha->AddMoney("??", static_cast<DWORD>(msg.money));
	}
}

void CGameApp::Handle_AddCredit(const net::msg::MmAddCreditMessage& msg) {
	if (!RequireValidDbId(msg.charDbId, "Handle_AddCredit") ||
		!RequirePositiveLongAmount(msg.amount, "Handle_AddCredit")) {
		return;
	}
	CPlayer* pPlayer = GetPlayerByDBID(static_cast<DWORD>(msg.charDbId));
	if (pPlayer) {
		auto commandLock = LockPlayerCommand(pPlayer, "Handle_AddCredit");
		CCharacter* pCha = pPlayer->GetMainCha();
		if (!pCha)
			return;
		long currentCredit = static_cast<long>(pCha->GetCredit());
		long amount = static_cast<long>(msg.amount);
		if (currentCredit > (std::numeric_limits<long>::max)() - amount) {
			ToLogService("errors", LogLevel::Error,
				"Handle_AddCredit: credit overflow, charDbId={}, current={}, amount={}",
				msg.charDbId, currentCredit, amount);
			return;
		}
		pCha->SetCredit(currentCredit + amount);
		pCha->SynAttr(enumATTRSYN_TASK);
	}
}

void CGameApp::Handle_GuildChallPrizeMoney(const net::msg::MmGuildChallPrizeMoneyMessage& msg) {
	if (!RequireValidDbId(msg.charDbId, "Handle_GuildChallPrizeMoney") ||
		!RequirePositiveDwordAmount(msg.money, "Handle_GuildChallPrizeMoney")) {
		return;
	}
	DWORD dwChaDBID = static_cast<DWORD>(msg.charDbId);
	DWORD dwMoney = static_cast<DWORD>(msg.money);
	CPlayer* pPlayer = GetPlayerByDBID(dwChaDBID);
	if (pPlayer) {
		auto commandLock = LockPlayerCommand(pPlayer, "Handle_GuildChallPrizeMoney");
		CCharacter* pCha = pPlayer->GetMainCha();
		if (!pCha)
			return;
		pCha->AddMoney(RES_STRING(GM_GAMEAPPNET_CPP_00017), dwMoney);
		pCha->SystemNotice(RES_STRING(GM_GAMEAPPNET_CPP_00010), pCha->GetGuildName(), dwMoney);
		ToLogService(
			"common",
			"congratulate you leading consortia [{}] ID [{}] get win in consortia battle, gain bounty [{}]",
			pCha->GetGuildName(),
			pCha->GetGuildID(), dwMoney);
	}
}

void CGameApp::Handle_KickCha(const net::msg::MmKickChaMessage& msg) {
	if (!IsStringWithinLimit(msg.targetName, static_cast<size_t>(kMaxNetworkStringLength), "Handle_KickCha", "targetName") ||
		msg.kickDuration < 0 || msg.kickDuration > static_cast<int64_t>((std::numeric_limits<long>::max)())) {
		ToLogService("errors", LogLevel::Error, "Handle_KickCha: invalid kick request for '{}'", msg.targetName.c_str());
		return;
	}
	CCharacter* pCCha = FindPlayerChaByName(msg.targetName.c_str());
	if (!pCCha || !pCCha->GetSubMap() || !pCCha->GetPlayer())
		return;
	auto commandLock = LockCharacterCommand(pCCha, "Handle_KickCha");
	KICKPLAYER(pCCha->GetPlayer(), static_cast<long>(msg.kickDuration));
	g_pGameApp->GoOutGame(pCCha->GetPlayer(), true);
}

void CGameApp::Handle_GotoCha(GateServer* pGate, long lGatePlayerID, long lGatePlayerAddr, const net::msg::MmGotoChaMessage& msg) {
	if (!IsStringWithinLimit(msg.targetName, static_cast<size_t>(kMaxNetworkStringLength), "Handle_GotoCha", "targetName") ||
		!IsStringWithinLimit(msg.mapName, static_cast<size_t>(kMaxNetworkStringLength), "Handle_GotoCha", "mapName") ||
		!RequireLongRange(msg.posX, "Handle_GotoCha", "posX") ||
		!RequireLongRange(msg.posY, "Handle_GotoCha", "posY") ||
		!RequireLongRange(msg.copyNo, "Handle_GotoCha", "copyNo")) {
		return;
	}
	CCharacter* pCCha = FindPlayerChaByName(msg.targetName.c_str());
	if (!pCCha || !pCCha->GetSubMap())
		return;
	auto commandLock = LockCharacterCommand(pCCha, "Handle_GotoCha");
	switch (msg.mode) {
	case 1: {
		auto WtPk = net::msg::serialize(net::msg::MmGotoChaMessage{
			msg.srcId, msg.srcName, 2, {}, pCCha->IsBoat() ? 1LL : 0LL, pCCha->GetSubMap()->GetName(),
			(int64_t)pCCha->GetPos().x, (int64_t)pCCha->GetPos().y, (int64_t)pCCha->GetSubMap()->GetCopyNO()
		});
		WtPk.WriteInt64(lGatePlayerID);
		WtPk.WriteInt64(lGatePlayerAddr);
		WtPk.WriteInt64(1);
		if (!pGate || !pGate->IsValid()) {
			ToLogService("network", LogLevel::Warning, "CMD_MM_GOTO_CHA(mode=1): invalid gate route for srcId={}", msg.srcId);
			break;
		}
		pGate->SendData(WtPk);
		break;
	}
	case 2: {
		if (msg.mapName.empty())
			break;
		if ((msg.isBoat != 0) != pCCha->IsBoat())
			break;
		pCCha->SwitchMap(pCCha->GetSubMap(), msg.mapName.c_str(),
			static_cast<Long>(msg.posX), static_cast<Long>(msg.posY), true, enumSWITCHMAP_CARRY, static_cast<Long>(msg.copyNo));
		break;
	}
	}
}

void CGameApp::Handle_CallCha(const net::msg::MmCallChaMessage& msg) {
	if (!IsStringWithinLimit(msg.targetName, static_cast<size_t>(kMaxNetworkStringLength), "Handle_CallCha", "targetName") ||
		!IsStringWithinLimit(msg.mapName, static_cast<size_t>(kMaxNetworkStringLength), "Handle_CallCha", "mapName") ||
		msg.mapName.empty() ||
		!RequireLongRange(msg.posX, "Handle_CallCha", "posX") ||
		!RequireLongRange(msg.posY, "Handle_CallCha", "posY") ||
		!RequireLongRange(msg.copyNo, "Handle_CallCha", "copyNo")) {
		return;
	}
	CCharacter* pCCha = FindPlayerChaByName(msg.targetName.c_str());
	if (!pCCha || !pCCha->GetSubMap())
		return;
	auto commandLock = LockCharacterCommand(pCCha, "Handle_CallCha");
	if ((msg.isBoat != 0) != pCCha->IsBoat())
		return;
	pCCha->SwitchMap(pCCha->GetSubMap(), msg.mapName.c_str(),
		static_cast<Long>(msg.posX), static_cast<Long>(msg.posY), true, enumSWITCHMAP_CARRY, static_cast<Long>(msg.copyNo));
}

void CGameApp::Handle_GuildApprove(const net::msg::MmGuildApproveMessage& msg) {
	if (!RequireValidDbId(msg.srcId, "Handle_GuildApprove") ||
		msg.guildId <= 0 || msg.guildId > static_cast<int64_t>((std::numeric_limits<int>::max)()) ||
		!IsStringWithinLimit(msg.guildName, static_cast<size_t>(kMaxNetworkStringLength), "Handle_GuildApprove", "guildName") ||
		!IsStringWithinLimit(msg.guildMotto, static_cast<size_t>(kMaxNetworkStringLength), "Handle_GuildApprove", "guildMotto")) {
		return;
	}
	CCharacter* pCha = FindMainPlayerChaByID(static_cast<uLong>(msg.srcId));
	if (pCha) {
		auto commandLock = LockCharacterCommand(pCha, "Handle_GuildApprove");
		pCha->SetGuildID(static_cast<int>(msg.guildId));
		pCha->SetGuildState(0);
		pCha->SetGuildName(msg.guildName.c_str());
		pCha->SetGuildMotto(msg.guildMotto.c_str());
		pCha->SystemNotice(RES_STRING(GM_GAMEAPPNET_CPP_00015), msg.guildName.c_str());
		pCha->SyncGuildInfo();
	}
}

void CGameApp::ProcessGarner2Update(const net::msg::PmGarner2UpdateLegacyMessage& msg)
{
	long chaid[6];
	CPlayer* pplay;
	for (int i = 0; i < 6; ++i) chaid[i] = static_cast<long>(msg.chaIds[i]);
	if (0 != chaid[0]) {
		pplay = FindPlayerByDBChaID(chaid[0]);
		if (pplay) {
			auto commandLock = LockPlayerCommand(pplay, "ProcessGarner2Update");
			pplay->SetGarnerWiner(0);
		}
	}

	for (int i = 1; i < 6 && chaid[i]; i++) {
		pplay = FindPlayerByDBChaID(chaid[i]);
		if (pplay) {
			auto commandLock = LockPlayerCommand(pplay, "ProcessGarner2Update");
			pplay->SetGarnerWiner(i);
		}
	}
}

void CGameApp::ProcessDynMapEntry(GateServer* pGate, const net::msg::MapEntryMessage& mapMsg) {
	//  : 1-    = srcMapName (    szTarMapN),
	// 2-  = targetMapName (    szSrcMapN).    .
	const auto& szTarMapN = mapMsg.srcMapName;
	const auto& szSrcMapN = mapMsg.targetMapName;
	if (!IsStringWithinLimit(szTarMapN, static_cast<size_t>(kMaxNetworkStringLength), "ProcessDynMapEntry", "srcMapName") ||
		!IsStringWithinLimit(szSrcMapN, static_cast<size_t>(kMaxNetworkStringLength), "ProcessDynMapEntry", "targetMapName")) {
		return;
	}

	switch (mapMsg.subType) {
	case enumMAPENTRY_CREATE: {
		if (!RequireLongRange(mapMsg.posX, "ProcessDynMapEntry(create)", "posX") ||
			!RequireLongRange(mapMsg.posY, "ProcessDynMapEntry(create)", "posY") ||
			!RequireNonNegativeShortRange(mapMsg.mapCopyNum, "ProcessDynMapEntry(create)", "mapCopyNum") ||
			!RequireNonNegativeShortRange(mapMsg.copyPlayerNum, "ProcessDynMapEntry(create)", "copyPlayerNum")) {
			break;
		}
		CMapRes* pCMapRes;
		SubMap* pCMap;
		pCMapRes = FindMapByName(szTarMapN.c_str());
		if (!pCMapRes) {
			break;
		}
		pCMap = pCMapRes->GetCopy();
		if (!pCMap) {
			ToLogService("common", LogLevel::Error,
				"ProcessDynMapEntry create failed: no map copy for {}", szTarMapN.c_str());
			break;
		}
		Long lPosX = static_cast<Long>(mapMsg.posX);
		Long lPosY = static_cast<Long>(mapMsg.posY);
		Short sMapCopyNum = static_cast<Short>(mapMsg.mapCopyNum);
		Short sCopyPlyNum = static_cast<Short>(mapMsg.copyPlayerNum);
		CDynMapEntryCell CEntryCell;
		CEntryCell.SetMapName(szTarMapN.c_str());
		CEntryCell.SetTMapName(szSrcMapN.c_str());
		CEntryCell.SetEntiPos(lPosX, lPosY);
		CDynMapEntryCell* pCEntry = g_CDMapEntry.Add(&CEntryCell);
		if (pCEntry) {
			pCEntry->SetCopyNum(sMapCopyNum);
			pCEntry->SetCopyPlyNum(sCopyPlyNum);
			Short sLineNum = static_cast<Short>(mapMsg.luaScriptLines.size());
			if (mapMsg.luaScriptLines.size() > static_cast<size_t>(kMaxMapEntryScriptLines)) {
				ToLogService("lua", LogLevel::Warning,
					"ProcessDynMapEntry create rejected: inline Lua scripts are disabled, lines={}",
					mapMsg.luaScriptLines.size());
				g_CDMapEntry.Del(pCEntry);
				break;
			}
			if (g_cchLogMapEntry)
				//LG("??????????", "????????????????? %s --> %s[%u, %u]????????? %d\n", szSrcMapN, szTarMapN, lPosX, lPosY, sLineNum);
				ToLogService("common", "receive request to create entry??position {} --> {}[{}, {}]??script line {}",
							 szSrcMapN.c_str(), szTarMapN.c_str(), lPosX, lPosY, sLineNum);
			g_luaAPI.Call("config_entry", pCEntry);

			if (pCEntry->GetEntiID() > 0) {
				if (!g_pCSystemCha) {
					ToLogService("common", LogLevel::Error,
						"ProcessDynMapEntry create failed: system character is null");
					g_CDMapEntry.Del(pCEntry);
					break;
				}
				SItemGrid SItemCont;
				SItemCont.sID = (Short)pCEntry->GetEntiID();
				SItemCont.sNum = 1;
				SItemCont.SetDBParam(-1, 0);
				SItemCont.chForgeLv = 0;
				SItemCont.SetInstAttrInvalid();
				CItem* pCItem = pCMap->ItemSpawn(&SItemCont, lPosX, lPosY, enumITEM_APPE_NATURAL, 0,
												 g_pCSystemCha->GetID(), g_pCSystemCha->GetHandle(), -1, -1,
												 pCEntry->GetEvent());
				if (pCItem) {
					pCItem->SetOnTick(0);
					pCEntry->SetEnti(pCItem);
				}
				else {
					if (g_cchLogMapEntry)
						//LG("??????????", "?????????????? %s --> %s[%u, %u]?????? %u ???????\n", szSrcMapN, szTarMapN, lPosX, lPosY, SItemCont.sID);
						ToLogService("common", "create entry failed??position {} --> {}[{}, {}]??item {} create failed",
									 szSrcMapN.c_str(), szTarMapN.c_str(), lPosX, lPosY, SItemCont.sID);
					g_CDMapEntry.Del(pCEntry);
					break;
				}
			}
			//  :     
			auto wpk = net::msg::serialize(net::msg::GmMapEntryResultMessage{
				szSrcMapN, szTarMapN, (int64_t)enumMAPENTRY_RETURN, (int64_t)enumMAPENTRYO_CREATE_SUC
			});

			BEGINGETGATE();
			GateServer* pGateServer = NULL;
			while (pGateServer = GETNEXTGATE()) {
				pGateServer->SendData(wpk);
				break;
			}
			if (g_cchLogMapEntry)
				//LG("??????????", "?????????????? %s --> %s[%u, %u] \n", szSrcMapN, szTarMapN, lPosX, lPosY);
				ToLogService("common", "create entry success??position {} --> {}[{}, {}] ", szSrcMapN.c_str(),
							 szTarMapN.c_str(), lPosX, lPosY);

			g_luaAPI.Call("after_create_entry", pCEntry);
		}
	}
	break;
	case enumMAPENTRY_SUBPLAYER: {
		if (!RequireNonNegativeShortRange(mapMsg.copyNo, "ProcessDynMapEntry(subplayer)", "copyNo") ||
			!RequireNonNegativeShortRange(mapMsg.numPlayers, "ProcessDynMapEntry(subplayer)", "numPlayers")) {
			break;
		}
		Short sCopyNO = static_cast<Short>(mapMsg.copyNo);
		Short sSubNum = static_cast<Short>(mapMsg.numPlayers);

		CDynMapEntryCell* pCEntry = g_CDMapEntry.GetEntry(szSrcMapN.c_str());
		if (pCEntry) {
			CMapEntryCopyCell* pCCopyInfo = pCEntry->GetCopy(sCopyNO);
			if (pCCopyInfo)
				pCCopyInfo->AddCurPlyNum(-1 * sSubNum);
		}
	}
	break;
	case enumMAPENTRY_SUBCOPY: {
		if (!RequireNonNegativeShortRange(mapMsg.copyNo, "ProcessDynMapEntry(subcopy)", "copyNo"))
			break;
		Short sCopyNO = static_cast<Short>(mapMsg.copyNo);

		CDynMapEntryCell* pCEntry = g_CDMapEntry.GetEntry(szSrcMapN.c_str());
		if (pCEntry) {
			pCEntry->ReleaseCopy(sCopyNO);
		}
		//  :     
		net::msg::MapEntryMessage meMsg;
		meMsg.srcMapName = szSrcMapN;
		meMsg.targetMapName = szTarMapN;
		meMsg.subType = net::msg::MAPENTRY_RETURN;
		meMsg.resultCode = enumMAPENTRYO_COPY_CLOSE_SUC;
		meMsg.returnCopyNo = sCopyNO;
		auto wpk = net::msg::serialize(meMsg, CMD_MT_MAPENTRY);

		BEGINGETGATE();
		GateServer* pGateServer = NULL;
		while (pGateServer = GETNEXTGATE()) {
			pGateServer->SendData(wpk);
			break;
		}
	}
	break;
	case enumMAPENTRY_DESTROY: {
		CDynMapEntryCell* pCEntry = g_CDMapEntry.GetEntry(szSrcMapN.c_str());
		if (g_cchLogMapEntry)
			//LG("??????????", "????????????????? %s --> %s\n", szSrcMapN, szTarMapN);
			ToLogService("common", "receive request to destroy entry??position {} --> {}", szSrcMapN.c_str(),
						 szTarMapN.c_str());
		if (pCEntry) {
			string strScript = "after_destroy_entry_";
			strScript += szSrcMapN;
			g_luaAPI.Call(strScript.c_str(), pCEntry);
			g_CDMapEntry.Del(pCEntry);

			//  :     
			auto wpk = net::msg::serialize(net::msg::GmMapEntryResultMessage{
				szSrcMapN, szTarMapN, (int64_t)enumMAPENTRY_RETURN, (int64_t)enumMAPENTRYO_DESTROY_SUC
			});

			BEGINGETGATE();
			GateServer* pGateServer = NULL;
			while (pGateServer = GETNEXTGATE()) {
				pGateServer->SendData(wpk);
				break;
			}
			if (g_cchLogMapEntry)
				//LG("??????????", "?????????????? %s --> %s\n", szSrcMapN, szTarMapN);
				ToLogService("common", "destroy entry success??position {} --> {}", szSrcMapN.c_str(),
							 szTarMapN.c_str());
		}
	}
	break;
	case enumMAPENTRY_COPYPARAM: {
		if (!RequireNonNegativeShortRange(mapMsg.copyId, "ProcessDynMapEntry(copyparam)", "copyId"))
			break;
		CMapRes* pCMapRes;
		SubMap* pCMap;
		pCMapRes = FindMapByName(szTarMapN.c_str());
		if (!pCMapRes)
			break;
		pCMap = pCMapRes->GetCopy(static_cast<Short>(mapMsg.copyId));
		if (!pCMap)
			break;
		for (dbc::Char i = 0; i < defMAPCOPY_INFO_PARAM_NUM; i++)
			pCMap->SetInfoParam(i, static_cast<Long>(mapMsg.params[i]));
	}
	break;
	case enumMAPENTRY_COPYRUN: {
		if (!RequireNonNegativeShortRange(mapMsg.copyId, "ProcessDynMapEntry(copyrun)", "copyId") ||
			!RequireLongRange(mapMsg.condValue, "ProcessDynMapEntry(copyrun)", "condValue"))
			break;
		CMapRes* pCMapRes;
		SubMap* pCMap;
		pCMapRes = FindMapByName(szTarMapN.c_str());
		if (!pCMapRes)
			break;
		pCMap = pCMapRes->GetCopy(static_cast<Short>(mapMsg.copyId));
		if (!pCMap)
			break;

		Char chType = static_cast<Char>(mapMsg.condType);
		Long lVal = static_cast<Long>(mapMsg.condValue);
		pCMapRes->SetCopyStartCondition(chType, lVal);
	}
	break;
	case enumMAPENTRY_RETURN: {
		CMapRes* pCMap = FindMapByName(szTarMapN.c_str(), true);
		if (!pCMap)
			break;
		switch (mapMsg.resultCode) {
		case enumMAPENTRYO_CREATE_SUC: {
			pCMap->CheckEntryState(enumMAPENTRY_STATE_OPEN);
			if (g_cchLogMapEntry)
				//LG("??????????", "????????????????? %s --> %s\n", szSrcMapN, szTarMapN);
				ToLogService("common", "receive entry create success ??position {} --> {}", szSrcMapN.c_str(),
							 szTarMapN.c_str());
		}
		break;
		case enumMAPENTRYO_DESTROY_SUC: {
			if (g_cchLogMapEntry)
				//LG("??????????", "???????????????? %s --> %s\n", szSrcMapN, szTarMapN);
				ToLogService("common", "receive entry destroy success??position {} --> {}", szSrcMapN.c_str(),
							 szTarMapN.c_str());
			pCMap->CheckEntryState(enumMAPENTRY_STATE_CLOSE_SUC);
		}
		break;
		case enumMAPENTRYO_COPY_CLOSE_SUC: {
			pCMap->CopyClose(static_cast<Short>(mapMsg.returnCopyNo));
		}
		break;
		default:
			break;
		}
	}
	break;
	default:
		break;
	};
}
