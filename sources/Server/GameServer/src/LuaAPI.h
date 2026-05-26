#ifndef LUAAPI_H
#define LUAAPI_H

#include "lua.hpp"
#include <LuaBridge.h>
#include "LuaUserdataRegistry.h"
#include <optional>
#include <string>
#include <string_view>
#include <source_location>
#include <mutex>
#include <vector>
#include <cstdint>

// Implicit capture of call site via source_location default in constructor.
// Usage: g_luaAPI.Call("func", args...) — "func" converts to LuaCallSite,
// capturing file/line of the caller automatically.
struct LuaCallSite {
	std::string fn;
	std::source_location loc;

	LuaCallSite(const char* fn, std::source_location loc = std::source_location::current())
		: fn(fn), loc(loc) {
	}

	LuaCallSite(const std::string& fn, std::source_location loc = std::source_location::current())
		: fn(fn), loc(loc) {
	}

	LuaCallSite(std::string_view fn, std::source_location loc = std::source_location::current())
		: fn(fn), loc(loc) {
	}
};

class LuaExecutionGuard {
public:
	explicit LuaExecutionGuard(const char* context);
	~LuaExecutionGuard();

	bool Entered() const {
		return m_entered;
	}

	static bool IsActiveOnCurrentThread();

private:
	const char* m_context;
	bool m_entered;
	std::uint64_t m_userdataScope;
	std::unique_lock<std::mutex> m_lock;
};

class LuaStackGuard {
public:
	explicit LuaStackGuard(lua_State* state)
		: m_state(state), m_top(state ? lua_gettop(state) : 0) {
	}

	~LuaStackGuard() {
		Restore();
	}

	void Restore() {
		if (m_state) {
			lua_settop(m_state, m_top);
			m_state = nullptr;
		}
	}

private:
	LuaStackGuard(const LuaStackGuard&) = delete;
	LuaStackGuard& operator=(const LuaStackGuard&) = delete;

	lua_State* m_state;
	int m_top;
};

class LuaAPI {
public:
	void Init(lua_State* L) {
		m_L = L;
	}

	lua_State* State() const {
		return m_L;
	}

	bool IsReady(const char* context = "LuaAPI::IsReady") const {
		LuaExecutionGuard guard(context);
		if (!guard.Entered()) {
			return false;
		}
		return m_L != nullptr;
	}

	bool DoFile(const char* path, const char* context = nullptr) const;
	bool DoString(const char* chunk, const char* context = nullptr) const;

	bool HasFunction(std::string_view fn) const {
		std::string functionName(fn);
		LuaExecutionGuard guard(functionName.c_str());
		if (!guard.Entered()) {
			return false;
		}
		if (!m_L) {
			ToLogService("lua", LogLevel::Error, "HasFunction skipped because Lua state is null");
			return false;
		}
		lua_getglobal(m_L, functionName.c_str());
		bool isFunc = lua_isfunction(m_L, -1);
		lua_pop(m_L, 1);
		return isFunc;
	}

	// Call Lua function, no return value. Returns true on success.
	template <typename... Args>
	bool Call(LuaCallSite site, Args&&... args) const {
		LuaExecutionGuard guard(site.fn.c_str());
		if (!guard.Entered()) {
			ToLogService("lua", LogLevel::Error, "Call: function '{}' skipped by Lua execution guard [{}:{}]",
						 site.fn, site.loc.file_name(), site.loc.line());
			return false;
		}
		if (!m_L) {
			ToLogService("lua", LogLevel::Error, "Call: function '{}' skipped because Lua state is null [{}:{}]",
						 site.fn, site.loc.file_name(), site.loc.line());
			return false;
		}
		luabridge::LuaRef func = luabridge::getGlobal(m_L, site.fn.c_str());
		if (!func.isFunction()) {
			ToLogService("lua", LogLevel::Error, "Call: function '{}' not found [{}:{}]",
						 site.fn, site.loc.file_name(), site.loc.line());
			return false;
		}
		luabridge::LuaResult result = func(std::forward<Args>(args)...);
		if (result.hasFailed()) {
			ToLogService("lua", LogLevel::Error, "Call '{}' failed: {} [{}:{}]",
						 site.fn, result.errorMessage(), site.loc.file_name(), site.loc.line());
			return false;
		}
		return true;
	}

