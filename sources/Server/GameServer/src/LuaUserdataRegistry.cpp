#include "stdafx.h"
#include "LuaUserdataRegistry.h"

#include "Character.h"
#include "EntityAlloc.h"
#include "EventEntity.h"
#include "GameApp.h"
#include "Item.h"
#include "Npc.h"
#include "Player.h"
#include "WorldEudemon.h"

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace
{
	using Token = luabridge::detail::UserdataLifetimeToken;

	enum class ItemOwnerKind : std::uint32_t
	{
		Unknown = 0,
		CharacterKitbag = 1,
		CharacterTempKitbag = 2,
		CharacterEquip = 3,
		PlayerBank = 4,
		GroundItem = 5,
		Scoped = 6,
	};

	struct RegistryEntry
	{
		LuaUserdataRegistry::TokenKind kind = LuaUserdataRegistry::TokenKind::None;
		LuaUserdataRegistry::ScopedKind scopedKind = LuaUserdataRegistry::ScopedKind::Unknown;
		ItemOwnerKind itemOwner = ItemOwnerKind::Unknown;
		std::uint64_t generation = 0;
		std::uintptr_t pointer = 0;
		std::uint64_t id = 0;
		std::int64_t handle = 0;
		std::uint64_t fingerprint = 0;
		std::uint64_t scopeId = 0;
		int bankNo = 0;
		int slotType = 0;
		int slotIndex = 0;
	};

	std::mutex g_registryMutex;
	std::unordered_map<std::uintptr_t, RegistryEntry> g_entries;
	std::uint64_t g_nextGeneration = 1;
	std::uint64_t g_nextScopeId = 1;
	thread_local std::vector<std::uint64_t> t_scopeStack;

	std::uintptr_t RawPointer(const void* pointer) noexcept
	{
		return reinterpret_cast<std::uintptr_t>(pointer);
	}

	std::uint64_t NextGenerationLocked() noexcept
	{
		const std::uint64_t generation = g_nextGeneration++;
		if (g_nextGeneration == 0)
			g_nextGeneration = 1;
		return generation == 0 ? g_nextGeneration++ : generation;
	}

	std::uint64_t CurrentScopeId() noexcept
	{
		return t_scopeStack.empty() ? 0 : t_scopeStack.back();
	}

	bool IsScopeActive(std::uint64_t scopeId) noexcept
	{
		return scopeId != 0 && std::find(t_scopeStack.begin(), t_scopeStack.end(), scopeId) != t_scopeStack.end();
	}

	Token MakeToken(const RegistryEntry& entry) noexcept
	{
		Token token;
		token.generation = entry.generation;
		token.pointer = entry.pointer;
		token.kind = static_cast<std::uint32_t>(entry.kind);
		token.reserved = static_cast<std::uint32_t>(entry.scopedKind);
		token.id = entry.id;
		token.handle = entry.handle;
		return token;
	}

	void MixHash(std::uint64_t& hash, std::uint64_t value) noexcept
	{
		hash ^= value;
		hash *= 1099511628211ull;
	}

	std::uint64_t FingerprintItemGrid(const SItemGrid& item) noexcept
	{
		std::uint64_t hash = 1469598103934665603ull;
		MixHash(hash, static_cast<std::uint64_t>(static_cast<std::uint16_t>(item.sID)));
		MixHash(hash, static_cast<std::uint64_t>(item.dwDBID));
		return hash;
	}

	bool AssignKitbagOwner(RegistryEntry& entry,
	                       CKitbag* kitbag,
	                       SItemGrid* item,
	                       ItemOwnerKind ownerKind,
	                       std::uint64_t ownerId,
	                       std::int64_t ownerHandle,
	                       int bankNo = 0) noexcept
	{
		if (!kitbag || !item)
			return false;

		const short capacity = kitbag->GetCapacity();
		for (int type = 0; type < enumKBITEM_TYPE_NUM; ++type)
		{
			for (short index = 0; index < capacity; ++index)
			{
				if (kitbag->GetGridContByID(index, static_cast<short>(type)) != item)
					continue;

				entry.kind = LuaUserdataRegistry::TokenKind::ItemGrid;
				entry.itemOwner = ownerKind;
				entry.id = ownerId;
				entry.handle = ownerHandle;
				entry.bankNo = bankNo;
				entry.slotType = type;
				entry.slotIndex = index;
				return true;
			}
		}

		return false;
	}

	bool AssignCharacterItemOwner(RegistryEntry& entry, CCharacter* character, SItemGrid* item) noexcept
	{
		if (!character || !item || !character->IsValid())
			return false;

		const std::uint64_t ownerId = character->GetID();
		const std::int64_t ownerHandle = character->GetHandle();

		if (AssignKitbagOwner(entry, &character->m_CKitbag, item, ItemOwnerKind::CharacterKitbag, ownerId, ownerHandle))
			return true;

		if (AssignKitbagOwner(entry, character->m_pCKitbagTmp, item, ItemOwnerKind::CharacterTempKitbag, ownerId, ownerHandle))
			return true;

		for (int index = 0; index < enumEQUIP_NUM; ++index)
		{
			if (&character->m_SChaPart.SLink[index] != item)
				continue;

			entry.kind = LuaUserdataRegistry::TokenKind::ItemGrid;
			entry.itemOwner = ItemOwnerKind::CharacterEquip;
			entry.id = ownerId;
			entry.handle = ownerHandle;
			entry.slotIndex = index;
			return true;
		}

		CPlayer* player = character->GetPlayer();
		if (player && player->IsValid())
		{
			for (int bankNo = 0; bankNo < MAX_BANK_NUM; ++bankNo)
			{
				if (AssignKitbagOwner(entry, player->GetBank(static_cast<char>(bankNo)), item,
				                      ItemOwnerKind::PlayerBank, player->GetID(), player->GetHandle(), bankNo))
					return true;
			}
		}

		return false;
	}

	bool FindItemGridOwner(RegistryEntry& entry, SItemGrid* item) noexcept
	{
		if (!item || !g_pGameApp || !g_pGameApp->m_pCEntSpace)
			return false;

		for (long index = 0; index < g_pGameApp->m_pCEntSpace->GetAllocChaNum(); ++index)
		{
			Entity* entity = g_pGameApp->m_pCEntSpace->GetEntity(defENTI_ALLOC_TYPE_CHA | index);
			CCharacter* character = entity ? entity->IsCharacter() : nullptr;
			if (AssignCharacterItemOwner(entry, character, item))
				return true;
		}

		for (long index = 0; index < g_pGameApp->m_pCEntSpace->GetAllocTNpcNum(); ++index)
		{
			Entity* entity = g_pGameApp->m_pCEntSpace->GetEntity(defENTI_ALLOC_TYPE_TNPC | index);
			CCharacter* character = entity ? entity->IsCharacter() : nullptr;
			if (AssignCharacterItemOwner(entry, character, item))
				return true;
		}

		for (long index = 0; index < g_pGameApp->m_pCEntSpace->GetAllocItemNum(); ++index)
		{
			Entity* entity = g_pGameApp->m_pCEntSpace->GetEntity(defENTI_ALLOC_TYPE_ITEM | index);
			CItem* groundItem = entity ? entity->IsItem() : nullptr;
			if (!groundItem)
				continue;
			if (!groundItem->IsValid() || groundItem->GetGridContent() != item)
				continue;

			entry.kind = LuaUserdataRegistry::TokenKind::ItemGrid;
			entry.itemOwner = ItemOwnerKind::GroundItem;
			entry.id = groundItem->GetID();
			entry.handle = groundItem->GetHandle();
			return true;
		}

		return false;
	}

	bool RegistryEntryMatches(const RegistryEntry& lhs, const RegistryEntry& rhs) noexcept
	{
		return lhs.kind == rhs.kind
			&& lhs.scopedKind == rhs.scopedKind
			&& lhs.itemOwner == rhs.itemOwner
			&& lhs.pointer == rhs.pointer
			&& lhs.id == rhs.id
			&& lhs.handle == rhs.handle
			&& lhs.fingerprint == rhs.fingerprint
			&& lhs.scopeId == rhs.scopeId
			&& lhs.bankNo == rhs.bankNo
			&& lhs.slotType == rhs.slotType
			&& lhs.slotIndex == rhs.slotIndex;
	}

	Token StoreOrReuseEntry(RegistryEntry entry) noexcept
	{
		std::lock_guard<std::mutex> lock(g_registryMutex);
		auto found = g_entries.find(entry.pointer);
		if (found != g_entries.end() && RegistryEntryMatches(found->second, entry))
			return MakeToken(found->second);

		entry.generation = NextGenerationLocked();
		g_entries[entry.pointer] = entry;
		return MakeToken(entry);
	}

	bool LoadEntry(const Token& token, RegistryEntry& entry) noexcept
	{
		if (token.pointer == 0 || token.generation == 0)
			return false;

		std::lock_guard<std::mutex> lock(g_registryMutex);
		auto found = g_entries.find(token.pointer);
		if (found == g_entries.end())
			return false;

		entry = found->second;
		return entry.generation == token.generation
			&& entry.pointer == token.pointer
			&& static_cast<std::uint32_t>(entry.kind) == token.kind;
	}

	SItemGrid* ResolveItemGrid(const RegistryEntry& entry) noexcept
	{
		if (!g_pGameApp)
			return nullptr;

		switch (entry.itemOwner)
		{
		case ItemOwnerKind::CharacterKitbag:
		case ItemOwnerKind::CharacterTempKitbag:
		case ItemOwnerKind::CharacterEquip:
		{
			Entity* owner = g_pGameApp->IsValidEntity(static_cast<unsigned long>(entry.id), static_cast<long>(entry.handle));
			CCharacter* character = owner ? owner->IsCharacter() : nullptr;
			if (!character)
				return nullptr;

			if (entry.itemOwner == ItemOwnerKind::CharacterKitbag)
				return character->m_CKitbag.GetGridContByID(static_cast<short>(entry.slotIndex), static_cast<short>(entry.slotType));
			if (entry.itemOwner == ItemOwnerKind::CharacterTempKitbag)
				return character->m_pCKitbagTmp ? character->m_pCKitbagTmp->GetGridContByID(static_cast<short>(entry.slotIndex), static_cast<short>(entry.slotType)) : nullptr;
			if (entry.slotIndex >= 0 && entry.slotIndex < enumEQUIP_NUM)
				return &character->m_SChaPart.SLink[entry.slotIndex];
			return nullptr;
		}
		case ItemOwnerKind::PlayerBank:
		{
			CPlayer* player = g_pGameApp->IsValidPlayer(static_cast<long>(entry.id), static_cast<long>(entry.handle));
			if (!player || !player->IsValid())
				return nullptr;
			CKitbag* bank = player->GetBank(static_cast<char>(entry.bankNo));
			return bank ? bank->GetGridContByID(static_cast<short>(entry.slotIndex), static_cast<short>(entry.slotType)) : nullptr;
		}
		case ItemOwnerKind::GroundItem:
		{
			Entity* owner = g_pGameApp->IsValidEntity(static_cast<unsigned long>(entry.id), static_cast<long>(entry.handle));
			CItem* groundItem = owner ? owner->IsItem() : nullptr;
			return groundItem ? groundItem->GetGridContent() : nullptr;
		}
		case ItemOwnerKind::Scoped:
			return IsScopeActive(entry.scopeId) ? reinterpret_cast<SItemGrid*>(entry.pointer) : nullptr;
		default:
			return nullptr;
		}
	}

	Token MakeStaticToken(const void* pointer) noexcept
	{
		if (!pointer)
			return {};

		RegistryEntry entry;
		entry.kind = LuaUserdataRegistry::TokenKind::Static;
		entry.pointer = RawPointer(pointer);
		return StoreOrReuseEntry(entry);
	}

	Token MakeScopedTokenImpl(const void* pointer, LuaUserdataRegistry::ScopedKind kind) noexcept
	{
		if (!pointer)
			return {};

		const std::uint64_t scopeId = CurrentScopeId();
		if (scopeId == 0)
			return MakeStaticToken(pointer);

		RegistryEntry entry;
		entry.kind = LuaUserdataRegistry::TokenKind::Scoped;
		entry.scopedKind = kind;
		entry.pointer = RawPointer(pointer);
		entry.scopeId = scopeId;
		return StoreOrReuseEntry(entry);
	}
}

