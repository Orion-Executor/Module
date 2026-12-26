#pragma once

#include <lua.h>
#include <lualib.h>

extern lua_CFunction original_index;
extern lua_CFunction original_namecall;

#include <string>
#include <string_view>
#include <vector>

void initialize_hooks(lua_State* L);
bool IsInstanceNamecallFunction(lua_CFunction function);
bool IsInstanceMetamethodFunction(lua_CFunction function);
void EnsureExtraIndexHook(lua_State* L, int udIndex);
// Pushes a copy of the Lua registry with internal lightuserdata-keyed
// closures (the cloned native instance index/namecall) removed, so scripts
// cannot fetch the unpatched metamethods and call them directly.
void PushPublicRegistry(lua_State* L);

namespace Hooks
{
void ResetHookState();
}

namespace BlockList
{
struct Status
{
    int schemaVersion = 0;
    bool migrated = false;
    bool hadInvalid = false;
    bool incompatible = false;
    std::vector<std::string> unknownFunctions;
    std::vector<std::string> unknownServices;
    std::string note;
};

const std::vector<const char*>& Functions();
const std::vector<const char*>& Services();
bool IsFunctionBlocked(std::string_view name);
bool IsServiceBlocked(std::string_view name);
void SetFunctionBlocked(std::string_view name, bool blocked);
void SetServiceBlocked(std::string_view name, bool blocked);
Status GetStatus();
} // namespace BlockList
