#include "client/env/libs/signals/signals.hpp"

#include "client/env/env.hpp"
#include "client/env/libs/closures/closures.hpp"
#include "core/diagnostics/log.hpp"
#include "core/globals.hpp"
#include "core/roblox/offsets/update.hpp"
#include "utils/utils.hpp"

#include <lapi.h>
#include <ldo.h>
#include <lgc.h>
#include <lobject.h>

#include <cstdlib>
#include <mutex>
#include <unordered_set>
#include <utility>

namespace
{
static uint64_t gcv2NowUs()
{
    static const uint64_t freq = []
    {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return static_cast<uint64_t>(f.QuadPart ? f.QuadPart : 1);
    }();
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<uint64_t>(c.QuadPart) * 1000000ULL / freq;
}

// TEMP instrumentation (revert before finishing): hot-path signal counters.
inline std::atomic<uint64_t> g_dbgDispatchCalls{0};
inline std::atomic<uint64_t> g_dbgDispatchFail{0};
inline std::atomic<uint64_t> g_dbgDispatchArgs{0};
inline std::atomic<uint64_t> g_dbgDispatchTables{0};
inline std::atomic<uint64_t> g_dbgDispatchUs{0};
inline std::atomic<uint64_t> g_dbgDispatchCopyUs{0};
inline std::atomic<uint64_t> g_dbgIndexCalls{0};
inline std::atomic<uint64_t> g_dbgIndexUs{0};
inline std::atomic<uint64_t> g_dbgIndexForeignCalls{0};
inline std::atomic<uint64_t> g_dbgIndexForeignUs{0};
inline std::atomic<uint64_t> g_dbgIndexFnCalls{0};
inline std::atomic<uint64_t> g_dbgIndexThreadCalls{0};
inline std::atomic<uint64_t> g_dbgPushCalls{0};
inline std::atomic<uint64_t> g_dbgPushUs{0};
inline std::atomic<uint64_t> g_dbgGcvOwnUs{0};
inline std::atomic<uint64_t> g_dbgGcvOnceUs{0};
inline std::atomic<uint64_t> g_dbgGcvPushCallUs{0};
inline std::atomic<uint64_t> g_dbgGcvSlotUs{0};
inline std::atomic<uint64_t> g_dbgGcvTrackedUs{0};
inline std::atomic<uint64_t> g_dbgGcvSetiUs{0};
inline std::atomic<uint64_t> g_dbgGcvProxyTotalUs{0};
inline std::atomic<uint64_t> g_dbgGcvWalkTotalUs{0};
inline std::atomic<uint64_t> g_dbgGcvPreTotalUs{0};
inline std::atomic<uint64_t> g_dbgGcvTypeTotalUs{0};
inline std::atomic<uint64_t> g_dbgGcvKeyTotalUs{0};
inline std::atomic<uint64_t> g_dbgGcvLockTotalUs{0};
inline std::atomic<uint64_t> g_dbgPushHitN{0};
inline std::atomic<uint64_t> g_dbgPushCacheLookupUs{0};
inline std::atomic<uint64_t> g_dbgPushValidateUs{0};

struct DbgScopeTimer
{
    uint64_t start;
    std::atomic<uint64_t>* total;
    std::atomic<uint64_t>* count;
    DbgScopeTimer(std::atomic<uint64_t>* t, std::atomic<uint64_t>* c = nullptr)
        : start(gcv2NowUs()), total(t), count(c) {}
    ~DbgScopeTimer()
    {
        if (total)
            total->fetch_add(gcv2NowUs() - start, std::memory_order_relaxed);
        if (count)
            count->fetch_add(1, std::memory_order_relaxed);
    }
};

struct RegionCacheEntry
{
    uintptr_t start = 0;
    uintptr_t end = 0;
    bool valid = false;
};

static bool IsReadableRangeCached(uintptr_t start, size_t size)
{
    if (start < 0x10000 || start >= 0x00007FFFFFFFFFFFULL || start + size < start)
        return false;

    // Connection nodes, weak objects and their Lua threads are allocated in the
    // same 64 KiB heap pages, so the old direct-mapped cache indexed on
    // (start >> 16) & 255 thrashed and every read fell through to VirtualQuery.
    // 8-way sets keyed on mixed page/region bits keep a hot connection cached.
    // The victim index is per-set: a single global counter evicted the way a
    // wide calibration scan was about to reuse next, so every scanned read
    // missed and re-queried (measured 286ms under the signal mutex).
    constexpr uint32_t kSetCount = 1024;
    constexpr uint32_t kWays = 8;
    static thread_local RegionCacheEntry cache[kSetCount][kWays]{};
    static thread_local uint32_t setVictim[kSetCount]{};
    static thread_local uint64_t cacheTick = 0;
    static thread_local uint32_t checkCounter = 0;

    if ((++checkCounter & 1023u) == 0)
    {
        const uint64_t now = GetTickCount64();
        if (now - cacheTick > 1000)
        {
            memset(cache, 0, sizeof(cache));
            cacheTick = now;
        }
    }

    const uintptr_t reqEnd = start + size;
    const uint32_t set = static_cast<uint32_t>(((start >> 12) ^ (start >> 24) ^ (start >> 36)) & (kSetCount - 1u));
    RegionCacheEntry* ways = cache[set];
    for (uint32_t i = 0; i < kWays; ++i)
    {
        const RegionCacheEntry& entry = ways[i];
        if (start >= entry.start && reqEnd <= entry.end)
            return entry.valid;
    }

    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<const void*>(start), &info, sizeof(info)) != sizeof(info))
        return false;
    const uintptr_t regStart = reinterpret_cast<uintptr_t>(info.BaseAddress);
    const uintptr_t regEnd = regStart + info.RegionSize;
    const bool ok = info.State == MEM_COMMIT && !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && reqEnd <= regEnd;
    ways[setVictim[set]++ & (kWays - 1u)] = {regStart, regEnd, ok};
    return ok;
}
} // namespace

template <typename T> __forceinline static bool IsPtrValid(T value)
{
    return IsReadableRangeCached(reinterpret_cast<uintptr_t>(reinterpret_cast<const void*>(value)), sizeof(T));
}

// Connection nodes are always heap allocations. Pointers into image/mapped
// regions are static sentinels or unrelated data, never a list node.
// Page-granular memo of the VirtualQuery verdict: calibration scans probe
// thousands of candidate pointers, and an uncached query per probe is what
// made the first getconnections() on a class take ~300ms.
static bool is_heap_address(uintptr_t address)
{
    constexpr uint32_t kPageSets = 1024;
    static thread_local uintptr_t pageTags[kPageSets]{};
    static thread_local bool pageHeap[kPageSets]{};
    const uintptr_t page = address >> 12;
    const uint32_t slot = static_cast<uint32_t>(page) & (kPageSets - 1u);
    if (pageTags[slot] == page)
        return pageHeap[slot];

    MEMORY_BASIC_INFORMATION info{};
    const bool ok = VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) &&
                    info.State == MEM_COMMIT && info.Type == MEM_PRIVATE &&
                    !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD));
    pageTags[slot] = page;
    pageHeap[slot] = ok;
    return ok;
}

inline bool signal_safe_read(const void* address, void* output, size_t size)
{
    if (!address || !output || !size)
        return false;
    if (!IsReadableRangeCached(reinterpret_cast<uintptr_t>(address), size))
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

inline bool signal_safe_write(void* address, const void* value, size_t size)
{
    MEMORY_BASIC_INFORMATION info{};
    if (!address || !value || !VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT ||
        (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    __try
    {
        memcpy(address, value, size);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

namespace ConnOffsets
{
namespace Connection = Offsets::signal_offsets::connection;
namespace SlotWrapper = Offsets::signal_offsets::slot_wrapper;

constexpr uintptr_t weak_object_ref_legacy = 0x48;
} // namespace ConnOffsets

static lua_State* get_connection_thread(std::uintptr_t weak_obj);
static bool lua_thread_looks_alive(lua_State* thread);

static bool weak_obj_has_ref(std::uintptr_t weak_obj)
{
    if (!weak_obj || !IsPtrValid(weak_obj))
        return false;
    std::int32_t fnCand = 0;
    std::int32_t thCand = 0;
    const bool readA = signal_safe_read(
        reinterpret_cast<void*>(weak_obj + ConnOffsets::SlotWrapper::function_id_fallback), &fnCand, sizeof(fnCand));
    const bool readB = signal_safe_read(reinterpret_cast<void*>(weak_obj + ConnOffsets::SlotWrapper::function_id),
                                        &thCand, sizeof(thCand));
    return (readA && fnCand > 0 && fnCand < 0x1000000) || (readB && thCand > 0 && thCand < 0x1000000);
}

static bool weak_obj_has_lua_func(std::uintptr_t weak_obj, lua_State* fallbackState = nullptr)
{
    if (!weak_obj || !IsPtrValid(weak_obj))
        return false;
    lua_State* thread = get_connection_thread(weak_obj);
    lua_State* refState = nullptr;
    if (thread && lua_thread_looks_alive(thread))
        refState = thread;
    else if (fallbackState && lua_thread_looks_alive(fallbackState))
        refState = fallbackState;
    if (!refState)
        return false;

    for (const uintptr_t off : {ConnOffsets::SlotWrapper::function_id_fallback, ConnOffsets::SlotWrapper::function_id})
    {
        std::int32_t cand = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(weak_obj + off), &cand, sizeof(cand)) || cand <= 0 ||
            cand >= 0x1000000)
            continue;
        lua_getref(refState, cand);
        const bool isFn = lua_isfunction(refState, -1);
        lua_pop(refState, 1);
        if (isFn)
            return true;
    }
    return false;
}

static int weak_obj_score(std::uintptr_t ptr, lua_State* fallbackState = nullptr)
{
    if (!ptr || !IsPtrValid(ptr))
        return 0;
    const bool hasThread = get_connection_thread(ptr) != nullptr;
    const bool hasLuaFn = weak_obj_has_lua_func(ptr, fallbackState);
    const bool hasRef = hasLuaFn || weak_obj_has_ref(ptr);
    if (hasThread && hasLuaFn)
        return 6;
    if (hasLuaFn)
        return 5;
    if (hasThread && hasRef)
        return 4;
    if (hasThread)
        return 3;
    if (hasRef)
        return 2;
    return 1;
}

static std::uintptr_t read_weak_object_field(std::uintptr_t slot_wrapper, lua_State* fallbackState = nullptr,
                                             std::uintptr_t* srcOut = nullptr)
{
    if (srcOut)
        *srcOut = 0;
    if (!slot_wrapper || !IsPtrValid(slot_wrapper))
        return 0;

    std::uintptr_t bestPtr = 0;
    std::uintptr_t bestSrc = 0;
    int bestScore = 0;
    auto consider = [&](std::uintptr_t ptr, std::uintptr_t fieldAddr) -> bool
    {
        const int score = weak_obj_score(ptr, fallbackState);
        if (score > bestScore)
        {
            bestScore = score;
            bestPtr = ptr;
            bestSrc = fieldAddr;
            if (bestScore == 6)
                return true;
        }
        return false;
    };

    for (const uintptr_t candidate :
         {ConnOffsets::SlotWrapper::weak_object_ref, ConnOffsets::SlotWrapper::weak_object_ref_fallback,
          ConnOffsets::SlotWrapper::weak_object_ref_legacy, ConnOffsets::weak_object_ref_legacy, uintptr_t{0x60},
          uintptr_t{0x28}, uintptr_t{0x38}, uintptr_t{0x80}, uintptr_t{0x88}})
    {
        const uintptr_t fieldAddr = slot_wrapper + candidate;
        std::uintptr_t ptr = 0;
        if (signal_safe_read(reinterpret_cast<void*>(fieldAddr), &ptr, sizeof(ptr)) && ptr && IsPtrValid(ptr))
        {
            if (consider(ptr, fieldAddr))
            {
                if (srcOut)
                    *srcOut = bestSrc;
                return bestPtr;
            }
        }
    }

    if (bestScore < 5)
    {
        for (uintptr_t off = 0x08; off <= 0xC0; off += 0x08)
        {
            const uintptr_t fieldAddr = slot_wrapper + off;
            std::uintptr_t ptr = 0;
            if (signal_safe_read(reinterpret_cast<void*>(fieldAddr), &ptr, sizeof(ptr)) && ptr && IsPtrValid(ptr))
            {
                if (consider(ptr, fieldAddr))
                {
                    if (srcOut)
                        *srcOut = bestSrc;
                    return bestPtr;
                }
            }
        }
    }

    if (srcOut)
        *srcOut = bestSrc;
    return bestPtr;
}

struct connection_struct
{
    std::uintptr_t connection;
    std::uintptr_t oldEnabled;
    bool IsValid;
    bool ForeignState;
    std::uintptr_t weakIdentity;
    std::uintptr_t weakSrc; // address the weakIdentity pointer was read from; re-read as a cheap liveness check
    std::uintptr_t waitIdentity;
    std::uintptr_t slotWrapperIdentity;
    uint64_t generation;
    std::uintptr_t owningInstance; // BindableEvent owner, for native foreign-state dispatch
    std::uintptr_t headSlotAddr;
    bool trackedRefs;
};

static bool connection_proxy_live(connection_struct* con, lua_State* L = nullptr);
static bool connection_has_disconnect_marker(std::uintptr_t connection);
static void refresh_connection_generation();
static std::uintptr_t get_weak_object_ptr(std::uintptr_t signalPtr, lua_State* fallbackState = nullptr,
                                          std::uintptr_t* srcOut = nullptr);
static lua_State* get_wait_thread(std::uintptr_t signalPtr);

struct CachedConnectionTable
{
    int ref;
    uint64_t generation;
    uint64_t lastUse;
    connection_struct* con;
};

constexpr size_t kMaxCachedConnectionsPerState = 512;

namespace Signals
{
std::unordered_map<uintptr_t, std::vector<TrackedConnection>> TrackedConnectionsBySignal;
std::unordered_map<uintptr_t, TrackedConnection> TrackedConnectionsByConn;
std::mutex RenderStepMutex;
std::vector<RenderStepBinding> RenderStepBindings;
std::vector<RenderStepBinding2> RenderStepBindings2;
} // namespace Signals

inline std::unordered_map<global_State*, std::unordered_map<std::uintptr_t, CachedConnectionTable>> g_connection_cache;
inline std::mutex g_connection_cache_mutex;
inline uint64_t g_connection_cache_seq = 0;
inline std::recursive_mutex g_signalMutex;
inline std::unordered_set<std::uintptr_t> g_fired_connections;

// :Disconnect() disabled the connection but left it in the engine's slot list,
// so getconnections kept returning it. Remember the pointer (scoped to the
// current state generation) and skip it everywhere connections are listed.
struct DisabledSlotState
{
    std::uintptr_t weakObj;
    std::uintptr_t slotWrapper;
    lua_State* thread;
    std::int32_t origFuncId;
    std::int32_t noopFuncId;
    std::int32_t backupFuncRef;
    std::uintptr_t funcOff;
    bool hadNativeThread;
};

inline std::unordered_map<std::uintptr_t, DisabledSlotState> g_disabled_slot_funcs;
inline std::unordered_map<std::uintptr_t, std::uintptr_t> g_disabled_enabled_values;
inline std::unordered_map<global_State*, std::pair<uint64_t, std::int32_t>> g_noop_refs;
inline uint64_t g_disconnected_generation = 0;

// Fallback disconnect tracking for connections without a writable Lua function
// slot (notably Signal:Wait connections). Entry is validated against the
// connection's weak object / wait thread so a recycled node is not hidden.
struct ExtraDisconnectedState
{
    std::uintptr_t weakObj;
    lua_State* waitThread;
};
inline std::unordered_map<std::uintptr_t, ExtraDisconnectedState> g_extra_disconnected;

static lua_State* get_wait_thread(std::uintptr_t signalPtr);

static std::uintptr_t get_weak_object_via_chain(std::uintptr_t signalPtr, lua_State* fallbackState = nullptr,
                                                std::uintptr_t* srcOut = nullptr)
{
    if (srcOut)
        *srcOut = 0;
    std::uintptr_t val0 = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(signalPtr + 0x68), &val0, sizeof(val0)))
        return 0;
    if (!val0 || !IsPtrValid(val0))
        return 0;

    std::uintptr_t val1 = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(val0 + 8), &val1, sizeof(val1)))
        return 0;
    if (!val1 || !IsPtrValid(val1))
        return 0;

    return read_weak_object_field(val1, fallbackState, srcOut);
}

static std::uintptr_t get_weak_object_ptr(std::uintptr_t signalPtr, lua_State* fallbackState, std::uintptr_t* srcOut)
{
    if (srcOut)
        *srcOut = 0;
    std::uintptr_t bestPtr = 0;
    std::uintptr_t bestSrc = 0;
    int bestScore = 0;
    auto consider = [&](std::uintptr_t cand, std::uintptr_t fieldAddr) -> bool
    {
        const int score = weak_obj_score(cand, fallbackState);
        if (score > bestScore)
        {
            bestScore = score;
            bestPtr = cand;
            bestSrc = fieldAddr;
        }
        return bestScore == 6;
    };

    std::uintptr_t slot_wrapper = 0;
    const uintptr_t slotField = signalPtr + ConnOffsets::Connection::slot_wrapper;
    if (signal_safe_read(reinterpret_cast<void*>(slotField), &slot_wrapper, sizeof(slot_wrapper)) && slot_wrapper &&
        IsPtrValid(slot_wrapper))
    {
        std::uintptr_t src = 0;
        const auto direct = read_weak_object_field(slot_wrapper, fallbackState, &src);
        if (direct && consider(direct, src))
        {
            if (srcOut)
                *srcOut = bestSrc;
            return bestPtr;
        }
        if (consider(slot_wrapper, slotField))
        {
            if (srcOut)
                *srcOut = bestSrc;
            return bestPtr;
        }
    }

    {
        std::uintptr_t src = 0;
        const auto chained = get_weak_object_via_chain(signalPtr, fallbackState, &src);
        if (chained && consider(chained, src))
        {
            if (srcOut)
                *srcOut = bestSrc;
            return bestPtr;
        }
    }

    for (uintptr_t off = 0x08; off <= 0xC0; off += 0x08)
    {
        const uintptr_t fieldAddr = signalPtr + off;
        std::uintptr_t ptr = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(fieldAddr), &ptr, sizeof(ptr)) || !ptr || !IsPtrValid(ptr))
            continue;
        if (consider(ptr, fieldAddr))
        {
            if (srcOut)
                *srcOut = bestSrc;
            return bestPtr;
        }
        std::uintptr_t src = 0;
        const auto w = read_weak_object_field(ptr, fallbackState, &src);
        if (w && consider(w, src))
        {
            if (srcOut)
                *srcOut = bestSrc;
            return bestPtr;
        }
        std::uintptr_t inner = 0;
        if (signal_safe_read(reinterpret_cast<void*>(ptr + 0x08), &inner, sizeof(inner)) && inner && IsPtrValid(inner))
        {
            const auto w2 = read_weak_object_field(inner, fallbackState, &src);
            if (w2 && consider(w2, src))
            {
                if (srcOut)
                    *srcOut = bestSrc;
                return bestPtr;
            }
        }
    }

    if (srcOut)
        *srcOut = bestSrc;
    return bestPtr;
}

static lua_State* get_connection_thread(std::uintptr_t weak_obj)
{
    for (const uintptr_t off : {ConnOffsets::SlotWrapper::thread, uintptr_t{0x20}, uintptr_t{0x30}, uintptr_t{0x38}})
    {
        lua_State* thread = nullptr;
        if (!signal_safe_read(reinterpret_cast<void*>(weak_obj + off), &thread, sizeof(thread)))
            continue;
        if (!thread || !IsPtrValid(reinterpret_cast<uintptr_t>(thread)))
            continue;

        uint8_t tt = 0;
        global_State* g = nullptr;
        if (signal_safe_read(&thread->tt, &tt, sizeof(tt)) && tt == LUA_TTHREAD &&
            signal_safe_read(&thread->global, &g, sizeof(g)) && g && IsPtrValid(reinterpret_cast<uintptr_t>(g)))
            return thread;
    }

    return nullptr;
}

static int conn_marked_disconnected_stub(lua_State* L)
{
    // Only used as an identity marker in slots we disconnected; the distinct
    // body stops the linker from folding it with conn_noop.
    if (L)
        luaL_error(L, ("connection is disconnected"));
    return 0;
}

static bool lua_thread_looks_alive(lua_State* thread)
{
    if (!thread || !IsPtrValid(thread))
        return false;
    uint8_t tt = 0;
    if (!signal_safe_read(&thread->tt, &tt, sizeof(tt)) || tt != LUA_TTHREAD)
        return false;
    global_State* g = nullptr;
    if (!signal_safe_read(&thread->global, &g, sizeof(g)) || !g || !IsPtrValid(g))
        return false;
    return true;
}

static bool thread_is_executor_state(lua_State* thread)
{
    if (!thread || !lua_thread_looks_alive(thread))
        return false;
    lua_State* owner = Shared::ExploitThread;
    if (!owner || !lua_thread_looks_alive(owner))
        return false;
    global_State* g = nullptr;
    global_State* ownerG = nullptr;
    if (!signal_safe_read(&thread->global, &g, sizeof(g)) || !g ||
        !signal_safe_read(&owner->global, &ownerG, sizeof(ownerG)) || !ownerG)
        return false;
    return g == ownerG;
}

// conn_disconnect() is the only writer of the marker stub, and it records the
// connection in g_extra_disconnected in the same locked section. Checking that
// generation-scoped map replaces a weak-object walk plus six lua_getref probes
// on every Connection property access.
static bool connection_has_disconnect_marker(std::uintptr_t connection)
{
    if (!connection)
        return false;
    std::lock_guard<std::recursive_mutex> lk(g_signalMutex);
    refresh_connection_generation();
    return g_extra_disconnected.find(connection) != g_extra_disconnected.end();
}

static bool looks_like_dead_thread_lua_slot(std::uintptr_t connection, std::uintptr_t weak_obj,
                                            lua_State* fallbackState);

static void mark_connection_disconnected(std::uintptr_t connection, std::uintptr_t targetOff = 0,
                                         lua_State* L = nullptr)
{
    if (!connection || !IsPtrValid(connection))
        return;
    const std::uintptr_t weakObj = get_weak_object_ptr(connection, L);
    if (!weakObj)
        return;
    lua_State* thread = get_connection_thread(weakObj);
    lua_State* refState = nullptr;
    if (thread_is_executor_state(thread))
        refState = thread;
    else if ((!thread || !lua_thread_looks_alive(thread)) && L && lua_thread_looks_alive(L) &&
             looks_like_dead_thread_lua_slot(connection, weakObj, L))
        refState = L;
    if (!refState)
        return;
    if (!targetOff)
    {
        for (const uintptr_t funcOff :
             {ConnOffsets::SlotWrapper::function_id_fallback, ConnOffsets::SlotWrapper::function_id})
        {
            std::int32_t cand = 0;
            if (signal_safe_read(reinterpret_cast<void*>(weakObj + funcOff), &cand, sizeof(cand)) && cand > 0 &&
                cand < 0x1000000)
            {
                lua_getref(refState, cand);
                const bool isFn = lua_isfunction(refState, -1);
                lua_pop(refState, 1);
                if (isFn)
                {
                    targetOff = funcOff;
                    break;
                }
            }
        }
        if (!targetOff)
            targetOff = ConnOffsets::SlotWrapper::function_id_fallback;
    }
    lua_pushcfunction(refState, conn_marked_disconnected_stub, ("Connection.Disconnected"));
    const int marker_ref = lua_ref(refState, -1);
    lua_pop(refState, 1);
    if (marker_ref > 0)
    {
        signal_safe_write(reinterpret_cast<void*>(weakObj + targetOff), &marker_ref, sizeof(marker_ref));
    }
}

static void refresh_connection_generation()
{
    std::lock_guard<std::recursive_mutex> lk(g_signalMutex);
    const uint64_t generation = Shared::StateGeneration.load();
    if (generation != g_disconnected_generation)
    {
        g_disconnected_generation = generation;
        g_disabled_slot_funcs.clear();
        g_disabled_enabled_values.clear();
        g_noop_refs.clear();
        g_extra_disconnected.clear();
    }
}

static bool connection_is_disconnected(std::uintptr_t connection, lua_State* L = nullptr)
{
    std::lock_guard<std::recursive_mutex> lk(g_signalMutex);
    refresh_connection_generation();
    if (!connection || !IsPtrValid(connection))
        return false;
    // Only connections we disconnected are recorded here; a normal connection
    // must not pay get_weak_object_ptr + lua_getref on every enumeration.
    auto it = g_extra_disconnected.find(connection);
    if (it == g_extra_disconnected.end())
        return false;
    const ExtraDisconnectedState state = it->second;
    const bool live = (state.weakObj && get_weak_object_ptr(connection, L) == state.weakObj) ||
                      (state.waitThread && get_wait_thread(connection) == state.waitThread);
    if (!live)
        g_extra_disconnected.erase(it);
    return live;
}

static bool disabled_slot_anchor_matches(std::uintptr_t connection, const DisabledSlotState& state,
                                         lua_State* L = nullptr)
{
    if (get_weak_object_ptr(connection, L) == state.weakObj)
        return true;
    if (!state.slotWrapper)
        return false;
    std::uintptr_t curWrap = 0;
    return signal_safe_read(reinterpret_cast<void*>(connection + ConnOffsets::Connection::slot_wrapper), &curWrap,
                            sizeof(curWrap)) &&
           curWrap == state.slotWrapper;
}

static bool disabled_state_is_live(std::uintptr_t connection, const DisabledSlotState& state, lua_State* L = nullptr)
{
    if (!connection || !IsPtrValid(connection) || !state.weakObj || !IsPtrValid(state.weakObj))
        return false;
    if (!disabled_slot_anchor_matches(connection, state, L))
        return false;
    lua_State* curThread = get_connection_thread(state.weakObj);
    if (curThread && state.thread && lua_thread_looks_alive(curThread) && lua_thread_looks_alive(state.thread))
    {
        global_State* curGlobal = nullptr;
        global_State* stateGlobal = nullptr;
        if (signal_safe_read(&curThread->global, &curGlobal, sizeof(curGlobal)) &&
            signal_safe_read(&state.thread->global, &stateGlobal, sizeof(stateGlobal)) && curGlobal && stateGlobal &&
            curGlobal != stateGlobal)
            return false;
    }
    const std::uintptr_t off = state.funcOff ? state.funcOff : ConnOffsets::SlotWrapper::function_id_fallback;
    std::int32_t function_id = 0;
    signal_safe_read(reinterpret_cast<void*>(state.weakObj + off), &function_id, sizeof(function_id));
    if (function_id == state.noopFuncId)
        return true;
    const std::uintptr_t curWeak = get_weak_object_ptr(connection, L);
    if (curWeak && curWeak != state.weakObj && IsPtrValid(curWeak))
    {
        std::int32_t curFnId = 0;
        if (signal_safe_read(reinterpret_cast<void*>(curWeak + off), &curFnId, sizeof(curFnId)) &&
            curFnId == state.noopFuncId)
            return true;
    }
    return false;
}

