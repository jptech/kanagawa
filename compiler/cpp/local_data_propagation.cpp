// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#include "pch.h"

#include <condition_variable>
#include <mutex>
#include <thread>

struct DestinationRegister
{
    size_t _stageSequence;
    size_t _registerIndex;

    bool operator<(const DestinationRegister& dst) const { return _stageSequence < dst._stageSequence; }
};

// Maps original register to set of registers used after the first propagation
using RenamedRegisterMap = std::map<size_t, std::set<DestinationRegister>>;

void GetDataPropagationAtUse(const Program& program, const size_t pipelineStageIndex, const size_t registerIndex,
                             std::map<size_t, size_t>& recentAccessStages, Propagations& propagations)
{
    auto it = recentAccessStages.find(registerIndex);
    assert(it != recentAccessStages.end());

    const size_t previousAccessStage = it->second;

    if ((previousAccessStage + 2) < pipelineStageIndex)
    {
        const RegisterDescription& regDesc = program._registerTable[registerIndex];
        const size_t width = regDesc._width;

        const PropagationRange range(previousAccessStage, pipelineStageIndex - 1);

        assert(range.second > range.first);

        propagations[range].insert(registerIndex);
    }

    // Update recent access stage
    // It is possible that both def and use are in the same stage.
    // std::max prevents overwriting the restriction imposed by def
    it->second = std::max(it->second, pipelineStageIndex);
}

// Find data propagation within a basic block
Propagations GetDataPropagations(const Program& program, BasicBlock& basicBlock, RegisterSetMap& liveInMap,
                                 const std::unordered_set<const BasicBlock*>& returnSites)
{
    Propagations propagations;

    // Maps register index to pipeline stage index of the most recent def or use
    std::map<size_t, size_t> recentAccessStages;

    // find all local variables that are live-in to the basic block
    for (const size_t r : liveInMap[&basicBlock])
    {
        assert(RegisterType::Local == program._registerTable[r]._type);

        // Basic blocks without a start condition will have a pipeline stage
        // added to read fifo outputs for timing reasons (see AddPipelineRegisters())
        // thus any enqueueregisters in stage 0 will be pushed out to stage 1.
        // For BBs with a start condition, require that the earliest stage to
        // contain enqueueregisters to be stage 1 directly.
        // This treats both BBs consistently
        recentAccessStages[r] = (basicBlock.HasStartCondition() ? 1 : 0);
    }

    std::vector<PipelineStage> pipelineStages = GetPipelineStages(basicBlock);

    for (size_t pipelineStageIndex = 0; pipelineStageIndex < pipelineStages.size(); ++pipelineStageIndex)
    {
        RegisterSet liveInToSuccessor;

        for (Stage* const subStage : pipelineStages[pipelineStageIndex])
        {
            for (const Operation& op : subStage->_operations)
            {
                for (const DestinationOperand& dstOp : op._dst)
                {
                    if (DestinationOperandType::Register == dstOp.Type())
                    {
                        const AccessedRegister& reg = dstOp.GetAccessedRegister();

                        recentAccessStages[reg._registerIndex] = pipelineStageIndex + 1;
                    }
                }

                // Enqueue operation - Save variables that are live-in to successor
                if (op._getSuccessorBlock)
                {
                    GetLiveInToSuccessor(op, basicBlock, liveInMap, returnSites, liveInToSuccessor);
                }
                else
                {
                    // Check source operands for possible propagations
                    for (const SourceOperand& srcOp : op._src)
                    {
                        if (srcOp.Type() == SourceOperandType::Register)
                        {
                            const AccessedRegister& reg = srcOp.GetAccessedRegister();
                            const RegisterDescription& regDesc = program._registerTable[reg._registerIndex];

                            if (regDesc._type == RegisterType::Local)
                            {
                                GetDataPropagationAtUse(program, pipelineStageIndex, reg._registerIndex,
                                                        recentAccessStages, propagations);
                            }
                        }
                    }
                }
            }

            // Check for possible fifo propagations for variables that are live-in to successors of enqueue operations
            for (const size_t registerIndex : liveInToSuccessor)
            {
                GetDataPropagationAtUse(program, pipelineStageIndex, registerIndex, recentAccessStages, propagations);
            }
        }
    }

    return propagations;
}

// KG_BACKEND_BNB selects how OptimizePropagations searches (doc/backend-perf/notes/branch-and-bound.md):
//   (unset)    the grouped search (same decisions as the callback search, far less work)
//   reference  upstream's callback search
//   check      both, and an exception if they decompose the problem differently or select different values
//   verify     check, and every bound of the grouped search is compared with the callback
enum class PropagationSearchMode
{
    Grouped,
    Reference,
    Check,
    Verify
};

static PropagationSearchMode GetPropagationSearchMode()
{
    static const PropagationSearchMode mode = []()
    {
        const char* const value = getenv("KG_BACKEND_BNB");

        const std::string str = value ? value : "";

        if (str == "reference")
        {
            return PropagationSearchMode::Reference;
        }
        else if (str == "check")
        {
            return PropagationSearchMode::Check;
        }
        else if (str == "verify")
        {
            return PropagationSearchMode::Verify;
        }
        else
        {
            return PropagationSearchMode::Grouped;
        }
    }();

    return mode;
}

// What a self test observes of a call to OptimizePropagations
struct PropagationSearchTestStats
{
    // True if the grouped search was used
    bool _grouped;

    // Number of searches for jointly optimized parameters, how many of them exceeded the work list size,
    // and the number of iterations of all of them
    size_t _searches;
    size_t _searchesOverWorkListSize;
    size_t _iterations;

    // Largest value selected for any parameter
    size_t _largestValue;
};

// The configuration that OptimizePropagations reads, for a self test to supply
struct PropagationSearchSettings
{
    // CodeGenDeviceConfig
    size_t _fifoBitsPerRegister;
    size_t _fifoWidthAlignment;
    size_t _fifoDepthAlignment;
    size_t _fifoFixedCost;

    // CodeGenConfig
    size_t _fifoMergeDistance;
    size_t _maxWorkListSize;

