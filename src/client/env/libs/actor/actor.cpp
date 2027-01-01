#include "client/env/libs/actor/actor.hpp"

#include "client/env/env.hpp"
#include "client/env/hooks/hooks.hpp"
#include "client/env/libs/cache/cache.hpp"
#include "client/env/libs/closures/closures.hpp"
#include "client/env/libs/crypt/crypt.hpp"
#include "client/env/libs/debug/debug.hpp"
#include "client/env/libs/file_dialog/file_dialog.hpp"
#include "client/env/libs/filesystem/filesystem.hpp"
#include "client/env/libs/http/http.hpp"
#include "client/env/libs/input/input.hpp"
#include "client/env/libs/instance/instance.hpp"
#include "client/env/libs/lua_state_proxy/lua_state_proxy.hpp"
#include "client/env/libs/metatable/metatable.hpp"
#include "client/env/libs/misc/misc.hpp"
#include "client/env/libs/oth/oth.hpp"
#include "client/env/libs/reflection/reflection.hpp"
#include "client/env/libs/regex/regex.hpp"
#include "client/env/libs/script/script.hpp"
#include "client/env/libs/signals/signals.hpp"
#include "client/env/libs/websocket/websocket.hpp"
#include "core/embed/embedded_scripts.hpp"
#include "core/execution/execution.hpp"
#include "core/diagnostics/log.hpp"
#include "core/features/feature_gates.hpp"
#include "core/globals.hpp"
#include "core/roblox/offsets/update.hpp"
#include "core/scheduler/scheduler.hpp"

#include <Windows.h>

#include <lapi.h>
#include <lgc.h>
#include <lobject.h>
#include <lstate.h>
#include <lualib.h>

#include <atomic>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

static std::mutex g_actorMapMutex;
static std::unordered_map<global_State*, uintptr_t> g_actorPtrByGlobal;
static std::unordered_map<global_State*, lua_State*> g_actorMainThread;
static std::unordered_map<uintptr_t, lua_State*> g_actorStateByPtr;
static std::unordered_map<global_State*, int> g_actorExecEnvRefs;

static lua_State* TryGetLuaStateSafe(uintptr_t ScriptContext, uintptr_t InstancePtr)
{
    if (!ScriptContext || !InstancePtr)
        return nullptr;
    __try
    {
        uintptr_t unused = 0;
        return reinterpret_cast<lua_State*>(task_scheduler::GetLuaState(ScriptContext, unused, InstancePtr));
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

// Embedded Lua source: EmbeddedScripts::Id::ActorSignal

static inline bool signal_safe_read(const void* address, void* output, size_t size)
{
    if (!address || !output || !size)
        return false;
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT ||
        (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    const uintptr_t start = reinterpret_cast<uintptr_t>(address);
    const uintptr_t end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
    if (start + size < start || start + size > end)
        return false;
    __try
    {
        memcpy(output, address, size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

namespace Actor
{
static std::string s_isparallelBytecode;
static bool s_isparallelBytecodeReady = false;

// Embedded Lua source: EmbeddedScripts::Id::ActorIsParallel

static void inject_isparallel_wrapper(lua_State* thread, lua_State* L)
{
    if (!s_isparallelBytecodeReady)
        return;
    if (luau_load(thread, "=isparallel_init", s_isparallelBytecode.data(), s_isparallelBytecode.size(), NULL) != LUA_OK)
        return;
    task_scheduler::SetProtoCapabilities(clvalue(luaA_toobject(thread, -1))->l.p, &MaxCapabilities);
    lua_resume(thread, L, 0);
    lua_settop(thread, 0);
}

int getactors(lua_State* L);

// Volt compatibility: current state's Actor instance, or nil in the main game.
int get_current_actor(lua_State* L)
{
    uintptr_t wanted = 0;
    if (L && L->userdata && !L->userdata->Actor.expired())
    {
        auto locked = L->userdata->Actor.lock();
        wanted = reinterpret_cast<uintptr_t>(locked.get());
    }

    if (!wanted && L && L->global)
    {
        std::lock_guard<std::mutex> lock(g_actorMapMutex);
        auto it = g_actorPtrByGlobal.find(L->global);
        if (it != g_actorPtrByGlobal.end())
            wanted = it->second;
    }

    if (!wanted)
    {
        lua_pushnil(L);
        return 1;
    }

    const int top = lua_gettop(L);
    lua_pushcfunction(L, getactors, ("getactors.internal"));
    if (lua_pcall(L, 0, 1, 0) != LUA_OK)
    {
        lua_settop(L, top);
        lua_pushnil(L);
        return 1;
    }

    const int tableIdx = lua_gettop(L);
    const int count = static_cast<int>(lua_objlen(L, tableIdx));
    for (int i = 1; i <= count; ++i)
    {
        lua_rawgeti(L, tableIdx, i);
        if (lua_type(L, -1) == LUA_TUSERDATA && lua_objlen(L, -1) >= sizeof(uintptr_t))
        {
            void* payload = lua_touserdata(L, -1);
            const uintptr_t rawInstance = *reinterpret_cast<const uintptr_t*>(payload);
            if (rawInstance == wanted)
            {
                lua_replace(L, tableIdx); // replace table with matching instance
                lua_settop(L, tableIdx);
                return 1;
            }
        }
        lua_pop(L, 1);
    }

    lua_settop(L, top);
    lua_pushnil(L);
    return 1;
}

static lua_State* FindExistingActorState(lua_State* L, int actorIdx, uintptr_t actorPtr, bool allowSameGlobal);

int getactors(lua_State* L)
{
    lua_newtable(L);
    int resultIdx = lua_gettop(L);
    int index = 0;

    lua_getglobal(L, "game");
    if (lua_isnil(L, -1))
    {
        lua_pop(L, 1);
        return 1;
    }

    lua_getfield(L, -1, "GetDescendants");
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 2);
        return 1;
    }

    lua_pushvalue(L, -2);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK)
    {
        lua_pop(L, 2);
        return 1;
    }
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 2);
        return 1;
    }

    int len = (int)lua_objlen(L, -1);
    for (int i = 1; i <= len; i++)
    {
        lua_rawgeti(L, -1, i);
        if (lua_isuserdata(L, -1))
        {
            lua_getfield(L, -1, "ClassName");
            const bool isActor = lua_isstring(L, -1) && strcmp(lua_tostring(L, -1), "Actor") == 0;
            lua_pop(L, 1);
            uintptr_t actorPtr = 0;
            if (isActor && lua_objlen(L, -1) >= sizeof(uintptr_t))
                actorPtr = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, -1));
            // Active Actors only: an Actor with no Lua state is a placeholder, not
            // something run_on_actor can execute in (Volt: "currently active").
            if (isActor && actorPtr && FindExistingActorState(L, -1, actorPtr, true))
            {
                lua_pushinteger(L, ++index);
                lua_insert(L, -2);
                lua_settable(L, resultIdx);
            }
            else
            {
                lua_pop(L, 1);
            }
        }
        else
        {
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 2);
    return 1;
}

bool CheckMemory(uintptr_t address)
{
    if (address < 0x10000 || address > 0x7FFFFFFFFFFF)
        return false;

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)) == 0)
        return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    return true;
}

