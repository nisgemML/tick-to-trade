#pragma once
#include <pthread.h>
#include <sched.h>

namespace hft {

// Keeps the calling thread on one CPU. A negative cpu means "do not pin".
// Returns false if the system refused.
inline bool pin_self(int cpu) noexcept {
    if (cpu < 0) return true;
    if (cpu >= CPU_SETSIZE) return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return pthread_setaffinity_np(pthread_self(), sizeof set, &set) == 0;
}

} // namespace hft