    PropagationSearchMode _searchMode;

    // Filled in by the modes that check (optional)
    PropagationSearchTestStats* _stats;
};

// Lower depth values cannot be handled by the fixed delay fifo
static const size_t c_minPropagationFifoDepth = 3;

size_t PropagationRangeDepth(const PropagationRange& range)
{
    assert(range.second >= range.first);

    return range.second - range.first;
}

// testSettings is null in the compiler: the configuration is read where upstream reads it
static FifoPropagations OptimizePropagationsImpl(const Propagations& inputPropagations, const RegToWidth& regToWidth,
                                                 GroupedSearchMemory* const memoryIn,
                                                 const PropagationSearchSettings* const testSettings)
{
    KG_BNB_TIME(OptimizePropagationsTotal);
    KG_BNB_COUNT(OptimizePropagationsCalls, 1);
    KG_BNB_COUNT(Propagations, inputPropagations.size());

    // (PropagationRange, std::set<size_t>)
    using RangeAndRegisters = Propagations::value_type;

    // Flatten input propagations into a vector
    const std::vector<RangeAndRegisters> flatInputPropagations(inputPropagations.begin(), inputPropagations.end());

    // The fields of CodeGenDeviceConfig that are used here
    struct
    {
        size_t _fifoBitsPerRegister;
        size_t _fifoWidthAlignment;
        size_t _fifoDepthAlignment;
        size_t _fifoFixedCost;
    } config = {};

    if (testSettings)
    {
        config._fifoBitsPerRegister = testSettings->_fifoBitsPerRegister;
        config._fifoWidthAlignment = testSettings->_fifoWidthAlignment;
        config._fifoDepthAlignment = testSettings->_fifoDepthAlignment;
        config._fifoFixedCost = testSettings->_fifoFixedCost;
    }
    else
    {
        const CodeGenDeviceConfig& deviceConfig = GetCodeGenDeviceConfig();

        config._fifoBitsPerRegister = deviceConfig._fifoBitsPerRegister;
        config._fifoWidthAlignment = deviceConfig._fifoWidthAlignment;
        config._fifoDepthAlignment = deviceConfig._fifoDepthAlignment;
        config._fifoFixedCost = deviceConfig._fifoFixedCost;
    }

    const auto getRegisterCost = [&](const size_t depth, const size_t width) -> size_t
    { return depth * width * config._fifoBitsPerRegister; };

    const auto getTrailingRegisterCost = [&](const PropagationRange& registerRange, const size_t fifoDepth,
                                             const size_t width) -> size_t
    {
        const size_t registerRangeDepth = PropagationRangeDepth(registerRange);

        assert(registerRangeDepth >= fifoDepth);

        return getRegisterCost(registerRangeDepth - fifoDepth, width);
    };

    const auto getFifoCost = [&](const size_t depth, const size_t width) -> size_t
    {
        return (AlignNonPow2(width, config._fifoWidthAlignment) * AlignNonPow2(depth, config._fifoDepthAlignment)) +
               config._fifoFixedCost;
    };

    const auto getUnalignedFifoCost = [&](const size_t depth, const size_t width) -> size_t { return width * depth; };

    // Returns the sum of all register widths in the set of registers
    // associated with a propagation
    const auto getRangeWidth = [&](const RangeAndRegisters& rar)
    {
        size_t result = 0;

        for (const size_t registerIndex : rar.second)
        {
            result += regToWidth(registerIndex);
        }

        return result;
    };

    // Each element of flatInputPropagations corresponds to an array of possible PropagationDesc
    // The optimization process chooses 1 PropagationDesc for each element of flatInputPropagations
    struct PropagationDesc
    {
        // True if some range of the input propagation is in a FIFO
        bool _inFifo;

        // Key to group propagations
        AnchorAndDepth _anchorAndDepth;
    };

    // Enumerate all choices
    using PropagationDescVector = std::vector<PropagationDesc>;

    std::vector<size_t> parameterRanges(flatInputPropagations.size());
    std::vector<PropagationDescVector> propagationDescs(flatInputPropagations.size());

    const size_t maxMergeDistance =
        testSettings ? testSettings->_fifoMergeDistance : GetCodeGenConfig()._fifoMergeDistance;

    for (size_t i = 0; i < flatInputPropagations.size(); i++)
    {
        const PropagationRange& inputRange = flatInputPropagations[i].first;

        const size_t width = getRangeWidth(flatInputPropagations[i]);

        const size_t inputDepth = PropagationRangeDepth(inputRange);

        const size_t allRegisterCost = getRegisterCost(inputDepth, width);

        const size_t allFifoCost = getFifoCost(inputDepth, width);

        const size_t costUpperBound = std::min(allRegisterCost, allFifoCost);

        PropagationDescVector& pdv = propagationDescs[i];
        assert(pdv.empty());

        // 1 option is to implement the whole propagation with registers
        {
            const PropagationDesc noFifoPd = {false};
            pdv.push_back(noFifoPd);
        }

        // Other options put a subset of the propagation into FIFOs
        const size_t firstAnchorStage = inputRange.first >= maxMergeDistance ? inputRange.first - maxMergeDistance : 0;
        const size_t lastAnchorStage = inputRange.first + maxMergeDistance;

        for (size_t anchorStage = firstAnchorStage; anchorStage <= lastAnchorStage; anchorStage++)
        {
            for (size_t depth = c_minPropagationFifoDepth; depth <= inputDepth; depth++)
            {
                // Don't consider configurations where the cost of the trailing registers
                // are more than the cost of just putting the input range in a FIFO by itself
                const size_t leadingTrailingCost = getTrailingRegisterCost(inputRange, depth, width);

                if (leadingTrailingCost < costUpperBound)
                {
                    const PropagationDesc pd = {true, {anchorStage, depth}};
                    pdv.push_back(pd);
                }
            }
        }

        parameterRanges[i] = pdv.size();
    }

    // Determine bounds for each propagation
    // these bounds are used when the corresponding parameter is undefined
    std::vector<ObjectiveFunctionBounds> precomputedBounds(flatInputPropagations.size());

    const size_t freeLoadWidth = config._fifoWidthAlignment - 1;

    for (size_t i = 0; i < flatInputPropagations.size(); i++)
    {
        const PropagationRange& inputRange = flatInputPropagations[i].first;

        const size_t width = getRangeWidth(flatInputPropagations[i]);

        const PropagationDescVector& pdv = propagationDescs[i];

        ObjectiveFunctionBounds& bounds = precomputedBounds[i];

        const size_t registerCost = getRegisterCost(PropagationRangeDepth(inputRange), width);

        const size_t fifoCost = getFifoCost(PropagationRangeDepth(inputRange), width);

        const size_t freeLoadWidth = config._fifoWidthAlignment - 1;

        if (width <= freeLoadWidth)
        {
            // In the best case, the input propagation will only exist in unused space
            // in FIFOs required by other input propagations
            bounds._lowerBound = 0;
        }
        else
        {
            // In the best case, "config._fifoWidthAlignment - 1" bits will be exist in unused space
            // in FIFOs required by other input propagations
            const size_t narrowFifoCost =
                getUnalignedFifoCost(PropagationRangeDepth(inputRange), width - freeLoadWidth);

            bounds._lowerBound = std::min(registerCost, narrowFifoCost);
        }

        // In the worst case, the input propagation will not share a FIFO with any other
        // input propagation
        bounds._upperBound = std::min(registerCost, fifoCost);

        assert(bounds._upperBound >= bounds._lowerBound);
    }

    FifoPropagations finalResult;

    const auto boundCallback = [&](const IntegerParameterVector& paramVec,
                                   const bool isOptimalPoint) -> ObjectiveFunctionBounds
    {
        assert(paramVec.GetParameterCount() == flatInputPropagations.size());
        assert(finalResult.empty());

        ObjectiveFunctionBounds result = {};

        // Maps anchor stage to width
        std::map<AnchorAndDepth, size_t> fifoWidths;

        for (size_t i = 0; i < flatInputPropagations.size(); i++)
        {
            const RangeAndRegisters& rar = flatInputPropagations[i];

            const PropagationRange& inputRange = rar.first;

            const size_t inputRangeWidth = getRangeWidth(rar);

            const size_t inputDepth = PropagationRangeDepth(inputRange);

            const PropagationDescVector& pdv = propagationDescs[i];

            if (paramVec.IsParameterDefined(i))
            {
                const size_t paramValue = paramVec.GetParameter(i);

                assert(paramValue < pdv.size());
                const PropagationDesc& pd = pdv[paramValue];

                size_t registerCost = 0;

                if (pd._inFifo)
                {
                    // Record all of the registers assigned to the fifo
                    fifoWidths[pd._anchorAndDepth] += inputRangeWidth;

                    if (isOptimalPoint)
                    {
                        // Save register assignment
                        DropPoints& dropPoints = finalResult[pd._anchorAndDepth];

                        Union(dropPoints[rar.first.first], rar.second);
                    }

                    registerCost += getTrailingRegisterCost(inputRange, pd._anchorAndDepth.second, inputRangeWidth);
                }
                else
                {
                    // All registers
                    registerCost += getRegisterCost(PropagationRangeDepth(inputRange), inputRangeWidth);
                }

                result._lowerBound += registerCost;
                result._upperBound += registerCost;
            }
            else
            {
                assert(!isOptimalPoint);

                // Parameters are not yet defined

                // Lower-bound is precomputed
                const ObjectiveFunctionBounds& precomputed = precomputedBounds[i];

                result._lowerBound += precomputed._lowerBound;
                result._upperBound += precomputed._upperBound;
            }
        }

        // Add FIFO costs
        for (const auto& p : fifoWidths)
        {
            const AnchorAndDepth anchorAndDepth = p.first;
            const size_t width = p.second;

            const size_t fifoCost = getFifoCost(anchorAndDepth.second, width);

            result._lowerBound += fifoCost;
            result._upperBound += fifoCost;
        }

        return result;
    };

    // Determine which parameters should be optimized jointly
    // If 2 propagations could share a FIFO, then then should be optimized jointly
    ParameterInteractionGraph interactions;

    {
        std::map<AnchorAndDepth, std::set<size_t>> fifoMap;

        for (size_t i = 0; i < flatInputPropagations.size(); i++)
        {
            const PropagationDescVector& pdv = propagationDescs[i];

            for (const PropagationDesc& pd : pdv)
            {
                if (pd._inFifo)
                {
                    fifoMap[pd._anchorAndDepth].insert(i);
                }
            }
        }

        for (size_t i = 0; i < flatInputPropagations.size(); i++)
        {
            const PropagationDescVector& pdv = propagationDescs[i];

            for (const PropagationDesc& pd : pdv)
            {
                if (pd._inFifo)
                {
                    const std::set<size_t>& other = fifoMap[pd._anchorAndDepth];

                    for (const size_t otherRangeIndex : other)
                    {
                        if (otherRangeIndex != i)
                        {
                            interactions[i].insert(otherRangeIndex);
                        }
                    }
                }
            }
        }
    }

    const size_t maxWorkListSize =
        testSettings ? testSettings->_maxWorkListSize : GetCodeGenConfig().MaximumWorkListSize();

    const PropagationSearchMode searchMode = testSettings ? testSettings->_searchMode : GetPropagationSearchMode();

    // The grouped search needs at least 1 parameter, and alignments that AlignNonPow2 can divide by
    const bool tryGroupedSearch = (searchMode != PropagationSearchMode::Reference) &&
                                  !flatInputPropagations.empty() && (config._fifoWidthAlignment != 0) &&
                                  (config._fifoDepthAlignment != 0);

    bool searched = false;

    if (tryGroupedSearch)
    {
        // boundCallback, as tables
        GroupedObjective objective = {};

        objective._weightAlignment = config._fifoWidthAlignment;
        objective._groupFixedCost = config._fifoFixedCost;

        // Each FIFO that a propagation could be placed in is a group
        std::map<AnchorAndDepth, uint32_t> groupIndices;

        {
            KG_BNB_TIME(Tables);

            for (size_t i = 0; i < flatInputPropagations.size(); i++)
            {
                const RangeAndRegisters& rar = flatInputPropagations[i];

                const PropagationRange& inputRange = rar.first;

                const size_t inputRangeWidth = getRangeWidth(rar);

                const PropagationDescVector& pdv = propagationDescs[i];

                GroupedObjective::Parameter parameter = {};

                parameter._range = pdv.size();
                parameter._firstValue = objective._valueCosts.size();
                parameter._weight = inputRangeWidth;
                parameter._undefinedBounds = precomputedBounds[i];

                objective._parameters.push_back(parameter);

                for (const PropagationDesc& pd : pdv)
                {
                    if (pd._inFifo)
                    {
                        const auto insertResult = groupIndices.insert(
                            std::pair<AnchorAndDepth, uint32_t>(pd._anchorAndDepth, static_cast<uint32_t>(objective._groupScales.size())));

                        if (insertResult.second)
                        {
                            // getFifoCost(depth, width) is AlignNonPow2(width, ...) times this, plus the fixed cost
                            objective._groupScales.push_back(
                                AlignNonPow2(pd._anchorAndDepth.second, config._fifoDepthAlignment));
                        }

                        objective._valueCosts.push_back(
                            getTrailingRegisterCost(inputRange, pd._anchorAndDepth.second, inputRangeWidth));
                        objective._valueGroups.push_back(insertResult.first->second);
                    }
                    else
                    {
                        objective._valueCosts.push_back(
                            getRegisterCost(PropagationRangeDepth(inputRange), inputRangeWidth));
                        objective._valueGroups.push_back(GroupedObjective::c_noGroup);
                    }
                }
            }
        }

        // Per iteration of a search: the size of the work list and its lowest bounds
        using IterationTrace = std::vector<std::tuple<size_t, size_t, size_t>>;

        // Per search for jointly optimized parameters: the parameters, false if the work list size was exceeded,
        // and the iterations
        using SearchTrace = std::vector<std::tuple<std::set<size_t>, bool, IterationTrace>>;

        const auto traceSearches = [](SearchTrace& trace, IterationTrace& iterations)
        {
            SearchObserver observer = {};

            observer._iteration = [&iterations](const size_t workListSize, const ObjectiveFunctionBounds& lowestBounds)
            {
                iterations.push_back(
                    std::tuple<size_t, size_t, size_t>(workListSize, lowestBounds._lowerBound, lowestBounds._upperBound));
            };

            observer._search = [&trace, &iterations](const std::set<size_t>& parametersToOptimize, const bool result)
            {
                trace.push_back(
                    std::tuple<std::set<size_t>, bool, IterationTrace>(parametersToOptimize, result, iterations));

                iterations.clear();
            };

            return observer;
        };

        const bool check =
            (searchMode == PropagationSearchMode::Check) || (searchMode == PropagationSearchMode::Verify);

        SearchTrace groupedTrace;
        IterationTrace groupedIterations;

        const SearchObserver groupedObserver = traceSearches(groupedTrace, groupedIterations);

        const BoundObjectiveFunction verifyCallback =
            [&](const IntegerParameterVector& paramVec, const bool isOptimalPoint) -> ObjectiveFunctionBounds
        {
            const ObjectiveFunctionBounds result = boundCallback(paramVec, isOptimalPoint);

            const ObjectiveFunctionBounds tableResult = objective.Evaluate(paramVec);

            if ((result._lowerBound != tableResult._lowerBound) || (result._upperBound != tableResult._upperBound))
            {
                throw std::runtime_error("KG_BACKEND_BNB: the tables do not describe the callback");
            }

            return result;
        };

        std::vector<size_t> optimalValues;

        const std::shared_ptr<GroupedSearchMemory> ownMemory = memoryIn ? nullptr : CreateGroupedSearchMemory();

        searched = IntegerBranchAndBoundSparseGrouped(
            objective, interactions, maxWorkListSize, optimalValues, memoryIn ? *memoryIn : *ownMemory,
            (searchMode == PropagationSearchMode::Verify) ? &verifyCallback : nullptr,
            check ? &groupedObserver : nullptr);

        if (searched && check)
        {
            // Run the callback search too, without the side effect of its final call
            SearchTrace referenceTrace;
            IterationTrace referenceIterations;

            const SearchObserver referenceObserver = traceSearches(referenceTrace, referenceIterations);

            std::vector<size_t> referenceValues;

            const BoundObjectiveFunction referenceCallback =
                [&](const IntegerParameterVector& paramVec, const bool isOptimalPoint) -> ObjectiveFunctionBounds
            {
                if (isOptimalPoint)
                {
                    assert(referenceValues.empty());

                    for (size_t i = 0; i < paramVec.GetParameterCount(); i++)
                    {
                        referenceValues.push_back(paramVec.GetParameter(i));
                    }
                }

                return boundCallback(paramVec, false);
            };

            IntegerBranchAndBoundSparseObserved(parameterRanges, interactions, maxWorkListSize, referenceCallback,
                                                &referenceObserver);

            if (referenceTrace != groupedTrace)
            {
                // Which searches ran, how each ended, and the work list of each of their iterations
                throw std::runtime_error("KG_BACKEND_BNB: the grouped search took a different course");
            }

            if (referenceValues != optimalValues)
            {
                throw std::runtime_error("KG_BACKEND_BNB: the grouped search selected different values");
            }
        }

        if (check && testSettings && testSettings->_stats)
        {
            PropagationSearchTestStats& stats = *(testSettings->_stats);

            stats._grouped = searched;

            for (const auto& p : groupedTrace)
            {
                stats._searches++;

                if (!std::get<1>(p))
                {
                    stats._searchesOverWorkListSize++;
                }

                stats._iterations += std::get<2>(p).size();
            }

            for (const size_t value : optimalValues)
            {
                stats._largestValue = std::max(stats._largestValue, value);
            }
        }

        if (searched)
        {
            // Notify boundCallback of final solution
            const CompressedIntegerVector::CodeBook codeBook = CompressedIntegerVector::CreateCodeBook(parameterRanges);

            IntegerParameterVector finalVector(codeBook);

            for (size_t i = 0; i < parameterRanges.size(); i++)
            {
                finalVector.SetParameter(i, optimalValues[i]);
            }

            boundCallback(finalVector, true);
        }
    }

    if (!searched)
    {
        IntegerBranchAndBoundSparse(parameterRanges, interactions, maxWorkListSize, boundCallback);
    }

    return finalResult;
}

