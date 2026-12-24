# IR generation, function-instance enumeration, placement, fixed costs

*Running log of the `be/irgen` lane (files: `ir.cpp/.h`, `parse_tree.cpp/.h`,
`enumerate_function_instances.cpp/.h`, `compiler.cpp/.h`, `place.cpp/.h`,
`symbols.cpp`, `kanagawa.cpp`). Every number carries its date and command.
Failures and dead ends are recorded as carefully as successes.*

Conventions used below:

    export KG_LLVM_BUILD=<primary>/target/backend KG_AB_SHARED=<primary>/target/backend-ab
    REF=<primary>/target/backend-ref
    ab-all = python3 scripts/backend-ab.py ab --ref $REF --new <lib> --suite bench --suite corpus \
             --suite logic-DEFAULT --suite logic-O0 --suite logic-O1 --suite logic-RMWR1 --suite logic-MEM2REG \
             --suite logic-MEM2ARRAY --suite logic-STALL2 --suite library --suite examples --jobs 4 \
             --allow-loc-order --variants 12
    stable = KG_BACKEND_STABLE_ORDER=1 python3 scripts/backend-ab.py ab --ref <primary>/target/backend-pristine-stable/dist/bin \
             --new <lib> --suite logic-MEM2REG --allow-loc-order --jobs 4

`base0` is the branch's starting library (commit `edce961`: liveness + GDP guard),
kept as `target/base0` for interleaved before/after timing.

The machine was shared with 4–5 other agents throughout (load average 20–30 on
16 cores): wall times are noisy; the per-pass timers and CPU are the numbers to read.

## 2026-12-21

### Baseline (branch base, `bench --ref $REF --new base0 --runs 1`)

| program | Generate IR | Enumerate function instances | Virtual Placement |
|---|---:|---:|---:|
| cache.k | 0.057 s | – | 0.162 s |
| bits.k | 0.193 s | 0.102 s | – |
| array.k | 0.828 s | 0.425 s | – |

Profile of `array.k` under `GenerateIR` (base0, `backend-profile.py --focus
GenerateIR`, 6745 samples): the IR tree walk (`NamespaceNode::GenerateIR`) is
1537 samples (23%), of which `IRContext::GetCallStackIndex` is 876 — 57% of the
walk. The rest of the walk (663 samples once the call-stack lookups are
excluded) is spread thin: `EvaluateExpression*`, `PrettyToIdentifier` (13%),
register allocation for declarations (`AllocateClassStructRegisters`,
`ArrayType::AllocateRegisters`), `TryGetKnownValue`, `TypeContext::Lookup`,
`SetOperationLocation::~SetOperationLocation` (10% self), `dynamic_cast`.
`__copy_construct_tree` (15% of GenerateIR) is all inside `BitConstantPropagation`'s
`DataFlowAnalysis` — not this lane.

### 1. `GetCallStackIndex`: one answer per pushed instance — commit `8bfb75b`

**What upstream does.** Every `SetOperationLocation` (one per expression/statement)
calls `IRContext::GetCallStackIndex`, which walks `GetCaller` from the innermost
function instance to the root, building a `std::list<StackFrame>` of strings
(`GetUnmangledObjectAndFunctionName` allocates), copies it into a `std::stack`
(a deque) and looks it up in `Program::_callStackToIndex`, a `std::map<CallStack,
size_t>` compared deeply (string compares per frame).

**Why memoising is exact.** The chain is a function of the innermost instance
only: `GetCaller` reads `_calleeToCaller`, which is written only inside
`FunctionInstanceEnumerator::Enumerate` (before IR generation); a
`FunctionInstance`'s fields and its function node's unmangled name and location
are never modified after creation. `Program::GetCallStackIndex` assigns indices
in first-seen order and never erases one, so the first lookup for an instance
assigns the index it always assigned, and every later lookup returned it.
The empty-stack case (unit tests only) is left uncached.

