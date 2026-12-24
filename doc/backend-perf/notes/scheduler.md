# Scheduler notes (`backend/cpp/schedule.cpp`)

*A running log of the work on the instruction scheduler, branch `be/scheduler`:
what was tried, what it measured, what failed, hazards, ideas not taken. Every
number carries its date and the command that produced it. The machine was
shared with other agents all day (load average 10–25), so wall-clock numbers
are noisy; the per-pass timer `ScheduleBasicBlock` (the backend's own `-v`
table, bench suite only) and counters are what to trust.*

## 1. How upstream's scheduler works (read 2026-12-21)

`ScheduleBasicBlock` (one call per basic block, from `lower.cpp`):

1. Builds one *node* per operation and a list of *constraints* between pairs of
   nodes (data dependencies from `ComputeOperationListDependencyGraph`, stage
   barriers, line-number barriers at `-O0`, assert barriers, atomic-block
   structure, shared-resource ordering, string-table ordering).
2. `ConstraintScheduler::Schedule` places nodes in topological waves. A node's
   stage is `min(range.begin + delay, range.end - 1)`; when a node is placed
   each of its constraints narrows the range of its target. The data-hazard
   constraint depends on per-stage "path length" maps (logic depth of each
   register in the stage of the source) and on the target's range so far.
3. Inside atomic blocks a range can become empty: the pass then relaxes one
   atomic block's parameters (register ratio, then a "pass index" that
   progressively ignores limits and finally *modifies operations*: removes a
   predicate operand, disables a memory's output register) and starts over.
4. At `-O2` it then retimes: candidates are ranked (`std::sort`, truncated to
   `--schedule-limit` = 4096), and for each candidate in basic-block order the
   delay is bumped by one, **the whole block is scheduled and scored again**,
   and the bump is kept if the score fell and the stage count did not grow.

Cost: one complete pass per trial, each over node-keyed `std::map`s,
`std::function` constraints, a `std::list` per stage, and a `std::fill` over
(stages × registers) path-length maps.

### Facts the rewrite rests on (each checked in the source)

- **The order in which a pass places nodes is a function of the constraint
  graph alone** (the waves: nodes no constraint targets, in node order; then
  the nodes that became ready while placing the previous wave, in the order
  they became ready). Delays do not enter it. A failing pass follows the same
  order up to the failure.
- **Path-length maps are zeroed per pass**, and the only writes are: placing a
  node in stage S sets `map[S][r] = len` for each register `r` it writes, and
  `map[S+1][r] = output routing delay` when the opcode has one and the
  operation still has a registered output. So "the value of `map[S][r]` at the
  moment node X was placed" is: scan the writers of `r` placed before that
  moment, latest first, first match wins. No map is needed.
- **A constraint reads only the `end` of its target's range so far**, never
  its `begin` (`canMoveToNextStage` in the data-hazard constraint). Ranges only
  shrink. So "became empty at some point" and "is empty at the end" are the
  same thing, and constraints that only raise `begin` commute with everything.
- **Operations are modified only after a failure**: the pass indices start at
  0 for each block and the modifications need pass ≥ 3. A successful pass in
  which no operation was modified is a pure function of (delays, atomic
  parameters, operations).
- **`ScoreSchedule` can throw** (`SafeInsert` on a local register written
  twice). It is still called, unchanged, for the first score of every block,
  at every optimisation level, so that behaviour is kept.
- **A destination operand's `GetAccessedRegister()` is called on Fifo
  operands too** (upstream, in the dense-register setup and in
  `ScoreSchedule`). *(Corrected 2026-12-21: that throws; the members are
  separate fields, not a union.)* The same expressions are kept.
- `opToStage` was written and cleared and never read (dead).
- **`assert` is live in release builds**: `ship_assert.h` makes it throw
  "Internal compiler error". *(Corrected 2026-12-21; these notes had assumed
  it compiled out.)* A cyclic constraint graph is therefore an internal
  error, not a schedule with nodes missing; only `--no-asserts` gives that.
  The rewrite had dropped or moved three of upstream's assertions; they are
  back (journal §19).

## 2. Statistics of the workload (2026-12-21)