// Validates that idx is a real Instance userdata before any raw pointer read.
// luaL_typename alone is not trusted for the class: the class name comes from
// the object's ClassDescriptor, never from a metamethod __index field.
static bool GetValidatedInstance(lua_State* L, int idx, uintptr_t& outPtr, std::string* outClass)
{
    outPtr = 0;
    if (outClass)
        outClass->clear();
    if (!L || !lua_isuserdata(L, idx))
        return false;
    const char* typeName = luaL_typename(L, idx);
    if (!typeName || strcmp(typeName, "Instance") != 0)
        return false;
    if (lua_objlen(L, idx) < sizeof(uintptr_t))
        return false;
    void* userdata = lua_touserdata(L, idx);
    if (!userdata)
        return false;
    uintptr_t ptr = 0;
    if (!signal_safe_read(userdata, &ptr, sizeof(ptr)) || !ptr || !CheckMemory(ptr))
        return false;
    if (outClass)
    {
        if (!Reflection::get_object_class_name(L, idx, *outClass))
            return false;
    }
    outPtr = ptr;
    return true;
}

// __try cannot share a function frame with C++ objects that require
// unwinding (C2712), so the guarded read lives in its own function.
bool ReadParallelFlag(uintptr_t actorPtr)
{
    bool set = false;
    __try
    {
        set = *reinterpret_cast<const uint8_t*>(actorPtr + ParallelFlag) != 0;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        set = false;
    }
    return set;
}

