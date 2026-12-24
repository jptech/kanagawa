// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#include "pch.h"

enum class AtomicBlockSchedulingPass
{
    // Try register ratios up to the max specified by configuration
    Default = 0,
    // Use the maximum register ratio but allow overpacking the last pipeline stage
    IgnorePathLengthExceeded = 1,
    // Schedule as early as possible, ignoring register ratio
    IgnoreRegisterRatio = 2,
    RemovePredication = 3,
    ReadLatencyOne = 4,
    Count
};

// A schedule: for each pipeline stage, the operations that run in it
typedef std::map<size_t, std::list<const Operation*>> schedule_t;

size_t GetSchedulePipelineStageCount(const schedule_t& schedule);
size_t ScoreSchedule(const Program& program, const schedule_t& schedule);
bool IsGlobalRawWawHazard(const Program& program, const Operation& srcOp, const Operation& dstOp);

// kgrust: debugging switches of the scheduler, read from the environment once. All are off unless set, and
// none changes what is scheduled.
//   KG_BACKEND_SCHED_VERIFY=1   check every incremental schedule against a complete scheduling pass, and its score
//                       against ScoreSchedule; abort on the first difference
//   KG_BACKEND_SCHED_FULL=1     never schedule incrementally (every trial is a complete pass)
//   KG_BACKEND_SCHED_INJECT=N   treat every Nth incremental trial as if it had failed, part of the way through or at
//                       the end (exercises the fallback)
struct SchedulerSwitches
{
    bool _verify;
    bool _full;
    size_t _inject;

    static const SchedulerSwitches& Get()
    {
        static const SchedulerSwitches switches = Read();

        return switches;
    }

  private:
    static SchedulerSwitches Read()
    {
        SchedulerSwitches result = {};

        const char* const inject = std::getenv("KG_BACKEND_SCHED_INJECT");

        result._verify = kg::EnvSwitch("KG_BACKEND_SCHED_VERIFY");
        result._full = kg::EnvSwitch("KG_BACKEND_SCHED_FULL");
        result._inject = inject ? static_cast<size_t>(strtoull(inject, nullptr, 10)) : 0;

        return result;
    }
};

// Assigns the operations (nodes) of one basic block to pipeline stages, subject to constraints between pairs
// of nodes.
//
// A complete pass (FullPass) visits the nodes in a fixed topological order. Each node is placed at
// min(range.begin + delay, range.end - 1), where the range is the intersection of the constraints from the nodes
// placed before it. A constraint may depend on the logic depth ("path length") of registers in the stage of its
// source node at the moment the source node was placed, and on the range of its target so far. Placing a node
// inside an atomic block can fail; then one atomic block's parameters are relaxed and the pass starts again.
//
// ScheduleBasicBlock retimes: it bumps the delay of one node and asks for the new schedule and its score, many
// times. As long as passes do not fail, the schedule is a pure function of the delays, evaluated node by node in
// the fixed order, so a trial only re-evaluates the nodes that can observe the change (PureTrial). Anything else
// (a failed placement, an operation that would be modified) falls back to complete passes, which do exactly what
// upstream's scheduler did, in the same order.
//
// Most trials that move many nodes push a stage barrier one stage later, with everything behind it, and are rejected
// because of that. The next such trial ends with a schedule that is nearly the same. So 2 schedules are maintained:
// the current one, where every trial starts, and _otherSchedule, which is left as the last long trial computed it.
// A trial that turns out to be long is abandoned and starts again from there.
class ConstraintScheduler
{
  public:
    // Allowable range of pipeline stages for a node
    // (i, i+1) means that a node can only be scheduled in stage i
    struct Range
    {
        size_t _begin;
        size_t _end;

        Range() : _begin(std::numeric_limits<size_t>::max()), _end(0) {}

        Range(const size_t begin, const size_t end) : _begin(begin), _end(end) { assert(begin < end); }

        static Range Infinite()
        {
            const Range result = {0, std::numeric_limits<size_t>::max()};

            return result;
        }

        void Intersect(const Range& rhs)
        {
            _begin = std::max(_begin, rhs._begin);
            _end = std::min(_end, rhs._end);
        }
    };

    // A node is realy just an index into a vector
    typedef size_t node_t;

    ConstraintScheduler(const Program& program, const OperationListDependencyGraph& dependencyGraph)
        : _program(program), _dependencyGraph(dependencyGraph),
          _logicLevelsPerPipelineStage(GetCodeGenConfig()._logicRegisterRatio), _finalized(false), _complete(false),
          _stateValid(false), _pure(false), _pureRetry(true), _mutationCount(0), _failureCount(0), _maxStage(0),
          _scoreRead(0), _neverReadWidth(0), _neverReadWrite(0), _savedMaxStage(0), _savedScoreRead(0),
          _savedNeverReadWrite(0), _regStamp(0), _injectCounter(0)
    {
        // Atomic blocks are numbered densely, one per BeginAtomic operation
        const size_t atomicBlockCount = dependencyGraph.atomicBlockIndexToBeginAtomicOp.size();

        _atomicBlockPassIndex.assign(atomicBlockCount, 0);
        _atomicBlockRegisterRatio.assign(atomicBlockCount, GetCodeGenConfig()._logicRegisterRatio);
    }

    // denseSrcReg/denseDstReg: the registers read and written by the operation, for path length tracking
    node_t AddNode(const Operation* const operation, const size_t minPipelineStage, const size_t pathLength,
                   const std::vector<size_t>& denseSrcReg, const std::vector<size_t>& denseDstReg)
    {
        assert(!_finalized);

        const size_t result = _op.size();

        _op.push_back(operation);
        _minStage.push_back(minPipelineStage);
        _pathLength.push_back(pathLength);
        _outputRoutingDelay.push_back(static_cast<uint32_t>(GetOutputRoutingDelay(operation->_opcode)));

        _srcRegBegin.push_back(static_cast<uint32_t>(_srcRegs.size()));
        for (const size_t reg : denseSrcReg)
        {
            _srcRegs.push_back(static_cast<uint32_t>(reg));
        }

        _dstRegBegin.push_back(static_cast<uint32_t>(_dstRegs.size()));
        for (const size_t reg : denseDstReg)
        {
            _dstRegs.push_back(static_cast<uint32_t>(reg));
        }

        // The (static) atomic blocks that contain this operation, innermost last
        const auto it = _dependencyGraph.operationToAtomicBlockIndex.find(operation);

        if (it == _dependencyGraph.operationToAtomicBlockIndex.end())
        {
            _inAtomicBlock.push_back(0);
            _innerAtomicBlock.push_back(0);
        }
        else
        {
            _inAtomicBlock.push_back(1);
            _innerAtomicBlock.push_back(it->second.back());
        }

        _totalConstraints.push_back(0);
        _outBuild.emplace_back();

        return result;
    }

    // True if the operation of the node is inside an atomic block
    bool IsInAtomicBlock(const node_t node) const { return 0 != _inAtomicBlock[node]; }

    // The target must be scheduled at or after (the stage of the source) + beginOffset
    void AddOffsetConstraint(const node_t src, const node_t dst, const size_t beginOffset)
    {
        Constraint constraint = {};

        constraint._kind = ConstraintKind::Offset;
        constraint._beginOffset = beginOffset;

        AddConstraint(src, dst, constraint);
    }

    // The target must be scheduled in [(the stage of the source) + beginOffset, (the stage of the source) +
    // endOffset)
    void AddOffsetConstraint(const node_t src, const node_t dst, const size_t beginOffset, const size_t endOffset)
    {
        Constraint constraint = {};

        constraint._kind = ConstraintKind::OffsetWithEnd;
        constraint._beginOffset = beginOffset;
        constraint._endOffset = endOffset;

        AddConstraint(src, dst, constraint);
    }

    // Data dependency (or type barrier) between 2 operations
    void AddDataHazardConstraint(const node_t src, const node_t dst, const size_t inputRoutingDelay,
                                 const bool isLoadMemoryPredicateConstraint,
                                 const bool isExternCallPredicateConstraint)
    {
        DataHazard dataHazard = {};

        dataHazard._srcNode = static_cast<uint32_t>(src);
        dataHazard._dstNode = static_cast<uint32_t>(dst);
        dataHazard._inputRoutingDelay = inputRoutingDelay;
        dataHazard._isLoadMemoryPredicateConstraint = isLoadMemoryPredicateConstraint;
        dataHazard._isExternCallPredicateConstraint = isExternCallPredicateConstraint;

        // Registers written by the source and read by the destination
        dataHazard._sharedRegBegin = static_cast<uint32_t>(_sharedRegs.size());

        if (inputRoutingDelay > 0)
        {
            for (uint32_t i = _srcRegBegin[dst]; i < SrcRegEnd(dst); i++)
            {
                bool shared = false;

                for (uint32_t j = _dstRegBegin[src]; j < DstRegEnd(src); j++)
                {
                    if (_dstRegs[j] == _srcRegs[i])
                    {
                        shared = true;
                    }
                }

                if (shared)
                {
                    _sharedRegs.push_back(_srcRegs[i]);
                }
            }
        }

        dataHazard._sharedRegEnd = static_cast<uint32_t>(_sharedRegs.size());

        Constraint constraint = {};

        constraint._kind = ConstraintKind::DataHazard;
        constraint._index = static_cast<uint32_t>(_dataHazards.size());

        _dataHazards.push_back(dataHazard);

        AddConstraint(src, dst, constraint);
    }

    // srcOp has a hardened output register, dstOp has a hardened input register
    // constraintDst is scheduled at least 2 stages after src while that remains true
    void AddHardenedRegisterConstraint(const node_t src, const node_t constraintDst, const Operation* const srcOp,
                                       const Operation* const dstOp)
    {
        HardenedRegister hardenedRegister = {};

        hardenedRegister._srcOp = srcOp;
        hardenedRegister._dstOp = dstOp;

        Constraint constraint = {};

        constraint._kind = ConstraintKind::HardenedRegister;
        constraint._index = static_cast<uint32_t>(_hardenedRegisters.size());

        _hardenedRegisters.push_back(hardenedRegister);

        AddConstraint(src, constraintDst, constraint);
    }

    // Called once, after all nodes and constraints have been added
    // originalToDenseRegisterMap maps register table indices to the indices passed to AddNode
    void Finalize(const std::map<size_t, size_t>& originalToDenseRegisterMap)
    {
        assert(!_finalized);
        _finalized = true;

        const size_t nodeCount = _op.size();
        const size_t denseRegisterCount = originalToDenseRegisterMap.size();

        _originalToDenseRegisterMap = &originalToDenseRegisterMap;

        _srcRegBegin.push_back(static_cast<uint32_t>(_srcRegs.size()));
        _dstRegBegin.push_back(static_cast<uint32_t>(_dstRegs.size()));

        // Flatten constraints, keeping each node's constraints in the order they were added
        _outBegin.resize(nodeCount + 1);

        for (size_t i = 0; i < nodeCount; i++)
        {
            _outBegin[i] = static_cast<uint32_t>(_out.size());

            _out.insert(_out.end(), _outBuild[i].begin(), _outBuild[i].end());
        }

        _outBegin[nodeCount] = static_cast<uint32_t>(_out.size());

        {
            std::vector<std::vector<Constraint>> empty;
            _outBuild.swap(empty);
        }

        // The order in which a pass places nodes. It depends only on the constraint graph:
        // start with the nodes that no constraint targets (in node order), then repeatedly take the nodes that
        // became ready while placing the previous group, in the order they became ready.
        {
            std::vector<uint32_t> pendingConstraints(_totalConstraints);

            std::vector<uint32_t> readyNodes;
            std::vector<uint32_t> newReadyNodes;

            for (size_t i = 0; i < nodeCount; i++)
            {
                if (0 == pendingConstraints[i])
                {
                    readyNodes.push_back(static_cast<uint32_t>(i));
                }
            }

            _order.reserve(nodeCount);

            while (!readyNodes.empty())
            {
                newReadyNodes.clear();

                for (const uint32_t nodeIndex : readyNodes)
                {
                    _order.push_back(nodeIndex);

                    for (uint32_t i = _outBegin[nodeIndex]; i < _outBegin[nodeIndex + 1]; i++)
                    {
                        const uint32_t targetNode = _out[i]._targetNode;

                        assert(pendingConstraints[targetNode] > 0);
                        pendingConstraints[targetNode]--;

                        if (0 == pendingConstraints[targetNode])
                        {
                            newReadyNodes.push_back(targetNode);
                        }
                    }
                }

                readyNodes.swap(newReadyNodes);
            }

            // False if the graph has a cycle: FullPass asserts it once the nodes that can be placed are, as
            // upstream did (assert throws in release builds, ship_assert.h)
            _complete = (_order.size() == nodeCount);

            _pos.assign(nodeCount, c_noNode);

            for (size_t p = 0; p < _order.size(); p++)
            {
                _pos[_order[p]] = static_cast<uint32_t>(p);
            }
        }

        // For each register, the nodes that write it and the nodes that read it, in placement order
        BuildRegisterIndex(_dstRegBegin, _dstRegs, denseRegisterCount, _writerBegin, _writers);
        BuildRegisterIndex(_srcRegBegin, _srcRegs, denseRegisterCount, _readerBegin, _readers);

        _delay.assign(nodeCount, 0);
        _stage.assign(nodeCount, 0);
        _len.assign(nodeCount, 0);
        _routing.assign(nodeCount, 0);
        _range.resize(nodeCount);
    }

    // Schedules with the current delays.  For atomic blocks that contain operations with registered input/output
    // multiple attempts may be needed
    void ScheduleOnce()
    {
        assert(_finalized);

        _pure = false;

        bool didSchedule = false;

        while (!didSchedule)
        {
            didSchedule = FullPass();
        }
    }

    // Number of pipeline stages in the current schedule
    size_t GetStageCount() const
    {
        size_t result = 0;

        for (const uint32_t nodeIndex : _order)
        {
            result = std::max(result, _stage[nodeIndex] + 1);
        }

        return result;
    }

    // The pipeline stage of a node in the current schedule
    size_t GetStage(const node_t node) const { return _stage[node]; }

    // True if the node is placed by the scheduler (always, unless the constraints are cyclic)
    bool IsScheduled(const node_t node) const { return _pos[node] != c_noNode; }

    // The current schedule, operations within a stage in the order they were placed
    schedule_t GetSchedule() const
    {
        schedule_t schedule;

        for (const uint32_t nodeIndex : _order)
        {
            schedule[_stage[nodeIndex]].push_back(_op[nodeIndex]);
        }

        return schedule;
    }

    // Delay `node` by 1 more stage and schedule again
    // Returns the score and stage count of the new schedule
    // Must be followed by AcceptTrial or RejectTrial
    void BeginTrial(const node_t node, size_t& newScore, size_t& newStageCount)
    {
        const SchedulerSwitches& switches = SchedulerSwitches::Get();

        if (!_pure && _pureRetry && _complete && !switches._full)
        {
            // Try to (re)enter incremental mode: needs a schedule for the current delays that no pass could fail on
            _pureRetry = false;

            EnterPure();
        }

        ++_delay[node];

        if (_pure)
        {
            // KG_BACKEND_SCHED_INJECT: abandon this trial after some number of nodes, or once it is complete
            bool inject = false;
            size_t abandonAfter = std::numeric_limits<size_t>::max();

            if ((switches._inject > 0) && (0 == (++_injectCounter % switches._inject)))
            {
                inject = true;
                abandonAfter = (_injectCounter / switches._inject) % 8;
            }

            bool tooLong = false;

            bool ok = PureTrial(static_cast<uint32_t>(node), abandonAfter, &tooLong);

            if (tooLong)
            {
                ok = PureTrialFromOtherSchedule(static_cast<uint32_t>(node), abandonAfter);
            }

            if (ok && inject)
            {
                UndoPureTrial();
                ok = false;
            }

            if (ok)
            {
                newScore = PureScore();
                newStageCount = _maxStage + 1;

                if (switches._verify)
                {
                    VerifyPureState("trial");
                }

                return;
            }

            // The incremental schedule is not available for these delays, PureTrial left the state as it was
            LeaveOtherSchedule();

            _pure = false;
            _pureRetry = true;
        }

        const size_t mutationCountBefore = _mutationCount;
        const size_t failureCountBefore = _failureCount;

        ScheduleOnce();

        if ((mutationCountBefore != _mutationCount) || (failureCountBefore != _failureCount))
        {
            // Atomic block parameters (or operations) changed
            _pureRetry = true;
        }

        const schedule_t schedule = GetSchedule();

        newScore = ScoreSchedule(_program, schedule);
        newStageCount = GetSchedulePipelineStageCount(schedule);
    }

    // Keep the delay added by BeginTrial
    void AcceptTrial(const node_t node)
    {
        if (_pure)
        {
            _undoNodes.clear();
            _undoCosts.clear();
            _undoOffsets.clear();

            if (_inOtherSchedule)
            {
                // The other schedule becomes the current one, and has to be copied before it is used again
                _inOtherSchedule = false;
                _otherScheduleValid = false;
            }
            else
            {
                _otherScheduleNodes.push_back(static_cast<uint32_t>(node));
            }
        }
        else
        {
            // The delays changed
            _pureRetry = true;
        }
    }

    // Remove the delay added by BeginTrial
    void RejectTrial(const node_t node)
    {
        if (_inOtherSchedule)
        {
            // The other schedule keeps the delay until it is used again
            _undoNodes.clear();
            _undoCosts.clear();
            _undoOffsets.clear();

            _otherScheduleNodes.push_back(static_cast<uint32_t>(node));

            LeaveOtherSchedule();
        }
        else if (_pure)
        {
            UndoPureTrial();
        }
        else
        {
            // The schedule in _stage is no longer the schedule of the current delays
            _stateValid = false;
        }

        --_delay[node];

        if (_pure && SchedulerSwitches::Get()._verify)
        {
            VerifyPureState("reject");
        }
    }

    // Schedule with the current delays, if the current schedule is not already that
    void Finish()
    {
        if (!(_pure || _stateValid))
        {
            ScheduleOnce();
        }
        else if (SchedulerSwitches::Get()._verify)
        {
            VerifyFullPass("finish");
        }
    }

  private:
    enum class ConstraintKind : uint8_t
    {
        // begin = srcStage + _beginOffset
        Offset,
        // begin = srcStage + _beginOffset, end = srcStage + _endOffset
        OffsetWithEnd,
        DataHazard,
        HardenedRegister
    };

