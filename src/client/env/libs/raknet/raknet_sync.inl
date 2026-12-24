// Synchronous live-packet hook dispatch for raknet.
#include <condition_variable>
#include <memory>
#include <thread>

struct SyncPacket
{
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    bool blocked = false;
    bool modified = false;
    bool outgoing = false;
    uint8_t id = 0;
    uint8_t itemId = 0;
    uint32_t originalSize = 0;
    PacketPriority priority = IMMEDIATE_PRIORITY;
    PacketReliability reliability = UNRELIABLE;
    char orderingChannel = 0;
    bool broadcast = false;
    uint32_t forceReceipt = 0;
    uint64_t systemIdentifier = 0;
    std::vector<uint8_t> data;
    std::vector<uint8_t> modifiedBytes;
};

static lua_State* g_hookLua = nullptr;
static std::thread::id g_hookLuaThreadId;
static thread_local bool t_inPacketDispatch = false;
static std::mutex g_syncMutex;
static std::vector<std::shared_ptr<SyncPacket>> g_syncQueue;

static const std::vector<uint8_t>& CurrentPacketBytes(const SyncPacket* p)
{
    return (p && p->modified) ? p->modifiedBytes : p->data;
}

struct LivePacketUD
{
    SyncPacket* packet;
};

static int livepkt_index(lua_State* L);
static int livepkt_newindex(lua_State* L);
static int livepkt_gc(lua_State* L);

static void EnsureLivePacketMeta(lua_State* L)
{
    if (luaL_newmetatable(L, "RaknetLivePacket"))
    {
        lua_pushcfunction(L, livepkt_index, "RaknetLivePacket.__index");
        lua_setfield(L, -2, "__index");
        lua_pushcfunction(L, livepkt_newindex, "RaknetLivePacket.__newindex");
        lua_setfield(L, -2, "__newindex");
        lua_pushcfunction(L, livepkt_gc, "RaknetLivePacket.__gc");
        lua_setfield(L, -2, "__gc");
        lua_pushstring(L, "RaknetPacket");
        lua_setfield(L, -2, "__type");
    }
    lua_pop(L, 1);
}

static void pushLivePacket(lua_State* L, SyncPacket* packet)
{
    EnsureLivePacketMeta(L);
    LivePacketUD* ud = static_cast<LivePacketUD*>(lua_newuserdata(L, sizeof(LivePacketUD)));
    ud->packet = packet;
    luaL_getmetatable(L, "RaknetLivePacket");
    lua_setmetatable(L, -2);
}

static int livepkt_gc(lua_State* L)
{
    auto* ud = static_cast<LivePacketUD*>(lua_touserdata(L, 1));
    if (ud)
        ud->packet = nullptr;
    return 0;
}

static int livepkt_block(lua_State* L)
{
    auto* ud = static_cast<LivePacketUD*>(lua_touserdata(L, 1));
    if (ud && ud->packet)
        ud->packet->blocked = true;
    return 0;
}

static int livepkt_setdata(lua_State* L)
{
    auto* ud = static_cast<LivePacketUD*>(lua_touserdata(L, 1));
    if (!ud || !ud->packet)
        return 0;
    std::vector<uint8_t> bytes;
    if (lua_isstring(L, 2))
    {
        size_t len = 0;
        const char* s = lua_tolstring(L, 2, &len);
        bytes.assign(reinterpret_cast<const uint8_t*>(s), reinterpret_cast<const uint8_t*>(s) + len);
    }
    else if (lua_type(L, 2) == LUA_TBUFFER)
    {
        size_t len = 0;
        const void* b = lua_tobuffer(L, 2, &len);
        bytes.assign(reinterpret_cast<const uint8_t*>(b), reinterpret_cast<const uint8_t*>(b) + len);
    }
    else if (lua_istable(L, 2))
    {
        const int len = static_cast<int>(lua_objlen(L, 2));
        if (len < 0 || len > (1 << 20))
            luaL_argerror(L, 2, "packet data too large");
        bytes.resize(static_cast<size_t>(len));
        for (int i = 0; i < len; ++i)
        {
            lua_rawgeti(L, 2, i + 1);
            bytes[static_cast<size_t>(i)] = static_cast<uint8_t>(lua_tointeger(L, -1));
            lua_pop(L, 1);
        }
    }
    else
        luaL_typeerror(L, 2, "buffer, string, or table");
    if (bytes.size() > 0x100000)
        luaL_argerror(L, 2, "packet data too large");
    ud->packet->modifiedBytes = std::move(bytes);
    ud->packet->modified = true;
    return 0;
}