static bool find_live_disabled_state(std::uintptr_t connection, DisabledSlotState* out, lua_State* L = nullptr)
{
    std::lock_guard<std::recursive_mutex> lk(g_signalMutex);
    auto it = g_disabled_slot_funcs.find(connection);
    if (it == g_disabled_slot_funcs.end())
        return false;
    if (disabled_state_is_live(connection, it->second, L))
    {
        if (out)
            *out = it->second;
        return true;
    }
    if (L && lua_thread_looks_alive(L) && it->second.backupFuncRef > LUA_REFNIL && it->second.thread &&
        lua_thread_looks_alive(it->second.thread))
    {
        global_State* stateGlobal = nullptr;
        if (signal_safe_read(&it->second.thread->global, &stateGlobal, sizeof(stateGlobal)) &&
            stateGlobal == L->global)
            lua_unref(L, it->second.backupFuncRef);
    }
    // Never lua_unref stale.noopFuncId here: g_noop_refs shares that registry ID
    // across all disabled connections in the same global_State, so freeing it
    // turns active disabled slots into freelist numbers/reused threads.
    g_disabled_slot_funcs.erase(it);
    return false;
}

struct NodeMetaCacheEntry
{
    uint64_t generation = 0;
    bool weakResolved = false;
    std::uintptr_t weakIdentity = 0;
    std::uintptr_t weakSrc = 0;
    std::uintptr_t waitIdentity = 0;
    std::uintptr_t slotWrapperIdentity = 0;
    std::uintptr_t connThread = 0;
    std::uintptr_t threadGlobal = 0;
    bool threadsResolved = false;
    int fnRef = LUA_NOREF;
    global_State* fnGlobal = nullptr;
    std::uintptr_t owningInstance = 0;
    bool ownerResolved = false;
};
inline std::unordered_map<std::uintptr_t, NodeMetaCacheEntry> g_node_fn_cache;
inline std::atomic<int> g_metaHitCount{0};
inline std::atomic<int> g_metaMissCount{0};
inline std::atomic<int> g_fnResolvedCount{0};
inline std::atomic<int> g_fnMissCount{0};
inline std::unordered_map<std::uintptr_t, int> g_slot_function_ref_cache;
inline std::unordered_set<std::uintptr_t> g_slot_sweep_failed;

static bool is_known_function_slot(std::uintptr_t connection)
{
    if (!connection || !IsPtrValid(connection))
        return false;
    uintptr_t vftConn = 0;
    if (signal_safe_read(reinterpret_cast<void*>(connection), &vftConn, sizeof(vftConn)) &&
        (vftConn == ClientOffsets::Signal::FunctionSlotVftable ||
         vftConn == ClientOffsets::Signal::FunctionSlotAlternateVftable))
        return true;

    uintptr_t slotWrapper = 0;
    if (signal_safe_read(reinterpret_cast<void*>(connection + ConnOffsets::Connection::slot_wrapper), &slotWrapper,
                         sizeof(slotWrapper)) &&
        slotWrapper && IsPtrValid(slotWrapper))
    {
        uintptr_t vftWrap = 0;
        if (signal_safe_read(reinterpret_cast<void*>(slotWrapper), &vftWrap, sizeof(vftWrap)) &&
            (vftWrap == ClientOffsets::Signal::FunctionSlotVftable ||
             vftWrap == ClientOffsets::Signal::FunctionSlotAlternateVftable))
            return true;
    }
    return false;
}

static bool is_known_wait_slot(std::uintptr_t connection)
{
    if (!connection || !IsPtrValid(connection))
        return false;
    uintptr_t vftConn = 0;
    if (signal_safe_read(reinterpret_cast<void*>(connection), &vftConn, sizeof(vftConn)) &&
        vftConn == ClientOffsets::Signal::WaitSlotVftable)
        return true;

    uintptr_t slotWrapper = 0;
    if (signal_safe_read(reinterpret_cast<void*>(connection + ConnOffsets::Connection::slot_wrapper), &slotWrapper,
                         sizeof(slotWrapper)) &&
        slotWrapper && IsPtrValid(slotWrapper))
    {
        uintptr_t vftWrap = 0;
        if (signal_safe_read(reinterpret_cast<void*>(slotWrapper), &vftWrap, sizeof(vftWrap)) &&
            vftWrap == ClientOffsets::Signal::WaitSlotVftable)
            return true;
    }
    return false;
}

static bool looks_like_dead_thread_lua_slot(std::uintptr_t connection, std::uintptr_t weak_obj,
                                            lua_State* fallbackState)
{
    if (!weak_obj || !IsPtrValid(weak_obj) || !fallbackState || !lua_thread_looks_alive(fallbackState))
        return false;
    if (connection && is_known_wait_slot(connection))
        return false;
    if (connection && is_known_function_slot(connection))
        return true;

    std::uintptr_t threadField = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(weak_obj + ConnOffsets::SlotWrapper::thread), &threadField,
                          sizeof(threadField)))
        return false;
    if (threadField != 0 && threadField < 0x10000)
        return false;

    std::int32_t refA = 0;
    std::int32_t refB = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(weak_obj + ConnOffsets::SlotWrapper::function_id), &refA,
                          sizeof(refA)) ||
        !signal_safe_read(reinterpret_cast<void*>(weak_obj + ConnOffsets::SlotWrapper::function_id_fallback), &refB,
                          sizeof(refB)))
        return false;
    if (refA < 0 || refA >= 0x1000000 || refB < 0 || refB >= 0x1000000 || (refA == 0 && refB == 0))
        return false;

    auto matches_pair = [&](std::int32_t fnRef, std::int32_t thRef) -> bool
    {
        if (fnRef <= 0)
            return false;
        lua_getref(fallbackState, fnRef);
        const int fnType = lua_type(fallbackState, -1);
        lua_pop(fallbackState, 1);
        if (fnType != LUA_TFUNCTION)
            return false;
        if (thRef == 0)
            return true;
        lua_getref(fallbackState, thRef);
        const int thType = lua_type(fallbackState, -1);
        lua_pop(fallbackState, 1);
        return thType == LUA_TNIL || thType == LUA_TTHREAD;
    };

    return matches_pair(refB, refA) || matches_pair(refA, refB);
}

static Closure* get_connection_function(std::uintptr_t weak_obj, lua_State* fallbackState = nullptr,
                                        std::uintptr_t connectionPtr = 0)
{
    std::lock_guard<std::recursive_mutex> lk(g_signalMutex);
    lua_State* nativeThread = get_connection_thread(weak_obj);
    const bool nativeAlive = nativeThread && lua_thread_looks_alive(nativeThread);
    lua_State* refState = nativeAlive ? nativeThread : nullptr;
    if (!refState)
    {
        if (!fallbackState || !lua_thread_looks_alive(fallbackState))
            return nullptr;
        if (!looks_like_dead_thread_lua_slot(connectionPtr, weak_obj, fallbackState))
            return nullptr;
        refState = fallbackState;
    }

    auto try_get_closure = [&](int ref) -> Closure*
    {
        if (ref <= 0 || ref >= 0x1000000)
            return nullptr;
        lua_getref(refState, ref);
        if (lua_isfunction(refState, -1))
        {
            auto cl = clvalue(luaA_toobject(refState, -1));
            lua_pop(refState, 1);
            return cl;
        }
        lua_pop(refState, 1);
        return nullptr;
    };

    std::int32_t function_id = 0;
    for (const auto& kv : g_disabled_slot_funcs)
    {
        if (((connectionPtr && kv.first == connectionPtr) || kv.second.weakObj == weak_obj) && kv.second.origFuncId > 0)
        {
            if (disabled_state_is_live(kv.first, kv.second, fallbackState))
            {
                function_id = kv.second.origFuncId;
                break;
            }
        }
    }
    if (function_id > 0)
    {
        if (auto cl = try_get_closure(function_id))
            return cl;
    }
    if (function_id <= 0)
    {
        for (const uintptr_t off : {ConnOffsets::SlotWrapper::function_id_fallback, ConnOffsets::SlotWrapper::function_id})
        {
            std::int32_t cand = 0;
            if (signal_safe_read(reinterpret_cast<void*>(weak_obj + off), &cand, sizeof(cand)) && cand > 0 &&
                cand < 0x1000000)
            {
                if (auto cl = try_get_closure(cand))
                    return cl;
            }
        }
    }

    return nullptr;
}

static connection_struct* get_con_from_table(lua_State* L, int idx)
{
    lua_rawgetfield(L, idx, ("Object"));
    if (!lua_islightuserdata(L, -1))
    {
        lua_pop(L, 1);
        return nullptr;
    }
    auto* con = reinterpret_cast<connection_struct*>(lua_tolightuserdata(L, -1));
    lua_pop(L, 1);
    return con;
}

static bool connection_once_state(uintptr_t connection, bool retire);

static bool con_enabled(connection_struct* con, lua_State* L = nullptr)
{
    if (!connection_proxy_live(con, L))
    {
        LOGF("Signals", "con_enabled false: proxy_live conn=0x%llx",
             con ? static_cast<unsigned long long>(con->connection) : 0ULL);
        return false;
    }
    if (connection_is_disconnected(con->connection, L))
    {
        LOGF("Signals", "con_enabled false: disconnected conn=0x%llx",
             static_cast<unsigned long long>(con->connection));
        return false;
    }
    if (connection_once_state(con->connection, false))
    {
        LOGF("Signals", "con_enabled false: once conn=0x%llx", static_cast<unsigned long long>(con->connection));
        return false;
    }
    if (find_live_disabled_state(con->connection, nullptr, L))
    {
        LOGF("Signals", "con_enabled false: disabled_slot conn=0x%llx",
             static_cast<unsigned long long>(con->connection));
        return false;
    }
    std::uintptr_t val = 0;
    signal_safe_read(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::enabled), &val, sizeof(val));
    if (val == 0)
    {
        LOGF("Signals", "con_enabled false: enabled=0 conn=0x%llx", static_cast<unsigned long long>(con->connection));
    }
    return val > 0;
}

static void set_enabled(connection_struct* con, uintptr_t value, lua_State* L = nullptr)
{
    if (!connection_proxy_live(con, L))
        return;
    signal_safe_write(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::enabled), &value,
                      sizeof(value));
}

static int conn_noop(lua_State* L)
{
    return 0;
}

static bool connection_once_state(uintptr_t connection, bool retire = false)
{
    uintptr_t slot = 0;
    uint8_t once = 0, fired = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(connection + ConnOffsets::Connection::slot_wrapper), &slot,
                          sizeof(slot)) ||
        !slot ||
        !signal_safe_read(reinterpret_cast<void*>(slot + ClientOffsets::Signal::SignalSlot::isOnce), &once,
                          sizeof(once)) ||
        once != 1)
        return false;
    if (retire)
    {
        fired = 1;
        signal_safe_write(reinterpret_cast<void*>(slot + ClientOffsets::Signal::SignalSlot::onceFired), &fired,
                          sizeof(fired));
    }
    else
    {
        signal_safe_read(reinterpret_cast<void*>(slot + ClientOffsets::Signal::SignalSlot::onceFired), &fired,
                         sizeof(fired));
    }
    return fired == 1;
}

static void spawn_signal_callback(lua_State* L, int callbackIndex, int argumentStart, int argumentCount)
{
    callbackIndex = lua_absindex(L, callbackIndex);
    lua_getglobal(L, "task");
    lua_getfield(L, -1, "spawn");
    lua_remove(L, -2);
    lua_pushvalue(L, callbackIndex);
    for (int i = 0; i < argumentCount; ++i)
        lua_pushvalue(L, argumentStart + i);
    // Roblox resumes its encoded bytecode and owns the callback's yields.
    lua_call(L, argumentCount + 1, 0);
}

static lua_State* get_wait_thread(std::uintptr_t signalPtr);

namespace Signals
{
static bool is_foreign_state(lua_State* source, lua_State* target);
static bool read_instance_class_name(uintptr_t instance, char* out, size_t outSize);
} // namespace Signals

static uintptr_t owning_bindable_from_signal_object(uintptr_t signalObject)
{
    if (!signalObject || !IsPtrValid(signalObject))
        return 0;
    uintptr_t owner = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(signalObject + ClientOffsets::RemoteEvent::OwningInstance), &owner,
                          sizeof(owner)) ||
        !owner || !IsPtrValid(owner))
        return 0;
    char className[128]{};
    if (!Signals::read_instance_class_name(owner, className, sizeof(className)) ||
        strcmp(className, "BindableEvent") != 0)
        return 0;
    return owner;
}

static uintptr_t get_owning_bindable_instance(lua_State* L, int signalIndex)
{
    if (!L || !lua_isuserdata(L, signalIndex))
        return 0;
    void* ud = lua_touserdata(L, signalIndex);
    const size_t len = lua_objlen(L, signalIndex);
    if (!ud || len < sizeof(uintptr_t))
        return 0;

    uintptr_t signalObject = 0;
    if (signal_safe_read(ud, &signalObject, sizeof(signalObject)))
    {
        if (const uintptr_t owner = owning_bindable_from_signal_object(signalObject))
            return owner;
    }
    if (len >= 24 && signal_safe_read(reinterpret_cast<char*>(ud) + 16, &signalObject, sizeof(signalObject)))
        return owning_bindable_from_signal_object(signalObject);
    return 0;
}

struct InstanceSharedPtrSlot
{
    void* raw;
    void* control;
};

static bool try_native_fire_owning_instance(lua_State* L, uintptr_t owningInstance, int firstArg, int argCount,
                                            bool deferred)
{
    if (!L || !owningInstance || argCount < 0)
        return false;

    char className[128]{};
    if (!Signals::read_instance_class_name(owningInstance, className, sizeof(className)) ||
        strcmp(className, "BindableEvent") != 0)
        return false;

    const int top = lua_gettop(L);
    // InstanceBridge::Push takes a shared_ptr slot: raw pointer plus control block.
    // A null control block is supported and creates a non-owning wrapper; the
    // owning instance stays alive through the signal/connection for this call.
    InstanceSharedPtrSlot owningSlot{reinterpret_cast<void*>(owningInstance), nullptr};

    if (deferred)
    {
        lua_getglobal(L, ("task"));
        lua_getfield(L, -1, ("defer"));
        lua_remove(L, -2); // task.defer

        Roblox::PushInstance(L, &owningSlot);
        if (!lua_isuserdata(L, -1))
        {
            lua_settop(L, top);
            return false;
        }
        lua_getfield(L, -1, ("Fire")); // ud, Fire
        if (!lua_isfunction(L, -1))
        {
            lua_settop(L, top);
            return false;
        }
        lua_pushvalue(L, -2); // ud, Fire, self
        for (int i = 0; i < argCount; ++i)
            lua_pushvalue(L, firstArg + i);
        // Drop the extra instance userdata below Fire: defer, Fire, self, args...
        lua_remove(L, top + 2);
        lua_call(L, argCount + 2, 0);
    }
    else
    {
        Roblox::PushInstance(L, &owningSlot);
        if (!lua_isuserdata(L, -1))
        {
            lua_settop(L, top);
            return false;
        }
        lua_getfield(L, -1, ("Fire"));
        if (!lua_isfunction(L, -1))
        {
            lua_settop(L, top);
            return false;
        }
        lua_pushvalue(L, -2); // self
        for (int i = 0; i < argCount; ++i)
            lua_pushvalue(L, firstArg + i);

        const int status = lua_pcall(L, argCount + 1, 0, 0);
        if (status != LUA_OK)
        {
            const char* error = lua_tostring(L, -1);
            LOGF("Signals", "BindableEvent:Fire failed: %s", error ? error : "unknown error");
        }
    }

    lua_settop(L, top);
    return true;
}

static bool proxy_native_fire_foreign(lua_State* L, connection_struct* con, int firstArg, int argCount, bool deferred)
{
    if (!con || !con->owningInstance)
        return false;
    if (!try_native_fire_owning_instance(L, con->owningInstance, firstArg, argCount, deferred))
        return false;
    g_fired_connections.insert(con->connection);
    return true;
}

static void copy_signal_value_cross_vm(lua_State* src, lua_State* dst, int idx, int depth,
                                       std::unordered_map<const void*, int>& copiedTables,
                                       std::vector<int>& copiedTableRefs)
{
    if (depth > 16 || !lua_checkstack(dst, 6))
    {
        lua_pushnil(dst);
        return;
    }

    const int absIdx = lua_absindex(src, idx);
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
            copy_signal_value_cross_vm(src, dst, -2, depth + 1, copiedTables, copiedTableRefs);
            copy_signal_value_cross_vm(src, dst, -1, depth + 1, copiedTables, copiedTableRefs);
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
}

static bool dispatch_foreign_connection(lua_State* sourceL, connection_struct* con, lua_State* targetThread,
                                        int firstArg, int argCount, bool deferred)
{
    DbgScopeTimer dbgTimer(&g_dbgDispatchUs, &g_dbgDispatchCalls);
    if (argCount > 0)
        g_dbgDispatchArgs.fetch_add(static_cast<uint64_t>(argCount), std::memory_order_relaxed);
    if (!sourceL || !con || !con->connection || !targetThread || argCount < 0)
        return false;

    global_State* foreignGlobal = nullptr;
    lua_State* foreignMain = nullptr;
    if (!lua_thread_looks_alive(targetThread) ||
        !signal_safe_read(&targetThread->global, &foreignGlobal, sizeof(foreignGlobal)) || !foreignGlobal ||
        !IsPtrValid(foreignGlobal) ||
        !signal_safe_read(&foreignGlobal->mainthread, &foreignMain, sizeof(foreignMain)) || !foreignMain ||
        !lua_thread_looks_alive(foreignMain))
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);

    global_State* foreignMainGlobal = nullptr;
    if (!signal_safe_read(&foreignMain->global, &foreignMainGlobal, sizeof(foreignMainGlobal)) ||
        foreignMainGlobal != foreignGlobal)
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);

    const std::uintptr_t weak_ref = get_weak_object_ptr(con->connection, foreignMain);
    std::int32_t targetFuncId = 0;
    lua_State* waitThread = nullptr;

    if (weak_ref)
    {
        DisabledSlotState disabledState{};
        if (find_live_disabled_state(con->connection, &disabledState, foreignMain) && disabledState.origFuncId > 0 &&
            disabledState.origFuncId < 0x1000000)
        {
            lua_getref(foreignMain, disabledState.origFuncId);
            const bool isFn = lua_isfunction(foreignMain, -1);
            lua_pop(foreignMain, 1);
            if (isFn)
                targetFuncId = disabledState.origFuncId;
        }
        if (targetFuncId <= 0)
        {
            for (const uintptr_t off :
                 {ConnOffsets::SlotWrapper::function_id_fallback, ConnOffsets::SlotWrapper::function_id})
            {
                std::int32_t cand = 0;
                if (signal_safe_read(reinterpret_cast<void*>(weak_ref + off), &cand, sizeof(cand)) && cand > 0 &&
                    cand < 0x1000000)
                {
                    lua_getref(foreignMain, cand);
                    const bool isFn = lua_isfunction(foreignMain, -1);
                    lua_pop(foreignMain, 1);
                    if (isFn)
                    {
                        targetFuncId = cand;
                        break;
                    }
                }
            }
        }
    }

    if (targetFuncId <= 0)
    {
        lua_State* candidateWait = get_wait_thread(con->connection);
        global_State* waitGlobal = nullptr;
        if (candidateWait && lua_thread_looks_alive(candidateWait) &&
            signal_safe_read(&candidateWait->global, &waitGlobal, sizeof(waitGlobal)) && waitGlobal == foreignGlobal &&
            lua_status(candidateWait) == LUA_YIELD)
        {
            waitThread = candidateWait;
        }
    }

    if (targetFuncId <= 0 && !waitThread)
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);

    if (waitThread)
    {
        refresh_connection_generation();
        std::uintptr_t zeroEnabled = 0;
        signal_safe_write(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::enabled), &zeroEnabled,
                          sizeof(zeroEnabled));
        con->IsValid = false;
    }
    else if (!deferred && connection_once_state(con->connection, true))
    {
        set_enabled(con, 0, sourceL);
        con->IsValid = false;
    }

    const int savedTop = lua_gettop(foreignMain);
    lua_State* co = lua_newthread(foreignMain);
    if (!co)
    {
        lua_settop(foreignMain, savedTop);
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);
    }

    if (!lua_checkstack(co, argCount + 8))
    {
        lua_settop(foreignMain, savedTop);
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);
    }

    lua_getglobal(co, ("task"));
    if (!lua_istable(co, -1))
    {
        lua_settop(foreignMain, savedTop);
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);
    }
    lua_getfield(co, -1, deferred ? ("defer") : ("spawn"));
    lua_remove(co, -2);
    if (!lua_isfunction(co, -1))
    {
        lua_settop(foreignMain, savedTop);
        return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);
    }

    if (targetFuncId > 0)
    {
        lua_getref(co, targetFuncId);
        if (!lua_isfunction(co, -1))
        {
            lua_settop(foreignMain, savedTop);
            return proxy_native_fire_foreign(sourceL, con, firstArg, argCount, deferred);
        }
    }
    else
    {
        luaC_threadbarrier(co);
        setthvalue(co, co->top, waitThread);
        incr_top(co);
    }

    const uint64_t dbgCopyStart = gcv2NowUs();
    std::unordered_map<const void*, int> copiedTables;
    std::vector<int> copiedTableRefs;
    for (int i = 0; i < argCount; ++i)
        copy_signal_value_cross_vm(sourceL, co, firstArg + i, 0, copiedTables, copiedTableRefs);
    for (int ref : copiedTableRefs)
        lua_unref(co, ref);
    g_dbgDispatchCopyUs.fetch_add(gcv2NowUs() - dbgCopyStart, std::memory_order_relaxed);
    g_dbgDispatchTables.fetch_add(copiedTables.size(), std::memory_order_relaxed);

    const int status = lua_pcall(co, argCount + 1, 0, 0);
    if (status != LUA_OK)
    {
        g_dbgDispatchFail.fetch_add(1, std::memory_order_relaxed);
        const char* err = lua_tostring(co, -1);
        LOGF("Signals", "dispatch_foreign_connection failed deferred=%d err=%s", deferred ? 1 : 0,
             err ? err : "unknown");
    }
    lua_settop(foreignMain, savedTop);
    if (status == LUA_OK)
        g_fired_connections.insert(con->connection);
    return status == LUA_OK;
}

static bool try_resume_waiting_connection(lua_State* L, connection_struct* con, bool deferred)
{
    if (!connection_proxy_live(con, L))
        return false;
    lua_State* waiting = get_wait_thread(con->connection);
    if (!waiting || waiting == L || lua_status(waiting) != LUA_YIELD || waiting->global != L->global)
        return false;

    const int argc = lua_gettop(L) - 1; // arguments after the connection table
    refresh_connection_generation();
    std::uintptr_t zeroEnabled = 0;
    signal_safe_write(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::enabled), &zeroEnabled,
                      sizeof(zeroEnabled));
    con->IsValid = false;

    if (deferred)
    {
        // task.defer(thread, args...) resumes the parked Wait thread on the
        // next resumption cycle, after the caller yields.
        lua_getglobal(L, ("task"));
        lua_getfield(L, -1, ("defer"));
        lua_remove(L, -2);
        setthvalue(L, L->top, waiting);
        incr_top(L);
        for (int i = 0; i < argc; ++i)
            lua_pushvalue(L, 2 + i);
        lua_call(L, argc + 1, 0);
    }
    else
    {
        // Fire resumes the waiting thread before returning.
        setthvalue(L, L->top, waiting);
        incr_top(L);
        spawn_signal_callback(L, -1, 2, argc);
        lua_pop(L, 1);
        g_fired_connections.insert(con->connection);
    }
    return true;
}

static int conn_fire(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con, L))
        return 0;

    const auto weak_ref = get_weak_object_ptr(con->connection, L);
    Closure* function = nullptr;
    if (weak_ref)
    {
        lua_State* thread = get_connection_thread(weak_ref);
        if (thread && Signals::is_foreign_state(L, thread))
        {
            dispatch_foreign_connection(L, con, thread, 2, lua_gettop(L) - 1, false);
            return 0;
        }
        function = get_connection_function(weak_ref, L, con->connection);
    }

    if (!(function && function->tt == LUA_TFUNCTION))
    {
        if (lua_State* waiting = get_wait_thread(con->connection); waiting && Signals::is_foreign_state(L, waiting))
        {
            dispatch_foreign_connection(L, con, waiting, 2, lua_gettop(L) - 1, false);
            return 0;
        }
        if (try_resume_waiting_connection(L, con, false))
            return 0;
    }

    if (function && function->tt == LUA_TFUNCTION)
    {
        const int argc = lua_gettop(L) - 1;
        if (connection_once_state(con->connection, true))
        {
            set_enabled(con, 0, L);
            con->IsValid = false;
        }
        setclvalue(L, L->top, function);
        incr_top(L);
        spawn_signal_callback(L, -1, 2, argc);
        g_fired_connections.insert(con->connection);
        return 0;
    }

    int ref = LUA_NOREF;
    lua_rawgetfield(L, 1, ("_TFR"));
    if (lua_isnumber(L, -1))
    {
        ref = (int)lua_tonumber(L, -1);
    }
    lua_pop(L, 1);

    if (ref == LUA_NOREF && con && con->connection)
    {
        auto found = Signals::TrackedConnectionsByConn.find(con->connection);
        if (found != Signals::TrackedConnectionsByConn.end() && found->second.OwnerGlobal == L->global)
        {
            ref = found->second.FunctionRef;
        }
    }

    if (ref != LUA_NOREF)
    {
        lua_remove(L, 1);
        const int argc = lua_gettop(L);
        lua_getref(L, ref);
        if (lua_isfunction(L, -1))
        {
            lua_State* co = lua_newthread(L);
            lua_pushvalue(L, -2);
            lua_xmove(L, co, 1);
            lua_pop(L, 1);
            for (int i = 1; i <= argc; ++i)
            {
                lua_pushvalue(L, i);
                lua_xmove(L, co, 1);
            }
            lua_resume(co, L, argc);
            lua_settop(L, 0);
            g_fired_connections.insert(con->connection);
            return 0;
        }
        lua_pop(L, 1);
    }
    return 0;
}

static int conn_defer(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con, L))
        return 0;

    const auto weak_ref = get_weak_object_ptr(con->connection, L);
    Closure* function = nullptr;
    if (weak_ref)
    {
        if (lua_State* thread = get_connection_thread(weak_ref); thread && Signals::is_foreign_state(L, thread))
        {
            dispatch_foreign_connection(L, con, thread, 2, lua_gettop(L) - 1, true);
            return 0;
        }
        function = get_connection_function(weak_ref, L, con->connection);
    }

    if (function && function->tt == LUA_TFUNCTION)
    {
        lua_remove(L, 1);
        const int argc = lua_gettop(L);
        lua_rawcheckstack(L, argc + 6);

        lua_getglobal(L, ("task"));
        lua_getfield(L, -1, ("defer"));
        lua_remove(L, -2);

        luaC_threadbarrier(L);
        setclvalue(L, L->top, function);
        incr_top(L);

        for (int i = 1; i <= argc; ++i)
            lua_pushvalue(L, i);

        lua_call(L, argc + 1, 1);
        return 1;
    }

    if (lua_State* waiting = get_wait_thread(con->connection); waiting && Signals::is_foreign_state(L, waiting))
    {
        dispatch_foreign_connection(L, con, waiting, 2, lua_gettop(L) - 1, true);
        return 0;
    }
    if (try_resume_waiting_connection(L, con, true))
        return 0;

    auto defer_fn_at = [&](int fnIdx)
    {
        fnIdx = lua_absindex(L, fnIdx);
        const int argc = lua_gettop(L) - 2; // exclude self (1) and fn (top)
        lua_rawcheckstack(L, argc + 6);
        lua_getglobal(L, ("task"));
        lua_getfield(L, -1, ("defer"));
        lua_remove(L, -2);
        lua_pushvalue(L, fnIdx);
        for (int i = 2; i <= argc + 1; ++i)
            lua_pushvalue(L, i);
        lua_call(L, argc + 1, 1);
    };

    lua_rawgetfield(L, 1, ("_FN"));
    if (lua_isfunction(L, -1))
    {
        defer_fn_at(-1);
        lua_remove(L, -2);
        return 1;
    }
    lua_pop(L, 1);

    int ref = LUA_NOREF;
    lua_rawgetfield(L, 1, ("_TFR"));
    if (lua_isnumber(L, -1))
        ref = (int)lua_tonumber(L, -1);
    lua_pop(L, 1);

    if (ref == LUA_NOREF && con && con->connection)
    {
        auto found = Signals::TrackedConnectionsByConn.find(con->connection);
        if (found != Signals::TrackedConnectionsByConn.end() && found->second.OwnerGlobal == L->global)
            ref = found->second.FunctionRef;
    }

    if (ref != LUA_NOREF)
    {
        lua_getref(L, ref);
        if (lua_isfunction(L, -1))
        {
            defer_fn_at(-1);
            lua_remove(L, -2);
            return 1;
        }
        lua_pop(L, 1);
    }
    return 0;
}

