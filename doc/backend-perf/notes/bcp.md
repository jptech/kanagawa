# What `BitConstantPropagation` reads and writes — for a driver that wants to skip calls

*Written 2026-12-21 at the lead's request, from the code of
`backend/cpp/optimize_lut.cpp`, `control_flow_graph.cpp`,
`data_flow_work_list.h` and the driver loop in `optimize.cpp` (read, not
changed). The work on the pass itself is in
[`bit-constant-propagation.md`](bit-constant-propagation.md). Nothing here is
implemented: the driver is the lead's.*

**The lead's measurement** (2026-12-21, optimizer driver): 72–94% of the
pass's time is in calls that return false, and 28–45% (array 33%, cache 29%,
bits 28%, float 45%) is in calls where the function's own operations have not
changed since the pass last returned false on it and no global pass reported
a change in between.

The call in question is `BitConstantPropagation(program, controlFlowGraph,
function, nullptr)` from the per-function table (`optimize.cpp`, "Generates
Opcode::Lut operations"). What follows holds for upstream's implementation
(`BitConstantPropagationReference`) and for the solver that replaced it
alike; where they differ it says so.

## 1. Everything the call reads

**(a) The function's own operations**, enumerated by
`ForEachOperationForward(block, …, Unscheduled)` for every block of
`function._basicBlocks`, in list order: `_startConditionOperations`, then
`_operations`, then every `_stages[i]._operations`. Of each operation:
`_opcode`; `_flags` — and through it **two pointees**, the `LutEntry` array
of `_flags._lut` and the vector of `_flags._gather._entries`; 
`_signExtendSourceMask`; `_src` (type, register index, literal value and
width) and `_dst` (type, register index). It does not read `_locations`,
`_renamingTable`, `_reverseRenamingTable`, `_getSuccessorBlock`,
`_isPredicated` or `_expectNoSourceLocation` of any operation directly. The
order of the blocks in the list and of the operations in each block is
read: the first block is where the analysis starts, and the rewriting sweep
goes in list order.

**(b) The `ControlFlowGraph` object it is handed — which is a snapshot, and
a stale one.** The driver builds it at the top of each round of the
per-function loop, *before* that round's passes run (`KillMoves`,
`ConstantPropagation`, `RemoveDeadJumps`, …, `PackLuts`), and
`BitConstantPropagation` runs near the end of the round with the same
object. From it the pass reads, for the function's blocks: the successor and
predecessor sets, and the renaming across each edge — which the graph's
constructor computed from the operations *as they were at the top of the
round*: for every `Enqueue` whose `_getSuccessorBlock()` returns a block with
`_function == &function`, a copy of its `_reverseRenamingTable`; and per
block the set of local registers written before such an `Enqueue`
(`_renamedWrittenRegisters`) and their originals
(`_originalWrittenRegisters`). So the pass's result is a function of **two
states of the function**: its operations now, and its operations when the
round began. (`_getSuccessorBlock()` may return a block of another function;
the constructor reads that block's `_function` pointer and nothing else of
it.)

**(c) Register table entries.** `program._registerTable[r]._type`, only
through `IsLocalRegisterType` (local or not), for every register that is a
source or destination of an operation of the function; and `._width` for
the local ones among them (through `SourceOperand::Width` /
`DestinationOperand::Width`, in `LowerToLut`, `evalAdd` and the solver's
numbering). The solver additionally reads type and width of a register that
a register with an entry is renamed to on an edge; upstream reads that
register's type (its assertion that every register in a map is local).
A non-local register is never looked at beyond "is it local": an operation
that names one is skipped after its local destinations are forgotten.

*Could another function's pass change those?* A grep for writes
(`_type =`, `_width =` on register descriptions, 2026-12-21) finds none in
the optimizer loop: `optimize.cpp:5298` (`SparseToDenseReg`, after
scheduling), `lower.cpp:7167` (call-site index width, lowering),
`lower.cpp:7476` (bounds on wires/pipeline registers, post-pipeline) and
`ir.cpp:428` (`AllocateRegister`, a new entry). New registers appended by
another function's pass do not matter: the pass only reads entries its own
operations name.

**(d) Configuration, constant for a compile**: `GetCodeGenConfig()._optimize`
and `GetCodeGenDeviceConfig()._supportsLuts` (whether the sweep may rewrite),
`_releaseAssert` (through `assert`), the opcode table
(`CanOpcodeBeLoweredToLut`) and the register-type table.

