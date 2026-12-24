# The output stage: MLIR construction, CIRCT lowering, ExportVerilog, reports

*Working notes, appended as the work goes (branch `be/circt`). Files: `backend/cpp/verilog.cpp`,
`circt_util.cpp`, the report writers, `json_value.h`/`json_writer.h`, and the new
`output_timing.h`. Every number carries its date and the command that produced it. Failures
and dead ends are recorded as carefully as successes.*

Conventions used below:

- `REF` = the pristine reference library (`target/backend-ref` of the lead's checkout),
  `NEW` = this worktree's `target/backend-fork/dist/bin`.
- "full ab" = `scripts/backend-ab.py ab --ref $REF --new $NEW --allow-loc-order --variants 12
  --jobs 4` over `bench`, `corpus`, all seven `logic-*`, `library`, `examples`.
- Times from the worker replay of the recordings in `$KG_AB_SHARED/rec/bench/` (`-v`, `-O2`).
  The machine is shared with other agents, so single wall-clock numbers are noisy; the
  per-stage timers and interleaved runs are what to trust.

## 1. Instrumentation (2026-12-21)

**What.** `output_timing.h` (new): `OutputStageTimer`, a `CompileTimer` that exists only when
the environment sets `KG_BACKEND_TIMING` (read through `kg::EnvSwitch`, `kg_switches.h`). Rows
are added to the `-v` "Compilation times" table under the prefix `Output:`/`Output report:`;
without the switch no row is added, so `-v` stdout stays upstream's byte for byte. The CIRCT
pass pipeline prints MLIR's own per-pass report (`DefaultTimingManager`, tree mode) to stdout
before the table, under `CIRCT pass pipeline times:`, also only with the switch.

Timers: `package file`; `build MLIR (debug views and basic blocks)`; `build MLIR (core)`;
`add pipeline sources (inclusive)` and inside it `verify (pipelines)`; `write .mlir`;
`verify (before lowering)`; `lowering options and two-state check`; `lowering and
ExportVerilog (inclusive)`; `write SV`; `RtlMap.json and closing files` (the
`VerilogCompiler` destructor); `JSON serialise and write` (every `JsonWriter` destructor:
RtlMap and the `.pdrpt` reports); one per report writer (`path length`, `clock gating`,
`resource report`, `resource usage`).

**Failed first attempt (worth knowing).** A `mlir::PassInstrumentation` subclass of ours does
not link: LLVM/MLIR are built with `-fno-rtti` and this library with RTTI, so the derived
class's typeinfo needs `typeinfo for mlir::PassInstrumentation`, which no archive has. Any
class of ours derived from an MLIR class with an out-of-line key function hits this (the
same will apply to a custom `PassInstrumentation`, `TimingManager`, `OutputStrategy`,
`RewritePattern` with out-of-line key function...). MLIR's `DefaultTimingManager` +
`PassManager::enableTiming(TimingScope&)` needs no subclass.

**One exactness subtlety.** To time the SV write separately, `_writer.Str() << Generate()`
became `Str()` → `Generate()` → `<<`. `Str()` must stay *before* `Generate()`: it writes the
line break and indentation (and activates auto sections) into the `.sv` stream, and on a
`Generate()` that throws the old order had already written them (C++17 sequences the left
operand of `<<` first). Swapping them would change the partial `.sv` of a failing program.

**Breakdown, 2026-12-21** (`KG_BACKEND_TIMING=1 kanagawa __kg-backend-worker $NEW/... <
rec`, one run each, machine shared; seconds):

| | cache.k | array.k | bits.k | float.k |
|---|---:|---:|---:|---:|
| Write Output (all of the output stage) | 1.08 | 1.35 | 0.46 | 5.49 |
| build MLIR (debug views, basic blocks) | 0.092 | 0.161 | 0.035 | 1.012 |
| build MLIR (core) | 0.054 | 0.025 | 0.013 | 0.161 |
| add pipeline sources (incl. its verify) | 0.007 | 0.011 | 0.022 | 0.115 |
| … of which verify (pipelines) | 0.005 | 0.007 | 0.021 | 0.103 |
| verify (before lowering) | 0.013 | 0.011 | 0.004 | 0.032 |
| lowering + ExportVerilog (pass manager) | 0.784 | 0.983 | 0.298 | 3.752 |
| write SV | 0.003 | 0.001 | 0.001 | 0.005 |
| RtlMap.json + closing files | 0.054 | 0.085 | 0.036 | 0.152 |
| Report files (path length report) | 0.067 | 0.070 | 0.044 | 0.259 |
| JSON serialise and write (RtlMap + report) | 0.099 | 0.097 | 0.041 | 0.365 |

The pass pipeline on `float.k` (MLIR's report, wall, each pass *including the pass
manager's verification of its result*): ExportVerilog 0.73 (of which PrepareForEmission
0.17), LowerComb 0.52, CSE 0.50, LowerSeqToSV 0.37, Canonicalizer (third) 0.37,
PipelineToHW 0.21, KanagawaContainersToHW 0.20, HWCleanup 0.13, LowerESIBundles 0.13,
Canonicalizer (first) 0.13, LowerESItoHW 0.08, LowerHWToSV 0.06, KanagawaPortrefLowering
0.06; total 3.75.

The sampling profile of `cache.k` (`scripts/backend-profile.py --focus CompileVerilog`,
1947 samples under `CompileVerilog`): `mlir::verify` 33% of the output stage (637
samples), almost all from the pass manager's per-pass verifier; of it
`verifySymbolTable`/`InstanceOp::verifySymbolUses` 10%. `JsonWriter::~JsonWriter` 6%.

**Exactness** (2026-12-21, full ab without `--variants` on the first build): 2848 same, 38
same-modulo-loc-order, 260 both-failed-same, 3 DIFFER — all three `logic-MEM2REG`
(`test_cases_14`, `test_cases_38`, `loop_test_cases_1`): memory numbering
(`memory_write_data_out_2447_0` vs `_2449_0`). Not this change: the *base* build
(`ad8a519`, built into `target/backend-base`) also DIFFERs on `loop_test_cases_1`, and the
same library run six times in a row in one directory gave three different `.sv` hashes. It
is the address-ordered work list in `GlobalDataPropagation` (lead's addendum; `fa508c2`
adds `KG_BACKEND_STABLE_ORDER`). With `fa508c2` cherry-picked:
`KG_BACKEND_STABLE_ORDER=1 backend-ab.py ab --ref <pristine-stable> --new $NEW --suite
logic-MEM2REG --allow-loc-order` → 92 same, 4 same-modulo-loc-order.

## 2. Verification: the pass manager's per-pass verifier off by default (2026-12-21)

**Where upstream verifies the CIRCT IR**, in order: (b) each `pipeline.scheduled` right after
`addPipelineSrcs` added its `pipeline.src` ops (`circt_util.cpp`, "CIRCT pipeline verification
failed"); (a) the whole module at the top of `MlirModule::Generate` ("CIRCT verification
failed"); (c) the pass manager's verifier after every pass of the lowering pipeline
(`enableVerifier` defaults to true; skipped only for a pass that preserved all analyses), a
failure making `pm.run` fail ("CIRCT pass execution failed"). (`VerifyRoundTrip`, a print and
re-parse, is compiled out in release builds: `KANAGAWA_SKIP_CONSISTENCY_CHECKS`.)
`ModuleDeclarationHelper::Finish` has a second pass manager behind `_exportVerilog`, which is
true only when no `mlirModule` is passed; the only instance (`DeclareCore`) always passes one,
so that path is dead code (left untouched).

**What changed.** Only (c): `pm.enableVerifier(VerifyAllPasses())`, with `KG_BACKEND_VERIFY`
(`kg::EnvSwitch`, `output_timing.h`) restoring upstream's behaviour exactly. Without the
switch, one `mlir::verify` of the module after the whole pipeline (after ExportVerilog wrote
its string, before it is returned) keeps the property that invalid IR coming out of a pass
is rejected with upstream's message, "CIRCT pass execution failed", and a dump. (a) and (b)
are kept as upstream has them (see the failed design below for why).

**What is not identical, by construction, and why it is accepted.** Only on a module that a
CIRCT pass turns invalid (a CIRCT bug; our own IR is checked by (a) and (b) unchanged):
upstream stops at the first pass whose output fails to verify, with that pass's diagnostics
and the module as that pass left it; now the remaining passes run on the invalid IR first
(they may crash instead), and the final verify reports the final module. And if a later pass
repairs or deletes what an earlier one broke, the fork writes RTL where upstream rejects.
Since 2026-12-21 the module is also verified before ExportVerilog, so the exporter never walks
an invalid one; `KG_BACKEND_VERIFY=1` is upstream's behaviour exactly. No program in any
suite reaches that path: no reference output (stdout/stderr of every suite in
`out/9932d2e6cbfc/`) contains "CIRCT" or an MLIR `error:` diagnostic.

**Proof of failure behaviour for our own invalid IR** (mutation test, 2026-12-21): a
throw-away build (`target/backend-mut`, not committed) inserted a `comb.concat` whose result
type is wrong (i1 → i7) either into the first pipeline's first stage or into the design body,
just before `addPipelineSrcs`. Replayed `bench/data_bits.k` and
`logic-DEFAULT/array_test_cases` with `KG_BACKEND_VERIFY=0` and `=1`: identical exit status
(41), stdout (the dump + `Error: CIRCT pipeline verification failed` / `Error: CIRCT
verification failed`), stderr (MLIR's two `error:` lines) and output files, both cases.

**Failed design first (recorded so nobody repeats it).** The first version also replaced
(a)+(b) by one quiet whole-module verify (diagnostics swallowed by a
`ScopedDiagnosticHandler`) and, only on failure, replayed upstream's per-pipeline checks. The
argument was "adding sources to pipeline *j* changes nothing pipeline *k*'s verification or
dump reads". The mutation test above refuted it: the dump of the failing pipeline printed
`%20684:2 = "pipeline.scheduled"(...)` where upstream printed `%19068:2`. Printing a
non-isolated op numbers SSA values across its enclosing isolated scope, so the `pipeline.src`
ops added to *other* pipelines (which upstream had not yet added when it threw) shift the
numbers. Since (a)+(b) cost only 0.005–0.05 s, they were simply kept.

**Measured** (2026-12-21). `KG_BACKEND_TIMING=1`, verify on (`KG_BACKEND_VERIFY=1`) → off,
one run each, seconds:

| | cache.k | array.k | bits.k | float.k |
|---|---:|---:|---:|---:|
| pass pipeline (lowering + ExportVerilog) | 0.576 → 0.363 | 0.633 → 0.296 | 0.135 → 0.094 | 2.594 → 1.316 |
| the final verify it adds | 0.015 | 0.012 | 0.003 | 0.034 |
| Write Output | 0.786 → 0.580 | 0.853 → 0.524 | 0.201 → 0.165 | 3.739 → 2.297 |

Interleaved (`backend-ab.py bench --ref target/backend-base --new $NEW --suite bench --runs
3`; base = `ad8a519`, i.e. before items 1–2; medians, "Write Output" row): cache.k 0.744 →
0.583 s, bits.k 0.191 → 0.161, array.k 1.156 → 0.654, float.k 3.060 → 2.305. Whole-run wall
medians: cache.k 1.509 → 1.357 s; the others are within the machine's noise (other agents
were running; unchanged passes such as ScheduleBasicBlock moved by ±25% between sides).

**Exactness** (full ab, 2026-12-21): 2757 same, 36 same-modulo-loc-order, 260
both-failed-same (258 rejected, 2 `signal 11` on both sides), 0 DIFFER; `logic-MEM2REG`
under `KG_BACKEND_STABLE_ORDER=1` against the pristine-stable build: 92 same, 4
same-modulo-loc-order. Suite CPU totals (all but MEM2REG): ref 1467.9 s, new 1215.8 s (the
ref side is from cache, recorded at another time, so this ratio is indicative only).

## 3. Location construction memoised (2026-12-21)

**What upstream does.** Every MLIR operation built from an IR operation gets
`OperationToCirctLocation(op)`: for each of the op's `FileAndLineNumber`s,
`FileAndLineNumberToCirctLocation` builds a `FileLineColLoc` (calling
`GetSourceFileNameWithoutLeadingPath`, a string strip, per call) and, with a call stack,
`CallStackToCirctLocation`: `GetLimitedCallstackFromIndex` (copies the full `std::stack`,
then a `std::list`, then a second stack, up to `--max-stack-depth` frames) and one
`NameLoc`+`FileLineColLoc`+`CallSiteLoc` (+ a `StringAttr` for the function name) per frame.
Many call sites call it several times for one op (e.g. once per operand through
`AdjustValueWidth`). All of it ends in MLIR's uniquer, which returns the attribute that
already exists.

**What changed.** `FileAndLineNumberToCirctLocation` remembers its result per (file, line,
column, call-stack index or none) in a hash map, active only inside a `LocationMemoScope`
(RAII, created at the top of `CompileVerilog`, so its lifetime is one program's output and
it can never outlive the `MLIRContext` it points into; it also checks the program and
context it was made for). `FusedLoc::get` per op is unchanged.

**Why exact.** The function is pure for the duration of `CompileVerilog`: the call-stack
table, `--max-stack-depth`, and the source file table do not change, and the result is a
uniqued attribute. On a memo hit, upstream would have repeated a sequence of `::get` calls
that all return existing attributes (the identical sequence ran on the first call), so no
attribute is created, skipped or created in a different order. The map is only looked up,
never iterated.

**Measured** (2026-12-21, `target/stage.py 3 ...`: 3 interleaved runs per library with
`KG_BACKEND_TIMING=1`, medians; before = commit `ffc1dd3`'s library, after = this):

| | cache.k | array.k | float.k |
|---|---:|---:|---:|
| build MLIR (debug views, basic blocks) | 0.068 → 0.050 | 0.117 → 0.046 | **1.190 → 0.102** |
| Write Output | 0.771 → 0.762 | 0.866 → 0.770 | 4.956 → 2.195 |

(`float.k`'s Write Output also shows the pass pipeline 3.25 → 1.70 s in these runs, which this
change cannot explain — machine noise; the build-MLIR row is the change's own, and it was
1.47/0.92 → 0.13/0.18 in two more single runs.)

**Exactness** (full ab, 2026-12-21): 2762 same, 31 same-modulo-loc-order, 260
both-failed-same, 0 DIFFER; MEM2REG under `KG_BACKEND_STABLE_ORDER=1` vs pristine-stable:
93 same, 3 same-modulo-loc-order.

## 4. MLIR threading (investigation and experiment, 2026-12-21)

**Where threading could act.** The context is created with `Threading::DISABLED`
(`compiler.cpp`, not this area). `MLIRContext::disableMultithreading(bool)` can be flipped at
run time outside a multi-threaded execution (it creates or destroys the context's
`DefaultThreadPool` and switches the uniquers to locking), so the experiment needed no change
to `compiler.cpp`: threading on around `pm.run`, restored by an `ExitScope`. With threading
on, MLIR parallelises (a) the nested `hw.module` pipelines (ExplicitRegs, HWCleanup,
LowerHWToSV, HWLegalizeModules, PrettifyVerilog) and the `kanagawa.design/container` ones,
(b) inside ExportVerilog, the nested `PrepareForEmission` pipeline over modules and
`SharedEmitterState::emitOps(parallelize=true)` — each module emitted into its own buffer,
then concatenated in list order, (c) `mlir::verify` over isolated-from-above ops. The
module-level passes that dominate (Canonicalizer, CSE, LowerComb, LowerSeqToSV,
KanagawaPortrefLowering, LowerESIBundles, …) run on `builtin.module` and do not
parallelise. None of our code runs inside `pm.run`, so the backend's global state
(`g_compiler`, the register table) is not touched by the pool's threads.

**Measured** (build `target/backend-thr` = items 1–5 + an experimental switch
`KG_BACKEND_MLIR_THREADS`, not committed; `target/stage.py 3`, same library, medians,
seconds; mode 0 = off, 1 = whole pipeline threaded, 2 = ExportVerilog alone in a second
pass manager, threaded):

| lowering + ExportVerilog | cache.k | array.k | bits.k | float.k |
|---|---:|---:|---:|---:|
| first measurement: off → mode 1 | 0.482 → 0.591 | 0.376 → 0.337 | 0.134 → 0.165 | 1.680 → 1.246 |
| second: off / mode 2 / mode 1 | 0.788 / 0.599 / 0.753 | 0.338 / 0.300 / 0.321 | 0.109 / 0.101 / 0.109 | 1.384 / 1.209 / 1.083 |

Third measurement, 5 interleaved runs, off / mode 2: cache.k 0.581 / 0.591, array.k
0.605 / 0.417, bits.k 0.109 / 0.109, float.k 1.304 / **1.460** (worse); child CPU cache.k
1.85 → 2.01 s.

Whole-pipeline threading hurts small programs (the uniquers lock on every attribute `get`,
and the conversion passes create many) and helps only `float.k`; ExportVerilog-only threading
was not worse anywhere in these runs and saved 0.04–0.19 s. Child CPU rises slightly (cache.k
1.76 → 1.98 s). The machine was shared with other agents throughout, so differences under
~10% are within noise.

**Exactness of mode 2**: two full ab runs (all suites but MEM2REG, the second with this
side's cache moved aside so every program re-ran), `KG_BACKEND_MLIR_THREADS=2`: run 1 2761
same, 32 same-modulo-loc-order, 260 both-failed-same, 0 DIFFER; run 2 2756 / 37 / 260, 0
DIFFER. Why it is safe in principle: PrepareForEmission runs per `HWEmittableModuleLike`
(isolated from above; it only reads the parent's lowering options); `emitOps` prints each
module into its own buffer and concatenates in list order; diagnostics from parallel passes
are ordered by MLIR's `ParallelDiagnosticHandler`; uniqued attribute pointers may differ,
which only feeds the already-nondeterministic location order (§6).

**Decision: not landed.** Exact, but the gain is not measurable above this machine's noise
(the third measurement has `float.k` slower) and it costs CPU. The production version
(second pass manager, `KG_BACKEND_SERIAL_EXPORT` to keep upstream's) is saved as
`target/scratch/threaded-export.patch` (worktree-local, not committed). Worth one more
measurement on a quiet machine, with `--jobs 1`, before discarding for good.

**2026-12-24: threads did land, after the modules were taken apart** (§8).

## 5. JSON output: serialised into one string, values moved instead of copied (2026-12-21)

**What upstream does.** `RtlMap.json` and every `.pdrpt` report are `JsonValue` trees
(`std::variant` with `std::map` objects and `std::vector` arrays) written by `~JsonWriter`:
`ToString` → `WriteToStream` into an `ostringstream` (each scalar through `operator<<`,
indentation one `' '` at a time, and every string escaped through an `ostringstream` of its
own), then the string is written. Building the trees copies deeply: `AddMember`/`PushBack`
take `const JsonValue&`, so every nested object is copied into its parent, and the parent
into its parent (`jsonBasicBlocks` — the whole per-block RtlMap — is copied once more into the
document; `~ReportBuilder` copies the report's entire `data` array into the document).

**What changed.**
- `JsonValue::AppendTo(std::string&)`: the same bytes appended to a string; strings escaped
  by copying clean runs and appending escapes (`\u00XX` in lowercase hex, as
  `std::hex/setw(4)/setfill('0')` printed it); integers by `std::to_string(long long)` (what
  `ostream << long long` prints; the backend sets no locale); non-integer numbers still go
  through upstream's `ostringstream` code. `ToString` uses it; `WriteToStream` is kept,
  unchanged, as the reference implementation.
- `AddMember(key, JsonValue&&)` / `PushBack(JsonValue&&)` overloads (and one on
  `JsonWriter::AddMember`); `std::move` at the 24 call sites in `verilog.cpp` and 11 in
  `report.h` whose argument is dead afterwards (each checked: the locals are not read after
  the call; `_compileContext`'s pointers to the per-block arrays are reset two lines later
  without being used). Temporaries (`SerializeString(...)`, `.Move()`) bind to the new
  overloads by themselves. Same tree, same order (objects stay `std::map`-ordered).

**Proof of the serialiser** besides ab: `backend/tests/json_value_equivalence.cpp` (new,
standalone) compares `AppendTo` with `WriteToStream` on 200 000 random documents × pretty /
compact × three starting indents — 1.2 M comparisons, all equal. Shown load-bearing:
uppercase hex digits, or `/` left unescaped, each make it print MISMATCH.

**Measured** (2026-12-21, `target/stage.py 3`, before = `79134c9`, medians, seconds):

| | cache.k | array.k | float.k |
|---|---:|---:|---:|
| JSON serialise and write (RtlMap + report) | 0.140 → 0.014 | 0.095 → 0.012 | 0.269 → 0.025 |
| RtlMap.json + closing files | 0.065 → 0.008 | 0.067 → 0.010 | 0.149 → 0.020 |
| path length report (inclusive) | 0.109 → 0.023 | 0.041 → 0.008 | 0.152 → 0.032 |

**Exactness** (full ab, 2026-12-21): 2758 same, 35 same-modulo-loc-order, 260
both-failed-same, 0 DIFFER; MEM2REG under `KG_BACKEND_STABLE_ORDER=1`: 93 same, 3
same-modulo-loc-order.

**Not done (small):** the SV text itself goes ExportVerilog → `std::string` →
`std::ofstream` (the write is 1–5 ms for 39 MB); streaming ExportVerilog straight into the
file would save one copy and the string's growth, not worth its risk to the "`Str()` before
`Generate()`" ordering (§1).

## 6. The reference's nondeterminism: the order of fused locations (investigation, 2026-12-21)

**Symptom.** On a few programs (31–38 per full ab, e.g. `bench/numeric/float.k`,
`unaligned.k`, `datetime.k`, `optimization_test_cases`) the `// {...}` location comment of
some `.sv` lines lists the same items in a different order from run to run of the *same*
library. Example (`float.k`, `test_test_runner_main.sv`, an `assert` line, item 3 of 8):
run A has `{{…{unsigned.k:28:12 <- 'int_to_float<int64, …>'(internal.k:181:35)} <- …}`
where run B has the item with `internal.k:142:35`, and vice versa further on.

**Cause** — CIRCT, `lib/Conversion/ExportVerilog/ExportVerilog.cpp` (submodule pin, CIRCT
`d8bbbc6e`):

1. `LocationEmitter` (line 486) collects the locations of an operation — or of every
   operation folded into one emitted statement/expression (`SmallPtrSet<Operation *, 8> ops`,
   lines 4246ff.) — into a `SmallPtrSet<Attribute, 8>` via `collectAndUniqueLocations`
   (line 467, flattening `FusedLoc`s). A `SmallPtrSet` iterates in insertion order while it
   has ≤ 8 elements and in pointer-hash order beyond; the `ops` set's order is likewise
   pointer-hash order beyond 8. Pointers are heap addresses: they differ from run to run.
2. `emitLocationSetInfoImpl` (line 638) then sorts the `CallSiteLoc`/`NameLoc` items with
   `sortLocationVector` → `llvm::array_pod_sort` (`qsort`) using `compareLocs` (line 439).
   The comment there says the sort exists *because* set iteration is nondeterministic.
3. **But `compareLocs` is not a consistent comparator**: `compareLocsImpl(FileLineColLoc,
   FileLineColLoc)` (line 391) ends `return lhs.getColumn() < rhs.getColumn() ? -1 : 1;` —
   it returns **1, never 0, for equal locations**. `compareLocsImpl(CallSiteLoc, …)`
   (line 400) compares the callees first and returns as soon as that is non-zero. So two
   call-site chains with the *same* innermost callee (`unsigned.k:28:12`) but different
   callers compare as `cmp(A,B) = cmp(B,A) = 1`: the recursion reaches the identical leaf,
   which reports "greater", and the callers are never looked at. Our locations are exactly
   that shape: `CallStackToCirctLocation` builds `CallSiteLoc(callee = leaf or inner chain,
   caller = NameLoc(function, FileLineColLoc))`, and one source line inlined from several
   call paths gives many chains with one leaf. With an inconsistent comparator `qsort`'s
   output depends on its input order — the pointer order of step 1.

**How to make it deterministic.**

- *On our side, byte-compatibly with upstream: not possible.* The order is decided inside
  ExportVerilog from heap addresses; nothing we build changes the comparator, and any
  rewrite of the comment text after the fact (re-sorting the items consistently) would also
  change lines that upstream emits deterministically today (with ≤ 8 locations and a
  deterministic insertion order the inconsistent comparator still yields one fixed order,
  which a consistent re-sort would not reproduce). Such a re-sort would pass the harness
  only as "same-modulo-loc-order".
- *Patch to carry against CIRCT (two lines)*: in `compareLocsImpl(FileLineColLoc …)` return
  0 when the columns are equal (`if (lhs.getColumn() != rhs.getColumn()) return
  lhs.getColumn() < rhs.getColumn() ? -1 : 1; return 0;`), and start `compareLocs` with
  `if (lhs == rhs) return 0;`. Then for the location shapes we generate (FileLineCol,
  NameLoc, CallSiteLoc trees; UnknownLoc is a singleton) the comparator is a total order in
  which only identical (uniqued) attributes compare equal, so the sorted order is unique
  whatever `qsort` gets. Output would then differ from today's reference exactly on the
  lines that are already nondeterministic (graded as same-modulo-loc-order), and become
  reproducible. This is an upstream CIRCT bug worth reporting as such.
- *Without rebuilding LLVM/CIRCT*: our library links CIRCT from static archives, so a
  patched copy of `ExportVerilog.cpp` compiled into `libkanagawa-backend` would take the
  place of the archive member (the linker pulls an archive member only for symbols still
  undefined; a complete copy defines them all). Workable, but it means vendoring a 7k-line
  CIRCT file that must track every CIRCT bump; the CIRCT-side patch is the better home.

## Hazards and tool notes found on the way

- **LLVM/MLIR are built without RTTI, the backend with it**: deriving from any MLIR class with
  an out-of-line key function (`PassInstrumentation`, `TimingManager`, …) fails to link
  (`typeinfo for mlir::PassInstrumentation`). Use MLIR's own implementations, or compile the
  one file with `-fno-rtti` (needs a CMake change).
- **`scripts/backend-profile.py` can hang**: on `float.k` (thread pool) `sample … -mayDie`
  did not exit after the worker ended (twice, ~50 min, the sample file never written); once
  it wrote no file at all. `cache.k` profiles fine. A timeout around `sampler.wait()` would
  help.
- **`logic-MEM2REG` numbering follows heap addresses** (GlobalDataPropagation): any change in
  allocation pattern flips a few programs; the same library gave three different `.sv`
  hashes in six runs in one directory. Graded under `KG_BACKEND_STABLE_ORDER` (lead's
  `fa508c2`).
- `ModuleDeclarationHelper::Finish`'s own pass manager (`_exportVerilog`) is dead code: the
  only instance always passes a module.
- `JsonValue` objects serialised non-pretty print `{}` for every object regardless of its
  members (upstream bug, preserved; nothing calls it non-pretty today).
- Two corpus programs die with signal 11 on both sides (`both-failed-same`).

## State after this round, and what to do next (ranked)

Output stage on the bench programs, before (`ad8a519`) → after (`dd5427c`), from the
measurements above (Write Output, seconds, medians of different sessions, so indicative):
`float.k` ~3.06 → ~1.6–2.1, `array.k` ~1.16 → ~0.45–0.77, `cache.k` ~0.74 → ~0.6–0.8
(machine load varied 2× between sessions; the per-stage rows in §2, §3, §5 are the
reliable before/after). What is left is almost entirely CIRCT's pass pipeline
(`cache.k` profile after: 80% of the output stage under `PassManager::run`; our MLIR
construction ~19%).

1. **Fix CIRCT's `compareLocs`** (§6; two lines, carried as a patch on the CIRCT build):
   removes the reference's only run-to-run nondeterminism in `.sv` and lets the harness drop
   `--allow-loc-order` for builds that carry it. Value: exactness tooling, not speed.
2. **Threaded ExportVerilog** (§4): exact; measure on a quiet machine; expected 0–0.2 s on
   large designs, nothing on small ones.
3. **CIRCT pipeline hot spots** (need CIRCT changes, i.e. a CIRCT patch policy):
   `kanagawa::PathOp::canonicalize` → `ScopeOpInterface::lookupInnerSym` is 8% of the
   `cache.k` output stage (a linear lookup per canonicalisation; a symbol cache would remove
   it); Canonicalizer ×3 + CSE + LowerComb + LowerSeqToSV are the rest (float.k:
   0.26+0.08+0.16+0.13+0.11 s). Exactness would again be graded by ab.
4. **Per-program fixed cost** matters for the corpus total (2874 of ~3100 programs take
   < 0.5 s of CPU; together 117 s of the ~1250 s total): on a small program the output stage is
   ~19 ms, of which the pass pipeline ~12–15 ms spread over ~40 passes; process start, the
   34 MB dylib load and dialect loading are outside this area but likely larger — measure
   with a worker that serves many programs (the lead's "worker reuse" lever).
5. Small, exact, not done: `addPipelineSrcs` (0.03–0.08 s on float.k: one `findStage`
   parent walk per operand); `AttachNameHintToValue` builds `std::string("sv.namehint")`
   per call; `resource_usage.cpp`/`serialize_ir.cpp` JSON trees could get the same
   `std::move` treatment as RtlMap (only matter with `--resource-usage` etc.).

## 8. Modules apart, and in parallel (2026-12-24, Windows)

§4 stopped at the passes that are declared on `builtin.module`. Each `hw.module` now has a
`builtin.module` of its own while they run (`ModuleShards`, `circt_util.cpp`), so all of them
are nested passes. What makes that the same computation, and what does not:

- `hw.module` is isolated from above, and the greedy driver's worklist, the constants that
  folding hoists, CSE's scopes and every partial conversion stay inside one module anyway.
- `LowerESIBundles` and `LowerESIPorts` are the exceptions: they change a module's ports and
  all its instances, and crash on an instance whose module is absent (the instance graph has a
  null node). They run on the modules with ESI ports and their users, put back together. The
  bundle pass also rewrites *every* operation greedily, with region simplification; leaving
  that out for the other modules changes the output.
- `LowerSeqToSV` replaces the `hw.module` operation when it converts clock ports: no pointer
  to one survives the passes.
- The first canonicalizer matters for modules that never see a container: blocks are modules
  from the start, so the shards have to exist before the first pass, not after
  `KanagawaContainersToHW`.

**Threads.** Eight: `float.k` gains 1.35 / 1.44 / 1.45 / 1.45x with 4 / 8 / 16 / 32, and each
costs memory (peak commit 782 → 1010 MB with 8, 1282 with 32). A design of under 3,000
operations gets none: a syntax-suite program takes as long as before. The largest module is one
piece of work, 30% of `cache.k`'s text, 11% of `float.k`'s, 27% of risc-v's, 59% of `bits.k`'s,
so it bounds the rest. It can be anywhere in the design (223rd of 358, 108th of 219, 140th of
468, 13th of 40), so the threads are given the modules by size; lowering them from the last one
on, and exporting them in either direction, was slower. `KG_BACKEND_MLIR_THREADS` sets the
number, 0 for none. LLVM's thread pool is not usable as it is: threads get the executable's
default stack (1 MB; `designated_initializer.k` and `compare_operand_width.k` at `-O0` overflow
it), `llvm::thread` with a size *commits* it on Windows, and a thread that waits for its group
may start any other task.

`KG_BACKEND_THREADS` limits them with all the others of the backend (`thread_allowance.h`): the
main thread waits for the pool, so a limit of N gives it N; with 1 there is no pool. The two
reports beside the Verilog (`side_task.h`) have a thread only where the limit exceeds the
pool's eight, and are put together by the main thread otherwise.

**No thread may be left when the process ends.** With MLIR's threads on, CIRCT's
`transformReduce` (`LowerSeqToSV`, `getBuriedRegs`) uses `llvm::parallel`, whose executor is
apart from the pool: a thread for every core, never joined before the static destructors. Its
destructor waits until all have been started, by the first of them. `ExitProcess` stops the
threads before it runs destructors, so a process that ends within those milliseconds never
does: 22 of 6,000 runs of small recordings with `KG_BACKEND_MLIR_THREADS=8`, 48 at a time, the
files complete and exit code 40 set. An identity run with that setting had met it once, at 10
at a time. So `llvm::parallel::strategy` asks for one thread, with which it starts none; 6,000
such runs all ended.

An exception must not leave a task of MLIR's `parallelFor`: the deferred `std::async` behind it
keeps it, and nobody asks. So no `assert` of ours in one, as it throws in release builds.

What a review of this section found that the recorded programs do not show, or hardly ever:

- **Errors keep the order of the design only if somebody sees to it.** MLIR sorts the
  diagnostics of a parallel loop by the loop's index, which is the module's rank by size here.
  User text can cause errors in the exporter: `print("{{{{70}}}}\n")` is an operand to
  `sv.verbatim`. `ExportModules` therefore has its own loop, with the place in the design as the
  index. `mlir::verify` needs nothing: it goes through the design in order.
- **A CIRCT pass that fails on a module is still not the same** as in the whole design, where
  the pipeline ends with that pass: the other modules go on, may add errors of their own, and
  are printed as they are at the end. The one failure that 2,683 recordings with other options
  have (`--code-coverage`: "failed to legalize operation 'kanagawa.container.instance'") is in
  the container passes, which see the whole design, and is the same.
- **The reports beside the Verilog share the `Compiler`** with it: `ClampStringLength`'s map and
  the stage times have a mutex each. Anything else a report calls must not change state.
- **`llvm::parallel` must stay off**, as above. With a delay put into its executor after the first
  thread, 8 of 8 runs of `cache.k` and of `loop_test_cases_1.k` hang without that, with default
  settings too, and none with it. What is left at the end are the idle pool threads behind two
  `std::async`.
- **RTTI.** CIRCT and LLVM have none, the backend does, and off Windows a vtable that is made in
  one of our files needs the base's typeinfo. Hence `export_modules.cpp` and
  `mlir_thread_pool.cpp`, compiled with `-fno-rtti`; a Windows build shows nothing.

**Medians**, seconds, interleaved runs. The first five columns are from one session (16 runs of
`cache.k`, 6 of `float.k`), each later pair of columns from another:

| | before | modules in parallel | paths | strings, JSON | files | reports beside | symbols | largest first |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `cache.k`, whole backend | 1.110 | 0.877 | 0.826 | 0.785 | 0.768 | 0.757 → 0.747 | 0.747 → 0.740 | 0.751 → 0.722 |
| `float.k`, whole backend | 3.531 | 2.334 | 2.336 | 2.303 | 2.226 | 2.226 → 2.216 | 2.216 → 2.191 | 2.188 → 2.113 |

**Not done, because it is not exact**: verifying the pipelines with the rest of the module
instead of each after `addPipelineSrcs` (0.006 s of `cache.k`, 0.02 of `float.k`). A pipeline
that is invalid would be printed after the ones behind it have changed, and the `.sv` would have
one line break more.

## 9. What `-O0` showed (2026-12-24, Windows)

Every timing so far was at the default optimisation level. At `-O0` three programs of the test
library had not ended after 25 minutes, with this backend or the unchanged one. Two causes, both
quadratic, both there at every level and only too small to notice:

- **`HWCleanup` merges each always block into the next one of the same clock**, and what was
  merged before moves again every time: `transferNodesFromList` writes to every operation moved.
  84% of `bits.k`. It does the same with `` `ifdef ``s, initial blocks and neighbouring ifs.
  `MergeBlocks` (`merge_blocks.cpp`) runs before it and makes the same merges from the back, so
  that an operation moves once; the operation that stays is the last one, as there, and one with
  SV attributes is merged with neither neighbour, as there. `HWCleanup` still runs, finds nothing
  left to merge, and would do it if it did.
- **The path length report made a `PathLengthTracker` for each pipeline stage**, with an entry for
  every register of the program, all to be cleared: 59% of `array.k` after the first fix. One
  tracker serves all stages now, and `Reset()` clears the entries that were set.

Backend alone at `-O0`, seconds, one run each, the machine in use:

| | unchanged | before | after |
|---|---:|---:|---:|
| `bits.k` | 23 | 14.1 | 2.6 |
| `array.k` | 177 | 122 | 7.7 |
| `toeplitz.k` | over 1,500 | over 1,500 | 10 |
| `float.k` | over 1,500 | over 1,500 | 38 |
| `bank/schedule.k` | over 1,500 | over 1,500 | 78 |

What is left of `schedule.k` is spread over the passes, `LowerSeqToSV` first with 15 s.