static std::int32_t get_or_create_noop_ref(lua_State* thread)
{
    const uint64_t gen = Shared::StateGeneration.load();
    global_State* g = thread ? thread->global : nullptr;
    if (!g)
        return 0;
    auto it = g_noop_refs.find(g);
    if (it != g_noop_refs.end() && it->second.first == gen && it->second.second > 0)
    {
        lua_getref(thread, it->second.second);
        Closure* cl = lua_isfunction(thread, -1) ? clvalue(luaA_toobject(thread, -1)) : nullptr;
        const bool ok = cl && cl->isC && cl->c.f == conn_noop;
        lua_pop(thread, 1);
        if (ok)
            return it->second.second;
    }
    lua_pushcfunction(thread, conn_noop, ("Connection.DisabledNoop"));
    const std::int32_t ref = lua_ref(thread, -1);
    lua_pop(thread, 1);
    if (ref > 0)
        g_noop_refs[g] = {gen, ref};
    return ref;
}

static int conn_disable(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con, L))
    {
        LOGF("Signals", "conn_disable aborted: proxy not live conn=0x%llx",
             con ? static_cast<unsigned long long>(con->connection) : 0ULL);
        return 0;
    }

    connection_is_disconnected(0, L);
    if (find_live_disabled_state(con->connection, nullptr, L))
        return 0;

    if (is_known_wait_slot(con->connection))
    {
        // Wait slots have no callback ref to swap: the engine resumes the
        // waiting thread stored in the slot. Clearing the enabled flag
        // makes the engine skip the slot on fire while keeping its
        // thread suspended, which is Disable semantics for Signal:Wait().
        std::uintptr_t curEnabled = 0;
        if (signal_safe_read(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::enabled),
                             &curEnabled, sizeof(curEnabled)) &&
            curEnabled != 0)
            g_disabled_enabled_values[con->connection] = curEnabled;
        set_enabled(con, 0, L);
        return 0;
    }

    auto try_swap_weak = [&](std::uintptr_t candWeak) -> bool
    {
        if (!candWeak || !IsPtrValid(candWeak))
            return false;
        lua_State* thread = get_connection_thread(candWeak);
        const bool hadNativeThread = thread && lua_thread_looks_alive(thread);
        lua_State* refState = hadNativeThread ? thread : L;
        if (!refState || !lua_thread_looks_alive(refState))
            return false;
        if (!hadNativeThread && !looks_like_dead_thread_lua_slot(con->connection, candWeak, L))
            return false;
        const std::int32_t noopFuncId = get_or_create_noop_ref(refState);
        if (noopFuncId <= 0)
            return false;
        for (const uintptr_t funcOff :
             {ConnOffsets::SlotWrapper::function_id_fallback, ConnOffsets::SlotWrapper::function_id})
        {
            std::int32_t origFuncId = 0;
            if (signal_safe_read(reinterpret_cast<void*>(candWeak + funcOff), &origFuncId, sizeof(origFuncId)) &&
                origFuncId > 0 && origFuncId < 0x1000000 && origFuncId != noopFuncId)
            {
                lua_getref(refState, origFuncId);
                const bool isFn = lua_isfunction(refState, -1);
                if (isFn &&
                    signal_safe_write(reinterpret_cast<void*>(candWeak + funcOff), &noopFuncId, sizeof(noopFuncId)))
                {
                    const std::int32_t backupRef = lua_ref(refState, -1);
                    lua_pop(refState, 1);
                    std::uintptr_t slotWrapper = 0;
                    signal_safe_read(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::slot_wrapper),
                                     &slotWrapper, sizeof(slotWrapper));
                    con->weakIdentity = candWeak;
                    if (slotWrapper)
                        con->slotWrapperIdentity = slotWrapper;
                    g_disabled_slot_funcs[con->connection] = DisabledSlotState{
                        candWeak, slotWrapper, refState, origFuncId, noopFuncId, backupRef, funcOff, hadNativeThread};
                    return true;
                }
                lua_pop(refState, 1);
            }
        }
        return false;
    };

    const auto weak_obj = get_weak_object_ptr(con->connection, L);
    if (try_swap_weak(weak_obj))
        return 0;
    if (con->weakIdentity && con->weakIdentity != weak_obj && try_swap_weak(con->weakIdentity))
        return 0;

    // Fallback for :Wait() or C/engine connections without a Lua callback ref.
    lua_State* thread = weak_obj ? get_connection_thread(weak_obj) : nullptr;
    const bool hadNativeThread = thread && lua_thread_looks_alive(thread);
    std::int32_t diag30 = 0;
    std::int32_t diag34 = 0;
    if (weak_obj)
    {
        signal_safe_read(reinterpret_cast<void*>(weak_obj + ConnOffsets::SlotWrapper::function_id), &diag30,
                         sizeof(diag30));
        signal_safe_read(reinterpret_cast<void*>(weak_obj + ConnOffsets::SlotWrapper::function_id_fallback), &diag34,
                         sizeof(diag34));
    }
    LOGF("Signals", "conn_disable fallback to enabled=0 conn=0x%llx weak=0x%llx thread=%p alive=%d ref30=%d ref34=%d",
         static_cast<unsigned long long>(con->connection), static_cast<unsigned long long>(weak_obj), thread,
         hadNativeThread ? 1 : 0, diag30, diag34);
    std::uintptr_t curEnabled = 0;
    if (signal_safe_read(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::enabled), &curEnabled,
                         sizeof(curEnabled)) &&
        curEnabled != 0)
    {
        g_disabled_enabled_values[con->connection] = curEnabled;
    }
    set_enabled(con, 0, L);
    return 0;
}

static void restore_disabled_slot(std::uintptr_t connection, lua_State* L = nullptr)
{
    std::lock_guard<std::recursive_mutex> lk(g_signalMutex);
    auto it = g_disabled_slot_funcs.find(connection);
    if (it == g_disabled_slot_funcs.end())
        return;

    const DisabledSlotState state = it->second;
    g_disabled_slot_funcs.erase(it);

    lua_State* refState = (state.thread && lua_thread_looks_alive(state.thread)) ? state.thread
                          : (L && lua_thread_looks_alive(L))                     ? L
                                                                                 : nullptr;
    bool consumedBackup = false;
    auto cleanup_backup = [&]()
    {
        if (!consumedBackup && state.backupFuncRef > LUA_REFNIL && L && lua_thread_looks_alive(L) &&
            (!state.thread || (lua_thread_looks_alive(state.thread) && state.thread->global == L->global)))
        {
            lua_unref(L, state.backupFuncRef);
        }
    };

    if (!connection || !IsPtrValid(connection) || !state.weakObj || !IsPtrValid(state.weakObj) ||
        state.origFuncId <= 0 || !disabled_slot_anchor_matches(connection, state, L))
    {
        cleanup_backup();
        return;
    }

    std::int32_t restoreId = state.origFuncId;
    if (refState && state.backupFuncRef > LUA_REFNIL)
    {
        lua_getref(refState, state.origFuncId);
        const bool origValid = lua_isfunction(refState, -1);
        lua_pop(refState, 1);
        if (!origValid)
        {
            lua_getref(refState, state.backupFuncRef);
            const bool backupValid = lua_isfunction(refState, -1);
            lua_pop(refState, 1);
            if (backupValid)
            {
                restoreId = state.backupFuncRef;
                consumedBackup = true;
            }
        }
    }

    const std::uintptr_t off = state.funcOff ? state.funcOff : ConnOffsets::SlotWrapper::function_id_fallback;
    bool restored = false;
    std::int32_t curId = 0;
    if (signal_safe_read(reinterpret_cast<void*>(state.weakObj + off), &curId, sizeof(curId)) &&
        curId == state.noopFuncId)
    {
        restored = signal_safe_write(reinterpret_cast<void*>(state.weakObj + off), &restoreId, sizeof(restoreId));
    }
    const std::uintptr_t curWeak = get_weak_object_ptr(connection, L);
    if (curWeak && curWeak != state.weakObj && IsPtrValid(curWeak))
    {
        std::int32_t curId2 = 0;
        if (signal_safe_read(reinterpret_cast<void*>(curWeak + off), &curId2, sizeof(curId2)) &&
            curId2 == state.noopFuncId)
        {
            restored |= signal_safe_write(reinterpret_cast<void*>(curWeak + off), &restoreId, sizeof(restoreId));
        }
    }
    if (!restored)
        consumedBackup = false;
    cleanup_backup();
}

static int conn_disconnect(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    if (!con || !con->connection || !IsReadableRangeCached(con->connection, sizeof(std::uintptr_t)))
    {
        LOGF("Signals", "conn_disconnect early-exit con=%p conn=0x%llx", con,
             con ? static_cast<unsigned long long>(con->connection) : 0ULL);
        return 0;
    }
    connection_is_disconnected(0, L); // refresh the generation scoped set
    restore_disabled_slot(con->connection, L);
    const auto weak_obj = get_weak_object_ptr(con->connection, L);
    lua_State* thread = weak_obj ? get_connection_thread(weak_obj) : nullptr;
    lua_State* refState = (thread && lua_thread_looks_alive(thread) && !Signals::is_foreign_state(L, thread)) ? thread
                          : (thread ? nullptr : L);
    bool wroteNoop = false;
    std::uintptr_t wroteOff = 0;
    std::int32_t foundOrigId = 0;
    if (weak_obj && refState && lua_thread_looks_alive(refState))
    {
        const std::int32_t noopFuncId = get_or_create_noop_ref(refState);
        if (noopFuncId > 0)
        {
            for (const uintptr_t funcOff :
                 {ConnOffsets::SlotWrapper::function_id_fallback, ConnOffsets::SlotWrapper::function_id})
            {
                std::int32_t origFuncId = 0;
                if (signal_safe_read(reinterpret_cast<void*>(weak_obj + funcOff), &origFuncId, sizeof(origFuncId)) &&
                    origFuncId > 0 && origFuncId < 0x1000000)
                {
                    lua_getref(refState, origFuncId);
                    const bool isFn = lua_isfunction(refState, -1);
                    lua_pop(refState, 1);
                    if (isFn)
                    {
                        wroteNoop = signal_safe_write(reinterpret_cast<void*>(weak_obj + funcOff), &noopFuncId,
                                                      sizeof(noopFuncId));
                        wroteOff = funcOff;
                        foundOrigId = origFuncId;
                        break;
                    }
                }
            }
        }
    }
    std::uintptr_t zeroEnabled = 0;
    signal_safe_write(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::enabled), &zeroEnabled,
                      sizeof(zeroEnabled));
    con->IsValid = false;

    bool unlinked = false;
    if (con->headSlotAddr && IsReadableRangeCached(con->headSlotAddr, sizeof(std::uintptr_t)))
    {
        std::uintptr_t cur = 0;
        std::uintptr_t prevNextAddr = con->headSlotAddr;
        int steps = 0;
        while (steps++ < 256 && signal_safe_read(reinterpret_cast<void*>(prevNextAddr), &cur, sizeof(cur)) && cur &&
               IsPtrValid(cur))
        {
            if (cur == con->connection)
            {
                std::uintptr_t nextNode = 0;
                if (signal_safe_read(reinterpret_cast<void*>(cur + ConnOffsets::Connection::next), &nextNode,
                                     sizeof(nextNode)))
                {
                    unlinked = signal_safe_write(reinterpret_cast<void*>(prevNextAddr), &nextNode, sizeof(nextNode));
                }
                break;
            }
            prevNextAddr = cur + ConnOffsets::Connection::next;
        }
    }

    LOGF("Signals", "conn_disconnect conn=0x%llx weak=0x%llx head=0x%llx unlinked=%d wroteNoop=%d off=0x%llx origId=%d",
         static_cast<unsigned long long>(con->connection), static_cast<unsigned long long>(weak_obj),
         static_cast<unsigned long long>(con->headSlotAddr), unlinked ? 1 : 0, wroteNoop ? 1 : 0,
         static_cast<unsigned long long>(wroteOff), foundOrigId);

    mark_connection_disconnected(con->connection, wroteOff, L);
    refresh_connection_generation();
    g_disabled_enabled_values.erase(con->connection);
    g_extra_disconnected[con->connection] = {get_weak_object_ptr(con->connection, L),
                                             get_wait_thread(con->connection)};
    Signals::TrackedConnectionsByConn.erase(con->connection);
    {
        auto fnIt = g_node_fn_cache.find(con->connection);
        if (fnIt != g_node_fn_cache.end())
        {
            const int fnRef = fnIt->second.fnRef;
            global_State* fnGlobal = fnIt->second.fnGlobal;
            const uint64_t fnGen = fnIt->second.generation;
            g_node_fn_cache.erase(fnIt);
            if (fnRef > LUA_REFNIL && fnGen == Shared::StateGeneration.load() && fnGlobal == L->global)
                lua_unref(L, fnRef);
        }
    }
    for (auto& entry : Signals::TrackedConnectionsBySignal)
    {
        auto& list = entry.second;
        for (auto it = list.begin(); it != list.end();)
        {
            if (it->Internal == con->connection)
                it = list.erase(it);
            else
                ++it;
        }
    }
    int unrefId = LUA_NOREF;
    {
        std::lock_guard<std::mutex> lk(g_connection_cache_mutex);
        auto stateIt = g_connection_cache.find(L->global);
        if (stateIt != g_connection_cache.end())
        {
            auto cached = stateIt->second.find(con->connection);
            if (cached != stateIt->second.end())
            {
                if (cached->second.generation == Shared::StateGeneration.load() && cached->second.ref > 0)
                    unrefId = cached->second.ref;
                stateIt->second.erase(cached);
            }
        }
    }
    if (unrefId > 0)
        lua_unref(L, unrefId);
    return 0;
}

static int conn_enable(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con, L))
        return 0;

    connection_is_disconnected(0, L);
    restore_disabled_slot(con->connection, L);

    std::uintptr_t curEnabled = 0;
    const bool readOk = signal_safe_read(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::enabled),
                                         &curEnabled, sizeof(curEnabled));
    std::uintptr_t savedEnabled = 0;
    const auto savedIt = g_disabled_enabled_values.find(con->connection);
    if (savedIt != g_disabled_enabled_values.end())
    {
        savedEnabled = savedIt->second;
        g_disabled_enabled_values.erase(savedIt);
    }
    if (readOk && curEnabled == 0)
    {
        const std::uintptr_t restoreVal = savedEnabled ? savedEnabled : (con->oldEnabled ? con->oldEnabled : 1);
        set_enabled(con, restoreVal, L);
    }
    return 0;
}

static lua_State* get_wait_thread(std::uintptr_t signalPtr)
{
    if (is_known_function_slot(signalPtr))
        return nullptr;

    uintptr_t slot_wrapper_self = 0;
    signal_safe_read(reinterpret_cast<void*>(signalPtr + ConnOffsets::Connection::slot_wrapper_self),
                     &slot_wrapper_self, sizeof(slot_wrapper_self));
    if (!slot_wrapper_self || !IsPtrValid(slot_wrapper_self))
        return nullptr;

    uintptr_t container = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(slot_wrapper_self + 0x50), &container, sizeof(container)))
        return nullptr;
    if (!container || !IsPtrValid(container))
        return nullptr;

    lua_State* thread = nullptr;
    if (!signal_safe_read(reinterpret_cast<void*>(container + 0x28), &thread, sizeof(thread)))
        return nullptr;
    if (!thread || !IsPtrValid(reinterpret_cast<uintptr_t>(thread)))
        return nullptr;

    uint8_t tt = 0;
    if (!signal_safe_read(&thread->tt, &tt, sizeof(tt)) || tt != LUA_TTHREAD)
        return nullptr;

    global_State* g = nullptr;
    if (!signal_safe_read(&thread->global, &g, sizeof(g)) || !g)
        return nullptr;

    return thread;
}

static bool connection_proxy_live(connection_struct* con, lua_State* L)
{
    if (!con || !con->connection || !con->IsValid)
        return false;
    if (con->generation != Shared::StateGeneration.load() ||
        !IsReadableRangeCached(con->connection, sizeof(std::uintptr_t)))
    {
        con->IsValid = false;
        return false;
    }
    if (con->weakIdentity)
    {
        bool live = false;
        if (con->weakSrc)
        {
            std::uintptr_t cur = 0;
            live = signal_safe_read(reinterpret_cast<void*>(con->weakSrc), &cur, sizeof(cur)) &&
                   cur == con->weakIdentity;
        }
        std::uintptr_t currentWeak = con->weakIdentity;
        std::uintptr_t currentSrc = 0;
        if (!live)
        {
            currentWeak = get_weak_object_ptr(con->connection, L, &currentSrc);
            if (currentWeak == con->weakIdentity)
            {
                live = true;
                if (con->weakSrc == 0)
                    con->weakSrc = currentSrc;
            }
        }
        if (!live)
        {
            std::uintptr_t curWrap = 0;
            const bool sameWrapper =
                con->slotWrapperIdentity &&
                signal_safe_read(reinterpret_cast<void*>(con->connection + ConnOffsets::Connection::slot_wrapper),
                                 &curWrap, sizeof(curWrap)) &&
                curWrap == con->slotWrapperIdentity;
            if ((find_live_disabled_state(con->connection, nullptr, L) || (sameWrapper && currentWeak != 0)) &&
                !connection_has_disconnect_marker(con->connection))
            {
                if (currentWeak)
                {
                    con->weakIdentity = currentWeak;
                    con->weakSrc = currentSrc;
                }
            }
            else
            {
                LOGF("Signals",
                     "connection_proxy_live weakIdentity mismatch conn=0x%llx old=0x%llx cur=0x%llx wrap=0x%llx",
                     static_cast<unsigned long long>(con->connection),
                     static_cast<unsigned long long>(con->weakIdentity), static_cast<unsigned long long>(currentWeak),
                     static_cast<unsigned long long>(curWrap));
                con->IsValid = false;
                return false;
            }
        }
    }
    else if (con->waitIdentity)
    {
        if (reinterpret_cast<std::uintptr_t>(get_wait_thread(con->connection)) != con->waitIdentity)
        {
            con->IsValid = false;
            return false;
        }
    }
    else
    {
        con->IsValid = false;
        return false;
    }
    if (connection_has_disconnect_marker(con->connection))
    {
        con->IsValid = false;
        return false;
    }
    return true;
}

static void initialize_connection_proxy(connection_struct* con, std::uintptr_t connection, lua_State* L = nullptr)
{
    if (!con)
        return;
    con->connection = connection;
    con->owningInstance = 0;
    con->headSlotAddr = 0;
    con->oldEnabled = 0;
    con->IsValid = connection != 0 && IsReadableRangeCached(connection, sizeof(std::uintptr_t));
    con->ForeignState = false;
    con->weakSrc = 0;
    con->weakIdentity = con->IsValid ? get_weak_object_ptr(connection, L, &con->weakSrc) : 0;
    if (!con->weakIdentity)
        con->weakSrc = 0;
    con->waitIdentity = con->IsValid ? reinterpret_cast<std::uintptr_t>(get_wait_thread(connection)) : 0;
    con->slotWrapperIdentity = 0;
    if (con->IsValid)
        signal_safe_read(reinterpret_cast<void*>(connection + ConnOffsets::Connection::slot_wrapper),
                         &con->slotWrapperIdentity, sizeof(con->slotWrapperIdentity));
    con->generation = Shared::StateGeneration.load();
    if (con->IsValid)
    {
        std::uintptr_t enabled_val = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(connection + ConnOffsets::Connection::enabled), &enabled_val,
                              sizeof(enabled_val)))
        {
            con->IsValid = false;
            return;
        }
        con->oldEnabled = enabled_val;
    }
}

static int connection_index(lua_State* L)
{
    DbgScopeTimer dbgIndexTimer(&g_dbgIndexUs, &g_dbgIndexCalls);
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_checktype(L, 2, LUA_TSTRING);

    const char* key = lua_tostring(L, 2);
    const bool keyIsFunction = strcmp(key, ("Function")) == 0;
    const bool keyIsThread = !keyIsFunction && strcmp(key, ("Thread")) == 0;
    if (keyIsFunction)
        g_dbgIndexFnCalls.fetch_add(1, std::memory_order_relaxed);
    else if (keyIsThread)
        g_dbgIndexThreadCalls.fetch_add(1, std::memory_order_relaxed);

    // Fast path for the two properties Cobalt reads in its signal wrappers.
    // The proxy snapshots both under raw fields when it is built and the cached
    // fields are never rewound by a disconnect, so the answer does not need the
    // liveness walk or the signal lock.
    if (keyIsFunction || keyIsThread)
    {
        lua_rawgetfield(L, 1, ("ForeignState"));
        const bool isForeign = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
        if (isForeign)
        {
            lua_pushnil(L);
            return 1;
        }
        lua_rawgetfield(L, 1, keyIsFunction ? ("_FN") : ("_TH"));
        if (!lua_isnil(L, -1))
            return 1;
        lua_pop(L, 1);
    }
    auto* con = get_con_from_table(L, 1);

    if (con && con->connection && con->IsValid && !connection_proxy_live(con, L))
    {
        // Validator cleared IsValid; fall through to the invalid proxy path.
    }

    if (con && con->connection && !con->IsValid)
    {
        if (strcmp(key, ("Enabled")) == 0 || strcmp(key, ("LuaConnection")) == 0)
        {
            lua_pushboolean(L, false);
            return 1;
        }
        if (strcmp(key, ("ForeignState")) == 0)
        {
            lua_pushboolean(L, con->ForeignState);
            return 1;
        }
        if (strcmp(key, ("Function")) == 0)
        {
            // Snapshot survives event/connection destruction.
            lua_rawgetfield(L, 1, ("_FN"));
            if (!lua_isnil(L, -1))
                return 1;
            lua_pop(L, 1);
            lua_pushnil(L);
            return 1;
        }
        if (strcmp(key, ("Thread")) == 0)
        {
            lua_rawgetfield(L, 1, ("_TH"));
            if (!lua_isnil(L, -1))
                return 1;
            lua_pop(L, 1);
            lua_pushnil(L);
            return 1;
        }
        if (strcmp(key, ("Disconnect")) == 0)
        {
            if (!connection_is_disconnected(con->connection, L) &&
                IsReadableRangeCached(con->connection, sizeof(std::uintptr_t)))
            {
                LOGF("Signals", "connection_index Disconnect allowing conn_disconnect for con=%p conn=0x%llx", con,
                     static_cast<unsigned long long>(con->connection));
                lua_pushcfunction(L, conn_disconnect, ("Connection.Disconnect"));
                return 1;
            }
            LOGF("Signals", "connection_index Disconnect returning conn_noop for invalid con=%p conn=0x%llx", con,
                 static_cast<unsigned long long>(con->connection));
        }
        lua_pushcfunction(L, conn_noop, ("conn_noop"));
        return 1;
    }

    if (!con || !con->connection)
    {
        if (strcmp(key, ("Enabled")) == 0 || strcmp(key, ("ForeignState")) == 0 || strcmp(key, ("LuaConnection")) == 0)
        {
            lua_pushboolean(L, false);
            return 1;
        }
        if (strcmp(key, ("Function")) == 0 || strcmp(key, ("Thread")) == 0)
        {
            lua_pushnil(L);
            return 1;
        }
        if (strcmp(key, ("Disconnect")) == 0)
        {
            LOGF("Signals", "connection_index Disconnect returning conn_noop for null/empty con=%p conn=0x%llx", con,
                 con ? static_cast<unsigned long long>(con->connection) : 0ULL);
        }
        lua_pushcfunction(L, conn_noop, ("conn_noop"));
        return 1;
    }

    if (strcmp(key, ("Enabled")) == 0)
    {
        lua_pushboolean(L, con_enabled(con, L));
        return 1;
    }
    if (strcmp(key, ("Disable")) == 0)
    {
        lua_pushcfunction(L, conn_disable, ("Connection.Disable"));
        return 1;
    }
    if (strcmp(key, ("Disconnect")) == 0)
    {
        lua_pushcfunction(L, conn_disconnect, ("Connection.Disconnect"));
        return 1;
    }
    if (strcmp(key, ("Enable")) == 0)
    {
        lua_pushcfunction(L, conn_enable, ("Connection.Enable"));
        return 1;
    }
    if (strcmp(key, ("Fire")) == 0)
    {
        lua_pushcfunction(L, conn_fire, ("Connection.Fire"));
        return 1;
    }
    if (strcmp(key, ("Defer")) == 0)
    {
        lua_pushcfunction(L, conn_defer, ("Connection.Defer"));
        return 1;
    }

    const uint64_t dbgForeignStart = gcv2NowUs();
    const auto weak_ref = con->weakIdentity ? con->weakIdentity : get_weak_object_ptr(con->connection, L);
    lua_State* nativeThread = weak_ref ? get_connection_thread(weak_ref) : nullptr;

    // A wait slot's state is its waiting thread; a function slot's state is
    // the weak object's thread. Anything else (engine/C++ slot) has no Luau
    // state and is foreign by definition. A function slot whose thread died
    // stays own-state when its refs resolve through this VM.
    lua_State* waitThread = is_known_wait_slot(con->connection) ? get_wait_thread(con->connection) : nullptr;
    lua_State* effectiveThread = waitThread ? waitThread : nativeThread;
    if (effectiveThread)
    {
        global_State* nativeGlobal = nullptr;
        global_State* currentGlobal = nullptr;
        signal_safe_read(&effectiveThread->global, &nativeGlobal, sizeof(nativeGlobal));
        signal_safe_read(&L->global, &currentGlobal, sizeof(currentGlobal));
        con->ForeignState = (nativeGlobal && currentGlobal && nativeGlobal != currentGlobal);
    }
    else if (is_known_function_slot(con->connection) && weak_ref &&
             looks_like_dead_thread_lua_slot(con->connection, weak_ref, L))
    {
        con->ForeignState = false;
    }
    else
    {
        con->ForeignState = true;
    }

    // ForeignState is read first for every connection in Cobalt's hook; it only
    // needs the thread/global comparison above, not the tracked-ref lookups.
    if (strcmp(key, ("ForeignState")) == 0)
    {
        g_dbgIndexForeignCalls.fetch_add(1, std::memory_order_relaxed);
        g_dbgIndexForeignUs.fetch_add(gcv2NowUs() - dbgForeignStart, std::memory_order_relaxed);
        lua_pushboolean(L, con->ForeignState);
        lua_pushboolean(L, con->ForeignState);
        lua_rawsetfield(L, -3, ("ForeignState"));
        return 1;
    }

    Closure* nativeFunction = nullptr;
    bool nativeFunctionResolved = false;
    auto native_function = [&]() -> Closure*
    {
        if (!nativeFunctionResolved)
        {
            nativeFunctionResolved = true;
            if (weak_ref && !con->ForeignState)
                nativeFunction = get_connection_function(weak_ref, L, con->connection);
        }
        return nativeFunction;
    };

    int trackedFuncRef = LUA_NOREF;
    int trackedThreadRef = LUA_NOREF;
    bool trackedLookedUp = false;
    auto resolve_tracked = [&]()
    {
        if (trackedLookedUp)
            return;
        trackedLookedUp = true;
        lua_rawgetfield(L, 1, ("_TFR"));
        if (lua_isnumber(L, -1))
            trackedFuncRef = (int)lua_tonumber(L, -1);
        lua_pop(L, 1);
        lua_rawgetfield(L, 1, ("_TTR"));
        if (lua_isnumber(L, -1))
            trackedThreadRef = (int)lua_tonumber(L, -1);
        lua_pop(L, 1);

        if (trackedFuncRef == LUA_NOREF && con && con->connection)
        {
            auto found = Signals::TrackedConnectionsByConn.find(con->connection);
            if (found != Signals::TrackedConnectionsByConn.end() && found->second.OwnerGlobal == L->global)
            {
                trackedFuncRef = found->second.FunctionRef;
                trackedThreadRef = found->second.ThreadRef;
            }
        }
    };

    auto is_lua_connection = [&]() -> bool
    {
        // LuaConnection describes the caller of Connect, not the closure
        // kind: Connect(print) from a Lua script is a Lua connection even
        // though print is a C closure. The native thread/global comparison
        // already answers this (same-VM thread means Lua-connected);
        // Signal:Wait slots own a suspended thread instead of a handler.
        // C++ engine slots have neither and must not claim LuaConnection.
        if (nativeThread && !con->ForeignState)
            return true;
        if (get_wait_thread(con->connection))
            return true;
        if (!nativeThread && !get_wait_thread(con->connection))
            return false;

        Closure* fn = native_function();
        if (fn && fn->tt == LUA_TFUNCTION && !con->ForeignState)
            return true;

        resolve_tracked();
        if (trackedFuncRef != LUA_NOREF)
        {
            lua_getref(L, trackedFuncRef);
            const bool tracked = lua_type(L, -1) == LUA_TFUNCTION;
            lua_pop(L, 1);
            if (tracked)
                return true;
        }

        return false;
    };

    if (strcmp(key, ("ForeignState")) == 0)
    {
        lua_pushboolean(L, con->ForeignState);
    }
    else if (strcmp(key, ("LuaConnection")) == 0)
    {
        lua_pushboolean(L, is_lua_connection());
    }
    else if (strcmp(key, ("Function")) == 0)
    {
        if (con->ForeignState)
        {
            lua_pushnil(L);
            return 1;
        }
        lua_rawgetfield(L, 1, ("_FN"));
        if (!lua_isnil(L, -1))
            return 1;
        lua_pop(L, 1);
        Closure* fn = native_function();
        if (fn && fn->tt == LUA_TFUNCTION)
        {
            setclvalue(L, L->top, fn);
            incr_top(L);
        }
        else
        {
            resolve_tracked();
            if (trackedFuncRef != LUA_NOREF)
            {
                lua_getref(L, trackedFuncRef);
            }
            else
            {
                lua_pushnil(L);
            }
        }
    }
    else if (strcmp(key, ("Thread")) == 0)
    {
        lua_rawgetfield(L, 1, ("_TH"));
        if (!lua_isnil(L, -1))
            return 1;
        lua_pop(L, 1);
        // A Wait slot's thread comes from the slot itself; resolving the
        // generic weak object first can yield a dead/foreign thread and
        // hide the waiting one. Prefer the wait thread whenever present.
        lua_State* thread = is_known_wait_slot(con->connection) ? get_wait_thread(con->connection) : nullptr;
        if (!thread)
            thread = nativeThread;

        if (thread && thread->tt == LUA_TTHREAD)
        {
            global_State* nativeGlobal = nullptr;
            global_State* currentGlobal = nullptr;
            signal_safe_read(&thread->global, &nativeGlobal, sizeof(nativeGlobal));
            signal_safe_read(&L->global, &currentGlobal, sizeof(currentGlobal));
            if (nativeGlobal == currentGlobal)
            {
                setthvalue(L, L->top, thread);
                incr_top(L);
            }
            else
            {
                lua_pushnil(L);
            }
        }
        else
        {
            resolve_tracked();
            if (trackedThreadRef != LUA_NOREF)
            {
                lua_getref(L, trackedThreadRef);
                if (!lua_isthread(L, -1))
                {
                    lua_pop(L, 1);
                    lua_pushnil(L);
                }
            }
            else if (is_lua_connection() && !con->ForeignState)
            {
                setthvalue(L, L->top, L);
                incr_top(L);
            }
            else
            {
                lua_pushnil(L);
            }
        }
    }
    else
    {
        lua_pushnil(L);
    }

    return 1;
}