int isparallel(lua_State* L)
{
    bool parallel = false;

    if (L && L->userdata && L->global)
    {
        // Exploit / Roblox main VM states never run parallel Lua
        const bool isExploit =
            (L == Shared::ExploitThread) || (L == Shared::RobloxState) || (L == L->global->mainthread);

        if (!isExploit && !L->userdata->Actor.expired())
        {
            auto locked = L->userdata->Actor.lock();
            uintptr_t actorPtr = reinterpret_cast<uintptr_t>(locked.get());
            if (actorPtr && CheckMemory(actorPtr + ParallelFlag))
                parallel = ReadParallelFlag(actorPtr);
        }
    }

    lua_pushboolean(L, parallel ? 1 : 0);
    return 1;
}
// Resolves an Actor instance (on the stack at actorIdx) to a Lua state that
// already exists: the Actor's own state, or a script parented under it. Never
// creates one. An Actor with no script has no VM in Roblox; fabricating one
// makes every placeholder Actor (e.g. Booga's 36 AbilityManagerActor) look
// initialized and executors like Cobalt hook all of them.
static lua_State* FindExistingActorState(lua_State* L, int actorIdx, uintptr_t actorPtr, bool allowSameGlobal)
{
    const uintptr_t ScriptContext = task_scheduler::GetScriptContext(Shared::LastDataModel);
    if (!ScriptContext)
        return nullptr;

    auto usable = [&](lua_State* state) -> bool
    {
        if (!state || !CheckMemory(reinterpret_cast<uintptr_t>(state)) || state->tt != LUA_TTHREAD)
            return false;
        if (!state->global)
            return false;
        if (!allowSameGlobal && state->global == L->global)
            return false;
        return true;
    };

    if (lua_State* direct = TryGetLuaStateSafe(ScriptContext, actorPtr))
    {
        if (usable(direct))
            return direct;
    }

    const int absIdx = lua_absindex(L, actorIdx);
    const int searchTop = lua_gettop(L);
    lua_State* found = nullptr;
    lua_getfield(L, absIdx, "GetDescendants");
    if (lua_isfunction(L, -1))
    {
        lua_pushvalue(L, absIdx);
        if (lua_pcall(L, 1, 1, 0) == LUA_OK && lua_istable(L, -1))
        {
            const int count = static_cast<int>(lua_objlen(L, -1));
            for (int i = 1; i <= count && !found; ++i)
            {
                lua_rawgeti(L, -1, i);
                if (lua_isuserdata(L, -1))
                {
                    lua_getfield(L, -1, "ClassName");
                    const char* cn = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
                    const bool isScript =
                        cn && (strcmp(cn, "LocalScript") == 0 || strcmp(cn, "Script") == 0 || strcmp(cn, "ModuleScript") == 0);
                    lua_pop(L, 1);
                    if (isScript && lua_objlen(L, -1) >= sizeof(uintptr_t))
                    {
                        const uintptr_t existingScript = *reinterpret_cast<uintptr_t*>(lua_touserdata(L, -1));
                        lua_State* candidate = TryGetLuaStateSafe(ScriptContext, existingScript);
                        if (usable(candidate))
                            found = candidate;
                    }
                }
                lua_pop(L, 1);
            }
        }
    }
    lua_settop(L, searchTop);
    return found;
}

