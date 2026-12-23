# Bit-constant propagation and the generic data-flow solver

*Running notes of the work on `backend/cpp/optimize_lut.cpp` and
`backend/cpp/data_flow_work_list.h` (branch `be/bcp`, started 2026-12-21).
Appended as the work goes; failures and dead ends included. Every number
carries its date and the command that produced it. The rules these notes
answer to are in [`../backend-journal.md`](../backend-journal.md).*

Conventions used below:

    export KG_LLVM_BUILD=<primary>/target/backend KG_AB_SHARED=<primary>/target/backend-ab
    REF=<primary>/target/backend-ref            # the pristine reference library
    BASE=target/backend-base/dist/bin           # this branch's parent (edce961), built from `git archive`
    NEW=target/backend-fork/dist/bin            # this branch

## 1. What upstream does (read 2026-12-21)

`BitConstantPropagation` (optimize_lut.cpp) is a client of
`DataFlowAnalysis<T>` (data_flow_work_list.h) with `T = std::map<size_t,
bool>` (bit index → known value). The solver keeps, per basic block, a
`std::map<size_t, T>` (register index → T) inside a `std::map<BasicBlock*, …>`.

The solver, for the forward direction:

1. The work list (`DataFlowWorkList`, a `std::set<BasicBlock*>`) starts with
   the function's **first block only**.
2. Pop the block at the **lowest heap address**.
3. Its in-map is the join over the predecessors **that have been processed
   at least once**; a predecessor not yet processed is skipped. With no
   processed predecessor the in-map is empty. The first processed
   predecessor's map is translated and copied; each further one is
   translated and intersected (a register stays if both have an entry; a bit
   stays if both know it with the same value). Translation calls
   `ControlFlowGraph::RenameLocalToSuccessor` per entry and a `std::function`
   per entry that returns a copy of the T.
4. Every operation of the block runs the client's callback on the map.
5. It asserts every register in the map is of a local type.
6. `InsertAndCheckForChange`: if the map differs from the one stored for the
   block (**an absent one counts as empty**), store it and add the block's
   successors to the work list.
7. Mark the block processed.

The client's callback, per operation: every local destination register gets
an **entry with no known bit** (`map[r] = {}`); operations that touch a
non-local register, have a FIFO destination, or are neither lowerable to a
LUT nor an addition stop there. Otherwise the operation is copied whole,
lowered to a LUT with a scratch allocator, each destination bit's LUT is
reduced by the known source bits (`SetConstantLutSources`), and a
destination bit whose LUT is constant becomes a known bit. An addition that
does not lower gets its known-zero high bits from `evalAdd`.

After the solve, a sweep over every block **starts from the block's stored
map — which is the map at the block's end, not at its start** — and runs the
callback again in "final" mode: it records the constant bits in the
caller's `ConstantBitMap` (when given) and, in the optimizer phases, rewrites
operations with known source bits into LUTs.

Things that look like bugs and are reproduced as they are:

- The sweep starting from the out-map (above).
- A block whose first out-map is empty does not wake its successors
  (step 6: empty equals absent). An entry block that writes no local register
  therefore ends the analysis at once, and every other block is swept with an
  empty map.
- `LutEntry::IsConstantOne` recognises only "no source, table 1" and "one
  source, table 3"; a two-source table of all ones is not a constant.
  `IsConstantZero` is `_table == 0` whatever the source count.
- "No entry" and "an entry with no known bit" read the same in every lookup
  but are different maps to steps 3 and 6.

Assertions are live in release builds (`ship_assert.h`): a failed `assert`
throws "Internal compiler error: file:line" unless `--release-assert` is off.
The harness compares the heading and the file name of such an error, so an
assertion that upstream raises from `optimize_lut.cpp` or
`data_flow_work_list.h` must be raised from the same file here.

## 2. Measurements before (2026-12-21)

`scripts/backend-profile.py $NEW …/rec/bench/data_array.k.rec --focus
BitConstantPropagation` on the branch's parent: 1354 ms under the pass, of
which `DataFlowAnalysis<>::DataFlowAnalysis` 91%; `std::map` node
construction and destruction (`__copy_construct_tree`, `__tree_deleter`,
malloc/free) about two thirds of everything; the client's callback 14%;
`RenameLocalToSuccessor` 2%.

A temporary counter in the solver (not committed), the four bench programs:

| Program | BCP calls (optimizer) | blocks | visits | map entries built | largest map |
|---|---:|---:|---:|---:|---:|
| `array.k` | 77 | 691 | 2385 | 1,233,936 | 2371 |
| `cache.k` | 194 | 2113 | 2893 | 604,378 | 635 |
| `bits.k` | 95 | 455 | 1035 | 322,085 | 2004 |
| `float.k` | 432 | 776 | 776 | 315,893 | 3263 |