static int connection_newindex(lua_State* L)
{
    return 0;
}

static int connection_eq(lua_State* L)
{
    auto* a = lua_istable(L, 1) ? get_con_from_table(L, 1) : nullptr;
    auto* b = lua_istable(L, 2) ? get_con_from_table(L, 2) : nullptr;
    const bool eq = a && b && a->connection && a->connection == b->connection;
    LOGF("Signals", "connection_eq a=0x%llx b=0x%llx eq=%d", a ? static_cast<unsigned long long>(a->connection) : 0ULL,
         b ? static_cast<unsigned long long>(b->connection) : 0ULL, eq ? 1 : 0);
    lua_pushboolean(L, eq);
    return 1;
}

static constexpr uintptr_t kOwnerUnset = ~uintptr_t{0};

static int push_connection_mt(lua_State* L, uintptr_t signalPtr, uintptr_t ownerOverride = kOwnerUnset,
                              uintptr_t headSlotAddr = 0)
{
    DbgScopeTimer dbgPushTimer(&g_dbgPushUs, &g_dbgPushCalls);
    const uint64_t metaGen = Shared::StateGeneration.load();

    // Reuse the proxy table for (VM, connection node). Cobalt's remote hook
    // walks getconnections() thousands of times per second on the same signal,
    // so fresh proxies turned into ~1M allocations and ForeignState __index
    // calls per 40s. The weak-source re-read rejects recycled engine nodes.
    {
        int staleRef = LUA_NOREF;
        int reuseRef = LUA_NOREF;
        connection_struct* reuseCon = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_connection_cache_mutex);
            auto stateIt = g_connection_cache.find(L->global);
            if (stateIt != g_connection_cache.end())
            {
                auto it = stateIt->second.find(signalPtr);
                if (it != stateIt->second.end())
                {
                    if (it->second.generation == metaGen && it->second.ref > LUA_REFNIL)
                    {
                        reuseRef = it->second.ref;
                        reuseCon = it->second.con;
                        it->second.lastUse = ++g_connection_cache_seq;
                    }
                    else
                    {
                        staleRef = it->second.ref;
                        stateIt->second.erase(it);
                    }
                }
            }
        }
        if (staleRef > LUA_REFNIL)
            lua_unref(L, staleRef);
        if (reuseRef > LUA_REFNIL)
        {
            lua_getref(L, reuseRef);
            bool reuse = false;
            if (lua_istable(L, -1))
            {
                connection_struct* con = reuseCon;
                if (!con || con->connection != signalPtr)
                    con = get_con_from_table(L, -1);
                if (con && con->connection == signalPtr && con->IsValid && con->generation == metaGen)
                {
                    bool live = false;
                    bool identityChanged = false;
                    if (con->weakIdentity && con->weakSrc)
                    {
                        std::uintptr_t cur = 0;
                        live = signal_safe_read(reinterpret_cast<void*>(con->weakSrc), &cur, sizeof(cur)) &&
                               cur == con->weakIdentity;
                    }
                    else if (con->waitIdentity)
                    {
                        // The slot is reused by a later Wait (or another
                        // connection) at the same address: identity must
                        // follow the live wait thread, not the snapshot.
                        const uintptr_t curWait =
                            reinterpret_cast<uintptr_t>(get_wait_thread(con->connection));
                        live = curWait != 0;
                        if (live && curWait != con->waitIdentity)
                        {
                            con->waitIdentity = curWait;
                            identityChanged = true;
                        }
                    }
                    // A Wait slot that gained a weak object (or vice versa)
                    // also changed identity even if the old one still reads
                    // back the same pointer value.
                    if (live && !identityChanged)
                    {
                        const uintptr_t liveWait =
                            reinterpret_cast<uintptr_t>(get_wait_thread(con->connection));
                        if (liveWait != 0 && liveWait != con->waitIdentity)
                            identityChanged = true;
                        if (con->slotWrapperIdentity)
                        {
                            std::uintptr_t curWrap = 0;
                            if (signal_safe_read(reinterpret_cast<void*>(con->connection +
                                                                              ConnOffsets::Connection::slot_wrapper),
                                                 &curWrap, sizeof(curWrap)) &&
                                curWrap != con->slotWrapperIdentity)
                                identityChanged = true;
                        }
                        if (con->weakIdentity)
                        {
                            const uintptr_t liveWeak = get_weak_object_ptr(con->connection, L);
                            if (liveWeak != 0 && liveWeak != con->weakIdentity)
                                identityChanged = true;
                        }
                    }
                    if (live)
                    {
                        con->headSlotAddr = headSlotAddr;
                        if (ownerOverride != kOwnerUnset)
                            con->owningInstance = ownerOverride;
                        // Snapshots are stale exactly when the identity
                        // behind this node changed (recycled slot). Same
                        // identity keeps _FN/_TH: dropping them would break
                        // Thread/Function for connections whose weak object
                        // died after the snapshot was taken.
                        if (identityChanged)
                        {
                            // Point the reused proxy at the live identities
                            // so __index resolves against this connection,
                            // not the recycled node's previous owner.
                            std::uintptr_t liveWeakSrc = 0;
                            const std::uintptr_t liveWeak = get_weak_object_ptr(signalPtr, L, &liveWeakSrc);
                            if (liveWeak)
                            {
                                con->weakIdentity = liveWeak;
                                con->weakSrc = liveWeakSrc;
                            }
                            con->waitIdentity =
                                reinterpret_cast<std::uintptr_t>(get_wait_thread(signalPtr));
                            signal_safe_read(reinterpret_cast<void*>(signalPtr +
                                                                     ConnOffsets::Connection::slot_wrapper),
                                             &con->slotWrapperIdentity, sizeof(con->slotWrapperIdentity));
                            con->ForeignState = false;
                        }
                        if (!con->weakIdentity || identityChanged)
                        {
                            lua_pushnil(L);
                            lua_rawsetfield(L, -2, ("_FN"));
                            lua_pushnil(L);
                            lua_rawsetfield(L, -2, ("_TH"));
                            lua_pushnil(L);
                            lua_rawsetfield(L, -2, ("ForeignState"));
                        }
                        std::uintptr_t enabledVal = 0;
                        if (signal_safe_read(reinterpret_cast<void*>(signalPtr + ConnOffsets::Connection::enabled),
                                             &enabledVal, sizeof(enabledVal)))
                            con->oldEnabled = enabledVal;
                        if (con->trackedRefs)
                        {
                            lua_pushnil(L);
                            lua_rawsetfield(L, -2, ("_TFR"));
                            lua_pushnil(L);
                            lua_rawsetfield(L, -2, ("_TTR"));
                            con->trackedRefs = false;
                        }
                        reuse = true;
                    }
                }
            }
            if (reuse)
                return 1;
            lua_pop(L, 1);
            lua_unref(L, reuseRef);
            std::lock_guard<std::mutex> lk(g_connection_cache_mutex);
            auto stateIt = g_connection_cache.find(L->global);
            if (stateIt != g_connection_cache.end())
            {
                auto it = stateIt->second.find(signalPtr);
                if (it != stateIt->second.end() && it->second.ref == reuseRef)
                    stateIt->second.erase(it);
            }
        }
    }

    auto metaIt = g_node_fn_cache.find(signalPtr);
    if (metaIt == g_node_fn_cache.end())
        metaIt = g_node_fn_cache.emplace(signalPtr, NodeMetaCacheEntry{}).first;
    NodeMetaCacheEntry& meta = metaIt->second;
    if (meta.generation != metaGen)
    {
        // A new DataModel generation invalidates every resolved node pointer.
        meta = NodeMetaCacheEntry{};
        meta.generation = metaGen;
    }

    bool metaUsable = false;
    if (meta.weakResolved && meta.weakIdentity && meta.weakSrc)
    {
        std::uintptr_t cur = 0;
        metaUsable = IsReadableRangeCached(meta.weakSrc, sizeof(std::uintptr_t)) &&
                     signal_safe_read(reinterpret_cast<void*>(meta.weakSrc), &cur, sizeof(cur)) &&
                     cur == meta.weakIdentity;
        // A recycled node address keeps the old weakSrc bytes readable, so
        // the single-pointer check above passes for a different connection
        // (ABA). The slot wrapper identity is a second, independent field
        // of the live slot; require it too when we have one.
        if (metaUsable && meta.slotWrapperIdentity)
        {
            std::uintptr_t curWrap = 0;
            metaUsable = signal_safe_read(reinterpret_cast<void*>(signalPtr + ConnOffsets::Connection::slot_wrapper),
                                          &curWrap, sizeof(curWrap)) &&
                         curWrap == meta.slotWrapperIdentity;
        }
    }

    auto* conn = static_cast<connection_struct*>(lua_newuserdata(L, sizeof(connection_struct)));
    conn->connection = signalPtr;
    conn->oldEnabled = 0;
    conn->owningInstance = 0;
    conn->headSlotAddr = headSlotAddr;
    conn->ForeignState = false;
    conn->trackedRefs = false;
    conn->generation = metaGen;
    conn->IsValid = signalPtr != 0 && IsReadableRangeCached(signalPtr, sizeof(std::uintptr_t));
    conn->weakSrc = 0;
    conn->weakIdentity = 0;
    conn->waitIdentity = 0;
    conn->slotWrapperIdentity = 0;

    if (metaUsable)
    {
        g_metaHitCount.fetch_add(1, std::memory_order_relaxed);
        conn->weakIdentity = meta.weakIdentity;
        conn->weakSrc = meta.weakSrc;
        conn->waitIdentity = meta.waitIdentity;
        conn->slotWrapperIdentity = meta.slotWrapperIdentity;
    }
    else
    {
        g_metaMissCount.fetch_add(1, std::memory_order_relaxed);
        if (meta.fnRef > LUA_REFNIL && meta.fnGlobal && meta.fnGlobal == L->global)
            lua_unref(L, meta.fnRef);
        meta.fnRef = LUA_NOREF;
        meta.fnGlobal = nullptr;
        meta.ownerResolved = false;
        meta.owningInstance = 0;
        meta.connThread = 0;
        meta.threadGlobal = 0;
        meta.threadsResolved = false;
        meta.waitIdentity = 0;
        meta.slotWrapperIdentity = 0;
        meta.weakSrc = 0;
        meta.weakIdentity = conn->IsValid ? get_weak_object_ptr(signalPtr, L, &meta.weakSrc) : 0;
        if (!meta.weakIdentity)
            meta.weakSrc = 0;
        if (conn->IsValid)
            signal_safe_read(reinterpret_cast<void*>(signalPtr + ConnOffsets::Connection::slot_wrapper),
                             &meta.slotWrapperIdentity, sizeof(meta.slotWrapperIdentity));
        conn->weakIdentity = meta.weakIdentity;
        conn->weakSrc = meta.weakSrc;
        conn->slotWrapperIdentity = meta.slotWrapperIdentity;
        meta.waitIdentity = conn->IsValid ? reinterpret_cast<std::uintptr_t>(get_wait_thread(signalPtr)) : 0;
        conn->waitIdentity = meta.waitIdentity;
        meta.weakResolved = meta.weakIdentity != 0;
    }

    if (conn->IsValid)
    {
        std::uintptr_t enabledVal = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(signalPtr + ConnOffsets::Connection::enabled), &enabledVal,
                              sizeof(enabledVal)))
            conn->IsValid = false;
        else
            conn->oldEnabled = enabledVal;
    }
    if (!conn->IsValid)
    {
        lua_pop(L, 1);
        return 0;
    }

    if (meta.ownerResolved)
        conn->owningInstance = meta.owningInstance;
    else
    {
        conn->owningInstance = ownerOverride != kOwnerUnset ? ownerOverride : get_owning_bindable_instance(L, 1);
        meta.owningInstance = conn->owningInstance;
        meta.ownerResolved = true;
    }

    lua_newtable(L); // stack: userdata, proxy table
    lua_pushlightuserdata(L, conn);
    lua_setfield(L, -2, ("Object"));
    // Anchor the userdata inside the proxy table so its lifetime matches the
    // table; the table itself is cached per (VM, connection node) above.
    lua_pushvalue(L, -2);
    lua_setfield(L, -2, ("_UD"));

    // Snapshot the callback and thread so the proxy still exposes them after
    // the source event/connection has been destroyed. The resolved weak object,
    // closure ref and threads are cached per connection node; a node recycled
    // by the engine resolves to a different weak object and refreshes the entry.
    // A slot with no Luau thread anywhere (C++ engine connection) is foreign
    // even when it has no weak object at all: ForeignState raw field must
    // say so at build time, not only after a later __index re-read.
    bool foreignState = false;
    const auto weak_ref = conn->weakIdentity;
    // Slot kind from the vftable decides whether Luau fields exist at all.
    // The weak-object scan is a heuristic over generic fields and finds
    // plausible-looking objects on engine slots too; never snapshot Luau
    // state for a slot that is neither a function slot nor a wait slot.
    const bool slotIsWait = is_known_wait_slot(signalPtr);
    const bool slotIsFunction = is_known_function_slot(signalPtr);
    if (!slotIsFunction && !slotIsWait)
        foreignState = true;
    else if (!weak_ref && !get_wait_thread(signalPtr))
        foreignState = true;
    if (weak_ref && (slotIsFunction || slotIsWait))
    {
        lua_State* thread = nullptr;
        std::uintptr_t threadGlobalRaw = 0;
        // Resolve the thread live every build: meta.connThread is trusted
        // only when it still equals the live thread for this weak object.
        // A wait slot's thread is the waiting thread, even when the weak
        // object also yields a (different) thread.
        thread = get_connection_thread(weak_ref);
        if (slotIsWait)
        {
            if (lua_State* wt = get_wait_thread(signalPtr))
                thread = wt;
        }
        if (metaUsable && meta.threadsResolved &&
            reinterpret_cast<std::uintptr_t>(thread) == meta.connThread)
        {
            threadGlobalRaw = meta.threadGlobal;
        }
        else
        {
            meta.connThread = reinterpret_cast<std::uintptr_t>(thread);
            global_State* tg = nullptr;
            if (thread)
                signal_safe_read(&thread->global, &tg, sizeof(tg));
            meta.threadGlobal = reinterpret_cast<std::uintptr_t>(tg);
            meta.threadsResolved = true;
            threadGlobalRaw = meta.threadGlobal;
        }
        global_State* threadGlobal = reinterpret_cast<global_State*>(threadGlobalRaw);
        const bool foreignThread = thread && threadGlobal && L->global && threadGlobal != L->global;
        foreignState = foreignThread;
        // No thread behind a function slot: foreign unless this is a
        // dead-thread Lua slot of this VM (its refs still resolve through
        // the fallback state in get_connection_function).
        if (!thread && slotIsFunction && !looks_like_dead_thread_lua_slot(signalPtr, weak_ref, L))
            foreignState = true;
        if (!foreignThread)
        {
            bool fnSet = false;
            // meta.fnRef is trusted only while it is still one of the live
            // function ids on this weak object; a recycled node's ref may
            // already have been handed to a different closure.
            bool metaFnLive = false;
            if (metaUsable && meta.fnRef > LUA_REFNIL && meta.fnGlobal == L->global)
            {
                std::int32_t idA = 0, idB = 0;
                signal_safe_read(reinterpret_cast<void*>(weak_ref + ConnOffsets::SlotWrapper::function_id), &idA,
                                 sizeof(idA));
                signal_safe_read(reinterpret_cast<void*>(weak_ref + ConnOffsets::SlotWrapper::function_id_fallback),
                                 &idB, sizeof(idB));
                metaFnLive = meta.fnRef == idA || meta.fnRef == idB;
            }
            if (metaFnLive)
            {
                lua_getref(L, meta.fnRef);
                if (lua_isfunction(L, -1))
                {
                    lua_setfield(L, -2, ("_FN"));
                    fnSet = true;
                }
                else
                {
                    lua_pop(L, 1);
                }
            }
            if (!fnSet)
            {
                if (Closure* fn = get_connection_function(weak_ref, L, signalPtr))
                {
                    if (fn->tt == LUA_TFUNCTION)
                    {
                        setclvalue(L, L->top, fn);
                        incr_top(L);
                        lua_pushvalue(L, -1);
                        const int cachedRef = lua_ref(L, -1);
                        lua_pop(L, 1);
                        if (cachedRef > LUA_REFNIL)
                        {
                            if (meta.fnRef > LUA_REFNIL && meta.fnGlobal == L->global)
                                lua_unref(L, meta.fnRef);
                            meta.fnRef = cachedRef;
                            meta.fnGlobal = L->global;
                            g_fnResolvedCount.fetch_add(1, std::memory_order_relaxed);
                        }
                        lua_setfield(L, -2, ("_FN"));
                        fnSet = true;
                    }
                }
                else
                {
                    g_fnMissCount.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (!fnSet && !thread)
            {
                thread = get_wait_thread(signalPtr);
                if (thread)
                {
                    global_State* waitGlobal = nullptr;
                    signal_safe_read(&thread->global, &waitGlobal, sizeof(waitGlobal));
                    if (waitGlobal && L->global && waitGlobal != L->global)
                        thread = nullptr;
                }
            }
        }
        if (thread && !foreignThread && lua_thread_looks_alive(thread))
        {
            setthvalue(L, L->top, thread);
            incr_top(L);
            lua_setfield(L, -2, ("_TH"));
        }
    }
    else if (slotIsFunction || slotIsWait)
    {
        // Wait slot without a weak object: snapshot its thread directly so
        // Connection.Thread returns the waiting thread, not a stale _TH
        // from a recycled proxy entry.
        lua_State* wt = get_wait_thread(signalPtr);
        if (wt && lua_thread_looks_alive(wt))
        {
            global_State* waitGlobal = nullptr;
            signal_safe_read(&wt->global, &waitGlobal, sizeof(waitGlobal));
            if (waitGlobal && L->global && waitGlobal == L->global)
            {
                foreignState = false;
                setthvalue(L, L->top, wt);
                incr_top(L);
                lua_setfield(L, -2, ("_TH"));
            }
        }
    }

    // Raw field: Cobalt reads Connection.ForeignState before anything else on
    // every proxy; a raw field skips connection_index entirely.
    conn->ForeignState = foreignState;
    lua_pushboolean(L, foreignState);
    lua_rawsetfield(L, -2, ("ForeignState"));

    lua_getfield(L, LUA_REGISTRYINDEX, ("connection_signal_object"));
    lua_setmetatable(L, -2);
    lua_remove(L, -2); // drop userdata, keep the proxy table

    {
        lua_pushvalue(L, -1);
        const int cachedRef = lua_ref(L, -1);
        lua_pop(L, 1);
        if (cachedRef > LUA_REFNIL)
        {
            int evictRef = LUA_NOREF;
            {
                std::lock_guard<std::mutex> lk(g_connection_cache_mutex);
                auto& entries = g_connection_cache[L->global];
                if (entries.size() >= kMaxCachedConnectionsPerState)
                {
                    auto oldest = entries.begin();
                    for (auto it = entries.begin(); it != entries.end(); ++it)
                    {
                        if (it->second.lastUse < oldest->second.lastUse)
                            oldest = it;
                    }
                    evictRef = oldest->second.ref;
                    entries.erase(oldest);
                }
                entries[signalPtr] = CachedConnectionTable{cachedRef, metaGen, ++g_connection_cache_seq, conn};
            }
            if (evictRef > LUA_REFNIL)
                lua_unref(L, evictRef);
        }
    }

    return 1;
}

static int push_connection_mt_safe(lua_State* L, uintptr_t signalPtr, uintptr_t ownerOverride = kOwnerUnset,
                                   uintptr_t headSlotAddr = 0)
{
    int (*const body)(lua_State*, uintptr_t, uintptr_t, uintptr_t) = push_connection_mt;
    __try
    {
        return body(L, signalPtr, ownerOverride, headSlotAddr);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return 0;
    }
}

namespace Signals
{

uintptr_t GetSignalIdentity(lua_State* L, int index)
{
    if (!L || !lua_isuserdata(L, index) || lua_objlen(L, index) < 24)
        return 0;
    uintptr_t userdata = reinterpret_cast<uintptr_t>(lua_touserdata(L, index));
    uintptr_t dummy = 0;
    if (!userdata || !signal_safe_read(reinterpret_cast<void*>(userdata), &dummy, sizeof(dummy)))
        return 0;

    uintptr_t signal = 0;
    signal_safe_read(reinterpret_cast<void*>(userdata + 16), &signal, sizeof(signal));

    if (!signal)
        signal_safe_read(reinterpret_cast<void*>(userdata), &signal, sizeof(signal));

    return signal;
}

void TrackConnection(lua_State* L, int signalIndex, uintptr_t conn_ptr, int funcRef)
{
    if (!L || !conn_ptr || funcRef == -2)
        return;
    const uintptr_t identity = GetSignalIdentity(L, signalIndex);

    lua_pushthread(L);
    const int threadRef = lua_ref(L, -1);
    lua_pop(L, 1);

    uintptr_t internal_conn = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(conn_ptr), &internal_conn, sizeof(internal_conn)) || !internal_conn)
    {
        lua_unref(L, threadRef);
        return;
    }

    TrackedConnection tc;
    tc.FunctionRef = funcRef;
    tc.ThreadRef = threadRef;
    tc.Generation = Shared::StateGeneration.load();
    tc.Internal = internal_conn;
    tc.WeakObject = get_weak_object_ptr(internal_conn, L);
    tc.OwnerGlobal = L->global;

    std::lock_guard<std::recursive_mutex> lk(g_signalMutex);
    TrackedConnectionsByConn[internal_conn] = tc;

    if (identity)
    {
        TrackedConnectionsBySignal[identity].push_back(tc);
    }
}

static int tracked_fire_connection(lua_State* ls)
{
    if (lua_gettop(ls) >= 1 && lua_istable(ls, 1))
        lua_remove(ls, 1);

    const auto nargs = ls->top - ls->base;

    lua_pushvalue(ls, lua_upvalueindex(1));
    if (lua_isfunction(ls, -1))
    {
        lua_State* co = lua_newthread(ls);
        lua_pushvalue(ls, -2);
        lua_xmove(ls, co, 1);
        lua_pop(ls, 1);

        for (int i = 1; i <= nargs; ++i)
            lua_pushvalue(ls, i);
        if (nargs > 0)
            lua_xmove(ls, co, static_cast<int>(nargs));

        lua_resume(co, ls, static_cast<int>(nargs));
    }
    lua_pop(ls, 1);

    return 0;
}

static int tracked_defer_connection(lua_State* ls)
{
    if (lua_gettop(ls) >= 1 && lua_istable(ls, 1))
        lua_remove(ls, 1);

    const auto nargs = lua_gettop(ls);

    lua_getglobal(ls, ("task"));
    lua_getfield(ls, -1, ("defer"));
    lua_remove(ls, -2);

    lua_pushvalue(ls, lua_upvalueindex(1));
    if (!lua_isfunction(ls, -1))
        return 0;

    lua_insert(ls, 1);
    lua_insert(ls, 1);

    if (lua_pcall(ls, nargs + 1, 1, 0) != LUA_OK)
        luaL_error(ls, ("Error in defer_connection: %s"), lua_tostring(ls, -1));

    return 1;
}

