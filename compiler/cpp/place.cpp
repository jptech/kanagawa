// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

#include "pch.h"

// a - b
Placement::Vec2 Placement::Vec2::Add(const Placement::Vec2& a, const Placement::Vec2& b)
{
    return Placement::Vec2(a._x + b._x, a._y + b._y);
}

// a - b
Placement::Vec2 Placement::Vec2::Diff(const Placement::Vec2& a, const Placement::Vec2& b)
{
    return Placement::Vec2(a._x - b._x, a._y - b._y);
}

float Placement::Vec2::Length(const Placement::Vec2& a)
{
    const float diffSquared = (a._x * a._x) + (a._y * a._y);

    return sqrtf(diffSquared);
}

Placement::Vec2 Placement::Vec2::Scale(const Placement::Vec2& a, const float f)
{
    return Placement::Vec2(a._x * f, a._y * f);
}

Placement::Placement() : _nodeCount(0) {}

Placement::Node Placement::AddNode(const std::string& name)
{
    assert(_nodeName.size() == _nodeCount);

    const Node result = _nodeCount;

    ++_nodeCount;

    _nodeName.push_back(name);

    return result;
}

void Placement::AddEdge(const Node node1, const Node node2)
{
    assert(node1 < _nodeCount);
    assert(node2 < _nodeCount);

    const Edge edge = {node1, node2};

    _edges.push_back(edge);
}

size_t Placement::GetEdgeIndex(const Node node1, const Node node2)
{
    assert(node1 != node2);
    assert(node1 < _nodeCount);
    assert(node2 < _nodeCount);

    return node1 * _nodeCount + node2;
}

Placement::Vec2 Placement::GetNodePosition(const Node node)
{
    assert(node < _nodeCount);

    const Vec2 pos = {_x[node], _y[node]};

    return pos;
}

float ClampFloat(const float x, const float low, const float high)
{
    return std::max<float>(std::min<float>(x, high), low);
}

float InvCubeForce(const float coeff, const float val)
{
    const float result = coeff / (val * val * val);

    return result;
}

bool InvalidPosition(const float x) { return (x <= 0.0f) || (x >= 1.0f) || std::isnan(x); }

// clamps: x * bound
// to [0, bound-1]
int32_t FloatToIntClamped(const float x, const float bound)
{
    const float clamped = std::min<float>(std::max<float>(x * bound, 0.0f), bound - 1.0f);

    const int32_t result = static_cast<int32_t>(clamped);

    assert(result >= 0);
    assert(result < static_cast<int32_t>(bound));

    return result;
}

// The x64 build does not rely on the compiler to vectorize the pairwise loop: MSVC does not, and a compiler that is
// allowed to use FMA instructions would change the results. (GCC can fuse intrinsics too: CMakeLists.txt forbids it.)
#if defined(_M_X64) || defined(__x86_64__)
#define KG_PLACEMENT_SSE2 1
#include <emmintrin.h>

struct PushForces
{
    __m128 _x;
    __m128 _y;
};

// Four of the pairwise push terms: Vec2::Diff, Vec2::Length, -InvCubeForce and Vec2::Scale, operation for operation.
// Each of these instructions rounds as its scalar form does, so each lane is the float the scalar code computes.
static inline PushForces ComputePushForces(const __m128 xi, const __m128 yi, const __m128 xj, const __m128 yj,
                                           const __m128 pushStrength)
{
    const __m128 diffX = _mm_sub_ps(xj, xi);
    const __m128 diffY = _mm_sub_ps(yj, yi);

    const __m128 length = _mm_sqrt_ps(_mm_add_ps(_mm_mul_ps(diffX, diffX), _mm_mul_ps(diffY, diffY)));

    const __m128 cube = _mm_mul_ps(_mm_mul_ps(length, length), length);

    const __m128 strength = _mm_xor_ps(_mm_div_ps(pushStrength, cube), _mm_set1_ps(-0.0f));

    return {_mm_mul_ps(diffX, strength), _mm_mul_ps(diffY, strength)};
}

// a - b[0] - b[1] - b[2] - b[3], in that order
static inline __m128 SubtractInOrder(const __m128 a, const __m128 (&b)[4])
{
    return _mm_sub_ps(_mm_sub_ps(_mm_sub_ps(_mm_sub_ps(a, b[0]), b[1]), b[2]), b[3]);
}

// Adds row[r][0], row[r][1], row[r][2], row[r][3] to lane r of a, in that order
static inline __m128 AddRowsInOrder(const __m128 a, __m128 (&row)[4])
{
    _MM_TRANSPOSE4_PS(row[0], row[1], row[2], row[3]);

    return _mm_add_ps(_mm_add_ps(_mm_add_ps(_mm_add_ps(a, row[0]), row[1]), row[2]), row[3]);
}