**First version (hash map in `IRContext`), rejected.** An
`unordered_map<FunctionInstance, size_t>` memo keyed like `FunctionInstance`'s
own equality. Exact everywhere but logic-MEM2REG, where 3 programs DIFFERed —
deterministically. See "the heap-layout hazard" below. Kept in
`target/scratch/c1-hashmemo.diff` only.

**Landed version.** The answer lives in a slot in the `PushPopFunctionInstance`
RAII object that pushed the instance (`IRContext::_callStackIndexSlot` points at
the top one). Zero heap allocation. Since a non-inline function instance is
generated once and an inline instance is one call site, per-push caching gets
essentially all the benefit of a global memo.

**Measured** (`bench --ref target/base0 --new target/c2 --suite bench --filter
'array|bits|cache' --runs 3`, interleaved, medians, 2026-12-21):

| program | Generate IR before → after | wall |
|---|---:|---:|
| array.k | 0.938 → 0.374 s (2.5×) | 5.57 → 4.48 s |
| bits.k | 0.121 → 0.070 s (1.7×) | 3.39 → 3.27 s |
| cache.k | 0.055 → 0.051 s | noise |

**Proof.** `ab-all` on `target/c2`: 2846 same, 38 same-modulo-loc-order, 1
same-as-a-ref-run, 260 both-failed-same, **4 DIFFER: logic-MEM2REG
test_cases_27, test_cases_10, test_cases_41, test_cases_slow** (the reference
reproduces its own output 13/13 times). `stable` on `target/c2`: 92 same, 4
same-modulo-loc-order, 0 DIFFER. The lead accepted the stable-order oracle as
the proof for logic-MEM2REG (2026-12-21).

### The heap-layout hazard (GlobalDataPropagation orders basic blocks by address)

`lower.cpp`: `BasicBlockToDefinitionMap = std::map<BasicBlock*, DefinitionMap>`
and `DefinitionMapRecord::operator<` compare `BasicBlock*`. Under
`--mem-to-reg` (logic-MEM2REG) the loop over `definitionMaps` allocates
registers and memories in that order, so memory numbering in the `.sv`
(`memory_read_data_in_1905_0` vs `_1907_0`) follows heap addresses.

Evidence (2026-12-21): a throwaway `KG_DEBUG_GDP` print in `GlobalDataPropagation`
of each block's position in `function._basicBlocks`, in `definitionMaps`
iteration order, for `MEM2REG.test_cases_27`:

    base build (no memo):  GDP Foo431: 0 2 1 3
    memo build:            GDP Foo431: 0 1 2 3

The memo only *removes* temporary allocations (list nodes, strings, deque
blocks, all freed before the next statement); that alone moves later
`BasicBlock` list nodes. So **any change that alters the allocation pattern
during IR generation or optimisation can flip these programs**, which is also
why the reference itself flips `test_cases_38` between runs. The lead's
`KG_BACKEND_STABLE_ORDER` (`fa508c2`) orders by creation instead; that is the
oracle for this suite. Rule for this lane: allocate nothing new and persistent
on hot paths where it can be avoided, and grade MEM2REG with `stable`.