static int tracked_conn_disable(lua_State* L)
{
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con, L))
        return 0;
    conn_disable(L);
    lua_pushboolean(L, false);
    lua_setfield(L, 1, ("Enabled"));
    return 0;
}

static int tracked_conn_enable(lua_State* L)
{
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con, L))
        return 0;
    conn_enable(L);
    lua_pushboolean(L, con_enabled(con, L));
    lua_setfield(L, 1, ("Enabled"));
    return 0;
}

static int tracked_conn_disconnect(lua_State* L)
{
    auto* con = get_con_from_table(L, 1);
    if (!connection_proxy_live(con, L))
        return 0;
    conn_disconnect(L);
    lua_pushboolean(L, false);
    lua_setfield(L, 1, ("Enabled"));
    lua_pushboolean(L, false);
    lua_setfield(L, 1, ("LuaConnection"));
    return 0;
}

void PushTrackedConnections(lua_State* L, int signalIndex)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    const uintptr_t identity = GetSignalIdentity(L, signalIndex);
    const uint64_t generation = Shared::StateGeneration.load();
    lua_newtable(L);
    int outputIndex = 1;

    const auto found = TrackedConnectionsBySignal.find(identity);
    if (found == TrackedConnectionsBySignal.end())
        return;
    for (const TrackedConnection& connection : found->second)
    {
        if (connection.Generation != generation)
            continue;
        if (connection.OwnerGlobal != L->global)
            continue;
        if (connection.WeakObject && get_weak_object_ptr(connection.Internal, L) != connection.WeakObject)
            continue;
        if (connection_is_disconnected(connection.Internal, L))
            continue;

        lua_newtable(L);
        auto* con = static_cast<connection_struct*>(lua_newuserdata(L, sizeof(connection_struct)));
        initialize_connection_proxy(con, connection.Internal, L);
        if (!con->IsValid)
        {
            lua_pop(L, 2);
            continue;
        }
        lua_pushlightuserdata(L, con);
        lua_setfield(L, -3, ("Object"));
        lua_pushvalue(L, -1);
        lua_setfield(L, -3, ("_UD"));
        lua_pop(L, 1);

        lua_pushboolean(L, con_enabled(con, L));
        lua_setfield(L, -2, ("Enabled"));
        lua_pushboolean(L, false);
        lua_setfield(L, -2, ("ForeignState"));
        lua_pushboolean(L, true);
        lua_setfield(L, -2, ("LuaConnection"));

        lua_getref(L, connection.FunctionRef);
        lua_setfield(L, -2, ("Function"));
        lua_getref(L, connection.ThreadRef);
        lua_setfield(L, -2, ("Thread"));

        lua_getref(L, connection.FunctionRef);
        lua_pushcclosure(L, tracked_fire_connection, ("Connection.Fire"), 1);
        lua_setfield(L, -2, ("Fire"));
        lua_getref(L, connection.FunctionRef);
        lua_pushcclosure(L, tracked_defer_connection, ("Connection.Defer"), 1);
        lua_setfield(L, -2, ("Defer"));

        lua_pushcfunction(L, tracked_conn_disable, ("Connection.Disable"));
        lua_setfield(L, -2, ("Disable"));
        lua_pushcfunction(L, tracked_conn_enable, ("Connection.Enable"));
        lua_setfield(L, -2, ("Enable"));
        lua_pushcfunction(L, tracked_conn_disconnect, ("Connection.Disconnect"));
        lua_setfield(L, -2, ("Disconnect"));

        lua_rawseti(L, -2, outputIndex++);
    }
}

void checkIsA(lua_State* L, const char* idk)
{
    lua_getfield(L, 1, ("IsA"));
    lua_pushvalue(L, 1);
    lua_pushstring(L, idk);
    lua_call(L, 2, 1);
}

int fireproximityprompt(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TUSERDATA);

    lua_getglobal(L, ("typeof"));
    lua_pushvalue(L, 1);
    lua_call(L, 1, 1);
    const bool inst = (strcmp(lua_tolstring(L, -1, 0), ("Instance")) == 0);
    lua_pop(L, 1);

    if (!inst)
        luaL_argerror(L, 1, ("Expected an Instance"));

    lua_getfield(L, 1, ("IsA"));
    lua_pushvalue(L, 1);
    lua_pushstring(L, ("ProximityPrompt"));
    lua_call(L, 2, 1);
    const bool expected = lua_toboolean(L, -1);
    lua_pop(L, 1);

    if (!expected)
        luaL_argerror(L, 1, ("Expected a ProximityPrompt"));

    Roblox::FireProximityPrompt(*reinterpret_cast<std::uintptr_t*>(lua_touserdata(L, 1)));
    return 0;
}

int fireclickdetector(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    const char* tn = luaL_typename(L, 1);
    if (!tn || strcmp(tn, "Instance") != 0)
        luaL_argerror(L, 1, ("Expected an Instance"));

    lua_getfield(L, 1, ("IsA"));
    lua_pushvalue(L, 1);
    lua_pushstring(L, ("ClickDetector"));
    lua_call(L, 2, 1);
    const bool isDetector = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    if (!isDetector)
        luaL_argerror(L, 1, ("Expected a ClickDetector"));

    auto FireDistance = luaL_optnumber(L, 2, 0);
    auto EventName = luaL_optstring(L, 3, ("MouseClick"));

    lua_getglobal(L, ("game"));
    lua_getfield(L, -1, ("GetService"));
    lua_insert(L, -2);
    lua_pushstring(L, ("Players"));
    if (lua_pcall(L, 2, 1, 0) != LUA_OK || !lua_isuserdata(L, -1))
        luaL_error(L, ("Failed to get Players service"));
    lua_getfield(L, -1, ("LocalPlayer"));
    if (!lua_isuserdata(L, -1))
        luaL_error(L, ("LocalPlayer is unavailable"));

    void* detector = *static_cast<void**>(lua_touserdata(L, 1));
    void* player = *static_cast<void**>(lua_touserdata(L, -1));
    if (!detector || !player)
        return 0;

    if (strcmp(EventName, ("MouseClick")) == 0)
    {
        Roblox::FireMouseClick(detector, static_cast<float>(FireDistance), player);
    }
    else if (strcmp(EventName, ("RightMouseClick")) == 0)
    {
        Roblox::FireRightMouseClick(detector, static_cast<float>(FireDistance), player);
    }
    else if (strcmp(EventName, ("MouseHoverEnter")) == 0)
    {
        Roblox::FireMouseHover(detector, player);
    }
    else if (strcmp(EventName, ("MouseHoverLeave")) == 0)
    {
        Roblox::FireMouseHoverLeave(detector, player);
    }
    else
    {
        luaL_argerror(L, 3, ("Invalid ClickDetector event name"));
    }

    return 0;
}

struct WalkResult
{
    // Heap storage (malloc/realloc, freed via walk_clear) so a signal with
    // thousands of connections is not truncated at an arbitrary buffer size
    // (finalUNC "has no small limit" case), and the walker never puts a
    // huge frame on stack. POD on purpose: the walkers run inside __try
    // blocks, where C++ objects needing unwinding are illegal (C2712).
    // Ownership is manual: whoever receives a filled WalkResult must call
    // walk_clear on it exactly once. 65536 entries is the hard ceiling.
    static constexpr int kMaxWalk = 65536;
    uintptr_t* connections = nullptr;
    int count = 0;
    int cap = 0;

    bool append(uintptr_t v)
    {
        if (count >= kMaxWalk)
            return false;
        if (count == cap)
        {
            const int newCap = cap == 0 ? 256 : cap * 2;
            uintptr_t* next = static_cast<uintptr_t*>(std::realloc(connections, newCap * sizeof(uintptr_t)));
            if (!next)
                return false;
            connections = next;
            cap = newCap;
        }
        connections[count++] = v;
        return true;
    }
};

inline void walk_clear(WalkResult& r)
{
    std::free(r.connections);
    r.connections = nullptr;
    r.count = 0;
    r.cap = 0;
}
inline void walk_move(WalkResult& dst, WalkResult& src)
{
    walk_clear(dst);
    dst.connections = src.connections;
    dst.count = src.count;
    dst.cap = src.cap;
    src.connections = nullptr;
    src.count = 0;
    src.cap = 0;
}