// The pairwise loop of Placement::Run, four rows at a time. The comment there says what order each element of deltaX
// and deltaY must receive its terms in; it is the same here.
static void AddPushForces(const size_t nodeCount, const float* __restrict const xs, const float* __restrict const ys,
                          float* __restrict const deltaX, float* __restrict const deltaY, const float pushStrengthIn)
{
    const size_t c_rows = 4;

    const __m128 pushStrength = _mm_set1_ps(pushStrengthIn);

    for (size_t begin = 0; begin < nodeCount; begin += c_rows)
    {
        const size_t rowCount = std::min<size_t>(c_rows, nodeCount - begin);

        float rowX[c_rows] = {};
        float rowY[c_rows] = {};

        std::copy(xs + begin, xs + begin + rowCount, rowX);
        std::copy(ys + begin, ys + begin + rowCount, rowY);

        const __m128 rowsX = _mm_loadu_ps(rowX);
        const __m128 rowsY = _mm_loadu_ps(rowY);

        // The pairs within these rows. Only the elements after the diagonal are used.
        float forceX[c_rows][c_rows];
        float forceY[c_rows][c_rows];

        for (size_t r = 0; r < rowCount; r++)
        {
            const PushForces forces =
                ComputePushForces(_mm_set1_ps(rowX[r]), _mm_set1_ps(rowY[r]), rowsX, rowsY, pushStrength);

            _mm_storeu_ps(forceX[r], forces._x);
            _mm_storeu_ps(forceY[r], forces._y);

            for (size_t c = r + 1; c < rowCount; c++)
            {
                deltaX[begin + c] -= forceX[r][c];
                deltaY[begin + c] -= forceY[r][c];
            }
        }

        for (size_t r = 0; r < rowCount; r++)
        {
            for (size_t c = r + 1; c < rowCount; c++)
            {
                deltaX[begin + r] += forceX[r][c];
                deltaY[begin + r] += forceY[r][c];
            }
        }

        if (rowCount < c_rows)
        {
            break;
        }

        // The pairs of these rows with every later node
        __m128 sumX = _mm_loadu_ps(deltaX + begin);
        __m128 sumY = _mm_loadu_ps(deltaY + begin);

        size_t j = begin + c_rows;

        for (; j + 4 <= nodeCount; j += 4)
        {
            const __m128 xj = _mm_loadu_ps(xs + j);
            const __m128 yj = _mm_loadu_ps(ys + j);

            __m128 termsX[c_rows];
            __m128 termsY[c_rows];

            for (size_t r = 0; r < c_rows; r++)
            {
                const PushForces forces =
                    ComputePushForces(_mm_set1_ps(rowX[r]), _mm_set1_ps(rowY[r]), xj, yj, pushStrength);

                termsX[r] = forces._x;
                termsY[r] = forces._y;
            }

            _mm_storeu_ps(deltaX + j, SubtractInOrder(_mm_loadu_ps(deltaX + j), termsX));
            _mm_storeu_ps(deltaY + j, SubtractInOrder(_mm_loadu_ps(deltaY + j), termsY));

            sumX = AddRowsInOrder(sumX, termsX);
            sumY = AddRowsInOrder(sumY, termsY);
        }

        for (; j < nodeCount; j++)
        {
            const PushForces forces =
                ComputePushForces(rowsX, rowsY, _mm_set1_ps(xs[j]), _mm_set1_ps(ys[j]), pushStrength);

            float columnX[c_rows];
            float columnY[c_rows];

            _mm_storeu_ps(columnX, forces._x);
            _mm_storeu_ps(columnY, forces._y);

            for (size_t r = 0; r < c_rows; r++)
            {
                deltaX[j] -= columnX[r];
                deltaY[j] -= columnY[r];
            }

            sumX = _mm_add_ps(sumX, forces._x);
            sumY = _mm_add_ps(sumY, forces._y);
        }

        _mm_storeu_ps(deltaX + begin, sumX);
        _mm_storeu_ps(deltaY + begin, sumY);
    }
}
#else
// Rows of the pairwise force loop whose sums run side by side (Placement::Run)
static const size_t c_placementRowBlock = 8;
#endif