FifoPropagations OptimizePropagations(const Propagations& inputPropagations, const RegToWidth& regToWidth,
                                      GroupedSearchMemory* const memory)
{
    return OptimizePropagationsImpl(inputPropagations, regToWidth, memory, nullptr);
}

// Random problems for OptimizePropagations, each solved by upstream's callback search and by the grouped search
// (kgrust's scripts/backend-bnb-selftest.py). Small work list sizes make most problems exceed them, which is the path
// where the two searches differ most in how they work.
// Returns the number of problems for which the two searches disagree in any way
size_t KgLocalDataPropagationSelfTest(const size_t seed, const size_t count)
{
    size_t failureCount = 0;

    try
    {
        // assert() reads the configuration
        const char* fileNames[] = {"file1.k", nullptr};

        Options o = {};
        o._cmdArgs = "";
        o._deviceName = "SelfTestDevice";
        o._fileNames = fileNames;
        o._codegenOptions._releaseAssert = true;
        o._codegenOptions._logicRegisterRatio = 1;
        o._codegenOptions._maxLogicRegisterRatio = 1;
        o._codegenOptions._carryChainWidthPerLogicLevel = 10;
        o._codegenOptions._maxSelectInputs = 2;
        o._codegenOptions._maxThreadsDefault = 512;
        o._codegenOptions._maxThreadsLimit = 512;

        SetupCodeGenConfig(o);

        size_t groupedCount = 0;
        size_t searchCount = 0;
        size_t searchOverWorkListSizeCount = 0;
        size_t iterationCount = 0;
        size_t fifoCount = 0;

        // Solves one problem with each search and compares them
        const auto compareSearches = [&](const std::string& name, PropagationSearchSettings settings,
                                         const Propagations& registerPropagations, const std::vector<size_t>& regWidth,
                                         const boost::optional<size_t>& expectedLargestValue)
        {
            PropagationSearchTestStats stats = {};

            settings._stats = &stats;

            const auto registerWidthCallback = [&](const size_t i) { return regWidth.at(i); };

            // The FIFOs selected, or the first line of the exception thrown
            const auto optimize = [&](const PropagationSearchMode searchMode, FifoPropagations& result)
            {
                std::string error;

                settings._searchMode = searchMode;

                try
                {
                    result = OptimizePropagationsImpl(registerPropagations, registerWidthCallback, nullptr, &settings);
                }
                catch (std::exception& e)
                {
                    error = e.what();
                    error = "exception: " + error.substr(0, error.find('\n'));
                }

                return error;
            };

            FifoPropagations expected;
            const std::string expectedError = optimize(PropagationSearchMode::Reference, expected);

            FifoPropagations actual;
            const std::string actualError = optimize(PropagationSearchMode::Grouped, actual);

            // Compares each search for jointly optimized parameters, and each bound
            FifoPropagations verified;
            const std::string verifiedError = optimize(PropagationSearchMode::Verify, verified);

            std::string failure;

            if (actualError != expectedError)
            {
                failure = "the grouped search ended with [" + actualError + "], upstream's with [" + expectedError + "]";
            }
            else if (actual != expected)
            {
                failure = "the grouped search returned different FIFOs";
            }
            else if (verifiedError != expectedError)
            {
                failure = "the verifying search ended with [" + verifiedError + "]";
            }
            else if (verified != expected)
            {
                failure = "the verifying search returned different FIFOs";
            }

            if (failure.empty() && expectedLargestValue && (stats._largestValue != expectedLargestValue.value()))
            {
                failure = "the largest value selected is " + std::to_string(stats._largestValue) + ", not " +
                          std::to_string(expectedLargestValue.value()) + ": the problem does not test what it is for";
            }

            if (failure.empty())
            {
                if (stats._grouped)
                {
                    groupedCount++;
                }

                searchCount += stats._searches;
                searchOverWorkListSizeCount += stats._searchesOverWorkListSize;
                iterationCount += stats._iterations;
                fifoCount += expected.size();
            }
            else
            {
                failureCount++;

                if (failureCount <= 10)
                {
                    std::cout << "self test: problem " << name << " failed: " << failure << "\n";
                }
            }
        };

        // Problems whose optimum is the last value of a range that just needs the wider type (257 and 65537 values),
        // and one that keeps such values in the work list. The random problems below never select a value above
        // 65535: a depth is a value only if the registers it leaves cost less than the whole FIFO, which with 4 bits
        // per register or more leaves a quarter of the depths at most, and with 1 bit registers are the optimum.
        // With 2 bits per register, 32 bit registers and no alignment, an even depth D has D / 2 + 3 values.
        {
            PropagationSearchSettings settings = {};

            settings._fifoBitsPerRegister = 2;
            settings._fifoWidthAlignment = 1;
            settings._fifoDepthAlignment = 1;
            settings._fifoFixedCost = 128;
            settings._fifoMergeDistance = 0;
            settings._maxWorkListSize = size_t(1) << 20;

            compareSearches("257 values", settings, {{{0, 508}, {0}}}, {32}, size_t(256));
            compareSearches("65537 values", settings, {{{0, 131068}, {0}}}, {32}, size_t(65536));

            // Cheapest in one FIFO of the lesser depth: the last value of the second parameter (75002 values),
            // two before the last of the first (75003 values)
            compareSearches("two parameters of 75000 values each", settings, {{{0, 150000}, {0}}, {{0, 149998}, {1}}},
                            {32, 32}, size_t(75001));

            // A register of 2^60 - 1 bits: costs wrap around, and upstream's search ends in an internal error.
            // The grouped search must decline: without GroupedObjective::IsSearchable's overflow check
            // it selects FIFOs without a word (seldom so: most such problems fail in both searches)
            settings._fifoBitsPerRegister = 16;
            settings._fifoWidthAlignment = 32;
            settings._fifoDepthAlignment = 16;
            settings._fifoMergeDistance = 1;
            settings._maxWorkListSize = 16;

            compareSearches("overflow", settings, {{{1, 3}, {0, 1}}, {{4, 9}, {2, 3, 4}}, {{6, 13}, {5, 6}}},
                            {2, 1, 5, 4, 6, (size_t(1) << 60) - 1, 3}, boost::none);
        }

        for (size_t testCase = 0; testCase < count; testCase++)
        {
            std::mt19937_64 rng(seed + testCase);

            const auto choose = [&](const std::initializer_list<size_t> values)
            { return *(values.begin() + (rng() % values.size())); };

            PropagationSearchSettings settings = {};

            settings._fifoBitsPerRegister = choose({16, 16, 16, 1, 4, 64});
            settings._fifoWidthAlignment = choose({20, 20, 20, 1, 8, 32, 3});
            settings._fifoDepthAlignment = choose({32, 32, 32, 1, 4, 16});
            settings._fifoFixedCost = choose({128, 128, 128, 0, 16, 1000});
            settings._fifoMergeDistance = choose({0, 1, 2, 2, 4, 4, 6});
            settings._maxWorkListSize = choose({4, 16, 64, 256, 1024, 4096, 65536});

            // Random input propagations
            size_t rangeCount = 1 + (rng() % 14);
            const size_t stageCount = choose({4, 8, 12, 12, 20});
            size_t maxDepth = choose({4, 8, 10, 10, 16});
            const size_t maxWidth = choose({1, 8, 32, 64, 64, 300});

            // Some problems have parameters with more than 2^8 values, a few with more than 2^16,
            // which the grouped search stores in wider types.
            // The callback search creates (work list size) * (range) vectors in one iteration in the worst case,
            // which is what limits the sizes here.
            if (0 == (rng() % 20))
            {
                rangeCount = 1 + (rng() % 5);
                maxDepth = 600;
                settings._fifoMergeDistance = choose({0, 0, 1});
                settings._maxWorkListSize = choose({64, 256, 1024, 4096});
            }
            else if (0 == (rng() % 250))
            {
                rangeCount = 1 + (rng() % 2);
                maxDepth = 200000;
                settings._fifoMergeDistance = 0;
                settings._maxWorkListSize = choose({4, 16});
            }

            Propagations registerPropagations;

            // Maps register index to register width
            std::vector<size_t> regWidth;

            for (size_t i = 0; i < rangeCount; i++)
            {
                PropagationRange range = {};

                range.first = rng() % stageCount;
                range.second = range.first + 1 + (rng() % maxDepth);

                const size_t registerCount = 1 + (rng() % 3);

                for (size_t j = 0; j < registerCount; j++)
                {
                    registerPropagations[range].insert(regWidth.size());

                    regWidth.push_back(1 + (rng() % maxWidth));
                }
            }

            // Some widths are too large for the grouped search to rule out overflow: it must decline
            if (0 == (rng() % 50))
            {
                regWidth[rng() % regWidth.size()] = std::numeric_limits<size_t>::max() / choose({1, 3, 1000});
            }

            compareSearches(std::to_string(seed + testCase), settings, registerPropagations, regWidth, boost::none);
        }

        std::cout << "self test: " << count << " problems from seed " << seed << ": " << failureCount
                  << " failed; the grouped search was used for " << groupedCount << "; " << searchCount
                  << " searches, of which " << searchOverWorkListSizeCount << " exceeded the work list size, "
                  << iterationCount << " iterations; "
                  << fifoCount << " FIFOs selected\n";
    }
    catch (std::exception& e)
    {
        // Don't throw exception out of 'extern "C"' function
        std::cout << "self test: " << e.what() << "\n";

        failureCount = std::numeric_limits<size_t>::max();
    }

    return failureCount;
}