**What it does not read**: anything about globals beyond their type being
non-local — there are no "known bits of a global"; memories; `_liveInReg`,
`_returnValueReg` or any other live-in/out set of this or another function
(the first block starts from an empty map: parameters are unknown); the
operations of any other function; `program._constantBits` (the driver passes
`nullptr`); `FunctionNode` attributes; and **no static, thread-local or
cached state** — upstream's has none, and the solver's only static is the
value of `KG_BACKEND_BCP`, read once. Each call builds everything it uses
and drops it.

## 2. What a skip would have to establish

A call may be skipped as "would return false again" when *all* of (a)–(c)
are what they were at a call that returned false. Three things in that
sentence are easy to get wrong:

1. **The snapshot.** "The function's operations have not changed since the
   pass last returned false" is not enough. The earlier call ran with a graph
   built at the top of *its* round; if a pass earlier in that round changed
   the function, the earlier call saw new operations with an old graph,
   while the call being skipped would see the same operations with a graph
   built from them. The condition that covers both is: **the function has
   not changed since the top of the round in which the pass last returned
   false** (equivalently: that round's passes before
   `BitConstantPropagation` changed nothing, and nothing changed since).
   What "changed" must cover for the graph: any `Enqueue` added, removed,
   retargeted, or with a different `_reverseRenamingTable`, and any change in
   which local registers a block writes before an `Enqueue`.
2. **The pointees.** An `Operation` copy is shallow: two operations can
   share one `LutEntry` array (and one gather-entry vector). The functions
   that write a `LutEntry` array in place are all in optimize_lut.cpp:
   `FixupLutOp`, `RemoveUnusedLutSourceRegisters`,
   `RemoveUnusedLutSourceOperands`, `RemoveDuplicateLutSourceRegisters`,
   `RemoveDuplicateLutColumns` (all under `FixupLutOps`) and
   `BitConstantPropagation`'s own sweep (`LowerToLut` in its default mode
   does not copy the table of an operation that is already a LUT, and
   `SetConstantLutSources` then rewrites its entries). If a table is ever
   shared between operations of *different functions*, one of those running
   on function B changes what the pass reads in function A without any pass
   on A reporting a change. I did not find where such sharing would be
   created across functions (LUT operations are created in the per-function
   passes with a fresh `AllocateLut`), but I have not proved there is none;
   a change detector that hashes operations should hash the entries, not the
   pointer. Gather-entry vectors: every write I found
   (`optimize.cpp`, `push_back` after a fresh `Create`) is to a vector just
   allocated.
3. **Determinism.** The skip assumes the pass is a function of (a)–(d).
   The solver is: block order comes from the list, the numbering from the
   order of operations, and no address is compared (the graph's
   `std::set<BasicBlock*>` are re-sorted by block index). Upstream's is
   too, except in the corners where its result depends on the allocator
   ([`bit-constant-propagation.md` §5c](bit-constant-propagation.md)).

## 3. What a call that returns false leaves behind

Returning false means the sweep rewrote no operation: the only write to the
IR is under `if (isFinalPass && allowNewLuts && !optimizations.empty())`, and
that branch sets `didChangeIR`. With the driver's `nullptr` for the constant
bit map, such a call:

- **allocates no register** (the pass never calls `AllocateRegister`);
- **allocates no permanent LUT** (`AllocateLut` → `Compiler::Create` is only
  reached in the branch above, so no entry is pushed on the compiler's
  cleanup lists either);
- **bumps no counter and fills no cache**; prints nothing;
- leaves the IR and the register table bit for bit as they were.

What it does touch:

- **The `ControlFlowGraph` object**: `GetSuccessors`, `GetPredecessors` and
  the pre-pipeline renaming use `operator[]` on the graph's maps, so a
  first query about a block with no successors (or predecessors) inserts an
  empty set. No later answer of the graph changes, and the driver discards
  the object at the end of the round.
- **The heap's history**: a call makes and frees many small allocations. A
  skipped call is a different allocation history, so the addresses of
  objects allocated later (basic blocks included) can differ — the same
  hazard as any other change here for the passes whose output follows
  addresses (`--mem-to-reg`, journal addendum of 2026-12-21).
- It can **throw** (an assertion, or `SafeInsert`); a call identical to one
  that returned false does not.

With a non-null constant bit map (the two callers outside the driver) a
call always writes the map, whatever it returns.