    struct Constraint
    {
        uint32_t _targetNode;
        ConstraintKind _kind;
        // Index into _dataHazards or _hardenedRegisters
        uint32_t _index;
        size_t _beginOffset;
        size_t _endOffset;
    };

    struct DataHazard
    {
        uint32_t _srcNode;
        uint32_t _dstNode;
        size_t _inputRoutingDelay;
        bool _isLoadMemoryPredicateConstraint;
        bool _isExternCallPredicateConstraint;
        // Range in _sharedRegs
        uint32_t _sharedRegBegin;
        uint32_t _sharedRegEnd;
    };

    struct HardenedRegister
    {
        const Operation* _srcOp;
        const Operation* _dstOp;
    };

    // A constraint, seen from its target
    struct InConstraint
    {
        uint32_t _srcNode;
        // DataHazard: index into _dataHazards.  Other kinds: index into _out
        uint32_t _index;
        ConstraintKind _kind;
    };

    // One end of an Offset constraint: the node at the other end, and the offset
    struct OffsetEdge
    {
        uint32_t _node;
        uint32_t _offset;
    };

    struct OffsetUndo
    {
        uint32_t _node;
        uint32_t _count;
        size_t _max;
    };

    // What a data hazard constraint reads from the operations and from the atomic block parameters,
    // which do not change while the schedule is maintained incrementally
    enum : uint8_t
    {
        // The constraint does nothing (it is for a predicate that has been removed)
        c_hazardNop = 1,
        // The target runs after the stage of the source, whatever the path lengths are
        c_hazardNextStage = 2,
        // The target has input routing delay that is accounted for
        c_hazardRouting = 4,
        c_hazardIgnoreRegisterRatio = 8,
        c_hazardIgnorePathLengthExceeded = 16,
        // The target is a MovLatencyPlaceholder
        c_hazardImmediatelyAfter = 32
    };

    struct NodeUndo
    {
        uint32_t _node;
        uint32_t _len;
        size_t _stage;
    };

    struct CostUndo
    {
        uint32_t _reg;
        size_t _cost;
    };

    // The members of ConstraintScheduler with the same names, for the schedule that is not in them
    struct Schedule
    {
        std::vector<size_t> _stage;
        std::vector<uint32_t> _len;
        std::vector<size_t> _offsetMax;
        std::vector<uint32_t> _offsetMaxCount;
        std::vector<size_t> _regCost;
        std::vector<uint32_t> _stageNodeCount;
        size_t _maxStage = 0;
        size_t _scoreRead = 0;
        size_t _neverReadWrite = 0;
    };

    static constexpr uint32_t c_noNode = std::numeric_limits<uint32_t>::max();

    // A trial is long if it re-evaluates more nodes than this, counting some more for a node with many constraints
    static constexpr size_t c_longTrial = 16;
    static constexpr size_t c_constraintsPerNode = 16;

    // Stages at or beyond this are left to complete passes
    static constexpr size_t c_maxPureStage = (1ull << 24);

    // Offset constraints with an offset beyond this are not treated specially by incremental scheduling
    // (a stage plus an offset must not wrap around)
    static constexpr size_t c_maxPlainOffset = (1ull << 20);

    uint32_t SrcRegEnd(const size_t node) const
    {
        return ((node + 1) < _srcRegBegin.size()) ? _srcRegBegin[node + 1] : static_cast<uint32_t>(_srcRegs.size());
    }

    uint32_t DstRegEnd(const size_t node) const
    {
        return ((node + 1) < _dstRegBegin.size()) ? _dstRegBegin[node + 1] : static_cast<uint32_t>(_dstRegs.size());
    }

    void AddConstraint(const node_t src, const node_t dst, Constraint& constraint)
    {
        assert(!_finalized);
        assert(src < _op.size());
        assert(dst < _op.size());
        assert(src != dst);

        // Track that there is another constraint targeting the destination
        _totalConstraints[dst]++;

        // Add the constraint to the source
        constraint._targetNode = static_cast<uint32_t>(dst);

        _outBuild[src].push_back(constraint);
    }

    // For each register: the placed nodes that list it in regs, in placement order, each node once
    void BuildRegisterIndex(const std::vector<uint32_t>& regBegin, const std::vector<uint32_t>& regs,
                            const size_t denseRegisterCount, std::vector<uint32_t>& indexBegin,
                            std::vector<uint32_t>& index) const
    {
        std::vector<uint32_t> lastNode(denseRegisterCount, c_noNode);

        indexBegin.assign(denseRegisterCount + 1, 0);

        for (const uint32_t nodeIndex : _order)
        {
            for (uint32_t i = regBegin[nodeIndex]; i < regBegin[nodeIndex + 1]; i++)
            {
                const uint32_t reg = regs[i];

                if (lastNode[reg] != nodeIndex)
                {
                    lastNode[reg] = nodeIndex;
                    indexBegin[reg + 1]++;
                }
            }
        }

        for (size_t reg = 0; reg < denseRegisterCount; reg++)
        {
            indexBegin[reg + 1] += indexBegin[reg];
        }

        index.resize(indexBegin[denseRegisterCount]);

        std::vector<uint32_t> cursor(indexBegin.begin(), indexBegin.end() - 1);

        std::fill(lastNode.begin(), lastNode.end(), c_noNode);

        for (const uint32_t nodeIndex : _order)
        {
            for (uint32_t i = regBegin[nodeIndex]; i < regBegin[nodeIndex + 1]; i++)
            {
                const uint32_t reg = regs[i];

                if (lastNode[reg] != nodeIndex)
                {
                    lastNode[reg] = nodeIndex;
                    index[cursor[reg]++] = nodeIndex;
                }
            }
        }
    }

    // The number of levels of logic from the start of pipeline stage `stage` to register `reg`,
    // after the nodes at positions [0, boundPos) of the current pass have been placed.
    //
    // Placing a node in stage S sets the path length of each register it writes: to the node's own path length
    // in stage S and, if the node has output routing delay and a registered output, to that delay in stage S+1.
    // The most recent placement wins.
    uint32_t PathLengthAt(const size_t stage, const uint32_t reg, const uint32_t boundPos) const
    {
        const uint32_t begin = _writerBegin[reg];

        for (uint32_t i = _writerBegin[reg + 1]; i > begin; i--)
        {
            const uint32_t writer = _writers[i - 1];

            if (_pos[writer] >= boundPos)
            {
                continue;
            }

            const size_t writerStage = _stage[writer];

            if (writerStage == stage)
            {
                return _len[writer];
            }

            if (_routing[writer] && ((writerStage + 1) == stage))
            {
                return _outputRoutingDelay[writer];
            }
        }

        return 0;
    }

    // DSP/Memory with output routing delay: the delay is accounted for in the next pipeline stage
    // Output routing delay is ignored if output registers are disabled
    bool HasOutputRouting(const uint32_t nodeIndex) const
    {
        return (_outputRoutingDelay[nodeIndex] > 0) && OperationHasRegisteredOutput(*_op[nodeIndex]);
    }

    // Input path length plus the path length of the operation itself, as stored in a path length map
    uint32_t NodePathLength(const uint32_t nodeIndex, const uint32_t pos, const size_t pipelineStage) const
    {
        size_t maxSrcPathLength = 0;

        for (uint32_t i = _srcRegBegin[nodeIndex]; i < _srcRegBegin[nodeIndex + 1]; i++)
        {
            const size_t srcPathLength = PathLengthAt(pipelineStage, _srcRegs[i], pos);

            maxSrcPathLength = std::max(maxSrcPathLength, srcPathLength);
        }

        return static_cast<uint32_t>(maxSrcPathLength + _pathLength[nodeIndex]);
    }

    // Narrows the allowed range of the target of a constraint, given the stage of the source of the constraint
    // boundPos: (the position of the source) + 1
    // If allowMutation is false, returns false where the constraint would otherwise modify an operation
    bool ApplyConstraint(const Constraint& constraint, const size_t srcPipelineStage, Range& allowedRange,
                         const uint32_t boundPos, const bool allowMutation)
    {
        switch (constraint._kind)
        {
        case ConstraintKind::Offset:
            allowedRange._begin = std::max(allowedRange._begin, srcPipelineStage + constraint._beginOffset);
            return true;

        case ConstraintKind::OffsetWithEnd:
            allowedRange._begin = std::max(allowedRange._begin, srcPipelineStage + constraint._beginOffset);
            allowedRange._end = std::min(allowedRange._end, srcPipelineStage + constraint._endOffset);
            return true;

        case ConstraintKind::HardenedRegister:
        {
            const HardenedRegister& hardenedRegister = _hardenedRegisters[constraint._index];

            const Operation* const srcOp = hardenedRegister._srcOp;
            const Operation* const dstOp = hardenedRegister._dstOp;

            // Double-check that input/output registers are still enabled
            // if scheduling previously failed for a containing atomic block
            // then the operations may have been modified to disable hardened registers
            const bool srcHasRegisteredOutput = OperationHasRegisteredOutput(*srcOp);
            const bool dstHasRegisteredInput = OperationHasRegisteredInput(*dstOp);

            const bool srcHasHardenedOutput = srcHasRegisteredOutput && OpcodeUsesHardenedRegisters(srcOp->_opcode);
            const bool dstHasHardenedInput = dstHasRegisteredInput && OpcodeUsesHardenedRegisters(dstOp->_opcode);

            if (srcHasHardenedOutput && dstHasHardenedInput)
            {
                allowedRange._begin = std::max(allowedRange._begin, srcPipelineStage + 2);
            }

            return true;
        }

        case ConstraintKind::DataHazard:
            return ApplyDataHazard(_dataHazards[constraint._index], srcPipelineStage, allowedRange, boundPos,
                                   allowMutation);

        default:
            assert(false);
            return true;
        }
    }

    bool ApplyDataHazard(const DataHazard& dataHazard, const size_t srcPipelineStage, Range& allowedRange,
                         const uint32_t boundPos, const bool allowMutation)
    {
        const Operation* const srcOp = _op[dataHazard._srcNode];
        const Operation* const dstOp = _op[dataHazard._dstNode];

        Range newConstraint = Range::Infinite();

        const bool srcOperationInAtomicBlock = (0 != _inAtomicBlock[dataHazard._srcNode]);

        size_t srcAtomicBlockIndex = 0;
        if (srcOperationInAtomicBlock)
        {
            srcAtomicBlockIndex = _innerAtomicBlock[dataHazard._srcNode];
        }

        if (Opcode::LoadMemory == srcOp->_opcode)
        {
            if (srcOperationInAtomicBlock)
            {
                const size_t srcAtomicBlockPass = _atomicBlockPassIndex[srcAtomicBlockIndex];

                if (srcAtomicBlockPass >= static_cast<size_t>(AtomicBlockSchedulingPass::ReadLatencyOne))
                {
                    // Scheduling of this atomic block failed previous
                    // Disable the memory output register
                    // To relax constraints
                    if (srcOp->_flags._loadMemory._readLatency != 1)
                    {
                        if (!allowMutation)
                        {
                            return false;
                        }

                        const_cast<Operation*>(srcOp)->_flags._loadMemory._readLatency = 1;

                        _mutationCount++;
                    }
                }
            }
        }

        const bool dstOperationInAtomicBlock = (0 != _inAtomicBlock[dataHazard._dstNode]);

        size_t relaxedLogicLevels = _logicLevelsPerPipelineStage;
        bool ignoreRegisterRatio = false;
        bool ignorePathLengthExceeded = false;

        if (dstOperationInAtomicBlock)
        {
            const size_t dstAtomicBlockIndex = _innerAtomicBlock[dataHazard._dstNode];

            // Use register ratio for atomic block if src and dst are in
            // same atomic block
            if (srcOperationInAtomicBlock && srcAtomicBlockIndex == dstAtomicBlockIndex)
            {
                relaxedLogicLevels = _atomicBlockRegisterRatio[dstAtomicBlockIndex];
                assert(relaxedLogicLevels >= _logicLevelsPerPipelineStage);
            }

            const size_t dstAtomicBlockPass = _atomicBlockPassIndex[dstAtomicBlockIndex];

            // Check to see if scheduling of this atomic block failed previously
            // and the path length or register ratio should be ignored to relax constraints
            ignorePathLengthExceeded =
                (dstAtomicBlockPass >= static_cast<size_t>(AtomicBlockSchedulingPass::IgnorePathLengthExceeded));
            ignoreRegisterRatio =
                (dstAtomicBlockPass >= static_cast<size_t>(AtomicBlockSchedulingPass::IgnoreRegisterRatio));

            if (dataHazard._isLoadMemoryPredicateConstraint)
            {
                assert(Opcode::LoadMemory == dstOp->_opcode);

                const RegisterDescription& memoryDesc =
                    _program._registerTable[dstOp->_src[0].GetAccessedRegister()._registerIndex];

                if ((dstAtomicBlockPass >= static_cast<size_t>(AtomicBlockSchedulingPass::RemovePredication)) &&
                    !memoryDesc.Memory().HasReadArbitration() && dstOp->_flags._loadMemory._isPredicated)
                {
                    if (!allowMutation)
                    {
                        return false;
                    }

                    // If no read arbitration is needed, then predication is for
                    // power savings only, and does not affect correctness
                    // Remove the predication if scheduling cannot
                    // be satisified otherwise
                    const_cast<Operation*>(dstOp)->_flags._loadMemory._isPredicated = false;

                    // remove the predicate operand
                    const_cast<Operation*>(dstOp)->_src.pop_back();

                    assert(2 == dstOp->_src.size());

                    _mutationCount++;
                }

                if (!dstOp->_flags._loadMemory._isPredicated)
                {
                    // If predication was removed previously
                    // and this constraint is for the predicate, then
                    // treat the constraint as a nop
                    return true;
                }
            }
            else if (dataHazard._isExternCallPredicateConstraint)
            {
                assert(Opcode::InlineExternalModule == dstOp->_opcode);
                assert(dstOp->_flags._callInlineExternalModule._isPure);

                if (dstAtomicBlockPass >= static_cast<size_t>(AtomicBlockSchedulingPass::RemovePredication))
                {
                    if (allowMutation)
                    {
                        // Upstream assigns on every pass, only the first assignment modifies the operation
                        if (!(dstOp->_src[0] == SourceOperand(1)))
                        {
                            _mutationCount++;
                        }

                        // Scheduling has failed with the predicate
                        // Remove the predicate by setting it to a hard-coded 1
                        const_cast<Operation*>(dstOp)->_src[0] = SourceOperand(1);
                    }
                    else if (!(dstOp->_src[0] == SourceOperand(1)))
                    {
                        return false;
                    }
                }

                if (dstOp->_src[0] == SourceOperand(1))
                {
                    // If predication was removed previously
                    // and this constraint is for the predicate, then
                    // treat the constraint as a nop
                    return true;
                }
            }
        }

        // Determine if the desired logic/register ratio would be exceeded if dstOp was placed in the same stage
        // as srcOp
        size_t maxSrcPathLength = 0;

        for (uint32_t i = _srcRegBegin[dataHazard._dstNode]; i < _srcRegBegin[dataHazard._dstNode + 1]; i++)
        {
            const size_t srcPathLength = PathLengthAt(srcPipelineStage, _srcRegs[i], boundPos);

            maxSrcPathLength = std::max(maxSrcPathLength, srcPathLength);
        }

        const size_t inputPlusOperationLength = maxSrcPathLength + _pathLength[dataHazard._dstNode];

        const bool srcHasRegisteredOutput = OperationHasRegisteredOutput(*srcOp);
        const bool dstHasRegisteredInput = OperationHasRegisteredInput(*dstOp);

        const bool globalRawWawHazard = IsGlobalRawWawHazard(_program, *srcOp, *dstOp);

        bool hasSlackForRouting = true;

        // Input routing delay of the destination operation is ignored
        // if the destination operation is in an atomic block
        // because the additional constraints from routing delay
        // may make scheduling impossible
        if ((dataHazard._inputRoutingDelay > 0) && !dstOperationInAtomicBlock)
        {
            assert(dstHasRegisteredInput);

            // There is a routing delay to get from the source operation
            // to the destination operation.  Determine if there is
            // enough slack in srcPipelineStage to account for the
            // routing.  If there is enough slack, then the destination
            // operation can run in srcPipelineStage + 1 Otherwise, the
            // destination operation must run in srcPipelineStage + 2
            for (uint32_t i = dataHazard._sharedRegBegin; i < dataHazard._sharedRegEnd; i++)
            {
                if ((PathLengthAt(srcPipelineStage, _sharedRegs[i], boundPos) + dataHazard._inputRoutingDelay) >
                    relaxedLogicLevels)
                {
                    // There is not enough slack in srcPipelineStage to
                    // schedule the memory/dsp in srcPipelineStage + 1
                    hasSlackForRouting = false;
                }
            }
        }

        // True if the logic/register ratio threshold would be exceeded
        const bool pathLengthExceeded = (inputPlusOperationLength > relaxedLogicLevels);

        // True if other constraints (atomic block size) allow scheduling the destination operation in another
        // pipeline stage
        const bool canMoveToNextStage = !ignoreRegisterRatio && (allowedRange._end > (srcPipelineStage + 1));

        // The only case where there should be an upper bound on pipeline stage is:
        // When the destination is in an atomic block
        assert(canMoveToNextStage || dstOperationInAtomicBlock);

        const bool isBeginAtomic = Opcode::BeginAtomic == dstOp->_opcode;

        // Data dependency requires that
        //   The dstNode must be scheduled at a pipeline stage >= the srcNode
        //   The logic/register ratio threshold must not be exceeded (unless this would cause the containing
        //   atomic block max depth to be exceeded) If a producer has registered output, the consumer must run
        //   in a pipeline stage after the producer If a consumer has registered input, it must run in a
        //   pipeline stage after the producer If the destination is a BeginAtomic, then it must run in a fresh
        //   pipeline stage If the producer writes to a global and the consumer reads from it or writes to it,
        //   then the consumer must run in a pipeline stage after the producer
        if (!hasSlackForRouting)
        {
            // dstop is a memory/dsp with input routing delay
            // and there is not enough slack in srcPipelineStage to route
            newConstraint._begin = srcPipelineStage + 2;
        }
        else if ((pathLengthExceeded && canMoveToNextStage) || srcHasRegisteredOutput || dstHasRegisteredInput ||
                 globalRawWawHazard || isBeginAtomic)
        {
            newConstraint._begin = srcPipelineStage + 1;
        }
        else if (!pathLengthExceeded || ignorePathLengthExceeded)
        {
            newConstraint._begin = srcPipelineStage;
        }
        else
        {
            // Set impossible constraint to indicate that scheduling failed
            newConstraint._begin = std::numeric_limits<size_t>::max();
            newConstraint._end = 0;
        }

        // MovLatencyPlaceholder is special because it must be scheduled immediately after the producer node
        if (dstOp->_opcode == Opcode::MovLatencyPlaceholder)
        {
            // Registered input and output ensure this
            assert(newConstraint._begin == (srcPipelineStage + 1));
            newConstraint._end = newConstraint._begin + 1;
        }

        allowedRange.Intersect(newConstraint);

        return true;
    }