int run_on_actor(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);

    uintptr_t actorPtr = 0;
    std::string class_name;
    if (!GetValidatedInstance(L, 1, actorPtr, &class_name) || class_name != "Actor")
    {
        luaL_error(L, "run_on_actor: Actor expected");
        return 0;
    }

    size_t codeLen = 0;
    const char* codeData = luaL_checklstring(L, 2, &codeLen);
    if (!codeData)
    {
        luaL_error(L, "run_on_actor: code expected");
        return 0;
    }
    std::string Code(codeData, codeLen);
    void* actorUd = lua_touserdata(L, 1);

    const uintptr_t ScriptContext = task_scheduler::GetScriptContext(Shared::LastDataModel);
    if (!ScriptContext)
        luaL_error(L, "run_on_actor: active ScriptContext is unavailable");

    lua_State* ActorState = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_actorMapMutex);
        auto it = g_actorStateByPtr.find(actorPtr);
        if (it != g_actorStateByPtr.end() && it->second && CheckMemory(reinterpret_cast<uintptr_t>(it->second)) &&
            it->second->tt == LUA_TTHREAD)
        {
            ActorState = it->second;
        }
    }
    if (!ActorState)
        ActorState = FindExistingActorState(L, 1, actorPtr, false);
    if (!ActorState)
        luaL_error(L, "run_on_actor: Actor has no valid Lua state");

    lua_remove(L, 2);
    lua_remove(L, 1);
    int Args = lua_gettop(L);

    {
        std::lock_guard<std::mutex> lock(g_actorMapMutex);
        g_actorPtrByGlobal[ActorState->global] = actorPtr;
        g_actorMainThread[ActorState->global] = ActorState;
        g_actorStateByPtr[actorPtr] = ActorState;
    }

    auto NL = lua_newthread(ActorState);
    const int threadRef = lua_ref(ActorState, -1);
    lua_pop(ActorState, 1);
    Roblox::Void2(NL, actorUd);
    lua_pop(NL, 1);
    task_scheduler::SetThreadCapabilities(NL, 8, MaxCapabilities);
    luaL_sandboxthread(NL);
    lua_settop(NL, 0);

    lua_newtable(NL);
    lua_setglobal(NL, "_G");
    lua_newtable(NL);
    lua_setglobal(NL, "shared");
    using namespace module::core::environment;

    http.register_lib(NL);
    Crypt::register_lib(NL);
    Input::register_lib(NL);
    Debug::register_lib(NL);
    Cache::register_lib(NL);
    Signals::register_lib(NL);
    Script::register_lib(NL);
    Closures::register_lib(NL);
    Instance::register_lib(NL);
    Websocket::register_lib(NL);
    Metatable::register_lib(NL);
    Filesystem::register_lib(NL);
    Reflection::register_lib(NL);
    Miscellaneous::register_lib(NL);
    if (FeatureGates::OthEnabled())
        Oth::register_lib(NL);
    Regex::register_lib(NL);
    FileDialog::register_lib(NL);
    Actor::register_lib(NL);
    initialize_hooks(NL);

    {
        // Keep the sandboxed executor environment so LuaStateProxy:Execute
        // can run source with the same globals on this actor's state.
        lua_pushvalue(NL, LUA_GLOBALSINDEX);
        const int envRef = lua_ref(NL, -1);
        lua_pop(NL, 1);
        int previousRef = LUA_NOREF;
        {
            std::lock_guard<std::mutex> lock(g_actorMapMutex);
            auto it = g_actorExecEnvRefs.find(ActorState->global);
            if (it != g_actorExecEnvRefs.end())
            {
                previousRef = it->second;
                it->second = envRef;
            }
            else
            {
                g_actorExecEnvRefs.emplace(ActorState->global, envRef);
            }
        }
        if (previousRef > LUA_REFNIL)
            lua_unref(ActorState, previousRef);
    }

    // Inject isparallel Lua wrapper (overrides C-level with coroutine-aware version)
    // The loaded code must run in Roblox's VM, which decodes client opcodes.

    // Deep copy helper (cycle-preserving, depth-bounded, never crosses global_States with lua_xmove)
    std::unordered_map<const void*, int> copiedTables;
    std::vector<int> copiedTableRefs;
    std::function<void(lua_State*, lua_State*, int, int)> deepCopy =
        [&](lua_State* src, lua_State* dst, int idx, int depth)
    {
        if (depth > 32 || !lua_checkstack(dst, 4))
        {
            lua_pushnil(dst);
            return;
        }
        int absIdx = lua_absindex(src, idx);
        switch (lua_type(src, absIdx))
        {
        case LUA_TTABLE:
        {
            const void* tblPtr = lua_topointer(src, absIdx);
            auto existing = copiedTables.find(tblPtr);
            if (existing != copiedTables.end())
            {
                lua_getref(dst, existing->second);
                break;
            }
            lua_newtable(dst);
            lua_pushvalue(dst, -1);
            const int dstRef = lua_ref(dst, -1);
            lua_pop(dst, 1);
            copiedTables.emplace(tblPtr, dstRef);
            copiedTableRefs.push_back(dstRef);
            lua_pushnil(src);
            while (lua_next(src, absIdx))
            {
                deepCopy(src, dst, -2, depth + 1);
                deepCopy(src, dst, -1, depth + 1);
                if (lua_isnil(dst, -2))
                    lua_pop(dst, 2);
                else
                    lua_settable(dst, -3);
                lua_pop(src, 1);
            }
            break;
        }
        case LUA_TUSERDATA:
        {
            const char* tn = luaL_typename(src, absIdx);
            if (tn && strcmp(tn, "Instance") == 0 && lua_objlen(src, absIdx) >= sizeof(uintptr_t))
                Roblox::Void2(dst, lua_touserdata(src, absIdx));
            else if (src->global == dst->global)
            {
                lua_pushvalue(src, absIdx);
                lua_xmove(src, dst, 1);
            }
            else
            {
                lua_pushnil(dst);
            }
            break;
        }
        case LUA_TSTRING:
        {
            size_t len = 0;
            const char* str = lua_tolstring(src, absIdx, &len);
            lua_pushlstring(dst, str ? str : "", len);
            break;
        }
        case LUA_TNUMBER:
            lua_pushnumber(dst, lua_tonumber(src, absIdx));
            break;
        case LUA_TVECTOR:
        {
            const float* v = lua_tovector(src, absIdx);
            if (v)
                lua_pushvector(dst, v[0], v[1], v[2]);
            else
                lua_pushnil(dst);
            break;
        }
        case LUA_TBOOLEAN:
            lua_pushboolean(dst, lua_toboolean(src, absIdx));
            break;
        case LUA_TNIL:
            lua_pushnil(dst);
            break;
        default:
            if (src->global == dst->global)
            {
                lua_pushvalue(src, absIdx);
                lua_xmove(src, dst, 1);
            }
            else
            {
                lua_pushnil(dst);
            }
            break;
        }
    };

    const std::string WrappedCode = "task = table.clone(task)\n" +
                                    EmbeddedScripts::Get(EmbeddedScripts::Id::ActorSignal) + "\n" +
                                    EmbeddedScripts::Get(EmbeddedScripts::Id::ActorIsParallel) + "\n" + Code;
    std::string Bytecode = Execution::CompileScript(WrappedCode);
    int LoadResult = luau_load(NL, "@Actor", Bytecode.c_str(), Bytecode.size(), 0);
    if (LoadResult == LUA_OK)
    {
        if (Closure* Cl = clvalue(luaA_toobject(NL, -1)))
            if (Cl && Cl->l.p)
                task_scheduler::SetProtoCapabilities(Cl->l.p, &MaxCapabilities);
        for (int i{1}; i <= Args; i++)
            deepCopy(L, NL, i, 0);
        for (int ref : copiedTableRefs)
            lua_unref(NL, ref);
        copiedTableRefs.clear();
        lua_getglobal(NL, "task");
        lua_getfield(NL, -1, "defer");
        lua_remove(NL, -2);
        lua_insert(NL, 1);
        const int status = lua_pcall(NL, Args + 1, 0, 0);
        lua_unref(ActorState, threadRef);
        if (status != LUA_OK)
            luaL_error(L, "run_on_actor dispatch failed: %s", lua_tostring(NL, -1));
    }
    else
    {
        for (int ref : copiedTableRefs)
            lua_unref(NL, ref);
        copiedTableRefs.clear();
        const char* err = lua_tostring(NL, -1);
        lua_unref(ActorState, threadRef);
        lua_pop(NL, 1);
        luaL_error(L, "%s", err);
        return 0;
    }
    return 0;
}

