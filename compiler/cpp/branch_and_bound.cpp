// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#include "pch.h"

std::ostream& operator<<(std::ostream& str, const IntegerParameterVector& paramVector)
{
    for (size_t i = 0; i < paramVector.GetParameterCount(); i++)
    {
        if (i > 0)
        {
            str << " ";
        }

        if (paramVector.IsParameterDefined(i))
        {
            const size_t value = paramVector.GetParameter(i);

            str << value;
        }
        else
        {
            str << "X";
        }
    }

    return str;
}

std::ostream& operator<<(std::ostream& str, const ObjectiveFunctionBounds& bounds)
{
    str << "[" << bounds._lowerBound << ", " << bounds._upperBound << "]";

    return str;
}

CompressedIntegerVector::CodeBook CompressedIntegerVector::CreateCodeBook(const std::vector<size_t>& ranges)
{
    CodeBook result = {};

    const size_t bitsPerWord = sizeof(word_t) * 8;

    size_t bitsRemaining = 0;

    for (const size_t range : ranges)
    {
        assert(range > 0);

        // Determine the number of bits required to represent this value
        const size_t bitCount = Log2RoundUp(range);

        // Check to see if there are enough bits remaining in the current word
        if (bitsRemaining < bitCount)
        {
            result._numWords++;

            bitsRemaining = bitsPerWord;
        }

        assert((bitCount == 0) || result._numWords > 0);

        CodeBookEntry cbe = {};

        cbe._upperBound = range;

        if (bitCount == 0)
        {
            cbe._isConstantZero = true;
        }
        else
        {
            cbe._wordIndex = result._numWords - 1;
            cbe._shift = bitsPerWord - bitsRemaining;
            cbe._mask = ((1ull << bitCount) - 1) << cbe._shift;
        }

        result._entries.push_back(cbe);

        assert(bitsRemaining >= bitCount);
        bitsRemaining -= bitCount;
    }

    return result;
}

CompressedIntegerVector::CompressedIntegerVector() : _codeBook(nullptr) {}

CompressedIntegerVector::CompressedIntegerVector(const CodeBook& codeBook)
    : _codeBook(&codeBook), _words(codeBook._numWords)
{
}

void CompressedIntegerVector::Set(const size_t index, const size_t value)
{
    const CodeBookEntry& cbe = GetCodeBookEntry(index);

    assert(value < cbe._upperBound);

    if (!cbe._isConstantZero)
    {
        word_t& word = _words[cbe._wordIndex];

        // clear old bits
        word &= ~cbe._mask;

        // write new bits
        word |= (value << cbe._shift);
    }
}

size_t CompressedIntegerVector::Get(const size_t index) const
{
    const CodeBookEntry& cbe = GetCodeBookEntry(index);

    if (cbe._isConstantZero)
    {
        return 0;
    }
    else
    {
        const word_t word = _words[cbe._wordIndex];

        return (word & cbe._mask) >> cbe._shift;
    }
}

const CompressedIntegerVector::CodeBookEntry& CompressedIntegerVector::GetCodeBookEntry(const size_t index) const
{
    assert(_codeBook);
    assert(index < _codeBook->_entries.size());

    return _codeBook->_entries[index];
}

