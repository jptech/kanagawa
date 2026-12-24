// kgrust: switches of this fork that upstream does not have, each read once
// from the environment. A switch that makes the fork do something upstream
// does not is off unless set to something other than "0" or the empty
// string; the one exception is said where it is declared.
// (doc/backend-perf/journal.md lists them and what each is for.)

#pragma once

#include <algorithm>
#include <cstdlib>
#include <thread>

namespace kg
{
inline bool EnvSwitch(const char* const name)
{
    const char* const value = std::getenv(name);

    return value && value[0] != '\0' && !(value[0] == '0' && value[1] == '\0');
}

// A switch that is on unless set to "0".
inline bool EnvSwitchDefaultOn(const char* const name)
{
    const char* const value = std::getenv(name);

    return !(value && value[0] == '0' && value[1] == '\0');
}

// KG_BACKEND_STABLE_ORDER (on; "0" for upstream's order): where upstream
// orders work by the address of an object and that order reaches the
// output, order by creation instead. Upstream's order is the allocator's:
// two runs of one library can number --mem-to-reg's memories differently,
// and any two builds that allocate differently do (2026-12-21, journal
// sections 8 and 9). The stable order is reproducible by construction; on a
// few --mem-to-reg programs it is not the numbering upstream usually
// produces, which is the one deliberate difference in this fork's output.
inline bool StableOrder()
{
    static const bool value = EnvSwitchDefaultOn("KG_BACKEND_STABLE_ORDER");

    return value;
}

// KG_BACKEND_THREADS (every core): the most threads that work at the same time.
// With 1 the backend starts no thread at all. The output does not depend on it.
// Whatever starts a thread takes it from a ThreadAllowance (thread_allowance.h).
inline size_t MaxThreads()
{
    static const size_t value = []
    {
        const char* const text = std::getenv("KG_BACKEND_THREADS");
        const long wanted = text ? std::strtol(text, nullptr, 10) : 0;

        // 0 also where the text is not a number, or the number of cores is not known
        return std::max<size_t>(1, (wanted > 0) ? static_cast<size_t>(wanted) : std::thread::hardware_concurrency());
    }();

    return value;
}
} // namespace kg