namespace LuaUserdataRegistry
{
	std::uint64_t EnterExecutionScope() noexcept
	{
		std::lock_guard<std::mutex> lock(g_registryMutex);
		const std::uint64_t scopeId = g_nextScopeId++;
		if (g_nextScopeId == 0)
			g_nextScopeId = 1;
		t_scopeStack.push_back(scopeId == 0 ? g_nextScopeId++ : scopeId);
		return t_scopeStack.back();
	}

	void LeaveExecutionScope(std::uint64_t scopeId) noexcept
	{
		if (scopeId == 0)
			return;

		{
			std::lock_guard<std::mutex> lock(g_registryMutex);
			for (auto it = g_entries.begin(); it != g_entries.end();)
			{
				if ((it->second.kind == TokenKind::Scoped
					 || (it->second.kind == TokenKind::ItemGrid && it->second.itemOwner == ItemOwnerKind::Scoped))
					&& it->second.scopeId == scopeId)
				{
					it = g_entries.erase(it);
				}
				else
				{
					++it;
				}
			}
		}

		if (!t_scopeStack.empty() && t_scopeStack.back() == scopeId)
		{
			t_scopeStack.pop_back();
			return;
		}

		t_scopeStack.erase(std::remove(t_scopeStack.begin(), t_scopeStack.end(), scopeId), t_scopeStack.end());
	}