    // One complete scheduling pass with the current delays
    // Returns false if an atomic block could not be scheduled (its parameters have been relaxed, try again)
    bool FullPass()
    {
        const size_t nodeCount = _op.size();

        // Reset all nodes - to prepare for a new schedule
        for (size_t i = 0; i < nodeCount; i++)
        {
            Range& range = _range[i];

            range = Range::Infinite();
            range._begin = _minStage[i];
        }

        _stateValid = false;

        const size_t mutationCountBefore = _mutationCount;

        const uint32_t orderSize = static_cast<uint32_t>(_order.size());

        for (uint32_t pos = 0; pos < orderSize; pos++)
        {
            const uint32_t nodeIndex = _order[pos];

            const Range& allowedRange = _range[nodeIndex];
            assert(allowedRange._begin < allowedRange._end);

            // Determine which pipeline stage this node will run in
            // AllowedRange bounds the possible range
            // _delay indicates when some nodes should not be scheduled as soon as possible
            const size_t desiredDelay = _delay[nodeIndex];

            const size_t selectedPipelineStage = std::min(allowedRange._begin + desiredDelay, allowedRange._end - 1);

            assert(selectedPipelineStage >= allowedRange._begin);
            assert(selectedPipelineStage < allowedRange._end);

            // Now that the decision has been made, record it: the stage, and the path lengths of the registers
            // written by the node
            _len[nodeIndex] = NodePathLength(nodeIndex, pos, selectedPipelineStage);
            _stage[nodeIndex] = selectedPipelineStage;
            _routing[nodeIndex] = HasOutputRouting(nodeIndex) ? 1 : 0;

            // Track atomic blocks with failing constraints
            std::set<size_t> failingAtomicBlockIndices;

            // Process all constraints that have this node as a source
            for (uint32_t i = _outBegin[nodeIndex]; i < _outBegin[nodeIndex + 1]; i++)
            {
                const Constraint& constraint = _out[i];

                Range& targetRange = _range[constraint._targetNode];

                // Further constrain the allowed range of the target node
                ApplyConstraint(constraint, selectedPipelineStage, targetRange, pos + 1, true);

                // The set of constraints cannot be satisfied
                if (targetRange._begin >= targetRange._end)
                {
                    const Operation* const targetOperation = _op[constraint._targetNode];

                    // Look for atomic block that contains this operation
                    const auto operationToAtomicBlockIndexIt =
                        _dependencyGraph.operationToAtomicBlockIndex.find(targetOperation);

                    if (operationToAtomicBlockIndexIt == _dependencyGraph.operationToAtomicBlockIndex.end())
                    {
                        // If no atomic block contains this operation then
                        // this operation must be a BeginAtomic op.
                        assert(targetOperation->_opcode == Opcode::BeginAtomic);

                        const Operation* const beginAtomicOpPointer = targetOperation;

                        const size_t atomicBlockIndex =
                            SafeLookup(_dependencyGraph.beginAtomicOpToAtomicBlockIndex, beginAtomicOpPointer);

                        failingAtomicBlockIndices.insert(atomicBlockIndex);
                    }
                    else
                    {
                        // Save all atomic blocks that contain this target node
                        for (const size_t atomicBlockIndex : operationToAtomicBlockIndexIt->second)
                        {
                            failingAtomicBlockIndices.insert(atomicBlockIndex);
                        }
                    }
                }
            }

            if (!failingAtomicBlockIndices.empty())
            {
                _failureCount++;

                bool didChangeSchedule = false;

                // Iterate backwards through atomic block indices as a heuristic to start with inner atomics
                // before outer atomics (inner atomics are numbered higher than their corresponding outer atomics)
                std::list<const Operation*> beginAtomicOpPointers;
                for (auto it = failingAtomicBlockIndices.rbegin(); it != failingAtomicBlockIndices.rend(); it++)
                {
                    const size_t atomicBlockIndex = *it;
                    const Operation* const beginAtomicOpPointer =
                        SafeLookup(_dependencyGraph.atomicBlockIndexToBeginAtomicOp, atomicBlockIndex);
                    beginAtomicOpPointers.push_back(beginAtomicOpPointer);

                    const size_t previousPass = _atomicBlockPassIndex[atomicBlockIndex];
                    const size_t previousRegisterRatio = _atomicBlockRegisterRatio[atomicBlockIndex];

                    // Increment register ratio if not at max
                    if (previousRegisterRatio < GetCodeGenConfig()._maxLogicRegisterRatio)
                    {
                        _atomicBlockRegisterRatio[atomicBlockIndex] = previousRegisterRatio + 1;

                        didChangeSchedule = true;
                        break;
                    }
                    // Increment first AtomicBlockSchedulingPass that is not at the max
                    else if (previousPass < static_cast<size_t>(AtomicBlockSchedulingPass::Count))
                    {
                        _atomicBlockPassIndex[atomicBlockIndex] = previousPass + 1;

                        didChangeSchedule = true;
                        break;
                    }
                }

                // All strategies have been tried
                if (!didChangeSchedule)
                {
                    for (const Operation* const beginAtomicOpPointer : beginAtomicOpPointers)
                    {
                        g_compiler->ErrorStream(beginAtomicOpPointer->_flags._atomicBlockDesc._location,
                                                CompileError::BasicBlockNotSchedulable)
                            << "[[schedule()]] constraints are impossible to satisfy";
                    }
                    throw std::runtime_error("Cannot schedule basic block");
                }

                return false;
            }
        }

        // The schedule is a function of the delays alone if no operation was modified while computing it
        _stateValid = (mutationCountBefore == _mutationCount);

        // All nodes should have been scheduled by this point
        assert(_complete);

        return true;
    }

    // An Offset constraint that incremental scheduling folds into _offsetMax
    static bool IsPlainOffset(const Constraint& constraint)
    {
        return (ConstraintKind::Offset == constraint._kind) && (constraint._beginOffset <= c_maxPlainOffset);
    }

    // ApplyDataHazard, with everything that does not depend on the schedule read from _hazardFlags.
    // Never modifies an operation: EnterPure does not enter incremental mode if a constraint would.
    void ApplyDataHazardPure(const uint32_t hazardIndex, const size_t srcPipelineStage, Range& allowedRange,
                             const uint32_t boundPos) const
    {
        const uint8_t flags = _hazardFlags[hazardIndex];

        if (flags & c_hazardNop)
        {
            return;
        }

        const DataHazard& dataHazard = _dataHazards[hazardIndex];

        const size_t relaxedLogicLevels = _hazardLogicLevels[hazardIndex];

        bool hasSlackForRouting = true;

        if (flags & c_hazardRouting)
        {
            for (uint32_t i = dataHazard._sharedRegBegin; i < dataHazard._sharedRegEnd; i++)
            {
                if ((PathLengthAt(srcPipelineStage, _sharedRegs[i], boundPos) + dataHazard._inputRoutingDelay) >
                    relaxedLogicLevels)
                {
                    hasSlackForRouting = false;
                }
            }
        }

        Range newConstraint = Range::Infinite();

        if (!hasSlackForRouting)
        {
            newConstraint._begin = srcPipelineStage + 2;
        }
        else if (flags & c_hazardNextStage)
        {
            // Whether the path length is exceeded makes no difference here
            newConstraint._begin = srcPipelineStage + 1;
        }
        else
        {
            size_t maxSrcPathLength = 0;

            for (uint32_t i = _srcRegBegin[dataHazard._dstNode]; i < _srcRegBegin[dataHazard._dstNode + 1]; i++)
            {
                const size_t srcPathLength = PathLengthAt(srcPipelineStage, _srcRegs[i], boundPos);

                maxSrcPathLength = std::max(maxSrcPathLength, srcPathLength);
            }

            const size_t inputPlusOperationLength = maxSrcPathLength + _pathLength[dataHazard._dstNode];

            const bool pathLengthExceeded = (inputPlusOperationLength > relaxedLogicLevels);

            const bool canMoveToNextStage =
                (0 == (flags & c_hazardIgnoreRegisterRatio)) && (allowedRange._end > (srcPipelineStage + 1));

            if (pathLengthExceeded && canMoveToNextStage)
            {
                newConstraint._begin = srcPipelineStage + 1;
            }
            else if (!pathLengthExceeded || (flags & c_hazardIgnorePathLengthExceeded))
            {
                newConstraint._begin = srcPipelineStage;
            }
            else
            {
                // Set impossible constraint to indicate that scheduling failed
                newConstraint._begin = std::numeric_limits<size_t>::max();
                newConstraint._end = 0;
            }
        }

        if (flags & c_hazardImmediatelyAfter)
        {
            newConstraint._end = newConstraint._begin + 1;
        }

        allowedRange.Intersect(newConstraint);
    }

    // Computes _hazardFlags and _hazardLogicLevels from the operations and atomic block parameters as they are now.
    // Returns false if a complete pass would modify an operation.
    // This mirrors the part of ApplyDataHazard that does not depend on the schedule.
    bool BuildHazardFlags()
    {
        const size_t hazardCount = _dataHazards.size();

        _hazardFlags.assign(hazardCount, 0);
        _hazardLogicLevels.assign(hazardCount, _logicLevelsPerPipelineStage);

        for (size_t hazardIndex = 0; hazardIndex < hazardCount; hazardIndex++)
        {
            const DataHazard& dataHazard = _dataHazards[hazardIndex];

            const Operation* const srcOp = _op[dataHazard._srcNode];
            const Operation* const dstOp = _op[dataHazard._dstNode];

            uint8_t flags = 0;

            const bool srcOperationInAtomicBlock = (0 != _inAtomicBlock[dataHazard._srcNode]);

            size_t srcAtomicBlockIndex = 0;
            if (srcOperationInAtomicBlock)
            {
                srcAtomicBlockIndex = _innerAtomicBlock[dataHazard._srcNode];
            }

            if ((Opcode::LoadMemory == srcOp->_opcode) && srcOperationInAtomicBlock)
            {
                const size_t srcAtomicBlockPass = _atomicBlockPassIndex[srcAtomicBlockIndex];

                if ((srcAtomicBlockPass >= static_cast<size_t>(AtomicBlockSchedulingPass::ReadLatencyOne)) &&
                    (srcOp->_flags._loadMemory._readLatency != 1))
                {
                    // A complete pass would disable the memory output register
                    return false;
                }
            }

            const bool dstOperationInAtomicBlock = (0 != _inAtomicBlock[dataHazard._dstNode]);

            if (dstOperationInAtomicBlock)
            {
                const size_t dstAtomicBlockIndex = _innerAtomicBlock[dataHazard._dstNode];

                if (srcOperationInAtomicBlock && srcAtomicBlockIndex == dstAtomicBlockIndex)
                {
                    _hazardLogicLevels[hazardIndex] = _atomicBlockRegisterRatio[dstAtomicBlockIndex];
                }

                const size_t dstAtomicBlockPass = _atomicBlockPassIndex[dstAtomicBlockIndex];

                if (dstAtomicBlockPass >= static_cast<size_t>(AtomicBlockSchedulingPass::IgnorePathLengthExceeded))
                {
                    flags |= c_hazardIgnorePathLengthExceeded;
                }

                if (dstAtomicBlockPass >= static_cast<size_t>(AtomicBlockSchedulingPass::IgnoreRegisterRatio))
                {
                    flags |= c_hazardIgnoreRegisterRatio;
                }

                if (dataHazard._isLoadMemoryPredicateConstraint)
                {
                    const RegisterDescription& memoryDesc =
                        _program._registerTable[dstOp->_src[0].GetAccessedRegister()._registerIndex];

                    if ((dstAtomicBlockPass >= static_cast<size_t>(AtomicBlockSchedulingPass::RemovePredication)) &&
                        !memoryDesc.Memory().HasReadArbitration() && dstOp->_flags._loadMemory._isPredicated)
                    {
                        // A complete pass would remove the predicate
                        return false;
                    }

                    if (!dstOp->_flags._loadMemory._isPredicated)
                    {
                        flags |= c_hazardNop;
                    }
                }
                else if (dataHazard._isExternCallPredicateConstraint)
                {
                    const bool predicateRemoved = (dstOp->_src[0] == SourceOperand(1));

                    if ((dstAtomicBlockPass >= static_cast<size_t>(AtomicBlockSchedulingPass::RemovePredication)) &&
                        !predicateRemoved)
                    {
                        // A complete pass would remove the predicate
                        return false;
                    }

                    if (predicateRemoved)
                    {
                        flags |= c_hazardNop;
                    }
                }
            }

            if (OperationHasRegisteredOutput(*srcOp) || OperationHasRegisteredInput(*dstOp) ||
                IsGlobalRawWawHazard(_program, *srcOp, *dstOp) || (Opcode::BeginAtomic == dstOp->_opcode))
            {
                flags |= c_hazardNextStage;
            }

            if ((dataHazard._inputRoutingDelay > 0) && !dstOperationInAtomicBlock)
            {
                flags |= c_hazardRouting;
            }

            if (dstOp->_opcode == Opcode::MovLatencyPlaceholder)
            {
                flags |= c_hazardImmediatelyAfter;
            }

            _hazardFlags[hazardIndex] = flags;
        }

        return true;
    }

    // The latest start of the range of a node that its plain Offset constraints allow
    // count: how many of them ask for it
    size_t ComputeOffsetMax(const uint32_t nodeIndex, uint32_t& count) const
    {
        size_t result = 0;

        count = 0;

        for (uint32_t i = _offsetInBegin[nodeIndex]; i < _offsetInBegin[nodeIndex + 1]; i++)
        {
            const OffsetEdge& edge = _offsetIn[i];

            const size_t begin = _stage[edge._node] + edge._offset;

            if (begin > result)
            {
                result = begin;
                count = 0;
            }

            count += (begin == result) ? 1 : 0;
        }

        return result;
    }

    // The stage and path length of one node, from the stages and path lengths of the nodes placed before it
    // Returns false if a complete pass would fail at this node
    //
    // A complete pass applies the constraints that target a node in the order their sources are placed.
    // Plain Offset constraints only raise the start of the range, which no constraint reads and which is compared
    // with the end of the range only once it is final (a range only shrinks, so it is empty at some point iff
    // it is empty at the end).  So they are applied first, all at once, as _offsetMax.
    bool PureEvalNode(const uint32_t nodeIndex, size_t& stageOut, uint32_t& lenOut) const
    {
        Range range = Range::Infinite();
        range._begin = std::max(_minStage[nodeIndex], _offsetMax[nodeIndex]);

        // The other constraints, in the same order as a complete pass applies them to this node
        for (uint32_t i = _inBegin[nodeIndex]; i < _inBegin[nodeIndex + 1]; i++)
        {
            const InConstraint& in = _in[i];

            const size_t srcPipelineStage = _stage[in._srcNode];

            switch (in._kind)
            {
            case ConstraintKind::DataHazard:
                ApplyDataHazardPure(in._index, srcPipelineStage, range, _pos[in._srcNode] + 1);
                break;

            case ConstraintKind::Offset:
                range._begin = std::max(range._begin, srcPipelineStage + _out[in._index]._beginOffset);
                break;

            case ConstraintKind::OffsetWithEnd:
                range._begin = std::max(range._begin, srcPipelineStage + _out[in._index]._beginOffset);
                range._end = std::min(range._end, srcPipelineStage + _out[in._index]._endOffset);
                break;

            case ConstraintKind::HardenedRegister:
                if (_hardenedActive[_out[in._index]._index])
                {
                    range._begin = std::max(range._begin, srcPipelineStage + 2);
                }
                break;

            default:
                assert(false);
                break;
            }

            if (range._begin >= range._end)
            {
                return false;
            }
        }

        const size_t stage = std::min(range._begin + _delay[nodeIndex], range._end - 1);

        // Bound what the incremental bookkeeping indexes by stage
        if (stage >= c_maxPureStage)
        {
            return false;
        }

        stageOut = stage;
        lenOut = NodePathLength(nodeIndex, _pos[nodeIndex], stage);

        return true;
    }