// Returns false if maxWorkListSize is exceeded
bool IntegerBranchAndBoundImpl(const std::vector<size_t>& parameterRanges, const BoundObjectiveFunction& boundCallback,
                               const std::set<size_t>& parametersToOptimize,
                               const boost::optional<size_t> maxWorkListSize,
                               const std::map<size_t, size_t>& fixedParameterValues)
{
    const size_t parameterCount = parameterRanges.size();

    assert(parameterCount != 0);
    assert(!parametersToOptimize.empty());

    // Assert valid ranges
    for (const size_t& range : parameterRanges)
    {
        assert(range > 0);
    }

    // Determine how to encode parameter values
    const CompressedIntegerVector::CodeBook codeBook = CompressedIntegerVector::CreateCodeBook(parameterRanges);

    // Given an IntegerParameterVector with some undefined parameters
    // choose 1 parameter to define
    const auto selectParameterToDefine = [&](const IntegerParameterVector& ipv)
    {
        boost::optional<size_t> selectedParameterIndex;

        // Choose an undefined parameter with minimal range
        // This lazy defers evaluation of parameters with large ranges
        // until the end of the search, to avoid combinatorial explosion of the work list
        // Hopefully the search will terminate
        // before those parameters are reached, or the branching process
        // will eliminate large regions of the search space before those parameters are reached
        for (size_t i = 0; i < ipv.GetParameterCount(); i++)
        {
            if (!ipv.IsParameterDefined(i) && (parametersToOptimize.end() != parametersToOptimize.find(i)))
            {
                if (selectedParameterIndex)
                {
                    if (parameterRanges[i] < parameterRanges[*selectedParameterIndex])
                    {
                        selectedParameterIndex = i;
                    }
                }
                else
                {
                    selectedParameterIndex = i;
                }
            }
        }

        assert(selectedParameterIndex);
        return *selectedParameterIndex;
    };

    // Returns true if all parameters contained in parametersToOptimize are defined
    const auto allDefined = [&](const IntegerParameterVector& params)
    {
        bool result = true;

        for (const size_t parameterIndex : parametersToOptimize)
        {
            if (!params.IsParameterDefined(parameterIndex))
            {
                result = false;
                break;
            }
        }

        return result;
    };

    // Initially, there is exactly 1 parameter vector
    // and all parameter values are undefined in that vector
    assert(parameterCount > 0);

    struct WorkListEntry
    {
        IntegerParameterVector _parameters;

        ObjectiveFunctionBounds _bounds;
    };

    std::list<WorkListEntry> workList;

    // Seed the work list 1 with vector
    // containing fixed parameter values
    {
        WorkListEntry wle = {};

        wle._parameters = IntegerParameterVector(codeBook);

        for (const auto& p : fixedParameterValues)
        {
            assert(!wle._parameters.IsParameterDefined(p.first));

            wle._parameters.SetParameter(p.first, p.second);
        }

        wle._bounds = boundCallback(wle._parameters, false);

        workList.push_back(wle);
    }

    size_t bestObjectiveFunctionValue = std::numeric_limits<size_t>::max();
    IntegerParameterVector bestParameters;

    ThreadPool threadPool;

    while (!workList.empty())
    {
        // if parametersToOptimize.size() == 1, then ignore the maximum work list size
        // as it wil be impossible to reduce the work list size by removing vertices
        if (maxWorkListSize && (workList.size() > *maxWorkListSize) && (parametersToOptimize.size() > 1))
        {
            // Optimization could not find optimal value the specified work list size
            return false;
        }

        // Compute the lowest lower and upper bounds
        size_t lowestLowerBound = std::numeric_limits<size_t>::max();
        size_t lowestUpperBound = std::numeric_limits<size_t>::max();

        for (const WorkListEntry& wle : workList)
        {
            lowestLowerBound = std::min(lowestLowerBound, wle._bounds._lowerBound);
            lowestUpperBound = std::min(lowestUpperBound, wle._bounds._upperBound);
        }

        // If the lowest possible objective function value
        // in the region of the search space covered by "bounds" is
        // greater than the highest possible objective function value
        // in other part of the search space, then skip
        // searching the space covered by "bounds"
        const auto shouldFilter = [lowestUpperBound,
                                   bestObjectiveFunctionValue](const ObjectiveFunctionBounds& bounds) -> bool
        { return (bounds._lowerBound > lowestUpperBound) || (bounds._lowerBound >= bestObjectiveFunctionValue); };

        std::vector<WorkListEntry> elementsToRefine;
        std::list<WorkListEntry> newWorkList;

        for (const WorkListEntry& wle : workList)
        {
            const ObjectiveFunctionBounds& bounds = wle._bounds;

            if (shouldFilter(bounds))
            {
                // Don't bother with this portion of the search space
                continue;
            }

            if (allDefined(wle._parameters))
            {
                if (bounds._lowerBound < bestObjectiveFunctionValue)
                {
                    // Found a new best solution
                    bestObjectiveFunctionValue = bounds._lowerBound;

                    bestParameters = wle._parameters;
                }
            }
            else
            {
                if ((bounds._lowerBound == lowestLowerBound) || (bounds._upperBound == lowestUpperBound))
                {
                    // Refining this work list entry could affect
                    // the value of lowestLowerBound or lowestUpperBound
                    // during the next iteration, which could result in stopping the search
                    // or filtering more elements, so refine it.
                    elementsToRefine.push_back(wle);
                }
                else
                {
                    newWorkList.push_back(wle);
                }
            }
        }

        // process each element in elementsToRefine concurrently
        const auto refineCallback = [&](std::list<WorkListEntry>& resultList, const size_t elementIndex)
        {
            assert(elementIndex < elementsToRefine.size());

            const WorkListEntry& baseWle = elementsToRefine[elementIndex];

            // Define all possible values of one additional parameter
            const size_t newParameterIndex = selectParameterToDefine(baseWle._parameters);
            assert(newParameterIndex < parameterCount);

            const size_t newParameterRange = parameterRanges[newParameterIndex];

            for (size_t newParameterValue = 0; newParameterValue < newParameterRange; newParameterValue++)
            {
                IntegerParameterVector newParams = baseWle._parameters;

                assert(!newParams.IsParameterDefined(newParameterIndex));
                newParams.SetParameter(newParameterIndex, newParameterValue);

                const ObjectiveFunctionBounds bounds = boundCallback(newParams, false);

                assert(bounds._lowerBound <= bounds._upperBound);

                // Bounds after refinement should not be looser than before
                // Note that _upperBound does not need to always decrease
                // as _upperBound is an upper bound on the best solution in the space
                assert(bounds._lowerBound >= baseWle._bounds._lowerBound);
                assert(bounds._upperBound >= baseWle._bounds._lowerBound);

                // Do not filter here based on lowestUpperBound
                // because lowestUpperBound was based on the coarse decomposition of the search space before refinement
                WorkListEntry wle = {};

                wle._parameters = newParams;
                wle._bounds = bounds;

                resultList.push_back(wle);
            }
        };

        threadPool.MapToList<WorkListEntry>(newWorkList, elementsToRefine.size(), refineCallback);

        std::swap(workList, newWorkList);
    }

    assert(bestObjectiveFunctionValue != std::numeric_limits<size_t>::max());

    // All parameters in parametersToOptimize should have been defined
    for (const size_t paramIndex : parametersToOptimize)
    {
        assert(bestParameters.IsParameterDefined(paramIndex));
    }

    // All parameter values that match keys in parametersToOptimize should have pre-defined values
    for (const auto& p : fixedParameterValues)
    {
        assert(bestParameters.GetParameter(p.first) == p.second);
    }

    // Call the callback one last time
    boundCallback(bestParameters, true);

    return true;
}

// Returns a graph that contains vertices where predicate(vertex) = true
UndirectedGraphPtr Subgraph(const UndirectedGraph& srcGraph, const std::function<bool(size_t)>& predicate)
{
    UndirectedGraphPtr newGraphPtr = std::make_shared<UndirectedGraph>();
    UndirectedGraph& newGraph = *newGraphPtr;

    boost::property_map<UndirectedGraph, boost::vertex_color_t>::const_type srcGraphProperties =
        boost::get(boost::vertex_color_t(), srcGraph);

    boost::property_map<UndirectedGraph, boost::vertex_color_t>::type newGraphProperties =
        boost::get(boost::vertex_color_t(), newGraph);

    // Maps vertices in srcGraph to vertices in newGraph
    std::map<size_t, size_t> srcToNewVertex;

    // Transfer vertices
    UndirectedGraph::vertex_iterator currVertex, endVertex;

    for (boost::tie(currVertex, endVertex) = vertices(srcGraph); currVertex != endVertex; ++currVertex)
    {
        const size_t vertexIdInSrcGraph = *currVertex;

        if (predicate(vertexIdInSrcGraph))
        {
            const size_t vertexIdInNewGraph = boost::add_vertex(newGraph);

            SafeInsert(srcToNewVertex, vertexIdInSrcGraph, vertexIdInNewGraph);

            const size_t parameterIndex = boost::get(srcGraphProperties, vertexIdInSrcGraph);

            boost::put(newGraphProperties, vertexIdInNewGraph, parameterIndex);
        }
    }

    assert(!srcToNewVertex.empty());

    // Transfer edges
    UndirectedGraph::edge_iterator currEdge, endEdge;
    for (boost::tie(currEdge, endEdge) = edges(srcGraph); currEdge != endEdge; ++currEdge)
    {
        const size_t srcVertex = source(*currEdge, srcGraph);
        const size_t targetVertex = target(*currEdge, srcGraph);

        if (predicate(srcVertex) && predicate(targetVertex))
        {
            const size_t srcInInNewGraph = SafeLookup(srcToNewVertex, srcVertex);
            const size_t targetInInNewGraph = SafeLookup(srcToNewVertex, targetVertex);

            assert(srcInInNewGraph != targetInInNewGraph);

            boost::add_edge(srcInInNewGraph, targetInInNewGraph, newGraph);
        }
    }

    return newGraphPtr;
}

