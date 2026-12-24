# Branch and bound in `LocalDataPropagation`

*Running log of the work on `backend/cpp/branch_and_bound.*`,
`local_data_propagation.*` and `thread_pool.*` (branch `be/bnb`). Appended
as the work went; failures and dead ends are kept. Every number carries its
date and the command that produced it. The machine was shared with other
agents throughout, so wall-clock times are noisy: CPU time, the backend's
own per-pass timers and the search's own counters are the numbers to trust.*

Shell setup assumed by every command below:

    export KG_LLVM_BUILD=<primary>/target/backend
    export KG_AB_SHARED=<primary>/target/backend-ab
    REF=<primary>/target/backend-ref
    NEW=$PWD/target/backend-fork/dist/bin

## 1. What the pass does (read 2026-12-21)

`LocalDataPropagation` (lower.cpp, per basic block, only at `--optimize` ≥ 2,
not for `[[no_backpressure]]` functions, not on devices with LUT shift
registers, not with stallable pipelines) finds registers that are carried
unchanged across three or more pipeline stages (`GetDataPropagations`) and
decides, per *propagation* (a stage range and the registers that span it),
between pipeline registers and a fixed-delay FIFO (`OptimizePropagations`).
Propagations whose candidate FIFOs coincide (same anchor stage and depth)
can share one FIFO, which is what makes this a joint optimisation.

The optimisation is a generic integer branch and bound
(`IntegerBranchAndBoundSparse`):

- One *parameter* per propagation; value 0 is "all registers", every other
  value is one (anchor stage, FIFO depth) pair. Ranges of 10–100 values are
  normal.
- A *bound callback* maps a partially defined parameter vector to
  `[lower, upper]` bounds on the cost.
- `IntegerBranchAndBoundSparse` splits the parameters into connected
  components of the "could share a FIFO" graph and runs
  `IntegerBranchAndBoundImpl` per component, feeding the values already
  chosen into the next search as fixed parameters.
- `IntegerBranchAndBoundImpl` is a breadth-style search over a work list.
  Each iteration: return **false** if the list is longer than
  `MaximumWorkListSize` (2^20 at `-O2`) and more than one parameter is being
  optimised; compute the lowest lower and lowest upper bound on the list;
  drop every vector whose lower bound exceeds the lowest upper bound or is
  not below the best complete vector so far; a complete vector may become
  the best; an incomplete vector whose lower bound is the lowest lower bound
  or whose upper bound is the lowest upper bound is *refined* (one more
  parameter defined, one child per value); the rest are carried over.
- When a search returns false the driver removes one vertex from the graph
  (an articulation point of maximal degree if there is one, else any vertex
  of maximal degree, last among equals), optimises that parameter alone
  later, and tries the remaining graph again. **This is where the cap
  changes the generated hardware**: a removed parameter is no longer
  optimised jointly.

### What decides the output, and what does not

Everything below was read off the code and is relied on by the rewrite.

- **The order of the work list is the order of creation.** The new list is
  "carried-over vectors in their old order, then the children of the refined
  vectors in refinement order, values ascending". `ThreadPool::MapToList`
  splits the refined vectors into contiguous chunks and concatenates the
  per-chunk lists in chunk order, so the result does not depend on the
  number of threads or on timing. There is no shared incumbent inside an
  iteration (`shouldFilter` captures the best value *by value* before the
  loop). **The reference search is deterministic**; nothing here needed
  `--self-check`.