    // Builds, once, the constraint graph as incremental scheduling uses it:
    // _in (the constraints that are applied one by one), and the plain Offset constraints with those removed
    // that can never decide the start of a range.
    void BuildPureGraph()
    {
        const size_t nodeCount = _op.size();

        _inBegin.assign(nodeCount + 1, 0);

        // Plain Offset constraints by target, sources in placement order, 1 per (source, target) pair
        std::vector<uint32_t> fullBegin(nodeCount + 1, 0);
        std::vector<uint32_t> lastSrc(nodeCount, c_noNode);

        for (const uint32_t nodeIndex : _order)
        {
            for (uint32_t i = _outBegin[nodeIndex]; i < _outBegin[nodeIndex + 1]; i++)
            {
                const Constraint& constraint = _out[i];

                if (!IsPlainOffset(constraint))
                {
                    _inBegin[constraint._targetNode + 1]++;
                }
                else if (lastSrc[constraint._targetNode] != nodeIndex)
                {
                    lastSrc[constraint._targetNode] = nodeIndex;
                    fullBegin[constraint._targetNode + 1]++;
                }
            }
        }

        for (size_t i = 0; i < nodeCount; i++)
        {
            _inBegin[i + 1] += _inBegin[i];
            fullBegin[i + 1] += fullBegin[i];
        }

        _in.resize(_inBegin[nodeCount]);

        std::vector<OffsetEdge> full(fullBegin[nodeCount]);

        {
            std::vector<uint32_t> inCursor(_inBegin.begin(), _inBegin.end() - 1);
            std::vector<uint32_t> fullCursor(fullBegin.begin(), fullBegin.end() - 1);

            std::fill(lastSrc.begin(), lastSrc.end(), c_noNode);

            for (const uint32_t nodeIndex : _order)
            {
                for (uint32_t i = _outBegin[nodeIndex]; i < _outBegin[nodeIndex + 1]; i++)
                {
                    const Constraint& constraint = _out[i];

                    const uint32_t targetNode = constraint._targetNode;

                    if (!IsPlainOffset(constraint))
                    {
                        InConstraint& in = _in[inCursor[targetNode]++];

                        in._srcNode = nodeIndex;
                        in._kind = constraint._kind;
                        in._index = (ConstraintKind::DataHazard == constraint._kind) ? constraint._index : i;
                    }
                    else if (lastSrc[targetNode] != nodeIndex)
                    {
                        lastSrc[targetNode] = nodeIndex;

                        OffsetEdge& edge = full[fullCursor[targetNode]++];

                        edge._node = nodeIndex;
                        edge._offset = static_cast<uint32_t>(constraint._beginOffset);
                    }
                    else
                    {
                        // Several constraints from the same source: the largest offset decides
                        OffsetEdge& edge = full[fullCursor[targetNode] - 1];

                        assert(edge._node == nodeIndex);
                        edge._offset = std::max(edge._offset, static_cast<uint32_t>(constraint._beginOffset));
                    }
                }
            }
        }

        // Remove constraints that are implied by 2 others.
        //
        // Take constraints (i -> r, a), (r -> x, b) and (i -> x, c) with a + b >= c.  In a schedule where
        // no range is empty, stage(r) >= stage(i) + a (a node is placed at or after the start of its range), so
        // stage(r) + b >= stage(i) + c: (i -> x, c) never raises the start of the range of x above what (r -> x, b)
        // already requires.  (r -> x, b) may itself be removed because of some r' placed after r, and so on,
        // the last of those is kept.
        //
        // This is what makes a stage barrier affordable: every operation before the barrier constrains it
        // and it constrains every operation after it, so k barriers make (number of operations * k) constraints,
        // of which all but 1 or 2 per operation are implied by the barriers in between.
        //
        // For each node x, 2 choices of r are tried: the source with the most constraints of its own, and the source
        // that is placed last.
        std::vector<uint8_t> removed(full.size(), 0);

        {
            const uint32_t c_noEdge = std::numeric_limits<uint32_t>::max();

            std::vector<uint32_t> via(nodeCount, c_noEdge);
            std::vector<uint32_t> previousVia(nodeCount, c_noEdge);
            std::vector<uint32_t> groupBegin;
            std::vector<uint32_t> groupNodes;
            std::vector<uint32_t> groupCursor;
            std::vector<uint32_t> mark(nodeCount, c_noNode);
            std::vector<uint32_t> weight(nodeCount, 0);

            for (size_t attempt = 0; attempt < 2; attempt++)
            {
                groupBegin.assign(nodeCount + 1, 0);

                for (size_t x = 0; x < nodeCount; x++)
                {
                    const uint32_t begin = fullBegin[x];
                    const uint32_t end = fullBegin[x + 1];

                    uint32_t chosen = c_noEdge;

                    if ((end - begin) >= 2)
                    {
                        if (0 == attempt)
                        {
                            uint32_t bestCount = 0;

                            for (uint32_t k = begin; k < end; k++)
                            {
                                const uint32_t src = full[k]._node;
                                const uint32_t count = fullBegin[src + 1] - fullBegin[src];

                                if ((chosen == c_noEdge) || (count >= bestCount))
                                {
                                    chosen = k;
                                    bestCount = count;
                                }
                            }
                        }
                        else if (previousVia[x] != (end - 1))
                        {
                            chosen = end - 1;
                        }
                    }

                    via[x] = chosen;

                    if (chosen != c_noEdge)
                    {
                        groupBegin[full[chosen]._node + 1]++;
                    }
                }

                for (size_t i = 0; i < nodeCount; i++)
                {
                    groupBegin[i + 1] += groupBegin[i];
                }

                groupNodes.resize(groupBegin[nodeCount]);
                groupCursor.assign(groupBegin.begin(), groupBegin.end() - 1);

                for (size_t x = 0; x < nodeCount; x++)
                {
                    if (via[x] != c_noEdge)
                    {
                        groupNodes[groupCursor[full[via[x]]._node]++] = static_cast<uint32_t>(x);
                    }
                }

                for (size_t r = 0; r < nodeCount; r++)
                {
                    if (groupBegin[r] == groupBegin[r + 1])
                    {
                        continue;
                    }

                    // (i -> r, a) for all i
                    for (uint32_t k = fullBegin[r]; k < fullBegin[r + 1]; k++)
                    {
                        mark[full[k]._node] = static_cast<uint32_t>(r);
                        weight[full[k]._node] = full[k]._offset;
                    }

                    for (uint32_t g = groupBegin[r]; g < groupBegin[r + 1]; g++)
                    {
                        const uint32_t x = groupNodes[g];

                        // (r -> x, b)
                        const uint32_t b = full[via[x]]._offset;

                        for (uint32_t k = fullBegin[x]; k < fullBegin[x + 1]; k++)
                        {
                            const OffsetEdge& edge = full[k];

                            if ((k != via[x]) && (mark[edge._node] == r) && ((weight[edge._node] + b) >= edge._offset))
                            {
                                removed[k] = 1;
                            }
                        }
                    }
                }

                previousVia.swap(via);
            }
        }

        // What is left, by target and by source
        _offsetInBegin.assign(nodeCount + 1, 0);
        _offsetOutBegin.assign(nodeCount + 1, 0);

        for (size_t x = 0; x < nodeCount; x++)
        {
            for (uint32_t k = fullBegin[x]; k < fullBegin[x + 1]; k++)
            {
                if (!removed[k])
                {
                    _offsetInBegin[x + 1]++;
                    _offsetOutBegin[full[k]._node + 1]++;
                }
            }
        }

        for (size_t i = 0; i < nodeCount; i++)
        {
            _offsetInBegin[i + 1] += _offsetInBegin[i];
            _offsetOutBegin[i + 1] += _offsetOutBegin[i];
        }

        _offsetIn.resize(_offsetInBegin[nodeCount]);
        _offsetOut.resize(_offsetOutBegin[nodeCount]);

        {
            std::vector<uint32_t> outCursor(_offsetOutBegin.begin(), _offsetOutBegin.end() - 1);

            // Targets in placement order
            for (const uint32_t x : _order)
            {
                uint32_t inCursor = _offsetInBegin[x];

                for (uint32_t k = fullBegin[x]; k < fullBegin[x + 1]; k++)
                {
                    if (!removed[k])
                    {
                        _offsetIn[inCursor++] = full[k];

                        OffsetEdge& out = _offsetOut[outCursor[full[k]._node]++];

                        out._node = x;
                        out._offset = full[k]._offset;
                    }
                }
            }
        }

        // The targets of the other constraints of each node, as positions in the placement order
        _otherOutBegin.assign(nodeCount + 1, 0);
        _otherOutPos.clear();
        _otherOutPos.reserve(_in.size());

        for (size_t nodeIndex = 0; nodeIndex < nodeCount; nodeIndex++)
        {
            _otherOutBegin[nodeIndex] = static_cast<uint32_t>(_otherOutPos.size());

            for (uint32_t i = _outBegin[nodeIndex]; i < _outBegin[nodeIndex + 1]; i++)
            {
                const Constraint& constraint = _out[i];

                if (!IsPlainOffset(constraint))
                {
                    const uint32_t targetPos = _pos[constraint._targetNode];

                    if ((_otherOutPos.size() == _otherOutBegin[nodeIndex]) || (_otherOutPos.back() != targetPos))
                    {
                        _otherOutPos.push_back(targetPos);
                    }
                }
            }
        }

        _otherOutBegin[nodeCount] = static_cast<uint32_t>(_otherOutPos.size());

        _offsetMax.assign(nodeCount, 0);
        _offsetMaxCount.assign(nodeCount, 0);

        _dirty.assign((nodeCount + 63) / 64, 0);
    }

    // Computes the schedule for the current delays without side effects, and the data needed to update it
    // On success, sets _pure
    void EnterPure()
    {
        assert(_complete);
        assert(!_pure);

        const size_t nodeCount = _op.size();

        if (0 == nodeCount)
        {
            return;
        }

        if (_inBegin.empty())
        {
            BuildPureGraph();
        }

        // What the constraints read from the operations, as they are now
        if (!BuildHazardFlags())
        {
            return;
        }

        _hardenedActive.resize(_hardenedRegisters.size());

        for (size_t i = 0; i < _hardenedRegisters.size(); i++)
        {
            const Operation* const srcOp = _hardenedRegisters[i]._srcOp;
            const Operation* const dstOp = _hardenedRegisters[i]._dstOp;

            // See ApplyConstraint
            const bool srcHasHardenedOutput =
                OperationHasRegisteredOutput(*srcOp) && OpcodeUsesHardenedRegisters(srcOp->_opcode);
            const bool dstHasHardenedInput =
                OperationHasRegisteredInput(*dstOp) && OpcodeUsesHardenedRegisters(dstOp->_opcode);

            _hardenedActive[i] = (srcHasHardenedOutput && dstHasHardenedInput) ? 1 : 0;
        }

        if (!_stateValid)
        {
            for (const uint32_t nodeIndex : _order)
            {
                size_t stage = 0;
                uint32_t len = 0;

                _routing[nodeIndex] = HasOutputRouting(nodeIndex) ? 1 : 0;

                _offsetMax[nodeIndex] = ComputeOffsetMax(nodeIndex, _offsetMaxCount[nodeIndex]);

                if (!PureEvalNode(nodeIndex, stage, len))
                {
                    return;
                }

                _stage[nodeIndex] = stage;
                _len[nodeIndex] = len;
            }
        }
        else
        {
            for (const uint32_t nodeIndex : _order)
            {
                if (_stage[nodeIndex] >= c_maxPureStage)
                {
                    return;
                }
            }

            for (const uint32_t nodeIndex : _order)
            {
                _offsetMax[nodeIndex] = ComputeOffsetMax(nodeIndex, _offsetMaxCount[nodeIndex]);
            }
        }

        BuildScoreData();

        // Number of nodes in each stage
        _maxStage = 0;

        for (const uint32_t nodeIndex : _order)
        {
            _maxStage = std::max(_maxStage, _stage[nodeIndex]);
        }

        _stageNodeCount.assign(_maxStage + 2, 0);

        for (const uint32_t nodeIndex : _order)
        {
            _stageNodeCount[_stage[nodeIndex]]++;
        }

        // Cost of each register
        const size_t denseRegisterCount = _regCost.size();

        _scoreRead = 0;
        _neverReadWidth = 0;
        _neverReadWrite = 0;

        for (size_t reg = 0; reg < denseRegisterCount; reg++)
        {
            const size_t cost = RegCost(static_cast<uint32_t>(reg));

            _regCost[reg] = cost;

            if (_scoreReaderBegin[reg] != _scoreReaderBegin[reg + 1])
            {
                _scoreRead += cost;
            }
            else if (_scoreWriter[reg] != c_noNode)
            {
                _neverReadWidth += _regWidth[reg];
                _neverReadWrite += cost;
            }
        }

        _undoNodes.clear();
        _undoCosts.clear();
        _undoOffsets.clear();

        _otherScheduleValid = false;

        _stateValid = true;
        _pure = true;

        if (SchedulerSwitches::Get()._verify)
        {
            VerifyPureState("enter");
        }
    }

    // Registers that ScoreSchedule counts, from the operations as they are now
    void BuildScoreData()
    {
        const size_t nodeCount = _op.size();
        const size_t denseRegisterCount = _originalToDenseRegisterMap->size();

        if (_regMark.size() != denseRegisterCount)
        {
            _regWidth.assign(denseRegisterCount, 0);
            _regIsLocal.assign(denseRegisterCount, 0);

            for (const auto& p : *_originalToDenseRegisterMap)
            {
                _regWidth[p.second] = _program._registerTable[p.first]._width;
                _regIsLocal[p.second] = IsLocalRegister(_program, p.first) ? 1 : 0;
            }

            _regMark.assign(denseRegisterCount, 0);
            _regStamp = 0;
        }

        _regCost.assign(denseRegisterCount, 0);
        _scoreWriter.assign(denseRegisterCount, c_noNode);

        _scoreSrcBegin.assign(nodeCount + 1, 0);
        _scoreDstBegin.assign(nodeCount + 1, 0);
        _scoreSrc.clear();
        _scoreDst.clear();

        for (size_t nodeIndex = 0; nodeIndex < nodeCount; nodeIndex++)
        {
            const Operation* const op = _op[nodeIndex];

            _scoreSrcBegin[nodeIndex] = static_cast<uint32_t>(_scoreSrc.size());
            _scoreDstBegin[nodeIndex] = static_cast<uint32_t>(_scoreDst.size());

            for (const SourceOperand& srcOp : op->_src)
            {
                if (SourceOperandType::Register == srcOp.Type())
                {
                    const size_t reg =
                        SafeLookup(*_originalToDenseRegisterMap, srcOp.GetAccessedRegister()._registerIndex);

                    if (_regIsLocal[reg])
                    {
                        _scoreSrc.push_back(static_cast<uint32_t>(reg));
                    }
                }
            }

            for (const DestinationOperand& destOp : op->_dst)
            {
                const size_t reg =
                    SafeLookup(*_originalToDenseRegisterMap, destOp.GetAccessedRegister()._registerIndex);

                if (_regIsLocal[reg])
                {
                    // ScoreSchedule accepts 1 write per local register
                    assert(_scoreWriter[reg] == c_noNode);

                    _scoreDst.push_back(static_cast<uint32_t>(reg));
                    _scoreWriter[reg] = static_cast<uint32_t>(nodeIndex);
                }
            }
        }

        _scoreSrcBegin[nodeCount] = static_cast<uint32_t>(_scoreSrc.size());
        _scoreDstBegin[nodeCount] = static_cast<uint32_t>(_scoreDst.size());

        // For each register, the nodes that read it
        _scoreReaderBegin.assign(denseRegisterCount + 1, 0);

        for (const uint32_t reg : _scoreSrc)
        {
            _scoreReaderBegin[reg + 1]++;
        }

        for (size_t reg = 0; reg < denseRegisterCount; reg++)
        {
            _scoreReaderBegin[reg + 1] += _scoreReaderBegin[reg];
        }

        _scoreReaders.resize(_scoreSrc.size());

        std::vector<uint32_t> cursor(_scoreReaderBegin.begin(), _scoreReaderBegin.end() - 1);

        for (size_t nodeIndex = 0; nodeIndex < nodeCount; nodeIndex++)
        {
            for (uint32_t i = _scoreSrcBegin[nodeIndex]; i < _scoreSrcBegin[nodeIndex + 1]; i++)
            {
                _scoreReaders[cursor[_scoreSrc[i]]++] = static_cast<uint32_t>(nodeIndex);
            }
        }
    }

    // The contribution of 1 register to the score of the current schedule (see ScoreSchedule):
    // For a register that is read: (last stage where it is read - stage where it is written) * width
    // For a register that is written and never read: (stage where it is written) * width.  ScoreSchedule assumes
    // such a register is read in the stage after the last one, PureScore accounts for that.
    // Arithmetic is modulo 2^64, as in ScoreSchedule
    // readBeforeWrite is set if the last read is in an earlier stage than the write, which ScoreSchedule rejects
    size_t RegCost(const uint32_t reg, bool* const readBeforeWrite = nullptr) const
    {
        const uint32_t writer = _scoreWriter[reg];

        const uint32_t readerBegin = _scoreReaderBegin[reg];
        const uint32_t readerEnd = _scoreReaderBegin[reg + 1];

        if (readerBegin != readerEnd)
        {
            size_t readPipelineStage = 0;

            for (uint32_t i = readerBegin; i < readerEnd; i++)
            {
                readPipelineStage = std::max(readPipelineStage, _stage[_scoreReaders[i]]);
            }

            // If a register has no writes, assume it is written in the first stage (will come from input fifo)
            const size_t writePipelineStage = (writer == c_noNode) ? 0 : _stage[writer];

            if (readBeforeWrite && (readPipelineStage < writePipelineStage))
            {
                *readBeforeWrite = true;
            }

            return (readPipelineStage - writePipelineStage) * _regWidth[reg];
        }
        else if (writer != c_noNode)
        {
            return _stage[writer] * _regWidth[reg];
        }
        else
        {
            return 0;
        }
    }

    // The score of the current schedule, equal to ScoreSchedule
    size_t PureScore() const { return _scoreRead + ((_maxStage + 1) * _neverReadWidth) - _neverReadWrite; }

    void MarkDirty(const uint32_t pos, uint32_t& lastDirtyPos)
    {
        _dirty[pos >> 6] |= (1ull << (pos & 63));

        lastDirtyPos = std::max(lastDirtyPos, pos);
    }

    // Updates the schedule after the delay of 1 node changed
    // Returns false (and leaves the schedule as it was) if a complete pass with the new delays would fail,
    // or if the new schedule is left to a complete pass for another reason
    // abandonAfter: return false after this many nodes have been re-evaluated (KG_BACKEND_SCHED_INJECT)
    // tooLong: if not null, then set it and return false if the trial is a long one (see c_longTrial)
    bool PureTrial(const uint32_t changedNode, const size_t abandonAfter, bool* const tooLong)
    {
        uint32_t lastDirtyPos = 0;

        MarkDirty(_pos[changedNode], lastDirtyPos);

        return UpdateSchedule(_pos[changedNode], lastDirtyPos, abandonAfter, tooLong);
    }

    // PureTrial, starting from the other schedule. On success, that is the one in the members of this object, until
    // the trial is accepted or rejected.
    //
    // It does not matter which schedule a trial starts from. A complete pass computes a node from its delay and the
    // nodes placed before it. Nodes are re-evaluated in that order, so each is computed from the final stages and path
    // lengths of the nodes before it, and a node that is not re-evaluated has the delay it had and observes no change.
    bool PureTrialFromOtherSchedule(const uint32_t changedNode, const size_t abandonAfter)
    {
        if (!_otherScheduleValid)
        {
            CopyToOtherSchedule();
        }

        SwapSchedules();

        _inOtherSchedule = true;

        // Nodes that have another delay than when this schedule was computed
        _otherScheduleNodes.push_back(changedNode);

        uint32_t firstPos = std::numeric_limits<uint32_t>::max();
        uint32_t lastDirtyPos = 0;

        for (const uint32_t nodeIndex : _otherScheduleNodes)
        {
            firstPos = std::min(firstPos, _pos[nodeIndex]);

            MarkDirty(_pos[nodeIndex], lastDirtyPos);
        }

        _otherScheduleNodes.clear();

        return UpdateSchedule(firstPos, lastDirtyPos, abandonAfter, nullptr);
    }

