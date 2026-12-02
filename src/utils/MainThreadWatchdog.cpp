#include "MainThreadWatchdog.h"
#include "Logger.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

std::atomic<const char *> MainThreadWatchdog::s_phase{"startup"};
std::atomic<int64_t>      MainThreadWatchdog::s_lastBeatUs{0};

namespace
{
    constexpr int64_t kStallUs   = 2'000'000;  // report after 2 s in one phase
    constexpr int64_t kRepeatUs  = 10'000'000; // repeat every 10 s while stalled
    constexpr int     kCheckMs   = 200;

    std::thread             g_thread;
    std::mutex              g_mutex;
    std::condition_variable g_cv;
    bool                    g_stop = false;

#ifdef _WIN32
    HANDLE g_mainThread = nullptr;

    // Walks the main thread's stack while it is suspended. Nothing in here
    // may allocate or take a lock: the suspended thread could be holding
    // the heap or loader lock. Addresses are formatted after resuming.
    int captureMainStack(DWORD64 *pcs, int maxFrames)
    {
        if (!g_mainThread) return 0;
        if (SuspendThread(g_mainThread) == static_cast<DWORD>(-1)) return 0;
        int n = 0;
#if defined(_M_X64) || defined(__x86_64__)
        CONTEXT ctx;
        ZeroMemory(&ctx, sizeof(ctx));
        ctx.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(g_mainThread, &ctx))
        {
            while (n < maxFrames && ctx.Rip != 0)
            {
                pcs[n++] = ctx.Rip;
                DWORD64 imageBase = 0;
                PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
                if (fn)
                {
                    PVOID   handlerData = nullptr;
                    DWORD64 establisher = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx,
                                     &handlerData, &establisher, nullptr);
                }
                else
                {
                    // Leaf function: the return address is at the stack top.
                    if (ctx.Rsp == 0) break;
                    ctx.Rip = *reinterpret_cast<DWORD64 *>(ctx.Rsp);
                    ctx.Rsp += 8;
                }
            }
        }
#endif
        ResumeThread(g_mainThread);
        return n;
    }

    std::string describeAddress(DWORD64 pc)
    {
        HMODULE mod = nullptr;
        char name[MAX_PATH] = {0};
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(pc), &mod) &&
            mod && GetModuleFileNameA(mod, name, MAX_PATH) > 0)
        {
            const char *base = name;
            for (const char *p = name; *p; ++p)
                if (*p == '\\' || *p == '/') base = p + 1;
            char buf[MAX_PATH + 32];
            std::snprintf(buf, sizeof(buf), "%s+0x%llx", base,
                          static_cast<unsigned long long>(pc - reinterpret_cast<DWORD64>(mod)));
            return buf;
        }
        char buf[32];
        std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(pc));
        return buf;
    }

    std::string mainStackText()
    {
        DWORD64 pcs[32];
        const int n = captureMainStack(pcs, 32);
        if (n == 0) return std::string();
        std::string out = "main thread stack:";
        for (int i = 0; i < n; ++i)
        {
            out += "\n    #" + std::to_string(i) + " " + describeAddress(pcs[i]);
        }
        return out;
    }
#else
    std::string mainStackText() { return std::string(); }
#endif

    void watchLoop(std::atomic<const char *> &phase, std::atomic<int64_t> &lastBeat)
    {
        bool        stalled      = false;
        const char *stalledPhase = nullptr;
        int64_t     stalledBeat  = 0;
        int64_t     lastReportUs = 0;

        std::unique_lock<std::mutex> lock(g_mutex);
        while (!g_stop)
        {
            g_cv.wait_for(lock, std::chrono::milliseconds(kCheckMs));
            if (g_stop) break;

            const int64_t now  = MainThreadWatchdog::nowUs();
            const int64_t beat = lastBeat.load(std::memory_order_acquire);
            if (beat == 0) continue;

            if (stalled && beat != stalledBeat)
            {
                LOG_WARN(std::string("Main thread resumed after ") +
                         std::to_string((beat - stalledBeat) / 1000) + " ms stalled in '" +
                         (stalledPhase ? stalledPhase : "?") + "'");
                stalled = false;
            }

            const int64_t stuckUs = now - beat;
            if (stuckUs < kStallUs) continue;

            if (!stalled || now - lastReportUs >= kRepeatUs)
            {
                stalledPhase = phase.load(std::memory_order_relaxed);
                stalledBeat  = beat;
                lastReportUs = now;
                std::string msg = std::string("Main thread stalled for ") +
                                  std::to_string(stuckUs / 1000) + " ms in '" +
                                  (stalledPhase ? stalledPhase : "?") + "'";
                lock.unlock();
                const std::string stack = mainStackText();
                if (!stack.empty()) msg += "; " + stack;
                LOG_WARN(msg);
                lock.lock();
                stalled = true;
            }
        }
    }
}

int64_t MainThreadWatchdog::nowUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void MainThreadWatchdog::start()
{
    if (g_thread.joinable()) return;
#ifdef _WIN32
    if (!g_mainThread)
    {
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_mainThread,
                        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
    }
#endif
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_stop = false;
    }
    phase("main loop");
    g_thread = std::thread(watchLoop, std::ref(s_phase), std::ref(s_lastBeatUs));
}

void MainThreadWatchdog::stop()
{
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_stop = true;
    }
    g_cv.notify_all();
    if (g_thread.joinable()) g_thread.join();
#ifdef _WIN32
    if (g_mainThread)
    {
        CloseHandle(g_mainThread);
        g_mainThread = nullptr;
    }
#endif
}
