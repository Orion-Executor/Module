#include "client/env/yielding/yielding.hpp"

#include "core/diagnostics/log.hpp"
#include "core/execution/execution.hpp"
#include "core/globals.hpp"
#include "core/scheduler/scheduler.hpp"

#include <lgc.h>
#include <lualib.h>

#include <condition_variable>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

static void SehInvoke(const std::function<void()>& fn)
{
    __try
    {
        fn();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        LOGF("Yielding", "Resume callback raised exception 0x%08lX", GetExceptionCode());
    }
}

namespace
{
class YieldWorkerPool
{
  public:
    void Enqueue(std::function<void()> work)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_started)
            {
                m_started = true;
                for (int i = 0; i < 8; ++i)
                    m_workers.emplace_back([this]() { WorkerLoop(); });
            }
            m_queue.push(std::move(work));
        }
        m_cv.notify_one();
    }

  private:
    void WorkerLoop()
    {
        for (;;)
        {
            std::function<void()> work;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait(lock, [this]() { return !m_queue.empty(); });
                work = std::move(m_queue.front());
                m_queue.pop();
            }
            SehInvoke(work);
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::queue<std::function<void()>> m_queue;
    std::vector<std::thread> m_workers;
    bool m_started = false;
};

YieldWorkerPool g_YieldWorkerPool;
} // namespace

void Yielding::RunYield()
{
    // Keep the collector cycling for scripts that only allocate small chunks,
    // but never run a stop-the-world full GC while no user script has been
    // requested on this DataModel: an idle game shares this Luau global state
    // and a forced full collection every 3s caused periodic frame drops.
    static ULONGLONG s_lastForcedGc = GetTickCount64();
    const ULONGLONG now = GetTickCount64();
    if (Shared::AnyUserScriptRequested.load(std::memory_order_acquire) && now - s_lastForcedGc >= 3000 &&
        Shared::ExploitThread && Shared::ExploitThread->global)
    {
        auto* g = Shared::ExploitThread->global;
        // Never interfere with code that deliberately pauses GC (getgc grace).
        if (g->GCthreshold != SIZE_MAX)
        {
            s_lastForcedGc = now;
            const ULONGLONG start = GetTickCount64();
            luaC_fullgc(Shared::ExploitThread);
            const ULONGLONG took = GetTickCount64() - start;
            if (took >= 50)
                LOGF("Yielding", "periodic GC took %llu ms", took);
        }
    }
    std::queue<std::function<void()>> batch;
    {
        std::lock_guard<std::mutex> lock(Shared::YieldQueueMutex);
        if (Shared::YieldQueue.empty())
            return;
        batch.swap(Shared::YieldQueue);
    }

    while (!batch.empty())
    {
        SehInvoke(batch.front());
        batch.pop();
    }
}

int Yielding::YieldExecution(lua_State* L, const std::function<Yielded()>& YieldingClosure)
{
    Execution::RecordYield(L);
    const uint64_t Generation = Shared::StateGeneration.load();
    // shared->scriptContext points to an interface subobject, while Resume
    // expects the native ScriptContext owner plus its Face offset.
    const uintptr_t ScriptContext = task_scheduler::GetScriptContext(Shared::LastDataModel);
    if (!ScriptContext)
        luaL_error(L, "cannot yield without the active ScriptContext");
    lua_pushthread(L);
    int YieldedThreadRef = lua_ref(L, -1);
    lua_pop(L, 1);

    g_YieldWorkerPool.Enqueue(
        [=]()
        {
            Yielded ResumeFunction = YieldingClosure();
            if (Generation != Shared::StateGeneration.load())
            {
                // Generation changed while the worker ran; hand the unref back to
                // the game thread instead of leaking the registry reference.
                std::lock_guard<std::mutex> lock(Shared::YieldQueueMutex);
                Shared::YieldQueue.emplace([=]() -> void { lua_unref(L, YieldedThreadRef); });
                return;
            }

            {
                std::lock_guard<std::mutex> lock(Shared::YieldQueueMutex);
                Shared::YieldQueue.emplace(
                    [=]() -> void
                    {
                        if (Generation != Shared::StateGeneration.load())
                        {
                            lua_unref(L, YieldedThreadRef);
                            return;
                        }
                        RBX::LiveThreadRef YieldingLuaThreadObject{};
                        YieldingLuaThreadObject.thread = L;
                        YieldingLuaThreadObject.thread_ref = YieldedThreadRef;
                        RBX::LiveThreadRef* YieldingLuaThread = &YieldingLuaThreadObject;

                        RBX::debugger_result_t YieldState{};

                        int Results = 0;
                        __try
                        {
                            Results = ResumeFunction(L);
                        }
                        __except (EXCEPTION_EXECUTE_HANDLER)
                        {
                            LOGF("Yielding", "Resume body raised 0x%08lX; resuming with error", GetExceptionCode());
                            lua_pushstring(L, "yielding: resume callback raised a native exception");
                            Results = 1;
                        }

                        Roblox::ScriptContextResume(ScriptContext + Offsets::ExtraSpace::ScriptContextToResume,
                                                    &YieldState, &YieldingLuaThread, Results, false, nullptr);

                        lua_unref(L, YieldedThreadRef);
                    });
            }
        });

    return lua_yield(L, NULL);
}