int runonactor(lua_State* L)
{
    return run_on_actor(L);
}

struct CommProxy
{
    global_State* global = nullptr;
    lua_State* owner = nullptr; // main thread of the VM that owns proxyRef
    int proxyRef = LUA_NOREF;
};

struct CommChannelData
{
    int channelRef = LUA_NOREF; // channel table in the VM that created it
    lua_State* mainL = nullptr; // the thread that created it
    uintptr_t bindable = 0;     // BindableEvent Instance backing the channel
    void* control = nullptr;    // shared_ptr control block of the creating VM's wrapper
    std::vector<CommProxy> proxies;
};

static std::mutex commMutex;
static std::unordered_map<int, CommChannelData> commIdToData;
static int nextCommId = 1;

struct InstanceSharedPtrSlot
{
    void* raw;
    void* control;
};

// Pushes an owning Instance userdata for the channel's BindableEvent into L.
// The control block comes from the creating VM's wrapper (kept alive by the
// channel registry ref); a null control block yields a non-owning wrapper
// whose signal objects never receive events, so both halves are required.
static bool PushInstanceBySlot(lua_State* L, uintptr_t instancePtr, void* control)
{
    if (!L || !instancePtr)
        return false;
    const int top = lua_gettop(L);
    InstanceSharedPtrSlot slot{reinterpret_cast<void*>(instancePtr), control};
    Roblox::PushInstance(L, &slot);
    if (lua_isuserdata(L, -1))
        return true;
    lua_settop(L, top);
    return false;
}

int create_comm_channel(lua_State* L)
{
    int commId;
    {
        std::lock_guard<std::mutex> lock(commMutex);
        commId = nextCommId++;
    }

    // The channel is a BindableEvent: the engine copies the arguments and
    // delivers to connections in every VM that obtained it, instead of the
    // executor encoding the payload and pushing it into every VM by hand.
    lua_getglobal(L, "Instance");
    if (!lua_istable(L, -1))
        luaL_error(L, "create_comm_channel: Instance library unavailable");
    lua_getfield(L, -1, "new");
    lua_remove(L, -2);
    if (!lua_isfunction(L, -1))
        luaL_error(L, "create_comm_channel: Instance.new unavailable");
    lua_pushstring(L, "BindableEvent");
    if (lua_pcall(L, 1, 1, 0) != LUA_OK)
    {
        const char* err = lua_tostring(L, -1);
        luaL_error(L, "create_comm_channel: %s", err ? err : "Instance.new failed");
    }
    if (!lua_isuserdata(L, -1))
        luaL_error(L, "create_comm_channel: Instance.new returned no object");

    // Actor VMs that relay through this channel are sandboxed threads;
    // a non-Sandboxed BindableEvent refuses their Fire calls. Set it on the
    // engine instance before any wrapper leaves this VM.
    lua_pushboolean(L, true);
    lua_setfield(L, -2, "Sandboxed");

    const int instIdx = lua_gettop(L);
    uintptr_t instPtr = 0;
    void* control = nullptr;
    void* payload = lua_touserdata(L, instIdx);
    // Instance userdata begins with the shared_ptr<Instance> the engine built
    // (raw pointer, control block); instance.cpp passes the same bytes straight
    // to InstanceBridge::Push. Reusing the control block lets other VMs push
    // owning wrappers whose signals actually receive events.
    if (payload && lua_objlen(L, instIdx) >= 2 * sizeof(void*))
    {
        instPtr = *reinterpret_cast<const uintptr_t*>(payload);
        control = reinterpret_cast<void**>(payload)[1];
    }
    if (!instPtr || !CheckMemory(instPtr))
        luaL_error(L, "create_comm_channel: failed to create BindableEvent");
    if (!control)
        luaL_error(L, "create_comm_channel: BindableEvent wrapper has no control block");

    lua_pushvalue(L, instIdx);
    const int channelRef = lua_ref(L, -1);
    lua_pop(L, 1);

    {
        std::lock_guard<std::mutex> lock(commMutex);
        CommChannelData data;
        data.channelRef = channelRef;
        data.mainL = L;
        data.bindable = instPtr;
        data.control = control;
        commIdToData[commId] = std::move(data);
    }

    lua_pushinteger(L, commId);
    lua_insert(L, -2);
    return 2;
}