No function's first block had a predecessor. Functions are small (≤ 138
blocks); the cost is the maps: every visit rebuilds a map of up to
thousands of `std::map` nodes per predecessor, each holding a `std::map`.
`array.k` and `bits.k` visit each block 2–3.5 times: their control-flow graphs
have cycles (see §5: the visit count is *not* an artefact of the address
order).

The other two `DataFlowAnalysis` clients, same counter: `DetermineUnusedBits`
(backward, `std::set<size_t>`) 7–44 calls per program on small maps; the
clock-gate client did not run at all on the bench set. Neither is visible in
a profile; they keep the generic solver unchanged.

Corpus-wide (reference side of the lead's cached runs,
`target/backend-ab/out/9932d2e6cbfc/*/…result.json`): 1102 CPU-seconds over
2569 programs, of which `test/library/data/hash_table.k` alone is 291 s
(and 217 s again in the `library` suite).

## 3. The solver for BitConstantPropagation

`BitConstantSolver` (optimize_lut.cpp) is the same algorithm on another
representation. The generic `DataFlowAnalysis<T>` is untouched and still
serves the other two clients; upstream's `BitConstantPropagation` is kept
verbatim as `BitConstantPropagationReference`.

**Representation.**

- *A numbering of the function's registers that can ever have an entry*:
  every local-type register that is a destination of an operation of the
  function, closed under the renaming of every edge. A block's set of
  registers with an entry is a bit set over that numbering.
- *Known bits*: only for registers with at least one known bit, two masks
  (known, value), as wide as the register. A block stores them as a list of
  register numbers and a flat word array; the map being worked on is dense
  (two word arrays over all numbered registers, plus the list of registers
  that may have a known bit, so clearing costs what was touched).
- *Renaming across an edge* comes from the control-flow graph once per
  edge, as data (`ControlFlowGraph::GetRenamingToSuccessor`, new — see §7):
  the registers the predecessor drops, the registers renamed, and whether
  the rest pass through. Translating a set of entries is then a word-wise
  mask plus one bit move per renamed register, instead of a map lookup per
  entry per visit.
- *Change test*: sets compared word-wise; known bits compared against the
  stored list (same count, and every stored register still has the same
  masks).
- *Operations*: nothing of the operation is copied except what `LowerToLut`
  reads (opcode, flags, sign-extension mask, operands) — not the location
  set, not the renaming tables. See §4 for the plan cache.

**What is kept distinct, as upstream keeps it**: a block not yet processed
(`_processed`); a block never reached (`_rank == c_noRank`, never queued); a
register with no entry (bit clear in `_keys`); a register with an entry and
no known bit (bit set, no masks stored).

**What the solver refuses.** `Supported()` is false, and the reference
implementation runs instead, when a register with an entry would be renamed
to a register of a different width (the masks are as wide as the register),
or when a count does not fit 32 bits. Neither happened in any suite (§6).

**Errors.** Two registers of a predecessor renamed to one register of the
successor make upstream's `SafeInsert` throw "Item already exists in a map";
`TranslateKeys` throws the same. The local-type assertion is raised through
`DataFlowAssertLocalRegister` in data_flow_work_list.h so that it names the
same file. Every other assertion of the callback is the original statement
in the same file, evaluated in the same order at an operation's first
evaluation.

## 4. Evaluation of operations: the plan cache

*(second commit)* After the maps were fixed, `LowerToLut` was 61% of what
was left (temporary timers, 2026-12-21, `array.k`: solve 108 ms + sweep 36 ms,
of which lowering 88 ms, reducing LUTs 27 ms, copying operands 3 ms): every
operation was lowered again at every visit of its block and once more in the
sweep, 4.3 times on average.

Nothing an evaluation needs from the operation changes while the analysis
runs, so each operation gets an `OpPlan` at its first evaluation: its local
destinations, whether it is skipped, and its LUT with every source resolved
to a numbered register (`PlanEntry`, 64 bytes per destination bit). Later
evaluations read the plan.

- *The sweep and LUT operations.* The sweep rewrites operations, and
  operations can share one `_lutEntries` array (an `Operation` copy is
  shallow). Upstream re-reads an operation's LUT when the sweep reaches it,
  so an earlier rewrite through a shared array is visible. The plan
  therefore is not used in the sweep for an operation whose opcode is
  already `Lut`: its table is read again. For every other opcode the LUT is
  a function of fields the sweep changes only at the operation's own turn,
  after its evaluation.
