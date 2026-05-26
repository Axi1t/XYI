#pragma once

#include "lua.hpp"
#include <LuaBridge.h>
#include <cstdint>

class Entity;
class CCharacter;
class CItem;
class CPlayer;
struct SItemGrid;

namespace mission
{
	class CNpc;
	class CTalkNpc;
	class CWorldEudemon;
	class CEventEntity;
}

namespace net
{
	class RPacket;
	class WPacket;
}

namespace LuaUserdataRegistry
{
	enum class TokenKind : std::uint32_t
	{
		None = 0,
		Entity = 1,
		Player = 2,
		ItemGrid = 3,
		Scoped = 4,
		Static = 5,
	};

	enum class ScopedKind : std::uint32_t
	{
		Unknown = 0,
		RPacket = 1,
		WPacket = 2,
		ItemGrid = 3,
	};

	std::uint64_t EnterExecutionScope() noexcept;
	void LeaveExecutionScope(std::uint64_t scopeId) noexcept;
	std::uint64_t CurrentExecutionScope() noexcept;
	void Reset() noexcept;

	luabridge::detail::UserdataLifetimeToken MakeEntityToken(Entity* entity) noexcept;
	luabridge::detail::UserdataLifetimeToken MakeCharacterToken(CCharacter* character) noexcept;
	luabridge::detail::UserdataLifetimeToken MakeItemToken(CItem* item) noexcept;
	luabridge::detail::UserdataLifetimeToken MakeNpcToken(mission::CNpc* npc) noexcept;
	luabridge::detail::UserdataLifetimeToken MakeTalkNpcToken(mission::CTalkNpc* npc) noexcept;
	luabridge::detail::UserdataLifetimeToken MakeWorldEudemonToken(mission::CWorldEudemon* npc) noexcept;
	luabridge::detail::UserdataLifetimeToken MakeEventEntityToken(mission::CEventEntity* entity) noexcept;
	luabridge::detail::UserdataLifetimeToken MakePlayerToken(CPlayer* player) noexcept;
	luabridge::detail::UserdataLifetimeToken MakeItemGridToken(SItemGrid* item) noexcept;
	luabridge::detail::UserdataLifetimeToken MakeScopedToken(const void* pointer, ScopedKind kind) noexcept;

	Entity* ValidateEntityPointer(Entity* entity, const luabridge::detail::UserdataLifetimeToken& token) noexcept;
	CCharacter* ValidateCharacterPointer(CCharacter* character, const luabridge::detail::UserdataLifetimeToken& token) noexcept;
	CItem* ValidateItemPointer(CItem* item, const luabridge::detail::UserdataLifetimeToken& token) noexcept;
	mission::CNpc* ValidateNpcPointer(mission::CNpc* npc, const luabridge::detail::UserdataLifetimeToken& token) noexcept;
	mission::CTalkNpc* ValidateTalkNpcPointer(mission::CTalkNpc* npc, const luabridge::detail::UserdataLifetimeToken& token) noexcept;
	mission::CWorldEudemon* ValidateWorldEudemonPointer(mission::CWorldEudemon* npc, const luabridge::detail::UserdataLifetimeToken& token) noexcept;
	mission::CEventEntity* ValidateEventEntityPointer(mission::CEventEntity* entity, const luabridge::detail::UserdataLifetimeToken& token) noexcept;
	CPlayer* ValidatePlayerPointer(CPlayer* player, const luabridge::detail::UserdataLifetimeToken& token) noexcept;
	SItemGrid* ValidateItemGridPointer(SItemGrid* item, const luabridge::detail::UserdataLifetimeToken& token) noexcept;
	void* ValidateScopedPointer(void* pointer, ScopedKind kind, const luabridge::detail::UserdataLifetimeToken& token) noexcept;

	void InvalidateEntity(Entity* entity) noexcept;
	void InvalidatePlayer(CPlayer* player) noexcept;
	void InvalidateItemGrid(SItemGrid* item) noexcept;
}

