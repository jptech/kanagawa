// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#pragma once

// first and last pipeline stage index
using PropagationRange = std::pair<size_t, size_t>;

// Maps PropagationRange to set of registers
// that are propagated through the pipeline
// with starting and ending at that range
using Propagations = std::map<PropagationRange, std::set<size_t>>;

// Maps register index to register width
using RegToWidth = std::function<size_t(const size_t)>;

// Anchor point and FIFO depth
using AnchorAndDepth = std::pair<size_t, size_t>;

// Maps pipeline stage index to set of registers
// that are stored into the FIFO at that stage
using DropPoints = std::map<size_t, std::set<size_t>>;

using FifoPropagations = std::map<AnchorAndDepth, DropPoints>;

// Runs OptimizePropagations for several basic blocks at once, before LocalDataPropagation asks for the results.
//
// The input is a guess: what GetDataPropagations returns before the pipeline is built. A result is only used if
// LocalDataPropagation finds the same input. OptimizePropagations is a function of its input (and of the
// configuration), so the result is what a call at that point would return, no matter which thread computed it when.
class PropagationSearches
{
  public:
    // Reads the program, which must not change in the meantime. The searches that are still running
    // when the constructor returns work on copies.
    PropagationSearches(Program& program, const std::unordered_set<const BasicBlock*>& returnSites);

    // Waits for the searches that have been started, the others are dropped
    ~PropagationSearches();

    PropagationSearches(const PropagationSearches&) = delete;
    PropagationSearches& operator=(const PropagationSearches&) = delete;

    // OptimizePropagations for the propagations of the basic block
    FifoPropagations Optimize(const BasicBlock& basicBlock, const Propagations& propagations,
                              const RegToWidth& regToWidth);

  private:
    enum class State
    {
        // No thread has started the search
        Waiting,

        Running,

        // _fifos is valid
        Done,

        // The search threw an exception, or is left to the thread that asks for the result
        Dropped
    };

    struct Search
    {
        Propagations _propagations;

        // Number of propagations that could use a FIFO
        size_t _longPropagationCount = 0;

        // Register index to width
        std::map<size_t, size_t> _widths;

        FifoPropagations _fifos;
        State _state = State::Waiting;
    };

    void ThreadFunction();

    // Those that take longest first
    std::list<Search> _searches;

    std::unordered_map<const BasicBlock*, Search*> _basicBlockToSearch;

    // Protects Search::_state and _stop
    std::mutex _lock;
    std::condition_variable _searchCompleted;
    bool _stop = false;

    std::optional<kg::ThreadAllowance> _allowance;
    std::vector<std::thread> _threads;
};

void LocalDataPropagation(Program& program, BasicBlock& basicBlock, RegisterSetMap& liveInMap,
                          const std::unordered_set<const BasicBlock*>& returnSites, PropagationSearches& searches);

// memory: used by the search if not null, to not allocate it for each call
FifoPropagations OptimizePropagations(const Propagations& propagations, const RegToWidth& regToWidth,
                                      GroupedSearchMemory* const memory = nullptr);

#ifndef API
#define API
#endif

extern "C"
{
    // Solves random problems with upstream's search and with the grouped search (kgrust's scripts/backend-bnb-selftest.py)
    // Returns the number of problems for which they disagree
    // (API: the library exports only what is declared so, backend/cpp/CMakeLists.txt)
    API size_t KgLocalDataPropagationSelfTest(const size_t seed, const size_t count);
};