RenamedRegisterMap InsertLocalDataPropagationFifos(Program& program, BasicBlock& basicBlock,
                                                   const FifoPropagations& fifoPropagations)
{
    std::vector<PipelineStage> pipelineStages = GetPipelineStages(basicBlock);

    RenamedRegisterMap destinationRegisters;

    for (const auto& p : fifoPropagations)
    {
        const AnchorAndDepth& anchorAndDepth = p.first;
        const DropPoints& dropPoints = p.second;

        const size_t depth = anchorAndDepth.second;

        size_t fifoWidth = 0;

        for (const auto& p2 : dropPoints)
        {
            for (const size_t regIndex : p2.second)
            {
                const size_t width = program._registerTable[regIndex]._width;

                fifoWidth += width;
            }
        }

        const size_t fifo = AllocateRegister(&program, fifoWidth, RegisterType::Fifo, "local_data_prop");

        RegisterDescription& fifoDesc = program._registerTable[fifo];

        assert(fifoDesc._type == RegisterType::Fifo);

        fifoDesc.Fifo().SetLocation(basicBlock._location, basicBlock._callStackIndex);

        // depth is: endStage - startStage
        // startStage is the stage where the value is computed, the memory store occurs on stageStage + 1
        // endState is the stage where the value is read out
        // The number of memory slots needed in the fixed delay fifo
        // is one less than depth
        assert(depth > 0);
        fifoDesc.Fifo()._depth = depth - 1;

        // The fixed delay fifo requires this
        assert(fifoDesc.Fifo()._depth >= 2);

        fifoDesc.Fifo()._type = FifoType::FixedDelay;
        fifoDesc.Fifo()._useDsp = fifoDesc.Fifo()._depth < GetCodeGenConfig()._fifoToDspThreshold;

        size_t offset = 0;

        for (const auto& p2 : dropPoints)
        {
            const size_t startPipelineStage = p2.first;

            const size_t endPipelineStage = startPipelineStage + depth;

            Operation opEnqueue = {};
            Operation opDequeue = {};

            // There are no reasonable locations for these operations
            // Because they combine many separate variables into 1 fifo
            opEnqueue._expectNoSourceLocation = true;
            opDequeue._expectNoSourceLocation = true;

            opEnqueue._opcode = Opcode::EnqueueRegisters;
            opDequeue._opcode = Opcode::DequeueRegisters;

            opEnqueue._flags._queueRegisters._fifoIndex = fifo;
            opDequeue._flags._queueRegisters._fifoIndex = fifo;

            // Separate offsets tables to allow future transformations
            // to modify them separately
            opEnqueue._flags._queueRegisters._offsets = g_compiler->Create<std::vector<size_t>>();
            opDequeue._flags._queueRegisters._offsets = g_compiler->Create<std::vector<size_t>>();

            for (const size_t regIndex : p2.second)
            {
                opEnqueue._flags._queueRegisters._offsets->push_back(offset);
                opDequeue._flags._queueRegisters._offsets->push_back(offset);

                const size_t width = program._registerTable[regIndex]._width;

                const size_t r =
                    AllocateRegister(&program, width, RegisterType::Local, program._registerTable[regIndex]._name);

                std::set<DestinationRegister>& destinations = destinationRegisters[regIndex];

                // If the source register is placed into multiple fifos
                // and this is not the first enqueue, then regIndex is the incorrect register
                // instead one from destinationRegisters should be used.  That will be fixed up later
                // in the code that changes source operand registers for all operations
                opEnqueue._src.emplace_back(AccessedRegister{regIndex});

                opDequeue._dst.emplace_back(AccessedRegister{r});

                destinations.insert(DestinationRegister{endPipelineStage + 1u, r});

                offset += width;
            }

            pipelineStages[startPipelineStage][0]->_operations.push_back(opEnqueue);

            pipelineStages[endPipelineStage][0]->_operations.push_back(opDequeue);
        }
    }

    return destinationRegisters;
}