	// Call Lua function, single return value.
	template <typename R, typename... Args>
	std::optional<R> CallR(LuaCallSite site, Args&&... args) const {
		LuaExecutionGuard guard(site.fn.c_str());
		if (!guard.Entered()) {
			ToLogService("lua", LogLevel::Error, "CallR: function '{}' skipped by Lua execution guard [{}:{}]",
						 site.fn, site.loc.file_name(), site.loc.line());
			return std::nullopt;
		}
		if (!m_L) {
			ToLogService("lua", LogLevel::Error, "CallR: function '{}' skipped because Lua state is null [{}:{}]",
						 site.fn, site.loc.file_name(), site.loc.line());
			return std::nullopt;
		}
		luabridge::LuaRef func = luabridge::getGlobal(m_L, site.fn.c_str());
		if (!func.isFunction()) {
			ToLogService("lua", LogLevel::Error, "CallR: function '{}' not found [{}:{}]",
						 site.fn, site.loc.file_name(), site.loc.line());
			return std::nullopt;
		}
		luabridge::LuaResult result = func(std::forward<Args>(args)...);
		if (result.hasFailed()) {
			ToLogService("lua", LogLevel::Error, "CallR '{}' failed: {} [{}:{}]",
						 site.fn, result.errorMessage(), site.loc.file_name(), site.loc.line());
			return std::nullopt;
		}
		if (result.size() == 0)
			return std::nullopt;
		auto val = result[0].cast<R>();
		if (!val)
			return std::nullopt;
		return val.value();
	}

	// Call Lua function, multiple return values.
	// On failure (not found or runtime error) returns a failed LuaResult (hasFailed() == true).
	template <typename... Args>
	luabridge::LuaResult CallMulti(LuaCallSite site, Args&&... args) const {
		LuaExecutionGuard guard(site.fn.c_str());
		if (!guard.Entered()) {
			ToLogService("lua", LogLevel::Error, "CallMulti: function '{}' skipped by Lua execution guard [{}:{}]",
						 site.fn, site.loc.file_name(), site.loc.line());
			static lua_State* s_failedState = luaL_newstate();
			return luabridge::getGlobal(m_L ? m_L : s_failedState, "__codex_lua_guard_rejected__")();
		}
		if (!m_L) {
			ToLogService("lua", LogLevel::Error, "CallMulti: function '{}' skipped because Lua state is null [{}:{}]",
						 site.fn, site.loc.file_name(), site.loc.line());
			static lua_State* s_failedState = luaL_newstate();
			return luabridge::getGlobal(s_failedState, "__codex_lua_guard_rejected__")();
		}
		luabridge::LuaRef func = luabridge::getGlobal(m_L, site.fn.c_str());
		if (!func.isFunction()) {
			ToLogService("lua", LogLevel::Error, "CallMulti: function '{}' not found [{}:{}]",
						 site.fn, site.loc.file_name(), site.loc.line());
			return func(std::forward<Args>(args)...);
		}
		luabridge::LuaResult result = func(std::forward<Args>(args)...);
		if (result.hasFailed()) {
			ToLogService("lua", LogLevel::Error, "CallMulti '{}' failed: {} [{}:{}]",
						 site.fn, result.errorMessage(), site.loc.file_name(), site.loc.line());
		}
		return result;
	}

	// Call Lua function and copy all return values while the Lua VM lock is held.
	template <typename R, typename... Args>
	std::optional<std::vector<R>> CallVector(LuaCallSite site, Args&&... args) const {
		LuaExecutionGuard guard(site.fn.c_str());
		if (!guard.Entered()) {
			ToLogService("lua", LogLevel::Error, "CallVector: function '{}' skipped by Lua execution guard [{}:{}]",
						 site.fn, site.loc.file_name(), site.loc.line());
			return std::nullopt;
		}
		if (!m_L) {
			ToLogService("lua", LogLevel::Error, "CallVector: function '{}' skipped because Lua state is null [{}:{}]",
						 site.fn, site.loc.file_name(), site.loc.line());
			return std::nullopt;
		}
		luabridge::LuaRef func = luabridge::getGlobal(m_L, site.fn.c_str());
		if (!func.isFunction()) {
			ToLogService("lua", LogLevel::Error, "CallVector: function '{}' not found [{}:{}]",
						 site.fn, site.loc.file_name(), site.loc.line());
			return std::nullopt;
		}
		luabridge::LuaResult result = func(std::forward<Args>(args)...);
		if (result.hasFailed()) {
			ToLogService("lua", LogLevel::Error, "CallVector '{}' failed: {} [{}:{}]",
						 site.fn, result.errorMessage(), site.loc.file_name(), site.loc.line());
			return std::nullopt;
		}

		std::vector<R> values;
		values.reserve(result.size());
		for (std::size_t index = 0; index < result.size(); ++index) {
			auto value = result[index].cast<R>();
			if (!value) {
				ToLogService("lua", LogLevel::Error, "CallVector '{}' returned incompatible value at index {} [{}:{}]",
							 site.fn, index, site.loc.file_name(), site.loc.line());
				return std::nullopt;
			}
			values.push_back(value.value());
		}
		return values;
	}

private:
	lua_State* m_L = nullptr;
};

extern LuaAPI g_luaAPI;

#endif // LUAAPI_H