namespace luabridge::detail
{
	template <>
	struct UserdataPointerPolicy<Entity>
	{
		static UserdataLifetimeToken createToken(Entity* value) noexcept { return LuaUserdataRegistry::MakeEntityToken(value); }
		static UserdataLifetimeToken createToken(const Entity* value) noexcept { return LuaUserdataRegistry::MakeEntityToken(const_cast<Entity*>(value)); }
		static TypeResult<Entity*> validate(lua_State*, int, Entity* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateEntityPointer(value, token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
		static TypeResult<const Entity*> validate(lua_State*, int, const Entity* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateEntityPointer(const_cast<Entity*>(value), token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
	};

	template <>
	struct UserdataPointerPolicy<CCharacter>
	{
		static UserdataLifetimeToken createToken(CCharacter* value) noexcept { return LuaUserdataRegistry::MakeCharacterToken(value); }
		static UserdataLifetimeToken createToken(const CCharacter* value) noexcept { return LuaUserdataRegistry::MakeCharacterToken(const_cast<CCharacter*>(value)); }
		static TypeResult<CCharacter*> validate(lua_State*, int, CCharacter* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateCharacterPointer(value, token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
		static TypeResult<const CCharacter*> validate(lua_State*, int, const CCharacter* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateCharacterPointer(const_cast<CCharacter*>(value), token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
	};

	template <>
	struct UserdataPointerPolicy<CItem>
	{
		static UserdataLifetimeToken createToken(CItem* value) noexcept { return LuaUserdataRegistry::MakeItemToken(value); }
		static UserdataLifetimeToken createToken(const CItem* value) noexcept { return LuaUserdataRegistry::MakeItemToken(const_cast<CItem*>(value)); }
		static TypeResult<CItem*> validate(lua_State*, int, CItem* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateItemPointer(value, token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
		static TypeResult<const CItem*> validate(lua_State*, int, const CItem* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateItemPointer(const_cast<CItem*>(value), token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
	};

	template <>
	struct UserdataPointerPolicy<mission::CNpc>
	{
		static UserdataLifetimeToken createToken(mission::CNpc* value) noexcept { return LuaUserdataRegistry::MakeNpcToken(value); }
		static UserdataLifetimeToken createToken(const mission::CNpc* value) noexcept { return LuaUserdataRegistry::MakeNpcToken(const_cast<mission::CNpc*>(value)); }
		static TypeResult<mission::CNpc*> validate(lua_State*, int, mission::CNpc* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateNpcPointer(value, token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
		static TypeResult<const mission::CNpc*> validate(lua_State*, int, const mission::CNpc* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateNpcPointer(const_cast<mission::CNpc*>(value), token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
	};

	template <>
	struct UserdataPointerPolicy<mission::CTalkNpc>
	{
		static UserdataLifetimeToken createToken(mission::CTalkNpc* value) noexcept { return LuaUserdataRegistry::MakeTalkNpcToken(value); }
		static UserdataLifetimeToken createToken(const mission::CTalkNpc* value) noexcept { return LuaUserdataRegistry::MakeTalkNpcToken(const_cast<mission::CTalkNpc*>(value)); }
		static TypeResult<mission::CTalkNpc*> validate(lua_State*, int, mission::CTalkNpc* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateTalkNpcPointer(value, token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
		static TypeResult<const mission::CTalkNpc*> validate(lua_State*, int, const mission::CTalkNpc* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateTalkNpcPointer(const_cast<mission::CTalkNpc*>(value), token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
	};

	template <>
	struct UserdataPointerPolicy<mission::CWorldEudemon>
	{
		static UserdataLifetimeToken createToken(mission::CWorldEudemon* value) noexcept { return LuaUserdataRegistry::MakeWorldEudemonToken(value); }
		static UserdataLifetimeToken createToken(const mission::CWorldEudemon* value) noexcept { return LuaUserdataRegistry::MakeWorldEudemonToken(const_cast<mission::CWorldEudemon*>(value)); }
		static TypeResult<mission::CWorldEudemon*> validate(lua_State*, int, mission::CWorldEudemon* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateWorldEudemonPointer(value, token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
		static TypeResult<const mission::CWorldEudemon*> validate(lua_State*, int, const mission::CWorldEudemon* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateWorldEudemonPointer(const_cast<mission::CWorldEudemon*>(value), token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
	};

	template <>
	struct UserdataPointerPolicy<mission::CEventEntity>
	{
		static UserdataLifetimeToken createToken(mission::CEventEntity* value) noexcept { return LuaUserdataRegistry::MakeEventEntityToken(value); }
		static UserdataLifetimeToken createToken(const mission::CEventEntity* value) noexcept { return LuaUserdataRegistry::MakeEventEntityToken(const_cast<mission::CEventEntity*>(value)); }
		static TypeResult<mission::CEventEntity*> validate(lua_State*, int, mission::CEventEntity* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateEventEntityPointer(value, token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
		static TypeResult<const mission::CEventEntity*> validate(lua_State*, int, const mission::CEventEntity* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateEventEntityPointer(const_cast<mission::CEventEntity*>(value), token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
	};

	template <>
	struct UserdataPointerPolicy<CPlayer>
	{
		static UserdataLifetimeToken createToken(CPlayer* value) noexcept { return LuaUserdataRegistry::MakePlayerToken(value); }
		static UserdataLifetimeToken createToken(const CPlayer* value) noexcept { return LuaUserdataRegistry::MakePlayerToken(const_cast<CPlayer*>(value)); }
		static TypeResult<CPlayer*> validate(lua_State*, int, CPlayer* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidatePlayerPointer(value, token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
		static TypeResult<const CPlayer*> validate(lua_State*, int, const CPlayer* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidatePlayerPointer(const_cast<CPlayer*>(value), token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
	};

	template <>
	struct UserdataPointerPolicy<SItemGrid>
	{
		static UserdataLifetimeToken createToken(SItemGrid* value) noexcept { return LuaUserdataRegistry::MakeItemGridToken(value); }
		static UserdataLifetimeToken createToken(const SItemGrid* value) noexcept { return LuaUserdataRegistry::MakeItemGridToken(const_cast<SItemGrid*>(value)); }
		static TypeResult<SItemGrid*> validate(lua_State*, int, SItemGrid* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateItemGridPointer(value, token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
		static TypeResult<const SItemGrid*> validate(lua_State*, int, const SItemGrid* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateItemGridPointer(const_cast<SItemGrid*>(value), token))
				return valid;
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
	};

	template <>
	struct UserdataPointerPolicy<net::RPacket>
	{
		static UserdataLifetimeToken createToken(net::RPacket* value) noexcept { return LuaUserdataRegistry::MakeScopedToken(value, LuaUserdataRegistry::ScopedKind::RPacket); }
		static UserdataLifetimeToken createToken(const net::RPacket* value) noexcept { return LuaUserdataRegistry::MakeScopedToken(value, LuaUserdataRegistry::ScopedKind::RPacket); }
		static TypeResult<net::RPacket*> validate(lua_State*, int, net::RPacket* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateScopedPointer(value, LuaUserdataRegistry::ScopedKind::RPacket, token))
				return static_cast<net::RPacket*>(valid);
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
		static TypeResult<const net::RPacket*> validate(lua_State*, int, const net::RPacket* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateScopedPointer(const_cast<net::RPacket*>(value), LuaUserdataRegistry::ScopedKind::RPacket, token))
				return static_cast<const net::RPacket*>(valid);
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
	};

	template <>
	struct UserdataPointerPolicy<net::WPacket>
	{
		static UserdataLifetimeToken createToken(net::WPacket* value) noexcept { return LuaUserdataRegistry::MakeScopedToken(value, LuaUserdataRegistry::ScopedKind::WPacket); }
		static UserdataLifetimeToken createToken(const net::WPacket* value) noexcept { return LuaUserdataRegistry::MakeScopedToken(value, LuaUserdataRegistry::ScopedKind::WPacket); }
		static TypeResult<net::WPacket*> validate(lua_State*, int, net::WPacket* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateScopedPointer(value, LuaUserdataRegistry::ScopedKind::WPacket, token))
				return static_cast<net::WPacket*>(valid);
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
		static TypeResult<const net::WPacket*> validate(lua_State*, int, const net::WPacket* value, const UserdataLifetimeToken& token)
		{
			if (auto* valid = LuaUserdataRegistry::ValidateScopedPointer(const_cast<net::WPacket*>(value), LuaUserdataRegistry::ScopedKind::WPacket, token))
				return static_cast<const net::WPacket*>(valid);
			return makeErrorCode(ErrorCode::InvalidTypeCast);
		}
	};
}
