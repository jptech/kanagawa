// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

// kgrust: keeps the threads that work at the same time to KG_BACKEND_THREADS (kg_switches.h).

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>

#include "kg_switches.h"

namespace kg
{
// Threads that the caller may start, taken from those that are left of
// MaxThreads() until this object is destroyed. Stages overlap, so each has to
// take what it starts from the same allowance. What a stage computes must not
// depend on how many it gets.
class ThreadAllowance
{
  public:
    enum class Caller
    {
        // Works beside the threads it starts
        Works,

        // Waits for them, so that one more can work in its place
        Waits
    };

    ThreadAllowance(const size_t wanted, const Caller caller)
    {
        const size_t limit = MaxThreads() + ((Caller::Waits == caller) ? 1 : 0);

        size_t working = Working().load();

        do
        {
            _count = std::min(wanted, limit - std::min(limit, working));

            // To wait for a single thread is slower than to do its work
            if ((Caller::Waits == caller) && (_count == 1))
            {
                _count = 0;
            }
        } while (!Working().compare_exchange_weak(working, working + _count));
    }

    ~ThreadAllowance() { Working() -= _count; }

    ThreadAllowance(const ThreadAllowance&) = delete;
    ThreadAllowance& operator=(const ThreadAllowance&) = delete;

    // 0 if the caller has to do the work itself
    size_t Count() const { return _count; }

  private:
    // The main thread, and all that were taken
    static std::atomic<size_t>& Working()
    {
        static std::atomic<size_t> working(1);

        return working;
    }

    size_t _count = 0;
};
} // namespace kg