Temporary counters in the original code, every recording of every suite but
`bench-heavy` (`target/scratch/sweep.py`, a throwaway script: the worker over
each recording with an environment variable set, collecting marked stderr
lines):

- 3145 programs, 21,253 basic blocks scheduled, 631,265 trials, 30,076 kept.
- **No trial pass ever failed** (0 of 631,265). 680 blocks needed more than one
  pass for the *initial* schedule (atomic blocks being relaxed).
- 11,577 blocks contain atomic blocks.
- Work (trials × operations): `corpus` 109 M, `library` 91 M, each
  `logic-*` at `-O2` 36 M, `logic-O0`/`-O1` 0.
- The heaviest blocks: `data/string.k` 7883 ops, 4096 trials, 3 stages, 0
  kept; `data/memory/bank/schedule.k` 3998 ops, 4162 trials, 182 kept;
  `data/vector.k` 3774 ops, 2679 trials; `bits.k` 3326 ops, 2123 trials, 0
  kept; `compare_operand_width` 3500 ops, 2195 trials.
- `-O0`: `compare_operand_width` has a block of 10,908 ops and 2088 stages
  (no trials, but the ranking sort and one pass still run).
- (The lead, same day: `risc-v.k` spends 103 s of 356 s in
  `ScheduleBasicBlock`; one block has 14,303 operations.)

## 3. What was done

### 3.1 Candidate rank keys computed once (commit A)

The comparator recomputed `scoreOperation` for both sides on every comparison
(two `std::set`s each). Now each candidate's key is computed once, and
`std::sort` sorts a vector of pointers to (key, operation) records, in
basic-block order, with a comparator that returns the same result — so the
same permutation, ties included (the truncation at the schedule limit makes
tie order observable; `std::sort` is not stable; it must stay `std::sort` on
the same initial sequence). The element type stays a pointer so the same
libc++ code path is instantiated (no branchless/arithmetic specialisation).

### 3.2 The scheduler rewritten on dense arrays, trials evaluated incrementally (commit B)

`ConstraintScheduler` now owns the whole schedule state. Three layers:

1. **Typed constraints.** Every `std::function` became one of four kinds:
   `Offset` (begin = src + a), `OffsetWithEnd` (begin = src + a, end = src +
   b), `DataHazard`, `HardenedRegister`. All of upstream's barrier/atomic/
   ordering lambdas are affine in the source stage with constants that are
   fixed for the block (`_updateRate`, atomic block type), so they are stored
   as offsets; arithmetic is the same modulo 2^64. Constraints are added in
   the same order as before (the order within a node decides the placement
   order).
2. **`FullPass`**: upstream's `Schedule`, in the same order, with the same
   dynamic reads of operation state, the same modifications of operations at
   the same moments, the same failure handling (same error text, same
   exception). Differences: nodes are visited through the precomputed order
   instead of `std::list` waves; ranges, delays, atomic parameters are
   vectors; path lengths are read with `PathLengthAt` (the writer scan
   above) instead of per-stage maps.