- *Reducing a LUT without building it.* Upstream copies the LUT, calls
  `SetConstantLutSources` per destination bit with known sources, then asks
  `IsConstantZero`/`IsConstantOne`. The plan path computes the same three
  answers from the table directly: the known sources select a set of rows
  (`rows`); the new table is zero iff `table & rows == 0`; it is "no source,
  table 1" iff no source is left and the one selected row is 1; it is "one
  source, table 3" iff one source is left and both selected rows are 1.
  `SetConstantLutSources`' assertion (a source that is not known is a
  register operand) is kept as a mask test. The rewrite of the IR in the
  sweep still calls the real `SetConstantLutSources` with the same table of
  known values.
- *Memory bound.* The plan pool stops at 2^20 entries (64 MB); operations
  past it are lowered at each evaluation as before the cache.

## 5. Why the result is the same: order

The work list now pops the block that comes first in a reverse post-order of
the control-flow graph (computed from the first block, successors taken in
block-list order — no address anywhere), where upstream pops the lowest
heap address.

**(a) It is a run of upstream's algorithm.** Upstream's behaviour depends
on addresses in exactly two places: which block `std::set<BasicBlock*>`
yields first, and the order in which a block's processed predecessors are
joined. The join is an intersection of sets of (register, bit, value) facts
and of sets of registers; it is commutative and associative, so the second
does not matter. For the first: any fixed total order of the blocks is the
address order of *some* allocation. So the new solver's sequence of visits
is the one upstream itself produces when the allocator hands out the blocks
at addresses increasing in reverse post-order. Whatever the new order
yields, upstream can yield. This holds for every graph and every quirk of §1,
because the algorithm is otherwise reproduced step by step (same in-map,
same change test including "empty equals absent", same processed set).

**(b) Where upstream's result does not depend on the order at all, it is
therefore the same result.** Claim: if the first block has no predecessor
and no block's first out-map is empty, the final maps are independent of
the order of visits.

- *Monotone pieces.* Order maps by inclusion (of entries, and of known bits
  per entry). Translation and intersection are monotone. The callback is
  monotone: it reads the map only through "is bit b of register r known,
  and what is it" (`lookupBit`); for a LUT, known sources restrict the table
  to a subset of its rows, and a table that is all 0 (or all 1) on a set of
  rows is all 0 (or all 1) on any subset — with the detail that
  `IsConstantOne` needs at most one source left, which more known sources
  only makes more likely; a destination bit constant under some known bits
  is the same constant under more. For `evalAdd`, more known zero bits only
  lower "the highest bit that could be non-zero", so more high bits are
  known zero. Which branch runs (lowerable, addition, neither) and every
  assertion but one do not depend on the map.
- *The final state is a fixed point.* Write O(b) for the stored map. When
  the work list is empty, every processed block b was last visited after
  the last change of each of its predecessors (a change re-queues b), and a
  first visit is a change unless the out-map is empty — excluded. So the
  processed blocks are exactly those reachable from the first block, and for
  each of them O(b) = F_b(⋂ over reachable predecessors p of tr(O(p))), with
  the first block's in-map empty.
- *It is the greatest one.* Let Y be any solution of those equations. By
  induction over the visits, O(b) ⊇ Y(b) whenever b is processed: a visit
  intersects over a subset of b's reachable predecessors, each with
  O(p) ⊇ Y(p), so its in-map contains Y's, and F_b is monotone. A final
  state that is a solution and contains every solution is the greatest
  solution, which does not depend on the order. ∎

**(c) Where upstream's result can depend on the order**, (a) still holds
and nothing more can be asked: upstream's output there is a function of the
allocator. The cases, for the record:

- *A block whose first out-map is empty* (other than the lone case of the
  entry block, which is deterministic: nothing else is ever visited). Such a
  block does not wake its successors; a successor with another predecessor
  then ends with or without this block in its join depending on which was
  visited first. It needs a block with no entry flowing in and no local
  destination.
- *A first block with a predecessor* (a back edge to the entry). Its first
  in-map is empty, its later ones are not, which is not monotone.
- *The one map-dependent assertion*: `SetConstantLutSources` asserts that an
  unknown source is a register operand, and is only called for a
  destination bit with a known source. A LUT with a literal source that
  `FixupLutOps` has not removed could raise it in an intermediate state of
  one order and not of another.

