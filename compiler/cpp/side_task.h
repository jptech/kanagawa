// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#pragma once

#include <future>
#include <optional>
#include <string>

#include "thread_allowance.h"

// The most threads that lower and export the MLIR. More gain nothing, as one module is often a third of a design, and
// each costs memory
constexpr size_t c_maxMlirThreads = 8;

// Puts a string together in another thread if the MLIR, which takes far longer, leaves one, and in Get() if not
class SideTask
{
  public:
    template <typename Function> void Start(Function function)
    {
        _allowance.emplace((kg::MaxThreads() > c_maxMlirThreads) ? 1 : 0, kg::ThreadAllowance::Caller::Works);

        _result = std::async(_allowance->Count() ? std::launch::async : std::launch::deferred, std::move(function));
    }

    bool IsStarted() const { return _result.valid(); }

    // Throws what the function threw
    std::string Get() { return _result.get(); }

  private:
    std::optional<kg::ThreadAllowance> _allowance;
    std::future<std::string> _result;
};