	std::uint64_t CurrentExecutionScope() noexcept
	{
		return CurrentScopeId();
	}

	void Reset() noexcept
	{
		std::lock_guard<std::mutex> lock(g_registryMutex);
		g_entries.clear();
	}

	Token MakeEntityToken(Entity* entity) noexcept
	{
		if (!entity)
			return {};

		if (g_pGameApp)
		{
			Entity* resolved = g_pGameApp->IsValidEntity(entity->GetID(), entity->GetHandle());
			if (resolved == entity)
			{
				RegistryEntry entry;
				entry.kind = TokenKind::Entity;
				entry.pointer = RawPointer(entity);
				entry.id = entity->GetID();
				entry.handle = entity->GetHandle();
				return StoreOrReuseEntry(entry);
			}
		}

		if (entity == static_cast<Entity*>(&mission::g_WorldEudemon))
			return MakeStaticToken(entity);

		return MakeScopedTokenImpl(entity, ScopedKind::Unknown);
	}

	Token MakeCharacterToken(CCharacter* character) noexcept
	{
		return MakeEntityToken(static_cast<Entity*>(character));
	}

	Token MakeItemToken(CItem* item) noexcept
	{
		return MakeEntityToken(static_cast<Entity*>(item));
	}

	Token MakeNpcToken(mission::CNpc* npc) noexcept
	{
		return MakeEntityToken(static_cast<Entity*>(static_cast<CCharacter*>(npc)));
	}