boost::optional<size_t> FindLatestPropagation(const std::set<DestinationRegister>& propagatedRegisters,
                                              const size_t stageSequence)
{
    boost::optional<size_t> result = {};

    for (const auto& it : propagatedRegisters)
    {
        if (it._stageSequence <= stageSequence)
        {
            result = {it._registerIndex};
        }
    }

    return result;
}

void RenameFifoPropagatedRegisters(Program& program, BasicBlock& basicBlock, const RenamedRegisterMap& propagations,
                                   RegisterSetMap& liveInMap, const std::unordered_set<const BasicBlock*>& returnSites)
{
    // Update renaming tables for enqueue operations
    for (auto& stage : basicBlock._stages)
    {
        const size_t stageSequence = stage._atomicSequence;

        for (auto& op : stage._operations)
        {
            // Enqueue operation - update rename table
            if (op._getSuccessorBlock)
            {
                for (const auto& ppgReg : propagations)
                {
                    // Find latest propagation destination register that is still less than the current stage
                    auto propagatedReg = FindLatestPropagation(ppgReg.second, stageSequence);

                    if (propagatedReg)
                    {
                        const size_t propagatedRegIndex = propagatedReg.value();
                        auto revRegIt = op._reverseRenamingTable.find(ppgReg.first);
                        // Propagation register found in reverse renaming table
                        if (revRegIt != op._reverseRenamingTable.end())
                        {
                            const size_t originalRegIndex = revRegIt->second;
                            op._renamingTable[originalRegIndex] = propagatedRegIndex;
                            op._reverseRenamingTable.erase(revRegIt);
                            SafeInsert(op._reverseRenamingTable, propagatedRegIndex, originalRegIndex);
                        }
                        // Not found
                        else
                        {
                            // Add an entry for registers that are live-in to successor
                            const size_t originalRegIndex = ppgReg.first;
                            RegisterSet liveInToSuccessor;
                            GetLiveInToSuccessor(op, basicBlock, liveInMap, returnSites, liveInToSuccessor);
                            auto it = liveInToSuccessor.find(originalRegIndex);
                            if (it != liveInToSuccessor.end())
                            {
                                SafeInsert(op._renamingTable, originalRegIndex, propagatedRegIndex);
                                SafeInsert(op._reverseRenamingTable, propagatedRegIndex, originalRegIndex);
                            }
                        }
                    }
                }
            }

            // Update source operands
            for (SourceOperand& srcOp : op._src)
            {
                if (srcOp.Type() == SourceOperandType::Register)
                {
                    AccessedRegister& reg = srcOp.GetAccessedRegister();
                    // Find src reg in propagations
                    auto regIt = propagations.find(reg._registerIndex);
                    if (regIt != propagations.end())
                    {
                        // Find latest propagation destination register that is still less than the current stage
                        auto propagatedReg = FindLatestPropagation(regIt->second, stageSequence);
                        if (propagatedReg)
                        {
                            reg._registerIndex = propagatedReg.value();
                        }
                    }
                }
            }
        }
    }
}

