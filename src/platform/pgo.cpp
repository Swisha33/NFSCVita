#include <platform/pgo.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <cstdio>
#include <string>

extern "C" {
#ifndef NFSU_PGO_GCOV
int __llvm_profile_runtime = 0;
#endif
// src/platform/pgo_writer.c (clang), src/platform/pgo_gcov.cpp (gcc)
int nfsu_profile_write(FILE* file);
}

namespace pf { namespace pgo
{

namespace
{

const uint32_t IntervalMs = 30 * 1000;

std::string s_path;
LwMutex s_lock("pgo");
Thread* s_thread = nullptr;
Semaphore* s_stop = nullptr;
// A file handle held between writes: in races the game keeps ~68 files open and fopen of the .part file failed
// after ~150 s (profile runs pgo2_a/b, 2026-12-08). Closed just before a write, opened again after it.
FILE* s_reserve = nullptr;
std::string s_reservePath;

int writerEntry(void*)
{
    while (!s_stop->waitFor(IntervalMs))
        write();
    return 0;
}

}

void start(const char* path)
{
    s_path = path;
    s_reservePath = s_path + ".reserve";
    s_reserve = fopen(s_reservePath.c_str(), "wb");
    s_stop = new Semaphore("pgo_stop", 0);
    s_thread = new Thread("pgo_writer", &writerEntry, nullptr, Thread::PriorityLow, 64 * 1024);
    s_thread->start();
}

void stop()
{
    if (!s_thread)
        return;
    s_stop->post();
    s_thread->join();
    delete s_thread;
    delete s_stop;
    s_thread = nullptr;
    s_stop = nullptr;
}

// Writes path.part, renames path to path.bak and path.part to path.
void write()
{
    LwLockGuard guard(s_lock);
    if (s_path.empty())
        return;
    const std::string part = s_path + ".part";
    if (s_reserve)
    {
        fclose(s_reserve);
        s_reserve = nullptr;
    }
    struct Reopen
    {
        ~Reopen() { if (!s_reserve) s_reserve = fopen(s_reservePath.c_str(), "wb"); }
    } reopen;
    FILE* file = fopen(part.c_str(), "wb");
    if (!file)
    {
        logError("pgo: cannot create %s", part.c_str());
        return;
    }
    const bool written = nfsu_profile_write(file) == 0;
    const long size = ftell(file);
    if (fclose(file) != 0 || !written)
    {
        logError("pgo: writing %s failed", part.c_str());
        return;
    }
    const std::string backup = s_path + ".bak";
    FILE* previous = fopen(s_path.c_str(), "rb");
    if (previous)
    {
        fclose(previous);
        if (rename(s_path.c_str(), backup.c_str()) != 0)
        {
            logError("pgo: renaming %s failed", s_path.c_str());
            return;
        }
    }
    if (rename(part.c_str(), s_path.c_str()) != 0)
    {
        logError("pgo: renaming %s failed", part.c_str());
        return;
    }
    logInfo("pgo: %ld bytes written to %s", size, s_path.c_str());
}

}}