    void CopyToOtherSchedule()
    {
        _otherSchedule._stage = _stage;
        _otherSchedule._len = _len;
        _otherSchedule._offsetMax = _offsetMax;
        _otherSchedule._offsetMaxCount = _offsetMaxCount;
        _otherSchedule._regCost = _regCost;
        _otherSchedule._stageNodeCount = _stageNodeCount;
        _otherSchedule._maxStage = _maxStage;
        _otherSchedule._scoreRead = _scoreRead;
        _otherSchedule._neverReadWrite = _neverReadWrite;

        _otherScheduleValid = true;
        _otherScheduleNodes.clear();
    }

    void SwapSchedules()
    {
        _stage.swap(_otherSchedule._stage);
        _len.swap(_otherSchedule._len);
        _offsetMax.swap(_otherSchedule._offsetMax);
        _offsetMaxCount.swap(_otherSchedule._offsetMaxCount);
        _regCost.swap(_otherSchedule._regCost);
        _stageNodeCount.swap(_otherSchedule._stageNodeCount);
        std::swap(_maxStage, _otherSchedule._maxStage);
        std::swap(_scoreRead, _otherSchedule._scoreRead);
        std::swap(_neverReadWrite, _otherSchedule._neverReadWrite);
    }

    // Back to the current schedule
    void LeaveOtherSchedule()
    {
        if (_inOtherSchedule)
        {
            SwapSchedules();

            _inOtherSchedule = false;
        }
    }

    // Re-evaluates the nodes that are marked, the first of them at firstPos, and those that could observe a change
    // Returns false (and leaves the schedule as it was) if a complete pass would fail, see PureTrial for the rest
    bool UpdateSchedule(const uint32_t firstPos, uint32_t lastDirtyPos, const size_t abandonAfter, bool* const tooLong)
    {
        assert(_undoNodes.empty());
        assert(_undoCosts.empty());
        assert(_undoOffsets.empty());

        bool ok = true;

        size_t evaluatedCount = 0;

        size_t work = 0;

        uint32_t pos = firstPos;

        // Re-evaluate, in placement order, each node that could observe a change
        for (; pos <= lastDirtyPos; pos++)
        {
            const uint64_t word = _dirty[pos >> 6] >> (pos & 63);

            if (0 == word)
            {
                // Nothing else is marked in this word
                pos |= 63;
                continue;
            }

            if (0 == (word & 1))
            {
                continue;
            }

            _dirty[pos >> 6] &= ~(1ull << (pos & 63));

            const uint32_t nodeIndex = _order[pos];

            if (0 == _offsetMaxCount[nodeIndex])
            {
                // The constraints that asked for the maximum no longer do
                uint32_t count = 0;

                const size_t offsetMax = ComputeOffsetMax(nodeIndex, count);

                SetOffsetMax(nodeIndex, offsetMax, count);
            }

            size_t stage = 0;
            uint32_t len = 0;

            if (!PureEvalNode(nodeIndex, stage, len))
            {
                ok = false;
                break;
            }

            if (tooLong)
            {
                work++;

                if (stage != _stage[nodeIndex])
                {
                    work += (_offsetOutBegin[nodeIndex + 1] - _offsetOutBegin[nodeIndex]) / c_constraintsPerNode;
                }

                if (work > c_longTrial)
                {
                    *tooLong = true;

                    ok = false;
                    break;
                }
            }

            const size_t oldStage = _stage[nodeIndex];

            if ((stage != oldStage) || (len != _len[nodeIndex]))
            {
                NodeUndo undo = {};

                undo._node = nodeIndex;
                undo._stage = oldStage;
                undo._len = _len[nodeIndex];

                _undoNodes.push_back(undo);

                _stage[nodeIndex] = stage;
                _len[nodeIndex] = len;

                if (stage != oldStage)
                {
                    // The targets of this node's constraints see its stage
                    for (uint32_t i = _offsetOutBegin[nodeIndex]; i < _offsetOutBegin[nodeIndex + 1]; i++)
                    {
                        const OffsetEdge& edge = _offsetOut[i];

                        const uint32_t targetNode = edge._node;

                        size_t targetMax = _offsetMax[targetNode];
                        uint32_t targetMaxCount = _offsetMaxCount[targetNode];

                        if ((oldStage + edge._offset) == targetMax)
                        {
                            assert(targetMaxCount > 0);
                            targetMaxCount--;
                        }

                        if ((stage + edge._offset) > targetMax)
                        {
                            targetMax = stage + edge._offset;
                            targetMaxCount = 1;

                            MarkDirty(_pos[targetNode], lastDirtyPos);
                        }
                        else if ((stage + edge._offset) == targetMax)
                        {
                            targetMaxCount++;
                        }
                        else if (0 == targetMaxCount)
                        {
                            // The maximum is lower now, unless a node that is yet to be evaluated asks for as much.
                            // It is computed when the target is.
                            MarkDirty(_pos[targetNode], lastDirtyPos);
                        }

                        SetOffsetMax(targetNode, targetMax, targetMaxCount);
                    }

                    for (uint32_t i = _otherOutBegin[nodeIndex]; i < _otherOutBegin[nodeIndex + 1]; i++)
                    {
                        MarkDirty(_otherOutPos[i], lastDirtyPos);
                    }
                }

                // Nodes placed later that read a register written by this node see its stage and path length
                for (uint32_t i = _dstRegBegin[nodeIndex]; i < _dstRegBegin[nodeIndex + 1]; i++)
                {
                    const uint32_t reg = _dstRegs[i];

                    const uint32_t readerBegin = _readerBegin[reg];

                    for (uint32_t j = _readerBegin[reg + 1]; j > readerBegin; j--)
                    {
                        const uint32_t readerPos = _pos[_readers[j - 1]];

                        if (readerPos <= pos)
                        {
                            break;
                        }

                        MarkDirty(readerPos, lastDirtyPos);
                    }
                }
            }

            if (++evaluatedCount > abandonAfter)
            {
                ok = false;
                break;
            }
        }

        if (!ok)
        {
            // Clear the remaining marks
            for (uint32_t i = (pos >> 6); i <= (lastDirtyPos >> 6); i++)
            {
                _dirty[i] = 0;
            }

            RestoreNodes();

            return false;
        }

        // Update the score and the stage count
        _savedMaxStage = _maxStage;
        _savedScoreRead = _scoreRead;
        _savedNeverReadWrite = _neverReadWrite;

        _regStamp++;

        _affectedRegs.clear();

        for (const NodeUndo& undo : _undoNodes)
        {
            const uint32_t nodeIndex = undo._node;

            const size_t stage = _stage[nodeIndex];

            if (stage == undo._stage)
            {
                continue;
            }

            if (stage >= _stageNodeCount.size())
            {
                _stageNodeCount.resize(stage + 2, 0);
            }

            assert(_stageNodeCount[undo._stage] > 0);
            _stageNodeCount[undo._stage]--;
            _stageNodeCount[stage]++;

            _maxStage = std::max(_maxStage, stage);

            for (uint32_t i = _scoreSrcBegin[nodeIndex]; i < _scoreSrcBegin[nodeIndex + 1]; i++)
            {
                MarkAffectedReg(_scoreSrc[i]);
            }

            for (uint32_t i = _scoreDstBegin[nodeIndex]; i < _scoreDstBegin[nodeIndex + 1]; i++)
            {
                MarkAffectedReg(_scoreDst[i]);
            }
        }

        while (0 == _stageNodeCount[_maxStage])
        {
            assert(_maxStage > 0);
            _maxStage--;
        }

        bool readBeforeWrite = false;

        for (const uint32_t reg : _affectedRegs)
        {
            const size_t oldCost = _regCost[reg];
            const size_t newCost = RegCost(reg, &readBeforeWrite);

            if (oldCost != newCost)
            {
                CostUndo undo = {};

                undo._reg = reg;
                undo._cost = oldCost;

                _undoCosts.push_back(undo);

                _regCost[reg] = newCost;

                if (_scoreReaderBegin[reg] != _scoreReaderBegin[reg + 1])
                {
                    _scoreRead += (newCost - oldCost);
                }
                else
                {
                    _neverReadWrite += (newCost - oldCost);
                }
            }
        }

        if (readBeforeWrite)
        {
            // Left to a complete pass and ScoreSchedule, which asserts that this does not happen
            UndoPureTrial();

            return false;
        }

        return true;
    }

    void MarkAffectedReg(const uint32_t reg)
    {
        if (_regMark[reg] != _regStamp)
        {
            _regMark[reg] = _regStamp;
            _affectedRegs.push_back(reg);
        }
    }

    void SetOffsetMax(const uint32_t nodeIndex, const size_t newMax, const uint32_t newCount)
    {
        if ((_offsetMax[nodeIndex] != newMax) || (_offsetMaxCount[nodeIndex] != newCount))
        {
            OffsetUndo undo = {};

            undo._node = nodeIndex;
            undo._count = _offsetMaxCount[nodeIndex];
            undo._max = _offsetMax[nodeIndex];

            _undoOffsets.push_back(undo);

            _offsetMax[nodeIndex] = newMax;
            _offsetMaxCount[nodeIndex] = newCount;
        }
    }

    // Puts back the stage and path length of the nodes changed by PureTrial
    void RestoreNodes()
    {
        for (const NodeUndo& undo : _undoNodes)
        {
            _stage[undo._node] = undo._stage;
            _len[undo._node] = undo._len;
        }

        _undoNodes.clear();

        // A node may have been logged more than once, the oldest value is the one to keep
        for (size_t i = _undoOffsets.size(); i > 0; i--)
        {
            _offsetMax[_undoOffsets[i - 1]._node] = _undoOffsets[i - 1]._max;
            _offsetMaxCount[_undoOffsets[i - 1]._node] = _undoOffsets[i - 1]._count;
        }

        _undoOffsets.clear();
    }

    // Reverts a successful PureTrial
    void UndoPureTrial()
    {
        for (const NodeUndo& undo : _undoNodes)
        {
            const size_t stage = _stage[undo._node];

            if (stage != undo._stage)
            {
                _stageNodeCount[stage]--;
                _stageNodeCount[undo._stage]++;
            }
        }

        RestoreNodes();

        for (const CostUndo& undo : _undoCosts)
        {
            _regCost[undo._reg] = undo._cost;
        }

        _undoCosts.clear();

        _maxStage = _savedMaxStage;
        _scoreRead = _savedScoreRead;
        _neverReadWrite = _savedNeverReadWrite;
    }

    // KG_BACKEND_SCHED_VERIFY: the incremental state must be what a complete pass computes
    void VerifyPureState(const char* const what)
    {
        const size_t pureScore = PureScore();
        const size_t pureStageCount = _maxStage + 1;

        VerifyFullPass(what);

        const schedule_t schedule = GetSchedule();

        const size_t score = ScoreSchedule(_program, schedule);
        const size_t stageCount = GetSchedulePipelineStageCount(schedule);

        if ((score != pureScore) || (stageCount != pureStageCount))
        {
            std::cerr << "KG_BACKEND_SCHED_VERIFY(" << what << "): score " << pureScore << " stages " << pureStageCount
                      << ", complete pass: score " << score << " stages " << stageCount << "\n";
            abort();
        }

        for (size_t reg = 0; reg < _regCost.size(); reg++)
        {
            if (_regCost[reg] != RegCost(static_cast<uint32_t>(reg)))
            {
                std::cerr << "KG_BACKEND_SCHED_VERIFY(" << what << "): stale cost of register " << reg << "\n";
                abort();
            }
        }

        // The Offset constraints that incremental scheduling leaves out must not matter:
        // the maximum over the ones it keeps is the maximum over all of them
        std::vector<size_t> allOffsetMax(_op.size(), 0);

        for (const uint32_t nodeIndex : _order)
        {
            for (uint32_t i = _outBegin[nodeIndex]; i < _outBegin[nodeIndex + 1]; i++)
            {
                const Constraint& constraint = _out[i];

                if (IsPlainOffset(constraint))
                {
                    allOffsetMax[constraint._targetNode] =
                        std::max(allOffsetMax[constraint._targetNode], _stage[nodeIndex] + constraint._beginOffset);
                }
            }
        }

        for (const uint32_t nodeIndex : _order)
        {
            uint32_t count = 0;

            const size_t offsetMax = ComputeOffsetMax(nodeIndex, count);

            if ((_offsetMax[nodeIndex] != offsetMax) || (_offsetMaxCount[nodeIndex] != count) ||
                (_offsetMax[nodeIndex] != allOffsetMax[nodeIndex]))
            {
                std::cerr << "KG_BACKEND_SCHED_VERIFY(" << what << "): offset maximum of node " << nodeIndex << " is "
                          << _offsetMax[nodeIndex] << ", kept constraints: " << offsetMax
                          << ", all constraints: " << allOffsetMax[nodeIndex] << ", asked for by "
                          << _offsetMaxCount[nodeIndex] << " and " << count << "\n";
                abort();
            }
        }
    }

    // KG_BACKEND_SCHED_VERIFY: a complete pass with the current delays must reproduce the current schedule
    void VerifyFullPass(const char* const what)
    {
        const std::vector<size_t> stage(_stage);
        const std::vector<uint32_t> len(_len);
        const std::vector<uint8_t> routing(_routing);

        const size_t mutationCountBefore = _mutationCount;
        const bool stateValid = _stateValid;

        const bool didSchedule = FullPass();

        if (!didSchedule || (mutationCountBefore != _mutationCount))
        {
            std::cerr << "KG_BACKEND_SCHED_VERIFY(" << what << "): a complete pass failed or modified an operation\n";
            abort();
        }

        for (const uint32_t nodeIndex : _order)
        {
            if ((stage[nodeIndex] != _stage[nodeIndex]) || (len[nodeIndex] != _len[nodeIndex]) ||
                (routing[nodeIndex] != _routing[nodeIndex]))
            {
                std::cerr << "KG_BACKEND_SCHED_VERIFY(" << what << "): node " << nodeIndex << " stage " << stage[nodeIndex]
                          << " path length " << len[nodeIndex] << ", complete pass: stage " << _stage[nodeIndex]
                          << " path length " << _len[nodeIndex] << "\n";
                abort();
            }
        }

        _stateValid = stateValid;
    }

    const Program& _program;
    const OperationListDependencyGraph& _dependencyGraph;
    const size_t _logicLevelsPerPipelineStage;

    const std::map<size_t, size_t>* _originalToDenseRegisterMap = nullptr;

    bool _finalized;

    // True if every node is placed by a pass
    bool _complete;

    // True if _stage/_len/_routing hold the schedule of the current delays,
    // and a complete pass would reproduce it without failing or modifying an operation
    bool _stateValid;

    // True while the schedule is maintained incrementally (implies _stateValid)
    bool _pure;

    // False after EnterPure failed, until something that it depends on changes
    bool _pureRetry;

    // Number of times a pass modified an operation
    size_t _mutationCount;

    // Number of passes that failed
    size_t _failureCount;

    // Nodes (operations), in the order they appear in the basic block
    std::vector<const Operation*> _op;
    std::vector<size_t> _minStage;
    std::vector<size_t> _pathLength;
    std::vector<uint32_t> _outputRoutingDelay;
    std::vector<uint8_t> _inAtomicBlock;
    std::vector<size_t> _innerAtomicBlock;
    std::vector<uint32_t> _totalConstraints;

    // Registers read/written by each node (as passed to AddNode): node i owns [begin[i], begin[i+1])
    std::vector<uint32_t> _srcRegBegin;
    std::vector<uint32_t> _srcRegs;
    std::vector<uint32_t> _dstRegBegin;
    std::vector<uint32_t> _dstRegs;

    // Constraints, by source node, in the order they were added
    std::vector<std::vector<Constraint>> _outBuild;
    std::vector<uint32_t> _outBegin;
    std::vector<Constraint> _out;

    // Incremental scheduling: the constraints that are not plain Offset constraints, by target node,
    // in the order a pass applies them
    std::vector<uint32_t> _inBegin;
    std::vector<InConstraint> _in;

    // and the positions of their targets, by source node
    std::vector<uint32_t> _otherOutBegin;
    std::vector<uint32_t> _otherOutPos;

    // The plain Offset constraints that can decide the start of a range (see BuildPureGraph),
    // by target node and by source node
    std::vector<uint32_t> _offsetInBegin;
    std::vector<OffsetEdge> _offsetIn;
    std::vector<uint32_t> _offsetOutBegin;
    std::vector<OffsetEdge> _offsetOut;

    // For each node: max(stage of source + offset) over _offsetIn, and the number of constraints that ask for it
    std::vector<size_t> _offsetMax;
    std::vector<uint32_t> _offsetMaxCount;
    std::vector<OffsetUndo> _undoOffsets;

    // Per data hazard constraint (c_hazard... flags, and the logic levels allowed per stage)
    // and per hardened register constraint (1 if both registers are enabled), valid in incremental mode
    std::vector<uint8_t> _hazardFlags;
    std::vector<size_t> _hazardLogicLevels;
    std::vector<uint8_t> _hardenedActive;

    std::vector<DataHazard> _dataHazards;
    std::vector<uint32_t> _sharedRegs;
    std::vector<HardenedRegister> _hardenedRegisters;

    // The order in which a pass places nodes, and the position of each node in it
    std::vector<uint32_t> _order;
    std::vector<uint32_t> _pos;

    // For each register, the nodes that write/read it, in placement order
    std::vector<uint32_t> _writerBegin;
    std::vector<uint32_t> _writers;
    std::vector<uint32_t> _readerBegin;
    std::vector<uint32_t> _readers;

    // Atomic block scheduling parameters, by atomic block index
    std::vector<size_t> _atomicBlockPassIndex;
    std::vector<size_t> _atomicBlockRegisterRatio;

    // Desired delay (measured in pipeline stages) before each node is scheduled
    std::vector<size_t> _delay;

    // The schedule: stage of each node, path length written to its destination registers,
    // and whether output routing delay was written to the next stage
    std::vector<size_t> _stage;
    std::vector<uint32_t> _len;
    std::vector<uint8_t> _routing;