static int livepkt_index(lua_State* L)
{
    auto* ud = static_cast<LivePacketUD*>(lua_touserdata(L, 1));
    const char* key = luaL_checkstring(L, 2);
    if (!ud || !ud->packet || !key)
    {
        lua_pushnil(L);
        return 1;
    }
    SyncPacket* p = ud->packet;
    if (!strcmp(key, "Block"))
        return lua_pushcfunction(L, livepkt_block, "RaknetPacket.Block"), 1;
    if (!strcmp(key, "Ignore"))
        return lua_pushcfunction(L, livepkt_block, "RaknetPacket.Ignore"), 1;
    if (!strcmp(key, "SetData"))
        return lua_pushcfunction(L, livepkt_setdata, "RaknetPacket.SetData"), 1;
    const auto& bytes = CurrentPacketBytes(p);
    if (!strcmp(key, "AsString"))
    {
        lua_pushlstring(L, reinterpret_cast<const char*>(bytes.data()), bytes.size());
        return 1;
    }
    if (!strcmp(key, "AsArray") || !strcmp(key, "Bytes"))
    {
        lua_newtable(L);
        for (size_t i = 0; i < bytes.size() && i < 0x100000; ++i)
        {
            lua_pushinteger(L, bytes[i]);
            lua_rawseti(L, -2, static_cast<lua_Integer>(i + 1));
        }
        return 1;
    }
    if (!strcmp(key, "AsBuffer") || !strcmp(key, "Data"))
    {
        void* buf = lua_newbuffer(L, static_cast<int>(bytes.size()));
        if (buf && !bytes.empty())
            memcpy(buf, bytes.data(), bytes.size());
        return 1;
    }
    if (!strcmp(key, "ID") || !strcmp(key, "Id") || !strcmp(key, "PacketId") || !strcmp(key, "PacketID"))
    {
        lua_pushinteger(L, bytes.empty() ? 0 : bytes[0]);
        return 1;
    }
    if (!strcmp(key, "ItemId"))
    {
        lua_pushinteger(L, bytes.size() > 1 ? bytes[1] : 0);
        return 1;
    }
    if (!strcmp(key, "Size") || !strcmp(key, "Length"))
    {
        lua_pushinteger(L, static_cast<lua_Integer>(bytes.size()));
        return 1;
    }
    if (!strcmp(key, "Priority"))
    {
        lua_pushinteger(L, static_cast<int>(p->priority));
        return 1;
    }
    if (!strcmp(key, "Reliability"))
    {
        lua_pushinteger(L, static_cast<int>(p->reliability));
        return 1;
    }
    if (!strcmp(key, "OrderingChannel"))
    {
        lua_pushinteger(L, static_cast<int>(static_cast<unsigned char>(p->orderingChannel)));
        return 1;
    }
    if (!strcmp(key, "Blocked"))
    {
        lua_pushboolean(L, p->blocked ? 1 : 0);
        return 1;
    }
    if (!strcmp(key, "Modified"))
    {
        lua_pushboolean(L, p->modified ? 1 : 0);
        return 1;
    }
    if (!strcmp(key, "Broadcast"))
    {
        lua_pushboolean(L, p->broadcast ? 1 : 0);
        return 1;
    }
    if (!strcmp(key, "ForceReceiptNumber"))
    {
        lua_pushinteger(L, static_cast<lua_Integer>(p->forceReceipt));
        return 1;
    }
    if (!strcmp(key, "SystemIdentifier"))
    {
        char buf[32];
        snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(p->systemIdentifier));
        lua_pushstring(L, buf);
        return 1;
    }
    if (!strcmp(key, "Transport"))
    {
        lua_pushstring(L, "RakNet");
        return 1;
    }
    if (!strcmp(key, "TransportChannel"))
    {
        lua_pushinteger(L, -1);
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

static int livepkt_newindex(lua_State* L)
{
    auto* ud = static_cast<LivePacketUD*>(lua_touserdata(L, 1));
    const char* key = luaL_checkstring(L, 2);
    if (!ud || !ud->packet || !key)
        return 0;
    SyncPacket* p = ud->packet;
    if (!strcmp(key, "Blocked"))
        p->blocked = lua_toboolean(L, 3) != 0;
    else if (!strcmp(key, "Bytes") || !strcmp(key, "AsString"))
    {
        lua_pushcfunction(L, livepkt_setdata, "livepkt_setdata");
        lua_pushvalue(L, 1);
        lua_pushvalue(L, 3);
        lua_pcall(L, 2, 0, 0);
    }
    return 0;
}

static void InvokePacketHooksOnLua(lua_State* L, SyncPacket& p)
{
    if (!L || t_inPacketDispatch)
        return;
    std::vector<int> refs;
    {
        std::lock_guard<std::mutex> lock(hooksMutex);
        auto& list = p.outgoing ? OnSharedSendCallbacks : OnSharedReceiveCallbacks;
        for (auto& cb : list)
            if (p.outgoing || cb.packetId < 0 || cb.packetId == static_cast<int>(p.id))
                refs.push_back(cb.ref);
    }
    if (refs.empty())
        return;
    t_inPacketDispatch = true;
    const int top = lua_gettop(L);
    for (int ref : refs)
    {
        if (p.blocked)
            break;
        lua_State* th = lua_newthread(L);
        if (!th || !lua_checkstack(th, 8))
        {
            lua_settop(L, top);
            continue;
        }
        lua_getref(th, ref);
        if (lua_type(th, -1) != LUA_TFUNCTION)
        {
            lua_pop(th, 1);
            lua_settop(L, top);
            continue;
        }
        pushLivePacket(th, &p);
        if (lua_pcall(th, 1, 0, 0) != LUA_OK)
        {
            const char* err = lua_tostring(th, -1);
            if (err)
            {
                OutputDebugStringA("[Raknet] hook error: ");
                OutputDebugStringA(err);
                OutputDebugStringA("\n");
            }
            lua_pop(th, 1);
        }
        lua_settop(L, top);
    }
    t_inPacketDispatch = false;
}

static void ProcessSyncHooks(lua_State* L)
{
    std::vector<std::shared_ptr<SyncPacket>> batch;
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        if (g_syncQueue.empty())
            return;
        batch.swap(g_syncQueue);
    }
    for (auto& sp : batch)
    {
        InvokePacketHooksOnLua(L, *sp);
        {
            std::lock_guard<std::mutex> lock(sp->mutex);
            sp->done = true;
        }
        sp->cv.notify_all();
    }
}