// Inserts 1 graph into multiple connected components
void DecomposeConnectedComponents(std::list<UndirectedGraphPtr>& outputList, const UndirectedGraph& srcGraph,
                                  const std::vector<size_t>& componentVector, const size_t connectedComponentCount)
{
    assert(connectedComponentCount > 1);

    boost::property_map<UndirectedGraph, boost::vertex_color_t>::const_type srcGraphProperties =
        boost::get(boost::vertex_color_t(), srcGraph);

    for (size_t componentIndex = 0; componentIndex < connectedComponentCount; componentIndex++)
    {
        const auto predicate = [&](const size_t vertexId)
        {
            assert(vertexId < componentVector.size());

            const size_t thisVertexComponentIndex = componentVector[vertexId];

            return (thisVertexComponentIndex == componentIndex);
        };

        outputList.push_back(Subgraph(srcGraph, predicate));
    }
}

size_t SelectVertexToRemove(const UndirectedGraph& srcGraph)
{
    // Check to see if the graph has articulation points
    // These are points that cause the graph to form more than 1 connected component
    // if the articulation point is removed
    std::vector<size_t> candidateVertices;
    boost::articulation_points(srcGraph, std::back_inserter(candidateVertices));

    if (candidateVertices.empty())
    {
        // No articulation point
        // Just search over all vertices
        candidateVertices.reserve(boost::num_vertices(srcGraph));

        UndirectedGraph::vertex_iterator currVertex, endVertex;

        for (boost::tie(currVertex, endVertex) = vertices(srcGraph); currVertex != endVertex; ++currVertex)
        {
            candidateVertices.push_back(*currVertex);
        }
    }

    assert(!candidateVertices.empty());

    // Choose a vertex of max degree
    boost::optional<size_t> maxDegreeVertex;
    size_t maxDegree = 0;

    for (const size_t vertex : candidateVertices)
    {
        const size_t degree = boost::degree(vertex, srcGraph);

        if (degree >= maxDegree)
        {
            maxDegreeVertex = vertex;
            maxDegree = degree;
        }
    }

    assert(maxDegreeVertex);
    return *maxDegreeVertex;
}

// Returns a graph that is srcGraph with 1 vertex removed
void RemoveVertex(std::list<UndirectedGraphPtr>& outputList, const UndirectedGraph& srcGraph,
                  const size_t vertexToRemove)
{
    // Generate a graph that contains all but vertexToRemove
    {
        const auto predicate = [&](const size_t vertexId) { return vertexId != vertexToRemove; };

        outputList.push_back(Subgraph(srcGraph, predicate));
    }

    // Generate a graph that contains only vertexToRemove
    {
        const auto predicate = [&](const size_t vertexId) { return vertexId == vertexToRemove; };

        outputList.push_back(Subgraph(srcGraph, predicate));
    }
}

std::set<size_t> GetParameterSet(const UndirectedGraph& srcGraph)
{
    std::set<size_t> result;

    boost::property_map<UndirectedGraph, boost::vertex_color_t>::const_type srcGraphProperties =
        boost::get(boost::vertex_color_t(), srcGraph);

    UndirectedGraph::vertex_iterator currVertex, endVertex;

    for (boost::tie(currVertex, endVertex) = vertices(srcGraph); currVertex != endVertex; ++currVertex)
    {
        const size_t vertexId = *currVertex;

        const size_t parameterIndex = boost::get(srcGraphProperties, vertexId);

        SafeInsert(result, parameterIndex);
    }

    return result;
}

// The decomposition that the callback search and the grouped search share:
// which sets of parameters are searched jointly, in which order, and what happens when a search
// exceeds the work list size.
// solve(parametersToOptimize) returns false if the work list size was exceeded
// isSolved(parameterIndex) returns true if a search has selected a value for the parameter
template <typename SolveFn, typename IsSolvedFn>
void SparseDecomposition(const std::vector<size_t>& parameterRanges, const ParameterInteractionGraph& interactions,
                         const SolveFn& solve, const IsSolvedFn& isSolved)
{
    const size_t parameterCount = parameterRanges.size();

    // Each entry in the work list is a graph
    // representing a set of parameters to optimize (and their interactions)
    std::list<UndirectedGraphPtr> workList;

    // Convert input interactions into a graph
    // This graph represents the full search space
    {
        UndirectedGraphPtr fullGraphPtr = std::make_shared<UndirectedGraph>();
        UndirectedGraph& fullGraph = *fullGraphPtr;

        auto fullGraphProperties = boost::get(boost::vertex_color_t(), fullGraph);

        for (size_t i = 0; i < parameterCount; i++)
        {
            boost::add_vertex(fullGraph);

            // vertex i is associated with parameter i
            boost::put(fullGraphProperties, i, i);
        }

        std::set<std::pair<size_t, size_t>> edges;

        for (const auto& p : interactions)
        {
            for (const size_t otherVertex : p.second)
            {
                if (otherVertex == p.first)
                {
                    continue;
                }

                // edges are always inserted with the lowest vertex specified first
                const size_t v1 = std::min(p.first, otherVertex);
                const size_t v2 = std::max(p.first, otherVertex);

                assert(v1 != v2);
                assert(v1 < v2);

                // Don't insert the same edge twice
                const auto insertResult = edges.insert(std::pair<size_t, size_t>(v1, v2));
                if (insertResult.second)
                {
                    boost::add_edge(v1, v2, fullGraph);
                }
            }
        }

        workList.push_back(fullGraphPtr);
    }

    // If log(parameter space size) of a sub-graph is larger than this
    // then do not attempt to optimize the sub-graph, immediately decompose it
    size_t maxSearchSpaceSize = std::numeric_limits<size_t>::max();

    while (!workList.empty())
    {
        // Choose 1 graph from the work list
        UndirectedGraphPtr srcGraphPtr = workList.front();
        workList.pop_front();

        const UndirectedGraph& srcGraph = *srcGraphPtr;

        // See if the graph can be decomposed into subgraphs that
        // covers the same search space
        {
            std::vector<size_t> componentVector(boost::num_vertices(srcGraph));
            const size_t connectedComponentCount = boost::connected_components(srcGraph, componentVector.data());

            if (connectedComponentCount > 1)
            {
                // Replace the graph with 1 graph per connected component
                DecomposeConnectedComponents(workList, srcGraph, componentVector, connectedComponentCount);

                // Loop again
                continue;
            }
        }

        const std::set<size_t> parametersToOptimize = GetParameterSet(srcGraph);

        // Compute log(search space size)

        size_t logSearchSpaceSize = 0;

        for (const size_t parameterIndex : parametersToOptimize)
        {
            logSearchSpaceSize += parameterRanges[parameterIndex];
        }

        bool optimizeResult = false;

        // The second term is used to ensure that a small-enough sub-graph eventually will make it
        // to the optimization step
        if ((logSearchSpaceSize < maxSearchSpaceSize) || (1 == parametersToOptimize.size()))
        {
            optimizeResult = solve(parametersToOptimize);

            if (!optimizeResult)
            {
                // Search space was too large to find a result
                // lower the upper-limit on search space size
                maxSearchSpaceSize = logSearchSpaceSize;
            }
        }

        if (optimizeResult)
        {
            // Found optimal values for this portion of the search space
            for (const size_t paramIndex : parametersToOptimize)
            {
                assert(isSolved(paramIndex));
            }
        }
        else
        {
            // Work list size was exceeded
            // Decompose this graph into multiple smaller graphs
            // This will rule out some portions of the search space

            // Select 1 vertex to remove from the search (the associated parameter will be optimized in isolation)
            const size_t vertexToRemove = SelectVertexToRemove(srcGraph);

            // Lookup the associated parameter index
            boost::property_map<UndirectedGraph, boost::vertex_color_t>::const_type srcGraphProperties =
                boost::get(boost::vertex_color_t(), srcGraph);

            const size_t parameterToRemove = boost::get(srcGraphProperties, vertexToRemove);

            // Decompose into 2 graphs
            // 1 graph only contains parameterToRemove, the other graph contains all remaining parameters
            RemoveVertex(workList, srcGraph, vertexToRemove);
        }
    }
}