    // Allowed range of each node during a complete pass
    std::vector<Range> _range;

    // Incremental scheduling: positions to re-evaluate (bit per position), and how to revert a trial
    std::vector<uint64_t> _dirty;
    std::vector<NodeUndo> _undoNodes;
    std::vector<CostUndo> _undoCosts;

    // The other schedule, meaningless unless _otherScheduleValid. It is the schedule of the current delays, but for
    // the nodes in _otherScheduleNodes, whose delay is not what it was when it was computed.
    // While _inOtherSchedule is set it is in the members of this object, and the current schedule is in _otherSchedule.
    Schedule _otherSchedule;
    std::vector<uint32_t> _otherScheduleNodes;
    bool _otherScheduleValid = false;
    bool _inOtherSchedule = false;

    // Incremental scoring
    // Local registers read/written by each node
    std::vector<uint32_t> _scoreSrcBegin;
    std::vector<uint32_t> _scoreSrc;
    std::vector<uint32_t> _scoreDstBegin;
    std::vector<uint32_t> _scoreDst;
    // For each register: nodes that read it, the node that writes it, width, cost in the current schedule
    std::vector<uint32_t> _scoreReaderBegin;
    std::vector<uint32_t> _scoreReaders;
    std::vector<uint32_t> _scoreWriter;
    std::vector<size_t> _regWidth;
    std::vector<uint8_t> _regIsLocal;
    std::vector<size_t> _regCost;
    // Number of nodes in each stage, and the last stage that has one
    std::vector<uint32_t> _stageNodeCount;
    size_t _maxStage;
    // Sum of the cost of registers that are read
    size_t _scoreRead;
    // Registers that are written and never read: sum of widths, sum of costs
    size_t _neverReadWidth;
    size_t _neverReadWrite;

    size_t _savedMaxStage;
    size_t _savedScoreRead;
    size_t _savedNeverReadWrite;

    std::vector<uint32_t> _regMark;
    uint32_t _regStamp;
    std::vector<uint32_t> _affectedRegs;

    size_t _injectCounter;
};

std::ostream& operator<<(std::ostream& str, const ConstraintScheduler::Range range)
{
    str << "[" << range._begin << "," << range._end << "]";
    return str;
}

void EmitPipelineStage(BasicBlock& basicBlock, const std::list<const Operation*>& operationsIn)
{
    const size_t sequenceNumber = basicBlock.GetNextAtomicSequenceNumber();

    // Make a local copy (that can be modified)
    std::list<const Operation*> operations = operationsIn;

    // Get the set of line numbers associated with this pipeline stage
    std::set<FileAndLineNumber> fileAndLineNumbers;

    bool globalsAfterStartCondition = false;

    size_t numWriteGlobals = 0;
    size_t numPrintAssertAndStringOps = 0;

    Stage printStage = {};
    printStage._atomicSequence = sequenceNumber;

    OperationList assertions;
    OperationList stringFormats;
    OperationList stringReferences;
    OperationList assertStringEquals;

    for (const Operation* const op : operations)
    {
        if (Opcode::LineNumber == op->_opcode)
        {
            for (const FileAndLineNumber& loc : op->_locations)
            {
                fileAndLineNumbers.insert(loc);
            }
        }
        else if (Opcode::StartCondition == op->_opcode && !op->_flags._startCondition._globalsBefore)
        {
            assert(sequenceNumber == 0);
            globalsAfterStartCondition = true;
        }
        else if (Opcode::WriteGlobal == op->_opcode)
        {
            numWriteGlobals++;
        }
        else if (Opcode::Print == op->_opcode)
        {
            numPrintAssertAndStringOps++;

            // Prints are delayed so that all prints appear in the same always
            // block and are thus not reordered by an RTL simulator.
            printStage._operations.push_back(*op);
        }
        else if (Opcode::Assert == op->_opcode)
        {
            numPrintAssertAndStringOps++;

            // Asserts are also delayed and are placed at the end of the print
            // stage to ensure that prints run before assertions fire (and stop
            // simulation)
            assertions.push_back(*op);
        }
        else if (Opcode::FormatString == op->_opcode)
        {
            numPrintAssertAndStringOps++;

            stringFormats.push_back(*op);
        }
        else if (Opcode::FormatEnum == op->_opcode)
        {
            numPrintAssertAndStringOps++;

            stringFormats.push_back(*op);
        }
        else if (Opcode::ReferenceString == op->_opcode)
        {
            numPrintAssertAndStringOps++;

            stringReferences.push_back(*op);
        }
        else if (Opcode::AssertStringEqual == op->_opcode)
        {
            numPrintAssertAndStringOps++;

            assertStringEquals.push_back(*op);
        }
    }

    if (fileAndLineNumbers.empty())
    {
        // A pipeline stage being scheduled here may not contain
        // a line number where it matters (i.e. if the operation sequence is within
        // an atomic_mem). Therefore, capture the line number from the previous stage
        if (!basicBlock._stages.empty())
        {
            fileAndLineNumbers = basicBlock._stages.back()._fileAndLineNumbers;
        }
    }

    printStage._fileAndLineNumbers = fileAndLineNumbers;

    // Some operations are filtered out now. They are only used during scheduling, and back ends do not need to deal
    // with them
    const auto shouldFilter = [](const Operation* const op)
    {
        bool result = false;

        switch (op->_opcode)
        {
        case Opcode::BeginAtomic:
        case Opcode::EndAtomic:
        case Opcode::Stage:
        case Opcode::LineNumber:
            result = true;
            break;

        default:
            break;
        }

        return result;
    };

    operations.remove_if(shouldFilter);

    const size_t stageCountBefore = basicBlock._stages.size();

    bool globalsAfterStartConditionNext = globalsAfterStartCondition;

    bool printStageBeforeStartCondition = false;
    std::list<Stage>::iterator startConditionStageIt;

    while (!operations.empty())
    {
        Stage stage = {};
        stage._atomicSequence = sequenceNumber;
        stage._fileAndLineNumbers = fileAndLineNumbers;

        // The set of registers accessed in the current stage
        std::set<size_t> registersWritten;

        bool startConditionStage = false;

        // Emit all operations which do not have hazards with operations in the current stage structure
        for (auto it = operations.begin(); it != operations.end(); /*nothing*/)
        {
            auto nextIt = it;
            ++nextIt;

            const Operation* const op = *it;

            // Get the set of registers accessed by this operation
            std::vector<size_t> readSet;
            std::vector<size_t> writeSet;

            GetAccessedRegisters(*op, readSet, writeSet);

            // Check for RAW hazards
            // Renaming ensures that other hazards are not possible for local registers
            // Explicit constraints added to the constraint schedule ensure that other hazards are not possible for
            // global registers
            bool emitNow = true;

            for (const size_t registerIndex : readSet)
            {
                if (registersWritten.end() != registersWritten.find(registerIndex))
                {
                    emitNow = false;
                }
            }

            for (const size_t registerIndex : writeSet)
            {
                registersWritten.insert(registerIndex);
            }

            if (op->_opcode == Opcode::StartCondition)
            {
                if (op->_flags._startCondition._globalsBefore)
                {
                    // If there are globals, prints, asserts, or string operations still to schedule, do not emit start
                    // condition yet
                    if (numWriteGlobals > 0 || numPrintAssertAndStringOps > 0)
                    {
                        emitNow = false;
                    }
                }

                // If StartCondition seen, disable globals-after-start-condition constraint
                // for all following stages
                if (emitNow)
                {
                    globalsAfterStartConditionNext = false;

                    startConditionStage = true;
                    printStageBeforeStartCondition = op->_flags._startCondition._globalsBefore;
                }
            }
            else if (op->_opcode == Opcode::WriteGlobal)
            {
                // Mask emitNow with globals-after-start-condition constraint
                emitNow = emitNow && !globalsAfterStartCondition;

                if (emitNow)
                {
                    assert(numWriteGlobals > 0);
                    numWriteGlobals--;
                }
            }
            else if (op->_opcode == Opcode::Print || op->_opcode == Opcode::Assert ||
                     op->_opcode == Opcode::FormatString || op->_opcode == Opcode::FormatEnum ||
                     op->_opcode == Opcode::ReferenceString || op->_opcode == Opcode::AssertStringEqual)
            {
                // Even though this will not be emitted now, it is important to
                // keep it in the operation list until all dependencies are met
                // so that start condition is emitted at the right time in the
                // case where these ops should be inserted before start condition.
                if (emitNow)
                {
                    // Operation has already been saved to print stage
                    operations.erase(it);

                    assert(numPrintAssertAndStringOps > 0);
                    numPrintAssertAndStringOps--;

                    emitNow = false;
                }
            }

            if (emitNow)
            {
                stage._operations.push_back(*op);
                operations.erase(it);
            }

            it = nextIt;
        }

        if (!stage._operations.empty())
        {
            basicBlock._stages.push_back(stage);

            if (startConditionStage)
            {
                // Save iterator to stage with start condition
                startConditionStageIt = basicBlock._stages.end();
                startConditionStageIt--;
            }
        }

        globalsAfterStartCondition = globalsAfterStartConditionNext;
    }

    // Add final stage with prints, string table operations, and assertions now

    // FormatString operations come first, because they add strings to the string table
    // which may be read out by print operations
    printStage._operations.splice(printStage._operations.begin(), stringFormats);

    // AssertStringEqual come after prints
    // because AssertStringEqual operations can stop simulation
    printStage._operations.splice(printStage._operations.end(), assertStringEquals);

    // String reference operations come after prints and AssertStringEqual
    // because they may cause strings to be removed from the string table
    printStage._operations.splice(printStage._operations.end(), stringReferences);

    // assertions come last to allow prints to execute before stopping simulation
    printStage._operations.splice(printStage._operations.end(), assertions);

    if (!printStage._operations.empty())
    {
        if (printStageBeforeStartCondition)
        {
            // Insert print stage before start condition stage
            basicBlock._stages.insert(startConditionStageIt, printStage);
        }
        else
        {
            // Insert print stage at the end of thee pipeline stage
            basicBlock._stages.push_back(printStage);
        }
    }

    const size_t stageCountAfter = basicBlock._stages.size();

    if (stageCountBefore == stageCountAfter)
    {
        // No stages were added, add one to ensure barriers and stages() operations are honored
        Stage stage = {};
        stage._atomicSequence = sequenceNumber;
        stage._fileAndLineNumbers = fileAndLineNumbers;

        basicBlock._stages.push_back(stage);
    }
}

// Returns true if the src operation is a WriteGlobal
// and the destination operation reads from or writes to the same global
bool IsGlobalRawWawHazard(const Program& program, const Operation& srcOp, const Operation& dstOp)
{
    if (srcOp._opcode == Opcode::WriteGlobal)
    {
        assert(1 == srcOp._dst.size());
        const size_t globalIndex = srcOp._dst[0].GetAccessedRegister()._registerIndex;
        assert(program._registerTable[globalIndex]._type == RegisterType::Global);

        std::vector<size_t> readSet;
        std::vector<size_t> writeSet;

        GetAccessedRegisters(dstOp, readSet, writeSet);

        for (const size_t r : readSet)
        {
            if (r == globalIndex)
            {
                return true;
            }
        }

        for (const size_t w : writeSet)
        {
            if (w == globalIndex)
            {
                return true;
            }
        }
    }

    return false;
}

bool IsAsyncCall(const Operation& op) { return (Opcode::Enqueue == op._opcode) && op._flags._enqueue._isAsyncCall; }

void RemoveUnnecessaryLineNumbers(OperationList& operations)
{
    // Detects sequences of Opcode::LineNumber and removes all but the last
    // This ensures that unnecessary pipeline stages are not added for line numbers with no associated code
    // In the optimized case, remove all line nums.
    auto it = operations.begin();
    auto nextIt = it;

    for (/*nothing*/; nextIt != operations.end(); it = nextIt)
    {
        // Get iterator for next loop iteration
        nextIt = it;
        nextIt++;

        const Operation& firstOp = *it;

        if (Opcode::LineNumber == firstOp._opcode)
        {
            if (GetCodeGenConfig()._optimize == 0)
            {
                if (nextIt != operations.end())
                {
                    const Operation& nextOp = *nextIt;

                    if (Opcode::LineNumber == nextOp._opcode)
                    {
                        operations.erase(it);
                    }
                }
            }
            else
            {
                operations.erase(it);
            }
        }
    }
}

void PropagateAndRemovePredicateHintOperations(OperationList& operations)
{
    bool isPredicated = false;

    for (auto it = operations.begin(); it != operations.end(); ++it)
    {
        Operation& op = *it;
        if (op._opcode == Opcode::PushPredicate)
        {
            isPredicated = true;
        }
        else if (op._opcode == Opcode::PopPredicate)
        {
            isPredicated = false;
        }
        else
        {
            op._isPredicated = isPredicated;
        }
    }

    const auto shouldRemove = [](const Operation& op)
    {
        bool result = false;

        switch (op._opcode)
        {
        case Opcode::PushPredicate:
        case Opcode::PopPredicate:
            result = true;
            break;

        default:
            break;
        }

        return result;
    };

    operations.remove_if(shouldRemove);
}

size_t GetSchedulePipelineStageCount(const schedule_t& schedule)
{
    size_t result = 0;

    for (const auto& p : schedule)
    {
        result = std::max(result, p.first + 1);
    }

    return result;
}

size_t ScoreSchedule(const Program& program, const schedule_t& schedule)
{
    size_t result = 0;

    // Maps local register index to the last pipeline stage where it was read
    std::map<size_t, size_t> lastReadStage;

    // Maps local register index to the only pipeline stage where it was written
    std::map<size_t, size_t> writeStage;

    const size_t pipelineStageCount = GetSchedulePipelineStageCount(schedule);

    // Iterate though pipeline stages
    for (size_t stageIndex = 0; stageIndex < pipelineStageCount; stageIndex++)
    {
        const auto it = schedule.find(stageIndex);
        if (it == schedule.end())
        {
            continue;
        }

        const std::list<const Operation*>& operations = it->second;

        // Update lastReadStage & writeStage
        for (const Operation* const op : operations)
        {
            for (const SourceOperand& srcOp : op->_src)
            {
                if (SourceOperandType::Register == srcOp.Type())
                {
                    const size_t registerIndex = srcOp.GetAccessedRegister()._registerIndex;

                    if (IsLocalRegister(program, registerIndex))
                    {
                        lastReadStage[registerIndex] = stageIndex;
                    }
                }
            }

            for (const DestinationOperand& destOp : op->_dst)
            {
                const size_t registerIndex = destOp.GetAccessedRegister()._registerIndex;

                if (IsLocalRegister(program, registerIndex))
                {
                    SafeInsert(writeStage, registerIndex, stageIndex);
                }
            }
        }
    }

    const auto CostFunction =
        [&program](const size_t registerIndex, const size_t readPipelineStage, const size_t writePipelineStage)
    {
        assert(readPipelineStage >= writePipelineStage);
        const size_t distance = readPipelineStage - writePipelineStage;

        const size_t width = program._registerTable[registerIndex]._width;

        // If the producer and consumer are in the same pipeline stage (distance == 0) - then no pipeline registers are
        // used to hold the intermediate data
        return (distance * width);
    };

    // For all registers that are read
    for (const auto& p : lastReadStage)
    {
        const size_t registerIndex = p.first;

        const size_t readPipelineStage = p.second;

        const auto it = writeStage.find(registerIndex);

        // If a register has no writes, assume it is written in the first stage (will come from input fifo)
        const size_t writePipelineStage = (it == writeStage.end()) ? 0 : it->second;

        result += CostFunction(registerIndex, readPipelineStage, writePipelineStage);
    }

    // Handle registers that are written by never read, assume they are read in the last stage (live out)
    for (const auto& p : writeStage)
    {
        const size_t registerIndex = p.first;

        const size_t writePipelineStage = p.second;

        if (lastReadStage.end() == lastReadStage.find(registerIndex))
        {
            const size_t readPipelineStage = pipelineStageCount;

            result += CostFunction(registerIndex, readPipelineStage, writePipelineStage);
        }
    }

    return result;
}

// Aggregate all of a stage's line numbers in a set.
// This is done once initially when the stage is created,
// and again after all optimizations have been performed.
// Optimizations will move operations around, making the first pass stale.
void CollectPerStageLineNumberInfo(const Program& program, BasicBlock& basicBlock)
{
    for (auto& stage : basicBlock._stages)
    {
        // Get the set of line numbers associated with this pipeline stage
        std::set<FileAndLineNumber> fileAndLineNumbers;

        for (const Operation op : stage._operations)
        {
            for (const FileAndLineNumber& loc : op._locations)
            {
                fileAndLineNumbers.insert(loc);
            }
        }

        if (!fileAndLineNumbers.empty())
        {
            stage._fileAndLineNumbers = fileAndLineNumbers;
        }
    }
}

