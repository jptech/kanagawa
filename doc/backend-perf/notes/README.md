# The lanes' notes: how to read them

*Written 2026-12-21, when round 1 closed. Where the work stands is
[`../plans/backend-performance.md`](../plans/backend-performance.md); read
that first.*

Round 1 was five agents ("lanes"), each in a worktree and on a branch of its
own, each keeping a running log. The logs are kept as written, so they say
"this branch", "the lead" and "not yet" about a day that is over.

| Notes | Files of `backend/cpp` |
|---|---|
| [`bit-constant-propagation.md`](bit-constant-propagation.md), [`bcp.md`](bcp.md) (what the pass reads and writes, for a driver that would skip calls) | `optimize_lut.cpp`, `data_flow_work_list.h` |
| [`scheduler.md`](scheduler.md) | `schedule.cpp` |
| [`branch-and-bound.md`](branch-and-bound.md) | `branch_and_bound.*`, `local_data_propagation.*`, `thread_pool.*` |
| [`output-stage.md`](output-stage.md) | `verilog.cpp`, `circt_util.cpp`, the JSON writers |
| [`optimizer.md`](optimizer.md) (round 2) | `optimize.cpp`, `optimize_lut.cpp`, `control_flow_graph.*` |
| [`ir-generation.md`](ir-generation.md) | `ir.cpp`, `parse_tree.cpp`, `enumerate_function_instances.cpp`, `compiler.cpp`, `place.cpp` |

## What has changed since they were written

- **The branches and worktrees are gone** (`be/*`, `../kgrust-be-*`). Paths
  inside them, and `<primary>/target/backend-ref`, are now `target/…` of the
  `backend-perf` worktree. The table below translates their commits.
- **The stable order is the default**, so `KG_BACKEND_STABLE_ORDER=1` in
  their commands is redundant, and `backend-pristine-stable` is the oracle
  (`scripts/build-backend-fork.sh --oracle`).
- **`assert` throws in release builds** (`ship_assert.h`). A sentence that
  has one compiled out is wrong (journal §19).
- **Of their "what next" lists, done**: the search's self-test mutants and
  its corpus-wide check; every check mode on the integrated tree; the
  scheduler's switches in the cache key; the scheduler's risc-v measurement.
  **Written and parked** in [`../../backend/parked/`](../../backend/parked/):
  the packed plan pool, threaded ExportVerilog, removing `allowMutation`.
  **Reverted**: Enumerate's parent chain (`43e127a`, by `13cc7a1`: no
  measurable gain). **Waiting for the maintainer**: everything that changes
  CIRCT. The rest is open; the plan's §5 ranks it across lanes.

## Their commits, on `backend-perf`

Found by `git patch-id` before the branches were deleted: each pair is the
same patch. The left column will stop resolving when git prunes it.

| In the notes | On the branch | |
|---|---|---|
| `0bb4ec8` | `835c4e0` | backend: TryLookupFunctionByName scans flattened names without copying them |
| `177ed5f` | `b93779b` | backend: Placement::Run's pairwise forces vectorised, every float operation unchanged |
| `1b1d719` | `0893a56` | backend: CallStack is a std::stack over std::vector, not std::deque |
| `2109e3f` | `43e127a` | backend: Enumerate's recursion check walks a shared parent chain |
| `40efde8` | `fa508c2` | backend: KG_BACKEND_STABLE_ORDER, GlobalDataPropagation by creation order |
| `578fe27` | `3e6941e` | backend: KG_BACKEND_TIMING=1, a per-module time report on stderr |
| `58508cd` | `fa508c2` | backend: KG_BACKEND_STABLE_ORDER, GlobalDataPropagation by creation order |
| `5b315e3` | `7855beb` | backend scheduler: rank the delay candidates on keys computed once |
| `79134c9` | `c42f4c8` | backend: memoise source locations while writing one program's MLIR |
| `7ac11b1` | `74835e3` | backend: IR generation moves finished Operations into their blocks |
| `7b8fe67` | `af2564d` | backend/cpp: the library exports only its C API (macOS) |
| `8bfb75b` | `e462bf1` | backend: IRContext::GetCallStackIndex answered once per pushed function instance |
| `a120d3a` | `0f02862` | backend: KG_BACKEND_TIMING=instructions counts retired instructions |
| `a2245e0` | `ee70d01` | backend: the grouped search stores only the vectors that survive, and scans them by block |
| `ad8a519` | `5cc0d15` | backend-ab: an internal error's stack frames are the build's, not the run's |
| `b92f552` | `fa508c2` | backend: KG_BACKEND_STABLE_ORDER, GlobalDataPropagation by creation order |
| `dd5427c` | `6c9ceca` | backend: JSON output appended to one string, values moved into their parents |
| `e133204` | `923f9aa` | backend: LocalDataPropagation searches a table-driven objective, not a callback |
| `eb88072` | `c065feb` | backend-ab: --variants, and the backend's switches are part of a cached run |
| `ffc1dd3` | `24b3f67` | backend: the CIRCT pass manager's per-pass verifier only under KG_BACKEND_VERIFY |