void IntegerBranchAndBoundSparseObserved(const std::vector<size_t>& parameterRanges,
                                         const ParameterInteractionGraph& interactions, const size_t maxWorkListSize,
                                         const BoundObjectiveFunction& boundCallback,
                                         const SearchObserver* const observer)
{
    const size_t parameterCount = parameterRanges.size();

    if (0 == parameterCount)
    {
        // Nothing to optimize
        const IntegerParameterVector emptyVec;

        boundCallback(emptyVec, true);

        return;
    }

    // If (paramIndex, paramValue) exists in this amp
    // then paramValue is the optimal value for parameters[paramIndex]
    std::map<size_t, size_t> optimalValues;

    const auto boundCallbackWrapper = [&](const IntegerParameterVector& paramVector,
                                          const bool isOptimalPoint) -> ObjectiveFunctionBounds
    {
        if (isOptimalPoint)
        {
            for (size_t i = 0; i < paramVector.GetParameterCount(); i++)
            {
                if (paramVector.IsParameterDefined(i))
                {
                    const size_t parameterValue = paramVector.GetParameter(i);

                    SafeInsertIdempotent(optimalValues, i, parameterValue);
                }
            }
        }

        // always pass false for 2nd parameter
        // final call to callback happens later
        return boundCallback(paramVector, false);
    };

    const auto solve = [&](const std::set<size_t>& parametersToOptimize)
    {
        const bool optimizeResult = IntegerBranchAndBoundImpl(parameterRanges, boundCallbackWrapper,
                                                              parametersToOptimize, maxWorkListSize, optimalValues);

        if (observer)
        {
            (*observer)(parametersToOptimize, optimizeResult);
        }

        return optimizeResult;
    };

    const auto isSolved = [&](const size_t paramIndex) { return optimalValues.end() != optimalValues.find(paramIndex); };

    SparseDecomposition(parameterRanges, interactions, solve, isSolved);

    // Notify caller of final solution
    const CompressedIntegerVector::CodeBook codeBook = CompressedIntegerVector::CreateCodeBook(parameterRanges);

    IntegerParameterVector finalVector(codeBook);

    for (size_t i = 0; i < parameterRanges.size(); i++)
    {
        const size_t value = SafeLookup(optimalValues, i);

        finalVector.SetParameter(i, value);
    }

    const ObjectiveFunctionBounds finalBounds = boundCallback(finalVector, true);
}

void IntegerBranchAndBoundSparse(const std::vector<size_t>& parameterRanges,
                                 const ParameterInteractionGraph& interactions, const size_t maxWorkListSize,
                                 const BoundObjectiveFunction& boundCallback)
{
    IntegerBranchAndBoundSparseObserved(parameterRanges, interactions, maxWorkListSize, boundCallback, nullptr);
}

size_t GroupedObjective::GroupCost(const size_t group, const size_t weight) const
{
    return (AlignNonPow2(weight, _weightAlignment) * _groupScales[group]) + _groupFixedCost;
}

ObjectiveFunctionBounds GroupedObjective::Evaluate(const IntegerParameterVector& parameters) const
{
    assert(parameters.GetParameterCount() == _parameters.size());

    ObjectiveFunctionBounds result = {};

    // Maps group to the sum of the weights of its members
    std::map<uint32_t, size_t> groupWeights;

    for (size_t i = 0; i < _parameters.size(); i++)
    {
        const Parameter& parameter = _parameters[i];

        if (parameters.IsParameterDefined(i))
        {
            const size_t value = parameters.GetParameter(i);

            assert(value < parameter._range);

            const size_t cost = _valueCosts[parameter._firstValue + value];

            result._lowerBound += cost;
            result._upperBound += cost;

            const uint32_t group = _valueGroups[parameter._firstValue + value];

            if (group != c_noGroup)
            {
                groupWeights[group] += parameter._weight;
            }
        }
        else
        {
            result._lowerBound += parameter._undefinedBounds._lowerBound;
            result._upperBound += parameter._undefinedBounds._upperBound;
        }
    }

    for (const auto& p : groupWeights)
    {
        const size_t groupCost = GroupCost(p.first, p.second);

        result._lowerBound += groupCost;
        result._upperBound += groupCost;
    }

    return result;
}