// Schedules the operations in basicBlock._operations into specific pipeline stages
void ScheduleBasicBlock(const Program& program, BasicBlock& basicBlock)
{
    PropagateLineNumbers(&basicBlock);

    RemoveUnnecessaryLineNumbers(basicBlock._operations);

    {
        PropagateAndRemovePredicateHintOperations(basicBlock._startConditionOperations);
        PropagateAndRemovePredicateHintOperations(basicBlock._operations);

        for (auto& stage : basicBlock._stages)
        {
            PropagateAndRemovePredicateHintOperations(stage._operations);
        }
    }

    // The only stages in the basic block at this point are Enqueue stages added by AppendStage
    // Those must appear at the end of the basic block
    std::list<Stage> appendedStages = basicBlock._stages;

    basicBlock._stages.clear();

    assert(0 == basicBlock.GetNextAtomicSequenceNumber());

    if (basicBlock.HasStartCondition())
    {
        // Emit 1 pipeline stage corresponding to all start condition operations
        std::list<const Operation*> operationPointers;

        for (const Operation& op : basicBlock._startConditionOperations)
        {
            operationPointers.push_back(&op);
        }

        EmitPipelineStage(basicBlock, operationPointers);
    }

    const size_t carryChainWidthPerLogicLevel = GetCodeGenConfig()._carryChainWidthPerLogicLevel;

    // In order to speed up the scheduling process, a new set of dense register IDs are allocated
    // Path length tracking runs with these dense register ids
    std::map<size_t, size_t> originalToDenseRegisterMap;

    size_t denseRegisterCount = 0;

    struct OperationMetaData
    {
        const Operation* _op;
        size_t _pathLength;
        std::vector<size_t> _denseSrcReg;
        std::vector<size_t> _denseDstReg;
    };

    std::list<OperationMetaData> operationMetaDataList;

    const auto updateDenseRegisterMap = [&](const size_t originalRegisterIndex, std::vector<size_t>& denseVectorOut)
    {
        const auto it = originalToDenseRegisterMap.find(originalRegisterIndex);

        const size_t denseIndex = (originalToDenseRegisterMap.end() == it) ? denseRegisterCount : it->second;

        if (originalToDenseRegisterMap.end() == it)
        {
            SafeInsert(originalToDenseRegisterMap, originalRegisterIndex, denseIndex);

            denseRegisterCount++;
        }

        denseVectorOut.push_back(denseIndex);
    };

    for (const Operation& operation : basicBlock._operations)
    {
        OperationMetaData operationMetaData = {};

        operationMetaData._op = &operation;
        operationMetaData._pathLength = GetOpPathLength(program, operation, carryChainWidthPerLogicLevel);

        for (const SourceOperand& sourceOperand : operation._src)
        {
            if (sourceOperand.Type() == SourceOperandType::Register)
            {
                updateDenseRegisterMap(sourceOperand.GetAccessedRegister()._registerIndex,
                                       operationMetaData._denseSrcReg);
            }
        }

        for (const DestinationOperand& destOperand : operation._dst)
        {
            updateDenseRegisterMap(destOperand.GetAccessedRegister()._registerIndex, operationMetaData._denseDstReg);
        }

        operationMetaDataList.push_back(operationMetaData);
    }

    assert(operationMetaDataList.size() == basicBlock._operations.size());

    // Maps operation pointers to scheduler nodes
    // Nodes are numbered in the order operations appear in the input operation list
    std::map<const Operation*, ConstraintScheduler::node_t> operationToNode;

    const OperationListDependencyGraph dependencyGraph =
        ComputeOperationListDependencyGraph(basicBlock._operations, program);

    ConstraintScheduler scheduler(program, dependencyGraph);

    // Add nodes to the scheduler
    for (const OperationMetaData& op : operationMetaDataList)
    {
        // Note that {Begin,End}Atomic are added to the scheduler
        {
            size_t minPipelineStage = 0;

            // For fixed-latency exports, stage 0 inputs are not registered (they come directly from input ports)
            // so it is impossible to get a net representing values on stage -1
            // Therefore, if an operation requires registered input, don't let it run in stage 1
            if (basicBlock._function->_functionNode->IsFixedLatency() && OperationHasRegisteredInput(*op._op))
            {
                minPipelineStage = 1;
            }

            const ConstraintScheduler::node_t node =
                scheduler.AddNode(op._op, minPipelineStage, op._pathLength, op._denseSrcReg, op._denseDstReg);

            // update mapping between operations and nodes
            SafeInsert(operationToNode, op._op, node);
        }
    }

    // Add constraints to ensure a correct schedule

    // Data dependencies & type barriers
    for (const auto& p : dependencyGraph.forwardOperationDependencies)
    {
        const Operation* const srcOp = p.first;

        const ConstraintScheduler::node_t srcNode = SafeLookup(operationToNode, srcOp);

        for (const Operation* const dstOp : p.second)
        {
            const ConstraintScheduler::node_t dstNode = SafeLookup(operationToNode, dstOp);

            const size_t inputRoutingDelay = GetInputRoutingDelay(*dstOp);

            bool isLoadMemoryPredicateConstraint = false;
            bool isExternCallPredicateConstraint = false;

            // Determine if this dependency is for the load memory predicate
            if ((dstOp->_opcode == Opcode::LoadMemory) &&
                dstOp->_flags._loadMemory._isPredicated)
            {
                assert(3 == dstOp->_src.size());

                for (const DestinationOperand& dstOperand : srcOp->_dst)
                {
                    if ((DestinationOperandType::Register == dstOperand.Type()) &&
                        (SourceOperandType::Register == dstOp->_src[2].Type()) &&
                        (dstOperand.GetAccessedRegister()._registerIndex ==
                         dstOp->_src[2].GetAccessedRegister()._registerIndex))
                    {
                        isLoadMemoryPredicateConstraint = true;
                    }
                }
            }

            // Determine if this dependency is for the predicate
            // in a call to a side-effect-free, fixed-latency, external function
            if ((dstOp->_opcode == Opcode::InlineExternalModule) && dstOp->_flags._callInlineExternalModule._isPure)
            {
                assert(!dstOp->_src.empty()); // predicate is the first operand

                for (const DestinationOperand& dstOperand : srcOp->_dst)
                {
                    if ((DestinationOperandType::Register == dstOperand.Type()) &&
                        (SourceOperandType::Register == dstOp->_src[0].Type()) &&
                        (dstOperand.GetAccessedRegister()._registerIndex ==
                         dstOp->_src[0].GetAccessedRegister()._registerIndex))
                    {
                        isExternCallPredicateConstraint = true;
                    }
                }
            }

            // See ConstraintScheduler::ApplyDataHazard
            scheduler.AddDataHazardConstraint(srcNode, dstNode, inputRoutingDelay, isLoadMemoryPredicateConstraint,
                                              isExternCallPredicateConstraint);

            const bool srcHasRegisteredOutput = OperationHasRegisteredOutput(*srcOp);
            const bool dstHasRegisteredInput = OperationHasRegisteredInput(*dstOp);

            const bool srcHasHardenedOutput = srcHasRegisteredOutput && OpcodeUsesHardenedRegisters(srcOp->_opcode);
            const bool dstHasHardenedInput = dstHasRegisteredInput && OpcodeUsesHardenedRegisters(dstOp->_opcode);

            if (srcHasHardenedOutput && dstHasHardenedInput)
            {
                // Output registers of the source and input registers
                // of the destination are contained within the modules themselves
                // The data traveling between them must flow through 1 level of pipeline registers
                // in the generated code, because there is no way to the src output and dst input registers together
                // (see ConstraintScheduler::ApplyConstraint: the constraint holds only while both registers
                // are still enabled)

                // If the destination is in an atomic block with update rate = 1
                // and the source is not in the same atomic block
                // then apply the constraint to the atomic block that constains the destination
                ConstraintScheduler::node_t registerConstraintDstNode = dstNode;

                const auto dstOperationToAtomicBlockIndexIt = dependencyGraph.operationToAtomicBlockIndex.find(dstOp);

                if (dstOperationToAtomicBlockIndexIt != dependencyGraph.operationToAtomicBlockIndex.end())
                {
                    const std::vector<size_t>& dstAtomicBlockIndexVector = dstOperationToAtomicBlockIndexIt->second;
                    for (size_t di = 0; di < dstAtomicBlockIndexVector.size(); di++)
                    {
                        const size_t dstAtomicBlockIndex = dstAtomicBlockIndexVector[di];
                        const Operation* const beginOp =
                            SafeLookup(dependencyGraph.atomicBlockIndexToBeginAtomicOp, dstAtomicBlockIndex);

                        assert(beginOp->_opcode == Opcode::BeginAtomic);

                        const size_t updateRate = beginOp->_flags._atomicBlockDesc._updateRate;

                        // If the destination is in an atomic block with update
                        // rate = 1, it must be the leaf-most atomic block because
                        // equally or less restrictive nested atomics are removed
                        if (di == dstAtomicBlockIndexVector.size() - 1)
                        {
                            if (updateRate == 1)
                            {
                                // Check if source is in the same atomic block
                                bool srcInDstAtomicBlock = false;

                                const auto srcOperationToAtomicBlockIndexIt =
                                    dependencyGraph.operationToAtomicBlockIndex.find(srcOp);
                                const bool srcOperationInAtomicBlock =
                                    (dependencyGraph.operationToAtomicBlockIndex.end() !=
                                     srcOperationToAtomicBlockIndexIt);

                                if (srcOperationInAtomicBlock)
                                {
                                    for (const size_t srcAtomicBlockIndex : srcOperationToAtomicBlockIndexIt->second)
                                    {
                                        if (srcAtomicBlockIndex == dstAtomicBlockIndex)
                                        {
                                            srcInDstAtomicBlock = true;
                                            break;
                                        }
                                    }
                                }

                                // If source is not in the same atomic block
                                if (!srcInDstAtomicBlock)
                                {
                                    // Apply contraint
                                    registerConstraintDstNode = SafeLookup(operationToNode, beginOp);
                                }
                            }
                        }
                        else
                        {
                            assert(updateRate != 1);
                        }
                    }
                }

                // "hardened output to input register"
                scheduler.AddHardenedRegisterConstraint(srcNode, registerConstraintDstNode, srcOp, dstOp);
            }
        }
    }

    // Stage barriers
    for (auto it = basicBlock._operations.begin(); it != basicBlock._operations.end(); ++it)
    {
        const Operation& op = *it;

        // Opcode::Stage is treated as a barrier when not in an atomic block
        const bool inAtomicBlock =
            dependencyGraph.operationToAtomicBlockIndex.end() != dependencyGraph.operationToAtomicBlockIndex.find(&op);

        if (Opcode::Stage == op._opcode)
        {
            // These operations are treated as barriers
            assert(!inAtomicBlock);

            // All preceding operations must run before the barrier (or at the same time)
            for (auto it2 = basicBlock._operations.begin(); it2 != it; ++it2)
            {
                const Operation& otherOp = *it2;

                // "before stage barrier": begin = srcPipelineStage
                scheduler.AddOffsetConstraint(SafeLookup(operationToNode, &otherOp),
                                              SafeLookup(operationToNode, &op), 0);
            }

            // All following operations must run after the barrier
            auto it2 = it;
            ++it2;

            for (/*nothing*/; it2 != basicBlock._operations.end(); ++it2)
            {
                const Operation& otherOp = *it2;

                // "after stage barrier": begin = srcPipelineStage + 1
                scheduler.AddOffsetConstraint(SafeLookup(operationToNode, &op),
                                              SafeLookup(operationToNode, &otherOp), 1);
            }
        }
    }

    // Line number barriers
    for (auto it = basicBlock._operations.begin(); it != basicBlock._operations.end(); ++it)
    {
        const Operation& op = *it;

        const Operation* nextLineOp = nullptr;

        // Opcode::LineNumber is treated as a barrier when not in an atomic block
        const bool inAtomicBlock =
            dependencyGraph.operationToAtomicBlockIndex.end() != dependencyGraph.operationToAtomicBlockIndex.find(&op);

        if ((Opcode::LineNumber == op._opcode) && !inAtomicBlock)
        {
            std::vector<const Operation*> operationsAfterLineNum;

            // These operations are treated as barriers
            assert(!inAtomicBlock);
            assert(GetCodeGenConfig()._optimize == 0);

            // Operations after the current line number (and before the next line number) should not be scheduled
            // before the current line number
            OperationList::iterator it2 = it;
            ++it2;
            for (/* nothing */; it2 != basicBlock._operations.end(); ++it2)
            {
                const Operation& otherOp = *it2;

                if (Opcode::LineNumber != otherOp._opcode)
                {
                    operationsAfterLineNum.push_back(&otherOp);
                }
                else
                {
                    // This is a line number but need to check if it is contained within an atomic block
                    // in which case it should not be treated as a barrier.
                    const bool inAtomicBlock = dependencyGraph.operationToAtomicBlockIndex.end() !=
                                               dependencyGraph.operationToAtomicBlockIndex.find(&otherOp);

                    if (!inAtomicBlock)
                    {
                        nextLineOp = &otherOp;

                        // Line number not contained within an atomic block.
                        // Treat as barrier.
                        // Add constraints for the operations in operationsAfterLineNum
                        break;
                    }
                }
            }

            for (const Operation* op2 : operationsAfterLineNum)
            {
                // Operations after the current line number should not be scheduled before the current line number
                // "line number": begin = srcPipelineStage
                scheduler.AddOffsetConstraint(SafeLookup(operationToNode, &op), SafeLookup(operationToNode, op2), 0);

                if (nextLineOp)
                {
                    // Operations after current line number should be scheduled before next line number
                    // "line number": begin = srcPipelineStage + 1
                    scheduler.AddOffsetConstraint(SafeLookup(operationToNode, op2),
                                                  SafeLookup(operationToNode, nextLineOp), 1);
                }
            }

            // The next line number must run after the current line number
            if (it2 != basicBlock._operations.end())
            {
                const Operation& otherOp = *it2;

                assert(Opcode::LineNumber == otherOp._opcode);

                // "line number": begin = srcPipelineStage + 1
                scheduler.AddOffsetConstraint(SafeLookup(operationToNode, &op),
                                              SafeLookup(operationToNode, &otherOp), 1);
            }
        }
    }

    // Assert barriers
    // to prevent prints from being reordered past assertions
    std::list<const Operation*> assertBarrierOps;

    for (const Operation& op : basicBlock._operations)
    {
        if (Opcode::Assert == op._opcode)
        {
            const auto assertAtomicBlocksIt = dependencyGraph.operationToAtomicBlockIndex.find(&op);

            const bool assertInAtomic = assertAtomicBlocksIt != dependencyGraph.operationToAtomicBlockIndex.end();

            for (const Operation* const prevOp : assertBarrierOps)
            {
                const auto prevOpAtomicBlocksIt = dependencyGraph.operationToAtomicBlockIndex.find(prevOp);

                const bool prevInAtomic = prevOpAtomicBlocksIt != dependencyGraph.operationToAtomicBlockIndex.end();

                // Avoid constraining the atomic in a way
                // that could make scheduling fail.
                bool addConstraint = false;

                if (prevInAtomic && assertInAtomic)
                {
                    if (prevOpAtomicBlocksIt->second == assertAtomicBlocksIt->second)
                    {
                        // Both operations are in the same set of atomic/schedule blocks
                        // Scheduling of those blocks will not be impacted
                        // by requiring the assert to not be moved before the previous operation
                        addConstraint = true;
                    }
                }
                else if (!assertInAtomic)
                {
                    // The assert is not in an atomic/schedule block
                    // So there is no problem constraining it to potentially
                    // run later than it otherwise would
                    addConstraint = true;
                }

                if (addConstraint)
                {
                    // "assert barrier": begin = srcPipelineStage
                    scheduler.AddOffsetConstraint(SafeLookup(operationToNode, prevOp),
                                                  SafeLookup(operationToNode, &op), 0);
                }
            }
        }
        else if (DoesOpcodeRequireAssertBarrier(op._opcode))
        {
            assertBarrierOps.push_back(&op);
        }
    }

    // Atomic blocks
    std::stack<const Operation*> beginAtomicStack;
    const Operation* previousEndAtomic = nullptr;

    for (const Operation& op : basicBlock._operations)
    {
        const Operation* const operationPointer = &op;

        if (Opcode::BeginAtomic == op._opcode)
        {
            if (previousEndAtomic &&
                (op._flags._atomicBlockDesc._chainIndex == previousEndAtomic->_flags._atomicBlockDesc._chainIndex))
            {
                // The (up to 3) atomic blocks for for atomic memory access must run back to back
                // The _chainIndex check above validates that the 2 atomic blocks stem from the same atomic block in the
                // source
                size_t distance = 1;

                if ((AtomicBlockType::MemoryLoad == previousEndAtomic->_flags._atomicBlockDesc._type) &&
                    (AtomicBlockType::MemoryStore == op._flags._atomicBlockDesc._type))
                {
                    // Don't directly connect memory output register to memory input register
                    distance = 2;
                }

                // "atomic chaining": begin = srcPipelineStage + distance, end = begin + distance
                scheduler.AddOffsetConstraint(SafeLookup(operationToNode, previousEndAtomic),
                                              SafeLookup(operationToNode, operationPointer), distance,
                                              distance + distance);
            }

            beginAtomicStack.push(operationPointer);
        }

        if (Opcode::EndAtomic == op._opcode)
        {
            assert(!beginAtomicStack.empty());
            const Operation* previousBeginAtomic = beginAtomicStack.top();
            beginAtomicStack.pop();

            // Add a BeginAtomic->EndAtomic constraint to ensure
            // that the user-specified stage count is exactly honored
            // For the typical case of UpdateRate == 1, the EndAtomic is scheduled in the same stage as the
            // BeginAtomic
            // "begin->end atomic": begin = srcPipelineStage + updateRate - 1, end = begin + 1
            const size_t beginToEndOffset = previousBeginAtomic->_flags._atomicBlockDesc._updateRate - 1;

            scheduler.AddOffsetConstraint(SafeLookup(operationToNode, previousBeginAtomic),
                                          SafeLookup(operationToNode, operationPointer), beginToEndOffset,
                                          beginToEndOffset + 1);

            previousEndAtomic = &op;
        }

        const auto it = dependencyGraph.operationToAtomicBlockIndex.find(operationPointer);
        if (it != dependencyGraph.operationToAtomicBlockIndex.end())
        {
            // Async calls can be delayed until after the EndAtomic
            // This is a safe transformation because there is no guarantee about
            // the delay between when the call is made, and when callee function execution starts
            if (!IsAsyncCall(op))
            {
                // For each atomic block that this operation is contained within
                for (const size_t atomicBlockIndex : it->second)
                {
                    // This operation is contained within an atomic block
                    const Operation* const beginOp =
                        SafeLookup(dependencyGraph.atomicBlockIndexToBeginAtomicOp, atomicBlockIndex);
                    assert(beginOp->_opcode == Opcode::BeginAtomic);

                    {
                        // Add a constraint between the BeginAtomic and this operation
                        // This causes BeginAtomic to act as a stand-in for the whole block
                        // And the entire block does not start scheduling until the BeginAtomic is scheduled
                        // "begin atomic->op": begin = srcPipelineStage, end = srcPipelineStage + updateRate
                        scheduler.AddOffsetConstraint(SafeLookup(operationToNode, beginOp),
                                                      SafeLookup(operationToNode, operationPointer), 0,
                                                      beginOp->_flags._atomicBlockDesc._updateRate);
                    }
                }

                for (const size_t atomicBlockIndex : it->second)
                {
                    {
                        // Add a constraint between this operation and EndAtomic
                        const Operation* const endOp =
                            SafeLookup(dependencyGraph.atomicBlockIndexToEndAtomicOp, atomicBlockIndex);
                        assert(endOp->_opcode == Opcode::EndAtomic);

                        // "op->end atomic": begin = srcPipelineStage
                        scheduler.AddOffsetConstraint(SafeLookup(operationToNode, operationPointer),
                                                      SafeLookup(operationToNode, endOp), 0);
                    }
                }
            }

            {
                const size_t atomicBlockIndex = it->second.back();

                const Operation* const beginOp =
                    SafeLookup(dependencyGraph.atomicBlockIndexToBeginAtomicOp, atomicBlockIndex);
                assert(beginOp->_opcode == Opcode::BeginAtomic);

                // Only apply to leaf atomic blocks
                if (!beginOp->_flags._atomicBlockDesc._containsAtomic)
                {
                    // Writes to globals are scheduled in the last stage of the atomic block
                    // And reads from globals are scheduled in the first stage of the atomic block
                    // to enable code to specify how much an loop can be unrolled
                    // This is safe because of the transformation applied by CheckAndRewriteAtomics
                    // It adds a mov operation to read from all globals (these can be scheduled early)
                    // and it converts all writes to write to locals, and then updates the global at the end of the
                    // block

                    // If KillMoves could optimze away moves with global sources
                    // reads from globals might potentially not have Opcode::Mov (and have other sources besides the
                    // global, which would cause unsolvable constraint graph)
                    assert(!IsRegisterTypeAllowedInKillMoves(RegisterType::Global));

                    bool forcePipelineStageForGlobalAccess = false;
                    size_t forcedPipelineStageOffset = 0;
                    bool writeConstraint = false;

                    assert(beginOp->_flags._atomicBlockDesc._updateRate > 0);
                    assert(!beginOp->_flags._atomicBlockDesc._containsAtomic);

                    if (Opcode::WriteGlobal == op._opcode)
                    {
                        forcePipelineStageForGlobalAccess = true;
                        forcedPipelineStageOffset = beginOp->_flags._atomicBlockDesc._updateRate - 1;

                        writeConstraint = true;
                    }
                    else
                    {
                        for (const SourceOperand& srcOp : op._src)
                        {
                            if (SourceOperandType::Register == srcOp.Type())
                            {
                                const RegisterDescription& regDesc =
                                    program._registerTable[srcOp.GetAccessedRegister()._registerIndex];
                                if (RegisterType::Global == regDesc._type)
                                {
                                    // CheckAndRewriteAtomics ensures a move operation to read from the global and write
                                    // into a local If this was not true, then there could be other sources of the
                                    // operation which might not be scheduled in the first pipeline stage
                                    // CheckAndRewriteAtomics does not rewrite loads
                                    // from memory where the source operand is a global
                                    // MemToArray can insert gather operations from globals
                                    assert((Opcode::Mov == op._opcode) || (Opcode::LoadMemory == op._opcode) ||
                                           (Opcode::Gather == op._opcode));

                                    forcePipelineStageForGlobalAccess = true;
                                    forcedPipelineStageOffset = 0;

                                    writeConstraint = false;
                                }
                            }
                        }
                    }

                    if (forcePipelineStageForGlobalAccess)
                    {
                        // "global write in final stage" or "global read in first stage":
                        // begin = srcPipelineStage + forcedPipelineStageOffset, end = begin + 1
                        scheduler.AddOffsetConstraint(SafeLookup(operationToNode, beginOp),
                                                      SafeLookup(operationToNode, operationPointer),
                                                      forcedPipelineStageOffset, forcedPipelineStageOffset + 1);
                    }
                }
            }
        }
    }
    assert(beginAtomicStack.empty());

    // Operations with global side effects should not be reordered - to prevent another thread from seeing out of order
    // writes The operations are
    // * Read/Write globals (registers or memories).  Reads can be reordered past other reads.
    // * Enqueue operations (the only enqeue operations in BasicBlock._operations are async function calls -
    // conservatively assume the called function may access global state
    // * Atomic blocks - this are considered separately to avoid situations where a BeginAtomic is scheduled too soon
    // (because it does not take into account these constraints within the atomic block)
    {
        // Find deepest atomic nesting
        // Use a minimum of 1 so that following algorithm will run at least one
        // iteration even when atomics do not exist.
        size_t deepestAtomicBlockDepth = 1;
        {
            size_t atomicBlockDepth = 0;
            for (const Operation& op : basicBlock._operations)
            {
                if (Opcode::BeginAtomic == op._opcode)
                {
                    atomicBlockDepth++;
                    deepestAtomicBlockDepth = std::max<size_t>(deepestAtomicBlockDepth, atomicBlockDepth);
                }
                else if (Opcode::EndAtomic == op._opcode)
                {
                    assert(atomicBlockDepth > 0);
                    atomicBlockDepth--;
                }
            }
            assert(atomicBlockDepth == 0);
        }
        assert(deepestAtomicBlockDepth > 0);

        // Apply to one nesting depth of atomic blocks at a time
        for (size_t atomicBlockDepthIteration = 0; atomicBlockDepthIteration < deepestAtomicBlockDepth;
             atomicBlockDepthIteration++)
        {
            std::list<const Operation*> previousSharedReads;
            const Operation* previousSharedWrite = nullptr;

            size_t atomicBlockDepth = 0;

            std::vector<size_t> registersRead;
            std::vector<size_t> registersWritten;

            for (const Operation& op : basicBlock._operations)
            {
                const Operation* const operationPointer = &op;

                bool shouldAddConstraint = false;
                bool treatAsRead = false;
                bool treatAsWrite = false;
                bool isAsyncCall = false;

                if (Opcode::BeginAtomic == op._opcode)
                {
                    atomicBlockDepth++;

                    if (atomicBlockDepth == atomicBlockDepthIteration + 1)
                    {
                        // Don't allow this new atomic block to be reordered before the previous global operation
                        shouldAddConstraint = true;

                        treatAsWrite = true;
                    }
                }
                else if (Opcode::EndAtomic == op._opcode)
                {
                    assert(atomicBlockDepth > 0);
                    atomicBlockDepth--;
                }
                else
                {
                    if (atomicBlockDepth == atomicBlockDepthIteration)
                    {
                        GetAccessedRegisters(op, registersRead, registersWritten);

                        for (const size_t r : registersRead)
                        {
                            if (RegisterTypeDisallowsReordering(program._registerTable[r]._type))
                            {
                                shouldAddConstraint = true;
                                treatAsRead = true;
                            }
                        }

                        for (const size_t r : registersWritten)
                        {
                            if (RegisterTypeDisallowsReordering(program._registerTable[r]._type))
                            {
                                shouldAddConstraint = true;
                                treatAsWrite = true;
                            }
                        }

                        if (Opcode::Enqueue == op._opcode)
                        {
                            if (IsAsyncCall(op))
                            {
                                shouldAddConstraint = true;
                                isAsyncCall = true;
                            }
                            else
                            {
                                shouldAddConstraint = true;
                                treatAsWrite = true;
                            }
                        }

                        // Don't allow reference string operations to be reordered backward
                        // With out this, it is impossible to implement manual reference counting when strings are
                        // placed into memories as the manual reference count -1 operations can be scheduled before a
                        // use of the string
                        if (Opcode::ReferenceString == op._opcode)
                        {
                            shouldAddConstraint = true;
                            treatAsWrite = true;
                        }
                    }
                }

                if (shouldAddConstraint)
                {
                    // All constraints should be classified as read or write or an async call
                    assert(treatAsRead || treatAsWrite || isAsyncCall);

                    const auto addConstraint = [&](const Operation* const previousOperation)
                    {
                        // Note that the two operations are allowed to run concurrently
                        // There is no way for another thread to detect the difference between concurrent execution
                        // and sequential execution.  What is disallowed is operationPointer being scheduled before
                        // previousOperation
                        size_t sharedResourceOffset = 0;

                        if (Opcode::BeginAtomic == previousOperation->_opcode)
                        {
                            // The (previousOperation->_flags._atomicBlockDesc._updateRate - 1) is there to handle
                            // atomic blocks with an update rate > 1 If the code contains: atomic block A (update
                            // rate = 4), that writes to a global in the last stage followed by B: some other
                            // operation that writes to a global Then B cannot run until the last stage of A,
                            // otherwise the writes that B performs might be visible before the writes that A
                            // performs
                            sharedResourceOffset += (previousOperation->_flags._atomicBlockDesc._updateRate - 1);
                        }

                        // "shared resource ordering": begin = srcPipelineStage + sharedResourceOffset
                        scheduler.AddOffsetConstraint(SafeLookup(operationToNode, previousOperation),
                                                      SafeLookup(operationToNode, operationPointer),
                                                      sharedResourceOffset);
                    };

                    if (previousSharedWrite)
                    {
                        // schedule this operation after the preceding write
                        addConstraint(previousSharedWrite);
                    }

                    if (treatAsWrite)
                    {
                        if (!previousSharedReads.empty())
                        {
                            // schedule this write after all preceding reads
                            for (const Operation* const p : previousSharedReads)
                            {
                                addConstraint(p);
                            }

                            // no need to track previous reads of shared variables
                            // future writes and reads will have a constraint on
                            // the current operation, which transitively will add a constraint
                            // on previous shared reads
                            previousSharedReads.clear();
                        }

                        previousSharedWrite = operationPointer;
                    }
                    else if (treatAsRead)
                    {
                        previousSharedReads.push_back(operationPointer);

                        // note that previousSharedWrite is not set to null here
                        // other reads also have constraints on previousSharedWrite
                    }
                    else
                    {
                        // An async call must run after any preceding shared
                        // writes but that tis the only constraint.  If it fine
                        // to move async calls forward in the schedule past
                        // other shared resource resources and writes because
                        // there is no semantic difference between that and the
                        // async call parameters sitting in a fifo for a long
                        // time
                        assert(isAsyncCall);
                    }
                }
            }
        }
    }

    // Handle operations which access the string table
    // To ensure that the string table is treated as a resource which can be read and written
    {
        std::list<const Operation*> previousStringTableReaders;
        const Operation* previousStringTableWriter = nullptr;

        // String table constraints: begin = srcPipelineStage
        // No need for +1 here, because string operations within a pipeline stage
        // are ordered to avoid issues like use after free

        for (const Operation& op : basicBlock._operations)
        {
            const Operation* const operationPointer = &op;

            if (OpcodeWritesToStringTable(op._opcode))
            {
                if (previousStringTableWriter)
                {
                    // "string table WAW"
                    scheduler.AddOffsetConstraint(SafeLookup(operationToNode, previousStringTableWriter),
                                                  SafeLookup(operationToNode, operationPointer), 0);
                }

                for (const Operation* const previousReader : previousStringTableReaders)
                {
                    // "string table WAR"
                    scheduler.AddOffsetConstraint(SafeLookup(operationToNode, previousReader),
                                                  SafeLookup(operationToNode, operationPointer), 0);
                }

                previousStringTableWriter = operationPointer;
                previousStringTableReaders.clear();
            }
            else if (OperationReadsFromStringTable(op))
            {
                if (previousStringTableWriter)
                {
                    // "string table RAW"
                    scheduler.AddOffsetConstraint(SafeLookup(operationToNode, previousStringTableWriter),
                                                  SafeLookup(operationToNode, operationPointer), 0);
                }

                previousStringTableReaders.push_back(operationPointer);
            }
        }
    }

    scheduler.Finalize(originalToDenseRegisterMap);

    const size_t nodeCount = basicBlock._operations.size();

    // Iterating through all of the operations once is enough to realize all of the gains from this optimization
    size_t outerLoopIterations = 1;

    // This optimization algorithm is expensive
    // Only do it for optimization levels >= 2
    if (GetCodeGenConfig()._optimize < 2)
    {
        outerLoopIterations = 0;
    }

    // Start by scheduling all operations as soon as possible
    // Get the score of that schedule (the intial score to beat)
    scheduler.ScheduleOnce();

    size_t baselineScore = 0;
    size_t baselineStageCount = 0;

    {
        const schedule_t schedule = scheduler.GetSchedule();

        baselineScore = ScoreSchedule(program, schedule);
        baselineStageCount = GetSchedulePipelineStageCount(schedule);
    }

    const auto scoreOperation = [&](const Operation& op)
    {
        int64_t result = 0;

        {
            std::set<size_t> srcRegs;

            for (const SourceOperand& srcOp : op._src)
            {
                if (SourceOperandType::Register == srcOp.Type())
                {
                    const size_t registerIndex = srcOp.GetAccessedRegister()._registerIndex;

                    const RegisterDescription& rd = program._registerTable[registerIndex];

                    if (IsLocalRegisterType(rd._type))
                    {
                        // Don't double count a register
                        if (!Contains(srcRegs, registerIndex))
                        {
                            // Adding width here moves operations with many local inputs to the end of the list (lower
                            // priority)
                            result += static_cast<int64_t>(rd._width);

                            srcRegs.insert(registerIndex);
                        }
                    }
                }
            }
        }

        {
            std::set<size_t> dstRegs;

            for (const DestinationOperand& dstOp : op._dst)
            {
                if (DestinationOperandType::Register == dstOp.Type())
                {
                    const size_t registerIndex = dstOp.GetAccessedRegister()._registerIndex;

                    const RegisterDescription& rd = program._registerTable[registerIndex];

                    if (IsLocalRegisterType(rd._type))
                    {
                        // Don't double count a register
                        if (!Contains(dstRegs, registerIndex))
                        {
                            // Subtracting width here moves operations with many local outputs toward the begining of
                            // the list (higher priority)
                            result -= static_cast<int64_t>(rd._width);

                            dstRegs.insert(registerIndex);
                        }
                    }
                }
            }
        }

        return result;
    };

    // Operations with more local outputs than local inputs are more likely
    // to benefit from delaying their start state.
    // Sort operations by the difference between local inputs and local outputs.
    // Then shrink the list of operations if necessary to stay within the user-specified limit.
    struct DelayCandidate
    {
        // scoreOperation, computed once
        int64_t _score;
        ConstraintScheduler::node_t _node;
    };

    std::vector<DelayCandidate> delayCandidates;

    {
        ConstraintScheduler::node_t node = 0;

        for (const Operation& op : basicBlock._operations)
        {
            // Only allow delay for operations that are not in atomic blocks, to avoid affecting fmax.
            if (!scheduler.IsInAtomicBlock(node))
            {
                DelayCandidate delayCandidate = {};

                delayCandidate._score = scoreOperation(op);
                delayCandidate._node = node;

                delayCandidates.push_back(delayCandidate);
            }

            node++;
        }
    }

    // std::sort is not stable and the list is truncated below, so the order of operations with equal scores
    // matters: this must stay std::sort, over the operations in basic block order, with this comparison.
    std::vector<const DelayCandidate*> operationsToDelay;

    operationsToDelay.reserve(delayCandidates.size());

    for (const DelayCandidate& delayCandidate : delayCandidates)
    {
        operationsToDelay.push_back(&delayCandidate);
    }

    std::sort(operationsToDelay.begin(), operationsToDelay.end(),
              [](const DelayCandidate* const lhs, const DelayCandidate* const rhs)
              { return lhs->_score < rhs->_score; });

    const size_t scheduleLimit = static_cast<size_t>(GetCodeGenConfig()._scheduleLimit);
    if (operationsToDelay.size() > scheduleLimit)
    {
        if (GetCodeGenConfig()._verbosity == VerbosityLevel::Verbose)
        {
            std::cout << GetBasicBlockName(basicBlock) << " contains " << operationsToDelay.size()
                      << " instructions to potentially delay, which is above the scheduling limit of: " << scheduleLimit
                      << ".  Increasing the scheduling limit may reduce register usage.";
        }

        operationsToDelay.resize(scheduleLimit);
    }
    assert(operationsToDelay.size() <= scheduleLimit);

    // Only consider operations for delay if they were prioritized above
    std::vector<bool> shouldDelay(nodeCount, false);

    for (const DelayCandidate* const delayCandidate : operationsToDelay)
    {
        shouldDelay[delayCandidate->_node] = true;
    }

    for (size_t iterationIndex = 0; iterationIndex < outerLoopIterations; ++iterationIndex)
    {
        // Delay operations in the order in which they appear in the basic block
        // This produces better results than delaying operations in the order they appear in operationsToDelay
        for (ConstraintScheduler::node_t node = 0; node < nodeCount; node++)
        {
            if (!shouldDelay[node])
            {
                continue;
            }

            // Operations in atomic blocks are not candidates for delay
            assert(!scheduler.IsInAtomicBlock(node));

            // Delay the operation by 1 cycle, then 2, then 3, until no improvement is made
            while (true)
            {
                size_t newScore = 0;
                size_t newStageCount = 0;

                scheduler.BeginTrial(node, newScore, newStageCount);

                if ((newScore < baselineScore) && (newStageCount <= baselineStageCount))
                {
                    // Found an improved schedule
                    // This is the new score to beat
                    baselineScore = newScore;
                    baselineStageCount = newStageCount;

                    scheduler.AcceptTrial(node);
                }
                else
                {
                    // Revert changes from this iteration
                    scheduler.RejectTrial(node);

                    break;
                }
            }
        }
    }

    if (outerLoopIterations > 0)
    {
        scheduler.Finish();
    }

    const size_t numStages = scheduler.GetStageCount();

    // The operations of each stage, in the same order that they appear in the input operation list
    // This enables consistent output run-to-run (for example, there are some maps with Operation* as the key)
    std::vector<std::list<const Operation*>> stageOperations(numStages);

    {
        ConstraintScheduler::node_t node = 0;

        for (const Operation& op : basicBlock._operations)
        {
            if (scheduler.IsScheduled(node))
            {
                stageOperations[scheduler.GetStage(node)].push_back(&op);
            }

            node++;
        }
    }

    for (size_t stageIndex = 0; stageIndex < numStages; stageIndex++)
    {
        // Each pipeline stage is divided into multiple Stage structures
        // Within a given Stage structure, all operations can run in parallel
        EmitPipelineStage(basicBlock, stageOperations[stageIndex]);
    }

    const bool isFixedLatency = basicBlock._function->_functionNode->IsFixedLatency();

    // Appended stages go at the end
    for (Stage& stage : appendedStages)
    {
        // For fixed-latency functions, appended stage operations are all merged into the last stage
        // to not introduce a lower bound on the allowable latency
        stage._atomicSequence =
            isFixedLatency ? basicBlock.GetCurrAtomicSequenceNumber() : basicBlock.GetNextAtomicSequenceNumber();

        basicBlock._stages.push_back(stage);
    }
}