3. **`PureTrial`**: when the current schedule is known to be the pure function
   of the delays (`_stateValid`), bumping one delay re-evaluates only the nodes
   that can observe a change, in placement order: a changed node marks the
   targets of its constraints and the later readers of the registers it
   writes. A node is evaluated by pulling its incoming constraints in the
   order a pass applies them. The score and the stage count are updated from
   the changed nodes (per-register cost cache, per-stage node counts; sums are
   modulo 2^64 like `ScoreSchedule`'s). A rejected trial is undone from a log.

**Why it is exact.** The pure evaluation performs, for every node it
re-evaluates, exactly the constraint applications a complete pass would, with
the same inputs, in the same order; nodes it does not re-evaluate have
unchanged inputs. If any re-evaluated range comes out empty, or a constraint
would have to modify an operation, the trial is abandoned, the state restored,
and the trial is run by complete passes (`ScheduleOnce`), which is upstream's
code path, side effects included. After such a fallback the incremental state
is rebuilt from scratch (`EnterPure`) before it is used again; if the rebuild
itself would fail, the block stays on complete passes until something changes.

The final `scheduleOnce(bestDelayMap)` of upstream is skipped when the state
is already that schedule (`_pure || _stateValid`); otherwise it runs.

**Debug switches** (environment, read once, all inert unless set; they do not
change what is scheduled):

- `KG_BACKEND_SCHED_VERIFY=1`: after every incremental trial (and every undo, and on
  entering incremental mode) run a complete pass with the same delays and
  require the same stage, path length and routing flag for every node, the
  same stage count, the same score as `ScoreSchedule`, and no stale register
  cost; `abort()` on the first difference.
- `KG_BACKEND_SCHED_FULL=1`: never use the incremental mode.
- `KG_BACKEND_SCHED_INJECT=N`: every Nth incremental trial is treated as failed
  (undo, complete passes, rebuild): the corpus has no natural trial failure,
  so this is the only way to exercise the fallback. (From commit C on, the
  trial is abandoned after 0 to 7 re-evaluated nodes, or at its end if it is
  shorter, so both the mid-trial abort and the undo of a finished trial run.)

### 3.3 Offset constraints: implied ones dropped, the rest kept as a running maximum (commit C)

After 3.2 a trial still re-applied every constraint that targets a re-evaluated
node, and marked every target of a node that moved. The counters of 4.3 say
what those are: plain offset constraints ("the target starts at or after the
source's stage + k"), by the tens of thousands per block, because of stage
barriers. Three changes, all inside the incremental mode (complete passes are
untouched):

1. **Offset constraints are applied first, as one number.** They only raise
   the start of the target's range; no constraint reads the start of a range,
   and the range is tested for emptiness only against its final value (it only
   shrinks, so "empty at some point" is "empty at the end"). So the order in
   which they are applied among the other constraints cannot matter, and a node
   needs only their maximum, `_offsetMax`. The other kinds (data hazard, offset
   with an end, hardened register) keep their order. Offsets above 2^20 are not
   treated this way (stage + offset must not wrap; stages are below 2^24 in
   incremental mode).
2. **The maximum is maintained, not recomputed.** When a node's stage changes
   it pushes `stage + offset` to each target: a larger value raises the
   target's maximum and marks the target for re-evaluation; otherwise the
   target is not even marked. Every change is logged and undone with the
   trial. One case is not handled incrementally: a node that moved to an
   *earlier* stage and may have been the one that decided a target's maximum
   (the maximum would have to be recomputed). Nothing proves a stage cannot
   decrease when a delay grows (path lengths are not monotone), but no program
   does it: 0 of 62 M pushes on the five heaviest programs. I first wrote the
   recomputation (a flag per node, recompute on arrival) and then took it out:
   it was exactness-critical code that nothing would ever run. The trial is
   abandoned instead and goes to complete passes, a path the fault injection
   does exercise.
3. **Implied constraints are dropped.** If `i -> r (a)`, `r -> x (b)` and
   `i -> x (c)` are offset constraints with `a + b >= c`, then in any schedule
   without an empty range `stage(r) >= stage(i) + a`, so `i -> x` never
   decides the start of `x`'s range. For each node two choices of `r` are
   tried (the source with the most offset constraints of its own, and the
   source placed last), grouped so that the whole pass is linear in the number
   of constraints. `r -> x` may itself be dropped on account of a later `r'`;
   the chain ends at a kept constraint with a value at least as large (the
   argument is an induction over the placement order, written above
   `BuildPureGraph`). Constraints between the same pair of nodes are merged
   first (largest offset).

   What it does to the heaviest blocks (offset constraints: all → after
   merging → kept): `bits.k` 74,236 → 74,010 → 9,698; `data/vector.k`
   242,821 → 241,909 → 11,576; `data/string.k` 29,906 → 23,460 → 15,628;
   `compare_operand_width` 13,999 → 13,990 → 7,276.

Also: what a data-hazard constraint reads from the two operations and the
atomic-block parameters (registered input/output, global hazard, the relaxed
logic depth, "predicate was removed", …) cannot change while the incremental
mode is active (only a complete pass modifies them), so it is computed once on
entry (`BuildHazardFlags`, a line-by-line mirror of the static half of
`ApplyDataHazard`); if any constraint would modify an operation, the mode is
not entered. When the static part already forces "next stage", the path
lengths are not read at all.

`KG_BACKEND_SCHED_VERIFY=1` additionally checks, after every trial, that each node's
maintained maximum equals the maximum over the kept constraints *and* over all
offset constraints.

## 4. Measurements

All on 2026-12-21, one shared 16-core machine (load average 10–45 from other
agents' work). `base` is the branch head before this work
(`58508cd`, built into `target/backend-base`); `REF` is the lead's pristine
reference build.

### 4.1 Rank keys (commit A, `5b315e3`)

A temporary timer around the ranking (key computation, sort), one process per
program: `bits.k` 2.0 ms → 0.25 ms; `data/vector.k` 5.5 ms → 0.55 ms;
`compare_operand_width` at `-O0` 3.0 ms → 0.85 ms. **The ranking was never a
hotspot**: milliseconds against seconds of trials. `backend-ab.py bench` shows
no difference outside noise (`ScheduleBasicBlock` on `bits.k` 3.09 s vs 3.15 s
under load). It is a tidy-up; the brief's first idea does not pay by itself.

### 4.2 The rewrite (commit B)

`ScheduleBasicBlock` per-pass timer, medians of 3 interleaved runs
(`scripts/backend-ab.py bench --ref target/backend-base/dist/bin --new
target/backend-fork/dist/bin --filter 'bits|array|cache' --runs 3`):

| program | base | rewrite | |
|---|---|---|---|
| `data/bits.k` | 2.7485 s | 0.3568 s | 7.7× |
| `data/array.k` | 0.4743 s | 0.0880 s | 5.4× |
| `data/cache.k` | 0.0924 s | 0.0152 s | 6.1× |

`bits.k` as a whole: 3.9 s → 1.6 s wall. `numeric/float.k`: about 2.0 s →
0.06 s of scheduling (temporary phase timers; the base number is from the
bench table).

`processor/risc-v.k` (one replay, `/usr/bin/time -l`, the worker over the
`bench-heavy` recording): `ScheduleBasicBlock` **2.81 s**; the lead measured
103 s for it in the reference the same day (356 s wall for the whole run; this
branch, which also has the liveness rewrite, 131 s wall, 5.16 GB peak RSS).
I did not replay the base build on risc-v.

Whole suites, CPU summed over processes by the harness (the reference side
is cached from an earlier, differently loaded run, so read these as
indicative): bench + corpus + logic-DEFAULT/O0/O1/RMWR1/MEM2ARRAY/STALL2 +
library + examples: reference 1467.94 s, rewrite 1189.62 s (3053 programs).

Where the scheduler's time goes after the rewrite (temporary phase timers,
every program of four suites, one process each, 4 at a time, loaded machine;
`target/scratch/sweep.py`):

| suite | wall, all passes | scheduler | of which trials |
|---|---|---|---|
| corpus | 591 s | 12.7 s | 11.9 s |
| library | 224 s | 4.1 s | 3.8 s |
| logic-DEFAULT | 47.6 s | 4.2 s | 3.9 s |
| logic-O0 | 39.9 s | 0.71 s | 0 (no trials below `-O2`) |

The rest, summed over the four suites: other constraints 0.53 s, emission
0.41 s, the dependency graph (`lower.cpp`) 0.36 s, nodes and data constraints
0.20 s, the first schedule and score 0.16 s, `Finalize` 0.12 s, ranking 0.05 s.

### 4.3 What a trial costs after the rewrite (counters, temporary build)

| program | trials | nodes re-evaluated | per trial | constraints re-applied |
|---|---|---|---|---|
| `bits.k` (3326 ops) | 2811 | 2.47 M | 878 | 97 M (2.5 M data hazards) |
| `data/string.k` (7883 ops) | 4096 | 19.9 M | 4861 | 120 M |
| `data/vector.k` (3774 ops) | 5497 | 4.2 M | 764 | 341 M |
| `memory/bank/schedule.k` | 5846 | 1.2 M | 208 | 4.2 M |

Two things stand out. The cone of a trial is large: a quarter to 60% of the
block. And almost all the constraint work is plain offset constraints: a stage
barrier (`Opcode::Stage`) constrains every operation before it and every
operation after it, so `bits.k` has 63,175 stage-barrier constraints and 3283
data constraints, `vector.k` 143,374 and 3111 (plus 94,667 assert-barrier
constraints: every earlier print to every later assert). The next step is
about that.

### 4.4 After commit C

`ScheduleBasicBlock` per-pass timer, medians of 3 interleaved runs
(`scripts/backend-ab.py bench --ref <commit B> --new <commit C> --suite bench
--runs 3`, load average 19–30):

| program | commit B | commit C | | against base (4.2) |
|---|---|---|---|---|
| `data/bits.k` | 0.4010 s | 0.0912 s | 4.4× | about 30× |
| `data/array.k` | 0.1405 s | 0.0282 s | 5.0× | about 17× |

(`cache.k` and `float.k` have no scheduler row in the top steps any more.)
`bits.k` as a whole, CPU: 1.80 s → 1.38 s.

Counters for the same trials as 4.3, commit C (temporary build): per
re-evaluated node on `bits.k`, 2.5 pushes of an offset (was 39 constraint
applications and 20 marks), 1.4 marks through other constraints, 0.6 through
registers, 1.0 data hazards, 1.8 path length reads.

**Where the remaining trial time is.** Splitting the trials by outcome
(counters, same build):

| program | trials | end with more stages than the limit | share of all node evaluations in those |
|---|---|---|---|
| `bits.k` | 2811 | 2163 | 99.95% |
| `data/string.k` | 4096 | 3917 | 100% |
| `data/vector.k` | 5497 | 3685 | 99.7% |
| `compare_operand_width` | 2195 | 1760 | 100% |
| `data/array.k` | 3403 | 2452 | 99.8% |

Nearly all the work is in trials that push a stage barrier (or a chain of
ordered operations) one stage later, move everything behind it, and are then
rejected because the pipeline got longer. See "early rejection" in section 6
for why that work could not simply be skipped.

### 4.5 Exactness evidence for the rewrite

- `scripts/backend-ab.py ab --ref $REF --new <rewrite> --suite bench --suite
  corpus --suite logic-DEFAULT --suite logic-O0 --suite logic-O1 --suite
  logic-RMWR1 --suite logic-MEM2ARRAY --suite logic-STALL2 --suite library
  --suite examples --jobs 4 --allow-loc-order --variants 12`:
  `verdicts: 260 both-failed-same, 2760 same, 33 same-modulo-loc-order`.
- `KG_BACKEND_STABLE_ORDER=1 scripts/backend-ab.py ab --ref
  <backend-pristine-stable> --new <rewrite> --suite logic-MEM2REG --jobs 4
  --allow-loc-order`: `verdicts: 93 same, 3 same-modulo-loc-order`.
- The same suites again with `KG_BACKEND_SCHED_VERIFY=1` (every one of the ~630,000
  trials checked against a complete pass and `ScoreSchedule`), compared with
  the plain runs of the same library (`ab --ref X --new X` re-runs the new
  side and takes the reference side from the cache, so an environment switch
  applies to the fresh side only; the harness does not key its cache on
  `KG_BACKEND_SCHED_*`): `260 both-failed-same, 2754 same, 39 same-modulo-loc-order`,
  and logic-MEM2REG `93 same, 3 same-modulo-loc-order`. No abort.

For commit C (2026-12-21, about 14:15–14:35):

- the same two `ab` commands against the reference and the determinised
  reference: `verdicts: 260 both-failed-same, 2758 same, 35
  same-modulo-loc-order` and `verdicts: 93 same, 3 same-modulo-loc-order`;
- on five programs (`bits.k`, `cache.k`, `syntax::scheduling::5`,
  `interface/scheduling_test_cases.k`, `memory/bank/schedule.k`) the output
  trees under `KG_BACKEND_SCHED_VERIFY=1`, `KG_BACKEND_SCHED_INJECT=2`, `KG_BACKEND_SCHED_INJECT=5` with
  `KG_BACKEND_SCHED_VERIFY=1`, and `KG_BACKEND_SCHED_FULL=1` are identical to the plain run's,
  no abort;
- the full-suite sweeps under the switches, each against the library's own
  plain runs (`ab --ref C --new C`, all the suites above, then logic-MEM2REG
  under `KG_BACKEND_STABLE_ORDER=1`), finished after the commit, no abort and
  no DIFFER in any:

  | switch | main suites | logic-MEM2REG |
  |---|---|---|
  | `KG_BACKEND_SCHED_VERIFY=1` | 260 both-failed-same, 2759 same, 34 same-modulo-loc-order | 92 same, 4 same-modulo-loc-order |
  | `KG_BACKEND_SCHED_INJECT=3` | 260 both-failed-same, 2760 same, 33 same-modulo-loc-order | 94 same, 2 same-modulo-loc-order |
  | `KG_BACKEND_SCHED_FULL=1` | 260 both-failed-same, 2758 same, 35 same-modulo-loc-order | 92 same, 4 same-modulo-loc-order |

  (The split between "same" and "same-modulo-loc-order" moves by a program or
  two from run to run of one library; that is the reference's own
  nondeterminism in the order of locations, which `--allow-loc-order` exists
  for.)

  CPU summed by the harness over the main suites in those runs: plain
  1256 s, verify 1322 s, inject 1261 s, full 1248 s, against 1468 s for the
  reference (cached from earlier in the day) and 1190 s for commit B's gate.
  The runs were minutes apart under a load that fell from 40 to under 20,
  and the spread between runs of the *same* work is larger than what the
  scheduler now costs; these totals cannot rank B against C. The per-pass
  timer (4.4) can.

**The verifier's first sweep found a bug in the verifier**, not in the
schedule: two corpus programs (`interface/scheduling_test_cases.k`,
`syntax::scheduling::5`) aborted with "a complete pass failed or modified an
operation". Upstream's data-hazard constraint, once an atomic block has reached
the `RemovePredication` pass, assigns `SourceOperand(1)` to the predicate of a
pure external call on *every* pass; I counted each assignment as a
modification, so a block in that state never had a "clean" pass. Scheduling was
right either way (the incremental state is then rebuilt without side effects),
but the check was not. Now only the first assignment, the one that changes the
operand, counts.

## 5. Hazards and observations (also outside the scheduler)

- **The placement order depends on pointer order** (upstream, unchanged).
  `OperationListDependencyGraph::forwardOperationDependencies` is a
  `std::map<const Operation*, std::set<const Operation*>>`; `ScheduleBasicBlock`
  adds data-hazard constraints by iterating it, so the order of a node's
  constraints — and through it the order in which a pass places the nodes that
  become ready together — follows the heap addresses of the block's
  `Operation` list nodes. The order can reach the result in principle: a
  data-hazard constraint reads the path lengths of *all* the target's source
  registers in the source's stage as they are when the source is placed, so
  which of two producers is placed first can matter when one of them leaves an
  output routing delay in the next stage (DSPs, memories). I have **not**
  changed this (the iteration is upstream's, per the lead's rule, and the
  rewrite computes the same order from it). No gate run showed a difference
  that `--variants` had to explain, so I have no program where it bites.
- *(Fixed since: they are named `KG_BACKEND_SCHED_*`, which the key covers.
  Sweep with `scripts/backend-check-modes.sh`, the switch on one side.)*
  **The debug switches are not in the harness's cache key.**
  `scripts/backend-ab.py` keys a cached run on `KG_BACKEND_*` only. A run
  under `KG_BACKEND_SCHED_VERIFY/FULL/INJECT` with `--ref A --new B` would serve B's
  side from its cached plain run and report "same" without running anything.
  `--ref B --new B` always re-runs the new side, which is what the sweeps here
  use. (For the lead: either the prefix `KG_BACKEND_SCHED_` joins `backend_switches()`,
  or these three move to `kg_switches.h` under a `KG_BACKEND_` name.)
- **`BitConstantPropagation` is bimodal in time on `data/array.k`**, in every
  library including the unmodified one: its timer read 3.0 s, 18.2 s and
  38.2 s in three consecutive runs of the same library on the same recording
  (process CPU 6.0 s, 21.1 s, 24.7 s; `backend-ab.py bench`, 2026-12-21
  14:10, `target/backend-ab/bench-last.json`), and the base build showed the
  same spread earlier the same day (wall median 14.1 s, minimum 6.0 s).
  Outputs are identical. It runs in the optimizer's thread pool, before
  scheduling; not this lane, and it makes any wall-clock comparison on
  `array.k` meaningless — use the per-pass timer.
- *(Wrong, corrected in section 1: the assertion throws in release builds.)*
  In a release build a cyclic constraint graph would be scheduled silently.
- macOS `sample` hangs when two profiles run at once (several agents were
  profiling); `scripts/backend-profile.py` produced nothing twice. The phase
  timers and counters behind the tables above were temporary patches, built
  into a separate directory and never committed.

## 6. Tried and rejected, and not done

**Tried, did not pay or was taken out**

- *Rank keys alone* (the brief's first idea): exact, but the ranking was 2 ms
  of a 2.7 s pass (4.1).
- *Recomputing an offset maximum when its deciding source moves earlier*:
  written, verified on the bench programs, then removed, because no program
  takes that path and exactness-critical code that never runs is worse than
  a fallback that fault injection does run (3.3).
- *Profiling with `sample`*: hung (above).

**Measured, not done: rejecting a trial early**

A trial is accepted only if the score falls *and* the stage count does not
grow. A static lower bound does the second test almost for free: for each
node, the longest path to any other node over the guaranteed part of each
constraint (the offset; 0 or 1 for a data hazard that is not a no-op; 2 for an
active hardened-register constraint). If a re-evaluated node's new stage plus
that distance reaches the stage count limit, the finished schedule has more
stages. Measured with a temporary build: the bound fires in *every* trial that
ends over the limit (2163 of 2163 on `bits.k`, 3917 of 3917 on `string.k`,
never otherwise), at the first or second node re-evaluated (2986 evaluations
before it fires, of 2.47 M, on `bits.k`).

It could not be used, because "rejected" is not the whole outcome: if a pass
with the trial's delays *fails* in an atomic block, upstream relaxes that
block's parameters (and may modify operations), and that survives the rejected
trial. So the rest of the trial would still have to be shown free of
failures, and:

- almost every node feeds a node that can fail (an operation in an atomic
  block, an EndAtomic, a forced-stage access, a MovLatencyPlaceholder): 3561
  of 3947 nodes in `bits.k`'s blocks, 7874 of 7883 in `string.k`. Skipping only
  the nodes that cannot influence a failure saves 7%, 0.2%, 12% of the
  evaluations on `bits.k`, `string.k`, `vector.k`;
- the last node that can fail sits at the end of the placement order (3285
  of 3326 on `bits.k`), so "stop once past it" saves 3% there;
- blocks with no atomic operation at all carry 5.3% of the trial work
  (operations × trials, all suites).

No trial fails anywhere in the test programs (0 of 631,265), which suggests a
structural reason — the dependency graph links every dependency that goes
into an atomic block to its BeginAtomic as well (`lower.cpp`, "Add additional
links for dependencies that go into or out of atomic blocks") — but path
lengths inside the block's
stages can still change when an outside operation with output routing delay
moves next to it, so I could not turn it into a proof. **If someone finds a
cheap, sound argument that a trial cannot empty a range, the trial phase
shrinks by roughly another 100× on the heavy blocks** (the trials that end
over the limit hold 99.7–100% of the node evaluations, 4.4).

**Not done, smaller**

- *Skip the score update when the stage count already exceeds the limit*:
  about one step in ten per re-evaluated node; needs `BeginTrial` to know the
  limit and a "must be rejected" contract with the caller.
- *`EmitPipelineStage`*: each sweep over a stage's remaining operations calls
  `GetAccessedRegisters` (two vectors) per operation and keeps a `std::set`;
  0.41 s over the four suites of 4.2. A stamp array would do.
- *Constraint setup*: the stage-barrier, assert-barrier and atomic loops look
  each operation up in a `std::map<const Operation*, node>` once per
  constraint (nodes are numbered in block order, so an index would do);
  0.53 s over the four suites, 0.21 s of logic-O0's 0.71 s.
- *Complete passes on the reduced constraint set*: would speed up the first
  schedule and `KG_BACKEND_SCHED_FULL`, but the failure handler collects the failing
  atomic blocks constraint by constraint, so the set of constraints is
  observable there. Left alone.
- *`ComputeOperationListDependencyGraph`* (`lower.cpp`, not this lane): 0.36 s
  over the four suites, now comparable to everything else the scheduler does
  outside trials.
- *Parallel scheduling of basic blocks*: not attempted. Blocks are
  independent as far as the scheduler's own state goes (the modifications it
  makes are to the block's own operations, the atomic sequence counter is
  per block), but (a) the verbose "above the scheduling limit" message goes
  to `std::cout` with no newline and the "impossible to satisfy" error goes
  to the compiler's error stream before an exception, both in block order;
  (b) `CompileTimer` is not thread safe; (c) emission allocates the stages'
  operations, and the order of heap addresses is known to reach output
  elsewhere (the MEM2REG story), so "provably schedule-independent" is not
  available today; (d) after this work the pass is 1–2% of a compile. The
  first three are fixable (buffer per block, time outside, allocate in order);
  the fourth says not yet.
- *Does the pointer order of 5.1 ever reach output?* The experiment (add the
  data constraints in block order instead and diff the corpus) changes the
  reference's behaviour by design, so it is a question for the lead, not a
  commit.

## 7. What I would do next, in order

Expected gains are against the state after commit C, where the scheduler is
roughly 1% of a compile (estimated from 4.2 and the 4–5× of 4.4: about 4–5 s
of trials over corpus + library + logic-DEFAULT + logic-O0, plus about 2 s of
everything else; **not re-measured suite-wide after commit C**, and neither
risc-v nor an interleaved base-against-C CPU total over the suites was run
for commit C — the wrap-up came first).

1. **Measure what was not measured**: risc-v with commit C (commit B: 2.81 s
   of `ScheduleBasicBlock`); `ab --no-cache --ref <base> --new <C>` over the
   suites for an interleaved CPU total. Half an hour of machine time, no code.
2. **A proof that a trial cannot fail**, then early rejection by the
   longest-path bound (section 6). The one remaining order of magnitude:
   up to ~100× on the trial phase of the heavy blocks, i.e. most of the
   remaining 4–5 s over the four suites and 0.09 s of `bits.k`'s 1.4 s. Needs
   thought about atomic blocks, not code; without the proof it is not exact.
3. **Remove the unused `allowMutation` parameter** of `ApplyConstraint` /
   `ApplyDataHazard` (since commit C the incremental mode has its own
   side-effect-free copy, so the parameter is always true). No gain, less
   code. The patch is written and builds nothing new, but it was not gated
   when the wrap-up came, so it is not committed: in the worktree,
   `target/scratch/remove-allowMutation.patch` (applies to commit C).
4. **Constraint setup by index** and **`EmitPipelineStage` on a stamp
   array** (section 6): about 0.5 s and 0.4 s over the four suites; most
   visible at `-O0`, where there are no trials (0.2 s of logic-O0's 0.7 s).
5. **Skip the score update of a trial that is already over the stage
   limit**: under 10% of the trial phase.
6. *(Done.)* **`KG_BACKEND_SCHED_*` into the harness's cache key** (section 5), so a sweep
   under a switch cannot silently read a cached plain run.
7. **Parallel blocks**: last, for the reasons in section 6; at most the
   1–2% the pass still costs.

## 8. Round 2, on Windows (2026-12-24)

**Out of date above**: 3.2, 3.3 and part of 6. There are two schedules now, the current one and
`_otherSchedule`; a count of the constraints that ask for a node's latest start
(`_offsetMaxCount`); and a node that moves to an earlier stage no longer causes a complete pass.
"Recomputing an offset maximum", listed as removed because no program used it, is a normal path.

`string.k` is the best test (4,096 trials, all rejected). Tried and dropped: remembering a moved
schedule for each stage barrier (works, far more code); one schedule in which a rejected trial is
never undone (exact, but `bits.k` still made 1.40 M node evaluations against 0.37 M with two).

**Placement** (`place.cpp`) has its pairwise loop in SSE2, with the same operations in the same
order and none fused. Its 3,000 iterations reach neither a fixed point nor a cycle, so none can
be left out. AVX would save a quarter of it, 0.6% of `cache.k`, for a dispatch at run time. A
compiler that may fuse multiplications and additions still changes the results elsewhere in
placement (`Vec2::Length`): check this before giving it `-march`.