size_t Placement::Run(const Parameters& parameters)
{
    const auto startTime = std::chrono::high_resolution_clock::now();

    size_t numResets = 0;

    const size_t windowWidth = 1600;
    const size_t windowHeight = 1600;

    const float windowWidthF = static_cast<float>(windowWidth);
    const float windowHeightF = static_cast<float>(windowHeight);

    // Create a window to animate the process
    std::shared_ptr<Window> window;
    if (parameters._display)
    {
        window = Window::Create(windowWidth, windowHeight);
    }

    _x.resize(_nodeCount);
    _y.resize(_nodeCount);

    // Randomly initialize node positions
    std::mt19937 rng(static_cast<uint32_t>(parameters._seed));

    std::uniform_real_distribution<float> distribution(0.2f, 0.8f);

    for (size_t i = 0; i < _nodeCount; i++)
    {
        _x[i] = distribution(rng);
        _y[i] = distribution(rng);
    }

    // The amount to change each position on each iteration
    std::vector<float> deltaX(_nodeCount, 0.0f);
    std::vector<float> deltaY(_nodeCount, 0.0f);

#ifndef KG_PLACEMENT_SSE2
    // A block of rows of the pairwise push terms (see "For each pair of nodes")
    std::vector<float> scaledX(c_placementRowBlock * _nodeCount, 0.0f);
    std::vector<float> scaledY(c_placementRowBlock * _nodeCount, 0.0f);
#endif

    for (size_t iterationIndex = 0; iterationIndex < parameters._numIterations; iterationIndex++)
    {
        // Set deltas to zero
        for (size_t i = 0; i < _nodeCount; i++)
        {
            deltaX[i] = 0.0f;
            deltaY[i] = 0.0f;
        }

        // For each edge
        for (const Edge& edge : _edges)
        {
            const size_t i = edge._node1;

            const size_t j = edge._node2;

            const Vec2 posI = GetNodePosition(i);

            const Vec2 posJ = GetNodePosition(j);

            const Vec2 jMinusI = Vec2::Diff(posJ, posI);

            // Pull nodes together - linear force
            // The length of jMinusI is not present here, which makes the force strength linear with distance
            const Vec2 scaled = Vec2::Scale(jMinusI, parameters._pullStrength);

            deltaX[i] += scaled._x;
            deltaY[i] += scaled._y;

            deltaX[j] -= scaled._x;
            deltaY[j] -= scaled._y;
        }

        // For each pair of nodes
        //
        // kgrust: the same floating-point operations on the same values, in the same order per accumulator,
        // rearranged so that most of the work vectorizes. Upstream's loop was, for i ascending and each j > i:
        //   deltaX[i] += scaled(i, j); deltaX[j] -= scaled(i, j)
        // so deltaX[k] receives, in this order: the edge terms, then -scaled(i, k) for i = 0 .. k-1, then
        // +scaled(k, j) for j = k+1 .. n-1. Here rows are taken c_placementRowBlock at a time. First, row by row,
        // each term is computed and subtracted from deltaX[j] (j > i: each element once per row, rows in order),
        // and kept. Then each row of the block adds its kept terms to deltaX[i], j ascending. Row i's additions
        // only need the subtractions of rows before i, all of which are done by then, and no later row of the block
        // subtracts from deltaX[i] (they touch j > i' > i only), so every accumulator sees upstream's sequence.
        // The rows' additions are independent chains, run side by side (float addition is not associative, so each
        // chain stays serial). Each term comes from the same source expressions (Vec2::Diff, Vec2::Length,
        // InvCubeForce, Vec2::Scale), so the compiler contracts Length into the same fused multiply-add.
#ifdef KG_PLACEMENT_SSE2
        AddPushForces(_nodeCount, _x.data(), _y.data(), deltaX.data(), deltaY.data(), parameters._pushStrength);
#else
        {
            const size_t n = _nodeCount;
            const float* __restrict const xs = _x.data();
            const float* __restrict const ys = _y.data();
            float* __restrict const dxs = deltaX.data();
            float* __restrict const dys = deltaY.data();
            const float pushStrength = parameters._pushStrength;

            for (size_t blockBegin = 0; blockBegin < n; blockBegin += c_placementRowBlock)
            {
                const size_t blockRows = std::min<size_t>(c_placementRowBlock, n - blockBegin);

                for (size_t r = 0; r < blockRows; r++)
                {
                    const size_t i = blockBegin + r;

                    float* __restrict const sxs = scaledX.data() + r * n;
                    float* __restrict const sys = scaledY.data() + r * n;

                    const Vec2 posI(xs[i], ys[i]);

                    for (size_t j = (i + 1); j < n; j++)
                    {
                        const Vec2 posJ(xs[j], ys[j]);

                        const Vec2 jMinusI = Vec2::Diff(posJ, posI);

                        const float jMinusILength = Vec2::Length(jMinusI);

                        // Push nodes apart - inv quadratic force
                        // And extra jMinusILength term is added to counteract the fact that
                        // Thee scale of jMinusI already has the length factored in
                        const float strength = -InvCubeForce(pushStrength, jMinusILength);

                        const Vec2 scaled = Vec2::Scale(jMinusI, strength);

                        sxs[j] = scaled._x;
                        sys[j] = scaled._y;

                        dxs[j] -= scaled._x;
                        dys[j] -= scaled._y;
                    }
                }

                float sumX[c_placementRowBlock];
                float sumY[c_placementRowBlock];

                for (size_t r = 0; r < blockRows; r++)
                {
                    sumX[r] = dxs[blockBegin + r];
                    sumY[r] = dys[blockBegin + r];
                }

                // The triangle: row r's terms start at j = blockBegin + r + 1
                const size_t fullFrom = std::min<size_t>(blockBegin + blockRows, n);

                for (size_t j = blockBegin + 1; j < fullFrom; j++)
                {
                    for (size_t r = 0; r < blockRows; r++)
                    {
                        if (j > blockBegin + r)
                        {
                            sumX[r] += scaledX[r * n + j];
                            sumY[r] += scaledY[r * n + j];
                        }
                    }
                }

                if (blockRows == c_placementRowBlock)
                {
                    const float* __restrict const sxs = scaledX.data();
                    const float* __restrict const sys = scaledY.data();

                    for (size_t j = fullFrom; j < n; j++)
                    {
                        for (size_t r = 0; r < c_placementRowBlock; r++)
                        {
                            sumX[r] += sxs[r * n + j];
                            sumY[r] += sys[r * n + j];
                        }
                    }
                }
                else
                {
                    for (size_t j = fullFrom; j < n; j++)
                    {
                        for (size_t r = 0; r < blockRows; r++)
                        {
                            sumX[r] += scaledX[r * n + j];
                            sumY[r] += scaledY[r * n + j];
                        }
                    }
                }

                for (size_t r = 0; r < blockRows; r++)
                {
                    dxs[blockBegin + r] = sumX[r];
                    dys[blockBegin + r] = sumY[r];
                }
            }
        }
#endif

        // Push nodes away from walls - inv cubic force
        for (size_t i = 0; i < _nodeCount; i++)
        {
            {
                const float x = _x[i];
                const float invX = 1.0f - x;

                deltaX[i] += InvCubeForce(parameters._wallStrength, x);
                deltaX[i] -= InvCubeForce(parameters._wallStrength, invX);
            }

            {
                const float y = _y[i];
                const float invY = 1.0f - y;

                deltaY[i] += InvCubeForce(parameters._wallStrength, y);
                deltaY[i] -= InvCubeForce(parameters._wallStrength, invY);
            }
        }

        // Find the longest gradient vector
        float longestGradient = 0.0f;

        for (size_t i = 0; i < _nodeCount; i++)
        {
            const Vec2 gradient(deltaX[i], deltaY[i]);

            const float length = Vec2::Length(gradient);

            longestGradient = std::max<float>(longestGradient, length);
        }

        if (longestGradient > parameters._updateRate)
        {
            const float scale = parameters._updateRate / longestGradient;

            for (size_t i = 0; i < _nodeCount; i++)
            {
                // Scale gradients so that no update vector is longer than parameters._updateRate
                const Vec2 gradient(deltaX[i], deltaY[i]);

                const Vec2 scaledGradient = Vec2::Scale(gradient, scale);

                deltaX[i] = scaledGradient._x;
                deltaY[i] = scaledGradient._y;
            }
        }

        // Update positions
        for (size_t i = 0; i < _nodeCount; i++)
        {
            _x[i] = _x[i] + deltaX[i];
            _y[i] = _y[i] + deltaY[i];

            // Regenerate positions on out-of-bounds or NAN
            if (InvalidPosition(_x[i]) || InvalidPosition(_y[i]))
            {
                _x[i] = distribution(rng);
                _y[i] = distribution(rng);

                numResets++;
            }
        }

        if (parameters._display)
        {
            // Update window
            window->BeginFrame();

            const size_t rectSize = 10;

            const size_t halfRectSize = rectSize / 2;

            // Clear the background
            window->FillRectangle(0, 0, windowWidth, windowHeight, 0xffffffff);

            // Color each node
            for (size_t i = 0; i < _nodeCount; i++)
            {
                const Vec2 posI = GetNodePosition(i);

                const size_t x = static_cast<size_t>(posI._x * windowWidthF);
                const size_t y = static_cast<size_t>(posI._y * windowHeightF);

                window->FillRectangle(x, y, rectSize, rectSize, 0xffff0000, _nodeName[i].c_str());
            }

            // Color each edge
            for (const Edge& edge : _edges)
            {
                const Vec2 pos1 = GetNodePosition(edge._node1);
                const Vec2 pos2 = GetNodePosition(edge._node2);

                window->DrawLine(static_cast<size_t>(pos1._x * windowWidthF) + halfRectSize,
                                 static_cast<size_t>(pos1._y * windowHeightF) + halfRectSize,
                                 static_cast<size_t>(pos2._x * windowWidthF) + halfRectSize,
                                 static_cast<size_t>(pos2._y * windowHeightF) + halfRectSize, 0xff000000);
            }

            window->EndFrame();
        }
    }

    const auto endTime = std::chrono::high_resolution_clock::now();

    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime).count();

    return numResets;
}
