#pragma once

#include <atomic>
#include <cstdint>

/**
 * Main-thread stall detector.
 *
 * The main (render/UI) thread marks its progress with phase("name") at the
 * steps of the main loop. A background thread checks every 200 ms; when the
 * thread has stayed in one phase for more than 2 s it logs a warning naming
 * that phase (and, on Windows, the main thread's call stack as
 * module+offset addresses, to resolve with addr2line against the
 * unstripped build), repeats it every 10 s while the stall lasts, and logs
 * how long it lasted once the thread moves on.
 *
 * Meant for stalls that can't be reproduced locally, such as Windows
 * reporting the client window as "Not responding".
 *
 * phase() is two relaxed atomic stores, cheap enough for every iteration.
 * The name must be a string literal (only the pointer is stored).
 */
class MainThreadWatchdog
{
public:
    /** Call from the main thread, before the main loop. */
    static void start();
    /** Call from the main thread, after the main loop. */
    static void stop();

    static void phase(const char *name)
    {
        s_phase.store(name, std::memory_order_relaxed);
        s_lastBeatUs.store(nowUs(), std::memory_order_release);
    }

    static int64_t nowUs();

private:
    static std::atomic<const char *> s_phase;
    static std::atomic<int64_t>      s_lastBeatUs;
};