static void DispatchPacketSync(SyncPacket& p)
{
    if (!g_hookLua || t_inPacketDispatch)
        return;
    bool has = false;
    {
        std::lock_guard<std::mutex> lock(hooksMutex);
        has = p.outgoing ? !OnSharedSendCallbacks.empty() : !OnSharedReceiveCallbacks.empty();
    }
    if (!has)
        return;
    if (std::this_thread::get_id() == g_hookLuaThreadId)
    {
        InvokePacketHooksOnLua(g_hookLua, p);
        return;
    }
    auto req = std::make_shared<SyncPacket>();
    req->outgoing = p.outgoing;
    req->id = p.id;
    req->itemId = p.itemId;
    req->originalSize = p.originalSize;
    req->priority = p.priority;
    req->reliability = p.reliability;
    req->orderingChannel = p.orderingChannel;
    req->broadcast = p.broadcast;
    req->forceReceipt = p.forceReceipt;
    req->systemIdentifier = p.systemIdentifier;
    req->data = p.data;
    {
        std::lock_guard<std::mutex> lock(g_syncMutex);
        g_syncQueue.push_back(req);
    }
    std::unique_lock<std::mutex> lock(req->mutex);
    if (!req->cv.wait_for(lock, std::chrono::milliseconds(300), [&] { return req->done; }))
        return;
    if (req->blocked)
        p.blocked = true;
    if (req->modified)
    {
        p.modified = true;
        p.modifiedBytes = req->modifiedBytes;
    }
}