	Token MakeTalkNpcToken(mission::CTalkNpc* npc) noexcept
	{
		return MakeEntityToken(static_cast<Entity*>(static_cast<CCharacter*>(npc)));
	}

	Token MakeWorldEudemonToken(mission::CWorldEudemon* npc) noexcept
	{
		if (npc == &mission::g_WorldEudemon)
			return MakeStaticToken(npc);
		return MakeEntityToken(static_cast<Entity*>(static_cast<CCharacter*>(npc)));
	}

	Token MakeEventEntityToken(mission::CEventEntity* entity) noexcept
	{
		return MakeEntityToken(static_cast<Entity*>(static_cast<CCharacter*>(entity)));
	}

	Token MakePlayerToken(CPlayer* player) noexcept
	{
		if (!player)
			return {};

		RegistryEntry entry;
		entry.kind = TokenKind::Player;
		entry.pointer = RawPointer(player);
		entry.id = player->GetID();
		entry.handle = player->GetHandle();
		return StoreOrReuseEntry(entry);
	}

	Token MakeItemGridToken(SItemGrid* item) noexcept
	{
		if (!item)
			return {};

		RegistryEntry entry;
		entry.pointer = RawPointer(item);
		entry.fingerprint = FingerprintItemGrid(*item);

		if (!FindItemGridOwner(entry, item))
		{
			const std::uint64_t scopeId = CurrentScopeId();
			if (scopeId == 0)
				return MakeStaticToken(item);

			entry.kind = TokenKind::ItemGrid;
			entry.itemOwner = ItemOwnerKind::Scoped;
			entry.scopedKind = ScopedKind::ItemGrid;
			entry.scopeId = scopeId;
		}

		return StoreOrReuseEntry(entry);
	}

