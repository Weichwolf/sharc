# Target architecture

This is the implementation target, not a claim of complete execution. Initial
LLVM lowering executes a limited classic ISA subset. Numerical qualification,
complete control flow, remaining memory instructions and the complete profile
remain open; see [isa-coverage.md](isa-coverage.md) for current evidence.

```text
consumer: CodeImage + CompileOptions -> Core::lower -> SemanticImage (LLVM bitcode)
consumer: link device IR, optimize, cache -> Core::bind -> NativeImage
consumer: Core::install on a stopped owner -> run / run_until -> save / restore
```

The interface, lifecycle, verification layers and benchmarks are defined in
[core-contract.md](core-contract.md) and are not repeated here.

## Ownership and public surface

Expose only include/sharc/core.hpp and memory.hpp as implementation proceeds.
Use namespace sharc and CMake target sharc::core. Keep LLVM types and native-code
details private. Core owns architectural state, progress, failure context and
translation lifetime. Consumers own storage, device models, clocks and scheduling.
One owner executes and mutates a Core. Separate cores can execute independently;
cross-core synchronization belongs to the consumer.

Execution, reset and memory mutation must have explicit ownership and reentry
rules. State inspection returns complete architectural values at resumable boundaries;
it must not force state materialization on every guest instruction. Expose useful
fault context and precise guest prefixes at observable Exact exits. A terminal
Direct host fault defines diagnostics and completed-owner progress only; its
partially materialized register backing is not an architectural snapshot.

## Translation and memory

The consumer declares executable code: spans, instruction entries, variants,
interrupt vectors, transitions and memory layouts. The core decodes that declared
code once during `lower`, normalizes encodings into reviewed architectural
operations and keeps the semantic order of old reads, computation and writes.
Nothing is decoded, compiled or looked up on an admitted execution path. Real
device callbacks are external effects. A code or mapping change through any view
revokes the binding; execution continues only after a declared variant is
installed. Record code identities and dependencies by explicit generation, never
by hashing guest memory at run time.

For Exact images with ordinary regions, a core keeps up to 64 successful
memory bindings. Reinstalling the same native image and variant can reuse
the register and storage pointers, external handoffs and instruction-set
summary. Each record refers weakly to the image. A full table starts over
on the next miss. `set_memory` discards all records. Every installation
still checks the current instruction bytes, including callback-backed
fetches. Direct mode and complete views use the full binding path.

Inside a synchronous data callback, `Core::current_io_instruction()` reports
the absolute core clock, guest PC and variant of the issuing instruction.
The clock includes the retired native prefix and any preceding pipeline delay.
All transfers in the same instruction use its issue clock. The owner can use
this position for peripheral timing while the core retains the native block.
The context is scoped to the active data callback on the owning thread.

The optional `NativeBuilder` interface emits individual native units into
independent LLVM modules. Each variant defines its dispatch, register reload
and spill functions once. The names include the image identity so multiple
images can share a linker. The other units reference those definitions. The
lowerer releases its LLVM module before calling the consumer for native code
generation. The final owner link resolves the native continuations before
installation and preserves code identity with whole-image preparation.

The optional reuse callback lets the consumer supply a matching object before
IR emission. Use the requested export name with the native target and code
generation pipeline to identify cache entries. The consumer verifies the
object and resolves it in the final link. A miss emits the ordinary unit.

### Lowering rules, measured on cpu12 and dsp56300