int get_comm_channel(lua_State* L)
{
    if (lua_gettop(L) < 1 || lua_isnil(L, 1))
    {
        lua_pushnil(L);
        return 1;
    }

    const int commId = static_cast<int>(lua_tointeger(L, 1));

    int mainChannelRef = LUA_NOREF;
    int existingProxyRef = LUA_NOREF;
    uintptr_t bindablePtr = 0;
    void* control = nullptr;
    bool isSameVm = false;
    bool missing = false;
    {
        std::lock_guard<std::mutex> lock(commMutex);
        auto it = commIdToData.find(commId);
        if (it == commIdToData.end())
        {
            missing = true;
        }
        else if (it->second.mainL && L->global == it->second.mainL->global)
        {
            isSameVm = true;
            mainChannelRef = it->second.channelRef;
        }
        else
        {
            bindablePtr = it->second.bindable;
            control = it->second.control;
            for (const auto& proxy : it->second.proxies)
            {
                if (proxy.global == L->global && proxy.proxyRef != LUA_NOREF)
                {
                    existingProxyRef = proxy.proxyRef;
                    break;
                }
            }
        }
    }
    if (missing)
    {
        lua_pushnil(L);
        return 1;
    }

    if (isSameVm)
    {
        lua_getref(L, mainChannelRef);
        return 1;
    }

    if (existingProxyRef != LUA_NOREF)
    {
        lua_getref(L, existingProxyRef);
        return 1;
    }

    if (!PushInstanceBySlot(L, bindablePtr, control))
    {
        lua_pushnil(L);
        return 1;
    }

    const int proxyRef = lua_ref(L, -1);

    lua_State* ownerMain = (L->global && L->global->mainthread) ? L->global->mainthread : L;
    {
        std::lock_guard<std::mutex> lock(commMutex);
        auto it = commIdToData.find(commId);
        if (it != commIdToData.end())
        {
            bool exists = false;
            for (const auto& proxy : it->second.proxies)
            {
                if (proxy.global == L->global)
                    exists = true;
            }
            if (!exists)
                it->second.proxies.push_back({L->global, ownerMain, proxyRef});
        }
    }
    return 1;
}

int getactorthreads(lua_State* L)
{
    lua_newtable(L);
    int idx = 0;

    std::lock_guard<std::mutex> lock(g_actorMapMutex);
    for (auto it = g_actorMainThread.begin(); it != g_actorMainThread.end();)
    {
        lua_State* th = it->second;
        if (!th || !CheckMemory(reinterpret_cast<uintptr_t>(th)) || th->tt != LUA_TTHREAD || th->global == L->global)
        {
            it = g_actorMainThread.erase(it);
            continue;
        }
        lua_rawcheckstack(L, 2);
        lua_pushinteger(L, ++idx);
        setthvalue(L, L->top, th);
        incr_top(L);
        lua_settable(L, -3);
        ++it;
    }

    return 1;
}

int getdeletedactors(lua_State* L)
{
    std::unordered_set<uintptr_t> live;
    const int top = lua_gettop(L);
    getactors(L);
    if (lua_istable(L, -1))
    {
        const int count = static_cast<int>(lua_objlen(L, -1));
        for (int i = 1; i <= count; ++i)
        {
            lua_rawgeti(L, -1, i);
            if (lua_isuserdata(L, -1) && lua_objlen(L, -1) >= sizeof(uintptr_t))
                live.insert(*reinterpret_cast<const uintptr_t*>(lua_touserdata(L, -1)));
            lua_pop(L, 1);
        }
    }
    lua_settop(L, top);

    std::vector<std::pair<uintptr_t, lua_State*>> known;
    {
        std::lock_guard<std::mutex> lock(g_actorMapMutex);
        for (const auto& kv : g_actorStateByPtr)
            known.push_back(kv);
        for (const auto& kv : g_actorPtrByGlobal)
        {
            auto it = g_actorMainThread.find(kv.first);
            if (it != g_actorMainThread.end())
                known.emplace_back(kv.second, it->second);
        }
    }

    lua_newtable(L);
    int idx = 0;
    std::unordered_set<lua_State*> seen;
    for (const auto& entry : known)
    {
        if (live.count(entry.first) || !entry.second || seen.count(entry.second))
            continue;
        seen.insert(entry.second);
        lua_State* state = entry.second;
        if (!CheckMemory(reinterpret_cast<uintptr_t>(state)) || state->tt != LUA_TTHREAD)
            continue;
        LuaStateProxy::PushProxyForState(L, state, true);
        lua_rawseti(L, -2, ++idx);
    }
    return 1;
}