The programs that flipped, per build: c1 (hash memo): test_cases_27, _slow
(+ _38, the reference's own flip); c2 (slot memo): test_cases_27, _10, _41,
_slow; c3 (slot memo + timing report): string, test_cases_27, _slow.

### 2. `KG_BACKEND_TIMING=1`: per-module timing — commit `578fe27`

`kanagawa.cpp` prints on stderr, when the variable is set: the process CPU
before `Codegen` (worker start, library load, `InitCompiler`, recording
replay), the front (type check … `MarkPermanentNodes`), then per compiled
module its wall, CPU and the timers that moved. Off, it allocates nothing
(the hazard above) and prints nothing. `ab-all` on `target/c3`: 2843 same, 42
same-modulo-loc-order, 1 same-as-a-ref-run, 260 both-failed-same, 3 DIFFER all
logic-MEM2REG (string, test_cases_27, test_cases_slow); `stable`: 94 same, 2
same-modulo-loc-order.

Example, `bits.k`:

    kg-timing: before Codegen cpu 0.0204
    kg-timing: front (before the first module) wall 0.0117 cpu 0.0117 | Type Check 0.0049
    kg-timing: default pass KanagawaCore wall 0.0123 cpu 0.0127 | Enumerate function instances 0.0072 | Lowering (inclusive) 0.0026
    kg-timing: export _test_runner_main wall 3.4199 cpu 3.4258 | Lowering (inclusive) 3.1331 | ScheduleBasicBlock 2.4297 | ...

### Tooling notes

- `scripts/backend-profile.py` needs `--exe <primary>/target/release/kanagawa`
  from a worktree (the default looks in the worktree's own `target/release`).
- macOS `sample` hung system-wide in the afternoon of 2026-12-21 (even on a
  `sleep 30` target, `sample <pid> 1` never returned; several agents' `sample`
  processes were stuck at once). No Xcode, so no `xctrace`; `dtrace` needs root.
  Profiles after that point are replaced by instrumentation (env-gated prints in
  a throwaway build dir, `--build-dir target/backend-x`) and the per-pass timers.

### 3. `Placement::Run`: the pairwise loop vectorised — commit `177ed5f`

`place.cpp`'s force-directed placement is O(n²) per iteration with 3000
iterations by default (`--place-iterations`; the corpus uses 1, logic, library,
examples and bench the default). Upstream's inner loop kept one serial chain
through `deltaX[i]`, which kept the whole loop scalar. Rows are now taken
eight at a time (`c_placementRowBlock`): each row computes its terms with the
same `Vec2::Diff`/`Length`/`InvCubeForce`/`Scale` expressions and subtracts them
from `deltaX[j]` in a loop that vectorises (`fsqrt.4s`, `fdiv.4s`, the same
`fmla` contraction of `Length` under `-ffp-contract=on`), keeping the terms; the
eight rows then add them to `deltaX[i]` as eight independent serial chains, j
ascending. Every accumulator sees upstream's sequence of float operations in
upstream's order.

**Proof beyond ab.** `target/scratch/placetest/dltest.cpp` dlopens two backend
libraries and runs the real compiled `Placement::Run` of each on 432 random
graphs (n from 0 to 1001, four push strengths, three update rates, 110 cases
with position resets): bit-identical positions and reset counts. (A first
harness compiled `place.cpp` into a test binary; it inlined differently from
the library and proved nothing about it, so it was dropped.)

**Measured.** `bench --ref target/c3 --new target/pl2 --runs 3`: Virtual
Placement on cache.k (n = 182, 483 edges) 0.207 → 0.043 s; `Placement::Run`
alone 158 → 33.5 ms. array.k n = 53, bits.k n = 25, hash_table n = 276 (at 1
iteration).

**ab** on `pl2`: 2845 same, 41 same-modulo-loc-order, 260 both-failed-same, 3
DIFFER all logic-MEM2REG (memory_test_cases_3, test_cases_12, test_cases_slow
— the default pass's placement allocates before the export module's GDP);
`stable`: 92 same, 4 same-modulo-loc-order.

### 4–6. Three small allocation cuts — commits `0bb4ec8`, `1b1d719`, `7ac11b1`

Found in a SIGPROF profile of array.k (see Tooling: `sample` was broken).

- `0bb4ec8` `Compiler::TryLookupFunctionByName`'s miss path compared
  `fn->GetFlattenedName()` (a `std::string` by value) for every function node
  of the right class; `FunctionNode::GetFlattenedNameRef()` compares in place.
- `1b1d719` `CallStack` is `std::stack<StackFrame, std::vector<StackFrame>>`
  (was the default deque: a block map plus a 4 KB block per copy, and Program
  keeps two copies of every distinct call stack). `std::stack`'s comparisons
  are its container's, lexicographic either way.
- `7ac11b1` 119 `X.push_back(op)` sites in `ir.cpp` where `op` is a local
  `Operation` not named again in its block became `push_back(std::move(op))`
  (scripted: `target/scratch/movepush.py`, which only rewrites a site with
  `Operation op` declared at the same indent in the same block and no later use).

Measured with instructions retired (whole worker replay of
`bench/data_array.k`, median of 3, `/usr/bin/time -l`, 2026-12-21; wall time was
useless on the shared machine): `pl2` 61.81 G → `p1` 61.47 G → `p2` 61.20 G
→ `p3` 60.94 G (−1.4% together). bits.k: 38.89 → 38.85 → 38.78 → 38.62 G.

ab (each build on its own, full suites):

| build | verdicts | stable (MEM2REG) |
|---|---|---|
| p1 | 3 DIFFER (MEM2REG test_cases_27, _13, _slow), 260 both-failed-same, 2846 same, 2 same-as-a-ref-run, 38 same-modulo-loc-order | 91 same, 5 same-modulo-loc-order |
| p2 | 1 DIFFER (MEM2REG test_cases_slow), 260 both-failed-same, 2847 same, 1 same-as-a-ref-run, 40 same-modulo-loc-order | 91 same, 5 same-modulo-loc-order |
| p3 | 3 DIFFER (MEM2REG memory_test_cases_3, test_cases_27, _slow), 260 both-failed-same, 2848 same, 1 same-as-a-ref-run, 37 same-modulo-loc-order | 92 same, 4 same-modulo-loc-order |

No suite other than logic-MEM2REG has needed the switch in any build so far:
no second address-order site seen.

### Where the time goes, corpus-wide (2026-12-21)

`target/scratch/timing_run.py ../p3 corpus logic-DEFAULT logic-O0 logic-O1
logic-RMWR1 logic-MEM2REG logic-MEM2ARRAY logic-STALL2 library examples bench
--exclude 'hash_table|risc' --jobs 2` — every program's `KG_BACKEND_TIMING=1`
report, summed (3146 programs, 1087 export modules; seconds, machine shared):

| part | s | share |
|---|---:|---:|
| before `Codegen` (worker start, dlopen, `InitCompiler`, replay) | 36.7 | 3.6% |
| front (type check … `MarkPermanentNodes`) | 7.6 | 0.8% |
| default pass | 8.8 | 0.9% |
| export modules | 902.8 | 89% |
| total wall | 1011.2 | |

Inside the export modules: Lowering (inclusive) 651, Write Output 257,
ScheduleBasicBlock 245, Pipeline 167, LocalDataPropagation 164,
BitConstantPropagation 138, **Generate IR 23.5, Enumerate 17.9**, Report files
13.3, RemoveUnusedGlobals 6.3, PackLuts 6.2, …, **Virtual Placement 3.1** (after
`177ed5f`). The default pass: Lowering 6.5, Enumerate 3.5, Generate IR 0.09.

So this lane's stages (Generate IR, Enumerate, placement, the fixed costs) are
≈ 85 s of 1011 (8%) after the commits above; the optimiser and scheduler,
another lane's, are most of the rest.

`hash_table.k` (corpus + library) is excluded above: 508 s of the reference's
1557 s CPU over all suites, dominated by LocalDataPropagation/Pipeline
(~154 s wall, ~300 s CPU per run). Not this lane; flagged for the optimiser lane.

### The fixed cost of a trivial program

`corpus/syntax_template_2.rec` (no export class: the default pass is the whole
run and nothing is written), worker replay on the `p3` build, instructions
retired (stable to ~1%, unlike time), 2026-12-21. Points from
`KG_BACKEND_TIMING=instructions` plus throwaway `KG_DEBUG_INIT` prints
(`--build-dir target/backend-x`, not committed):

| span | M instructions |
|---|---:|
| process start → `InitCompiler` (exe start, **dlopen of the backend: ~59 M**, recording load) | 83–86 |
| `InitCompiler` (MLIRContext 0.7, LoadDialects 2.7) | 3.5 |
| parse-tree replay → `Codegen` | ~6.5 |
| front (Type Check 4.5) | 13 |
| default pass (Enumerate 5.1, Lowering 7.1, Generate IR 2.6) | 14 |
| total | 115–120 (33–42 M cycles, ≈ 10 ms) |

The dlopen figure is `target/scratch/dlo2` (a C program that dlopens a
library and reads `proc_pid_rusage` instructions around the call): 58.6 M
for the backend against 0.5 M for libz. `DYLD_PRINT_INITIALIZERS` shows only
eight static initialisers in the library, and a SIGPROF profile of 150
dlopens puts 97% of samples inside dyld itself, not in initialisers: the cost
is binding and coalescing the ~27,850 exported symbols (477 weak) of the
statically linked LLVM/MLIR/CIRCT. `strip -x` changes nothing (the symbol
table is not what dyld reads); exporting only the C API is what helps — see 9.

### What the default pass is for (2026-12-21, reading `kanagawa.cpp`/`compiler.cpp`)

`EnumerateCompiledModules` always puts a default module first
(`_isDefaultPass`), then one per export class not instantiated elsewhere. The
default pass runs `Reset`, `ExternalizeClasses`, `RegisterObjects`,
`EnumerateFunctionInstances` and `GenerateIR` (with its in-lowering passes)
and then `continue`s: it writes no file. Its products are therefore:

- **Diagnostics only it can produce.** It compiles the program with every
  export class marked extern and pruned (`PruneForExportOrExternalClassUse`)
  and the global export/extern functions as written. Errors in
  enumeration (recursion, unresolvable calls) or IR generation for code
  reachable from that root throw (`"Function instance enumeration failed"`,
  `"IR generation failed"`) before any export module runs, and warnings it
  emits are printed then. For a program without an export class (most of the
  corpus's syntax tests) it is the *only* backend check: those programs'
  backend verdict is the default pass.
- **State that survives `compiler.Reset()`**: `_compileError` (sticky), the
  type caches (`_leafTypes`, `_floatTypes`, `_arrayTypes`, `_referenceTypes`,
  `_functionDesc`: types first created during the default pass keep their
  creation order and addresses), `_functionDescMaps`, `_typedefs`,
  `_clampStringMap`, `_functionNodes`, `_leafRegisters`, the MLIR context and
  the stage timers. Parse-tree nodes are `Reset()` (members restored), nodes
  created after `MarkPermanentNodes` are freed, `_functionByName`,
  `_nameToPath` and the enumerator are rebuilt.
- **Heap layout**: its allocations shape the heap the export modules'
  `GlobalDataPropagation` sees (the hazard above; the placement commit flipped
  MEM2REG programs through the default pass alone).

Share: 8.8 s of 1011 s (0.9%) corpus-wide; 6 ms (cache.k) to 96 ms (array.k,
78 ms of it Enumerate) in the bench programs. Skipping it, wholly or in part,
would drop the diagnostics above and change the surviving type caches' order;
it is not worth the risk for under 1%. No change made; the lead decides.

### Enumerate (`FunctionInstanceEnumerator::Enumerate`) profile, array.k

SIGPROF profile of the `p3` build, 442 samples inside `Enumerate`:
`GetCalledInstance` 29% (`ResolveFunctionCallPostTypeChecking`, object-name
strings, `TranslateParameterReferences`), the per-instance copy of `Context`
(its `TypeContext` hash table) 10%, `TraverseParseTree` 9.5%,
`EvaluateCallbacks` 6%, and the rest in inserts into `FunctionInstance`-keyed
`std::map`s/`std::set`s with string copies — mostly malloc slow paths. No single
hotspot: wins here are many small allocation cuts, each of which can move the
heap (graded by `stable` for MEM2REG).

### Tooling notes (continued)

- **A SIGPROF sampler** replaced `sample`: `target/scratch/sampler/sampler.c` →
  `libsampler.dylib`, injected with `DYLD_INSERT_LIBRARIES` (env `KG_SAMPLER=1`,
  `KG_SAMPLER_US`, `KG_SAMPLER_OUT`); it records raw stacks, image slides and
  `dladdr` names for system frames; `sampler/resolve.py` symbolises with `nm`
  (`--focus`, `--callers SYM --depth N`), `sampler/hot.py` finds hot addresses
  in one function. `ITIMER_PROF` coalesces, so it loses samples: read
  proportions, not counts.
- **Instructions retired** are the only stable measure on this shared
  machine. `/usr/bin/time -l` reports them per process
  (`target/scratch/instr.sh <rec> <runs> <libdir>...`, interleaved), and
  `KG_BACKEND_TIMING=instructions` (commit below) makes every `CompileTimer`
  and the per-module report count them (billions) instead of seconds. Expect
  rare outliers (+25 G on a 61 G run, once in 12): take medians.

### 7. `KG_BACKEND_TIMING=instructions` — commit `a120d3a`

Every `CompileTimer` and the per-module report count retired instructions
(`proc_pid_rusage`, billions) instead of seconds; the report says `ginstr`.
macOS only. Proven inside build `y` with commit 8 (below).

### 8. Enumerate's recursion check on a shared parent chain — commit `2109e3f`

*Reverted 2026-12-21 (journal §19): no measurable gain for 24 lines.*

`callGraphParentInstances` held a `std::set` per work-list instance, copied
into the instance being processed and again into each callee's entry. It
is now an immutable chain of `shared_ptr` nodes; membership uses the set's own
equivalence. "Enumerate function instances" (instructions, median of 2):
array.k 6.840 → 6.811 G, bits.k 1.307 → 1.293 G — small.

ab on `y` (commits 7+8): 3 DIFFER all logic-MEM2REG (test_cases_12, _14,
_slow), 260 both-failed-same, 2840 same, 1 same-as-a-ref-run, 45
same-modulo-loc-order; `stable`: 92 same, 4 same-modulo-loc-order.

Enumerate candidates measured but not taken (each ≤ 5% of Enumerate, which is
≈ 2% of the corpus): `_parameterReferencesAtCallSites[...] = referenceMap` copies
a map per call site (5.4% of Enumerate on array.k; storing nothing for an empty
map and erasing a stale entry would be exact, since the only reader,
`DereferenceParameter`, treats absent and empty alike); `SafeInsert` of a
`Context` copy into `perFunctionSymbolTable` in `TraverseParseTree` (9.3%, a
snapshot that is needed); `_calleeToCaller[...]` set inserts (6%).

### 9. The library exports only its C API (macOS) — commit `7b8fe67`

**Outside the lane's file list** (`backend/cpp/CMakeLists.txt`; minimal,
reported). At configure time CMake writes `kanagawa_lib.exports` from the
`API` declarations of `parse_tree.h` and `internal_tests.h` (the 86 functions
`kg-backend-sys` binds, less `ParseStages`, declared and never defined — the
first attempt failed to link on it) and links with `-exported_symbols_list`.
The built library's `nm -gU` equals the bindings' list less `ParseStages`.
Internal-error stack traces are unchanged (they symbolise from debug info):
`syntax::pipelined::14`'s ICE text is identical modulo the library path.

Measured (instructions / cycles, `/usr/bin/time -l`, 7 interleaved runs,
identical to 3 digits): dlopen alone 59.6 M → 14.4 M instructions; the whole
worker replay of `corpus/syntax_template_2` 0.116 G → 0.071 G instructions,
0.034 G → 0.023 G cycles (−32%). Adding `-dead_strip` (tried in
`--build-dir target/backend-exp2`) shrinks the dylib 31 → 19.5 MB but only
saves ~1 M more instructions at load; not taken.

ab on `p6`: 4 DIFFER all logic-MEM2REG (memory_test_cases_3,
conditional_update, test_cases_14, test_cases_slow), 260 both-failed-same,
2845 same, 1 same-as-a-ref-run, 39 same-modulo-loc-order; `stable`: 91 same, 5
same-modulo-loc-order. New CPU over all suites 1379.9 s (previous build
1524.0 s, reference 1557 s; machine shared).

Follow-up not done: the equivalent for Linux (a `--version-script` with
`global: <API>; local: *;`).

## Summary of the lane (2026-12-21)

| commit | change | measured |
|---|---|---|
| `8bfb75b` | GetCallStackIndex once per pushed instance | array.k Generate IR 0.938 → 0.374 s |
| `578fe27` | `KG_BACKEND_TIMING=1` per-module report | — |
| `177ed5f` | Placement pairwise loop vectorised, bit-exact | cache.k Virtual Placement 0.207 → 0.043 s |
| `0bb4ec8` | TryLookupFunctionByName without name copies | array.k 61.81 → 61.47 G instr |
| `1b1d719` | CallStack over vector | 61.47 → 61.20 G |
| `7ac11b1` | 119 Operation moves in ir.cpp | 61.20 → 60.94 G |
| `a120d3a` | `KG_BACKEND_TIMING=instructions` | — |
| `2109e3f` | Enumerate parent chain | Enumerate array.k 6.840 → 6.811 G |
| `7b8fe67` | export only the C API | trivial program −39% instr, −32% cycles |

Every logic-MEM2REG DIFFER in every build was resolved by the stable-order
oracle; no other suite ever needed it (no second address-order site).

**Hazards.** (1) Any change to the allocation pattern anywhere before
`GlobalDataPropagation` — including the default pass — flips a few
logic-MEM2REG programs until the stable order is the fork's default. (2) The
export list is derived from `API` lines in two headers: a new C API function
must be declared on one line as `API <type> <Name>(` or the link of the Rust
side fails to find it (dlsym), and a declared-but-undefined one fails the link.
(3) `-ffp-contract=on` is part of placement's exactness argument (the
vectorised `Length` must contract like the scalar one); changing compiler
flags needs `dltest` again.

**Next steps for the lane.** The remaining exact wins here are small (each
≤ 1% of a bench program): the Enumerate candidates listed under 8, the
`Context` snapshot copies, `SetOperationLocation`'s set copies,
`Placement::Sort` (unmeasured). The big costs are elsewhere: Lowering's
optimiser passes and ScheduleBasicBlock (≈ 650 s of 1011), Write Output (257 s),
and `hash_table.k`'s LocalDataPropagation.

## 2026-12-24: round 2, on Windows

- **`kind_cast<const X*>(p)`** stands for `dynamic_cast` on the classes of the parse tree and of
  types, which carry a tag. Those classes are final; a new one needs an entry in `NodeKind` or
  `TypeKind`, a `c_kind` and `GetKind()`.
- A compilation is the default pass and then one for each exported class, so work that is
  repeated in each pass counts at least twice. `EvaluateCallbacks` walks the globals in the
  default pass only. That relies on `kanagawa.cpp` running it first and ending on any error.
- `GetExpressionString()` is kept in the node: not to be called before type checking and renaming
  are finished. `TypeContext::LookupSymbol` returns a reference that is valid until the context
  next changes.
- `FunctionNode::Visit` pushes no scope, so that in `EvaluateCallbacks` the parameters are put
  into the enclosing table. This is why the whole walk could be left out and single bodies not.
- A register's `_sourceVariable` is behind a pointer (`->`), all but its `_bitSize`. A `Scope` is a
  vector of names.

Left: names and debug records built for every local temporary (a part of the 2.9% of `array.k`
that is register allocation); the ten maps of the enumerator that are keyed by a
`FunctionInstance`, about 1%. Otherwise the profile is flat: 13% of `array.k`, no function
above 0.7%.