**The evidence.** `KG_BACKEND_BCP=check` runs both: the new solver, then
upstream's analysis (address order, `std::map`s) on the same unchanged IR,
and throws if any block's map differs in any entry or bit. Bench and the
whole corpus pass it (§6): 2413 programs, every function, every call.

## 6. Results

### 6.1 The solver (first commit), 2026-12-21

Timing, base (the branch's parent) against the solver without the plan cache,
`python3 scripts/backend-ab.py bench --ref $BASE --new $NEW --suite bench
--runs 3` (interleaved, medians, the backend's own per-pass timer; the
machine was shared with other agents, load average near 30):

| Program | `BitConstantPropagation` base → new | Middle-end base → new |
|---|---:|---:|
| `array.k` | 1.621 → 0.119 s (13.6×) | 4.46 → 2.94 s |
| `cache.k` | 0.186 → 0.017 s (10.8×) | 1.62 → 1.45 s |
| `bits.k` | 0.388 → 0.077 s (5.1×) | 3.32 → 3.11 s |
| `float.k` | 0.397 → 0.100 s (4.0×) | 14.70 → 13.26 s |

Exactness, the tree of the first commit (library sha256 `37adcef748a8`):

    python3 scripts/backend-ab.py ab --ref $REF --new $NEW --suite bench --suite corpus \
        --suite logic-DEFAULT --suite logic-O0 --suite logic-O1 --suite logic-RMWR1 \
        --suite logic-MEM2ARRAY --suite logic-STALL2 --suite library --suite examples \
        --jobs 4 --allow-loc-order --variants 12
    → 3053 programs: 2759 same, 260 both-failed-same (258 rejected, 2 signal 11),
      34 same-modulo-loc-order, 0 DIFFER

    KG_BACKEND_STABLE_ORDER=1 python3 scripts/backend-ab.py ab \
        --ref <primary>/target/backend-pristine-stable/dist/bin --new $NEW \
        --suite logic-MEM2REG --jobs 4 --allow-loc-order
    → 96 programs: 93 same, 3 same-modulo-loc-order, 0 DIFFER

    KG_BACKEND_BCP=check python3 scripts/backend-ab.py ab --ref $REF --new $NEW \
        --suite corpus --jobs 4 --allow-loc-order --variants 12
    → 2413 programs: 2145 same, 260 both-failed-same, 8 same-modulo-loc-order, 0 DIFFER
      (no check failure: every block's map of every function of every call equals
      the reference analysis's)

(`logic-MEM2REG` is graded against the pristine sources built with the lead's
`KG_BACKEND_STABLE_ORDER` switch, cherry-picked here as `b92f552`: the true
reference numbers memories by heap address under `--mem-to-reg` and any change
of allocation pattern can flip it.)

### 6.2 The plan cache (second commit), 2026-12-21

Why: temporary timers on the first commit (one run each, not committed),
`array.k`: 84 calls, 742 blocks, 2454 visits, 116,148 operation evaluations;
prepare 7 ms, solve 108 ms, sweep 36 ms — of which lowering 88 ms, reducing
LUTs 27 ms, copying operands 3 ms. `float.k`: prepare 6, solve 79, sweep 70.
The reverse post-order did **not** lower the number of visits (2385 → 2454
with seven more calls): the graphs have cycles and a block is revisited
because its input really changed.

Timing, first commit against second, `bench --ref target/backend-c1/dist/bin
--new $NEW --suite bench --runs 3` (the first commit's tree built aside; load
average 35–39, so whole-program times are noise — 0.88–0.99× — and only the
pass's own timer is worth reading):

| Program | `BitConstantPropagation` first → second commit |
|---|---:|
| `array.k` | 0.120 → 0.062 s |
| `bits.k` | 0.169 → 0.076 s |
| `float.k` | 0.123 → 0.105 s |
| `cache.k` | below the table's cut (< 0.03 s) |

`processor/risc-v.k` (the heavy recording, one replay of the second commit's
library, `/usr/bin/time -l`, 2026-12-21): 183 s wall, 233 s user, peak
memory footprint 2.44 GB (max RSS 4.16 GB), exit 40;
`BitConstantPropagation` **1.63 s**. The lead's measurement of the reference
on the same recording: 356 s wall, 5.3 GB peak, `BitConstantPropagation`
184 s. What is left there is not this pass: `ScheduleBasicBlock` 104 s,
`LocalDataPropagation` 34 s; from this file, `PackLuts` 0.62 s and
`FixupLutOps` 0.41 s. (The output of that run was not compared here; the
lead grades the heavy recording at integration.)

`test/library/data/hash_table.k`, the corpus's most expensive program: 242 s
wall / 330 CPU-s on the branch's parent, 222 s / 334 CPU-s here, one run
each. This pass is not what it spends its time in.

**A cost**: peak memory of the small programs went *up* a little — the pool
holds 64 bytes per destination bit of every lowerable operation of the
function being analysed. Interleaved, three runs each, first commit against
second (`/usr/bin/time -l`, max RSS): `bits.k` 185–188 → 193–198 MB,
`cache.k` 189–195 → 195–205 MB. §6.5 has the remedy, drafted and not landed.

Exactness, the tree of the second commit (library sha256 `a0b97493140f`),
the same three commands as §6.1 with the check-mode run widened to every
suite but bench and MEM2REG:

    ab … bench corpus logic-{DEFAULT,O0,O1,RMWR1,MEM2ARRAY,STALL2} library examples
        --jobs 4 --allow-loc-order --variants 12
    → 3053 programs: 2755 same, 260 both-failed-same (258 rejected, 2 signal 11),
      38 same-modulo-loc-order, 0 DIFFER
    KG_BACKEND_STABLE_ORDER=1 ab --ref …/backend-pristine-stable/dist/bin … logic-MEM2REG
    → 96 programs: 93 same, 3 same-modulo-loc-order, 0 DIFFER
    KG_BACKEND_BCP=check ab … corpus library examples logic-{DEFAULT,O0,O1,RMWR1,MEM2ARRAY,STALL2}
        --jobs 4 --allow-loc-order --variants 12
    → 3049 programs: 2754 same, 260 both-failed-same, 35 same-modulo-loc-order,
      0 DIFFER, no check failure
    KG_BACKEND_BCP=check ab … bench → 3 same, 1 same-modulo-loc-order

### 6.3 `CombineLuts`: scratch tables until the merge stands (third commit), 2026-12-21

`CombineLuts` (the worker of `PackLuts`) made a whole copy of both
operations, lowered each with `AllocateLut` and allocated the merged table
with `AllocateLut` — before knowing whether the merge fits. `AllocateLut`
is `Compiler::Create`: the table lives until the compiler object goes, and
most attempts fail. Counters (temporary, not committed; second commit's
tree):

| Program | attempts | fail: does not lower | fail: too many sources | fail: after fix-up | succeed | `LutEntry` allocated by failures | by successes |
|---|---:|---:|---:|---:|---:|---:|---:|
| `array.k` | 3,226 | 1,115 | 880 | 307 | 924 | 27,152 (2.7 MB) | 20,368 (2.0 MB) |
| `float.k` | 45,530 | 7,263 | 8,745 | 10,174 | 19,348 | 274,473 (27 MB) | 365,701 (36 MB) |

(104 bytes per `LutEntry`. A success allocates three tables and keeps one.)

Now the two lowered copies and the merged table are in vectors local to the
call, and only a merge that stands copies its table once into permanent
storage (`DeepCopyLut(…, AllocateLut)`, after `OptimizeLutOpt` and the
source-count check, which work on the scratch table). The copies of the two
operations carry only what is read from them (opcode, flags, sign-extension
mask, operands): the result is built from `opInOut` and `prevOpIn`
themselves, as before.

*Exactness.* The merged operation is the same value; what differs is which
allocations happen, i.e. heap addresses — the one thing the `--mem-to-reg`
numbering is sensitive to (graded under the stable-order switch). An
operation that is a LUT already still has its table read in place, not
copied, as before (`LowerToLutBehavior::Default`).

Measured, second commit's library (`target/backend-x`) against the third,
`float.k` (the program that packs most), interleaved, three runs each,
`/usr/bin/time -l` on the replay worker:

| | max RSS | peak memory footprint |
|---|---:|---:|
| second commit | 1844, 1849, 1882 MB | 1074, 1093, 1097 MB |
| third commit | 1796, 1802, 1829 MB | 999, 1010, 1025 MB |

`bench --ref target/backend-x/dist/bin --new $NEW --suite bench --runs 3`
agrees (`float.k` 1870/1875/1884 → 1785/1785/1793 MB); `PackLuts` itself
0.197 → 0.190 s, which is within the noise of that machine (load average 31),
and the other three programs do not move. This is a memory change, not a
time change.

Exactness, the tree of the third commit (library sha256 `5aabfcbd2bb2`), the
commands of §6.1:

    ab … bench corpus logic-{DEFAULT,O0,O1,RMWR1,MEM2ARRAY,STALL2} library examples
        --jobs 4 --allow-loc-order --variants 12
    → 3053 programs: 2757 same, 260 both-failed-same (258 rejected, 2 signal 11),
      36 same-modulo-loc-order, 0 DIFFER
    KG_BACKEND_STABLE_ORDER=1 ab --ref …/backend-pristine-stable/dist/bin … logic-MEM2REG
    → 96 programs: 93 same, 3 same-modulo-loc-order, 0 DIFFER

### 6.4 `FixupLutOps` and lowering without allocations (fourth commit), 2026-12-21

`FixupLutOps` runs five clean-ups on every LUT operation at every round, and
each built containers to find out that there was nothing to do. Each now
decides the usual case first, without allocating, and falls through to the
unchanged code otherwise:

- `RemoveUnusedLutSourceRegisters` built two reduced `LutEntry` per source
  per destination bit to compare their tables. The tables are equal exactly
  when every row equals the row that differs from it in that source only:
  one shift and mask of the 64-bit table (for at most 6 sources).
- `RemoveUnusedLutSourceOperands` built a `std::set` of the operands used:
  now a bit mask, and nothing more if every operand is used and in range.
- `RemoveDuplicateLutSourceRegisters` built two `std::map`s and a vector:
  now a pairwise scan first (at most 16 operands), calling
  `GetAccessedRegister` on the operands in the same order, so the assertion
  for a non-register operand is raised as before.
- `RemoveDuplicateLutColumns` built a `std::map` of `std::set`s per
  destination bit: now a pairwise scan of its at most 6 columns first.
- `DetectConstantLut` built an `mp_int` while checking whether every bit is
  constant: now only once it knows they all are (assertions in the first
  pass, in the same order).

And in lowering, `GetSourceOperandDescriptions` returned a new vector per
destination bit; `ConvertPointwiseOpToLut` and `ConvertSelectOpToLut` now
keep one across the bits (and the latter its two index vectors).

*Exactness.* Each fast path returns exactly when the slow path would have
changed nothing, and evaluates the same assertions in the same order before
it does; the slow paths are the original statements. Allocation patterns
change (fewer temporaries), so heap addresses do.

Timing, third commit's library (`target/backend-c3`, built aside from the
same sources) against the fourth, `bench --ref target/backend-c3/dist/bin
--new $NEW --suite bench --runs 3` (load average 18–27; per-pass timers,
medians):

| Program | `FixupLutOps` | `BitConstantPropagation` | `PackLuts` |
|---|---:|---:|---:|
| `array.k` | 0.0317 → 0.0031 s | 0.064 → 0.049 s | — |
| `float.k` | 0.0917 → 0.0102 s | 0.076 → 0.060 s | 0.184 → 0.166 s |
| `bits.k` | below the cut | 0.059 → 0.036 s | — |

Whole-program wall times in that run are noise (0.90–1.18×).

Exactness, the tree of the fourth commit (library sha256 `066686f2532c`):

    ab … bench corpus logic-{DEFAULT,O0,O1,RMWR1,MEM2ARRAY,STALL2} library examples
        --jobs 4 --allow-loc-order --variants 12
    → 3053 programs: 2758 same, 260 both-failed-same (258 rejected, 2 signal 11),
      35 same-modulo-loc-order, 0 DIFFER
    KG_BACKEND_STABLE_ORDER=1 ab --ref …/backend-pristine-stable/dist/bin … logic-MEM2REG
    → 96 programs: 93 same, 3 same-modulo-loc-order, 0 DIFFER

(Check mode was not re-run for the third and fourth commits: they do not
touch the analysis.)

### 6.5 Drafted, smoke-tested, NOT landed: a packed plan pool

Stopped by the wrap-up before it could be graded. Two changes on top of the
fourth commit, kept as a patch outside the repository
(`target/scratch/plan-packed.patch` in the worktree that did this work;
`optimize_lut.c6.cpp` beside it is the whole file):

1. *Plan entries as a stream of 32-bit words* instead of a 64-byte struct
   per destination bit: a header (source count, which sources are not
   registers, a wide-table flag), the table in one or two words, and per
   source the position of its bit in the solver's mask arrays (or "never
   known"). A one-source LUT takes 12 bytes, a two-source one 16. The
   lookup then needs no per-register width or offset.
2. *An operation that is a LUT already is read where it is*, not lowered
   through a copy (which only copied its table); the three assertions the
   reference makes of the lowered LUT are kept.

What was run: it builds; `KG_BACKEND_BCP=check` on the four bench programs
finishes with exit 40 and no check failure, and the output hashes of three
of them equal the third commit's (`float.k`'s differs, as it does between
any two builds with different allocation patterns — the fused-location
order; not examined further). What was **not** run: any `ab`. Expected:
the 5–10 MB of §6.2 back, a little time; nothing more.

### 6.6 The heavy recording, twice

`processor/risc-v.k`, one replay each, `/usr/bin/time -l` on the worker;
output identity not checked here (the lead's, at integration):

| When | Library | wall | user | max RSS | peak footprint | `BitConstantPropagation` |
|---|---|---:|---:|---:|---:|---:|
| reference (the lead's measurement) | pristine | 356 s | | 5.3 GB peak | | 184 s |
| 2026-12-21, loaded machine | second commit | 183 s | 233 s | 4.16 GB | 2.44 GB | 1.63 s (pass timer) |
| 2026-12-21, an hour later | second commit + counters | 112 s | 194 s | 4.01 GB | 2.25 GB | 0.95 s (prepare 0.09, solve 0.72, sweep 0.14) |

The second and third rows are the same code: the difference is the
machine. In the third: 525 calls, 2,790 blocks, 6,755 visits, at most
73,694 numbered registers in a function, 4.7 M plan entries in all;
`CombineLuts` 64,297 attempts, 37,432 failed, 34 MB of tables left by the
failures and about 17 MB by the successes (what the third commit no longer
allocates); `DetermineUnusedBits` 49 calls, 157 ms. The third and fourth
commits were not replayed on it.

## 7. A change outside this task's files

`backend/cpp/control_flow_graph.h/.cpp`: one added method,
`ControlFlowGraph::GetRenamingToSuccessor(pred, succ)`, returning
`LocalRenamingToSuccessor` — the whole of `RenameLocalToSuccessor(pred,
succ, ·)` as data (dropped set, renamed pairs, pass-through flag), with an
implementation in each of the two graph classes. Additive: no existing
member changes. It is needed because the public interface answers one
register at a time, and an analysis that carries thousands of registers
across each edge cannot be made cheap through it (a memo per edge and
register would cost edges × registers).

## 8. Switches

`KG_BACKEND_BCP` (read once; optimize_lut.cpp): `reference` runs upstream's
implementation; `check` runs the new analysis, then upstream's on the same
IR, and fails with "KG_BACKEND_BCP=check: …" if any block's map differs,
then applies the new one. Unset: the new solver alone. (The name follows
`KG_BACKEND_*` so that the harness's cache tells the runs apart; it is not
in `kg_switches.h`, which is not this task's file — the lead may want to
move it there.)

## 9. Hazards and observations

- **The reference crashes** (signal 11) on two corpus programs; the fork
  crashes the same way (`both-failed-same … 2x signal 11` in every corpus
  run). Not investigated here.
- **`sample` hangs when several agents sample at once**
  (`scripts/backend-profile.py` then waits its full `--secs` and prints
  nothing). After the first profile (§2) every number here comes from the
  backend's per-pass timers or from temporary counters built into a copy of
  the sources under `target/` (`KgProfCounters`, never committed).
- **The machine was loaded throughout** (load average 28–39, other agents
  building and grading). Whole-program wall times moved by ±10% between
  interleaved runs of the *same* library, and the heavy recording replayed
  in 183 s once and 112 s an hour later with the same code. Only the
  per-pass timers, the CPU seconds and the peak memory are worth reading,
  and small differences in those are not either.
- **Upstream's solver is order-dependent** in the corners of §5(c). They are
  latent nondeterminism in upstream (its order is the allocator's), not
  something this work introduces or removes. No program of any suite is in
  one of them as far as check mode can tell (it compares against one
  allocation's order, the reference build's).
- **The solver's fallback has never run.** *(Wrong: over every recording it
  runs in 31 programs, for a rename between widths; `KG_BACKEND_BCP=coverage`,
  2026-12-21. Their output is the reference's.)* `Supported() == false` (a rename
  between registers of different widths, or sizes that do not fit 32 bits)
  hands the function to `BitConstantPropagationReference`. A counter saw 0 of
  1,085 calls take it (`array.k`, `float.k` and the heavy recording); no
  suite was run with the counter; the path is upstream's code unchanged, but
  it is untested as a *fallback*.
- **`KG_BACKEND_BCP` is read in optimize_lut.cpp**, not in `kg_switches.h`
  (the lead's file). It follows the `KG_BACKEND_*` naming so the harness's
  cache keys runs by it.
- **Peak memory and the plan pool.** The pool is bounded (64 MB) but real:
  see §6.2 and §6.5.
- **Assertions are part of the output.** Three places in the new code raise
  an internal compiler error where upstream does and must keep raising it
  from the same file: the local-type assertion (through
  `DataFlowAssertLocalRegister` in data_flow_work_list.h), "Item already
  exists in a map" from `TranslateKeys`, and `SetConstantLutSources`'
  "unknown source is a register" as a mask test in `EvaluateEntries`. The
  line numbers differ from upstream's; the harness compares the heading and
  the file name.
- **An `Operation` copy is shallow**: `_flags._lut._lutEntries` is a pointer.
  `FixupLutOps` and the sweep of this pass write tables in place, so two
  operations sharing a table change together. The plan cache re-reads LUT
  operations in the sweep for that reason (§4); anything that caches a
  function of an operation's LUT across a pass that writes tables has the
  same problem.

## 10. What next, ranked

By expected gain. After this work the whole of optimize_lut.cpp is under 1%
of the heavy recording (about 2 s of 112–183 s) and under 2% of the bench
programs; none of what follows is large in seconds.

1. **Skip the calls that cannot find anything** (the driver, optimize.cpp —
   the lead's). The lead measured 72–94% of the pass's time in calls that
   return false and 28–45% in calls where nothing the pass reads had
   changed. [`bcp.md`](bcp.md) says exactly what the pass reads (above all:
   the control-flow graph it is handed is a snapshot from the top of the
   round) and what a call that returns false leaves behind. Expected: a
   third of what is left of the pass — 20–30 ms per bench program, 0.3–0.5 s
   on the heavy recording.
2. **Land §6.5** (the packed plan pool). Expected: the 5–10 MB peak that the
   second commit added on small programs, and a few ms. It needs one full
   grading, with check mode.
3. **A necessary condition in `CombineLuts` before lowering.** `PackLuts`
   retries every failed pair at every round and 57% of attempts fail on
   `float.k` (58% on the heavy recording); counting the distinct source bits
   the merged table would need, from the two operations' shapes, would
   reject most before any lowering. Expected: up to half of `PackLuts` —
   0.1 s of `float.k`'s 15 s, 0.3 s of the heavy recording.
4. **A solver of §3's kind for `DetermineUnusedBits`** (lower.cpp, the last
   real client of `DataFlowAnalysis<T>`: backward, `std::set<size_t>` per
   register, lowers every operation at every visit into an arena that lives
   for the function). Expected: at most its whole cost — 17 ms on `array.k`,
   37 ms on `float.k`, 157 ms on the heavy recording.
5. **Dependence-driven re-evaluation inside a block** (a revisit re-evaluates
   every operation though few inputs changed). Expected: part of the solve,
   which is 0.7 s on the heavy recording; real risk for the exactness of the
   order of assertions. Not recommended.

## 11. Not done, and why

- **What did not work or did not pay**, in one place: the reverse
  post-order did not reduce the number of visits (§6.2: the graphs have
  cycles; the gain is all in the representation); a per-edge memo of
  `RenameLocalToSuccessor` answers was rejected for its edges × registers
  memory (§7); the sampling profiler was unusable for most of the day (§9);
  the third commit does not make `PackLuts` faster, only smaller (§6.3); the
  plan pool costs memory on small programs (§6.2).
- **The generic `DataFlowAnalysis<T>` is unchanged**, on measurement: its
  two remaining clients are `DetermineUnusedBits` (lower.cpp, backward,
  `std::set<size_t>` per register) — 7 calls / 17 ms on `array.k`, 44 calls
  / 37 ms on `float.k`, 49 calls / 157 ms on the heavy recording — and the
  clock-gate client, which did not run in any of them. A specialised solver
  for `DetermineUnusedBits` in the style of §3 (bit masks, a dense
  numbering, a plan per operation: it lowers every operation to a LUT at
  every visit, into an arena that lives for the whole function) would be
  the same work again for at most 0.15 s.
- **`DataFlowWorkList`'s pop order is unchanged** (lowest address first). The
  new solver has its own work list; the direct users in optimize.cpp and
  lower.cpp keep upstream's order, so nothing about them needed proving.
- **An incremental sweep of a block.** A revisit re-evaluates every
  operation of the block although only some inputs changed. With the plan
  cache an evaluation is a few loads per destination bit, and on the heavy
  recording the whole pass is about a second of a two-minute run, so a
  dependence-driven evaluation was not worth its risk.
- **`LowerToLut` allocates a `std::vector<LutSourceDesc>` per destination
  bit** — hoisted out of the loops in §6.4 for the two converters that did;
  `ConvertBinaryOpToLut` evaluates the operation into a
  `std::vector<mp_int>` per call (not per bit) and was left.
- **Not tried: threads.** The driver already runs functions on several
  threads in the early phase; nothing here adds any.
