# The faster backend

This fork of [microsoft/kanagawa](https://github.com/microsoft/kanagawa)
carries a faster version of the C++ backend (`compiler/cpp`). It is not a
Microsoft release. The language, frontend and libraries are upstream's.

## Results

Measured 2026-12-21 on a 16-core M3 Max, on top of upstream `98a2d8c`. Backend
time alone, with the same compiler and flags on both sides:

| Program | Upstream | This fork | |
|---|---|---|---|
| `data/cache.k` | 4.98 s | 0.97 s | 5.1× |
| `data/bits.k` | 3.50 s | 0.61 s | 5.7× |
| `data/array.k` | 9.36 s | 1.78 s | 5.3× |
| `numeric/float.k` | 14.07 s | 3.04 s | 4.6× |
| `processor/risc-v.k` | 172 s | 18.8 s | 9.2× |

These times have not been taken again since upstream 1.4.0 was merged. The
output has: on 2026-12-23, against unmodified upstream `f9cdc53`, 3,053 recorded
programs gave the same result (37 differing only in the comment order described
below, 260 failing identically in both), as did 96 `--mem-to-reg` programs against
upstream patched to number in creation order. Summed CPU time over the 3,053 was
1,680 s for upstream and 234 s here. The largest RISC-V programs were not in that
run.

A second round, on Windows, is on top of that. Whole compiles, kgrust as frontend, on a Ryzen 9
7950X on 2026-12-24, against upstream 1.4.0 as shipped: 14× to 72×, and 4.1× over where the round
began ([the table and how it was graded](journal.md#2026-12-24-22-round-2-on-windows)).

### Measuring it

[`tools/perf/backend_bench.py`](../../tools/perf/backend_bench.py) times two
builds on programs from `test/library`, and summarises time, memory, the largest
backend stages and whether the output is the same:

    tools/perf/backend_bench.py OLD_BUILD NEW_BUILD

Each is a build directory. Its times are for the whole compile, frontend
included, so its speedups are not directly comparable with the table above.
`--set standard` adds two larger programs, `--markdown` prints tables for a pull
request, and `--help` has the rest. It compares output on these few programs
only; it is not a compliance test.

## Output

The aim is output identical to upstream's. Known differences:

- **`--mem-to-reg` numbering.** Upstream numbers these memories in an order
  that follows heap addresses, so it can vary between builds. This fork uses
  creation order. `KG_BACKEND_STABLE_ORDER=0` restores upstream's order.
- **Order of source locations in comments.** It varies between upstream's own
  runs, and still does here.

The first round was tested on macOS (Apple silicon) only, the second on Windows, and on Linux
for its output but not its speed. The second has not been run on macOS.

## Switches

Behaviour that upstream does not have is behind `KG_BACKEND_*` environment
variables, documented where they are read (start at `compiler/cpp/kg_switches.h`).

`KG_BACKEND_THREADS` is the one to know: the most threads at work at the same time, 1 for none
beside the caller's. By default each stage uses what it has work for. The output is the same with
any number.

## Branches

- `main` mirrors upstream and takes no commits of its own.
- `jptech/perf-work` is where this work happens. Update it by merging `main`.
- The tag `perf-base-98a2d8c` is the backend exactly as it was measured above.
  It builds only with kgrust's scripts; later commits build normally.

## Background

[`notes/`](notes/README.md) explains the individual changes, and
[`journal.md`](journal.md) is the chronological record. Both were written in
[kgrust](https://github.com/jptech/kgrust), where the work began, and are kept
as written: `backend/cpp` there is `compiler/cpp` here, and the `scripts/`,
`backend/` and `docs/plans/` paths and most commit hashes they cite refer to a
kgrust branch that is not published.
