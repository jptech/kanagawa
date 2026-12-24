# Backend journal

*A record: appended, never rewritten. The work on kgrust's own backend —
`backend/cpp`, a fork of upstream Kanagawa's C++ backend — from its first
day: what was tried, what it measured, what failed, and why each decision
went the way it did. The plan and the current numbers are in
[`plans/backend-performance.md`](plans/backend-performance.md); this file is
how they got there. Every number carries its date and the command that
produced it. Branch: `backend-perf` (local, unmerged, unpushed).*

## Index — what binds

| Entry | What it decided |
|---|---|
| [2026-12-21 §1](#2026-12-21-1-the-ask-and-the-strategy) | Keep C++ and CIRCT; own the backend as a fork in `backend/cpp`; every change exact, graded by replaying recordings into the reference library and the fork |
| [2026-12-21 §2](#2026-12-21-2-the-build-a-backend-that-compiles-in-20-seconds) | The fork is a CMake project of its own against a prebuilt LLVM/CIRCT tree |
| [2026-12-21 §6](#2026-12-21-6-the-harness-and-what-the-first-corpus-wide-run-showed) | `scripts/backend-ab.py ab` is the grade; the reference's fused-location order varies between its own runs (`--allow-loc-order`) |
| [2026-12-21 §16](#2026-12-21-16-the-round-integrated-what-it-measures-what-is-not-proven) | The round's result and its grade; what is not proven; the stable order is the default |
| [2026-12-21 §17](#2026-12-21-17-an-audit-of-this-record) | What is where and how to reproduce it is the plan's §8; unlanded work lives in `backend/parked/`, not in `target/` |
| [2026-12-21 §18](#2026-12-21-18-the-proof-gaps-closed) | The gates are green on the fork (`KG_GATES_BACKEND_DIR`, in a standalone clone); a check mode is graded with its switch on one side only; Linux is not pursued |
| [2026-12-21 §19](#2026-12-21-19-is-it-good) | What each commit gained, one reverted; `assert` is live in release builds; what review and sanitizers found, and the fixes; the packaged `kg` on the fork |
| [2026-12-21 §20](#2026-12-21-20-three-decisions) | The stable order is confirmed as the default; the merge is deferred; the lane worktrees are gone |
| [2026-12-21 §21](#2026-12-21-21-handover) | Where to start (the plan's §0); the sanitizer and instruction-count tools are committed; the lanes' commit hashes translated |
| [2026-12-24 §22](#2026-12-24-22-round-2-on-windows) | Round 2: rpmalloc, passes skipped, threads with one limit, the output stage in parallel, `-O0`; LTO and a profile; the same output on Linux; what is not explained |
| [2026-12-21 §8](#2026-12-21-8-the-reference-is-not-a-function-of-its-input) | The reference's `--mem-to-reg` output follows heap addresses: grade with `--variants`, and against the determinised oracle under `KG_BACKEND_STABLE_ORDER=1`; fork-only behaviour lives behind `KG_BACKEND_*` switches |

---

## 2026-12-21 §1. The ask and the strategy

**The ask** (the maintainer, 2026-12-21): prototype, on a local branch, a
backend that is meaningfully faster and still completely compliant and
robust; position the project for a much faster end-to-end build, to match
what the Rust frontend already did (an order of magnitude and better
tooling). Free choice of stack. Document everything, failures included.

**What was already known** (read before anything was changed):

- [`plans/backend-survey.md`](plans/backend-survey.md) (2026-10-11) and the
  external audit of 2026-12-19 (`../backend-audit/AUDIT.md`, outside the
  repository). They agree: 92–98% of a build is the backend; the time is in
  a handful of passes whose cost is algorithmic (address-ordered liveness
  work lists, `GlobalDataPropagation` computing candidates the default
  threshold then rejects, per-bit `std::map`s in `BitConstantPropagation`,
  an O(N² log N) scheduler, a copying branch-and-bound), not in the
  language, the API or CIRCT. Both recommend against a Rust rewrite
  (45–65 person-months for byte parity, no speed from the language).
- The decision of 2026-09-06 (the backend is reached through the C ABI and
  not rewritten) and "measured only, not worked on" (2026-10-11) are what
  this ask reopens.

**The strategy chosen, and why.**

1. **Keep C++ and CIRCT; own the source.** `backend/cpp` is upstream's
   `compiler/cpp` at the pin (`98a2d8c`), imported byte for byte (commit
   `9cf8749`), then changed. The reference submodule stays read-only and
   becomes the oracle. A rewrite in another language was rejected again:
   the measured hot spots are data structures and iteration order, all
   reachable in place; the parity bar is bytes of RTL, which follows
   operation creation order through 12.5k lines of CIRCT calls; and a
   rewrite would spend its whole budget reaching the starting line.
   Rust stays the language of everything *around* the backend (driver,
   worker, cache, harness hooks).
2. **Exactness is the compliance bar, and it is mechanical.** The frontend
   already serialises everything the backend is told into a *recording*
   (`kg-ptbridge`). A recording replayed into two builds of the library
   must give the same exit status, the same stdout and stderr, and the same
   bytes in every output file. That is the gate every change on this branch
   passes before it is committed: `scripts/backend-ab.py`. It needs no
   Haskell reference build, no frontend in the loop, and it measures the
   backend alone.
3. **Measure, then fix the top of the profile, one pass at a time**, each
   an exact change with its before/after, in this order of expected value:
   liveness (work-list order, then its sets), the `GlobalDataPropagation`
   guard, the scheduler, `BitConstantPropagation`, branch-and-bound, the
   optimizer driver's re-sweeps, then the CIRCT output and build flags.
4. **Then the structure that makes the next 10× possible**: deterministic
   iteration everywhere, counters and timers per pass, function-level
   parallelism, and the process-level levers (worker reuse, a whole-build
   cache) that the fork makes safe to pull.

**What "compliant" is graded against.** The reference library built from
the untouched submodule in the same LLVM tree
(`target/backend-ref/libkanagawa-backend.dylib`, sha256 `9932d2e6…`,
built 2026-12-21 by `backend/CMakeLists.txt`, channel `release`).

## 2026-12-21 §2. The build: a backend that compiles in 20 seconds

- `target/` held no backend build any more (only the installed
  `~/.local/share/kgrust/bin` library of 2026-10-11). Rebuilt LLVM, MLIR,
  CIRCT and the pristine backend in the worktree's `target/backend` from the
  primary checkout's submodule (`cmake -S backend -B target/backend
  -DKANAGAWA_SOURCE_DIR=<primary>/third_party/kanagawa`): **3 min 26 s** on
  the 16-core M3 Max, 6.5 GB (the "28–30 min" in `AGENTS.md` is no longer
  this machine's number; sources were already fetched).
- `backend/cpp/CMakeLists.txt` is now a project of its own:
  `scripts/build-backend-fork.sh` compiles the 32 sources and links the 135
  archives the unified build's link line resolves to, taken from
  `target/backend/llvm/lib`. **19.7 s from scratch** (155 s of CPU), an
  edit to one file a few seconds plus the link. `--cxx-flags`/`--link-flags`
  /`--build-dir` make a flag experiment a second build tree, not an edit.
  Debug information is line tables only (a profiler and a stack trace need
  no more, and the link is seconds); optimisation stays upstream's `-O2`
  so the first measurements isolate the source changes.
- The LLVM build tree exports only `lib/cmake/llvm` (CIRCT built as an
  LLVM external project writes no `CIRCTConfig.cmake` there), so the fork
  links archives by path rather than by imported target. The list is the
  unified build's own (`build.ninja`); a CIRCT bump regenerates it.
- First fork build against the reference, `test/library/data/bits.k` at
  `-O2`: same four files (sha256 over the set `259b5c21…`), 4.88 s vs
  5.01 s.

**Hooks added to the Rust side** (`crates/kg-ptbridge/src/isolate.rs`), all
inert unless set: `KG_RECORDING_OUT=<file>` writes the recording before the
worker starts; `KG_RECORDING_ONLY=1` then starts no worker;
`KG_WORKER_DELAY_MS=<n>` makes the worker wait before reading (macOS
`sample` attaches to a running process, and a 4 s run was over before its
first sample — the first profile came back with 2 samples).

**Tools.** `scripts/backend-profile.py <libdir> <recording>`: the worker
under `sample`, summarised to inclusive and self time per function
(`--focus SYMBOL` for one pass). First attempt wrapped the worker in a
stopped shell and `exec` — `sample` then symbolicated the shell, not the
worker (every sample `__kill`); the delay variable replaced it.

## 2026-12-21 §3. The baseline profile

Four recordings, the external audit's benchmark set: `test/library/data/
{cache,bits,array}.k` and `numeric/float.k`, each recorded from `kanagawa -v
--backend=sv --optimize=2 --import-dir=<lib> --base-library=<lib>/base.k -o
out/test <file>` and replayed into the worker. Reference library, one run
each, `scripts/backend-profile.py` (1 ms samples, idle threads dropped):

| Program | wall (replay) | Where the samples are |
|---|---:|---|
| `cache.k` | 9.5 s | `RemoveDeadOperationsImpl` 72% (`RemoveUnusedGlobals` 44%, `RemoveDeadOperations` 28%); CIRCT output 10% |
| `array.k` | 9.9–10.4 s | `GlobalDataPropagation` 30%; `RemoveDeadOperationsImpl` 27%; `BitConstantPropagation` 16%; IR generation 7% |
| `bits.k` | 4.7–5.4 s | `ScheduleBasicBlock` 47%; `RemoveDeadOperationsImpl` 26%; `BitConstantPropagation` 8% |
| `float.k` | 14.5 s wall, 59 s CPU | branch-and-bound on the thread pool 83% of all samples (`OptimizePropagations`' bound 57%); allocation 18% |

It confirms both earlier surveys pass for pass. `cache.k` drew the slow
order (9.5 s; the audit saw 3.75–9.80 s for the same recording).

## 2026-12-21 §4. `GlobalDataPropagation`: return when nothing can be accepted

*Commit `799c0b9`.* The acceptance test (`lower.cpp`, "Determine if global
data propgation should be applied") skips a candidate when `float(registerBits)
* threshold <= float(memoryBits)`. The default threshold is 0, so every
candidate is skipped; everything after the loop is guarded by flags only an
accepted candidate sets. The candidate search (`FindGlobalDataPropagationCandidates`
→ `GetDefinitionsRecursive`) allocates nothing, reports nothing, throws
nothing — read line by line before the guard went in.

Two things the surveys' "return when the threshold is not positive" would
have got wrong, kept exact here:

- **NaN** defeats the test (`NaN <= x` is false), so with `--mem-to-reg=NaN`
  upstream *applies* the optimisation everywhere. The guard does not fire
  for NaN.
- **-inf**: `0 * -inf` is NaN, same consequence for a candidate with zero
  register bits. The guard requires a finite threshold.

So the guard is `isfinite(t) && t <= 0`. `array.k`: the pass 2.48 s → 0,
wall 10.37 → 8.25 s, outputs identical.

## 2026-12-21 §5. Liveness: 200× on the two dead-code passes

*Commit `a45ecde`.* The single largest item in the baseline.

**What upstream did.** `RemoveDeadOperationsImpl` kept a `std::set<BasicBlock*>`
work list popped lowest address first; per visit it rebuilt a `std::set<size_t>`
of live registers (copying in each successor's whole live-in set through a
`std::map` renaming lookup), compared it with the stored one, and stored it.
`RemoveUnusedGlobals` ran that over every function of the program, rebuilt
every control-flow graph, and repeated the whole thing until a round found
no new live global — then once more to apply.

**Why any order is exact.** There is no kill in this liveness (a register
written in a block stays in the set), an operation once live stays live,
and the two side tables (live FIFO operands, live `LoadMemory`
destinations) only grow. Every transfer is monotone over a finite lattice,
so chaotic iteration reaches the same least fixed point from any order.
Upstream's own order was the allocator's, different run to run, with
identical output — the audit's six replays are the empirical half of the
same argument.

**What changed.**

1. *Order*: a post-order over successor edges, roots and edges taken in
   block-list order (no addresses anywhere), popped from a min-heap of
   ranks. A chain converges in one sweep.
2. *Sets*: one `uint32_t` stamp per register index (no clearing between
   visits) plus a vector; a block's live-in is a `vector<uint32_t>`.
   "Changed" is a size compare, then a stamp test per old element.
3. *`RemoveUnusedGlobals` solved once*: each function's solver and CFG are
   kept; `WriteGlobal` is the only operation whose liveness depends on the
   set of live globals, so when a global becomes live only the blocks that
   write it are re-queued, and the solution continues from where it was.
   The apply step uses the converged state instead of solving again.
   - *The argument for applying without re-solving*: upstream's apply round
     re-solved function *k* after functions 1..*k*−1 had been modified. The
     analysis reads only the function's own operations, `_liveInReg` of
     successor blocks, and the live-global set; an apply writes none of
     those for another function (it erases operations and FIFO operands of
     its own function and turns its own `LoadMemory` destinations into bit
     buckets). So the solutions are the same.
4. A latent hazard fixed in passing: the apply callback read
   `op._flags._queueRegisters._fifoIndex` before checking the opcode — an
   inactive union member for every other operation (the audit's "Operation
   validity" finding). The read is now inside the branch.

**Measured** (worker replay, `-O2`, one run each, reference → fork):

| Program | `RemoveUnusedGlobals` | `RemoveDeadOperations` | wall |
|---|---:|---:|---:|
| `cache.k` | 4.77 → 0.023 s | 2.55 → 0.015 s | 9.53 → 1.92 s |
| `array.k` (with §4) | 1.76 → 0.043 s | 1.09 → 0.026 s | 9.85 → 4.50 s |
| `bits.k` | 0.83 → 0.023 s | 0.53 → 0.019 s | 4.74 → 3.33 s |
| `float.k` | 0.79 → 0.064 s | 0.38 → 0.029 s | 14.45 → 13.37 s |

Outputs identical on all four. The corpus-wide proof waits for the harness
(§6).

**The profile after** (fork, same day):

| Program | samples | Where |
|---|---:|---|
| `cache.k` | 1.3 s | CIRCT output 43% (`mlir::verify` alone 13%); `Optimize` 21% (`BitConstantPropagation` 11%); placement 9% |
| `array.k` | 3.6 s | `BitConstantPropagation` 36% (its `DataFlowAnalysis` 33%); IR generation 17% (`IRContext::GetCallStackIndex` 11%); CIRCT output 14% |
| `bits.k` | 2.8 s | `ScheduleBasicBlock` 70%; `BitConstantPropagation` 11% |

So the next targets, each in its own files: the scheduler; bit-constant
propagation and its generic data-flow solver; branch-and-bound; the CIRCT
output; IR generation's call-stack lookup.

## 2026-12-21 §6. The harness, and what the first corpus-wide run showed

*Commit `edce961`: `scripts/backend-ab.py`, `cargo xtask backend-programs`.*

**What it is.** `record` runs the frontend once per program with
`KG_RECORDING_OUT`/`KG_RECORDING_ONLY` and keeps each recording; `ab`
replays every recording into two libraries (same working directory, one
after the other) and compares exit status, stdout, stderr and every output
file; `bench` times the two interleaved and prints the backend's own
per-pass timers. The reference side is cached by (library hash, recording
hash). `KG_AB_SHARED=<another worktree's target/backend-ab>` reads the
recordings and that cache from elsewhere, so several worktrees share one
corpus and one reference run — the worker's working directory does not
reach its output (`cache.k` replayed in two directories: same bytes).

**Suites** (programs → recordings; the rest are rejected by the frontend,
as most `syntax::` assertions should be):

| Suite | Programs | Recordings | What |
|---|---:|---:|---|
| `corpus` | 3271 | 2422 | the gates' list (`xtask::ptrace::programs`): every syntax assertion, every `.k` under `library/` and `test/` with `--place-iterations=1` |
| `logic-{DEFAULT,O0,O1,RMWR1,MEM2REG,MEM2ARRAY,STALL2}` | 97 each | 96 each | upstream's logic-test matrix, sources and flags read from `test/logic/CMakeLists.txt` |
| `library` | 65 | 64 | upstream's library tests with their `--define`s |
| `examples` | 11 | 10 | this repository's `examples/` and `platform/` |
| `bench` | 5 | 4 | the audit's four, `-v -O2` |

**Three things the first runs found — none of them about the fork.**

1. **The reference is not deterministic.** Run twice on the same recording,
   the same library writes `.sv` files that differ in the *order of fused
   source locations inside `// {...}` comments* on a handful of programs
   (`numeric/float.k`, `data/memory/unaligned.k`, `data/datetime.k`,
   `numeric/int/operator.k`, `logic/optimization_test_cases.k`, …). Only
   comments; no logic. The earlier audit's "all four output hashes agree
   across six replays" was true of `cache.k` and luck for the rest. The
   harness canonicalises the order on both sides and reports such a
   program as `same-modulo-loc-order` under `--allow-loc-order`; anything
   else is `DIFFER`. Suspected cause: CIRCT's ExportVerilog iterating a
   pointer-keyed set for call-site locations (the output agent is
   confirming, §… below). **Consequence for the bar**: "byte-identical to
   the reference" is not a well-defined target on those programs; "identical
   modulo that order" is, and a fork that fixes the order would be *more*
   reproducible than upstream.
2. **An internal compiler error prints its own source path and line**
   (`Error: Internal compiler error: /abs/…/verilog.cpp:5977`,
   `syntax::pipelined::14`, `syntax::basics::335`). The path is where the
   library was built and the line moves with every edit, so the harness
   compares the file name only. (Two corpus programs reach an internal
   error in the reference: worth a look in their own right.)
3. **The reference crashes on two corpus programs**: `syntax::memory::17`
   and `::18` end in SIGSEGV in both libraries (`both-failed-same`). A
   robustness item for later; today they must keep crashing the same way.

**The fork at `a45ecde` against the reference** (2026-12-21, `ab --suite
bench --suite corpus --jobs 8 --allow-loc-order`): 2417 programs, **0
differ** — 256 rejected the same, 2 crash the same, the rest compile the
same (a few modulo location order).

**Where the corpus's time is** (same run; CPU seconds, reference → fork):

| Program | ref | fork | It is |
|---|---:|---:|---|
| `test/library/data/hash_table.k` | 290.8 | 268.8 | branch-and-bound (62% of samples on the pool), 1.6 GB |
| `test/library/numeric/float.k` | 62.9 | 66.6 | branch-and-bound |
| `test/library/data/memory/pipelined.k` | 50.7 | 53.6 | branch-and-bound 71% |
| `test/logic/decompose_sub.k` | 33.4 | 32.2 | branch-and-bound 87% |
| `test/library/control/loop.k` | 33.0 | 5.0 | was liveness |
| `test/library/data/memory/bank/schedule.k` | 29.3 | 25.7 | (profile pending) |
| `test/library/data/cache.k` | 10.8 | 1.8 | was liveness |
| `test/library/data/array.k` | 10.6 | 5.3 | was liveness + GDP |
| `test/library/data/string.k` | 8.8 | 8.8 | the scheduler, 97% |
| whole corpus (2417) | 736 | 645 | |

One program is 40% of the corpus, and the search it is in was untouched by
the first two changes: the corpus total moved 12% while `cache.k` moved
5×. 2387 of the 2417 programs take under a second of CPU each (50 s
together, median 10 ms).

**A null result: compiler flags.** `-O3`, and `-O3 -flto=thin` over the
backend's own sources (`scripts/build-backend-fork.sh --build-dir … --cxx-flags
…`), three interleaved runs each of `bits.k` and `array.k`: user CPU 3.18–3.52
(`-O2`), 3.32–3.44 (`-O3`), 3.13–3.36 (LTO) for `bits.k`; 4.27–4.55, 4.27–4.46,
4.19–4.27 for `array.k`. Inside the noise. The time is in algorithms and
`std::map`s, not in what the optimiser can see. Not adopted.

## 2026-12-21 §7. Five lanes

With the harness in place the remaining hot spots are independent and in
separate files, so each went to an agent in its own worktree
(`../kgrust-be-<topic>`, branch `be/<topic>`), all sharing the recordings
and the reference cache, each bound to the same rule: a change is committed
only after `ab` over bench, corpus, the seven logic suites, library and
examples shows nothing but `same`. Each keeps a log in
`docs/backend-notes/<topic>.md`, failures included.

| Lane | Files | Target |
|---|---|---|
| scheduler | `schedule.cpp` | `ScheduleBasicBlock`: 70% of `bits.k`, 97% of `string.k` |
| bit-constant propagation | `optimize_lut.cpp`, `data_flow_work_list.*` | 36% of `array.k`; the `risc-v.k` memory suspect |
| branch-and-bound | `branch_and_bound.*`, `local_data_propagation.*`, `thread_pool.*` | `hash_table.k` (40% of the corpus), `float.k`, `pipelined.k`, `decompose_sub.k` |
| output | `verilog.cpp`, `circt_util.cpp`, the report writers | 43% of `cache.k`; per-pass verifier; MLIR threading; the location-order nondeterminism |
| IR generation | `ir.cpp`, `parse_tree.cpp`, `place.cpp`, `compiler.cpp`, `kanagawa.cpp` | `GetCallStackIndex` (11% of `array.k`); placement; fixed per-run costs; the discarded default pass |

The lead keeps `optimize.cpp`, `lower.cpp`, the harness, integration and
this journal.

## 2026-12-21 §8. The reference is not a function of its input

**The other suites, fork @ `a45ecde` against the reference**
(`scripts/backend-ab.py ab --ref target/backend-ref --new
target/backend-fork/dist/bin --suite logic-DEFAULT … --suite logic-STALL2
--suite library --suite examples --jobs 8 --allow-loc-order`, 2026-12-21):
732 programs (14 risc-v ones skipped as heavy), summed CPU 839 s → 727 s,
and **one** DIFFER: `logic-MEM2REG/MEM2REG.test_cases_27`, two memories
numbered the other way round (`memory_read_data_in_1905_0` against
`_1907_0`), 401 lines of diff, nothing but names.

**It was not the fork.** Forty runs of each library on that recording gave
one output every time — the *reference's* usual one; the differing run
could not be reproduced. A second look at the suite found the cause in
the reference itself (16 runs per library per program, 8 at a time):

| Program (`--mem-to-reg`) | reference | fork |
|---|---|---|
| `loop_test_cases_1` | 12 × `f77cff3e`, 4 × `7a152cd1` | 8 × `7a152cd1`, 6 × `f77cff3e`, 1 × `0beff662`, 1 × `3b87a454` |
| `test_cases_38` | 15 × `0b118ba7`, 1 × `186baa2c` | 13 × `0b118ba7`, 3 × `186baa2c` |
| `test_cases_27` | 16 × `bfdd1cb6` | 16 × `bfdd1cb6` |

`GlobalDataPropagation` (`lower.cpp`) keys its definition maps by
`BasicBlock*` — `std::map<BasicBlock*, DefinitionMap>`, and
`DefinitionMapRecord::operator<` compares block addresses — and allocates
memories and registers while it walks them. The numbering in the output is
therefore the order of heap addresses, which depends on what the thread
pool's workers allocated before. Upstream has this; nobody saw it because
`--mem-to-reg` is one of seven logic-suite configurations and the builds
are not compared byte for byte upstream. The audit's "output is
deterministic" (ten runs of four programs at default options) holds for
default options only. The backend has 75 containers keyed by a block,
function or operation pointer (`grep` of `std::map<BasicBlock*` and
friends); this is the first whose order was *seen* to reach the output.

**What it means for grading.** A single reference run is not the
reference. Two answers, both now in place:

1. `ab --variants N` (`c065feb`): on a DIFFER the reference is run up to
   N more times, each kept; new's output counts as `same-as-a-ref-run` if
   the reference itself produces it, and stays DIFFER otherwise. Weaker
   than identity — it shows membership in a set seen so far — so:
2. **A determinised oracle.** `KG_BACKEND_STABLE_ORDER=1` (`fa508c2`,
   `backend/cpp/kg_switches.h`) orders those records by the block's
   creation index (`_indexWithinFunction`) instead. The pristine import
   plus only that commit is built at `target/backend-pristine-stable`
   (`git archive f6541b5 backend/cpp`, the commit's diff applied, the
   fork's CMake). Under the switch: the oracle against itself over
   `logic-MEM2REG` is `same` (modulo location order) with no retries, 16
   of 16 repeated runs of the three programs above agree, and the fork
   against the oracle is 96 of 96. An optimisation is graded both ways:
   against the true reference with `--variants`, and against the oracle
   under the switch with none.

Without the switch the fork does what upstream does (address order): the
default stays byte-for-byte upstream's usual output. With it, three of
the 96 MEM2REG programs come out as one of upstream's *rarer* outputs or a
new numbering (`test_cases_27`: `04d8e1f3`, never seen from upstream) —
which is why it is a switch, and why turning it on by default is the
maintainer's call. **Recommendation: on by default once the fork is the
backend; a build that is not reproducible cannot be cached or diffed.**

**Rule adopted for the fork**: behaviour upstream does not have goes behind
a named switch in `kg_switches.h`, read once from the environment, off by
default; with none set the output is upstream's. The harness folds every
`KG_BACKEND_*` variable into its cache tag, so a run under a switch is
never served as a run without it.

**Harness report** (the agent that wrote `backend-ab.py`, summarised):
recording everything takes 53 s; corpus 3270 programs → 2422 recordings
(834 rejected by the frontend as expected, 12 whole files that need flags,
2 declined), 1885 of the compiled corpus programs write no files (their
grade is exit code and streams), 286 write RTL; the logic and library
flags are parsed from upstream's `test_helper.cmake` at run time;
differences from upstream's own runs: absolute source paths, a private
cwd, `--output out/`. Mutation proof: a one-byte change to the generated
header string was reported for all 286 programs that contain it and no
other. Open: `--keep` is a no-op; the heavy rule (`risc[-_]?v` anywhere)
also skips nine light corpus files under `library/processor/risc_v/`;
Linux untested; `target/backend-ab/out` grows without bound (8.4 GB).
An internal error prints its own stack, frame by frame with the library's
path: `5cc0d15` drops the frames (the heading and the file name stay), the
last piece of build identity in the compared streams.

**The end-to-end picture for small programs** (`target/release/kanagawa`,
fork library, 2026-12-21): a 17-line class compiles in **0.12–0.14 s**
wall, frontend, worker start and backend together; `kg check` of the same
file is 0.11 s. The fixed cost is not where the time is. Frontend alone
(`KG_RECORDING_ONLY=1`, `--optimize=2`): `cache.k` 0.65 s / 125 MB,
`bits.k` 0.53 s, `array.k` 2.07 s / 374 MB (12 MB recording), `float.k`
1.99 s, `hash_table.k` 2.50 s / 580 MB. Against the fork's backend that
is already a third of `cache.k` and of `array.k`: once the backend's hot
spots are gone the frontend's walk is the next thing to measure, which it
was not when the backend took 10 s.

## 2026-12-21 §9. What the lead's lane had left, and the end-to-end cache

**A correction to §8's table**: 96 more reference runs of
`loop_test_cases_1` gave 66 × `f77cff3e`, 29 × `7a152cd1` and 1 ×
`3b87a454` — the fork's "own" variant is the reference's too, at about one
run in a hundred. `0beff662` has not been seen from the reference in 112
runs; by construction (the same code, another heap) it is one more
permutation, but that is an argument, not an observation.

**Any change in allocation moves the address order.** The IR-generation
lane reported it first: a memo in `GetCallStackIndex` that allocates
nothing — it only stops building temporaries — flipped four MEM2REG
programs (`test_cases_27`, `_10`, `_41`, `_slow`) to an output the
reference did not produce in 13 runs. A debug print showed why: one
function's definition maps iterate blocks `0 2 1 3` on the base build and
`0 1 2 3` with the memo. So against the true reference **no** optimised
build can stay byte-identical under `--mem-to-reg`; identity there is
defined against the determinised oracle (§8), and it holds. What the
stable order changes relative to the reference's usual output, measured
over the suite (oracle under the switch against the reference, comments
aside): three programs of 96 differ, six files; in five of them the
multiset of lines is equal once every number is blanked (a renumbering of
memories, registers and the hashes derived from them), and in
`test_cases_slow` two FIFO payloads also list the same four fields in
another order (`{16'h0, history, threadId, x}` against `{history, 16'h0,
threadId, x}`) — the layout follows register numbers on both ends.
**Decision: the stable order becomes the fork's default at integration**
(`KG_BACKEND_STABLE_ORDER=0` gives upstream's address order back). An
allocator-dependent default would differ from the reference just as
often and be unreproducible as well.

**The default pass is not a 2× lever.** `Codegen` compiles every program
at least twice: a "default pass" over the global scope whose output is
discarded, then one pass per exported class. Timed apart (an instrumented
scratch build, `target/scratch/exp-src`, not committed): `array.k` 0.096 s
of 4.67 s, `cache.k` 0.005 of 1.59, `bits.k` 0.012 of 3.66, `float.k`
0.065 of 14.0. For a test program everything hangs off the exported test
runner, so the default pass has nothing to do. Two things to remember all
the same: every step timer is a *sum over passes*, and a design with
several exported classes pays the whole middle-end once per class,
sequentially — passes that share nothing but the parse tree, and so a
candidate for one process each.

**The optimiser's driver hides nothing** (same instrumented build, a lap
timer at every statement of `OptimizeScheduleAndPipeline` and around the
driver's own bookkeeping in `Optimize`): the location assertions it
re-runs between passes cost under a millisecond, the control-flow graph it
rebuilds per sweep 0.01–0.03 s, the pass table nothing; the per-function
passes account for the driver's time to within 1%, and all but
`BitConstantPropagation` are under 0.05 s each on the four benchmarks
(`float.k`: `PackLuts` 0.18, `FixupLutOps` 0.09). **Abandoned before it
was written**: the plan to skip confirming sweeps by tracking what each
function's passes read. It would have saved hundredths of a second at the
price of a dependency argument over twenty-three passes.

**Parked, unmeasured**: `SelectIndexPropagation` builds a `std::map` memo
per select operand (7.7% of `schedule.k`'s samples, most of it
`SafeInsert`). A reused hash table in its place gave identical output and
user time 26.05/25.49 s → 26.08/25.01 s over two interleaved pairs with
five agents loading the machine — no signal. The patch is
`target/scratch/sip/select-index-hash.patch`; it is to be measured on a
quiet machine and committed only if it shows.

**The two programs that crash the reference** (`syntax::memory::17` and
`::18`, an ECC memory of arrays under `--target-device=mock`, both
`expected:0`): `EXC_BAD_ACCESS` at address 8 in
`VerilogCompiler::InstantiateMemoriesCIRCT`, `verilog.cpp:2788` →
`addOutputPort("ecc_status_out_…", memoryDataEccStatus)` at 1805 with
`memoryDataEccStatus` a null `mlir::Value`: the path taken never assigned
it. (From the system's crash report; `lldb` does not attach here.) Left
alone until the output lane's work is in: the fix changes a crash into
either RTL or a diagnostic, and which is right needs the mock device's
ECC semantics.

**The end-to-end lever that already exists.** `kg-ptbridge`'s cache
(`KG_BACKEND_CACHE`, written for the gates) keys a backend run by the
whole recording and the library, and restores streams and files on a hit.
Through the compat binary with the fork (2026-12-21): `array.k` 8.70 s
cold, **1.21–1.51 s** warm, output restored after an `rm`; `cache.k`
1.89 s cold, **0.24–0.28 s** warm. A warm build is the frontend's walk
and nothing else. It is not on for `kg build` by default, and before it
could be its key needed the fork's switches: `496e4aa` adds them to the
entry's header (mutation-proven; an entry per switch setting, checked by
hand). **Recommendation for the plan**: `kg build` turns the cache on by
default in a per-user directory with a size cap; the cap and eviction are
the missing pieces, not the mechanism.

**Tooling notes.** macOS `sample` blocks when another `sample` is running
— two agents profiling at once hang each other; one at a time. Each
`crash-same` run leaves a report in `~/Library/Logs/DiagnosticReports`.

## 2026-12-21 §10. risc-v, and the sweeps that change nothing

**`risc-v.k`** (`ab --suite bench-heavy --heavy`, the audit's command with
`--define=mask#0x1FFF`; the machine loaded by five agents, so the times
are rough): the reference 356 s wall and 5.3 GB peak, the fork at
`b2841a7f` 279 s and 5.0 GB; **same**, 22 files, modulo location order.
Where the reference's time is: `BitConstantPropagation` 184 s,
`ScheduleBasicBlock` 103 s, `LocalDataPropagation` 31 s, `Write Output`
7 s, the dead-code pair 12.5 s (6.4 s in the fork). One basic block has
14,303 operations. The liveness rewrite is not what risc-v needed; the
two passes still in the lanes are 80% of it. The twenty small passes of
the driver come to about 25 s together (`ValidateIR` 4.8, which rebuilds
a control-flow graph, a program-wide set of return sites and a whole
set-based liveness per call just to compare one block's live-in).

(Found on the way: risc-v's scheduling-limit warning has no newline, the
timing table's heading lands on the same line, and the harness compared
the timings. `887d7d7` strips a heading that ends a line. And
`KG_AB_STATE` gives a long run its own state directory, so it does
not hold the lock a short one needs.)

**Sweeps that change nothing: measured, designed, not built.** §9 said
the driver hides no cost of its own. What it does is *call* too much.
Counted in the instrumented scratch build (the four benchmarks):

| | `array.k` | `cache.k` | `bits.k` | `float.k` |
|---|---|---|---|---|
| outer iterations (5 phases) | 16 | 15 | 16 | 14 |
| function sweeps: with progress / confirming | 40 / 77 | 63 / 210 | 55 / 77 | 277 / 396 |
| share of sweep time in confirming sweeps | 46% | 70% | 38% | 51% |
| `BitConstantPropagation` time in calls returning false | 78% | 94% | 72% | 84% |
| pass runs skipped by rule A / all runs | 583 / 2494 | 1255 / 5848 | 451 / 2830 | 2733 / 14324 |
| pass runs rule B would skip | 1273 | 3865 | 1221 | 6056 |
| `BitConstantPropagation` time rule B would skip | 33% | 29% | 28% | 45% |

- **Rule A** (prototyped in the scratch build, output unchanged on the
  four): one counter for the whole program, bumped whenever any pass
  returns true; a pass that returned false at the current count is not
  called again until the count moves (per function, per pass, per
  configuration of the pass — `PackLuts` by phase, CSE by `allowLutCSE`).
  Sound if "returns false" means "changed nothing, anywhere" and passes
  are deterministic. It skips 16–23% of pass runs: most confirming sweeps
  are forced by a change in *another* function.
- **Rule B** (counted only): the same per function — a function's passes
  re-run only when that function changed or a global pass did. 42–66% of
  pass runs. In these four programs no pass ever returned true in a call
  rule B would have skipped, i.e. a change in one function never enabled
  a change in another without a global pass in between; that is four
  programs, not a proof.

**Not built, and why.** Rule A needs "false ⇒ nothing changed" for all
twenty-three passes — a pass that allocates a register and then gives up
would renumber everything after it if its second call were skipped — and
rule B needs, on top, the list of everything each pass reads outside its
own function (register table entries, callee live-ins, globals). Both are
audits, and a `KG_BACKEND_CHECK` mode (run the skipped call anyway,
compare the serialised program before and after) can only support them.
The gain is second-order next to the lanes' work: a third of
`BitConstantPropagation` after that pass itself has been made several
times faster. It is the first thing to revisit once the lanes are in,
starting with `BitConstantPropagation` alone (the only pass where the
calls are expensive), for which the question "what does it read outside
the function" has been put to its lane.

## 2026-12-21 §11. The IR-generation lane (in)

Branch `be/irgen`, nine commits and its notes
([`backend-notes/ir-generation.md`](backend-notes/ir-generation.md)); all
cherry-picked onto the integration branch without conflict. Each was
graded by its agent over every suite (MEM2REG against the oracle), and
again here after integration.

| Change | Measured (its agent's numbers) |
|---|---|
| `IRContext::GetCallStackIndex` answered once per pushed function instance (a slot in `PushPopFunctionInstance`; no allocation) | `array.k` Generate IR 0.938 → 0.374 s |
| `Placement::Run`'s pairwise loop in blocks of eight rows, every accumulator seeing upstream's sequence of float operations | `cache.k` Virtual Placement 0.207 → 0.043 s; both libraries loaded side by side on 432 random graphs: bit-identical |
| The library exports only its C API (an exported-symbols list generated by CMake from the `API` declarations; macOS) | loading it 59.6 M → 14.4 M instructions; a trivial program −32% cycles |
| `TryLookupFunctionByName` without copying names; `CallStack` over a vector; 119 `push_back(std::move(op))`; Enumerate's recursion check on a shared parent chain | 61.81 → 60.94 G instructions on `array.k`, together |
| `KG_BACKEND_TIMING=1` / `=instructions`: a per-module report on stderr, wall or retired instructions | the tool the rest was measured with |

**What it measured for the plan.** Over every suite but `hash_table.k`
and risc-v (3,146 programs, 1,087 export modules, 1,011 s): before
`Codegen` 3.6%, the front (type check and friends) 0.8%, **the default
pass 0.9%**, the export modules 89% — Lowering 651 s (scheduler 245,
`LocalDataPropagation` 164, `BitConstantPropagation` 138) and Write
Output 257 s. Its own stages were 8% of the total. A trivial program is
≈116 M instructions, of which 59 M was `dyld` binding 27,850 exported
symbols — the one fixed cost worth taking, and taken.

**The default pass stays.** It is the only backend check for a program
with no exported class, its diagnostics come first, and what survives
`Reset()` after it (type caches, their creation order, the heap) reaches
later passes. Under 1% of the time; not touched.

**Failures, from its notes**: a hash-map memo for `GetCallStackIndex`
flipped MEM2REG programs (how the address-order hazard of §9 was found;
the slot memo replaced it); a placement test compiled outside the library
inlined differently and proved nothing (replaced by the side-by-side
`dlopen` harness); `-dead_strip` bought 1 M instructions, not taken;
three copies in Enumerate at ≤5% each, measured and left.

**Hazards it leaves**, to keep in mind: the export list is parsed from
`API <type> <Name>(` lines — an API function declared in another form
would be missing at `dlsym` time (a declared-but-undefined one fails the
link, which is how `ParseStages` was found); placement's exactness relies
on the compiler contracting the scalar and the vector code alike, so a
change of flags or platform re-runs its harness; Linux has no
version-script equivalent of the export list yet.

## 2026-12-21 §12. The output lane (in)

Branch `be/circt`, four commits and its notes
([`backend-notes/output-stage.md`](backend-notes/output-stage.md)).

| Change | Measured (its agent's interleaved medians) |
|---|---|
| The CIRCT pass manager verifies once after the pipeline instead of after every pass (`KG_BACKEND_VERIFY=1` restores upstream's); upstream's two checks of our own IR before lowering kept | Write Output `float.k` 3.06 → 2.31 s, `array.k` 1.16 → 0.65 s, `cache.k` 0.74 → 0.58 s |
| Source locations memoised per (file, line, column, call stack) while one program's MLIR is written | building the basic blocks' MLIR: `float.k` 1.19 → 0.10 s |
| JSON appended into one string, values moved into their parents (35 sites); a standalone equivalence test over 1.2 M random documents, two planted bugs caught | JSON `float.k` 0.27 → 0.025 s; the path-length report 0.15 → 0.03 s |
| Output-stage timers and MLIR's per-pass report behind `KG_BACKEND_TIMING` | — |

On `cache.k` the output stage fell from 1,947 samples to 639; about 80% of
what remains is CIRCT's own pass pipeline (canonicalizer, CSE, LowerComb,
LowerSeqToSV; `kanagawa::PathOp::canonicalize` → `lookupInnerSym` alone is
8%), which is not ours to change without a policy on patching CIRCT.

**The one behavioural edge**: a CIRCT pass that itself produces invalid IR
was caught at that pass upstream; now it is caught at the end of the
pipeline (same message), or a later pass may crash first. Injected
invalid IR of our own gives identical exit code, streams and files either
way. No program in any suite reaches the path.

**The location-order nondeterminism, explained.** CIRCT's
`ExportVerilog.cpp` (pinned `d8bbbc6e`): `compareLocsImpl(FileLineColLoc)`
returns 1, never 0, for equal locations, and the call-site comparison
returns as soon as the callees differ — so two call-site chains with the
same innermost location are each "greater" than the other. `qsort` under
an inconsistent comparator leaves the input order, and the input order is
the pointer-hash order of a `SmallPtrSet`. Our call-stack locations have
exactly that shape. It cannot be fixed on our side and stay
byte-compatible with a reference that has it; the fix is two lines in
CIRCT (return 0 for equal columns; `if (lhs == rhs) return 0;` first), or
a patched copy of that one file compiled into our library ahead of the
archive's — and the same patch in the oracle. Until then the harness
keeps `--allow-loc-order`.

**Failures, from its notes**: replacing upstream's two pre-lowering
checks by one quiet verify changed the SSA numbers in a failing
pipeline's dump (`%20684` for `%19068`) — kept as upstream has them; a
timing hook derived from an MLIR class does not link (LLVM without RTTI,
the backend with) — MLIR's own timing manager used instead; **MLIR
threading is exact and not landed**: ExportVerilog in a threaded second
pass manager gave no difference in two full runs, but `float.k` went
1.38 → 1.21 s once and 1.30 → 1.46 s over five later interleaved runs,
with more CPU, and threading the whole pipeline hurts small programs
(patch kept at `target/scratch/threaded-export.patch` in its worktree, to
be re-measured on a quiet machine).

## 2026-12-21 §13. The bit-constant-propagation lane (in)

Branch `be/bcp`, four commits; notes in
[`backend-notes/bit-constant-propagation.md`](backend-notes/bit-constant-propagation.md)
(the log, the order proof, the hazards) and
[`backend-notes/bcp.md`](backend-notes/bcp.md) (what the pass reads and
leaves behind).

| Change | The pass's own timer (its agent's `bench --runs 3`) |
|---|---|
| `BitConstantPropagation` on its own solver: dense register numbering, known/value bit masks, per-edge renaming as data, a work list; upstream's kept verbatim as `BitConstantPropagationReference` | `array.k` 1.621 → 0.119 s, `cache.k` 0.186 → 0.017, `bits.k` 0.388 → 0.077, `float.k` 0.397 → 0.100 |
| A plan cache: each operation lowered to a LUT once per call | `array.k` 0.120 → 0.062 s, `bits.k` 0.169 → 0.076 |
| `CombineLuts` keeps its tables in scratch until the merge stands | memory only: `float.k` peak footprint 1,074–1,097 → 999–1,025 MB |
| `FixupLutOps` and lowering decide the usual case without allocating | `FixupLutOps` `array.k` 0.032 → 0.003 s; the pass again `array.k` 0.064 → 0.049 |

**risc-v.k**: the pass that was 184 s of the reference's 356 s is **about
1–1.6 s** (one replay each, by its agent; identity is checked on the
integrated build, below).

**How it is graded beyond `ab`**: `KG_BACKEND_BCP=check` runs both
solvers and fails if any block's map differs — every suite but MEM2REG,
3,049 programs and the benchmarks, no failure (run on the plan-cache
commit; the two after it do not touch the analysis).
`KG_BACKEND_BCP=reference` selects upstream's.

**Outside its files, additive**: `ControlFlowGraph::GetRenamingToSuccessor`
(both graph classes), and one assertion helper in
`data_flow_work_list.h`; the generic `DataFlowAnalysis<T>` and its pop
order are untouched.

**Did not work or did not pay**: reverse post-order did not reduce visits
(the graphs have cycles) — the whole gain is the representation; the
plan cache costs 5–10 MB of peak memory on small programs, and its
remedy (a packed plan pool, 12–16 bytes per LUT bit for 64) is drafted
and ungraded (`target/scratch/plan-packed.patch` in its worktree); the
`CombineLuts` change saves memory, not time.

**Hazards it leaves**: upstream's solver depends on allocator order in
three corners (its notes §5c; no suite reaches one as far as check mode
can tell); the new solver's fallback to the reference (`Supported() ==
false`) never fired in 1,085 counted calls, so it is untested; an
`Operation` copy shares its LUT table pointer and two passes write
tables in place, which the plan cache is written around.

**On the driver skip of §10**: its answer is that "the function has not
changed since the pass last returned false" is *not* sufficient — the
control-flow graph the pass is handed is a snapshot from the top of the
sweep. And the prize has shrunk with the pass: a third of what is left is
20–30 ms a benchmark, 0.3–0.5 s on risc-v. The skip stays unbuilt.

## 2026-12-21 §14. The branch-and-bound lane (in), and risc-v at 25 seconds

Branch `be/bnb`, four commits; notes in
[`backend-notes/branch-and-bound.md`](backend-notes/branch-and-bound.md).

| Change | Measured (its agent's numbers) |
|---|---|
| `OptimizePropagations` hands its cost model to the search as tables; a grouped search replays upstream's iteration for iteration; upstream's kept as fallback and oracle (`KG_BACKEND_BNB=reference\|check\|verify`) | `float.k`: `LocalDataPropagation` 15.53 → 0.245 s, CPU 70.5 → 8.2 s, peak RSS 1,892 → 941 MB; all suites 1,432 → 470 s CPU |
| Vectors the next iteration would filter are counted, not stored; 16-vector block summaries skip untouched blocks | `hash_table.k` 12.60 → 7.97 s CPU |
| Bounds of new vectors written in place (repairs the 35–70 MB the previous commit cost) | `float.k` peak footprint 831–858 → 763–782 MB |
| A differential self-test (`scripts/backend-bnb-selftest.py`), and the check modes compare every iteration's work-list size and lowest bounds | 1,500 generated problems, 10,038 searches (1,650 over the cap), 32,510 iterations compared, none differing |

Single replays, user CPU, reference → now: `hash_table.k` **321 → 6.6 s**,
`memory/pipelined.k` 54 → 5.5 s, `decompose_sub.k` 33.7 → 0.55 s. Over
all 3,149 recordings the pass is now 6.2 s of 568 s — from about two
thirds of all backend CPU to 1.1%. The work-list cap, which decides the
hardware when a search exceeds it, is replayed exactly: 310 searches go
over it in the suites and all agree.

**Not proven, by its own account**: `KG_BACKEND_BNB=check` was never run
over the whole corpus (the `ab` gate proves outputs; the check would prove
the course of every search); the self-test's mutation run is half done —
6 of 12 mutants run, 5 caught, and the survivor (values above 65,535 kept
in 16 bits) shows the `uint32_t` threshold is not exercised by any
generated problem; one earlier mutant (`>` for `>=` in block skipping) was
not re-run against the final form. **These are the first things to
finish in this lane.**

**Dropped**: reusing work across the retries after a capped search (exact
only for the first retry, by reading); a scratch array for new bounds
(35–70 MB); heap or bucket indexes, threads for the bound phase, a
division-free cost, prefix-shared storage (reasons in its notes §7).

**Hazards**: a new exported symbol `KgLocalDataPropagationSelfTest`
without the `API` macro; upstream's `IntegerBranchAndBoundImpl` gained a
defaulted observer parameter; upstream divides by zero if a device sets a
FIFO alignment to 0 (left, and the grouped search steps aside there).

**risc-v.k on the integration of everything so far** (four lanes complete
and the scheduler's first two commits; `ab --suite bench-heavy --heavy`):
reference 356 s and 5.26 GB → **25.3 s and 2.81 GB**, the same 22 files
modulo location order. What is left: Write Output 3.7 s,
`ScheduleBasicBlock` 2.2, `ValidateIR` 2.0, `RemoveDeadOperations` 1.9,
Generate IR 1.4, `ConstantPropagation` 1.3, `KillMoves` 1.2,
`RemoveUnusedGlobals` 1.1, `BitConstantPropagation` 0.8 — and about 7 s
of Lowering under no timer at all. With the three big passes gone the
driver's small passes *are* the profile.

**The integrated snapshot's grade** (`scripts/backend-verify.sh`, before
the scheduler's and the search's last commits): leg 1, 3,053 programs,
2,759 same, 34 same modulo location order, 260 failed the same (258
rejected, 2 crash in both), **0 differ**; leg 2, MEM2REG against the
oracle, 96 of 96; leg 3, one MEM2REG program (`test_cases_slow`) numbered
otherwise than the reference did in 13 runs. Summed CPU over leg 1:
**1,468 s → 242 s**; peak RSS 2.69 → 1.39 GB; the whole leg replays in
49 s on 8 jobs.

## 2026-12-21 §15. The scheduler lane (in)

Branch `be/scheduler`, three commits, all in `schedule.cpp`; notes in
[`backend-notes/scheduler.md`](backend-notes/scheduler.md) (how upstream's
scheduler works, the exactness argument, the workload's statistics).

| Change | `ScheduleBasicBlock` timer (its agent's interleaved medians) |
|---|---|
| The delay candidates ranked on keys computed once (same `std::sort`, same initial order, same comparisons) | the ranking alone: `bits.k` 2.0 → 0.25 ms — never a hot spot; a tidy-up |
| `ConstraintScheduler` rewritten: dense arrays, typed constraints, the placement order computed once, **retiming trials evaluated incrementally**, with an exact fallback to complete passes | `bits.k` 2.75 → 0.36 s, `array.k` 0.47 → 0.088, `cache.k` 0.092 → 0.015; risc-v 103 s (reference) → 2.81 s |
| Incremental mode: implied offset constraints dropped, the rest kept as a per-node maximum | `bits.k` 0.401 → 0.091 s, `array.k` 0.141 → 0.028 — about 30× and 17× against the branch's start |

**How it was proven beyond `ab`**: three switches, each swept over every
suite against the library's own plain runs with no difference and no
abort — `KG_BACKEND_SCHED_VERIFY=1` (every trial checked against a
complete pass and `ScoreSchedule`), `KG_BACKEND_SCHED_INJECT=3` (every
third trial abandoned part-way, forcing the fallback),
`KG_BACKEND_SCHED_FULL=1` (never incremental). (Renamed from `KG_SCHED_*`
at integration, so that the harness and the build cache key on them.)

**What the workload looks like** (its counters): a trial's cone is a
quarter to 60% of the block; almost all constraint work was plain offset
constraints, because a stage barrier constrains every operation before it
against every one after (`bits.k`: 63,175 barrier constraints for 3,283
data constraints) — hence the third commit. And **99.7–100% of the
remaining node evaluations are in trials that end with more stages than
the limit and are rejected.**

**Measured and not done — the one order of magnitude left here**: a
longest-path bound detects every such trial at its first or second node.
Skipping the rest is not exact without a proof that the remainder of the
trial cannot fail inside an atomic block, because a failure relaxes
parameters that persist into later trials. Nearly every node feeds one
that can fail, so partial skipping saves 0.2–12%.

**Other failures**: the first verify sweep aborted on two programs — a
false positive in the verifier (upstream re-assigns `SourceOperand(1)` to
a removed predicate on every pass and each was counted as a change),
fixed before the commit; a path that recomputed an offset maximum when
its deciding source moved earlier was written and removed (0 of 62 M
pushes take it on the five heaviest programs; the trial falls back
instead, which fault injection exercises).

**Hazards it reports, both upstream's**: data constraints are added by
iterating a `std::map<const Operation*, std::set<const Operation*>>`, so
the order in which nodes that become ready together are placed follows
heap addresses — in principle it can change a stage; no run needed
`--variants` to explain a difference, so no program is known where it
bites. **This is the second address-order site, and unlike the first it
has no stable order yet.** In a release build a cyclic constraint graph
is scheduled silently with nodes dropped (the check is an `assert`).
And: `BitConstantPropagation`'s *timer* was bimodal on `array.k` in every
library including the reference (3.0, 18.2, 38.2 s in three runs under
load, identical outputs) — wall-clock under load says nothing.

## 2026-12-21 §16. The round, integrated: what it measures, what is not proven

**Integration.** The five lanes' commits were cherry-picked onto one
branch in the order they finished — none conflicted, the lanes having
kept to their files — graded as snapshots along the way (after four
lanes' first commits; after the stable order became the default; on the
final tree), and fast-forwarded into `backend-perf`. Three things were
the lead's to fix at the seam:

- **The stable order is the default** (`KG_BACKEND_STABLE_ORDER=0` for
  upstream's). The oracle's patch carries the same header. With it on,
  leg 3 of the protocol reads: of the 96 MEM2REG programs one
  (`test_cases_slow`) is numbered otherwise than the reference numbered
  it in 13 runs; the rest are the reference's usual output or one of its
  rarer ones.
- **Two lanes met badly**: the IR-generation lane's export list (only
  `API` declarations leave the library) hid the search lane's self-test
  symbol, so `backend-bnb-selftest.py` failed on the integrated library
  though each lane was green alone. The declaration got `API`; the header
  joined the scanned list.
- **The scheduler's switches were outside the cache key** (`KG_SCHED_*`):
  renamed `KG_BACKEND_SCHED_*`.

**The grade of the final tree** (`scripts/backend-verify.sh --jobs 10`,
library `target/backend-final`): leg 1, 3,053 programs — 2,759 same, 34
same modulo location order, 260 failing the same (258 rejected, 2
crashing in both), **0 differ**; leg 2, 93 same and 3 modulo location
order, of 96; leg 3 as above. `risc-v.k`: same modulo location order.
The search self-test: 2,000 problems, 0 failed.

**The numbers** (quiet machine, the reference and the fork fresh in one
session; the commands are in
[`plans/backend-performance.md`](plans/backend-performance.md) §1):

| | Reference | Fork | |
|---|---|---|---|
| `cache.k`, backend (median of 5) | 4.98 s | 0.97 s | 5.1× |
| `bits.k` | 3.50 s | 0.61 s | 5.7× |
| `array.k` | 9.36 s | 1.78 s | 5.3× |
| `float.k` (CPU 60.4 → 3.1 s; RSS 1,860 → 816 MB) | 14.07 s | 3.04 s | 4.6× |
| `risc-v.k` (RSS 5.31 → 2.90 GB) | 172 s | 18.8 s | 9.2× |
| 3,053 programs, summed CPU | 1,370 s | 196 s | 7.0× |
| `hash_table.k`, end to end | 127.4 s | 5.12 s | 24.9× |
| `array.k`, end to end (frontend alone 0.76 s) | 10.20 s | 2.45 s | 4.2× |

(The reference's `cache.k` read 8.8–9.5 s in the audit and in this
journal's §3: its liveness pass costs 2–3× more or less depending on the
heap. 4.98 s is today's median; the fork's 0.97 s does not move.)

**What the fork's profile is now**: Write Output is the largest stage of
every benchmark (CIRCT's own passes, mostly); the frontend's walk is
20–30% of an end-to-end build and all of a cached one; on risc-v twenty
small optimiser passes and 7 s of untimed Lowering are most of what is
left. None of the passes this round set out to fix is in the top three
of any program any more.

**Not proven, in one place:**

1. The repository's gates were not run against the fork (they write in
   the primary checkout). The replay is a strong grade — the backend's
   whole input, byte for byte, 3,173 recordings — but it is this work's
   own harness.
2. Linux: not built, not run.
3. `KG_BACKEND_BNB=check` never ran corpus-wide; `KG_BACKEND_BCP=check`
   and the scheduler's three sweeps ran on their lanes' trees, not the
   integrated one. The search self-test's mutation run is half finished
   with one survivor.
4. The fallbacks that never fire (`Supported() == false` in the bit
   solver; the scheduler's is exercised only by injection).
5. Every program outside the suites. The grade is over what the gates
   compile; a design that takes a path none of them takes is graded by
   the arguments in the lanes' notes and by nothing else.
6. The second address-order site (the scheduler's constraint map) has no
   stable order; no program is known where it shows.
7. `SelectIndexPropagation`'s memo patch (§9) is still unmeasured.

**What the agents' reports had in common**, for whoever runs the next
round: every lane's largest gain was a change of representation (dense
indices and bit masks for `std::map`s and `std::set`s), not of
algorithm or of parallelism; every lane kept upstream's implementation
callable as an oracle and found at least one bug in its own first
version with it; wall-clock under load was useless and per-pass timers,
instruction counts and compile-time counters were what they measured
with; `sample` and `lldb` do not work on this machine while another is
attached.

## 2026-12-21 §17. An audit of this record

The maintainer asked whether the record is complete: what was done, where
it is, what works, what does not, what is next. Read against the session,
it was not. What was missing, and where it is now:

| Missing | Now |
|---|---|
| **Where things are.** Nothing said which paths are committed, which exist only under `target/`, or that six worktrees and their six local branches were left behind | plan §8 |
| **How to reproduce a number from a fresh worktree** — the commands were spread over §2, §6, §8 and §10, and `KG_LLVM_BUILD` and the end-to-end command were in no entry | plan §8 |
| **The unlanded patches existed only under `target/scratch/`** of four worktrees, where a `cargo clean` deletes them | `backend/parked/`, each with what it does and why it is not in; all four apply to the branch head |
| **The measuring build's source** (§9–§10: lap timers, sweep counters, the `KG_EXP_SKIP` experiment) was never committed | `backend/parked/driver-instrumentation.patch`; applies at `627a435`, for measuring only |
| **The decisions that are the maintainer's** were in the report to them and in no file | plan §7 |
| **The workspace's tests had not been run on the branch**, and §16's list of what is not proven did not say so | run, below |

**The Rust side, now run** (the branch changes four Rust files:
`kg-ptbridge`'s `cache.rs` and `isolate.rs`, `xtask`'s `main.rs` and
`ptrace.rs`): `KANAGAWA_ROOT=<the primary checkout's reference> cargo
test --workspace --profile quick` — 45 test binaries, 2,136 passed, 0
failed, 2 ignored; `cargo clippy --profile quick -p kg-ptbridge -p xtask
-- -D warnings` clean. (Without `KANAGAWA_ROOT` the workspace does not
build in a worktree whose submodule is not initialised: `kg-ptrace`'s
build script wants the reference's headers. `scripts/worktree.sh link`
was not run in this worktree; the harness was given its paths by hand.)
Clippy over the whole workspace, `scripts/ci.sh` and every gate remain
not run.

**Still true after the audit, so that nobody reads more into "complete"
than is there:**

- The lanes' notes are their agents' own accounts. The lead read each
  one's report, cherry-picked its commits and graded the result; it did
  not re-derive every number in them. The numbers in the plan's §1 and in
  §16 above are the lead's, from the final tree.
- This journal has no entry in `docs/journal.md`, and
  `docs/known-divergences.md` has no entry for the stable order; both
  wait on the decisions of the plan's §7.
- Two leftovers are in no committed file because they are scratch in a
  lane's worktree: the search lane's half-finished mutant script, and
  each lane's temporary timer builds. The notes say what they measured.

---

## 2026-12-21 §18. The proof gaps, closed

§16 listed what was not proven. This entry takes the list in order. No
optimisation landed in it; the fork's C++ changed only in its self-test.

**1. The repository's gates, against the fork: green.** Two things in the
plan's recipe would have made that sentence worthless or impossible:

- **`KG_BACKEND_DIR` does not choose what the gates grade.** `backend`,
  `output`, `repoint` and `cli` override it with the reference build's
  library, so the recipe would have graded upstream against itself and
  read green. `KG_GATES_BACKEND_DIR` names the library now, and each of
  the four prints its path and hash (`4cf4fed`).
- **Every documented way to run them from a worktree writes in the primary
  checkout** (`--snapshot`, `worktree.sh link`: the lock, the stores). So
  they ran in a standalone clone, which is its own primary checkout (the
  recipe is the plan's §8), with its own reference compiler, oracle and
  recordings (`cargo xtask ptrace`: 3,270 programs, 303 s).

The first run was red, and both reds were real:

| Red | Cause | Fixed in |
|---|---|---|
| `lint`, `env-verdict` 0 → 3 | round 1's recording hooks read the environment inside `kg-ptbridge` | `db4db83`: read at the front door, and tested for the first time (3 mutants, caught) |
| `backend`, `repoint`, `cli`: could not build the binary they grade | `xtask` started the pinned cargo, whose `rustc` was rustup's default (1.99.1) for registry crates; only a cold tree shows it | `17b2427` |

The second (`scripts/gates.sh`, tree `217d798`, 1,125 s): **every stage ok,
every ratchet +N / -0.** `backend` 3,268 agree, 2 declined; `output` 269 of
274 identical modulo locations, and the other 5 are programs the reference
itself did not finish; `repoint` 72/72; `cli` 25/25; `ptdiff` 2,422. The one
item gained is `risc-v.k` in `backend`: the baseline books a crash because
upstream's library passes the gate's memory budget, and the fork does not.
Not blessed: the baseline describes `main`, which does not have the fork.

**2. The check modes, all of them, on the final tree.** The recipe here was
wrong too. With the switch in the environment both sides run under it, a
check that fails fails twice, and the verdict is `both-failed-same`: green.
On a library with a planted fault the old recipe gave `2 both-failed-same`
where `--new-env` (`a6602e4`: the switch on the new side alone) gives `2
DIFFER`. Round 1's sweeps from before the switches joined the cache key
are not affected; any later one proved nothing.

`scripts/backend-check-modes.sh --jobs 10`, 3,149 programs a mode (leg 1's
suites and `logic-MEM2REG`), and `risc-v.k` alone:

| Mode | Differ | `risc-v.k` | On a library with one planted fault (54 programs) |
|---|---|---|---|
| `BNB=check` | 0 | same | 2 of 2 differ (`array.k`, `float.k`; definition order reversed) |
| `BCP=check` | 0 | same | 19 differ (one known-zero bit of a sum missed) |
| `SCHED_VERIFY=1` | 0 | same | 41 differ (readers of a moved register not re-evaluated) |
| `SCHED_FULL=1` | 0 | same | 33 differ (the same library) |
| `SCHED_INJECT=3` | 0 | same | 29 differ (an undo that keeps the path length) |

**3. The search self-test's mutants: 14 run, 13 caught, 1 equivalent** (a
dead vector in the block summary, which costs work and decides nothing).
Round 1's survivor was structural: the generator could not produce a
problem that selects a value above 65,535, so nothing tested the 32-bit
width or the overflow certificate. Four directed problems do (`e5a42bd`).

**4. Linux: not pursued** (the maintainer, 2026-12-21: not worth the
time). Nothing was built there. What it would need is in the plan's §5 A.

**5. `cargo xtask backend-identity`** (`55c3d69`): the three legs under the
heavy lock, and red unless every recording was graded. Leg 1 3,053 of
3,053, leg 2 96 of 96, leg 3 the one known program (`test_cases_slow`).

**Still not proven**: programs outside the suites, and Linux. (§16's fourth
item, the bit solver's fallback, turned out to run: §19.)

---

## 2026-12-21 §19. Is it good

The maintainer narrowed the goal: this Mac only, close the round cleanly,
be sure the optimisations are good, documented, and work with the `kg`
frontend. Identical output answers part of that. This entry is the rest.

**1. Does each commit earn its place?** The library was built at each of
the 31 commits that touch `backend/cpp` and the instructions each retires
counted (`/usr/bin/time -l`, the lower of two runs; one run for
`hash_table.k` and `risc-v.k`). Load does not move the count, though
threads and the reference's address-ordered passes do: a few per cent on
`string.k`, 2% on `risc-v.k`. Billions of instructions, at the first commit
of the fork and at the last measured (`e5a42bd`), and the commits that made
the difference:

| Program | First | Last | What moved it |
|---|---|---|---|
| `cache.k` | 48–121 (varies) | 12.3 | liveness, one verifier run −15%, bit constants −12%, JSON −12% |
| `bits.k` | 52.8 | 8.8 | scheduler −53% and −36%, liveness −27% |
| `array.k` | 122.3 | 24.5 | bit constants −35%, liveness −30%, call-stack memo −19%, scheduler −12% |
| `float.k` | 873.9 | 41.3 | search −90%, scheduler −20%, location memo −12% |
| `string.k` | 73.6 | 10.8 | scheduler −76% and −38% |
| `hash_table.k` | not run | 54.7 | from 116.7 once the search was in: survivors-only storing −37% |

Eight commits moved no program by more than 2%. Five are a few lines, or
say so themselves (`835c4e0`, `0893a56`, `74835e3`, `7855beb`; `af2564d`
saves 45 M instructions a load, which only a trivial program sees). Two save
memory, not instructions (`22adf57`, `d5bc2cc`). **`43e127a` did neither**:
29 lines for 0.4% of one stage and an unproven claim about deep call
graphs. Reverted to upstream's code (`13cc7a1`).

**2. Review.** Three independent readings of the whole difference, each
finding checked against upstream's code. No input was found for which the
default options write different RTL. What was found, and fixed:

| Found | Fix |
|---|---|
| `assert` **throws in release builds** (`ship_assert.h`); the scheduler lane had assumed it compiled out, and had dropped one of upstream's assertions, moved one, and left one out of incremental trials | `05d75ea`: all three back |
| The stable order missed a walk over block addresses (`GetDefinitionsRecursive`, `--mem-to-reg`), where the order can change the distances found | with the oracle's patch 0002; no recorded output moves |
| `RemoveUnusedGlobals` kept a stamp per register per function: 4 GB for 1,000 functions and a million registers | `161c0bf`: one set shared |
| A module broken by a CIRCT pass reached the exporter | `c08b133`: verified before it too, for +0.6% on `float.k` |
| `KG_BACKEND_BCP=check` was silent about functions it did not check | `=coverage`: 31 programs have one; §16 said none did |

**Where "exact" has a limit**, all on programs upstream fails: a module
that a CIRCT pass breaks (`output-stage.md`); and an internal error in
`GlobalDataPropagation`'s search, which the fork skips when its threshold
rejects every candidate. §4 says that search "throws nothing"; it has
assertions, so that sentence is wrong. No program reaches either.

**3. Sanitizers and assertions** (new; `build-backend-fork.sh --build-dir …
--cxx-flags "-UNDEBUG -fsanitize=…"`; LLVM's archives are not instrumented):

- AddressSanitizer: the benchmarks, library, examples, `logic-DEFAULT`,
  `-MEM2REG` and `-MEM2ARRAY`, 366 programs, clean on the final code.
- Undefined behaviour, all 3,172 light recordings: two sites, both
  upstream's own lines (a reference bound to a null builder,
  `verilog.cpp:11940`; a shift by 64 or more, `ir.h:1301`). None in what
  the fork wrote.
- LLVM's header assertions: three `MEM2ARRAY` programs indexed a vector
  past its end. Upstream's bug, inherited, invisible because the store lands
  in spare capacity. Guarded; no output changes.

**4. The packaged `kg`** (`scripts/backend-kg-check.py`): `cargo xtask
dist` with `KG_BACKEND_DIR` at the fork, unpacked outside the checkout,
nothing configured. The ten projects under `platform/`, a scratch project,
five library programs and a program the backend rejects: the same status,
messages and files as with upstream's library, all of them, and a cached
rebuild gives the same files.

**5. One more optimisation, because it was nearly free**:
`ParallelConditionalIgnore` counted every register read of every block to
answer a question only a `ConditionalIgnore` asks (3% of `risc-v.k`'s
samples). The rest of that profile is flat: the "7 s under no timer" of
§10 is many small passes, not one. The next candidate worth its code is
`ValidateLocalsAreWritten`, 8% of `risc-v.k`: a whole liveness on
`std::set`s, at each call, to compare one set.

**The grade of the final tree** (backend at `6ade336`, 2026-12-21):

- `cargo xtask backend-identity`: ok. Leg 1, 3,053 of 3,053: 2,756 same, 37
  same modulo location order, 260 failing the same; leg 2, 96 of 96; leg 3,
  `test_cases_slow` alone differs, as before.
- `scripts/gates.sh` on the fork (the clone of §18): every stage ok, every
  ratchet +N / -0, 490 s.
- `scripts/backend-check-modes.sh`: all five modes, 3,149 programs each, 0
  differ. (`risc-v.k` under the modes was §18's run, not repeated after this
  entry's changes.)
- `scripts/backend-kg-check.py`: ok, 18 checks; against a library with a
  planted scheduler fault as the reference, 4 fail.
- AddressSanitizer and undefined behaviour: as above, on this code.

**Not re-timed.** The plan's §1 is round 1's quiet-machine run. The machine
had other work when this round ended, so its benchmark was stopped and no
new wall-clock number is claimed. What load does not distort: the final tree
retires within 1.3% of the instructions of `e5a42bd` on all seven programs
(12.42, 8.78, 24.63, 41.48, 10.76, 54.98 and 210.9 billion, in the order
`cache`, `bits`, `array`, `float`, `string`, `hash_table`, `risc-v`). How to
re-time it is the plan's §8, "Re-timing it".

---

## 2026-12-21 §20. Three decisions

The maintainer, on the questions §19 closed with:

1. **Merging to `main`, and the fork as the default backend: deferred.**
   The branch stays local and unmerged; nothing changes for a user.
2. **The stable order under `--mem-to-reg` is confirmed as the default.**
   Booked as #47 in [`known-divergences.md`](known-divergences.md).
3. **The six leftover worktrees and their branches are deleted** (143 GB).
   Checked first: no uncommitted file, no process using them, and `git
   cherry` finding each of the 43 lane commits on `backend-perf` as an
   equivalent patch; the integration branch was an ancestor. The heads, should
   anyone want one while git still keeps it: `be/irgen` `feeec2f`, `be/circt`
   `762597f`, `be/bcp` `95e5de5`, `be/bnb` `18bd7ac`, `be/scheduler`
   `c5c0cb3`, `backend-integ-trial` `423ac77`.

---

## 2026-12-21 §21. Handover

The record, read as someone new to it would. What was missing, and where it
is now:

| Missing | Now |
|---|---|
| One place that says what state this is in, what is settled, what to do first and what will trip you | plan §0 |
| The scripts behind §19's sanitizer runs and instruction counts existed only in `target/scratch/` | `scripts/backend-sanitize.py`, `scripts/backend-instructions.py` |
| 20 commits that the lanes' notes cite are on no branch since §20, and git will prune them | [`backend-notes/README.md`](backend-notes/README.md): each one's equivalent, by `git patch-id`; and what in those notes is out of date |
| The plans' index still said the gates had not run | corrected |

The two scripts were tried on samples only, the machine being in use:
`backend-sanitize.py address` on 14 programs and `undefined` on 61, both ok;
the first is red on `syntax::memory::17` without its exemption, the second
on upstream's null reference without its. The full runs are §19's, by the
drafts these were made from. `backend-instructions.py`: `cache.k` 93.5 →
12.5 billion, `bits.k` 53.9 → 8.8.

---

## 2026-12-24 §22. Round 2, on Windows

**The ask** (the maintainer, 2026-12-24): improve the performance of frontend and backend
together, output unchanged; merge each piece when it is reviewed; threads are welcome if the
backend can still be told to use one, or up to N. Base: `7356e12`. Four agents, one each for the
optimizer, lowering and scheduling, IR generation and the output stage, each on a branch, each
then reviewed by another that tried to break it. Merged on `jptech/perf-next`, unpushed.

**What came of it.** Whole compiles at `-O2`, with kgrust as frontend, which had a round of its own
at the same time. Ryzen 9 7950X, Windows 11, seconds, medians of five; one run each for `risc-v.k`
(with its test's mask) and for upstream, which is as shipped, with the Haskell frontend:

| | upstream | before | now | now, LTO and profile | against upstream |
|---|---:|---:|---:|---:|---:|
| `cache.k` | 6.46 | 1.81 | 0.57 | 0.46 | 14x |
| `bits.k` | 11.5 | 1.37 | 0.47 | 0.40 | 29x |
| `array.k` | 34.8 | 4.11 | 1.27 | 1.09 | 32x |
| `float.k` | 39.8 | 6.07 | 1.57 | 1.27 | 31x |
| `risc-v.k` | 512 | 35.3 | 8.1 | 7.1 | 72x |

By geometric mean 3.5x over the start, 4.1x with LTO and profile, and that 31x over upstream. Over the
first four, with LTO and profile and `KG_THREADS`: 3.1x with 1, 3.3x with 2, 3.7x with 4, 3.9x with
8, 4.0x without a limit. With 1, peak memory is below the start's (`float.k` 511 against 753 MB).

The backend alone is 4.0x faster, 4.8x with LTO and profile; the frontend 2.2x and 2.6x.

**The pieces.** The Windows heap was a third of the time: LLVM's rpmalloc, in the DLL
(`allocator.cpp`; it changes nothing elsewhere). The rest is in the notes: `optimizer.md`,
`scheduler.md` §8, `branch-and-bound.md` §11, `ir-generation.md`, `output-stage.md` §8 and §9.

**Threads.** `KG_BACKEND_THREADS` limits those that work at the same time, the main one included;
with 1 none is started. Every stage takes its threads from one allowance (`thread_allowance.h`),
since stages overlap. No result may depend on how many a stage got. A pool never has more than 8:
more gained nothing, and the cap saved 86 to 116 MB.

**LTO and a profile** (clang-cl 22, ThinLTO, trained on the library and the logic tests without
the programs timed here) give 1.2x for whole compiles. The scripts are not in this repository.

**The grade.** 2,837 recorded programs against the base, exit code, streams and every file, order of
source locations aside: 0 differ with the final code in both builds, by default, with
`KG_BACKEND_MLIR_THREADS=8` and with `KG_BACKEND_THREADS=1`; so do `hash_table.k` and `risc-v.k`.
`KG_BACKEND_OPT_CHECK=1` finds no pass that was skipped wrongly in any of them.
With `-O0` added to each, and an earlier tree with `--code-coverage`: 0 differ, but for the three
programs of `output-stage.md` §9 that the base does not finish in 20 minutes; of those,
`toeplitz.k` was compared after half an hour. 25 programs give the same Verilog as with the
reference's frontend. The internal tests pass.

**Linux.** This tree and the base were built with g++ 13 on Ubuntu 24.04 and given the same 2,839
recordings: 0 differ. The Linux times were not measured.

**Linux and Windows do not write the same**, before this round or after it: 724 of the 2,839
differ. `ClampStringLength` ends a name that is too long with its `std::hash`, which is another
number in each standard library. With those numbers masked in the files 143 still differ. Of these
two kinds were seen: memory files that have such a name, and in `cache.k` the inputs of an arbiter
in another order, probably sorted by such names. The other `.sv` files were not looked at. A hash
of our own would end the first and perhaps the second, and change every such name: the
maintainer's decision.

**Two faults that the round made and found**, both in threads. A compile could hang as it ended
(`output-stage.md` §8), which the corpus showed once: 22 of 6,000 runs with 48 at a time. The
path length report and the Verilog shared a map without a lock. A run of the corpus is too calm to
show either: replay small programs by the thousand, more at a time than there are cores, with a
time limit.

**Not explained.** One run of `external_class.k` with `--code-coverage` and eight threads forced
ended with an access violation, in an output stage from before the lock. 11,500 more runs of that
library, and 10,000 of a later one, did not. **Not done**: macOS, any thread sanitizer.