These rules come from whole-instrument measurements of the Blofeld emulator
(Weichwolf/blofeld-src issues #32, #34, #35). Start with them.

1. **Lower every instruction directly to LLVM IR.** Architectural registers are
   SSA values inside a translation unit. Pass the active hot register set as
   arguments between native units under one `preserve_none` signature and use
   `musttail` for chaining. Load and spill that set only at the owner boundary.
   Do not clone an interpreter step per instruction and rely on the optimizer to dissolve it: dsp56300 did, and it cost 54 to 62 host
   instructions per guest instruction.
2. **One lowering path for the whole instruction set.** No fast subset beside a
   slow general path. In dsp56300 the fast path covered two thirds of the
   executed instructions and the remaining third carried most of the cost,
   including the hottest loops.
3. **Admit a grant before executing it.** Prove enough budget for an acyclic
   unit or select the number of complete loop turns before entering the loop.
   Account a loop grant at its exit. The admitted path has no instruction or
   turn budget checks. A failed grant uses the same instruction lowering in a
   cold exact tail, where instruction checks finish the requested bound.
4. **Compute status bits where they can be observed.** Keep flag recipes until
   a reader or a complete owner exit needs them. Analyze flag liveness across
   static unit edges and admit the successor before dropping dead flag recipes.
   Sticky flags accumulate even when ordinary flags are dead. In the dsp56300
   per-instruction path 33 of 39 host instructions of an ADD were status work.
5. **One processor or numeric mode per prepared unit.** Never emit all modes side
   by side at each site and select at run time. dsp56300 produced 27.8 MB of
   native text that way, and on x86 half of the pipeline slots were lost to
   instruction delivery.
6. **Mark exits cold.** Fault, refusal, bound and unprepared paths carry branch
   weights and stay out of line, so the executed code is dense.
7. **State lives in registers, not in core memory.** Guest RAM is consumer
   storage reached through declared layouts. Use consumer-lent virtual address
   spaces for PM and DM and lower word views over their physical backing.
   Host protection provides the eventual cold I/O boundary; qualify plain
   faulting loads and stores before adding that handler.
8. **Cacheable preparation and complete save and restore from the first usable
   Core.** Both are contract requirements and both were expensive to retrofit.
9. **Idle loops are data.** A firmware loop pass that changes nothing can be
   retired arithmetically up to the run bound; keep the lowering able to prove a
   pass is a fixed point (blofeld-src #35).

A unit has one declared entry into connected control flow. Ordinary direct
calls to distinct declared callees can share the callee unit when the variant
keeps MODE1 and loop addresses stable. Sequential code can also share the next
span if its first instruction has a declared entry. Keep at least 16 instructions
between successive cuts in contiguous code to amortize short transfers.
Each entry retains the MODE1 mask of the original connected path. Use a
direct native tail call when the caller already tested every MODE1 bit the
successor needs. Otherwise use the PC/MODE1 dispatcher. If the destination
needs an unprepared mode, spill the completed transfer for the normal entry
check. Carry the live budgets and pipeline state across both paths. The
successor can stop exactly at its first instruction.

Keep branch delay slots, call continuations and active loop bodies together.
Skip sequential splitting for variant transitions, deferred loops and edits of
loop addresses, and next to changes of instruction set or control state. Bounds
and owner events leave through cold exits. Counted loops with a proved fixed
iteration cost should obtain a whole-iteration grant from the remaining bound
and account at the exit. Guard returns against an altered architectural
return address. These requirements also apply as calls and hardware loops
are added to the initial native subset.

The current native ABI passes R0–R5 and their paired raw values, both ASTAT/STKY
pairs, remaining budgets and any final instruction's cycle overrun as arguments.
The owner exit derives progress from the initial budgets. Other data registers and the
PC-stack depth remain SSA within a connected unit and are materialized at unit
exits. CALL and RTS access individual cells in the owner’s PC stack. Taken
returns end the current grant and admit the checked continuation. Indirect
transfers use a prepared PC/MODE1 dispatcher. Returns may
also select prepared CALL continuations; ordinary indirect transfers admit only
declared entries. The selected caller root survives an exact return bound and
its snapshot. A shared reload and spill handle the pinned set; an explicit
`SHARC_POISON_NATIVE_STATE` build verifies that its old Core fields stay untouched
while native code runs. This build selection changes prepared-code identity.
A consumer can use `CompileOptions::mode1_contexts` to prepare a set of MODE1
contexts. The optional `mode1_context` supplies one additional value. Each
entry compiles the distinct relevant bit patterns of the supplied values. With
neither form supplied, preparation enumerates all relevant patterns. The
native dispatcher checks the context on every entry and resume, and the
artifact identity includes the selection.
Used I/M/L/B fields remain SSA within each unit; unused DAG PHIs are omitted.
A packed 32-bit pipeline argument carries the preceding-compute interlock and
two physical DAG-load dependency tags under the existing native signature.
Owner exits and snapshots preserve the same history. Fixed-cost loop admission
proves empty incoming load history and propagates that fact into its body;
acyclic grants reserve possible stalls and account the actual instruction costs.
Within an admitted block, an unconditional ALU overwrite can make earlier
ordinary ALU flags dead. Carry consumers, comparison history, sticky bits and
exact prefixes retain their architectural effects. Register-bank contexts
include the high bank when a decoded operand can access it.
The stopped-owner `foreground_prefix()` query covers prepared NOP and
unconditional register computation at one nominal cycle per instruction. It
stops at memory, control flow, pending owner-visible pipeline effects and
tracked loop, interrupt, cache and timer boundaries. Consumers use their own
clock and peer deadlines to decide how much of this prefix to execute.

Images prepared with `owner_io_boundaries` support `run_until_before_io`.
The grant stops before a packet that would invoke a synchronous data
callback. The native code checks all selected lanes of that packet before
any of its memory actions. The owner can then publish preceding events
and resume the same packet with a regular grant. Direct accesses within
earlier packets retain the permissions and ordering of the installed
image. A consumer that speculates across writable direct views still
owns their recovery.

A variant can declare additional instruction boundaries in `owner_boundaries`.
Before-owner grants return at these addresses with the pending instruction
unchanged, including within a hardware loop. The foreground query also ends
at the next declared boundary. Regular grants resume execution at that PC.
Every address must begin a decoded instruction in its variant, including in
mixed-width VISA code.

The `local_callbacks` policy permits owner-local synchronous data callbacks
and stops at declared boundaries and timed control instructions, including
interrupt returns and interrupt-clear jumps. Unsettled control effects and an
active core timer require the owner to use ordinary dispatch. The consumer
owns synchronization and recovery of local writes during a speculative grant.

With `local_arithmetic`, the owner also permits BIT writes to MODE1 whose
constant mask touches only ALUSAT and PEYEN. The native path keeps the
ordinary Decode hold, retirement and context change. This permission is
based on the instruction and its mask. It cannot depend on whether an IRQ
bit would happen to keep its current value. Register and memory sources,
other MODE1 bits, timed controls and declared owner addresses retain their
stops. Both local policies require settled control effects on entry.

An image can also opt into `local_cycle_fences`. The stopped owner supplies
a first absolute CCLK deadline and an upper bound on the native grant. Where
the native path can settle that deadline, it calls the owner before the next
packet issues with both the scheduled and settled CCLK. The callback can
publish private data visible through existing bindings. It returns a next
fence strictly after the settled clock and within the grant, or zero to return
control. The callback cannot inspect live guest registers, re-enter the core
or change installed code. Pending delay slots and hardware-loop state
remain live across a data publication. A refill can settle after the
scheduled deadline. The next deadline must be later than that settled
clock. A new internal interrupt latch, timed control instruction or
declared owner boundary prevents continuation. The owner handles an
unserved fence after the return.

A local-callback grant can report the final instruction's issue clock in
base cycles relative to the grant's start. This is the clock before that
instruction's interlocks or refill. The result separately carries total
elapsed cycles and the count of retired instructions. The stamp is empty if
the grant retires no work or an aggregate cannot prove its final issue clock.

Complete normal-word PM/DM views support separate lent read/write reservations,
optional mirrored tails, explicit Direct preparation and a
terminal host-fault adapter; see [memory.md](memory.md). Cross-unit flag recipes,
remaining memory views and protected-page peripheral I/O remain implementation work. See private issues
blofeld-src #36/#37 and lead-a1-src #2 for coordination.

Hoist checks only with a valid alias or permission proof. Keep the host stack
bounded across guest loops. Host SIMD is used only where guest dependencies and
the numerical contract are proved and the benefit is measured.

## ADSP-214xx profile

- Decode the classic 48-bit ISA and mixed 16-/32-/48-bit VISA. Encoding widths,
  PC increments and memory serialization are separate concepts; a boot-stream
  decoder is not a CPU instruction fetcher.
- Preserve PEx/PEy SIMD state and primary/alternate register files, universal
  registers, arithmetic state, modes, flags, loop/PC/status stacks and interrupts.
- Define one instruction's read/compute/write semantics before lowering it.
  Parallel transfers and arithmetic must read the documented old values; host
  scheduling cannot turn them into dependent sequential guest operations.
- Specify bit-exact fixed and floating arithmetic, 32-/40-bit precision, rounding,
  saturation, sticky/exception flags, NaNs, signed zero and SIMD lane effects.
  Do not assume host float/double/FMA are interchangeable with SHARC operations.
- DAG1/DAG2 addressing includes pre/post modification, circular buffers, bit-reverse
  behavior and mode-dependent effects. Preserve hardware-loop endpoints, delayed
  branches/returns and loop reentry (LR), including interruption boundaries.
- Map logical PM/DM and short/normal/long/instruction views onto consumer-owned
  backing storage without losing physical aliases. Code changes through any view
  must update translation ownership/coherency. Multiple DSP instances have separate
  Core state; synchronization and shared memory ownership are consumer decisions.
- Include architecturally visible core-timer state and its interrupt contract;
  the consumer supplies elapsed guest time, not host wall time.
- Chip-specific memory capacities/vectors are profile data. SRU/DAI/DPI, SPORT,
  SPI, DMA, external accelerators, boot loaders and physical timing are consumer
  responsibilities. Core-visible register effects must have a defined boundary.

Use ADSP-21489 as the first concrete profile. A SHARC family library name does not
claim SHARC+ compatibility or identical behavior across every older SHARC device.

## Floating-point execution modes

Both floating contracts below remain implementation requirements. Integer
execution already separates their prepared identities. Consumers explicitly
choose a mode when creating a Core; the selection stays
fixed for that Core's lifetime. Strict is the default. Include the mode in the prepared-code and cache identities so native code cannot
cross numerical contracts. Keep the existing minimal public-header shape; do not add a public
backend selector or per-instruction mode switch.

### Strict

Preserve the original 32-/40-bit computations, rounding, flags and special cases.
MODE1.RND32 selects the documented rounding boundary; 32-bit paths may use native
SIMD only when their entire numerical behavior is preserved. RND32 alone does
not justify truncating every register: some conversions use 40-bit precision
regardless of that bit. Registers and memory retain their documented raw views.

### FastFP32

This explicit opt-in mode is a user-requested precision approximation intended
to simplify AVX/NEON lowering for audio consumers. It is not bit-exact SHARC
execution and does not promise identical sound or a measured speedup.

- Convert each computational floating-point operand to binary32 and round each
  floating-point result to binary32, including operations that otherwise use
  40-bit precision. Specify rounding and conversions explicitly using the guest
  rules; do not inherit the compiler's unrestricted fast-math behavior.
  Recognize a NaN before reducing the operand precision, including a payload
  confined to the extension byte. Encode an invalid result with all binary32
  exponent and fraction bits set, the instruction's sign, and zero extension.
- Preserve raw 40-bit storage and transfers that do not perform floating-point
  computation. Do not truncate integer registers, instruction words, addresses,
  stacks or memory formats. Precision reduction happens at computational views,
  not by globally shrinking the architectural register file or changing aliases.
- Keep MODE1 and other guest control-register values observable as written.
  FastFP32 overrides the computational precision choice without rewriting RND32.
  Keep the guest's rounding direction, documented special-value handling and
  exception/flag rules for the approximate operands/results. Flags, comparisons
  and subsequent program decisions can differ because the operands differ.
- Preserve old-value reads, instruction/parallel-effect ordering, feedback and
  control flow semantics. Do not reassociate expressions, contract multiply/add
  into FMA, eliminate NaNs or change denormal handling merely to improve speed.
- Preserve the host floating-point environment and isolate Core instances.
  Generate native SIMD paths where they meet this mode's contract; do not make
  translation correctness depend on ambient host rounding or flush settings.

Use independent synthetic expected results for each mode, including rounding
boundaries, conversions, flags and SIMD lanes. Strict expectations must continue
to match documented SHARC semantics. FastFP32 tests must match the explicit
approximation contract and also prove unchanged raw moves, integer behavior and
mode-register readback. Keep both numerical modes in the coverage inventory and
report their performance separately. Neither mode uses firmware as test data.

## Verification and performance

Follow sections 7 and 8 of the contract. Three test layers only: `test/isa`
(independently authored programs with independently derived expectations,
organized by operation class, addressing mode and processor or numeric mode),
`test/core` (the public interface and lifecycle: run bounds, faults, interrupts,
code change, transitions, save and restore, artifact load) and `test/bench`
(kernels K1 to K6, which also check complete output). Every test drives the
public interface with declared, installed images. There is no single-instruction
capture entry point and no test of internal structures; cpu12 and dsp56300 had
both and had to park 291 test files when those entry points were removed.

`test/support/isa.hpp` is an independently authored fixture builder with explicit
instruction fields, not a wrapper around the production decoder. Include encoding
collisions, rejected forms and precise partial exits. An instruction form that
is not lowered refuses preparation with identity, address and reason; that
refusal is itself tested.

Write the benchmark kernels early, K6 (a kernel under a run bound every 256 base
cycles with periodic interrupts) first. Report host instructions and host cycles
per guest instruction for each kernel with every increment that touches lowering.
No real-time, cycle-accuracy or cross-host claim follows from configuration alone.

The first implementation increment adds real build targets, the public headers
of the contract and independent fixtures together; no empty library and no fake
passing test.