static WalkResult walk_connections_safe(uintptr_t sentinelBase)
{
    WalkResult result = {};
    result.count = 0;
    uintptr_t regionBase = 0;
    uintptr_t regionEnd = 0;
    __try
    {
        uintptr_t cur = *reinterpret_cast<uintptr_t*>(sentinelBase + ConnOffsets::Connection::next);
        while (cur && cur != sentinelBase && result.count < WalkResult::kMaxWalk)
        {
            if (cur < regionBase || cur + ConnOffsets::Connection::next + sizeof(uintptr_t) > regionEnd)
            {
                MEMORY_BASIC_INFORMATION info{};
                if (!VirtualQuery(reinterpret_cast<void*>(cur), &info, sizeof(info)) || info.State != MEM_COMMIT ||
                    (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                    break;
                regionBase = reinterpret_cast<uintptr_t>(info.BaseAddress);
                regionEnd = regionBase + info.RegionSize;
                if (cur + ConnOffsets::Connection::next + sizeof(uintptr_t) > regionEnd)
                {
                    if (!result.append(cur)) break;
                    break;
                }
            }

            if (!result.append(cur)) break;
            cur = *reinterpret_cast<uintptr_t*>(cur + ConnOffsets::Connection::next);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return result;
}

static uintptr_t resolve_signal_base(uintptr_t ud, int kind)
{
    uintptr_t a = 0, b = 0;
    switch (kind)
    {
    case 0:
        signal_safe_read(reinterpret_cast<void*>(ud), &a, sizeof(a));
        return a;
    case 1:
        signal_safe_read(reinterpret_cast<void*>(ud + 0x10), &a, sizeof(a));
        return a;
    case 2:
        signal_safe_read(reinterpret_cast<void*>(ud + 0x18), &a, sizeof(a));
        return a;
    case 3:
        signal_safe_read(reinterpret_cast<void*>(ud + 0x08), &a, sizeof(a));
        return a;
    case 4:
        signal_safe_read(reinterpret_cast<void*>(ud + 0x10), &a, sizeof(a));
        if (a)
            signal_safe_read(reinterpret_cast<void*>(a), &b, sizeof(b));
        return b;
    case 5:
        signal_safe_read(reinterpret_cast<void*>(ud), &a, sizeof(a));
        if (a)
            signal_safe_read(reinterpret_cast<void*>(a + 0x08), &b, sizeof(b));
        return b;
    case 6:
        signal_safe_read(reinterpret_cast<void*>(ud), &a, sizeof(a));
        if (a)
            signal_safe_read(reinterpret_cast<void*>(a + 0x10), &b, sizeof(b));
        return b;
    case 7:
        signal_safe_read(reinterpret_cast<void*>(ud + 0x10), &a, sizeof(a));
        if (a)
            signal_safe_read(reinterpret_cast<void*>(a + 0x08), &b, sizeof(b));
        return b;
    case 8:
        signal_safe_read(reinterpret_cast<void*>(ud + 0x10), &a, sizeof(a));
        if (a)
            signal_safe_read(reinterpret_cast<void*>(a + 0x10), &b, sizeof(b));
        return b;
    }
    return 0;
}

static WalkResult walk_connections_fast(uintptr_t head)
{
    WalkResult result = {};
    result.count = 0;
    uintptr_t regionBase = 0;
    uintptr_t regionEnd = 0;
    __try
    {
        uintptr_t cur = head;
        while (cur && result.count < WalkResult::kMaxWalk)
        {
            if (cur < regionBase || cur + ConnOffsets::Connection::next + sizeof(uintptr_t) > regionEnd)
            {
                MEMORY_BASIC_INFORMATION mbi{};
                if (!VirtualQuery(reinterpret_cast<void*>(cur), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
                    (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                    break;
                regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                regionEnd = regionBase + mbi.RegionSize;
                if (cur + ConnOffsets::Connection::next + sizeof(uintptr_t) > regionEnd)
                {
                    if (!result.append(cur)) break;
                    break;
                }
            }
            if (!result.append(cur)) break;
            cur = *reinterpret_cast<uintptr_t*>(cur + ConnOffsets::Connection::next);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return result;
}

struct HeadChainCandidate
{
    int kind;
    uintptr_t chain[4];
    int chainLen;
    uintptr_t headOff;
};

// One validated head-slot layout per signal class. The class key is the first
// word at the signal's kind-0 base (a class-specific pointer into the client
// image), so BindableEvent, RemoteEvent and friends each keep their own chain.
struct SignalLayoutEntry
{
    uintptr_t classKey;
    int baseKind;
    uintptr_t chain[4];
    int chainLen;
    uintptr_t headOff;
};

static const int kSignalBaseKinds = 9;
static const int kSignalLayoutSlots = 16;
static const int kSignalCalibrateBudget = 64;
static const int kMaxHeadCandidates = 24;
inline SignalLayoutEntry g_signalLayouts[kSignalLayoutSlots];
inline int g_signalLayoutCount = 0;
inline int g_signalCalibrateAttempts = 0;

// Signal classes whose one-shot calibration could not be verified. Retrying the
// sentinel scan on every getconnections() call starved the signal mutex.
static const int kSignalFailedClassSlots = 32;
inline uintptr_t g_signalFailedClasses[kSignalFailedClassSlots];
inline int g_signalFailedClassCount = 0;

static bool signal_class_is_failed(uintptr_t key)
{
    if (!key)
        return false;
    for (int i = 0; i < g_signalFailedClassCount; ++i)
    {
        if (g_signalFailedClasses[i] == key)
            return true;
    }
    return false;
}

static void mark_signal_class_failed(uintptr_t key)
{
    if (!key || signal_class_is_failed(key) || g_signalFailedClassCount >= kSignalFailedClassSlots)
        return;
    g_signalFailedClasses[g_signalFailedClassCount++] = key;
}

// A class whose calibration timed out gets one bounded retry per call site
// budget instead of a permanent blacklist: a 30ms scan that misses the
// candidate this time (deep base, cold caches) usually finds it next time,
// and the sentinel fallback costs a Connect+walk on every call meanwhile.
static const uint64_t kSignalClassRetryUs = 5000000;
inline uint64_t g_signalClassFailedUs[kSignalFailedClassSlots]{};

static bool signal_class_retry_due(uintptr_t key)
{
    if (!key)
        return false;
    for (int i = 0; i < g_signalFailedClassCount; ++i)
    {
        if (g_signalFailedClasses[i] == key)
            return gcv2NowUs() - g_signalClassFailedUs[i] > kSignalClassRetryUs;
    }
    return false;
}

static void mark_signal_class_failed_at(uintptr_t key, uint64_t nowUs)
{
    for (int i = 0; i < g_signalFailedClassCount; ++i)
    {
        if (g_signalFailedClasses[i] == key)
        {
            g_signalClassFailedUs[i] = nowUs;
            return;
        }
    }
    if (g_signalFailedClassCount >= kSignalFailedClassSlots)
        return;
    g_signalFailedClasses[g_signalFailedClassCount] = key;
    g_signalClassFailedUs[g_signalFailedClassCount] = nowUs;
    ++g_signalFailedClassCount;
}

// Follow a pointer chain from the signal userdata to the slot holding the list
// head pointer. Returns 0 when any hop is null or unreadable.
static uintptr_t resolve_head_slot(uintptr_t ud, int baseKind, const uintptr_t* chain, int chainLen, uintptr_t headOff)
{
    uintptr_t cur = baseKind < 0 ? ud : resolve_signal_base(ud, baseKind);
    if (!cur || !IsPtrValid(cur))
        return 0;
    for (int i = 0; i < chainLen; ++i)
    {
        uintptr_t next = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(cur + chain[i]), &next, sizeof(next)) || !next ||
            !IsPtrValid(next))
            return 0;
        cur = next;
    }
    const uintptr_t slot = cur + headOff;
    return IsReadableRangeCached(slot, sizeof(uintptr_t)) ? slot : 0;
}

// Walk the circular connection list starting at `node`, emitting `node` and
// every following node until the cycle closes back on `node`.
static WalkResult walk_cycle_from(uintptr_t node)
{
    WalkResult result{};
    if (!node)
        return result;
    uintptr_t regionBase = 0;
    uintptr_t regionEnd = 0;
    __try
    {
        uintptr_t cur = node;
        while (cur && result.count < WalkResult::kMaxWalk)
        {
            if (cur < regionBase || cur + ConnOffsets::Connection::next + sizeof(uintptr_t) > regionEnd)
            {
                MEMORY_BASIC_INFORMATION mbi{};
                if (!VirtualQuery(reinterpret_cast<void*>(cur), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
                    (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                    break;
                regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                regionEnd = regionBase + mbi.RegionSize;
                if (cur + ConnOffsets::Connection::next + sizeof(uintptr_t) > regionEnd)
                {
                    if (!result.append(cur)) break;
                    break;
                }
            }
            if (!result.append(cur)) break;
            cur = *reinterpret_cast<uintptr_t*>(cur + ConnOffsets::Connection::next);
            if (cur == node)
                break;
        }
        if (result.count >= WalkResult::kMaxWalk)
        {
            static std::atomic<int> walkCapLog{0};
            if (walkCapLog.fetch_add(1, std::memory_order_relaxed) < 32)
                LOGF("Signals", "walk_cycle_from hit %d cap node=0x%llx last=0x%llx", WalkResult::kMaxWalk,
                     static_cast<unsigned long long>(node),
                     static_cast<unsigned long long>(result.connections[result.count - 1]));
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return result;
}

static bool walked_contains(const WalkResult& walked, uintptr_t node)
{
    for (int i = 0; i < walked.count; ++i)
    {
        if (walked.connections[i] == node)
            return true;
    }
    return false;
}

// Per-signal-userdata class-key cache. Cobalt calls getconnections() on the
// same RBXScriptSignal userdata thousands of times per second; resolving the
// class key uncached cost several VirtualQuery-backed reads per call
// (keyMs dominated the gcv2 profile). Guarded by g_signalMutex like the
// layout cache; validated by re-reading the kind-0 base pointer. The key is
// only ever compared for equality, never dereferenced, so no IsPtrValid on it.
inline std::unordered_map<uintptr_t, std::pair<uintptr_t, uintptr_t>> g_signalClassKeyCache;

static uintptr_t signal_class_key(uintptr_t ud)
{
    uintptr_t base = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(ud), &base, sizeof(base)) || !base)
        return 0;
    const auto it = g_signalClassKeyCache.find(ud);
    if (it != g_signalClassKeyCache.end() && it->second.first == base && it->second.second)
        return it->second.second;
    uintptr_t key = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(base), &key, sizeof(key)) || !key)
        return 0;
    if (g_signalClassKeyCache.size() >= 4096)
        g_signalClassKeyCache.clear();
    g_signalClassKeyCache[ud] = {base, key};
    return key;
}

static void store_layout(uintptr_t key, const HeadChainCandidate& cand)
{
    if (!key)
        return;
    SignalLayoutEntry* layout = nullptr;
    for (int i = 0; i < g_signalLayoutCount; ++i)
    {
        if (g_signalLayouts[i].classKey == key)
        {
            layout = &g_signalLayouts[i];
            break;
        }
    }
    if (!layout)
    {
        if (g_signalLayoutCount >= kSignalLayoutSlots)
            return;
        layout = &g_signalLayouts[g_signalLayoutCount++];
    }
    layout->classKey = key;
    layout->baseKind = cand.kind;
    for (int i = 0; i < 4; ++i)
        layout->chain[i] = cand.chain[i];
    layout->chainLen = cand.chainLen;
    layout->headOff = cand.headOff;
    static std::atomic<int> layoutLogCount{0};
    if (layoutLogCount.fetch_add(1, std::memory_order_relaxed) < 64)
        LOGF("Signals", "gcv2 layout stored key=0x%llx kind=%d chainLen=%d c0=0x%llx c1=0x%llx headOff=0x%llx",
             static_cast<unsigned long long>(key), cand.kind, cand.chainLen,
             static_cast<unsigned long long>(cand.chain[0]), static_cast<unsigned long long>(cand.chain[1]),
             static_cast<unsigned long long>(cand.headOff));
}

// Fast path: use the cached layout for this signal's class. A null head is a
// valid empty list; a non-null head must be a heap node. `key` is resolved
// once by the caller (getconnectionsV2) and shared with the debug counters.
static bool try_fast_layout(uintptr_t ud, uintptr_t key, WalkResult* outWalked, uintptr_t* outSlot)
{
    if (g_signalLayoutCount <= 0)
        return false;
    if (!key)
        return false;
    for (int i = 0; i < g_signalLayoutCount; ++i)
    {
        const SignalLayoutEntry& layout = g_signalLayouts[i];
        if (layout.classKey != key)
            continue;
        const uintptr_t slot = resolve_head_slot(ud, layout.baseKind, layout.chain, layout.chainLen, layout.headOff);
        if (!slot)
            continue;
        uintptr_t head = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(slot), &head, sizeof(head)))
            continue;
        if (head && !(IsPtrValid(head) && is_heap_address(head)))
            continue;
        *outWalked = head ? walk_cycle_from(head) : WalkResult{};
        if (outSlot)
            *outSlot = slot;
        return true;
    }
    return false;
}

static bool append_candidate(HeadChainCandidate* out, int* count, int maxCount, int kind, const uintptr_t* chain,
                             int chainLen, uintptr_t headOff)
{
    for (int i = 0; i < *count; ++i)
    {
        if (out[i].kind != kind || out[i].chainLen != chainLen || out[i].headOff != headOff)
            continue;
        bool same = true;
        for (int j = 0; j < chainLen && same; ++j)
            same = out[i].chain[j] == chain[j];
        if (same)
            return false;
    }
    if (*count >= maxCount)
        return false;
    HeadChainCandidate& cand = out[(*count)++];
    cand.kind = kind;
    for (int i = 0; i < 4; ++i)
        cand.chain[i] = i < chainLen ? chain[i] : 0;
    cand.chainLen = chainLen;
    cand.headOff = headOff;
    return true;
}

// While the temporary sentinel connection is linked, the real head slot holds
// its address. Scan the signal object graph for such slots: `base + off1`
// (len 0), `*(base + off1) + off2` (len 1) or
// `*(*(base + off1) + off2) + 0x08` (len 2). Bounded to two pointer hops.
static int collect_head_candidates(uintptr_t ud, uintptr_t sentinelBase, HeadChainCandidate* out, int maxCount)
{
    int count = 0;
    const uint64_t scanDeadlineUs = gcv2NowUs() + 500000;
    auto scanBase = [&](uintptr_t base, int kind)
    {
        if (!base || !IsPtrValid(base))
            return;
        for (uintptr_t off1 = 0; off1 < 0x200; off1 += sizeof(uintptr_t))
        {
            if ((off1 & 0x3F) == 0 && gcv2NowUs() > scanDeadlineUs)
                return;
            uintptr_t v1 = 0;
            if (!signal_safe_read(reinterpret_cast<void*>(base + off1), &v1, sizeof(v1)))
                break;
            if (v1 == sentinelBase)
            {
                const uintptr_t chain[4] = {0, 0, 0, 0};
                append_candidate(out, &count, maxCount, kind, chain, 0, off1);
                continue;
            }
            if (!v1 || !IsPtrValid(v1) || !is_heap_address(v1))
                continue;
            for (uintptr_t off2 = 0; off2 < 0x200; off2 += sizeof(uintptr_t))
            {
                if ((off2 & 0x3F) == 0 && gcv2NowUs() > scanDeadlineUs)
                    return;
                uintptr_t v2 = 0;
                if (!signal_safe_read(reinterpret_cast<void*>(v1 + off2), &v2, sizeof(v2)))
                    break;
                if (v2 == sentinelBase)
                {
                    const uintptr_t chain[4] = {off1, 0, 0, 0};
                    append_candidate(out, &count, maxCount, kind, chain, 1, off2);
                    continue;
                }
                if (!v2 || !IsPtrValid(v2) || !is_heap_address(v2))
                    continue;
                uintptr_t v3 = 0;
                if (signal_safe_read(reinterpret_cast<void*>(v2 + 0x08), &v3, sizeof(v3)) && v3 == sentinelBase)
                {
                    const uintptr_t chain[4] = {off1, off2, 0, 0};
                    append_candidate(out, &count, maxCount, kind, chain, 2, 0x08);
                }
            }
        }
    };
    const uint64_t collectStartUs = gcv2NowUs();
    // Several base kinds resolve to the same object; scanning it twice under
    // the signal mutex only repeats the same reads. The scan also has a hard
    // time ceiling (see scanDeadlineUs): this runs under g_signalMutex on the
    // frame thread's path, so one slow calibration must not starve the frame.
    // A scan that runs out before finding any candidate simply falls back to
    // the sentinel walk for this call; the next call retries. A 30ms cut
    // never found the candidate (full scans measure 30-66ms after the
    // region-cache fixes) and paid a sentinel Connect+walk on every call
    // instead, which is strictly worse; 500ms only bounds pathological
    // scans that would otherwise run unbounded under the mutex.
    uintptr_t scanned[16]{};
    int scannedCount = 0;
    auto budgetOut = [&]()
    {
        return gcv2NowUs() > scanDeadlineUs;
    };
    auto scanOnce = [&](uintptr_t base, int kind)
    {
        if (!base || budgetOut())
            return;
        for (int i = 0; i < scannedCount; ++i)
        {
            if (scanned[i] == base)
                return;
        }
        if (scannedCount >= 16)
            return;
        scanned[scannedCount++] = base;
        scanBase(base, kind);
    };
    scanOnce(ud, -1);
    for (int kind = 0; kind < kSignalBaseKinds; ++kind)
        scanOnce(resolve_signal_base(ud, kind), kind);
    {
        static std::atomic<int> collectLog{0};
        if (collectLog.fetch_add(1, std::memory_order_relaxed) < 64)
            LOGF("Signals", "collect_head_candidates cand=%d us=%llu",
                 count, static_cast<unsigned long long>(gcv2NowUs() - collectStartUs));
    }
    return count;
}

// After the sentinel is disconnected the slot must hold exactly the list that
// was walked through the sentinel before disconnecting.
static bool verify_candidate_after_disconnect(uintptr_t ud, const HeadChainCandidate& cand, const WalkResult& walked,
                                              uintptr_t* outSlot)
{
    const uintptr_t slot = resolve_head_slot(ud, cand.kind, cand.chain, cand.chainLen, cand.headOff);
    if (!slot)
        return false;
    uintptr_t head = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(slot), &head, sizeof(head)))
        return false;
    if (head && !(IsPtrValid(head) && is_heap_address(head)))
        return false;
    WalkResult after = head ? walk_cycle_from(head) : WalkResult{};
    bool same = after.count == walked.count;
    for (int i = 0; same && i < after.count; ++i)
    {
        if (!walked_contains(walked, after.connections[i]))
            same = false;
    }
    {
        static std::atomic<int> verifyLog{0};
        if (verifyLog.fetch_add(1, std::memory_order_relaxed) < 200)
            LOGF("Signals",
                 "verify kind=%d chainLen=%d c0=0x%llx c1=0x%llx headOff=0x%llx walked=%d after=%d slot=0x%llx ok=%d",
                 cand.kind, cand.chainLen, static_cast<unsigned long long>(cand.chain[0]),
                 static_cast<unsigned long long>(cand.chain[1]), static_cast<unsigned long long>(cand.headOff),
                 walked.count, after.count, static_cast<unsigned long long>(slot), same ? 1 : 0);
    }
    walk_clear(after);
    if (!same)
        return false;
    if (outSlot)
        *outSlot = slot;
    walk_clear(after);
    return true;
}

// SEH-safe walker output: POD only (WalkResult storage is manual, see
// walk_clear). Caller owns walked.connections and must walk_clear it.
struct SehWalkOutput
{
    WalkResult walked;
    bool ok;
};

static __declspec(noinline) SehWalkOutput seh_walk_fast(lua_State* L, uintptr_t key, uintptr_t* outSlot)
{
    SehWalkOutput out{};
    out.ok = false;
    __try
    {
        const uintptr_t ud = reinterpret_cast<uintptr_t>(lua_touserdata(L, 1));
        WalkResult walked{};
        uintptr_t slot = 0;
        if (try_fast_layout(ud, key, &walked, &slot))
        {
            walk_move(out.walked, walked);
            out.ok = true;
            if (outSlot)
                *outSlot = slot;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        out.ok = false;
    }
    return out;
}

static __declspec(noinline) SehWalkOutput seh_walk_safe(lua_State* L, uintptr_t sentinelUD)
{
    SehWalkOutput out{};
    out.ok = false;
    __try
    {
        std::uintptr_t sentinelBase = 0;
        signal_safe_read(reinterpret_cast<const void*>(sentinelUD), &sentinelBase, sizeof(sentinelBase));
        if (sentinelBase && IsPtrValid(sentinelBase))
        {
            out.walked = walk_connections_safe(sentinelBase);
            out.ok = true;
        }
        // walk_connections_safe returns by value (moved into out.walked)
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        out.ok = false;
    }
    return out;
}

int getconnectionsV2(lua_State* L)
{
    const uint64_t dbgEnterUs = gcv2NowUs();
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    const uint64_t dbgLockedUs = gcv2NowUs();
    const uint64_t dbgLockWaitUs = dbgLockedUs - dbgEnterUs;
    g_dbgGcvLockTotalUs.fetch_add(dbgLockWaitUs, std::memory_order_relaxed);
    luaL_checktype(L, 1, LUA_TUSERDATA);

    const char* typeName = luaL_typename(L, 1);
    if (strcmp(typeName, ("RBXScriptSignal")) != 0)
        luaL_typeerror(L, 1, ("RBXScriptSignal"));

    g_slot_sweep_failed.clear();

    static std::atomic<int> dbgLogCount{0};
    const uint64_t dbgStart = GetTickCount64();
    const uint64_t dbgTypeDoneUs = gcv2NowUs();
    g_dbgGcvTypeTotalUs.fetch_add(dbgTypeDoneUs - dbgLockedUs, std::memory_order_relaxed);
    const uintptr_t dbgKey = signal_class_key(reinterpret_cast<uintptr_t>(lua_touserdata(L, 1)));
    const bool dbgCanLog = dbgLogCount.load(std::memory_order_relaxed) < 300;
    g_dbgGcvKeyTotalUs.fetch_add(gcv2NowUs() - dbgTypeDoneUs, std::memory_order_relaxed);

    const uint64_t generation = Shared::StateGeneration.load();

    std::uintptr_t headSlotAddr = 0;
    const uint64_t dbgWalkStartUs = gcv2NowUs();
    SehWalkOutput walkResult = seh_walk_fast(L, dbgKey, &headSlotAddr);
    const uint64_t dbgFastUs = gcv2NowUs() - dbgWalkStartUs;
    g_dbgGcvWalkTotalUs.fetch_add(dbgFastUs, std::memory_order_relaxed);
    uint64_t dbgCalibUs = 0;
    uint64_t dbgCollectUs = 0;
    uint64_t dbgConnWalkUs = 0;
    uint64_t dbgDiscUs = 0;
    uint64_t dbgVerifyUs = 0;
    int dbgCandCount = 0;
    int dbgCandsTried = 0;

    if (!walkResult.ok)
    {
        const uint64_t dbgFbStartUs = gcv2NowUs();
        if (dbgCanLog)
        {
            dbgLogCount.fetch_add(1, std::memory_order_relaxed);
            LOGF("Signals", "gcv2 fallback key=0x%llx cache=%d attempts=%d", static_cast<unsigned long long>(dbgKey),
                 g_signalLayoutCount, g_signalCalibrateAttempts);
        }
        lua_getfield(L, 1, ("Connect"));
        lua_pushvalue(L, 1);
        lua_pushcfunction(L, conn_noop, ("getconn_stub"));

        if (lua_pcall(L, 2, 1, 0) != 0)
        {
            lua_pop(L, 1);
            lua_newtable(L);
            return 1;
        }

        const auto sentinelUD = lua_touserdata(L, -1);
        if (!sentinelUD)
        {
            lua_pop(L, 1);
            walk_clear(walkResult.walked);
            PushTrackedConnections(L, 1);
            return 1;
        }

        const uint64_t dbgConnWalkStartUs = gcv2NowUs();
        SehWalkOutput safeResult = seh_walk_safe(L, reinterpret_cast<uintptr_t>(sentinelUD));
        dbgConnWalkUs = gcv2NowUs() - dbgConnWalkStartUs;
        if (!safeResult.ok)
        {
            lua_getfield(L, -1, ("Disconnect"));
            lua_insert(L, -2);
            lua_pcall(L, 1, 0, 0);
            walk_clear(walkResult.walked);
            PushTrackedConnections(L, 1);
            return 1;
        }
        walk_move(walkResult.walked, safeResult.walked);
        walkResult.ok = safeResult.ok;

        const uintptr_t signalUd = reinterpret_cast<uintptr_t>(lua_touserdata(L, 1));

        std::uintptr_t sentinelBase = 0;
        signal_safe_read(sentinelUD, &sentinelBase, sizeof(sentinelBase));
        // The sentinel connection userdata is still on the stack here; the
        // Disconnect calls below consume it via insert/move, and any path
        // that skips them would leave it under the result table (which
        // then receives the first rawseti instead). Calibration paths all
        // disconnect; the else path below also disconnects.

        if (g_signalCalibrateAttempts < kSignalCalibrateBudget && sentinelBase &&
            (!signal_class_is_failed(dbgKey) || signal_class_retry_due(dbgKey)))
        {
            g_signalCalibrateAttempts++;
            bool storedLayout = false;
            HeadChainCandidate matched{};
            bool haveCandidate = false;

            // A known class whose list was just lazily created: reuse its layout.
            const uintptr_t key = dbgKey;
            for (int i = 0; i < g_signalLayoutCount && key; ++i)
            {
                const SignalLayoutEntry& layout = g_signalLayouts[i];
                if (layout.classKey != key)
                    continue;
                const uintptr_t slot =
                    resolve_head_slot(signalUd, layout.baseKind, layout.chain, layout.chainLen, layout.headOff);
                uintptr_t head = 0;
                if (slot && signal_safe_read(reinterpret_cast<void*>(slot), &head, sizeof(head)) &&
                    head == sentinelBase)
                {
                    matched.kind = layout.baseKind;
                    for (int j = 0; j < 4; ++j)
                        matched.chain[j] = layout.chain[j];
                    matched.chainLen = layout.chainLen;
                    matched.headOff = layout.headOff;
                    haveCandidate = true;
                }
                break;
            }

            HeadChainCandidate candidates[kMaxHeadCandidates]{};
            int candidateCount = 0;
            const uint64_t dbgCollectStartUs = gcv2NowUs();
            if (!haveCandidate)
                candidateCount = collect_head_candidates(signalUd, sentinelBase, candidates, kMaxHeadCandidates);
            dbgCollectUs = gcv2NowUs() - dbgCollectStartUs;
            dbgCandCount = candidateCount;
            if (dbgCanLog)
                LOGF("Signals", "gcv2 calib key=0x%llx have=%d cand=%d walked=%d collect_us=%llu connwalk_us=%llu",
                     static_cast<unsigned long long>(dbgKey), haveCandidate ? 1 : 0, candidateCount,
                     walkResult.walked.count, static_cast<unsigned long long>(dbgCollectUs),
                     static_cast<unsigned long long>(dbgConnWalkUs));

            const uint64_t dbgDiscStartUs = gcv2NowUs();
            lua_getfield(L, -1, ("Disconnect"));
            lua_insert(L, -2);
            lua_pcall(L, 1, 0, 0);
            dbgDiscUs = gcv2NowUs() - dbgDiscStartUs;

            const uint64_t dbgVerifyStartUs = gcv2NowUs();
            if (haveCandidate)
            {
                std::uintptr_t slot = 0;
                dbgCandsTried = 1;
                if (verify_candidate_after_disconnect(signalUd, matched, walkResult.walked, &slot))
                {
                    store_layout(dbgKey, matched);
                    storedLayout = true;
                    headSlotAddr = slot;
                }
            }
            else
            {
                for (int i = 0; i < candidateCount; ++i)
                {
                    std::uintptr_t slot = 0;
                    dbgCandsTried++;
                    if (!verify_candidate_after_disconnect(signalUd, candidates[i], walkResult.walked, &slot))
                        continue;
                    store_layout(dbgKey, candidates[i]);
                    storedLayout = true;
                    headSlotAddr = slot;
                    break;
                }
            }
            dbgVerifyUs = gcv2NowUs() - dbgVerifyStartUs;
            if (!storedLayout)
                mark_signal_class_failed_at(dbgKey, gcv2NowUs());
        }
        else
        {
            lua_getfield(L, -1, ("Disconnect"));
            lua_insert(L, -2);
            lua_pcall(L, 1, 0, 0);
        }
        dbgCalibUs = gcv2NowUs() - dbgFbStartUs;
    }

    const uint64_t dbgProxyStartUs = gcv2NowUs();
    g_dbgGcvPreTotalUs.fetch_add(dbgProxyStartUs - dbgEnterUs, std::memory_order_relaxed);

    lua_createtable(L, walkResult.walked.count, 0);
    int count = 1;
    refresh_connection_generation();
    const uint64_t dbgOwnStart = gcv2NowUs();
    const uintptr_t owningInstance = get_owning_bindable_instance(L, 1);
    g_dbgGcvOwnUs.fetch_add(gcv2NowUs() - dbgOwnStart, std::memory_order_relaxed);
    const bool haveTracked = !TrackedConnectionsByConn.empty();
    const bool haveExtraDisconnected = !g_extra_disconnected.empty();

    for (int i = 0; i < walkResult.walked.count; i++)
    {
        const uintptr_t signal = walkResult.walked.connections[i];
        const uint64_t dbgOnceStart = gcv2NowUs();
        const bool isOnce = connection_once_state(signal);
        const bool isDisc = !isOnce && haveExtraDisconnected && connection_is_disconnected(signal, L);
        g_dbgGcvOnceUs.fetch_add(gcv2NowUs() - dbgOnceStart, std::memory_order_relaxed);
        if (isOnce || isDisc)
            continue;

        const uint64_t dbgPushCallStart = gcv2NowUs();
        const bool pushed = push_connection_mt_safe(L, signal, owningInstance, headSlotAddr);
        g_dbgGcvPushCallUs.fetch_add(gcv2NowUs() - dbgPushCallStart, std::memory_order_relaxed);
        if (!pushed)
            continue;

        const uint64_t dbgTrackedStart = gcv2NowUs();
        if (haveTracked)
        {
            const auto tracked = TrackedConnectionsByConn.find(signal);
            if (tracked != TrackedConnectionsByConn.end() && tracked->second.Generation == generation &&
                tracked->second.OwnerGlobal == L->global)
            {
                lua_pushnumber(L, tracked->second.FunctionRef);
                lua_rawsetfield(L, -2, ("_TFR"));
                lua_pushnumber(L, tracked->second.ThreadRef);
                lua_rawsetfield(L, -2, ("_TTR"));
                if (auto* con = get_con_from_table(L, -1))
                    con->trackedRefs = true;
            }
        }
        g_dbgGcvTrackedUs.fetch_add(gcv2NowUs() - dbgTrackedStart, std::memory_order_relaxed);

        const uint64_t dbgSetiStart = gcv2NowUs();
        lua_rawseti(L, -2, count++);
        g_dbgGcvSetiUs.fetch_add(gcv2NowUs() - dbgSetiStart, std::memory_order_relaxed);
    }

    if (count == 1)
    {
        lua_pop(L, 1);
        PushTrackedConnections(L, 1);
    }

    {
        const uint64_t dbgNowUs = gcv2NowUs();
        const uint64_t dbgTotalUs = dbgNowUs - dbgEnterUs;
        const uint64_t dbgProxyUs = dbgNowUs - dbgProxyStartUs;
        g_dbgGcvProxyTotalUs.fetch_add(dbgProxyUs, std::memory_order_relaxed);
        static std::atomic<int> dbgDoneCount{0};
        if (dbgDoneCount.fetch_add(1, std::memory_order_relaxed) < 40)
            LOGF("Signals", "gcv2 done key=0x%llx walked=%d slot=%d us=%llu cache=%d",
                 static_cast<unsigned long long>(dbgKey), walkResult.walked.count, headSlotAddr ? 1 : 0,
                 static_cast<unsigned long long>(dbgTotalUs), g_signalLayoutCount);
        static std::atomic<int> dbgSlowCount{0};
        if (dbgTotalUs >= 20000 && dbgSlowCount.fetch_add(1, std::memory_order_relaxed) < 400)
            LOGF("Signals",
                 "gcv2 slow key=0x%llx us=%llu lock=%llu fast=%llu calib=%llu collect=%llu connwalk=%llu disc=%llu "
                 "verify=%llu proxy=%llu walked=%d cand=%d tried=%d slot=%d cache=%d",
                 static_cast<unsigned long long>(dbgKey), static_cast<unsigned long long>(dbgTotalUs),
                 static_cast<unsigned long long>(dbgLockWaitUs), static_cast<unsigned long long>(dbgFastUs),
                 static_cast<unsigned long long>(dbgCalibUs), static_cast<unsigned long long>(dbgCollectUs),
                 static_cast<unsigned long long>(dbgConnWalkUs), static_cast<unsigned long long>(dbgDiscUs),
                 static_cast<unsigned long long>(dbgVerifyUs), static_cast<unsigned long long>(dbgProxyUs),
                 walkResult.walked.count, dbgCandCount, dbgCandsTried, headSlotAddr ? 1 : 0, g_signalLayoutCount);
        static uint64_t statWindowStartUs = 0;
        static int statCalls = 0;
        static uint64_t statTotalUs = 0;
        static uint64_t statMaxUs = 0;
        static uint64_t statLockUs = 0;
        if (statWindowStartUs == 0)
            statWindowStartUs = dbgEnterUs;
        statCalls++;
        statTotalUs += dbgTotalUs;
        statLockUs += dbgLockWaitUs;
        if (dbgTotalUs > statMaxUs)
            statMaxUs = dbgTotalUs;
        if (dbgEnterUs - statWindowStartUs >= 2000000 || statCalls >= 2000)
        {
            LOGF("Signals",
                 "gcv2 stats calls=%d window_ms=%llu total_ms=%llu lock_ms=%llu max_us=%llu avg_us=%llu lastKey=0x%llx "
                 "cache=%d walked=%d metaHit=%d metaMiss=%d fnOk=%d fnMiss=%d "
                 "dispN=%llu dispFail=%llu dispArgs=%llu dispTbl=%llu dispMs=%llu copyMs=%llu "
                 "idxN=%llu idxMs=%llu idxFS=%llu idxFSms=%llu idxFn=%llu idxTh=%llu pushN=%llu pushMs=%llu "
                 "walkMs=%llu proxyMs=%llu ownMs=%llu onceMs=%llu pushCallMs=%llu slotMs=%llu trackedMs=%llu setiMs=%llu "
                 "preMs=%llu typeMs=%llu keyMs=%llu lockUs=%llu",
                 statCalls, static_cast<unsigned long long>((dbgEnterUs - statWindowStartUs) / 1000),
                 static_cast<unsigned long long>(statTotalUs / 1000), static_cast<unsigned long long>(statLockUs / 1000),
                 static_cast<unsigned long long>(statMaxUs),
                 static_cast<unsigned long long>(statTotalUs / static_cast<uint64_t>(statCalls)),
                 static_cast<unsigned long long>(dbgKey), g_signalLayoutCount, walkResult.walked.count,
                 g_metaHitCount.load(std::memory_order_relaxed), g_metaMissCount.load(std::memory_order_relaxed),
                 g_fnResolvedCount.load(std::memory_order_relaxed), g_fnMissCount.load(std::memory_order_relaxed),
                 g_dbgDispatchCalls.load(std::memory_order_relaxed), g_dbgDispatchFail.load(std::memory_order_relaxed),
                 g_dbgDispatchArgs.load(std::memory_order_relaxed), g_dbgDispatchTables.load(std::memory_order_relaxed),
                 g_dbgDispatchUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgDispatchCopyUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgIndexCalls.load(std::memory_order_relaxed), g_dbgIndexUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgIndexForeignCalls.load(std::memory_order_relaxed),
                 g_dbgIndexForeignUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgIndexFnCalls.load(std::memory_order_relaxed), g_dbgIndexThreadCalls.load(std::memory_order_relaxed),
                 g_dbgPushCalls.load(std::memory_order_relaxed), g_dbgPushUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgGcvWalkTotalUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgGcvProxyTotalUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgGcvOwnUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgGcvOnceUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgGcvPushCallUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgGcvSlotUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgGcvTrackedUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgGcvSetiUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgGcvPreTotalUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgGcvTypeTotalUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgGcvKeyTotalUs.load(std::memory_order_relaxed) / 1000,
                 g_dbgGcvLockTotalUs.load(std::memory_order_relaxed));
            statWindowStartUs = dbgEnterUs;
            statCalls = 0;
            statTotalUs = 0;
            statMaxUs = 0;
            statLockUs = 0;
        }
    }

    walk_clear(walkResult.walked);
    return 1;
}

static WalkResult find_list_reaching_sentinel(uintptr_t signalUd, uintptr_t sentinel)
{
    WalkResult out = {};
    out.count = 0;
    if (!signalUd || !sentinel)
        return out;

    for (int kind = 0; kind < kSignalBaseKinds; ++kind)
    {
        const uintptr_t base = resolve_signal_base(signalUd, kind);
        if (!base)
            continue;
        for (uintptr_t off = 0; off < 0x200; off += sizeof(uintptr_t))
        {
            uintptr_t head = 0;
            if (!signal_safe_read(reinterpret_cast<void*>(base + off), &head, sizeof(head)))
                break;
            if (!head || !IsPtrValid(head) || head == sentinel)
                continue;

            WalkResult candidate = walk_connections_fast(head);
            bool sawSentinel = false;
            for (int i = 0; i < candidate.count; ++i)
            {
                if (candidate.connections[i] == sentinel)
                {
                    sawSentinel = true;
                    break;
                }
            }
            if (sawSentinel)
            {
                for (int i = 0; i < candidate.count && out.count < WalkResult::kMaxWalk; ++i)
                {
                    if (candidate.connections[i] != sentinel && !out.append(candidate.connections[i]))
                        break;
                }
                walk_clear(candidate);
                if (out.count > 0)
                    return out;
            }
            else
            {
                walk_clear(candidate);
            }
        }
    }
    return out;
}

int getconnections(lua_State* L)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TUSERDATA);
    if (strcmp(luaL_typename(L, 1), ("RBXScriptSignal")) != 0)
        luaL_typeerror(L, 1, ("RBXScriptSignal"));

    g_slot_sweep_failed.clear();

    const uint64_t generation = Shared::StateGeneration.load();

    lua_getfield(L, 1, ("Connect"));
    if (!lua_isfunction(L, -1))
    {
        lua_pop(L, 1);
        luaL_error(L, ("Signal does not have 'Connect' method"));
    }

    lua_pushvalue(L, 1);
    lua_pushcfunction(L, conn_noop, ("getconnections_sentinel"));
    if (lua_pcall(L, 2, 1, 0) != LUA_OK)
    {
        const char* err = lua_tostring(L, -1);
        luaL_error(L, ("%s"), err ? err : ("Connect failed"));
    }

    void* ud = lua_touserdata(L, -1);
    if (!ud)
    {
        lua_pop(L, 1);
        luaL_error(L, ("Connect did not return a valid connection object"));
    }

    uintptr_t sentinel = 0;
    if (lua_type(L, -1) == LUA_TLIGHTUSERDATA)
        sentinel = reinterpret_cast<uintptr_t>(ud);
    else
        signal_safe_read(ud, &sentinel, sizeof(sentinel));

    if (!sentinel)
    {
        lua_getfield(L, -1, ("Disconnect"));
        if (lua_isfunction(L, -1))
        {
            lua_pushvalue(L, -2);
            lua_pcall(L, 1, 0, 0);
        }
        else
        {
            lua_pop(L, 2);
        }
        lua_newtable(L);
        return 1;
    }

    WalkResult walked = walk_connections_safe(sentinel);
    if (walked.count == 0)
    {
        walked = find_list_reaching_sentinel(reinterpret_cast<uintptr_t>(lua_touserdata(L, 1)), sentinel);
        if (walked.count == 0 && lua_type(L, -1) != LUA_TLIGHTUSERDATA && lua_objlen(L, -1) >= 24)
        {
            for (const uintptr_t udOff : {uintptr_t{0x08}, uintptr_t{0x10}})
            {
                uintptr_t altSentinel = 0;
                if (signal_safe_read(reinterpret_cast<uint8_t*>(ud) + udOff, &altSentinel, sizeof(altSentinel)) &&
                    altSentinel && IsPtrValid(altSentinel))
                {
                    walk_clear(walked);
        walked = walk_connections_safe(altSentinel);
                    if (walked.count == 0)
                        walked =
                            find_list_reaching_sentinel(reinterpret_cast<uintptr_t>(lua_touserdata(L, 1)), altSentinel);
                    if (walked.count > 0)
                        break;
                }
            }
        }
    }

    lua_getfield(L, -1, ("Disconnect"));
    if (lua_isfunction(L, -1))
    {
        lua_insert(L, -2);
        if (lua_pcall(L, 1, 0, 0) != LUA_OK)
            lua_pop(L, 1);
    }
    else
    {
        lua_pop(L, 2);
    }

    lua_createtable(L, walked.count, 0);
    int index = 1;
    for (int i = 0; i < walked.count; ++i)
    {
        const uintptr_t node = walked.connections[i];
        if (!node)
            continue;

        if (!push_connection_mt_safe(L, node))
            continue;

        lua_rawseti(L, -2, index++);
    }

    walk_clear(walked);
    return 1;
}

static bool is_foreign_state(lua_State* source, lua_State* target)
{
    if (!source || !target)
        return false;

    global_State* sourceGlobal = nullptr;
    global_State* targetGlobal = nullptr;
    return signal_safe_read(&source->global, &sourceGlobal, sizeof(sourceGlobal)) &&
           signal_safe_read(&target->global, &targetGlobal, sizeof(targetGlobal)) && sourceGlobal && targetGlobal &&
           sourceGlobal != targetGlobal;
}

// BindableEvent signals are backed by an owning Instance whose native Fire
// method dispatches to every engine connection, including connections owned by
// Actor/secondary Luau states. Executing a foreign Actor closure/thread through
// the module's linked Luau VM is unsafe (different VM/bytecode state) and
// crashes the client, so use the engine path whenever it is available.
static bool try_fire_bindable_event_native(lua_State* L, int signalIndex, int argCount)
{
    if (!L || !lua_isuserdata(L, signalIndex) || argCount < 1)
        return false;
    if (strcmp(luaL_typename(L, signalIndex), ("RBXScriptSignal")) != 0)
        return false;

    void* ud = lua_touserdata(L, signalIndex);
    if (!ud || lua_objlen(L, signalIndex) < sizeof(uintptr_t))
        return false;

    uintptr_t signalObject = 0;
    if (!signal_safe_read(ud, &signalObject, sizeof(signalObject)) || !signalObject || !IsPtrValid(signalObject))
        return false;

    uintptr_t owningInstance = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(signalObject + ClientOffsets::RemoteEvent::OwningInstance),
                          &owningInstance, sizeof(owningInstance)) ||
        !owningInstance || !IsPtrValid(owningInstance))
        return false;

    char className[128]{};
    if (!read_instance_class_name(owningInstance, className, sizeof(className)) ||
        strcmp(className, "BindableEvent") != 0)
        return false;

    const int top = lua_gettop(L);
    // InstanceBridge::Push takes a shared_ptr slot (raw pointer + control block);
    // a null control block yields a non-owning wrapper safe for this call.
    InstanceSharedPtrSlot owningSlot{reinterpret_cast<void*>(owningInstance), nullptr};
    Roblox::PushInstance(L, &owningSlot);
    if (!lua_isuserdata(L, -1))
    {
        lua_settop(L, top);
        return false;
    }

    lua_getfield(L, -1, ("Fire"));
    if (!lua_isfunction(L, -1))
    {
        lua_settop(L, top);
        return false;
    }

    lua_pushvalue(L, -2); // self
    for (int i = 2; i <= argCount; ++i)
        lua_pushvalue(L, i);

    const int status = lua_pcall(L, argCount, 0, 0);
    if (status != LUA_OK)
    {
        const char* error = lua_tostring(L, -1);
        LOGF("Signals", "BindableEvent:Fire failed: %s", error ? error : "unknown error");
    }
    lua_settop(L, top);
    return true;
}

static int firesignal_impl(lua_State* L, bool respectEnabled)
{
    std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
    luaL_checktype(L, 1, LUA_TUSERDATA);
    if (strcmp(luaL_typename(L, 1), ("RBXScriptSignal")) != 0)
        luaL_typeerror(L, 1, ("RBXScriptSignal"));

    const int argCount = lua_gettop(L);

    getconnections(L);
    const int conns_idx = lua_gettop(L);

    if (!lua_istable(L, conns_idx))
    {
        lua_pop(L, 1);
        try_fire_bindable_event_native(L, 1, argCount);
        return 0;
    }

    int fired = 0;
    bool sawForeignState = false;
    lua_pushnil(L);
    while (lua_next(L, conns_idx))
    {
        auto* con = lua_istable(L, -1) ? get_con_from_table(L, -1) : nullptr;
        if (con && con->connection && !connection_proxy_live(con, L))
        {
            lua_pop(L, 1);
            continue;
        }
        if (respectEnabled && con && con->connection && !con_enabled(con, L))
        {
            lua_pop(L, 1);
            continue;
        }
        if (con && con->connection && connection_once_state(con->connection, false))
        {
            lua_pop(L, 1);
            continue;
        }
        if (con && con->connection)
        {
            const uintptr_t weakRef = con->weakIdentity ? con->weakIdentity : get_weak_object_ptr(con->connection, L);
            lua_State* owner = weakRef ? get_connection_thread(weakRef) : nullptr;
            if (owner && is_foreign_state(L, owner))
            {
                if (dispatch_foreign_connection(L, con, owner, 2, argCount - 1, false))
                    fired++;
                else
                    sawForeignState = true;
                lua_pop(L, 1);
                continue;
            }

            Closure* function = weakRef ? get_connection_function(weakRef, L, con->connection) : nullptr;
            // A Wait slot yields a resolvable closure through the generic
            // weak-object path too; it must still take the resume branch.
            if (is_known_wait_slot(con->connection))
                function = nullptr;
            if (!function)
            {
                lua_State* waiting = get_wait_thread(con->connection);
                if (waiting && waiting != L && lua_status(waiting) == LUA_YIELD)
                {
                    if (is_foreign_state(L, waiting))
                    {
                        if (dispatch_foreign_connection(L, con, waiting, 2, argCount - 1, false))
                            fired++;
                        else
                            sawForeignState = true;
                        lua_pop(L, 1);
                        continue;
                    }

                    set_enabled(con, 0, L);
                    con->IsValid = false;
                    setthvalue(L, L->top, waiting);
                    incr_top(L);
                    spawn_signal_callback(L, -1, 2, argCount - 1);
                    lua_pop(L, 1);
                    g_fired_connections.insert(con->connection);
                    fired++;
                    lua_pop(L, 1);
                    continue;
                }
            }
        }

        lua_getfield(L, -1, ("Function"));
        bool hasFunction = !lua_isnil(L, -1) && lua_isfunction(L, -1);
        lua_pop(L, 1);

        if (hasFunction)
        {
            lua_getfield(L, -1, ("Fire"));
            if (lua_isfunction(L, -1))
            {
                lua_pushvalue(L, -2);
                for (int i = 2; i <= argCount; i++)
                    lua_pushvalue(L, i);
                if (lua_pcall(L, argCount, 0, 0) != LUA_OK)
                    lua_pop(L, 1);
                else {
                    // conn_fire already retires Once via connection_once_state
                    // before invoking; drop the proxy afterwards so the loop
                    // cannot re-fire it in this same pass.
                    if (con && con->connection && connection_once_state(con->connection, false))
                    {
                        con->IsValid = false;
                    }
                    fired++;
                }
            }
            else
            {
                lua_pop(L, 1);
            }
        }
        else
        {
            lua_getfield(L, -1, ("Thread"));
            if (lua_isthread(L, -1))
            {
                lua_State* co = lua_tothread(L, -1);
                if (co && co != L && lua_status(co) == LUA_YIELD)
                {
                    lua_rawcheckstack(co, argCount);
                    for (int i = 2; i <= argCount; i++)
                    {
                        lua_pushvalue(L, i);
                        lua_xmove(L, co, 1);
                    }
                    lua_resume(co, L, argCount - 1);
                    if (con && con->connection)
                    {
                        set_enabled(con, 0, L);
                        con->IsValid = false;
                        g_fired_connections.insert(con->connection);
                    }
                    fired++;
                }
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
    }

    lua_pop(L, 1);
    if (fired == 0 || sawForeignState)
        try_fire_bindable_event_native(L, 1, argCount);
    return 0;
}

int firesignal(lua_State* L)
{
    return firesignal_impl(L, false);
}

int getconnection(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TUSERDATA);
    const int index = luaL_checkinteger(L, 2);
    if (index < 1)
    {
        lua_pushnil(L);
        return 1;
    }

    getconnections(L);
    lua_rawgeti(L, -1, index);
    lua_remove(L, -2);
    return 1;
}

int setproximitypromptduration(lua_State* L)
{

    if (!lua_isuserdata(L, 1) || !lua_isnumber(L, 2))
        return 0;

    lua_getfield(L, 1, ("ClassName"));
    const char* cn = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
    lua_pop(L, 1);

    if (!cn || strcmp(cn, ("ProximityPrompt")) != 0)
        return 0;

    double duration = lua_tonumber(L, 2);
    lua_pushnumber(L, duration);
    lua_setfield(L, 1, ("HoldDuration"));

    return 0;
}

int getproximitypromptduration(lua_State* L)
{

    if (!lua_isuserdata(L, 1))
    {
        lua_pushnumber(L, 0);
        return 1;
    }

    lua_getfield(L, 1, ("ClassName"));
    const char* cn = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
    lua_pop(L, 1);

    if (!cn || strcmp(cn, ("ProximityPrompt")) != 0)
    {
        lua_pushnumber(L, 0);
        return 1;
    }

    lua_getfield(L, 1, ("HoldDuration"));
    if (!lua_isnumber(L, -1))
    {
        lua_pop(L, 1);
        lua_pushnumber(L, 0);
        return 1;
    }

    return 1;
}

namespace Roadblocks
{
struct YieldState
{
    uintptr_t State;
    uintptr_t TimeUsed;
    uintptr_t Useless;
};

struct YieldingLuaThread
{
    char Pad0[0x28];
    lua_State* L;
};

enum class GameLoadedState : int32_t
{
    Uninitialized = 0,
    Loading = 15,
    Loaded = 31,
};

enum MessageType
{
    Output = 0,
    Info = 1,
    Warning = 2,
    Error = 3
};

struct TypeHolder
{
    void (*construct)(const char*, char*);
    void (*moveConstruct)(char*, char*);
    void (*destruct)(char*);
};

struct RobloxType
{
    uintptr_t* virtualTable;
    std::string* name;
    uintptr_t paddingZero[4];
    int typeIdentifier;
    uintptr_t paddingOne[2];
};

struct Variant
{
    struct Storage
    {
        const TypeHolder* holder;
        const char data[64];
    };

    const RobloxType* type;
    Storage value;
};

enum class EventTargetInclusion : int32_t
{
    OnlyTarget = 0,
    ExcludeTarget = 1
};

inline constexpr auto only_target = EventTargetInclusion::OnlyTarget;

struct SystemAddress
{
    struct PeerIdentifier
    {
        unsigned int peerIdentifier;
    };

    PeerIdentifier remoteIdentifier;
};

struct RemoteEventInvocationTargetOptions
{
    const SystemAddress* target;
    EventTargetInclusion isExcludeTarget;
};
} // namespace Roadblocks

inline bool IsPointerValid(const void* ptr, size_t size = 1)
{
    if (!ptr)
        return false;
    MEMORY_BASIC_INFORMATION buffer{};
    SIZE_T read = VirtualQuery(ptr, &buffer, sizeof(buffer));
    if (read != sizeof(buffer))
        return false;
    if (buffer.State != MEM_COMMIT)
        return false;
    if ((buffer.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
        return false;
    const DWORD valid_prot = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                             PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((buffer.Protect & valid_prot) == 0)
        return false;
    const uintptr_t region_start = reinterpret_cast<uintptr_t>(buffer.BaseAddress);
    const uintptr_t region_end = region_start + buffer.RegionSize;
    const uintptr_t ptr_value = reinterpret_cast<uintptr_t>(ptr);
    return ptr_value >= region_start && ptr_value + size <= region_end;
}

inline bool IsPointerValid(uintptr_t address, size_t size = 1)
{
    return IsPointerValid(reinterpret_cast<const void*>(address), size);
}

// Defined further down; replicatesignal needs them before their bodies.
static bool read_instance_class_name(uintptr_t instance, char* out, size_t outSize);
static bool IsReplicableClass(const char* className);
static bool IsReplicableEvent(const char* className, const char* eventName);
static bool ResolveSignalEventName(lua_State* L, int index, char* out, size_t outSize);

int replicatesignal(lua_State* luaState)
{

    luaL_checktype(luaState, 1, LUA_TUSERDATA);

    if (strcmp(luaL_typename(luaState, 1), ("RBXScriptSignal")) != 0)
        luaL_typeerror(luaState, 1, ("RBXScriptSignal"));

    {
        // Only whitelisted (class, event) pairs can be raised from the
        // client, same check as cansignalreplicate.
        const uintptr_t probeEvent = *static_cast<uintptr_t*>(lua_touserdata(luaState, 1));
        uintptr_t probeOwner = 0;
        char probeClass[128] = {};
        char probeEventName[128] = {};
        if (!probeEvent || !IsPointerValid(probeEvent) ||
            !signal_safe_read(reinterpret_cast<void*>(probeEvent + ClientOffsets::RemoteEvent::OwningInstance),
                              &probeOwner, sizeof(probeOwner)) ||
            !probeOwner || !IsPointerValid(probeOwner) ||
            !read_instance_class_name(probeOwner, probeClass, sizeof(probeClass)) ||
            !ResolveSignalEventName(luaState, 1, probeEventName, sizeof(probeEventName)))
            luaL_error(luaState, ("signal cannot be replicated"));

        if (!IsReplicableEvent(probeClass, probeEventName))
        {
            LOGF("Signals", "replicatesignal rejected class='%s' event='%s'", probeClass, probeEventName);
            luaL_error(luaState, ("signal cannot be replicated"));
        }
    }

    const uintptr_t eventInstance = *static_cast<uintptr_t*>(lua_touserdata(luaState, 1));
    const uintptr_t descriptor = *reinterpret_cast<uintptr_t*>(eventInstance);
    const uintptr_t signature =
        *reinterpret_cast<uintptr_t*>(descriptor + ClientOffsets::RemoteEvent::SignatureFromDescriptor);
    uintptr_t signatureEnd = 0;
    signal_safe_read(reinterpret_cast<void*>(descriptor + ClientOffsets::RemoteEvent::SignatureFromDescriptor + 0x8),
                     &signatureEnd, sizeof(signatureEnd));

    std::vector<Roadblocks::RobloxType*> parameterTypes;

    if (signature && signatureEnd > signature)
    {
        for (uintptr_t current = signature + ClientOffsets::RemoteEvent::SignatureTypesStart;
             current < signatureEnd && parameterTypes.size() < 64;
             current += ClientOffsets::RemoteEvent::SignatureTypeStride)
        {
            if (!IsPointerValid(reinterpret_cast<uintptr_t*>(current)))
                break;

            uintptr_t typePtr = *reinterpret_cast<uintptr_t*>(current);

            if (!typePtr || !IsPointerValid(reinterpret_cast<uintptr_t*>(typePtr)))
                break;

            parameterTypes.push_back(reinterpret_cast<Roadblocks::RobloxType*>(typePtr));
        }
    }

    const int providedArgs = lua_gettop(luaState) - 1;
    if (providedArgs < static_cast<int>(parameterTypes.size()))
        luaL_error(luaState, ("missing argument #%d to 'replicatesignal'"), providedArgs + 1);

    if (lua_gettop(luaState) > static_cast<int>(parameterTypes.size() + 1))
        lua_settop(luaState, static_cast<int>(parameterTypes.size() + 1));

    std::vector<Roadblocks::Variant> argumentValues;
    argumentValues.reserve(parameterTypes.size());

    int currentArg = 2;

    for (const auto* engineType : parameterTypes)
    {
        Roadblocks::Variant value{};
        Roblox::CastArgs(luaState, currentArg, &value, true, 0);

        if (!value.type || value.type->typeIdentifier != engineType->typeIdentifier)
        {
            switch (engineType->typeIdentifier)
            {
            case 2:
                if (!lua_isnumber(luaState, currentArg))
                    luaL_typeerror(luaState, currentArg, ("number"));
                value.type = engineType;
                *reinterpret_cast<int32_t*>(const_cast<char*>(value.value.data)) =
                    static_cast<int32_t>(lua_tonumber(luaState, currentArg));
                break;
            case 3:
                if (!lua_isnumber(luaState, currentArg))
                    luaL_typeerror(luaState, currentArg, ("number"));
                value.type = engineType;
                *reinterpret_cast<int64_t*>(const_cast<char*>(value.value.data)) =
                    llround(lua_tonumber(luaState, currentArg));
                break;
            case 4:
                if (!lua_isnumber(luaState, currentArg))
                    luaL_typeerror(luaState, currentArg, ("number"));
                value.type = engineType;
                *reinterpret_cast<float*>(const_cast<char*>(value.value.data)) =
                    static_cast<float>(lua_tonumber(luaState, currentArg));
                break;
            default:
                luaL_argerror(luaState, currentArg, ("invalid argument type"));
                break;
            }
        }

        argumentValues.push_back(value);
        ++currentArg;
    }

    Roadblocks::RemoteEventInvocationTargetOptions options{};
    options.target = nullptr;
    options.isExcludeTarget = Roadblocks::EventTargetInclusion::OnlyTarget;

    uintptr_t owningInstance = 0;
    uintptr_t owningVTable = 0;
    uintptr_t raisePtr = 0;
    if (!IsPointerValid(eventInstance) ||
        !signal_safe_read(reinterpret_cast<void*>(eventInstance + 0x18), &owningInstance, sizeof(owningInstance)) ||
        !IsPointerValid(owningInstance) ||
        !signal_safe_read(reinterpret_cast<void*>(owningInstance), &owningVTable, sizeof(owningVTable)) ||
        !IsPointerValid(owningVTable + 0x18) ||
        !signal_safe_read(reinterpret_cast<void*>(owningVTable + 0x18), &raisePtr, sizeof(raisePtr)) || !raisePtr)
        luaL_error(luaState, ("signal could not be raised"));

    const auto raiseEventInvocation =
        reinterpret_cast<void (*)(uintptr_t*, uintptr_t*, std::vector<Roadblocks::Variant>*,
                                  Roadblocks::RemoteEventInvocationTargetOptions*)>(raisePtr);

    raiseEventInvocation(reinterpret_cast<uintptr_t*>(owningInstance), reinterpret_cast<uintptr_t*>(descriptor),
                         &argumentValues, &options);

    return 0;
}

static void dispatch_touch_signal(lua_State* L, int ownerIndex, int otherIndex, const char* signalName)
{
    ownerIndex = lua_absindex(L, ownerIndex);
    otherIndex = lua_absindex(L, otherIndex);

    const int originalTop = lua_gettop(L);

    lua_getfield(L, ownerIndex, signalName);
    if (lua_isnil(L, -1))
    {
        lua_settop(L, originalTop);
        return;
    }

    // signal is now at top of L; push other instance as arg
    lua_pushvalue(L, otherIndex);

    // Stack: [... signal, other] ÔÇö firesignal(L) expects L[1]=signal, L[2..]=args
    // We need to call firesignal with signal at index (originalTop+1)
    // Temporarily set base so index 1 = signal
    lua_State* co = lua_newthread(L);
    lua_pushvalue(L, originalTop + 1); // signal
    lua_xmove(L, co, 1);
    lua_pushvalue(L, originalTop + 2); // other instance
    lua_xmove(L, co, 1);
    lua_settop(L, originalTop);

    firesignal(co);
}

int firetouchinterest(lua_State* LS)
{
    luaL_checktype(LS, 1, LUA_TUSERDATA);
    luaL_checktype(LS, 2, LUA_TUSERDATA);

    auto checkBasePart = [LS](int idx)
    {
        const char* tn = luaL_typename(LS, idx);
        if (!tn || strcmp(tn, "Instance") != 0)
            luaL_argerror(LS, idx, ("Expected an Instance"));
        lua_getfield(LS, idx, ("IsA"));
        lua_pushvalue(LS, idx);
        lua_pushstring(LS, ("BasePart"));
        lua_call(LS, 2, 1);
        const bool ok = lua_toboolean(LS, -1) != 0;
        lua_pop(LS, 1);
        if (!ok)
            luaL_argerror(LS, idx, ("Expected a BasePart"));
    };
    checkBasePart(1);
    checkBasePart(2);

    uintptr_t BasePart = *reinterpret_cast<uintptr_t*>(lua_touserdata(LS, 1));
    uintptr_t BasePartTouch = *reinterpret_cast<uintptr_t*>(lua_touserdata(LS, 2));

    static std::mutex s_touchMutex;
    static std::unordered_set<uint64_t> s_activeTouches;
    const uint64_t pairKey =
        (BasePart < BasePartTouch)
            ? (static_cast<uint64_t>(BasePart) ^ (static_cast<uint64_t>(BasePartTouch) * 0x9e3779b97f4a7c15ULL))
            : (static_cast<uint64_t>(BasePartTouch) ^ (static_cast<uint64_t>(BasePart) * 0x9e3779b97f4a7c15ULL));

    int Toggle = 0;
    if (lua_isboolean(LS, 3))
    {
        Toggle = lua_toboolean(LS, 3) ? 1 : 0;
        std::lock_guard<std::mutex> lock(s_touchMutex);
        if (Toggle == 0)
            s_activeTouches.insert(pairKey);
        else
            s_activeTouches.erase(pairKey);
    }
    else if (lua_isnumber(LS, 3))
    {
        Toggle = (int)lua_tonumber(LS, 3);
        std::lock_guard<std::mutex> lock(s_touchMutex);
        if (Toggle == 0)
            s_activeTouches.insert(pairKey);
        else
            s_activeTouches.erase(pairKey);
    }
    else if (lua_isnoneornil(LS, 3))
    {
        Toggle = 0;
        std::lock_guard<std::mutex> lock(s_touchMutex);
        s_activeTouches.insert(pairKey);
    }

    const char* sigName = Toggle == 0 ? ("Touched") : ("TouchEnded");
    bool firedViaEngine = false;
    if (BasePart && BasePartTouch)
    {
        uintptr_t Touch1 = 0;
        uintptr_t Touch2 = 0;
        signal_safe_read(reinterpret_cast<void*>(BasePart + ClientOffsets::BasePart::Primitive), &Touch1,
                         sizeof(Touch1));
        signal_safe_read(reinterpret_cast<void*>(BasePartTouch + ClientOffsets::BasePart::Primitive), &Touch2,
                         sizeof(Touch2));

        if (Touch1 && Touch2)
        {
            uintptr_t Overlap = 0;
            signal_safe_read(reinterpret_cast<void*>(Touch1 + ClientOffsets::BasePart::PrimitiveStructure::Overlap),
                             &Overlap, sizeof(Overlap));
            if (Overlap)
            {
                // The engine fires Touched synchronously but delivers
                // TouchEnded on the next scheduler tick. Dispatching the
                // fallback signals here too would fire every event twice, so
                // only use the Lua-side fallback when the native call cannot
                // be issued at all (missing world/overlap).
                Roblox::FireTouchInterest(Overlap, Touch1, Touch2, Toggle != 0, true);
                firedViaEngine = true;
            }
        }
    }

    if (!firedViaEngine)
    {
        dispatch_touch_signal(LS, 1, 2, sigName);
        dispatch_touch_signal(LS, 2, 1, sigName);
    }

    return 0;
}

int getsignalwhitelist(lua_State* L)
{
    lua_newtable(L);
    int idx = 1;

    struct WL
    {
        const char* event;
        const char* parent;
    };
    static const WL kWhitelist[] = {
        {"Kill", "Player"},
        {"Died", "Humanoid"},
        {"MouseWheelForward", "GuiObject"},
        {"MouseWheelBackward", "GuiObject"},
        {"MouseButton1Click", "GuiButton"},
        {"MouseButton1Down", "GuiButton"},
        {"MouseButton1Up", "GuiButton"},
        {"MouseActionReplicated", "ClickDetector"},
        {"TriggeredActionReplicated", "ProximityPrompt"},
        {"MouseClick", "ClickDetector"},
        {"RightMouseClick", "ClickDetector"},
        {"Triggered", "ProximityPrompt"},
        {"TriggerEnded", "ProximityPrompt"},
        {"Activated", "Tool"},
        {"Deactivated", "Tool"},
        {"Equipped", "Tool"},
        {"Unequipped", "Tool"},
        {"OnServerEvent", "RemoteEvent"},
    };
    for (const auto& entry : kWhitelist)
    {
        lua_newtable(L);
        lua_pushstring(L, entry.event);
        lua_setfield(L, -2, ("Event"));
        lua_pushstring(L, entry.parent);
        lua_setfield(L, -2, ("Parent"));
        lua_rawseti(L, -2, idx++);
    }

    return 1;
}

static const char* GetRobloxTypeName(int typeIdentifier)
{
    switch (typeIdentifier)
    {
    case 1:
        return ("string");
    case 2:
        return ("bool");
    case 3:
        return ("int");
    case 4:
        return ("float");
    case 5:
        return ("double");
    case 6:
        return ("UDim");
    case 7:
        return ("UDim2");
    case 8:
        return ("BrickColor");
    case 9:
        return ("Color3");
    case 10:
        return ("Vector2");
    case 11:
        return ("Vector3");
    case 12:
        return ("CFrame");
    case 13:
        return ("Ray");
    case 14:
        return ("Enum");
    case 15:
        return ("Axes");
    case 16:
        return ("Faces");
    case 17:
        return ("Instance");
    case 18:
        return ("Dictionary");
    case 19:
        return ("Array");
    case 20:
        return ("NumberSequence");
    case 21:
        return ("NumberSequenceKeypoint");
    case 22:
        return ("ColorSequence");
    case 23:
        return ("ColorSequenceKeypoint");
    case 24:
        return ("NumberRange");
    case 25:
        return ("Rect");
    case 26:
        return ("Region3");
    case 27:
        return ("Region3int16");
    case 28:
        return ("Vector2int16");
    case 29:
        return ("Vector3int16");
    case 30:
        return ("PhysicalProperties");
    case 31:
        return ("DockWidgetPluginGuiInfo");
    case 32:
        return ("NumberSequenceKeypoint");
    case 33:
        return ("rotation");
    case 34:
        return ("PathWaypoint");
    case 35:
        return ("TweenInfo");
    case 36:
        return ("RaycastParams");
    case 37:
        return ("Color3uint8");
    case 38:
        return ("UniqueId");
    case 39:
        return ("Font");
    default:
        return ("Unknown");
    }
}

static bool read_engine_string(uintptr_t stringObject, char* out, size_t outSize)
{
    if (!stringObject || !IsPointerValid(stringObject, 0x20))
        return false;

    size_t length = 0;
    size_t capacity = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(stringObject + 0x10), &length, sizeof(length)) ||
        !signal_safe_read(reinterpret_cast<void*>(stringObject + 0x18), &capacity, sizeof(capacity)))
        return false;

    if (length == 0 || length >= outSize || capacity < length)
        return false;

    uintptr_t data = stringObject;
    if (capacity >= 16)
    {
        if (!signal_safe_read(reinterpret_cast<void*>(stringObject), &data, sizeof(data)) || !data ||
            !IsPointerValid(data, length))
            return false;
    }

    if (!signal_safe_read(reinterpret_cast<void*>(data), out, length))
        return false;
    out[length] = '\0';
    return out[0] != '\0';
}

static bool read_instance_class_name(uintptr_t instance, char* out, size_t outSize)
{
    uintptr_t classDescriptor = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(instance + Offsets::Instance::ClassDescriptor), &classDescriptor,
                          sizeof(classDescriptor)) ||
        !classDescriptor || !IsPointerValid(classDescriptor))
        return false;

    uintptr_t nameString = 0;
    signal_safe_read(reinterpret_cast<void*>(classDescriptor + Offsets::Instance::ClassName), &nameString,
                     sizeof(nameString));

    return read_engine_string(nameString, out, outSize) ||
           read_engine_string(classDescriptor + Offsets::Instance::ClassName, out, outSize);
}