bool GetActorPtrByState(lua_State* state, uintptr_t& outActorPtr)
{
    outActorPtr = 0;
    if (!state || !CheckMemory(reinterpret_cast<uintptr_t>(state)) || state->tt != LUA_TTHREAD)
        return false;
    if (state->userdata && !state->userdata->Actor.expired())
    {
        auto locked = state->userdata->Actor.lock();
        const uintptr_t ptr = reinterpret_cast<uintptr_t>(locked.get());
        if (ptr)
        {
            outActorPtr = ptr;
            return true;
        }
    }
    std::lock_guard<std::mutex> lock(g_actorMapMutex);
    auto it = g_actorPtrByGlobal.find(state->global);
    if (it == g_actorPtrByGlobal.end() || !it->second)
        return false;
    outActorPtr = it->second;
    return true;
}

bool PushActorExecEnv(lua_State* actorState, lua_State* targetThread)
{
    if (!actorState || !targetThread || !actorState->global || actorState->global != targetThread->global)
        return false;
    int envRef = LUA_NOREF;
    {
        std::lock_guard<std::mutex> lock(g_actorMapMutex);
        auto it = g_actorExecEnvRefs.find(actorState->global);
        if (it == g_actorExecEnvRefs.end())
            return false;
        envRef = it->second;
    }
    if (envRef == LUA_NOREF)
        return false;
    lua_getref(targetThread, envRef);
    if (!lua_istable(targetThread, -1))
    {
        lua_pop(targetThread, 1);
        return false;
    }
    lua_replace(targetThread, LUA_GLOBALSINDEX);
    return true;
}

void RegisterActorState(uintptr_t actorPtr, lua_State* state)
{
    if (!actorPtr || !state || !CheckMemory(reinterpret_cast<uintptr_t>(state)) || state->tt != LUA_TTHREAD)
        return;
    std::lock_guard<std::mutex> lock(g_actorMapMutex);
    g_actorPtrByGlobal[state->global] = actorPtr;
    g_actorMainThread[state->global] = state;
    g_actorStateByPtr[actorPtr] = state;
}

void CollectActorStates(std::vector<std::pair<uintptr_t, lua_State*>>& out)
{
    out.clear();
    std::lock_guard<std::mutex> lock(g_actorMapMutex);
    std::unordered_set<lua_State*> seen;
    for (const auto& kv : g_actorStateByPtr)
    {
        lua_State* state = kv.second;
        if (!state || !seen.insert(state).second)
            continue;
        if (!CheckMemory(reinterpret_cast<uintptr_t>(state)) || state->tt != LUA_TTHREAD)
            continue;
        out.emplace_back(kv.first, state);
    }
    for (const auto& kv : g_actorPtrByGlobal)
    {
        auto it = g_actorMainThread.find(kv.first);
        if (it == g_actorMainThread.end())
            continue;
        lua_State* state = it->second;
        if (!state || !seen.insert(state).second)
            continue;
        if (!CheckMemory(reinterpret_cast<uintptr_t>(state)) || state->tt != LUA_TTHREAD)
            continue;
        out.emplace_back(kv.second, state);
    }
}

bool PushActorInstance(lua_State* L, uintptr_t actorPtr)
{
    if (!L || !actorPtr || !CheckMemory(actorPtr))
        return false;

    lua_pushlightuserdata(L, reinterpret_cast<void*>(Roblox::PushInstance));
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        return false;
    }

    lua_pushlightuserdata(L, reinterpret_cast<void*>(actorPtr));
    lua_rawget(L, -2);
    lua_remove(L, -2);
    if (lua_isnil(L, -1))
    {
        lua_pop(L, 1);
        return false;
    }
    return true;
}

int getactorfromthread(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTHREAD);
    lua_State* thread = lua_tothread(L, 1);
    if (!thread || !CheckMemory(reinterpret_cast<uintptr_t>(thread)) || thread->tt != LUA_TTHREAD)
    {
        lua_pushnil(L);
        return 1;
    }

    uintptr_t actorPtr = 0;
    {
        std::lock_guard<std::mutex> lock(g_actorMapMutex);
        auto it = g_actorPtrByGlobal.find(thread->global);
        if (it != g_actorPtrByGlobal.end())
            actorPtr = it->second;
    }

    if (!actorPtr || !CheckMemory(actorPtr))
    {
        lua_pushnil(L);
        return 1;
    }

    lua_pushlightuserdata(L, reinterpret_cast<void*>(Roblox::PushInstance));
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (!lua_istable(L, -1))
    {
        lua_pop(L, 1);
        lua_pushnil(L);
        return 1;
    }

    lua_pushlightuserdata(L, reinterpret_cast<void*>(actorPtr));
    lua_rawget(L, -2);
    lua_remove(L, -2);
    return 1;
}