- The order matters in exactly one place: among complete vectors with the
  same (lowest) lower bound in one iteration, the first one wins (`<`, not
  `<=`). Everything else (which vectors are dropped, refined, carried over;
  the list's length; the lowest bounds) is a property of the *set* of
  vectors.
- **The parameter that a vector defines next is a static property of the
  search**: `selectParameterToDefine` takes the undefined parameter of
  smallest range, lowest index among equals. So every vector on the list has
  a *prefix* of one fixed order defined, and a vector is its depth plus that
  many values.
- A complete vector lives on the list for exactly one iteration (it is
  either dropped or compared with the best, never carried over).
- `logSearchSpaceSize` is a sum of ranges, not of logarithms. It is the
  driver's "do not retry anything at least this large" threshold. Left alone.
- The bound callback is a sum, over parameters, of a term that depends only
  on that parameter's value (or fixed bounds if it is undefined), plus, per
  FIFO that has at least one member, `AlignNonPow2(sum of member widths,
  fifoWidthAlignment) * AlignNonPow2(depth, fifoDepthAlignment) +
  fifoFixedCost`. All of it is `size_t` arithmetic: sums and products modulo
  2^64, so any order of additions gives the same bits.
- Assertions are live in release builds (`ship_assert.h`): they throw an
  "Internal compiler error" unless `--no-release-assert`-style configuration
  turns them off. An assertion that could fire is behaviour that must be
  kept. The search has three per child (`lower <= upper`, `lower >=
  parent.lower`, `upper >= parent.lower`).

## 2. Baseline (2026-12-21)

`target/run1.sh` is a scratch wrapper: `/usr/bin/time -l <kanagawa>
__kg-backend-worker <lib> < <rec>` in a fresh directory.

| Program | wall | user CPU | peak footprint | `LocalDataPropagation` timer |
|---|---:|---:|---:|---:|
| `bench/numeric/float.k` (fork at `eb88072`, before any change here) | 13.7–21.8 s | 58.6–68.5 s | 1.14–1.16 GB | 11.05 s |
| `corpus/test/library/data/hash_table.k` | 230 s | 321 s | 768 MB | — (the run above was instrumented) |
| `corpus/test/library/data/memory/pipelined.k` | 29 s | 54 s | 639 MB | |
| `corpus/test/logic/decompose_sub.k` | 9.2 s | 33.7 s | 378 MB | |

A temporary counter patch on `IntegerBranchAndBoundImpl` (kept as
`target/scratch/stat-instrumentation.patch`, never committed) printed one
line per search. What it showed, per program:

| Program | searches | hit the cap | iterations | vectors created | vectors *carried over* (copied) | largest list |
|---|---:|---:|---:|---:|---:|---:|
| `float.k` | 221 | 29 | — | ~90 M | small | 6.2 M |
| `hash_table.k` | 422 | 93 | 10 606 | ~230 M | **1 549 M** | 4.5 M |
| `memory/pipelined.k` | 133 | 15 | 1 356 | ~72 M | 109 M | 2.0 M |
| `decompose_sub.k` | 66 | 16 | 538 | ~51 M | 24 M | 3.9 M |

Two regimes, and both matter:

1. **`float.k`: few iterations, enormous expansions.** A search that hits
   the cap does so in 7–25 iterations; the last expansion alone creates
   millions of vectors (the list is checked against the cap only at the
   *next* iteration's entry, so a list of 2^20 can grow to 6 M first). The
   time is the bound callback: for each child it walks every parameter,
   re-sums the widths of every register of every propagation through a
   `std::function`, and builds a `std::map` of FIFO widths.
2. **`hash_table.k`: many iterations over a long list.** 186 iterations per
   search with ~250 k vectors carried over each time. `newWorkList.push_back(wle)`
   copies each carried vector (a list node, a `vector<uint64_t>` and a
   `vector<bool>`: three allocations) on the main thread, every iteration.
   1.5 billion copies; the bound callback is a minor cost here.

Also visible in the counters: **after a search hits the cap, the next
search is nearly the same search.** The driver removes one vertex and
retries; when the removed parameter is late in the definition order the
retry repeats the previous search's first iterations vector for vector
(`hash_table.k`: eight consecutive searches of 46, 45, … 39 parameters, each
186 iterations, each ~45 M vector-visits, each hitting the cap).

## 3. The grouped search, first version (2026-12-21)

*Files: `branch_and_bound.{h,cpp}` (`GroupedObjective`,
`IntegerBranchAndBoundSparseGrouped`, `SparseDecomposition`),
`local_data_propagation.cpp` (the tables, the switch).*

### The idea

Upstream's search is generic: it knows nothing about the objective and asks
a callback for every vector. The objective of `OptimizePropagations` has a
fixed shape (section 1), so it is handed to the search as **tables**
(`GroupedObjective`): per parameter the bounds while undefined and a weight
(the summed register width); per (parameter, value) a cost and an optional
group (the FIFO); per group a scale (the aligned depth). With that:

1. **A child is bounded from its parent in O(1).** Defining parameter *p* as
   *v* changes the bounds by `cost[p][v] - undefined[p]`, plus, if *v* is a
   FIFO, `GroupCost(g, W + w) - (group had members ? GroupCost(g, W) : 0)`
   where `W` is the group's weight in the parent. Unsigned arithmetic is a
   ring, so the child's bounds are bit-for-bit what the callback computes by
   summing everything again. The parent's group weights are set up once per
   refined vector (O(depth)), not once per child.
2. **A vector is its depth and that many values** (the static definition
   order of section 1), in flat arrays: 16 bytes of bounds, 4 of depth, one
   byte per defined position when ranges fit a byte (`uint16_t`/`uint32_t`
   instantiations exist for larger ranges). No list nodes, no per-vector
   allocations; carried-over vectors are not copied at all (a vector that
   leaves the list is marked dead in place; the arrays are compacted when
   the dead outnumber half the living).
3. **Leaves are not stored.** A complete vector only ever competes for
   "best" in the iteration after its creation. Per iteration the search
   keeps their count (the list's length includes them), their lowest lower
   and upper bounds (both enter the next iteration's lowest bounds) and the
   first leaf with the lowest lower bound. *Why that is the same winner*: of
   the leaves the next iteration does not filter, upstream keeps the first
   one whose lower bound is strictly below the running best; the final
   winner is the first leaf attaining the minimum lower bound among the
   unfiltered ones, and if the leaf with the minimum is filtered then all
   are.
4. **The cap is detected before the expansion, not after.** The next list's
   length (carried + Σ ranges of the refined vectors) is known before any
   child is bounded. Upstream creates all the children and returns false at
   the next iteration's entry; creating them has no other effect (the
   callback is pure when `isOptimalPoint` is false, and see "assertions"
   below), so the grouped search returns false without creating them. In
   `float.k` this alone removes three quarters of all vectors (90 M → 22 M).
5. No thread pool. Upstream constructs a `ThreadPool` (one thread per core)
   inside *every* `IntegerBranchAndBoundImpl`, i.e. once per connected
   component of every basic block: `cache.k` spent 0.21 s of
   `LocalDataPropagation` on programs whose searches are trivial.

The driver (`IntegerBranchAndBoundSparse`: graph, connected components,
articulation points, vertex removal, the `maxSearchSpaceSize` rule) is
upstream's code, moved verbatim into a template (`SparseDecomposition`)
that both searches instantiate. Its decisions depend only on which searches
return false.

### Why it is exact — and the cases where it steps aside

The grouped search is used only when `GroupedObjective::IsSearchable()`
holds; otherwise `OptimizePropagations` runs upstream's code, unchanged.
`IsSearchable` checks, numerically, the premises of the argument:

- **No sum can wrap.** With checked arithmetic it computes an upper bound
  on any bound of any vector (Σ over parameters of the largest contribution
  + Σ over groups of the cost at the total weight) and requires it to fit
  below `SIZE_MAX`. So bounds are the natural numbers they stand for, and
  `SIZE_MAX` is free to mark dead vectors.
- **`undefined.lower <= undefined.upper` per parameter**, hence `lower <=
  upper` for every vector (upstream's first per-child assertion).
- **Defining a parameter never lowers the lower bound** (upstream's second
  assertion; the third follows from the first two): for every value,
  `cost + max(0, weight - (alignment - 1)) * scale >= undefined.lower`,
  using `AlignNonPow2(x + w) - AlignNonPow2(x) >= w - (alignment - 1)`.
- The alignment is not zero (upstream would divide by zero), ranges and
  group counts fit 32 bits.

Given these, upstream's three assertions cannot fire for any vector, so
skipping the vectors of the final expansion (point 4) skips nothing
observable; and the search always finds a best vector (the vector holding
the lowest upper bound is never filtered while no best exists), so
upstream's closing assertions cannot fire either. For the real cost model
the premises always hold (for `fifoBitsPerRegister >= 0`, any alignment
≥ 1): the algebra is in the comment on `IsSearchable`. They are checked at
run time anyway so that nothing rests on that algebra, and a device
configuration with a zero alignment, or widths large enough to overflow,
takes upstream's path and behaves as upstream does.

### The switch and the checks

`KG_BACKEND_BNB` (read once, in `local_data_propagation.cpp`; the harness
keys its cache on `KG_BACKEND_*`):

| value | effect |
|---|---|
| unset | the grouped search |
| `reference` | upstream's callback search (escape hatch, and the "before" of an A/B in one library) |
| `check` | both; throws if the sequence of searches (parameter set, hit the cap or not), the work list size or lowest bounds of any iteration (since the fourth commit, section 5), or the selected values differ |
| `verify` | `check`, plus every bound the grouped search computes is compared with the callback, and the callback with `GroupedObjective::Evaluate` |

`KG_BACKEND_BNB=verify` on `bench/numeric/float.k` (2026-12-21): exit 40,
outputs identical to the unchecked run, 30 s in `LocalDataPropagation`
(every one of ~22 M bounds recomputed by the callback, plus the reference
search).

### Measured (2026-12-21, machine under load from other agents)

`python3 scripts/backend-ab.py bench --ref <fork at 40efde8> --new <this> --suite bench --runs 3`
(medians of 3 interleaved runs; "base" is the fork before this change):

| Program | `LocalDataPropagation` timer | CPU | wall | peak RSS |
|---|---:|---:|---:|---:|
| `numeric/float.k` | 15.53 → 0.245 s | 70.5 → 8.2 s | 27.7 → 12.3 s | 1892 → 941 MB |
| `data/cache.k` | 0.213 → 0.0014 s | 2.19 → 2.03 s | | |
| `data/array.k` | 0.045 → 0.0016 s | (noise) | | |
| `data/bits.k` | 0.017 → 0.0004 s | 4.65 → 4.65 s | | |

One replay each (`/usr/bin/time -l`), reference → this:

| Program | user CPU |
|---|---:|
| `corpus/test/library/data/hash_table.k` | 321 → 9.8 s |
| `corpus/test/library/data/memory/pipelined.k` | 54 → 4.8 s |
| `corpus/test/logic/decompose_sub.k` | 33.7 → 0.53 s |
| `corpus/test/library/data/memory/bank/schedule.k` | 29 → 14.8 s (**not this pass**: 0.05 s of the 14.8 is `LocalDataPropagation`; see section 6) |

Every suite (`bench`, `corpus`, `logic-DEFAULT/O0/O1/RMWR1/MEM2ARRAY/STALL2`,
`library`, `examples`; 3053 programs, `--jobs 4`), CPU summed by the
harness:

| | CPU | wall (sum) | peak RSS |
|---|---:|---:|---:|
| reference library | 1467.9 s | 1215.7 s | 2690.7 MB |
| fork before this change (`40efde8`) | 1432.0 s | 1360.6 s | 2764.5 MB |
| this change | **469.6 s** | 571.0 s | 1482.9 MB |

Two thirds of all backend CPU over the whole test corpus was this search.

### The gate (2026-12-21)

    python3 scripts/backend-ab.py ab --ref $REF --new <lib> --suite bench --suite corpus \
        --suite logic-DEFAULT --suite logic-O0 --suite logic-O1 --suite logic-RMWR1 \
        --suite logic-MEM2ARRAY --suite logic-STALL2 --suite library --suite examples \
        --jobs 4 --allow-loc-order --variants 12
    → verdicts: 260 both-failed-same, 2756 same, 37 same-modulo-loc-order      (0 DIFFER)

    KG_BACKEND_STABLE_ORDER=1 python3 scripts/backend-ab.py ab \
        --ref <primary>/target/backend-pristine-stable/dist/bin --new <lib> \
        --suite logic-MEM2REG --jobs 4 --allow-loc-order
    → verdicts: 93 same, 3 same-modulo-loc-order                               (0 DIFFER)

## 4. The grouped search, second version: the long-list regime (2026-12-21)

The first version left `hash_table.k` at 9.8 s of CPU, 6.6 s of it in
`LocalDataPropagation`. Timers compiled into a scratch build (the same
places `KG_BNB_STATS` instruments now) split it:

| `hash_table.k`, first version | seconds | count |
|---|---:|---:|
| filter the list (one pass per iteration over every stored vector) | 5.27 | 1 894 M vector visits, 10 513 iterations |
| bound the children | 1.15 | 141 M children + 21 M leaves |
| compact | 0.20 | 727 compactions |

2.8 ns per visit for a loop that loads 20 bytes: the dead vectors scattered
through the arrays make its branches unpredictable. Three changes, all in
`GroupedSearch`:

1. **Filter at birth.** A child is filtered in the iteration after its
   creation iff its lower bound exceeds *that* iteration's lowest upper
   bound or is not below the best value. Both are known as soon as every
   child of the current iteration is bounded (the best value cannot change
   in between: upstream captures it before it looks at the leaves). So
   children are bounded into a scratch array first, the next iteration's
   lowest bounds are taken over all of them (stored or not — a doomed child
   still counts for the lowest bounds and for the list's length), and only
   the survivors are stored. `hash_table.k`: 141 M bounded, 83 M stored;
   `memory/pipelined.k`: 51 M bounded, 9 M stored.
2. **Block summaries.** Per 16 consecutive stored vectors: the lowest lower
   bound, the lowest upper bound and the highest lower bound of the living
   ones. A block is opened only if `highest lower > lowest upper bound`,
   `highest lower >= best`, `lowest lower == lowest lower bound` or `lowest
   upper == lowest upper bound` — i.e. only if one of its vectors is
   filtered or refined; otherwise its summary feeds the "kept" lowest
   bounds directly. `hash_table.k`: 109 M block checks and 66 M vector
   visits in place of 1 894 M vector visits.
3. **Group state by difference, contributions precomputed.** Consecutive
   refined vectors usually share a prefix, so the per-vector group weights
   are updated for the positions that differ instead of being rebuilt. And
   `cost + GroupCost(g, fixed + w) - GroupCost(g, fixed)` is precomputed per
   (position, value) for a search (the fixed parameters do not change
   during one); the two divisions inside `AlignNonPow2` are paid only for a
   child whose FIFO already has a member among the vector's own positions.

Measured with `scripts/build-backend-fork.sh --build-dir target/backend-stats
--cxx-flags -DKG_BNB_STATS` (one run each; the machine was at load average
30+, so the seconds are upper bounds — the first, quieter run of the same
code gave filter 0.46, bound 0.79, store 0.60):

| | `hash_table.k` | `memory/pipelined.k` | `float.k` | `cache.k` |
|---|---:|---:|---:|---:|
| `LocalDataPropagation`, whole pass | 2.58 s | 0.48 s | 0.25 s | 0.002 s |
| … `GetDataPropagations` | 0.002 | 0.001 | 0.065 | 0.001 |
| … the search | 2.58 | 0.48 | 0.18 | 0.001 |
| filter / compact / bound / store | 0.51 / 0.02 / 1.40 / 0.63 | 0.04 / 0.01 / 0.26 / 0.16 | 0.03 / 0.00 / 0.10 / 0.05 | — |
| searches (over the cap) | 422 (93) | 133 (15) | 221 (29) | 125 (0) |
| vectors bounded / stored / leaves | 141 M / 83 M / 21 M | 51 M / 9 M / 8 M | 11 M / 8 M / 11 M | 42 k / 3 k / 4 k |

`hash_table.k` user CPU: 321 s (reference) → 9.8 s (first version) → 6.6 s.

### `KG_BNB_STATS`

A build with `-DKG_BNB_STATS` prints the counters and timers above to
stderr at exit (`KG_BNB_STATS <name> <value>` lines; `branch_and_bound.h`).
Without the macro there is no code. It exists because the sampling profiler
was unusable for most of this work (section 7) and because the *counters*
are exact where every timing on a shared machine is not.

### A regression caught afterwards: the scratch array for the new bounds

The interleaved benchmark of the first against the second version
(`backend-ab.py bench --ref <e133204> --new <a2245e0> --suite corpus --filter
'data/hash_table|memory/pipelined|numeric/float.k|logic/decompose_sub|data/cache.k'
--runs 3`, 2026-12-21) showed the CPU gain and a **memory loss**:

| | CPU, first → second | peak RSS, first → second |
|---|---:|---:|
| `data/hash_table.k` | 12.60 → 7.97 s | 850 → 869 MB |
| `data/memory/pipelined.k` | 6.18 → 5.92 s | 872 → 906 MB |
| `numeric/float.k` | 8.06 → 7.93 s | 912 → 974 MB |
| `logic/decompose_sub.k` | 0.76 → 0.66 s | 143 → 180 MB |

The second version bounded the new vectors into a scratch array
(`_childBounds`, up to 2^20 × 16 bytes, grown by doubling, each outgrown
buffer left to the allocator) before storing the survivors. The fix
(third commit): bound them **in place**, behind the stored vectors' bounds
in the same array — where the first version wrote them — and let the store
phase move the survivors down (the write position is never ahead of the
read position). Peak footprint, `/usr/bin/time -l`, five runs
(`decompose_sub.k`) and three (`float.k`), 2026-12-21:

| | first version | second | in place |
|---|---:|---:|---:|
| `logic/decompose_sub.k` | 133–141 MB | 171–177 MB | 140–149 MB |
| `numeric/float.k` | 776–778 MB | 831–858 MB | 763–782 MB |

CPU unchanged (`decompose_sub.k` 0.56–0.60 → 0.58–0.59 s user). What is
left of these peaks is not this pass: the search's own arrays hold at most
~1.2 M vectors × (20 bytes + depth), a few tens of MB, on programs whose
other passes hold 700 MB. (Upstream: 2^20 list nodes with two heap vectors
each, 1.9 GB peak RSS on `float.k`.)

Lesson kept: the harness's peak RSS column is worth reading even when the
change is "only" about CPU.

## 5. The self test, and what the checks compare (2026-12-21)

The corpus exercises the search with one cost model and one cap (2^20). The
cap path — where the two searches differ most in *how* they work, and where
a wrong answer changes hardware — is taken by 310 of 5671 searches over
every suite. So:

    scripts/backend-bnb-selftest.py <libdir> [--seed N] [--count N]

loads the library with `ctypes` and calls `KgLocalDataPropagationSelfTest`
(`local_data_propagation.cpp`): random propagation sets (1–14 ranges, 1–3
registers each, widths up to 300 bits), random cost models (bits per
register 1–64, width alignment 1–32 including a non-power-of-two, depth
alignment 1–32, fixed cost 0–1000, merge distance 0–6) and **caps from 4 to
65 536**, so that most multi-parameter problems exceed the cap at least
once. One problem in twenty has ranges up to ~1200 values (the `uint16_t`
instantiation), one in 250 up to 200 000 (`uint32_t`); one in fifty has a
register too wide for the overflow certificate, which the grouped search
must decline. The sizes are limited by upstream's search, which creates
(work list size) × (range) vectors in one iteration before it notices.

Each problem is solved three times — upstream's search, the grouped search,
and `verify` mode — and must give the same FIFOs or the same exception.

**What `check` and `verify` compare** (also in the compiler, under
`KG_BACKEND_BNB`): both searches report to a `SearchObserver` — each search
for jointly optimised parameters with its outcome, and **each iteration's
work list size and lowest bounds** (two calls added to upstream's
`IntegerBranchAndBoundImpl`, behind a null pointer by default). The two
traces must be equal, then the selected values; `verify` also recomputes
every bound through the callback. The per-iteration comparison was added
after the mutants below showed that comparing outcomes alone cannot see a
work list that is a few vectors too long.

`OptimizePropagations` reads its configuration from globals; for the test
it became `OptimizePropagationsImpl(…, testSettings)`, which reads the
globals at the same points as before when `testSettings` is null (the order
matters: `MaximumWorkListSize()` can throw, after the assertions of the
precomputation). The exported function follows upstream's own
`InternalTests()` in sitting in the shipped library (it lacks the `API`
macro that `InternalTests` carries for Windows exports — add it when the
fork is built there).

Runs, 2026-12-21:

- First form of the test (outcomes only), 8000 problems from four seeds:
  0 failed; ~53 000 searches, ~8400 over the cap.
- Final form, `--count 1000`: 0 failed, 6411 searches, 979 over the cap,
  20 791 iterations compared, 28 s. The run that went with the gate is
  quoted in the commit.
- Upstream's `InternalTests()` (it has `OptimizePropagations` and
  `IntegerBranchAndBoundSparse` cases), called the same way: returns 0 on
  the reference library and on the fork (7.7 s and 1.9 s).

### Is the test load-bearing? Mutants

`scripts/mutant.sh backend/cpp/branch_and_bound.cpp <old> <new> -- <build
into a scratch directory, then the self test with --count 1000>`; a build
failure was made to read as "survived", so every "caught" below is the
self test's own failure.

| Mutant | First form | Final form |
|---|---|---|
| the last of equal leaves wins (`<` → `<=`) | caught (580 problems) | caught (563) |
| filter at birth drops `lower == lowest upper` | caught (14) | caught (36) |
| leaves left out of the work list size | caught (973) | caught (989) |
| group weights not removed for one position | caught (282) | caught (278) |
| values above 255 kept in a byte | caught (**1**) | caught (6) |
| values above 65 535 kept in 16 bits | **survived** | **survived** |
| definition order reversed | caught (67) | caught (594) |
| `IsSearchable` without the overflow flag | **survived** | not run |
| block opened for `highest > best`, not `>=` | **survived** | not run |
| contribution of a FIFO's second member taken from the table | caught (303) | not run |

The three survivors, honestly:

- *16 bits for wider values*: no generated problem ends with a value above
  65 535 selected or stored, so the threshold `0x10000` and the `uint32_t`
  instantiation are **not proven by the test**. The template is the one the
  `uint8_t` and `uint16_t` searches instantiate; ranges of that size mean a
  propagation across tens of thousands of pipeline stages.
- *The overflow flag*: on the generated problems the certificate is
  conservative — the tables' worst case overflows while no bound in the
  search does — so removing it changes nothing observable. It is kept
  because the argument of section 3 needs it, **not because a test fails
  without it**.
- *`>` for `>=`*: leaves vectors with `lower == best` on the list a little
  longer; the only effect is the work list's size. This is what the
  per-iteration comparison was added for. The second round was stopped (the
  work was being wrapped up) before it reached this mutant, so **whether
  the final form catches it is not known**; two further mutants (the
  leaves' upper bound left out of the lowest upper bound; a dead vector
  entering a block summary) were written and not run either
  (`target/mutants.sh`, scratch).

### The gate of each commit (2026-12-21, the commands of section 3)

| Commit | all suites but MEM2REG, against the reference | `logic-MEM2REG`, stable order |
|---|---|---|
| table-driven search | 2756 same, 37 same-modulo-loc-order, 260 both-failed-same | 93 same, 3 same-modulo-loc-order |
| survivors only, blocks | 2760 / 33 / 260 | 91 / 5 |
| bounds in place | 2756 / 37 / 260 | 91 / 5 |
| self test, per-iteration checks | 2756 / 37 / 260 | 92 / 4 |

No `DIFFER` in any of them. The self test ran on the library that the last
gate graded: 1500 problems from seed 500001, 0 failed, 10 038 searches of
which 1650 exceeded the work list size, 32 510 iterations compared.

## 6. Where the time goes now, and the programs that are not this pass

The brief named four corpus programs "where the search dominates". After
this work (CPU per program from the gate runs of 2026-12-21, fork before →
after; the pass's own time from the `KG_BNB_STATS` build):

| Program | CPU before → after | `LocalDataPropagation` now | What dominates now |
|---|---:|---:|---|
| `test/library/data/hash_table.k` | 338.7 → 7.3 s | 1.9–2.6 s | this pass still (then `Write Output`, 3.7 s) |
| `test/library/data/memory/pipelined.k` | 56.8 → 6.5 s | 0.48 s | other passes |
| `test/logic/decompose_sub.k` | 33.3 → 0.68 s | — | other passes |
| `bench/numeric/float.k` | 70.0 → 7.5 s | 0.25 s | `Write Output`, `ScheduleBasicBlock` |
| `test/library/data/memory/bank/schedule.k` | 30.3 → 20.9 s | **0.05 s** | **`ScheduleBasicBlock`** |

**`bank/schedule.k` is not dominated by this pass** and was not chased.
The third of its time that was the search is gone; what is left is the
scheduler. Per-pass timers of the programs that are now the slowest of all
suites (the corpus recordings carry no `-v`, so the table came from a
scratch build that prints it unconditionally — never committed; wall-clock
seconds on a loaded machine, 2026-12-21):

| Program | middle end | `ScheduleBasicBlock` | next |
|---|---:|---:|---|
| `data/memory/bank/schedule.k` | 28.3 | **15.9** | `BitConstantPropagation` 3.3, `Generate IR` 2.0 |
| `data/string.k` | 12.3 | **12.0** | — |
| `data/vector.k` | 12.4 | **6.9** | `Write Output` 1.7, `BitConstantPropagation` 1.7 |
| `data/array.k` (bench) | 35–45 | 0.6 | **`BitConstantPropagation` 22–39** |

Reported to the lead; none of it is in the files of this branch.

What is left of this pass, on its worst program (`hash_table.k`, stats
build): bounding 162 M vectors 0.8–1.4 s, storing 83 M of them 0.6 s,
filtering 0.5 s, everything else (tables, graph decomposition, the
per-search preparation) under 0.01 s.

Over every suite (the stats build replayed over all 3149 recordings of
`bench`, `corpus`, `library`, `examples` and the seven `logic-*` suites,
four at a time, 2026-12-21, scratch script): **6.23 s of 568.5 s CPU is
`LocalDataPropagation`, 1.10 %**, in 5671 searches of which 310 exceed the
work list size. Before this work it was about two thirds (section 3). The
programs: `hash_table.k` 2.51 s (corpus) and 1.14 s (library),
`memory/pipelined.k` 0.67 and 0.17 s, `float.k` 0.15 s three times,
`decompose_sub` 0.10–0.16 s in each suite, `MEM2REG.test_cases_15` 0.16 s;
nothing else above 0.1 s.

`thread_pool.*` was read and left alone. Its only other user is
`EarlyOptimization` (optimize.cpp), one pool per compilation. Constructing
and joining a pool of 16 threads costs 0.28–0.33 ms on this machine
(scratch program, 200 repetitions, 2026-12-21); upstream's search paid it
once per connected component of every basic block, the grouped search
never does. The callback search (fallback, `KG_BACKEND_BNB=reference`,
`check`) still does.

## 7. What was considered and not done, or tried and dropped

- **Re-using the work of a search that exceeds the work list size.** The
  counters (section 2) show chains of such searches that look alike: the
  driver removes one vertex and searches the rest again. `SelectVertexToRemove`
  depends only on the graph, so the removed parameter is known *before* the
  first search, and the work list at the moment before the first vector
  defines that parameter is a valid work list of the retry. Not done,
  because it is exact for the first retry of a chain only: the driver's
  work list is a queue (`RemoveVertex` appends "the rest", then the removed
  vertex), so from the second retry on a removed parameter has been
  optimised alone in between, and its now fixed value changes the bounds of
  every vector — by a different amount for the lower and the upper bound
  even when it shares no FIFO with anything (`cost - undefined.lower` and
  `cost - undefined.upper`), which changes what the search filters. The
  same holds if any other component was solved in between. *By reading; no
  measurement.* The chains' identical iteration counts (186, 186, …) are a
  property of the problem's structure, not identical work lists.
- **A heap or buckets keyed by the bounds, instead of scanning.** The work
  list must stay in creation order for the tie among equal leaves, so a
  priority structure needs sequence numbers and loses locality. The block
  summaries (section 4) get the same effect — untouched vectors are not
  looked at — while keeping the flat arrays. Not built.
- **A scratch array for the bounds of new vectors** — built (second
  commit), cost 35–70 MB of peak footprint, replaced (third commit).
  Section 4.
- **Bounding new vectors on several threads.** It can be made independent
  of scheduling (each refined vector's children have a fixed offset, each
  thread its own group scratch), but it only buys wall time, on a phase
  that is now ≤ 1.4 s on the worst program and microseconds on almost all;
  starting threads would cost more than most searches take. Not built.
- **Tables for `AlignNonPow2`, or reciprocal multiplication, to avoid the
  two divisions in `GroupCost`.** Only the vectors whose new value joins a
  FIFO that already has a member among the vector's own positions pay
  them now. Not measured separately (no profiler, section 8); not built.
- **Storing a refined vector's prefix once for all its children.** The
  store phase copies `depth` bytes per stored child. A "family" layout
  would remove that and complicate tombstones, compaction and the block
  summaries. Not built; at most ~0.5 s on `hash_table.k`.
- **`DecomposeConnectedComponents` / `Subgraph` copies in the driver.**
  Measured indirectly: search total minus the four phases is under 10 ms on
  `hash_table.k`. Nothing to gain.
- **A sampling profile of the pass.** `scripts/backend-profile.py` could
  not be used (section 8); the compile-time counters replaced it.

## 8. Hazards, findings, things the next person should know

- **No profiler on this machine (2026-12-21).** `sample <pid>` never
  returned, even `sample` on a `sleep` for one second; `lldb -p <pid>
  -batch -o bt` hung the same way. Another agent's `sample … 600` was
  stuck at the time (not stopped: not this agent's process).
  `scripts/backend-profile.py` waits on `sample`, so it hangs with it; it
  would also hang, by construction, if the sampled worker exits before the
  sampling window ends — worth a timeout. Everything here was measured with
  `-DKG_BNB_STATS`, the backend's own timers and `/usr/bin/time -l`.
- **CPU totals of two `ab` runs are not comparable when the machine's load
  differs.** The second version's all-suite total read 546.8 s against the
  first version's 469.6 s (wall 1006 s against 571 s: other agents' runs),
  while the interleaved `bench` of the two shows the second faster on every
  program it touches. Trust interleaved runs and the counters.
- **The split between `same` and `same-modulo-loc-order` moves from run to
  run** (2756/37, 2760/33, 2758/35 over the same 2793 programs), with or
  without a change: the reference's own nondeterminism that `--variants`
  absorbs. `logic-MEM2REG` was graded as the lead prescribed (the fork's
  `KG_BACKEND_STABLE_ORDER=1` against `backend-pristine-stable`).
- **The search is deterministic and does not depend on addresses.** The
  grouped search orders by parameter index and by creation only; the FIFO
  groups are numbered through a `std::map<AnchorAndDepth, uint32_t>` (keys
  are numbers). No pointer order was introduced, none was found in these
  files.
- **Upstream divides by zero** (`AlignNonPow2`) if a device sets
  `fifoWidthAlignment` or `fifoDepthAlignment` to 0. Untouched: the grouped
  search steps aside (`IsSearchable`, and `OptimizePropagations` does not
  build the tables), and upstream's code does what it did.
- **`MaximumWorkListSize()` throws for `--max-work-list-size-log2` ≥ 64**,
  after the assertions of the precomputation. `OptimizePropagations` still
  calls it at the same point.
- **`logSearchSpaceSize` is a sum of ranges**, not of logarithms. Left
  alone, as instructed; the grouped driver shares the code.
- **The exception when a parameter ends without a value**
  (`RuntimeErrorWithTrace("Failed to lookup value in a map")`) mirrors
  upstream's `SafeLookup`. Unreachable as far as I can tell (every graph is
  solved or split, a single parameter is always solved), in both searches.
- **`KG_BACKEND_BNB` is not in `kg_switches.h`** (the lead's file; it is
  read in `local_data_propagation.cpp`) **nor in the journal's list of
  switches.** It should be listed there.
- **A new exported symbol**, `KgLocalDataPropagationSelfTest`, sits in the
  shipped library (as upstream's `InternalTests` does).
- **Never run here:** `bench-heavy`, anything `risc-v` (rule). How the
  grouped search behaves on the largest design is unmeasured.

## 9. What next, ranked by expected gain

1. **Not this pass.** `LocalDataPropagation` is 1.1 % of the backend's CPU
   over the suites (6.2 of 568 s). The measured targets, from section 6:
   `ScheduleBasicBlock` (16 of 28 s in `bank/schedule.k`, 12 of 12 s in
   `string.k`, 7 of 12 s in `vector.k`), `BitConstantPropagation` (22–39 s
   of `array.k`), `Write Output` (3.7 s of `hash_table.k`, 5.5 s of
   `float.k`).
2. *(Done 2026-12-21, journal §18.)* **Finish proving the self test** (an hour): run the mutants that were
   not run against its final form; add one directed problem whose optimum
   has an index above 65 535 so that the `uint32_t` threshold is covered;
   add `API` to the exported symbol.
3. *(Done 2026-12-21, journal §18: 0 differ.)* **`KG_BACKEND_BNB=check` over bench + corpus once** (about one
   reference-speed run of the corpus, ~15 min at `--jobs 4`): it was run on
   `float.k` in `verify` mode with the first version and on the random
   problems of section 5, never over the whole corpus. The `ab` gate already proves the
   outputs; this would prove the course of every search.
4. **`hash_table.k`-shaped designs** (expected: up to ~1 s of its 7 s, so
   ≤ 0.3 % of the suites): a family layout for stored vectors (no prefix
   copy per child), branch-free storing, a per-group table for `GroupCost`.
   Only worth it if a real design spends its time here; measure with
   `-DKG_BNB_STATS` first.
5. **Threads for the bound phase** (wall time only, deterministic by
   construction with fixed offsets): nothing to gain on the corpus; for a
   design with very large work lists only.
6. **Retire the callback search** once nothing needs it as an oracle: it
   and `ThreadPool::MapToList` then serve upstream's internal tests and the
   fallback for unsearchable objectives only.

## 10. The self test's mutants, finished (2026-12-21, round 2)

Fourteen mutants against the final form (`scripts/mutant.sh` in four copies
of the tree, 1000 random problems each, an unmutated control first in every
copy; a build failure reads as "survived"): **13 caught, 1 equivalent.**

| Mutant | Round 1 | Now | Failing problems |
|---|---|---|---|
| values above 65 535 kept in 16 bits | survived | **caught** | "65537 values", "two parameters of 75000 values each" |
| 8 bits up to a range of 257 | not written | caught | "257 values" |
| 16 bits up to a range of 65 537 | not written | caught | "65537 values" |
| `IsSearchable` without the overflow flag | survived | **caught** | "overflow" |
| block opened for `highest > best`, not `>=` | not run | caught | 9 random |
| contribution of a second member taken from the table | not run | caught | 300 random |
| the leaves' upper bound left out of the lowest | not run | caught | 992 random |
| a dead vector enters its block's summary | not run | survives: **equivalent** | — |
| the other six of section 5 | caught | caught | 7–992 random |

- **Why no random problem selected a value above 65 535**: a depth is a
  value only if the registers it leaves cost less than the whole FIFO. With
  4 or more bits per register that is a quarter of the depths at most
  (50 000 of 200 000), and with 1 bit registers are the optimum (value 0);
  the generator draws from {1, 4, 16, 64}. With 2 bits, 32 bit registers
  and no alignment a depth D has D / 2 + 3 values and the last is the
  optimum. The self test now starts with four directed problems — the last
  value of 257 and of 65 537 values, two parameters of 75 000 values solved
  jointly, a register of 2^60 - 1 bits — and checks which value each
  selects, so a directed problem that stops testing its case fails.
- **The overflow certificate is needed**, not only by the argument of
  section 3. Without it, about 1 in 30 problems with a register that wide
  ends differently: nearly all in another internal error than upstream's,
  and one kind selects FIFOs where upstream's search ends in an error.
- **The equivalent one**: a dead vector has the largest value in both
  bounds, so in a summary it can only raise the block's highest lower bound.
  The block is then opened, its dead vectors are skipped, and its summary is
  recomputed without them: more work, the same course.

## 11. Round 2, on Windows (2026-12-24)

**Out of date above**: the vectors of section 4. A stored vector is a lower bound, a family and
its last value now, 13 bytes with values of 8 bits.

`PropagationSearches` (`local_data_propagation.h`) starts the searches of depth 3 and more on up
to four threads before the pipeline loop asks for them, with the inputs it expects. A wrong guess
costs time only; it was right for all 18 searches of `hash_table.k`, 20 of `float.k` and 6 of
`cache.k`. This is exact because `OptimizePropagations` reads neither the program nor any global
that changes: keep it so. It adds 56 to 68 MB on `float.k`, `hash_table.k` and `risc-v.k`.

In `hash_table.k` nearly all the time is in searches that exceed the work list, in chains of 5 to
15. Skipping the first retry after such a search is exact only if it never got as deep as the
parameter that is removed, which is almost never.