// Events the client is allowed to raise by itself, keyed by owning class.
// A class-only check is wrong: TextButton.Activated is client-local while
// TextButton.MouseButton1Click replicates, and Tool.Activated replicates.
// The owning class reported for inherited events is the instance class
// (Frame for GuiObject events), so GuiButton/GuiObject class names are
// listed alongside the concrete ones.
struct ReplicableEvent
{
    const char* klass;
    const char* event;
};

static const ReplicableEvent kReplicableEvents[] = {
    // RemoteEvent / RemoteFunction family
    {"RemoteEvent", "OnServerEvent"},
    {"UnreliableRemoteEvent", "OnServerEvent"},
    {"RemoteFunction", "OnServerEvent"},
    {"UnvalidatedRemoteEvent", "OnServerEvent"},
    // Tool
    {"Tool", "Activated"},
    {"Tool", "Deactivated"},
    {"Tool", "Equipped"},
    {"Tool", "Unequipped"},
    // ClickDetector / ProximityPrompt
    {"ClickDetector", "MouseClick"},
    {"ClickDetector", "RightMouseClick"},
    {"ClickDetector", "MouseHoverEnter"},
    {"ClickDetector", "MouseHoverLeave"},
    {"ClickDetector", "MouseActionReplicated"},
    {"ProximityPrompt", "Triggered"},
    {"ProximityPrompt", "TriggerEnded"},
    {"ProximityPrompt", "TriggeredActionReplicated"},
    // Player / Humanoid
    {"Player", "Kill"},
    {"Humanoid", "Died"},
    // GuiButton (TextButton/ImageButton/Frame instances)
    {"TextButton", "MouseButton1Click"},
    {"TextButton", "MouseButton1Down"},
    {"TextButton", "MouseButton1Up"},
    {"ImageButton", "MouseButton1Click"},
    {"ImageButton", "MouseButton1Down"},
    {"ImageButton", "MouseButton1Up"},
    {"GuiButton", "MouseButton1Click"},
    {"GuiButton", "MouseButton1Down"},
    {"GuiButton", "MouseButton1Up"},
    {"GuiButton", "MouseEnter"},
    {"GuiButton", "MouseLeave"},
    // GuiObject
    {"Frame", "MouseWheelForward"},
    {"Frame", "MouseWheelBackward"},
    {"ScrollingFrame", "MouseWheelForward"},
    {"ScrollingFrame", "MouseWheelBackward"},
    {"GuiObject", "MouseWheelForward"},
    {"GuiObject", "MouseWheelBackward"},
    {"TextBox", "MouseWheelForward"},
    // Handles
    {"ArcHandles", "MouseDrag"},
    {"Handles", "MouseDrag"},
};

static bool IsReplicableEvent(const char* className, const char* eventName)
{
    if (!className || !eventName)
        return false;
    for (const auto& entry : kReplicableEvents)
    {
        if (strcmp(className, entry.klass) == 0 && strcmp(eventName, entry.event) == 0)
            return true;
    }
    return false;
}

// Kept for internal callers that only have the class: an event replicates
// when any entry exists for that class. Public cansignalreplicate uses the
// (class, event) check above.
static bool IsReplicableClass(const char* className)
{
    if (!className)
        return false;
    for (const auto& entry : kReplicableEvents)
    {
        if (strcmp(className, entry.klass) == 0)
            return true;
    }
    return false;
}

static bool ResolveSignalEventName(lua_State* L, int index, char* out, size_t outSize)
{
    if (!out || outSize < 2)
        return false;
    out[0] = '\0';
    lua_pushvalue(L, index);
    const char* text = luaL_tolstring(L, -1, nullptr);
    if (!text)
    {
        lua_pop(L, 1);
        return false;
    }
    const char* name = text;
    if (strncmp(name, "Signal ", 7) == 0)
        name += 7;
    strncpy(out, name, outSize - 1);
    out[outSize - 1] = '\0';
    lua_pop(L, 1);
    return out[0] != '\0';
}

int cansignalreplicate(lua_State* L)
{

    if (!lua_isuserdata(L, 1))
    {
        lua_pushboolean(L, false);
        return 1;
    }

    if (strcmp(luaL_typename(L, 1), ("RBXScriptSignal")) != 0)
    {
        lua_pushboolean(L, false);
        return 1;
    }

    __try
    {
        uintptr_t userdata = reinterpret_cast<uintptr_t>(lua_touserdata(L, 1));
        uintptr_t eventInstance = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(userdata), &eventInstance, sizeof(eventInstance)) ||
            !eventInstance || !IsPointerValid(eventInstance))
        {
            lua_pushboolean(L, false);
            return 1;
        }

        uintptr_t owningInstance = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(eventInstance + ClientOffsets::RemoteEvent::OwningInstance),
                              &owningInstance, sizeof(owningInstance)) ||
            !owningInstance || !IsPointerValid(owningInstance))
        {
            lua_pushboolean(L, false);
            return 1;
        }

        char className[128] = {};
        if (!read_instance_class_name(owningInstance, className, sizeof(className)))
        {
            lua_pushboolean(L, false);
            return 1;
        }

        char eventName[128] = {};
        const bool canReplicate =
            ResolveSignalEventName(L, 1, eventName, sizeof(eventName)) && IsReplicableEvent(className, eventName);
        lua_pushboolean(L, canReplicate ? 1 : 0);
        return 1;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        lua_pushboolean(L, false);
        return 1;
    }
}

