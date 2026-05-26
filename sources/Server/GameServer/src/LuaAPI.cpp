#include "stdafx.h"
#include "LuaAPI.h"

LuaAPI g_luaAPI;

namespace {
std::mutex g_LuaExecutionMutex;
thread_local int g_LuaExecutionDepth = 0;
}

LuaExecutionGuard::LuaExecutionGuard(const char* context)
	: m_context(context ? context : "lua"),
	  m_entered(false),
	  m_userdataScope(0)
{
	if (g_LuaExecutionDepth != 0)
	{
		++g_LuaExecutionDepth;
		m_entered = true;
		return;
	}

	m_lock = std::unique_lock<std::mutex>(g_LuaExecutionMutex);
	++g_LuaExecutionDepth;
	m_userdataScope = LuaUserdataRegistry::EnterExecutionScope();
	m_entered = true;
}

LuaExecutionGuard::~LuaExecutionGuard()
{
	if (m_entered)
	{
		if (m_userdataScope != 0)
			LuaUserdataRegistry::LeaveExecutionScope(m_userdataScope);
		--g_LuaExecutionDepth;
	}
}

bool LuaExecutionGuard::IsActiveOnCurrentThread()
{
	return g_LuaExecutionDepth != 0;
}

bool LuaAPI::DoFile(const char* path, const char* context) const
{
	if (!path || path[0] == '\0')
	{
		ToLogService("lua", LogLevel::Error, "DoFile skipped because path is empty. context={}", context ? context : "");
		return false;
	}

	LuaExecutionGuard guard(context ? context : path);
	if (!guard.Entered())
	{
		ToLogService("lua", LogLevel::Error, "DoFile skipped by Lua execution guard. path={}, context={}", path, context ? context : "");
		return false;
	}
	if (!m_L)
	{
		ToLogService("lua", LogLevel::Error, "DoFile skipped because Lua state is null. context={}", context ? context : "");
		return false;
	}

	LuaStackGuard stack(m_L);
	const int status = luaL_loadfile(m_L, path) || lua_pcall(m_L, 0, LUA_MULTRET, 0);
	if (status != 0)
	{
		const char* error = lua_tostring(m_L, -1);
		ToLogService("lua", LogLevel::Error, "DoFile failed. path={}, status={}, error={}", path, status, error ? error : "");
		return false;
	}
	return true;
}

bool LuaAPI::DoString(const char* chunk, const char* context) const
{
	if (!chunk)
	{
		ToLogService("lua", LogLevel::Error, "DoString skipped because chunk is null. context={}", context ? context : "");
		return false;
	}

	LuaExecutionGuard guard(context ? context : "lua string");
	if (!guard.Entered())
	{
		ToLogService("lua", LogLevel::Error, "DoString skipped by Lua execution guard. context={}", context ? context : "");
		return false;
	}
	if (!m_L)
	{
		ToLogService("lua", LogLevel::Error, "DoString skipped because Lua state is null. context={}", context ? context : "");
		return false;
	}

	LuaStackGuard stack(m_L);
	const int status = luaL_loadstring(m_L, chunk) || lua_pcall(m_L, 0, LUA_MULTRET, 0);
	if (status != 0)
	{
		const char* error = lua_tostring(m_L, -1);
		ToLogService("lua", LogLevel::Error, "DoString failed. status={}, error={}", status, error ? error : "");
		return false;
	}
	return true;
}