int runonthread(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTHREAD);
    lua_State* targetL = lua_tothread(L, 1);
    size_t codeLen = 0;
    const char* code = luaL_checklstring(L, 2, &codeLen);

    if (!targetL || !CheckMemory(reinterpret_cast<uintptr_t>(targetL)) || targetL->tt != LUA_TTHREAD || targetL == L ||
        targetL->global != L->global)
        luaL_argerror(L, 1, "invalid thread");

    std::string bytecode = Execution::CompileScript(std::string(code, codeLen));
    const uint8_t oldStatus = targetL->status;
    const int targetTop = lua_gettop(targetL);
    const int extraArgs = lua_gettop(L) - 2;

    targetL->status = 0;
    if (luau_load(targetL, "@runonthread", bytecode.data(), bytecode.size(), 0) != LUA_OK)
    {
        const char* err = lua_tostring(targetL, -1);
        std::string msg = err ? err : "failed to load script";
        lua_settop(targetL, targetTop);
        targetL->status = oldStatus;
        luaL_error(L, "%s", msg.c_str());
    }

    if (Closure* cl = clvalue(luaA_toobject(targetL, -1)))
        if (cl && cl->l.p)
            task_scheduler::SetProtoCapabilities(cl->l.p, &MaxCapabilities);

    for (int i = 3; i <= 2 + extraArgs; ++i)
    {
        lua_pushvalue(L, i);
        lua_xmove(L, targetL, 1);
    }

    const int status = lua_pcall(targetL, extraArgs, 0, 0);
    if (status != LUA_OK)
    {
        const char* err = lua_tostring(targetL, -1);
        std::string msg = err ? err : "runonthread execution failed";
        lua_settop(targetL, targetTop);
        targetL->status = oldStatus;
        luaL_error(L, "%s", msg.c_str());
    }

    lua_settop(targetL, targetTop);
    targetL->status = oldStatus;
    return 0;
}

void register_lib(lua_State* L)
{
    Environment->make_global(L, "getactors", Actor::getactors, funcnameinc++);
    Environment->make_global(L, "get_current_actor", Actor::get_current_actor, funcnameinc++);
    Environment->make_global(L, "getcurrentactor", Actor::get_current_actor, funcnameinc++);
    Environment->make_global(L, "getactorthreads", Actor::getactorthreads, funcnameinc++);
    Environment->make_global(L, "getactorfromthread", Actor::getactorfromthread, funcnameinc++);
    Environment->make_global(L, "getactorfromstate", Actor::getactorfromthread, funcnameinc++);
    Environment->make_global(L, "get_actor_from_state", Actor::getactorfromthread, funcnameinc++);
    Environment->make_global(L, "getdeletedactors", Actor::getdeletedactors, funcnameinc++);
    Environment->make_global(L, "get_deleted_actors", Actor::getdeletedactors, funcnameinc++);
    Environment->make_global(L, "runonthread", Actor::runonthread, funcnameinc++);
    Environment->make_global(L, "run_on_thread", Actor::runonthread, funcnameinc++);
    Environment->make_global(L, "isparallel", Actor::isparallel, funcnameinc++);
    Environment->make_global(L, "checkparallel", Actor::isparallel, funcnameinc++);
    Environment->make_global(L, "run_on_actor", Actor::run_on_actor, funcnameinc++);
    Environment->make_global(L, "runonactor", Actor::runonactor, funcnameinc++);
    Environment->make_global(L, "create_comm_channel", Actor::create_comm_channel, funcnameinc++);
    Environment->make_global(L, "get_comm_channel", Actor::get_comm_channel, funcnameinc++);
    Environment->make_global(L, "createcommchannel", Actor::create_comm_channel, funcnameinc++);
    Environment->make_global(L, "getcommchannel", Actor::get_comm_channel, funcnameinc++);
}

void ResetLibraryState()
{
    // During a DataModel reset Shared::ExploitThread/RobloxState are already
    // cleared and the old Lua state may be freed; just drop the maps instead
    // of calling lua_unref() through a stale owner pointer.
    const bool releaseRefs = Shared::ExploitThread != nullptr || Shared::RobloxState != nullptr;
    std::vector<std::pair<lua_State*, int>> envRefsToDispose;
    {
        std::lock_guard<std::mutex> lock(g_actorMapMutex);
        if (releaseRefs)
        {
            envRefsToDispose.reserve(g_actorExecEnvRefs.size());
            for (const auto& kv : g_actorExecEnvRefs)
            {
                if (kv.second <= LUA_REFNIL)
                    continue;
                lua_State* owner = nullptr;
                auto it = g_actorMainThread.find(kv.first);
                if (it != g_actorMainThread.end())
                    owner = it->second;
                else if (Shared::ExploitThread && Shared::ExploitThread->global == kv.first)
                    owner = Shared::ExploitThread;
                else if (Shared::RobloxState && Shared::RobloxState->global == kv.first)
                    owner = Shared::RobloxState;
                if (owner && CheckMemory(reinterpret_cast<uintptr_t>(owner)) && owner->tt == LUA_TTHREAD)
                    envRefsToDispose.emplace_back(owner, kv.second);
            }
        }
        g_actorPtrByGlobal.clear();
        g_actorMainThread.clear();
        g_actorStateByPtr.clear();
        g_actorExecEnvRefs.clear();
    }
    for (const auto& entry : envRefsToDispose)
        lua_unref(entry.first, entry.second);
    {
        std::lock_guard<std::mutex> lock(commMutex);
        commIdToData.clear();
    }
}
} // namespace Actor