static bool ReadSignalDescriptor(lua_State* L, int index, uintptr_t& outEventInstance, uintptr_t& outDescriptor,
                                 uintptr_t& outSignature, uintptr_t& outSignatureEnd)
{
    if (!lua_isuserdata(L, index))
        return false;

    uintptr_t userdata = reinterpret_cast<uintptr_t>(lua_touserdata(L, index));

    uintptr_t eventInstance = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(userdata), &eventInstance, sizeof(eventInstance)))
        return false;
    if (!eventInstance || !IsPointerValid(eventInstance))
        return false;

    uintptr_t descriptor = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(eventInstance), &descriptor, sizeof(descriptor)))
        return false;
    if (!descriptor || !IsPointerValid(descriptor))
        return false;

    uintptr_t signature = 0, signatureEnd = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(descriptor + ClientOffsets::RemoteEvent::SignatureFromDescriptor),
                          &signature, sizeof(signature)))
        return false;
    if (!signal_safe_read(
            reinterpret_cast<void*>(descriptor + ClientOffsets::RemoteEvent::SignatureFromDescriptor + 0x8),
            &signatureEnd, sizeof(signatureEnd)))
        return false;
    if (!signature || !IsPointerValid(signature) || signatureEnd < signature)
        return false;

    outEventInstance = eventInstance;
    outDescriptor = descriptor;
    outSignature = signature;
    outSignatureEnd = signatureEnd;
    return true;
}

// Roblox stores argument names and type class names as MSVC std::string
// objects: 16-byte inline buffer, size at +0x10, capacity at +0x18, and a
// heap pointer at +0x00 once the capacity is above 15.
static bool read_msvc_string_at(uintptr_t stringObject, char* out, size_t cap)
{
    if (!stringObject || !IsPointerValid(stringObject) || cap < 2)
        return false;

    uint64_t size = 0;
    if (!signal_safe_read(reinterpret_cast<void*>(stringObject + 0x10), &size, sizeof(size)))
        return false;
    if (size == 0 || size >= cap)
        size = cap - 1;

    uintptr_t data = stringObject;
    if (size > 15)
    {
        if (!signal_safe_read(reinterpret_cast<void*>(stringObject), &data, sizeof(data)))
            return false;
        if (!data || !IsPointerValid(data))
            return false;
    }

    if (!signal_safe_read(reinterpret_cast<void*>(data), out, static_cast<size_t>(size)))
        return false;
    out[size] = '\0';
    return out[0] != '\0';
}

// Argument descriptor -> (name, class name). Madium's getsignalarguments
// reads them from +0x08 and +0x30, which is what the engine actually uses;
// reading the int at +0x30 turned every type into garbage such as
// BrickColor for Touched's BasePart argument.
static bool read_signal_argument(const uintptr_t typePtr, char* nameOut, size_t nameCap, char* classOut,
                                 size_t classCap)
{
    bool gotName = read_msvc_string_at(typePtr + 0x08, nameOut, nameCap);
    if (!gotName && nameOut && nameCap)
        nameOut[0] = '\0';

    bool gotClass = false;
    uintptr_t classObject = 0;
    if (signal_safe_read(reinterpret_cast<void*>(typePtr + 0x30), &classObject, sizeof(classObject)) && classObject &&
        IsPointerValid(classObject))
    {
        gotClass = read_msvc_string_at(classObject + 0x08, classOut, classCap);
    }
    if (!gotClass)
    {
        int typeIdentifier = 0;
        if (typePtr &&
            signal_safe_read(reinterpret_cast<void*>(typePtr + 0x30), &typeIdentifier, sizeof(typeIdentifier)))
        {
            const char* fallback = GetRobloxTypeName(typeIdentifier);
            if (fallback && classOut && classCap)
            {
                strncpy(classOut, fallback, classCap - 1);
                classOut[classCap - 1] = '\0';
                gotClass = classOut[0] != '\0';
            }
        }
    }
    return gotName && gotClass;
}

// Walks the argument descriptor list hanging off the signal object exactly
// the way Madium does it: [signal+0x08] is the list root, each node keeps
// the descriptor at +0x10 and a non-zero flags word at +0x18, and the
// descriptor holds the argument name (+0x08) and its class object (+0x30)
// as MSVC std::string objects. The old code walked an array of signature
// slots and read the integer at +0x30, which reported junk types such as
// BrickColor for Touched's BasePart argument.
static bool IsIdentifierText(const char* s)
{
    if (!s || !s[0])
        return false;
    if (!std::isalpha(static_cast<unsigned char>(s[0])) && s[0] != '_')
        return false;
    for (size_t i = 1; s[i]; ++i)
    {
        if (!std::isalnum(static_cast<unsigned char>(s[i])) && s[i] != '_')
            return false;
    }
    return true;
}

static int WalkSignalArguments(lua_State* L, uintptr_t eventInstance, uintptr_t signature, uintptr_t signatureEnd,
                               bool wantInfo)
{
    lua_newtable(L);
    int idx = 1;

    // 0.750 layout: signature + 0x08 + slot*0x70 = slot record;
    //   slot + 0x00 = type node pointer, node + 0x08 = type name string
    //   slot + 0x68 = argument name (inline std::string, pointer in older builds)
    auto emit = [&](uintptr_t slot) -> bool
    {
        if (!slot || !IsPointerValid(slot))
            return false;

        uintptr_t node = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(slot), &node, sizeof(node)) || !node || !IsPointerValid(node))
            return false;

        char typeBuf[128] = {0};
        read_msvc_string_at(node + 0x08, typeBuf, sizeof(typeBuf));
        if (!typeBuf[0] || !IsIdentifierText(typeBuf))
            return false;

        char nameBuf[128] = {0};
        // The argument name pointer sits 8 bytes before the slot record
        // (slot - 0x08 = the previous record's +0x68 field). Reading it at
        // slot + 0x68 returns the NEXT argument's name, shifting every
        // multi-argument event by one (finalUNC: keeps the order).
        uintptr_t namePtr = 0;
        if (signal_safe_read(reinterpret_cast<void*>(slot - 0x08), &namePtr, sizeof(namePtr)) && namePtr &&
            IsPointerValid(namePtr))
            read_msvc_string_at(namePtr, nameBuf, sizeof(nameBuf));

        // 0.750 quirk: in some sessions (notably when the client is launched
        // through the Roblox app Home before joining) the engine swaps the
        // argument-name pointers between Players.PlayerAdded (Instance
        // "player") and the newly added Players.AdPlayingChanged (bool
        // "isAdPlaying"). The type stays correct, so repair the impossible
        // name/type combinations; do nothing in unaffected sessions.
        const bool boolType = std::strcmp(typeBuf, "bool") == 0 || std::strcmp(typeBuf, "boolean") == 0;
        if (std::strcmp(nameBuf, "isAdPlaying") == 0 && !boolType)
            std::strcpy(nameBuf, "player");
        else if (std::strcmp(nameBuf, "player") == 0 && boolType)
            std::strcpy(nameBuf, "isAdPlaying");

        if (wantInfo)
        {
            lua_newtable(L);
            lua_pushstring(L, IsIdentifierText(nameBuf) ? nameBuf : "Unknown");
            lua_setfield(L, -2, ("Name"));
            lua_pushstring(L, typeBuf);
            lua_setfield(L, -2, ("Type"));
            lua_rawseti(L, -2, idx++);
        }
        else
        {
            lua_pushstring(L, typeBuf);
            lua_rawseti(L, -2, idx++);
        }
        return true;
    };

    if (signature && signatureEnd > signature)
    {
        const uintptr_t stride = ClientOffsets::RemoteEvent::SignatureTypeStride;
        const uintptr_t start = ClientOffsets::RemoteEvent::SignatureTypesStart;
        if (stride && stride < 0x1000)
        {
            for (uintptr_t cur = signature + start; cur < signatureEnd && idx < 64; cur += stride)
                emit(cur);
        }
    }

    return 1;
}

int getsignalargumentsinfo(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);

    if (strcmp(luaL_typename(L, 1), ("RBXScriptSignal")) != 0)
        luaL_typeerror(L, 1, (("RBXScriptSignal")));

    uintptr_t eventInstance, descriptor, signature, signatureEnd;
    if (!ReadSignalDescriptor(L, 1, eventInstance, descriptor, signature, signatureEnd))
    {
        lua_newtable(L);
        return 1;
    }

    return WalkSignalArguments(L, eventInstance, signature, signatureEnd, true);
}

int getsignalarguments(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);

    if (strcmp(luaL_typename(L, 1), ("RBXScriptSignal")) != 0)
        luaL_typeerror(L, 1, (("RBXScriptSignal")));

    uintptr_t eventInstance, descriptor, signature, signatureEnd;
    if (!ReadSignalDescriptor(L, 1, eventInstance, descriptor, signature, signatureEnd))
    {
        lua_newtable(L);
        return 1;
    }

    return WalkSignalArguments(L, eventInstance, signature, signatureEnd, false);
}

static void forget_render_step_binding_locked(lua_State* L, const std::string& name)
{
    for (auto it = RenderStepBindings.begin(); it != RenderStepBindings.end(); ++it)
    {
        if (it->Name == name)
        {
            if (L && it->OwnerGlobal == L->global)
            {
                lua_unref(L, it->FunctionRef);
                lua_unref(L, it->ThreadRef);
            }
            RenderStepBindings.erase(it);
            return;
        }
    }
}

void ForgetRenderStepBinding(lua_State* L, const std::string& name)
{
    std::lock_guard<std::mutex> lk(RenderStepMutex);
    forget_render_step_binding_locked(L, name);
}

void RecordRenderStepBinding(lua_State* L)
{
    if (!L || (Shared::ExploitThread && L->global != Shared::ExploitThread->global))
        return;
    int nameIdx = 2;
    int prioIdx = 3;
    int funcIdx = 4;

    if (lua_isstring(L, 1) && (lua_isfunction(L, 3) || lua_isfunction(L, 4)))
    {
        nameIdx = 1;
        prioIdx = 2;
        funcIdx = 3;
    }

    if (!lua_isstring(L, nameIdx) || !lua_isfunction(L, funcIdx))
        return;

    RenderStepBinding binding;
    binding.Name = lua_tostring(L, nameIdx);
    binding.OwnerGlobal = L->global;

    double priority = 0.0;
    if (lua_isnumber(L, prioIdx))
    {
        priority = lua_tonumber(L, prioIdx);
    }
    else if (lua_isuserdata(L, prioIdx))
    {
        lua_getfield(L, prioIdx, "Value");
        if (lua_isnumber(L, -1))
            priority = lua_tonumber(L, -1);
        lua_pop(L, 1);
    }
    binding.Priority = priority;

    lua_pushvalue(L, funcIdx);
    binding.FunctionRef = lua_ref(L, -1);
    lua_pop(L, 1);

    lua_pushthread(L);
    binding.ThreadRef = lua_ref(L, -1);
    lua_pop(L, 1);

    std::lock_guard<std::mutex> lk(RenderStepMutex);
    forget_render_step_binding_locked(L, binding.Name);
    RenderStepBindings.push_back(std::move(binding));
}

void ForgetRenderStepBindingByArg(lua_State* L)
{
    if (lua_isstring(L, 2))
        ForgetRenderStepBinding(L, lua_tostring(L, 2));
    else if (lua_isstring(L, 1))
        ForgetRenderStepBinding(L, lua_tostring(L, 1));
}

int record_renderstep_lua(lua_State* L)
{
    RecordRenderStepBinding(L);
    return 0;
}

int forget_renderstep_lua(lua_State* L)
{
    ForgetRenderStepBindingByArg(L);
    return 0;
}

int getrendersteppedlist(lua_State* L)
{
    std::vector<RenderStepBinding> bindings;
    {
        std::lock_guard<std::mutex> lk(RenderStepMutex);
        bindings = RenderStepBindings;
    }

    lua_newtable(L);
    const int resultIndex = lua_gettop(L);
    int counter = 1;

    for (const auto& binding : bindings)
    {
        if (binding.OwnerGlobal != L->global)
            continue;
        lua_getref(L, binding.FunctionRef);
        if (!lua_isfunction(L, -1))
        {
            lua_pop(L, 1);
            continue;
        }

        lua_newtable(L);

        lua_pushlstring(L, binding.Name.data(), binding.Name.size());
        lua_setfield(L, -2, ("Name"));

        lua_pushnumber(L, binding.Priority);
        lua_setfield(L, -2, ("Priority"));

        lua_pushvalue(L, -2);
        lua_setfield(L, -2, ("Function"));

        lua_getref(L, binding.ThreadRef);
        if (lua_isthread(L, -1))
            lua_setfield(L, -2, ("Thread"));
        else
            lua_pop(L, 1);

        lua_rawseti(L, resultIndex, counter++);
        lua_pop(L, 1);
    }

    lua_settop(L, resultIndex);
    return 1;
}

uintptr_t get_weak_object_ptr_signal(uintptr_t signalPtr)
{
    const auto slot_wrapper = *reinterpret_cast<std::uintptr_t*>(signalPtr + Offsets::connection::slot_wrapper);
    if (!slot_wrapper)
        return NULL;

    std::uintptr_t weak_object_ptr = NULL;
    if (slot_wrapper == (*reinterpret_cast<std::uintptr_t*>(signalPtr + Offsets::connection::slot_wrapper_self) + 0x18))
    {
        weak_object_ptr = *reinterpret_cast<std::uintptr_t*>(slot_wrapper + Offsets::slot_wrapper::weak_object_ref);
    }

    return weak_object_ptr;
}

lua_State* get_connection_thread_signal(std::uintptr_t weak_obj)
{
    const auto thread = *reinterpret_cast<lua_State**>(weak_obj + Offsets::slot_wrapper::thread);

    if (!thread)
        return NULL;

    if (thread->tt != LUA_TTHREAD)
        return NULL;

    return thread;
};

Closure* get_connection_function_signal(std::uintptr_t weak_obj)
{
    const auto function_id = *reinterpret_cast<std::int32_t*>(weak_obj + Offsets::slot_wrapper::function_id);
    if (!function_id)
        return 0;

    lua_State* thread = get_connection_thread_signal(weak_obj);
    if (!thread)
        return 0;

    lua_getref(thread, function_id);
    if (lua_isfunction(thread, -1))
    {
        auto cl = clvalue(luaA_toobject(thread, -1));
        lua_pop(thread, 1);
        return cl;
    }

    lua_pop(thread, 1);

    return 0;
};

int Defersignal(lua_State* L)
{

    luaL_checktype(L, 1, LUA_TUSERDATA);

    std::string Check = luaL_typename(L, 1);
    if (Check != (("RBXScriptSignal")))
        luaL_argerror(L, 1, ((("Expected RBXScriptSignal got ")) + Check).c_str());

    lua_getfield(L, 1, (("Connect")));
    lua_pushvalue(L, 1);
    lua_pushcclosure(L, [](lua_State*) -> int { return 0; }, 0, 0);
    if (lua_pcall(L, 2, 1, 0) != LUA_OK)
    {
        lua_pop(L, 1);
        return 0;
    }

    uintptr_t sentinelBase = 0;
    if (lua_isuserdata(L, -1) && lua_objlen(L, -1) >= sizeof(uintptr_t))
        signal_safe_read(lua_touserdata(L, -1), &sentinelBase, sizeof(sentinelBase));

    uintptr_t signal = 0;
    if (sentinelBase)
        signal_safe_read(reinterpret_cast<void*>(sentinelBase + Offsets::connection::next), &signal, sizeof(signal));

    lua_getfield(L, -1, (("Disconnect")));
    lua_insert(L, -2);
    if (lua_pcall(L, 1, 0, 0) != LUA_OK)
        lua_pop(L, 1);
    lua_remove(L, 1);

    if (!signal || signal == sentinelBase)
        return 0;

    const int ArgumentCount = lua_gettop(L);
    int steps = 0;
    while (signal != 0 && signal != sentinelBase && steps++ < 4096)
    {
        if (!connection_is_disconnected(signal, L))
        {
            const auto weak_ref = get_weak_object_ptr(signal, L);
            if (weak_ref)
            {
                const auto function = get_connection_function(weak_ref, L, signal);
                if (function && function->tt == LUA_TFUNCTION && lua_checkstack(L, ArgumentCount + 4))
                {
                    lua_getglobal(L, ("task"));
                    lua_getfield(L, -1, ("defer"));
                    lua_remove(L, -2);
                    setclvalue(L, L->top, function);
                    incr_top(L);
                    for (int i = 1; i <= ArgumentCount; i++)
                        lua_pushvalue(L, i);
                    if (lua_pcall(L, ArgumentCount + 1, 0, 0) != LUA_OK)
                        lua_pop(L, 1);
                }
            }
        }

        uintptr_t nextSignal = 0;
        if (!signal_safe_read(reinterpret_cast<void*>(signal + Offsets::connection::next), &nextSignal,
                              sizeof(nextSignal)))
            break;
        signal = nextSignal;
    }

    return 0;
};

static int conn_bool_field(lua_State* L, const char* key)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_getfield(L, 1, key);
    const bool v = lua_toboolean(L, -1) != 0;
    lua_pop(L, 1);
    lua_pushboolean(L, v);
    return 1;
}

static int sig_isluaconnection(lua_State* L)
{
    return conn_bool_field(L, ("LuaConnection"));
}

static int sig_isconnectionenabled(lua_State* L)
{
    return conn_bool_field(L, ("Enabled"));
}

static int sig_setconnectionenabled(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_checktype(L, 2, LUA_TBOOLEAN);
    if (lua_toboolean(L, 2))
        return conn_enable(L);
    return conn_disable(L);
}

static int sig_getconnectionthread(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_getfield(L, 1, ("Thread"));
    return 1;
}

static int sig_getconnectionfunction(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    const bool returnRaw = lua_toboolean(L, 2) != 0;
    lua_getfield(L, 1, ("Function"));
    if (returnRaw || lua_isfunction(L, -1))
        return 1;
    lua_pop(L, 1);
    // return_raw: hand back the tracked callback even when it is not a
    // callable in this state (foreign closures still cannot cross states,
    // see copy_signal_value, so only tracked refs of this state are found).
    lua_rawgetfield(L, 1, ("_TFR"));
    if (lua_isnumber(L, -1))
    {
        const int ref = (int)lua_tonumber(L, -1);
        lua_pop(L, 1);
        if (ref != LUA_NOREF)
        {
            lua_getref(L, ref);
            return 1;
        }
    }
    else
    {
        lua_pop(L, 1);
    }
    lua_pushnil(L);
    return 1;
}

static int sig_iswaitingconnection(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    bool waiting = false;
    if (connection_proxy_live(con, L))
    {
        lua_State* wt = get_wait_thread(con->connection);
        waiting = wt && wt->tt == LUA_TTHREAD && lua_status(wt) == LUA_YIELD;
    }
    lua_pushboolean(L, waiting);
    return 1;
}

static int sig_isgamescriptconnection(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    auto* con = get_con_from_table(L, 1);
    bool game = false;
    if (connection_proxy_live(con, L))
    {
        const auto weak_ref = con->weakIdentity ? con->weakIdentity : get_weak_object_ptr(con->connection, L);
        lua_State* owner = weak_ref ? get_connection_thread(weak_ref) : nullptr;
        Closure* fn = weak_ref ? get_connection_function(weak_ref, L, con->connection) : nullptr;
        game = owner && fn && fn->tt == LUA_TFUNCTION && !fn->isC && is_foreign_state(L, owner);
    }
    lua_pushboolean(L, game);
    return 1;
}

static int sig_cfiresignal(lua_State* L)
{
    luaL_checktype(L, 1, LUA_TUSERDATA);
    if (strcmp(luaL_typename(L, 1), ("RBXScriptSignal")) != 0)
        luaL_typeerror(L, 1, ("RBXScriptSignal"));

    const uintptr_t probeEvent = *static_cast<uintptr_t*>(lua_touserdata(L, 1));
    uintptr_t probeOwner = 0;
    char probeClass[128] = {};
    char probeEventName[128] = {};
    const bool whitelisted =
        probeEvent && IsPointerValid(reinterpret_cast<const void*>(probeEvent)) &&
        signal_safe_read(reinterpret_cast<void*>(probeEvent + ClientOffsets::RemoteEvent::OwningInstance), &probeOwner,
                         sizeof(probeOwner)) &&
        probeOwner && IsPointerValid(reinterpret_cast<const void*>(probeOwner)) &&
        read_instance_class_name(probeOwner, probeClass, sizeof(probeClass)) &&
        ResolveSignalEventName(L, 1, probeEventName, sizeof(probeEventName)) &&
        IsReplicableEvent(probeClass, probeEventName);
    if (whitelisted)
        return replicatesignal(L);
    // Docs (Madium): cfiresignal fires EVERY engine and script connection
    // through the event descriptor. Unlike firesignal's Enabled-respecting
    // path, disabled connections are included here.
    return firesignal_impl(L, false);
}

void register_lib(lua_State* L)
{
    if (!L)
        return;

    luaL_newmetatable(L, ("connection_signal_object"));
    lua_pushcfunction(L, connection_index, ("connection_index"));
    lua_setfield(L, -2, ("__index"));
    lua_pushcfunction(L, connection_newindex, ("connection_newindex"));
    lua_setfield(L, -2, ("__newindex"));
    lua_pushcfunction(L, connection_eq, ("connection_eq"));
    lua_setfield(L, -2, ("__eq"));
    lua_pushstring(L, ("Connection"));
    lua_setfield(L, -2, ("__type"));
    lua_pop(L, 1);

    Environment->make_global(L, ("fireproximityprompt"), fireproximityprompt, Signals::funcnameinc++);
    Environment->make_global(L, ("fireclickdetector"), fireclickdetector, Signals::funcnameinc++);
    Environment->make_global(L, ("firetouchinterest"), firetouchinterest, Signals::funcnameinc++);
    Environment->make_global(L, ("getconnections"), getconnectionsV2, Signals::funcnameinc++);
    Environment->make_global(L, ("getfriends"), getconnectionsV2, Signals::funcnameinc++);
    Environment->make_global(L, ("get_signal_cons"), getconnections, Signals::funcnameinc++);
    Environment->make_global(L, ("getconnection"), getconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("firesignal"), firesignal, Signals::funcnameinc++);
    Environment->make_global(L, ("cfiresignal"), sig_cfiresignal, Signals::funcnameinc++);
    Environment->make_global(L, ("c_fire_signal"), sig_cfiresignal, Signals::funcnameinc++);
    Environment->make_global(L, ("isluaconnection"), sig_isluaconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("is_lua_connection"), sig_isluaconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("isconnectionenabled"), sig_isconnectionenabled, Signals::funcnameinc++);
    Environment->make_global(L, ("is_connection_enabled"), sig_isconnectionenabled, Signals::funcnameinc++);
    Environment->make_global(L, ("setconnectionenabled"), sig_setconnectionenabled, Signals::funcnameinc++);
    Environment->make_global(L, ("set_connection_enabled"), sig_setconnectionenabled, Signals::funcnameinc++);
    Environment->make_global(L, ("getconnectionthread"), sig_getconnectionthread, Signals::funcnameinc++);
    Environment->make_global(L, ("get_connection_thread"), sig_getconnectionthread, Signals::funcnameinc++);
    Environment->make_global(L, ("getconnectionfunction"), sig_getconnectionfunction, Signals::funcnameinc++);
    Environment->make_global(L, ("get_connection_function"), sig_getconnectionfunction, Signals::funcnameinc++);
    Environment->make_global(L, ("iswaitingconnection"), sig_iswaitingconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("is_waiting_connection"), sig_iswaitingconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("isgamescriptconnection"), sig_isgamescriptconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("is_game_script_connection"), sig_isgamescriptconnection, Signals::funcnameinc++);
    Environment->make_global(L, ("replicatesignal"), replicatesignal, Signals::funcnameinc++);
    Environment->make_global(L, ("setproximitypromptduration"), setproximitypromptduration, Signals::funcnameinc++);
    Environment->make_global(L, ("getproximitypromptduration"), getproximitypromptduration, Signals::funcnameinc++);
    Environment->make_global(L, ("getsignalwhitelist"), getsignalwhitelist, Signals::funcnameinc++);
    Environment->make_global(L, ("cansignalreplicate"), cansignalreplicate, Signals::funcnameinc++);
    Environment->make_global(L, ("getsignalargumentsinfo"), getsignalargumentsinfo, Signals::funcnameinc++);
    Environment->make_global(L, ("getsignalarguments"), getsignalarguments, Signals::funcnameinc++);

    Environment->make_global(L, ("getrendersteppedlist"), getrendersteppedlist, Signals::funcnameinc++);
    Environment->make_global(L, ("defersignal"), Defersignal, Signals::funcnameinc++);
}

void ResetLibraryState()
{
    lua_State* const L = Shared::ExploitThread ? Shared::ExploitThread : Shared::RobloxState;
    global_State* const ownerGlobal = (L && L->global) ? L->global : nullptr;

    std::unordered_set<int> refs;
    auto collect = [&](int ref)
    {
        if (ref > LUA_REFNIL)
            refs.insert(ref);
    };

    {
        std::lock_guard<std::recursive_mutex> sigLock(g_signalMutex);
        for (const auto& entry : TrackedConnectionsBySignal)
            for (const auto& connection : entry.second)
            {
                if (!ownerGlobal || connection.OwnerGlobal != ownerGlobal)
                    continue;
                collect(connection.FunctionRef);
                collect(connection.ThreadRef);
            }
        for (const auto& entry : TrackedConnectionsByConn)
        {
            if (!ownerGlobal || entry.second.OwnerGlobal != ownerGlobal)
                continue;
            collect(entry.second.FunctionRef);
            collect(entry.second.ThreadRef);
        }
        TrackedConnectionsBySignal.clear();
        TrackedConnectionsByConn.clear();

        for (const auto& entry : g_disabled_slot_funcs)
        {
            const DisabledSlotState& state = entry.second;
            if (ownerGlobal && state.thread && lua_thread_looks_alive(state.thread) &&
                state.thread->global == ownerGlobal && state.backupFuncRef > LUA_REFNIL)
            {
                collect(state.backupFuncRef);
            }
        }
        g_disabled_slot_funcs.clear();
        g_disabled_enabled_values.clear();
        if (ownerGlobal)
        {
            const uint64_t generation = Shared::StateGeneration.load();
            auto it = g_noop_refs.find(ownerGlobal);
            if (it != g_noop_refs.end())
            {
                if (it->second.first == generation && it->second.second > LUA_REFNIL)
                    collect(it->second.second);
                g_noop_refs.erase(it);
            }
        }
        else
        {
            g_noop_refs.clear();
        }
        g_extra_disconnected.clear();
        g_fired_connections.clear();
        g_slot_function_ref_cache.clear();
        g_slot_sweep_failed.clear();
        g_signalLayoutCount = 0;
        g_signalClassKeyCache.clear();
        g_signalCalibrateAttempts = 0;
        g_signalFailedClassCount = 0;
        for (const auto& entry : g_node_fn_cache)
        {
            if (entry.second.fnRef > LUA_REFNIL && (!ownerGlobal || entry.second.fnGlobal == ownerGlobal))
                collect(entry.second.fnRef);
        }
        g_node_fn_cache.clear();

        {
            std::lock_guard<std::mutex> cacheLock(g_connection_cache_mutex);
            for (const auto& stateEntry : g_connection_cache)
            {
                if (ownerGlobal && stateEntry.first != ownerGlobal)
                    continue;
                for (const auto& entry : stateEntry.second)
                {
                    if (entry.second.ref > LUA_REFNIL)
                        collect(entry.second.ref);
                }
            }
            g_connection_cache.clear();
        }
    }

    {
        std::lock_guard<std::mutex> renderLock(RenderStepMutex);
        for (const auto& binding : RenderStepBindings)
        {
            if (ownerGlobal && binding.OwnerGlobal == ownerGlobal)
            {
                collect(binding.FunctionRef);
                collect(binding.ThreadRef);
            }
        }
        for (const auto& binding : RenderStepBindings2)
        {
            if (ownerGlobal && binding.OwnerGlobal == ownerGlobal)
            {
                collect(binding.FunctionRef);
                collect(binding.ThreadRef);
            }
        }
        RenderStepBindings.clear();
        RenderStepBindings2.clear();
    }

    if (L)
    {
        for (int ref : refs)
            lua_unref(L, ref);
    }
}
} // namespace Signals