	Token MakeScopedToken(const void* pointer, ScopedKind kind) noexcept
	{
		return MakeScopedTokenImpl(pointer, kind);
	}

	Entity* ValidateEntityPointer(Entity* entity, const Token& token) noexcept
	{
		if (!entity || token.pointer != RawPointer(entity))
			return nullptr;

		RegistryEntry entry;
		if (!LoadEntry(token, entry))
			return nullptr;

		if (entry.kind == TokenKind::Scoped)
			return IsScopeActive(entry.scopeId) ? entity : nullptr;

		if (entry.kind == TokenKind::Static)
			return entity;

		if (entry.kind != TokenKind::Entity || !g_pGameApp)
			return nullptr;

		Entity* resolved = g_pGameApp->IsValidEntity(static_cast<unsigned long>(entry.id), static_cast<long>(entry.handle));
		return RawPointer(resolved) == entry.pointer ? resolved : nullptr;
	}

	CCharacter* ValidateCharacterPointer(CCharacter* character, const Token& token) noexcept
	{
		Entity* entity = ValidateEntityPointer(static_cast<Entity*>(character), token);
		CCharacter* valid = entity ? entity->IsCharacter() : nullptr;
		return valid == character ? character : nullptr;
	}

	CItem* ValidateItemPointer(CItem* item, const Token& token) noexcept
	{
		Entity* entity = ValidateEntityPointer(static_cast<Entity*>(item), token);
		CItem* valid = entity ? entity->IsItem() : nullptr;
		return valid == item ? item : nullptr;
	}

	mission::CNpc* ValidateNpcPointer(mission::CNpc* npc, const Token& token) noexcept
	{
		CCharacter* character = ValidateCharacterPointer(static_cast<CCharacter*>(npc), token);
		mission::CNpc* valid = character ? character->IsNpc() : nullptr;
		return valid == npc ? npc : nullptr;
	}

	mission::CTalkNpc* ValidateTalkNpcPointer(mission::CTalkNpc* npc, const Token& token) noexcept
	{
		mission::CNpc* validNpc = ValidateNpcPointer(static_cast<mission::CNpc*>(npc), token);
		return validNpc == npc ? npc : nullptr;
	}

	mission::CWorldEudemon* ValidateWorldEudemonPointer(mission::CWorldEudemon* npc, const Token& token) noexcept
	{
		if (npc == &mission::g_WorldEudemon && token.kind == static_cast<std::uint32_t>(TokenKind::Static))
		{
			RegistryEntry entry;
			return LoadEntry(token, entry) && entry.pointer == RawPointer(npc) ? npc : nullptr;
		}

		mission::CNpc* validNpc = ValidateNpcPointer(static_cast<mission::CNpc*>(npc), token);
		return validNpc == npc ? npc : nullptr;
	}

	mission::CEventEntity* ValidateEventEntityPointer(mission::CEventEntity* entity, const Token& token) noexcept
	{
		CCharacter* character = ValidateCharacterPointer(static_cast<CCharacter*>(entity), token);
		mission::CEventEntity* valid = character ? character->IsEvent() : nullptr;
		return valid == entity ? entity : nullptr;
	}