// False if no data dependency of the basic block may be placed in a FIFO
static bool AllowsLocalDataPropagation(const BasicBlock& basicBlock)
{
    if (basicBlock._function->_functionNode->GetModifiers() & ParseTreeFunctionModifierNoBackPressure)
    {
        // Don't insert fifos for data propagation, because in the current implementation
        // the basic blocks check the data propagation fifo almost_full signal to control thread dispatch
        return false;
    }

    if (GetCodeGenDeviceConfig()._isLutBasedShiftRegisterAvailable)
    {
        // Don't insert FIFOs for those architectures that support RAM-based shift registers; using them is
        // expected to be more efficient than transforming into LUTRAM or BRAM with accompanying address logic
        return false;
    }

    if (GetCodeGenConfig()._stallablePipelines)
    {
        // Fixed delay fifos are incompatible with stallable pipelines
        return false;
    }

    return true;
}

PropagationSearches::PropagationSearches(Program& program, const std::unordered_set<const BasicBlock*>& returnSites)
{
#ifdef KG_BNB_STATS
    // The counters are not meant for more than 1 thread
    return;
#endif

    // Without other threads, each search is left to the caller that asks for its result
    if (kg::MaxThreads() == 1)
    {
        return;
    }

    // A search takes less time than starting a thread if fewer propagations than this could use a FIFO
    const size_t minPropagations = 8;

    // A search can hold tens of megabytes
    const size_t maxThreads = 4;

    // A propagation is no longer than the pipeline of the basic block
    const auto isLongBasicBlock = [](const BasicBlock& basicBlock)
    { return !basicBlock._stages.empty() && (basicBlock._stages.back()._atomicSequence >= c_minPropagationFifoDepth); };

    try
    {
        for (Function& function : program._functions)
        {
            if (std::none_of(function._basicBlocks.begin(), function._basicBlocks.end(), isLongBasicBlock) ||
                !AllowsLocalDataPropagation(function._basicBlocks.front()))
            {
                continue;
            }

            ControlFlowGraph controlFlowGraph(function, program, OperationEnumerationMode::Scheduled,
                                              ControlFlowGraphPhase::PrePipeline);

            RegisterSetMap liveInMap;
            ComputeLiveInMap(program, function, controlFlowGraph, returnSites, liveInMap,
                             OperationEnumerationMode::Scheduled);

            for (BasicBlock& basicBlock : function._basicBlocks)
            {
                if (!isLongBasicBlock(basicBlock))
                {
                    continue;
                }

                Propagations propagations = GetDataPropagations(program, basicBlock, liveInMap, returnSites);

                size_t longPropagationCount = 0;

                for (const auto& p : propagations)
                {
                    longPropagationCount += (PropagationRangeDepth(p.first) >= c_minPropagationFifoDepth) ? 1 : 0;
                }

                if (longPropagationCount < minPropagations)
                {
                    continue;
                }

                _searches.emplace_back();

                Search& search = _searches.back();

                for (const auto& p : propagations)
                {
                    for (const size_t registerIndex : p.second)
                    {
                        search._widths[registerIndex] = program._registerTable[registerIndex]._width;
                    }
                }

                search._propagations = std::move(propagations);
                search._longPropagationCount = longPropagationCount;

                _basicBlockToSearch[&basicBlock] = &search;
            }
        }
    }
    catch (const std::exception&)
    {
        // The program breaks an assumption, which is reported where it would be without this class
        _searches.clear();
        _basicBlockToSearch.clear();
    }

    // The thread that asks for the results runs searches too, a single one would not finish earlier
    if (_searches.size() < 2)
    {
        return;
    }

    _searches.sort([](const Search& lhs, const Search& rhs)
                   { return lhs._longPropagationCount > rhs._longPropagationCount; });

    _allowance.emplace(std::min(_searches.size(), maxThreads), kg::ThreadAllowance::Caller::Works);

    for (size_t i = 0; i < _allowance->Count(); i++)
    {
        _threads.emplace_back([this]() { ThreadFunction(); });
    }
}