// The grouped search replaces the callback search only where it can be shown to take the same decisions.
// This function checks the premises of that argument (docs/backend-notes/branch-and-bound.md):
//
// 1. No sum that either search computes can wrap around, so the bounds are the natural numbers they stand for,
//    and std::numeric_limits<size_t>::max() is not a bound of any vector.
// 2. A parameter's undefined lower bound is no greater than its undefined upper bound,
//    so the lower bound of a vector is never greater than its upper bound.
// 3. Defining a parameter never lowers the lower bound.
//
// (2) and (3) are what the callback search asserts for each vector it creates. Given them, the vectors
// that the callback search would bound after the point where it is known to exceed the work list size
// have no effect, and are not bounded here.
bool GroupedObjective::IsSearchable() const
{
    const size_t maxValue = std::numeric_limits<size_t>::max();

    if (0 == _weightAlignment)
    {
        return false;
    }

    if ((_parameters.size() >= c_noGroup) || (_groupScales.size() >= c_noGroup))
    {
        return false;
    }

    bool overflow = false;

    const auto add = [&](const size_t a, const size_t b)
    {
        size_t result = 0;

        if (__builtin_add_overflow(a, b, &result))
        {
            overflow = true;
        }

        return result;
    };

    const auto multiply = [&](const size_t a, const size_t b)
    {
        size_t result = 0;

        if (__builtin_mul_overflow(a, b, &result))
        {
            overflow = true;
        }

        return result;
    };

    // No less than the bounds of any vector
    size_t total = 0;

    size_t totalWeight = 0;

    for (const Parameter& parameter : _parameters)
    {
        if ((0 == parameter._range) || (parameter._range > c_noGroup))
        {
            return false;
        }

        if ((parameter._firstValue > _valueCosts.size()) ||
            (parameter._range > (_valueCosts.size() - parameter._firstValue)) ||
            (_valueGroups.size() != _valueCosts.size()))
        {
            return false;
        }

        if (parameter._undefinedBounds._lowerBound > parameter._undefinedBounds._upperBound)
        {
            return false;
        }

        size_t maxContribution = parameter._undefinedBounds._upperBound;

        for (size_t value = 0; value < parameter._range; value++)
        {
            maxContribution = std::max(maxContribution, _valueCosts[parameter._firstValue + value]);
        }

        total = add(total, maxContribution);

        totalWeight = add(totalWeight, parameter._weight);
    }

    // AlignNonPow2(totalWeight, _weightAlignment)
    const size_t alignedTotalWeight =
        multiply(add(totalWeight, _weightAlignment - 1) / _weightAlignment, _weightAlignment);

    for (const size_t groupScale : _groupScales)
    {
        total = add(total, add(multiply(alignedTotalWeight, groupScale), _groupFixedCost));
    }

    if (overflow || (total == maxValue))
    {
        return false;
    }

    // A group never grows by less than this much weight when a parameter of weight w joins it:
    // AlignNonPow2(x + w) - AlignNonPow2(x) >= w - (_weightAlignment - 1)
    const size_t freeWeight = _weightAlignment - 1;

    for (const Parameter& parameter : _parameters)
    {
        for (size_t value = 0; value < parameter._range; value++)
        {
            size_t leastContribution = _valueCosts[parameter._firstValue + value];

            const uint32_t group = _valueGroups[parameter._firstValue + value];

            if (group != c_noGroup)
            {
                if (group >= _groupScales.size())
                {
                    return false;
                }

                if (parameter._weight > freeWeight)
                {
                    // Cannot wrap around: no greater than "total"
                    leastContribution += (parameter._weight - freeWeight) * _groupScales[group];
                }
            }

            if (leastContribution < parameter._undefinedBounds._lowerBound)
            {
                return false;
            }
        }
    }

    return true;
}

namespace
{
// Storage that is not initialized when allocated, and keeps its contents when it grows
template <typename T> class GrowBuffer
{
  public:
    GrowBuffer() : _capacity(0) {}

    T* Data() { return _data.get(); }

    // Ensure that "count" elements fit, preserving the first "used" elements
    void Reserve(const size_t count, const size_t used)
    {
        if (count > _capacity)
        {
            const size_t newCapacity = std::max<size_t>(std::max(count, _capacity * 2), 64);

            std::unique_ptr<T[]> newData(new T[newCapacity]);

            if (used > 0)
            {
                memcpy(newData.get(), _data.get(), used * sizeof(T));
            }

            _data = std::move(newData);
            _capacity = newCapacity;
        }
    }

  private:
    std::unique_ptr<T[]> _data;
    size_t _capacity;
};

// A parameter being searched, in the order in which the search defines parameters
struct SearchPosition
{
    size_t _range;
    size_t _weight;
    ObjectiveFunctionBounds _undefinedBounds;
    const size_t* _costs;
    const uint32_t* _groups;
};

// The members of a group among the defined parameters of a vector
struct GroupState
{
    size_t _weight;
    size_t _count;
};

// A vector on the work list that is about to be refined
struct RefineItem
{
    ObjectiveFunctionBounds _bounds;

    // Index of the first value in the refine values
    size_t _valueOffset;

