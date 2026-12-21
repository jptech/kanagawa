// kgrust: switches of this fork that upstream does not have. Each is read
// once from the environment and is off unless set to something other than
// "0" or the empty string; with none set the backend's output is upstream's.
// (docs/backend-journal.md lists them and what each is for.)

#pragma once

#include <cstdlib>

namespace kg
{
inline bool EnvSwitch(const char* const name)
{
    const char* const value = std::getenv(name);

    return value && value[0] != '\0' && !(value[0] == '0' && value[1] == '\0');
}

// KG_BACKEND_STABLE_ORDER: where upstream orders work by the address of an
// object and that order reaches the output, order by creation instead.
// Upstream's order is the allocator's: the same from run to run almost
// always, but not by construction (--mem-to-reg, 2026-12-21: one run in
// about fifty numbered two memories the other way round). The stable order
// is reproducible by construction and differs from upstream's usual output
// on a few programs, which is why it is a switch.
inline bool StableOrder()
{
    static const bool value = EnvSwitch("KG_BACKEND_STABLE_ORDER");

    return value;
}
} // namespace kg
