# The optimization passes: what is skipped, and the tables

*Written 2026-12-24, on Windows. `optimize.cpp`, `optimize_lut.cpp`, `control_flow_graph.*`.*

## 1. Skipping passes

`Optimize` ran its 25 passes over every function until nothing changed anywhere. Now
`OptimizationHistory` knows what changed since a pass last found nothing (`ChangedBlocks`), by
function and block, and the table of passes in `Optimize()` says what each one reads (`Reads::`).
A pass is left out where all it reads is unchanged. "Found nothing" counts only if the
control-flow graph that the pass was given was current. The order of the passes, of the functions
and of register numbers is untouched.

**A pass that starts to read more than its `Reads::` says is skipped wrongly, and nothing will
tell you, except `KG_BACKEND_OPT_CHECK=1`**: it runs what would have been skipped and throws if that
changes the IR. Run it over the corpus after changing a pass; it is about four times slower.

## 2. Liveness and known bits

- `ValidateLocalsAreWritten` follows each live register once instead of iterating over sets. Its
  fast path can only say that there is nothing to report; anything else runs the original, which
  has the message.
- `BitConstantPropagation` keeps the known bits only of registers that another block reads, or one
  they are renamed to. `KG_BACKEND_BCP=check` compares those with upstream's solver, and all keys.

## 3. Tables

- `RegisterMap<T>`: an array by register index that is forgotten by advancing a number. Only as
  `static thread_local`, and a function that has one must not be entered again while it uses it.
  `ReleaseAll()` at the end of `Optimize()` returns the memory.
- `Operation`'s renaming tables are flat and sorted. Inserting one by one is quadratic: build the
  sequence and adopt it (`adopt_sequence`), as `Rename` does.
- `SerializeFunction` and `SerializeProgram` write to `std::cout` themselves; a check has to use
  `SerializeBasicBlock`.

## 4. Tried and dropped

- `ConstantPropagation` passing on only new values when a block is visited again: 3,360 of 8,094
  visits of `risc-v.k` qualify, and it is not faster (0.992x).
- Keeping the truth tables of binary operations: no change that could be measured.
- Optimizing functions on several threads was not tried. One function has 29,000 of the 40,000
  operations of `risc-v.k`, and registers are numbered in one table for all.

## 5. What is left

About 17% of `risc-v.k`, spread over the 25 passes, none above 3%.