    // Number of defined positions
    uint32_t _depth;
};

// Called with the values of the defined positions of a vector and the bounds computed for it
using VerifyBounds = std::function<void(const size_t*, const size_t, const ObjectiveFunctionBounds&)>;

// Memory of a search, kept from one search to the next
template <typename Value> struct GroupedSearchStorage
{
    // The work list.
    // Element i is a vector with the first _depths[i] positions defined, their values are consecutive in _values.
    // The lower bound of a vector that has left the work list is std::numeric_limits<size_t>::max()
    GrowBuffer<ObjectiveFunctionBounds> _bounds;
    GrowBuffer<uint32_t> _depths;
    GrowBuffer<Value> _values;

    std::vector<RefineItem> _refine;
    GrowBuffer<Value> _refineValues;
};

// IntegerBranchAndBoundImpl for a GroupedObjective.
//
// The callback search always defines the undefined parameter of smallest range (the lowest index among equals),
// so every vector on the work list has a prefix of "positions" defined, and is stored as those values.
// A vector with all positions defined ("leaf") stays on the work list of the callback search
// for exactly one iteration, where it can only become the best vector, so leaves are not stored:
// their number, their lowest bounds and the first leaf with the lowest lower bound are all that the next iteration
// uses.
//
// groups holds the weights and member counts due to parameters that earlier searches have fixed, and is restored
// before returning. rootBounds are the bounds of the vector with only those parameters defined.
//
// Returns false if maxWorkListSize is exceeded
template <typename Value>
bool GroupedSearch(const GroupedObjective& objective, const std::vector<SearchPosition>& positions,
                   std::vector<GroupState>& groups, const ObjectiveFunctionBounds& rootBounds,
                   const size_t maxWorkListSize, GroupedSearchStorage<Value>& storage, std::vector<size_t>& bestValues,
                   const VerifyBounds* const verify)
{
    const size_t maxValue = std::numeric_limits<size_t>::max();

    const size_t positionCount = positions.size();

    assert(positionCount > 0);

    // Number of vectors stored (on the work list or not)
    size_t entryCount = 0;

    // Number of values stored for them
    size_t valueCount = 0;

    // Number of stored vectors that are on the work list
    size_t liveCount = 0;

    // Lowest bounds among them
    size_t liveLowestLowerBound = maxValue;
    size_t liveLowestUpperBound = maxValue;

    // The leaves on the work list
    size_t leafCount = 0;
    size_t leafLowestLowerBound = maxValue;
    size_t leafLowestUpperBound = maxValue;

    // The first leaf with the lowest lower bound: an element of storage._refine and the value of the last position
    size_t leafBestRefineIndex = 0;
    size_t leafBestValue = 0;

    std::vector<size_t> verifyValues(verify ? positionCount : 0);

    // Seed the work list with the vector that only has fixed parameters defined
    {
        storage._bounds.Reserve(1, 0);
        storage._depths.Reserve(1, 0);

        storage._bounds.Data()[0] = rootBounds;
        storage._depths.Data()[0] = 0;

        entryCount = 1;
        liveCount = 1;

        liveLowestLowerBound = rootBounds._lowerBound;
        liveLowestUpperBound = rootBounds._upperBound;

        if (verify)
        {
            (*verify)(verifyValues.data(), 0, rootBounds);
        }
    }

    size_t bestObjectiveFunctionValue = maxValue;
    std::vector<Value> bestPrefix(positionCount);

    while ((liveCount + leafCount) != 0)
    {
        // if positionCount == 1, then ignore the maximum work list size
        // as it wil be impossible to reduce the work list size by removing vertices
        if (((liveCount + leafCount) > maxWorkListSize) && (positionCount > 1))
        {
            return false;
        }

        const size_t lowestLowerBound = std::min(liveLowestLowerBound, leafLowestLowerBound);
        const size_t lowestUpperBound = std::min(liveLowestUpperBound, leafLowestUpperBound);

        // A vector is filtered if its lower bound is greater than lowestUpperBound
        // or not less than the best objective function value found before this iteration
        const size_t bestAtStart = bestObjectiveFunctionValue;

        // Of the leaves that are not filtered, the first with the lowest lower bound is the new best vector.
        // If the leaf with the lowest lower bound is filtered, then all are.
        if ((leafCount != 0) && (leafLowestLowerBound <= lowestUpperBound) && (leafLowestLowerBound < bestAtStart))
        {
            bestObjectiveFunctionValue = leafLowestLowerBound;

            const RefineItem& item = storage._refine[leafBestRefineIndex];

            assert((item._depth + 1) == positionCount);

            const Value* const itemValues = storage._refineValues.Data() + item._valueOffset;

            for (size_t i = 0; i < item._depth; i++)
            {
                bestPrefix[i] = itemValues[i];
            }

            bestPrefix[item._depth] = static_cast<Value>(leafBestValue);
        }

        leafCount = 0;
        leafLowestLowerBound = maxValue;
        leafLowestUpperBound = maxValue;

        // Filter the work list, and move the vectors to refine out of it
        storage._refine.clear();

        size_t refineValueCount = 0;

        size_t keptLowestLowerBound = maxValue;
        size_t keptLowestUpperBound = maxValue;

        // The vectors that refinement will add
        size_t childEntryCount = 0;
        size_t childValueCount = 0;
        size_t childLeafCount = 0;

        {
            ObjectiveFunctionBounds* const allBounds = storage._bounds.Data();
            const uint32_t* const allDepths = storage._depths.Data();

            size_t valueOffset = 0;

            for (size_t i = 0; i < entryCount; i++)
            {
                const ObjectiveFunctionBounds bounds = allBounds[i];
                const size_t depth = allDepths[i];

                const size_t thisValueOffset = valueOffset;
                valueOffset += depth;

                if (bounds._lowerBound == maxValue)
                {
                    // Not on the work list
                    continue;
                }

                if ((bounds._lowerBound > lowestUpperBound) || (bounds._lowerBound >= bestAtStart))
                {
                    // Don't bother with this portion of the search space
                    allBounds[i]._lowerBound = maxValue;
                    liveCount--;
                }
                else if ((bounds._lowerBound == lowestLowerBound) || (bounds._upperBound == lowestUpperBound))
                {
                    // Refining this vector could affect
                    // the value of lowestLowerBound or lowestUpperBound
                    // during the next iteration, which could result in stopping the search
                    // or filtering more elements, so refine it.
                    assert(depth < positionCount);

                    storage._refineValues.Reserve(refineValueCount + depth, refineValueCount);

                    const Value* const srcValues = storage._values.Data() + thisValueOffset;
                    Value* const dstValues = storage._refineValues.Data() + refineValueCount;

                    for (size_t j = 0; j < depth; j++)
                    {
                        dstValues[j] = srcValues[j];
                    }

                    RefineItem item = {};

                    item._bounds = bounds;
                    item._valueOffset = refineValueCount;
                    item._depth = static_cast<uint32_t>(depth);

                    storage._refine.push_back(item);

                    refineValueCount += depth;

                    const size_t range = positions[depth]._range;

                    if ((depth + 1) == positionCount)
                    {
                        childLeafCount += range;
                    }
                    else
                    {
                        childEntryCount += range;
                        childValueCount += range * (depth + 1);
                    }

                    allBounds[i]._lowerBound = maxValue;
                    liveCount--;
                }
                else
                {
                    keptLowestLowerBound = std::min(keptLowestLowerBound, bounds._lowerBound);
                    keptLowestUpperBound = std::min(keptLowestUpperBound, bounds._upperBound);
                }
            }

            assert(valueOffset == valueCount);
        }

        // The callback search creates the new vectors and then finds that there are too many of them.
        // Creating them has no other effect, so stop here.
        if (((liveCount + childEntryCount + childLeafCount) > maxWorkListSize) && (positionCount > 1))
        {
            return false;
        }

        // Drop the vectors that have left the work list once they outnumber the rest
        if ((entryCount - liveCount) > ((liveCount / 2) + 1024))
        {
            ObjectiveFunctionBounds* const allBounds = storage._bounds.Data();
            uint32_t* const allDepths = storage._depths.Data();
            Value* const allValues = storage._values.Data();

            size_t newEntryCount = 0;
            size_t newValueCount = 0;

            size_t valueOffset = 0;

            for (size_t i = 0; i < entryCount; i++)
            {
                const size_t depth = allDepths[i];

                if (allBounds[i]._lowerBound != maxValue)
                {
                    allBounds[newEntryCount] = allBounds[i];
                    allDepths[newEntryCount] = allDepths[i];

                    for (size_t j = 0; j < depth; j++)
                    {
                        allValues[newValueCount + j] = allValues[valueOffset + j];
                    }

                    newEntryCount++;
                    newValueCount += depth;
                }

                valueOffset += depth;
            }

            assert(newEntryCount == liveCount);

            entryCount = newEntryCount;
            valueCount = newValueCount;
        }

        // Refine: define all possible values of one additional position
        storage._bounds.Reserve(entryCount + childEntryCount, entryCount);
        storage._depths.Reserve(entryCount + childEntryCount, entryCount);
        storage._values.Reserve(valueCount + childValueCount, valueCount);

        ObjectiveFunctionBounds* outBounds = storage._bounds.Data() + entryCount;
        uint32_t* outDepths = storage._depths.Data() + entryCount;
        Value* outValues = storage._values.Data() + valueCount;

        size_t childLowestLowerBound = maxValue;
        size_t childLowestUpperBound = maxValue;

        for (size_t refineIndex = 0; refineIndex < storage._refine.size(); refineIndex++)
        {
            const RefineItem& item = storage._refine[refineIndex];

            const size_t depth = item._depth;

            const Value* const itemValues = storage._refineValues.Data() + item._valueOffset;

            // Add the groups of the defined positions
            for (size_t j = 0; j < depth; j++)
            {
                const uint32_t group = positions[j]._groups[itemValues[j]];

                if (group != GroupedObjective::c_noGroup)
                {
                    GroupState& groupState = groups[group];

                    groupState._weight += positions[j]._weight;
                    groupState._count++;
                }
            }

            const SearchPosition& position = positions[depth];

            // The bounds without the contribution of the position that becomes defined
            const size_t restLowerBound = item._bounds._lowerBound - position._undefinedBounds._lowerBound;
            const size_t restUpperBound = item._bounds._upperBound - position._undefinedBounds._upperBound;

            const bool isLeaf = ((depth + 1) == positionCount);

            for (size_t value = 0; value < position._range; value++)
            {
                size_t cost = position._costs[value];

                const uint32_t group = position._groups[value];

                if (group != GroupedObjective::c_noGroup)
                {
                    // The group gains a member
                    const GroupState& groupState = groups[group];

                    cost += objective.GroupCost(group, groupState._weight + position._weight);

                    if (groupState._count != 0)
                    {
                        cost -= objective.GroupCost(group, groupState._weight);
                    }
                }

                ObjectiveFunctionBounds bounds = {};

                bounds._lowerBound = restLowerBound + cost;
                bounds._upperBound = restUpperBound + cost;

                // What the callback search asserts.  Cannot fail (GroupedObjective::IsSearchable)
                assert(bounds._lowerBound <= bounds._upperBound);
                assert(bounds._lowerBound >= item._bounds._lowerBound);

                if (verify)
                {
                    for (size_t j = 0; j < depth; j++)
                    {
                        verifyValues[j] = itemValues[j];
                    }

                    verifyValues[depth] = value;

                    (*verify)(verifyValues.data(), depth + 1, bounds);
                }

                if (isLeaf)
                {
                    if (bounds._lowerBound < leafLowestLowerBound)
                    {
                        leafLowestLowerBound = bounds._lowerBound;

                        leafBestRefineIndex = refineIndex;
                        leafBestValue = value;
                    }

                    leafLowestUpperBound = std::min(leafLowestUpperBound, bounds._upperBound);
                }
                else
                {
                    childLowestLowerBound = std::min(childLowestLowerBound, bounds._lowerBound);
                    childLowestUpperBound = std::min(childLowestUpperBound, bounds._upperBound);

                    *outBounds++ = bounds;
                    *outDepths++ = static_cast<uint32_t>(depth + 1);

                    for (size_t j = 0; j < depth; j++)
                    {
                        outValues[j] = itemValues[j];
                    }

                    outValues[depth] = static_cast<Value>(value);
                    outValues += (depth + 1);
                }
            }

            // Remove the groups of the defined positions
            for (size_t j = 0; j < depth; j++)
            {
                const uint32_t group = positions[j]._groups[itemValues[j]];

                if (group != GroupedObjective::c_noGroup)
                {
                    GroupState& groupState = groups[group];

                    groupState._weight -= positions[j]._weight;
                    groupState._count--;
                }
            }
        }

        assert(outBounds == (storage._bounds.Data() + entryCount + childEntryCount));
        assert(outValues == (storage._values.Data() + valueCount + childValueCount));

        entryCount += childEntryCount;
        valueCount += childValueCount;
        liveCount += childEntryCount;

        liveLowestLowerBound = std::min(keptLowestLowerBound, childLowestLowerBound);
        liveLowestUpperBound = std::min(keptLowestUpperBound, childLowestUpperBound);

        leafCount = childLeafCount;
    }

    assert(bestObjectiveFunctionValue != maxValue);

    bestValues.assign(bestPrefix.begin(), bestPrefix.end());

    return true;
}
} // namespace