	CPlayer* ValidatePlayerPointer(CPlayer* player, const Token& token) noexcept
	{
		if (!player || token.pointer != RawPointer(player))
			return nullptr;

		RegistryEntry entry;
		if (!LoadEntry(token, entry) || entry.kind != TokenKind::Player || !g_pGameApp)
			return nullptr;

		CPlayer* resolved = g_pGameApp->IsValidPlayer(static_cast<long>(entry.id), static_cast<long>(entry.handle));
		return resolved == player && resolved->IsValid() ? player : nullptr;
	}

	SItemGrid* ValidateItemGridPointer(SItemGrid* item, const Token& token) noexcept
	{
		if (!item || token.pointer != RawPointer(item))
			return nullptr;

		RegistryEntry entry;
		if (!LoadEntry(token, entry) || entry.kind != TokenKind::ItemGrid)
			return nullptr;

		SItemGrid* resolved = ResolveItemGrid(entry);
		if (resolved != item || !resolved->IsValid() || resolved->sID <= 0)
			return nullptr;

		return FingerprintItemGrid(*resolved) == entry.fingerprint ? resolved : nullptr;
	}

	void* ValidateScopedPointer(void* pointer, ScopedKind kind, const Token& token) noexcept
	{
		if (!pointer || token.pointer != RawPointer(pointer))
			return nullptr;

		RegistryEntry entry;
		if (!LoadEntry(token, entry))
			return nullptr;

		if (entry.kind == TokenKind::Static)
			return entry.scopedKind == ScopedKind::Unknown || entry.scopedKind == kind ? pointer : nullptr;

		if (entry.kind != TokenKind::Scoped || entry.scopedKind != kind)
			return nullptr;

		return IsScopeActive(entry.scopeId) ? pointer : nullptr;
	}

	void InvalidateEntity(Entity* entity) noexcept
	{
		if (!entity)
			return;

		const std::uintptr_t pointer = RawPointer(entity);
		const std::uint64_t id = entity->GetID();
		const std::int64_t handle = entity->GetHandle();

		std::lock_guard<std::mutex> lock(g_registryMutex);
		for (auto it = g_entries.begin(); it != g_entries.end();)
		{
			const RegistryEntry& entry = it->second;
			const bool directEntity = entry.kind == TokenKind::Entity && entry.pointer == pointer;
			const bool ownedItem = entry.kind == TokenKind::ItemGrid
				&& entry.id == id
				&& entry.handle == handle
				&& (entry.itemOwner == ItemOwnerKind::CharacterKitbag
					|| entry.itemOwner == ItemOwnerKind::CharacterTempKitbag
					|| entry.itemOwner == ItemOwnerKind::CharacterEquip
					|| entry.itemOwner == ItemOwnerKind::GroundItem);

			if (directEntity || ownedItem)
				it = g_entries.erase(it);
			else
				++it;
		}
	}

	void InvalidatePlayer(CPlayer* player) noexcept
	{
		if (!player)
			return;

		const std::uintptr_t pointer = RawPointer(player);
		const std::uint64_t id = player->GetID();
		const std::int64_t handle = player->GetHandle();

		std::lock_guard<std::mutex> lock(g_registryMutex);
		for (auto it = g_entries.begin(); it != g_entries.end();)
		{
			const RegistryEntry& entry = it->second;
			const bool directPlayer = entry.kind == TokenKind::Player && entry.pointer == pointer;
			const bool ownedBankItem = entry.kind == TokenKind::ItemGrid
				&& entry.itemOwner == ItemOwnerKind::PlayerBank
				&& entry.id == id
				&& entry.handle == handle;

			if (directPlayer || ownedBankItem)
				it = g_entries.erase(it);
			else
				++it;
		}
	}

	void InvalidateItemGrid(SItemGrid* item) noexcept
	{
		if (!item)
			return;

		std::lock_guard<std::mutex> lock(g_registryMutex);
		g_entries.erase(RawPointer(item));
	}
}