PropagationSearches::~PropagationSearches()
{
    {
        std::unique_lock<std::mutex> lock(_lock);

        _stop = true;
    }

    for (std::thread& thread : _threads)
    {
        thread.join();
    }
}

void PropagationSearches::ThreadFunction()
{
    const std::shared_ptr<GroupedSearchMemory> memory = CreateGroupedSearchMemory();

    for (Search& search : _searches)
    {
        {
            std::unique_lock<std::mutex> lock(_lock);

            if (_stop)
            {
                return;
            }

            if (State::Waiting != search._state)
            {
                continue;
            }

            search._state = State::Running;
        }

        State state = State::Dropped;

        try
        {
            const auto regToWidth = [&](const size_t registerIndex) { return SafeLookup(search._widths, registerIndex); };

            search._fifos = OptimizePropagations(search._propagations, regToWidth, memory.get());

            state = State::Done;
        }
        catch (const std::exception&)
        {
            // Thrown again by the thread that asks for the result
        }

        {
            std::unique_lock<std::mutex> lock(_lock);

            search._state = state;
        }

        _searchCompleted.notify_all();
    }
}

FifoPropagations PropagationSearches::Optimize(const BasicBlock& basicBlock, const Propagations& propagations,
                                               const RegToWidth& regToWidth)
{
    const auto it = _basicBlockToSearch.find(&basicBlock);

    if (it != _basicBlockToSearch.end())
    {
        Search& search = *(it->second);

        bool sameInput = (search._propagations == propagations);

        if (sameInput)
        {
            for (const auto& p : search._widths)
            {
                sameInput = sameInput && (regToWidth(p.first) == p.second);
            }
        }

        std::unique_lock<std::mutex> lock(_lock);

        if (State::Waiting == search._state)
        {
            search._state = State::Dropped;
        }

        if (sameInput)
        {
            _searchCompleted.wait(lock, [&]() { return State::Running != search._state; });

            if (State::Done == search._state)
            {
                return std::move(search._fifos);
            }
        }
    }

    return OptimizePropagations(propagations, regToWidth);
}

void LocalDataPropagation(Program& program, BasicBlock& basicBlock, RegisterSetMap& liveInMap,
                          const std::unordered_set<const BasicBlock*>& returnSites, PropagationSearches& searches)
{
    if (!AllowsLocalDataPropagation(basicBlock))
    {
        return;
    }

    KG_BNB_TIME(LocalDataPropagationTotal);

    const Propagations propagationCandidates = [&]()
    {
        KG_BNB_TIME(GetDataPropagationsTotal);

        return GetDataPropagations(program, basicBlock, liveInMap, returnSites);
    }();

    const auto regToWidth = [&](const size_t registerIndex)
    {
        assert(registerIndex < program._registerTable.size());

        const auto& rd = program._registerTable[registerIndex];

        assert(rd._type == RegisterType::Local);

        return rd._width;
    };

    const FifoPropagations fifos = searches.Optimize(basicBlock, propagationCandidates, regToWidth);

    const RenamedRegisterMap renamedRegisterMap = InsertLocalDataPropagationFifos(program, basicBlock, fifos);

    RenameFifoPropagatedRegisters(program, basicBlock, renamedRegisterMap, liveInMap, returnSites);
}