bool IntegerBranchAndBoundSparseGrouped(const GroupedObjective& objective,
                                        const ParameterInteractionGraph& interactions, const size_t maxWorkListSize,
                                        std::vector<size_t>& optimalValues,
                                        const BoundObjectiveFunction* const verifyCallback,
                                        const SearchObserver* const observer)
{
    if (!objective.IsSearchable())
    {
        return false;
    }

    const size_t parameterCount = objective._parameters.size();

    optimalValues.assign(parameterCount, 0);

    if (0 == parameterCount)
    {
        return true;
    }

    std::vector<size_t> parameterRanges(parameterCount);

    // The bounds of the vector that has only the parameters with optimal values defined
    ObjectiveFunctionBounds rootBounds = {};

    for (size_t i = 0; i < parameterCount; i++)
    {
        const GroupedObjective::Parameter& parameter = objective._parameters[i];

        parameterRanges[i] = parameter._range;

        rootBounds._lowerBound += parameter._undefinedBounds._lowerBound;
        rootBounds._upperBound += parameter._undefinedBounds._upperBound;
    }

    // The groups of that vector
    std::vector<GroupState> groups(objective._groupScales.size());

    // True for the parameters that have an optimal value
    std::vector<bool> solved(parameterCount, false);

    GroupedSearchStorage<uint8_t> storage8;
    GroupedSearchStorage<uint16_t> storage16;
    GroupedSearchStorage<uint32_t> storage32;

    // Parameters to optimize, in the order in which the search defines them
    std::vector<size_t> order;
    std::vector<SearchPosition> positions;
    std::vector<size_t> bestValues;

    // Only to verify the tables against a callback
    const CompressedIntegerVector::CodeBook codeBook =
        verifyCallback ? CompressedIntegerVector::CreateCodeBook(parameterRanges) : CompressedIntegerVector::CodeBook();

    const VerifyBounds verify =
        [&](const size_t* const values, const size_t depth, const ObjectiveFunctionBounds& bounds)
    {
        IntegerParameterVector parameters(codeBook);

        for (size_t i = 0; i < parameterCount; i++)
        {
            if (solved[i])
            {
                parameters.SetParameter(i, optimalValues[i]);
            }
        }

        for (size_t j = 0; j < depth; j++)
        {
            parameters.SetParameter(order[j], values[j]);
        }

        const ObjectiveFunctionBounds expected = (*verifyCallback)(parameters, false);

        if ((expected._lowerBound != bounds._lowerBound) || (expected._upperBound != bounds._upperBound))
        {
            std::ostringstream str;
            str << "Grouped branch and bound: bounds " << bounds << " do not match callback bounds " << expected
                << " for parameters: " << parameters;

            throw std::runtime_error(str.str());
        }
    };

    const auto solve = [&](const std::set<size_t>& parametersToOptimize)
    {
        // The callback search defines the undefined parameter with minimal range first, lowest index among equals
        order.assign(parametersToOptimize.begin(), parametersToOptimize.end());

        std::stable_sort(order.begin(), order.end(), [&](const size_t lhs, const size_t rhs)
                         { return parameterRanges[lhs] < parameterRanges[rhs]; });

        positions.clear();

        size_t maxRange = 0;

        for (const size_t parameterIndex : order)
        {
            const GroupedObjective::Parameter& parameter = objective._parameters[parameterIndex];

            assert(!solved[parameterIndex]);

            SearchPosition position = {};

            position._range = parameter._range;
            position._weight = parameter._weight;
            position._undefinedBounds = parameter._undefinedBounds;
            position._costs = objective._valueCosts.data() + parameter._firstValue;
            position._groups = objective._valueGroups.data() + parameter._firstValue;

            positions.push_back(position);

            maxRange = std::max(maxRange, parameter._range);
        }

        const VerifyBounds* const verifyPtr = verifyCallback ? &verify : nullptr;

        bool optimizeResult = false;

        // Values are stored in the smallest type that holds them
        if (maxRange <= 0x100)
        {
            optimizeResult = GroupedSearch<uint8_t>(objective, positions, groups, rootBounds, maxWorkListSize,
                                                    storage8, bestValues, verifyPtr);
        }
        else if (maxRange <= 0x10000)
        {
            optimizeResult = GroupedSearch<uint16_t>(objective, positions, groups, rootBounds, maxWorkListSize,
                                                     storage16, bestValues, verifyPtr);
        }
        else
        {
            optimizeResult = GroupedSearch<uint32_t>(objective, positions, groups, rootBounds, maxWorkListSize,
                                                     storage32, bestValues, verifyPtr);
        }

        if (optimizeResult)
        {
            // The best values are fixed in the searches that follow
            for (size_t j = 0; j < order.size(); j++)
            {
                const size_t parameterIndex = order[j];
                const size_t value = bestValues[j];

                const GroupedObjective::Parameter& parameter = objective._parameters[parameterIndex];

                assert(value < parameter._range);

                const size_t cost = objective._valueCosts[parameter._firstValue + value];

                rootBounds._lowerBound += (cost - parameter._undefinedBounds._lowerBound);
                rootBounds._upperBound += (cost - parameter._undefinedBounds._upperBound);

                const uint32_t group = objective._valueGroups[parameter._firstValue + value];

                if (group != GroupedObjective::c_noGroup)
                {
                    GroupState& groupState = groups[group];

                    const size_t costBefore =
                        (groupState._count != 0) ? objective.GroupCost(group, groupState._weight) : 0;

                    groupState._weight += parameter._weight;
                    groupState._count++;

                    const size_t costAfter = objective.GroupCost(group, groupState._weight);

                    rootBounds._lowerBound += (costAfter - costBefore);
                    rootBounds._upperBound += (costAfter - costBefore);
                }

                optimalValues[parameterIndex] = value;
                solved[parameterIndex] = true;
            }
        }

        if (observer)
        {
            (*observer)(parametersToOptimize, optimizeResult);
        }

        return optimizeResult;
    };

    const auto isSolved = [&](const size_t paramIndex) { return static_cast<bool>(solved[paramIndex]); };

    SparseDecomposition(parameterRanges, interactions, solve, isSolved);

    for (size_t i = 0; i < parameterCount; i++)
    {
        // What SafeLookup reports in the callback search
        if (!solved[i])
        {
            throw RuntimeErrorWithTrace("Failed to lookup value in a map");
        }
    }

    return true;
}

void IntegerBranchAndBound(const std::vector<size_t>& parameterRanges, const BoundObjectiveFunction& boundCallback)
{
    const size_t parameterCount = parameterRanges.size();

    if (0 == parameterCount)
    {
        // Nothing to optimize
        const IntegerParameterVector emptyVec;

        boundCallback(emptyVec, true);

        return;
    }

    // Optimize all parameters
    std::set<size_t> parametersToOptimize;

    for (size_t i = 0; i < parameterCount; i++)
    {
        parametersToOptimize.insert(i);
    }

    // No values are fixed
    std::map<size_t, size_t> fixedParameterValues;

    // No max worklist size
    boost::optional<size_t> maxWorkListSize;

    const bool searchResult = IntegerBranchAndBoundImpl(parameterRanges, boundCallback, parametersToOptimize,
                                                        maxWorkListSize, fixedParameterValues);
    assert(searchResult);
}
