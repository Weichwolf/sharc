# ISA and implementation coverage

Coverage is partial. Format recognition during preparation does not establish
operand legality or execution coverage. Initial installed LLVM images execute a
classic ISA and VISA subset described below. S2 expectation generation is complete at its
stated scope; full numerical qualification and S3 native execution are incomplete; no complete profile or benchmark acceptance
is claimed.

| Area | Required evidence | Status |
|---|---|---|
| Classic 48-bit ISA | Every documented instruction class, condition, legal operand and parallel form | Partial: installed arithmetic, data/DAG transfers, direct/indirect flow, normal-word memory, register MODIFY and immediate MODIFY/BITREV |
| VISA 16/32/48 | All compact encodings, fetch boundaries, PC units and mode transitions | Partial: mixed ISA/VISA execution, compact compute, register moves and indexed immediate stores, 16-bit NOP, full and compact IDLE, immediate RTS including LR, immediate RTI, selected uncompressed forms and counted DO with qualified mixed-width bodies |
| Arithmetic and SIMD | PEx/PEy, fixed point, 32-/40-bit float, rounding, modes, flags and exceptions | Partial: fixed and floating arithmetic and multifunction compute, shifter and FIFO, physical banks and lane predicates |
| Strict numerical mode (default) | Exact guest 32-/40-bit behavior, RND32, conversion exceptions and native-path identity | Partial, see [single-function floating compute](#single-function-floating-compute) |
| FastFP32 numerical mode (opt-in) | Independent approximation expectations, rounding/flags, unchanged raw moves/integer behavior, separate translations | Partial, see [single-function floating compute](#single-function-floating-compute) |
| Parallel operations | Old operands, memory aliases, register exchanges and ordered partial effects | Partial: raw register moves/swaps, type 1a PM/DM, and predicated single-bus transfers with data or DAG register operands |
| Address generation and memory | Both DAGs, modulo/reverse addressing, PM/DM and physical view aliases | Partial: absolute and indexed transfers, physical DAG banks and long-word pairs, circular and bit-reverse addressing, and DAG load dependencies |
| Sequencer and control | Delayed flow, DO/loop endpoints, LR, stacks, reset and interrupts | Partial: classic direct/indirect transfers, hardware DO and admitted reentry, reset, declared maskable vectors, admitted RTI and IDLE, full and compact RFRAME |
| Chip-profile boundaries | ADSP-21489 memory/vector parameters and explicit I/O ownership | Partial: declared layouts, vectors, I/O and Core Timer register effects. Timer-expired pin routing and unresolved exceptions remain open |
| JIT coherence and hosts | Self-modifying aliases, natural loops, precise exits, x86-64 and ARM64 | Partial: cached IR, native loops, precise exits and declared code-write handoffs on Linux x86-64. macOS ARM64 has targeted native, fault and complete-view coverage |

## S1 preparation evidence (complete milestone)

`test/core/preparation.cpp` drives only public `Core::lower` and checks structural
recognition of forms 1a/b, 2a/b/c, 3a/b/c, 4a/b, 5a/b, 6a, 7a/b, 8a,
9a/b, 10a (ISA only), 11a/c, 12a, 13a, 14a, 15a/b, 16a/b, 17a/b,
18a, 19a, 20a, 21a/c, 22a/c and 25a/c. Expectations use independently
written numerical fields. Additional cases check compact/classic prefix
collisions, 16/32/48-bit truncation, instruction-interior entry refusal, ISA/VISA
PC units, span overlap, vectors, transitions and input/mode identity separation.
`test/core/compute.cpp` adds single-function, immediate/short-compute, dual-ALU,
multiplier/ALU and accumulator-transfer cases. It checks reserved opcodes,
invalid modifiers and class collisions through the same public preparation path.
The decoder normalizes these compute fields while retaining raw encoding and
ISA/VISA identity. The detailed inventory is in [encoding.md](encoding.md).

Recognized instructions outside the implemented subset fail preparation with
identity, variant, PC, raw encoding, width and an explicit unsupported-lowering
reason.

`test/core/state.cpp` checks raw banks, DAGs, stacks, state replacement, snapshot
mode compatibility and clearing a later unprepared-execution fault. These are
storage/interface checks. Core reset and IDLE have additional execution tests in
`test/core/control.cpp`. See [state.md](state.md).

S1 provides the original contract declarations, an installable `sharc::core` package,
top-level ISA/VISA and compute decoding, independent preparation fixtures, and
the programmer-visible state definition. Operand-level transfer restrictions,
ordered effects and hidden delayed/interrupt continuation still need native-path
implementation and installed-image qualification in S3/S4. They are not claimed
as execution coverage. S2 expectation generation is documented separately below.

## Initial native execution (S3 incomplete)

The Exact binding test alternates two variants with reversed physical bank
order in both numerical modes. It checks independent cores, separately
compiled images with the same variant ID, memory replacement, current
callback fetches, truncated data storage, a modified second instruction
and recovery after rejection. The instruction corpus is unchanged.

Prepared VISA spans validate each live instruction parcel and keep executable
short-word layouts distinct from data layouts. The ISA/VISA control fixture
branches in both directions, pushes a short-word CALL return address, runs a
single uncompressed counted body and returns through compact RTS. Mixed-length
sequential PC, buffered loop state, grouped execution, changed parcel detection
and code alias refusal have independent expectations. The single-instruction
loop and the two-instruction loop use full-width bodies and accept immediate
and register counts. The first issue includes the Decode stall from Tables
4-17 through 4-24. The buffered tail follows the declared parcel widths
after the last iteration. Fixtures cover the zero-count wrap prefix, the
extra stalls at count one, the count register's upper 32 bits, Fetch1 and
Decode addresses, counter expiry, arithmetic and grouped replay.
Three- and four-instruction VISA counted loops accept full-width bodies with
immediate or register counts. The three-instruction fixtures check the zero
count wrap prefix, the three Decode bubbles of a single iteration, and the
two-turn Fetch1 and Decode progression from Tables 4-25 and 4-26. The
four-instruction single-turn fixture checks the startup stall from Table 4-27.
Both arithmetic modes check the mixed-width tail, stack expiry and stepwise
and grouped grants.
Classic and full-width VISA Type 12a accept USTAT1–4 as register counts.
The five-instruction fixtures use a distinct count in each USTAT and check
the loop stacks, exact deadlines, SISD and SIMD results, and snapshot replay.
Type 12a also accepts PX1, PX2, LCNTR, TPERIOD and TCOUNT in Classic and
full-width VISA. Installed fixtures check the independently expected count
and loop state, full 32-bit counts, sampling TCOUNT before the retiring
timer edge and exact snapshot replay. Classic and full-width VISA Type 12a
also sample MODE1, MMASK and MODE2. Installed cases preserve all three
registers across entry, verify the exact first Fetch1 decrement and replay
the sampled count in both numerical modes.
Type 12a also samples EMUCLK and EMUCLK2 just before the retiring clock
in Classic and full-width VISA. Installed fixtures span low-word rollover,
check the sampled count and first Fetch1 decrement, and compare grouped
execution and snapshot replay in both numerical modes.
Full-width one-, two- and three-instruction forward VISA arithmetic DO with
EQ, LT, LE, NE, GE or GT use the short-loop pipeline. The one-instruction
fixtures check all six predicates. The two-instruction EQ, LT and GE fixtures
distinguish the preceding tail from the current first instruction when sampling
status. Exact and grouped execution check final arithmetic and Fetch1 and
Decode through mixed-width continuations in both arithmetic modes. The
three-instruction EQ and LT fixtures check the IRQ shadow through both exit
bubbles.
Forward VISA DO with EQ, LT, LE, NE, GE or GT accepts four full-width instructions and longer
bodies whose last four instructions are full-width. The installed six-packet
fixtures cover two compact prefixes with distinct parcel widths, including an
endpoint at a 14-parcel displacement. Strict and FastFP32 both check
the preceding AZ/AN sample against a conflicting result from the current
instruction, the mixed-width fetch redirection, two exit clocks and
exact state after a 15-clock grant and snapshot replay.
Forward VISA DO also accepts AC and NOT AC. The four- and six-instruction
fixtures wrap a 32-bit ADD on different turns for the two predicates. The
next ADD produces the opposite carry. The checks compare both carry samples,
the full-width loop tail, mixed-width refill and exact snapshot replay.
The same full-width tail admits AV and NOT AV. The installed fixtures cross
the signed 32-bit ADD boundary on opposite turns for each condition. They
check the previous overflow against the opposite flag from the current ADD
and compare the mixed-width continuation, refill clocks and restored state.
Forward VISA DO also accepts SZ and NOT SZ. Four- and six-instruction
fixtures give the sampled LSHIFT and the following LSHIFT opposite SZ
values. Both numerical modes check the preceding flag sample, loop-stack
pop, Fetch1 redirection to the compact continuation and two exit clocks,
with an exact grouped grant and snapshot replay. Forward DO accepts SV and
NOT SV with the same tail. LEFTZ on zero and one supplies opposing SV
samples immediately before and on the sampling instruction. The installed
cases check both flag polarities, exact refill and snapshot continuation.
Forward full-width VISA DO also accepts MV, MS, TF and SF and their
complements. Installed mixed-width loops check opposing status samples on
adjacent instructions, grouped clocks and snapshot replay in both numerical
modes. A forward DO FOREVER repeats with an inactive FLAG and exits through
an explicit early FLAG abort with the correct branch refill.
Forward full-width VISA Type 13a `DO UNTIL LCE` uses the existing `LCNTR`.
The installed Classic and VISA fixtures check count capture, both loop stacks,
the PC stack, exact retirement and saved-state replay in both numerical modes.
Long full-width VISA counted loops can group turns when each moving index
advances once per turn and all accesses stay within direct word banks.
For a nonzero buffer length, both the initial index and the index after the
last update must stay in the ring without 32-bit wrap. A predicated indexed
transfer may sample ASTAT on each turn. Its addresses are checked before the
grant even for inactive lanes. Conditional updates, FLAG and loop conditions
retain ordinary issue. Tests in both numerical modes cover aliased DM/PM,
ascending and descending steps, ring wrap, every deadline of a five-turn
loop, changing predicates, opposite SIMD masks, the first callback and
a suppressed or faulting write.
A backward full-width VISA arithmetic DO establishes a deferred frame in parcel
addresses. The installed EQ-complement fixtures check a nearby negative
displacement, the most negative 24-bit displacement, a mixed-width successor,
an untagged PCSTK rewrite, exact refusal of an unqualified transfer and snapshot
replay. Deferred VISA reentry remains open.
Sequential counted loops of at least five instructions accept immediate and register
counts and can nest. The last four instructions are full-width. The planner
counts decoded instructions, samples at the actual fifth-to-last instruction
and follows parcel widths at the loop-head refill. Installed fixtures check
early counter samples, the parent counter while the child drains, short-word
Fetch1 and Decode addresses, both loop stacks, and exact-bound and snapshot
replay. A full-width counted short VISA child can use a separate loop buffer
inside a long counted parent when the child refill stays clear of the parent
endpoint fetch. The two-word TCOUNT fixture checks both loop stacks and
Fetch1/Decode across 16-, 32- and 48-bit successors. It also checks the later
parent sample and cycle and snapshot equivalence against Tables 4-23 and 4-24.
Overlapping short VISA tails remain unqualified.

An eligible owner interrupt can enter during the linear part of one long
counted VISA loop whose body is entirely full-width register instructions.
The current Execute and Fetch1 positions must precede the loop endpoint.
The installed IRQ2 fixture checks the four entry clocks, the Classic
handler and RTI, restored VISA progression, exact final count and snapshot
replay. Buffered tails and a loop endpoint already in Fetch1 still require
separate qualification.
The mixed-width call fixture checks an early compact indirect CALL
with an ordinary RTS and a full-width conditional endpoint CALL with RTS (LR),
including an untaken endpoint, a loop backedge and a final fallthrough.
An early full-width, non-delayed VISA JUMP (LA) checks a target outside the
loop in parcel units. Installed Classic-to-VISA fixtures cover full-width and
compact predecessors, taken and untaken branches, snapshot replay and refusal
without a live loop in both arithmetic modes.
Early counted VISA loops admit direct Type 8a and indirect Type 9a/9b
JUMP (LA) before the loop endpoint's Fetch1 interval. The installed
FLAG1_IN fixtures check each polarity, one loop pop, Type 9a compute in
SISD and SIMD, and a precise refusal of an indirect target inside the
loop. Delayed VISA forms use a compact first slot and a full-width
second slot before redirect. The fixtures change the pin after issue and
verify both slots, refill timing and snapshot replay. Immediate Classic
Type 8a and Type 9a use the same sampled FLAG predicate.

Uncompressed VISA direct ordinary flow, absolute memory, immediate register
moves, system bit operations and NOP reuse the classic lowering. Type 5b
uses the classic conditional register transfer with the compressed no-compute
tag. Uncompressed Type 3a uses the classic register-offset transfer path.
An installed fixture verifies a postmodified DM store with parallel compute
on the source, including its old store operand and a false predicate. Type 1a
dual-bus moves and Type 4a immediate-offset packets also reuse the classic
lowering. An installed fixture checks three-parcel advances, both buses, load
priority over compute, the old store operand and negative postmodification.

Classic Type 10a combines a conditional PC-relative or DAG2-indexed JUMP
with an ELSE computation and a DAG1 postmodified DM transfer. The installed
fixtures check condition results in SISD and SIMD, the old operands across
parallel compute and memory, branch cycle counts, suppressed accesses, and
precise refusal and snapshot replay. The fixed ADD fixtures also check the
optional no-compute form and both load and store directions.
The two-parcel Type 1b and Type 3b forms use the same transfer fields with the
no-compute marker. Installed fixtures check both buses, predicated indexed
access and preservation of ASTAT across a parallel transfer without compute.
The one-parcel Type 3c form executes unconditional DM data-register transfers
with register postmodify. Installed fixtures verify both directions in SISD
and SIMD, signed modifiers, unchanged ASTAT and precise denied accesses.
Type 4b uses the same signed six-bit offset, predicate and DAG writeback as
Type 4a. Installed images exercise a predicated premodified DM read and a
postmodified PM write at two-parcel boundaries. Type 15a and two-parcel Type
15b share indexed UREG transfers without index writeback. Type 15b uses the
signed `imm7visa` range documented for the legacy form in the SHARC+ reference.
Installed fixtures check both signed bounds, normal SIMD reads, a forced long
pair, a full-width offset and exact same-DAG refusal for Type 15b.
The full-width Type 15a immediate-offset DM read admits a same-DAG modifier
destination or a distinct base/index pair when the instruction uses no
explicit `(LW)`. Programming Reference 2.4, pp. 9-56–57, restricts these
operands. Installed Classic and VISA fixtures check signed offsets, the
unchanged address index, and the
destination modifier or base/index pair in SISD and SIMD. Silicon behavior
is unverified.
Type 17b extends
its signed 16-bit immediate to the 32-bit register input, following the
legacy `imm16visa` range in the SHARC+ programming
reference. The compact register fixture verifies two-parcel PC advances,
signed boundaries, a false predicate and a DAG modifier write. Compact NOP
and immediate RTS/RTI use their one-parcel length. Compact RTS with LR restores
the sampled continuation of a classic counted loop after its VISA callee,
including the tagged final turn and snapshot replay. Interrupts at an unlooped
VISA boundary enter the declared native vector. The installed P6 fixture
jumps from that vector to a compact handler and checks the tagged short-word
frame, false predicate, precise compact fault and restored continuation.
Type 8a executes delayed absolute and PC-relative JUMP and CALL with decoded
VISA slots. The installed fixtures check both outcomes of the predicate, the
tagged return address and the exact transfer boundary with a two-parcel slot
followed by a one-parcel slot. The EQ jump fixtures change the flags in the slots
and check divergent PE predicates in SIMD. Compact RTS (DB) follows the
return packet's delay bit and executes both
slots before resuming the caller. The installed tests check ordinary return,
RTS (DB, LR) within a counted loop, and the saved state after return issue.

Full-width Type 9a and compact Type 9b execute PC-relative and indirect branches.
Full-width VISA fixtures exercise delayed JUMP and CALL with a negative parcel
displacement or a signed DAG modifier. They check the issued predicate,
unchanged DAG registers, mixed-width slots, a tagged continuation and compact
RTS in both arithmetic modes. Separate full-width fixtures cover non-delayed
DAG-indirect JUMP and CALL with a pin-predicated fixed ADD and optional ELSE.
A delayed Type 9b follows the two decoded successor instructions and saves the
address after both slots for CALL. The installed fixtures check a backward
relative jump and a predicated indirect call with mixed-width slots, snapshot
replay and the compact RTS continuation. Type 19a uses the same immediate
DAG modify and bit-reverse lowering as ISA. A delayed call fixture exercises
the signed immediate modify in its second slot.
The visible sequential pipeline addresses use nominal three-parcel fetch
bursts and the admitted loop's short buffer state. Mixed-width IAB timing,
VISA delay-slot transitions between variants, VISA loop interrupt entry and
remaining compact and hardware-loop forms are open.

Type 25a RFRAME in ISA and VISA and Type 25c compact RFRAME in VISA read
the saved frame pointer from DM at I6 and set I7 to the previous I6.
Installed images cover each instruction width, both numerical modes, an I7
source interlock, snapshot replay and a denied read that preserves both
pointers. Type 25a CJUMP prepares absolute and relative targets with two delay
slots, saves the old I6 in R2 (and S2 in SIMD mode), and copies I7 to I6
without pushing the PC stack. Installed fixtures cover an absolute Classic
target, a relative VISA target, the I7 source interlock and snapshot replay.
See Programming Reference rev. 2.4, 4-119 to 4-120, 9-73 to 9-74 and 10-28.

VISA Type 2a retains its encoded predicate. Type 2b and Type 2c use the
unconditional compute path with two- and one-parcel PC steps respectively
(Programming Reference rev. 2.4, 9-10, 10-6 and 12-12). All sixteen Type 2c
operations retire through installed images. Independent operands check integer
and exact floating results, PEx and PEy lane selection, comparison history,
one-parcel retirement and snapshot replay in Strict and FastFP32.
The uncompressed Type 6a standalone immediate shifter uses the same operand
validation and arithmetic as classic ISA. An installed VISA image checks
its three-parcel step, mixed-width successor, logical left shift and signed
arithmetic right shift. The full-width compound form also accepts the parallel
data-register transfer. Installed VISA fixtures check the old store operand,
lane predicates, postmodification and the next compact instruction in both
numerical modes.

MODE1 bit operations can update interrupt controls, rounding, truncation, ALU
saturation, circular buffer control, register banks, multiplier register
selection, PEy enable, indexed broadcast and short-word sign extension. A
Classic fixture checks TRUNC set, clear and toggle, the Decode hold and FIX
after a NOP. Installed Classic and full-width VISA fixtures also check
unconditional FIX and FIX BY immediately after a TRUNC change. Both lanes
keep the old rounding direction through the Decode hold and use the new
direction on the next instruction. The FIX BY fixture uses a different
signed exponent adjustment per lane (Programming Reference rev. 2.4,
pp. A-32–A-34 and 11-37).
An ALUSAT-only change can precede a literal register write or an absolute
memory transfer. Installed ISA and VISA fixtures check raw absolute loads and
stores, the Decode hold, positive and negative SIMD overflow, and snapshot
replay.
Bit writes limited to ALUSAT and PEYEN can also run before the end fetch of an
owned, single long counted loop when the successor is independent of the changed
bits. An unconditional absolute DAG load has the same word selection with
PEy enabled or disabled. ISA and mixed-width VISA fixtures check the Decode
hold, saturation and wrapping, inactive-lane preservation, loop completion,
bounded grants and replay with a pending mode effect.
Immediate writes, unconditional data-register and USTAT transfers, and absolute
memory loads preserve bits outside the writable register and guard changes to
other control fields. The Classic Type 5a and compact VISA Type 5b fixtures
load MODE1 from the issuing R or S bank before the mode takes effect.
Classic and full-width VISA Type 5a and compact Type 5b also accept a
predicate on an explicit MODE1 transfer without parallel compute. PEx selects
the shared write and the explicit old R or S bank supplies the value. A false
predicate preserves the earlier MODE1 effect and introduces no Decode hold.
Installed Classic and compact VISA fixtures check divergent SIMD predicates,
old data banks, the successor's selected bank, and snapshot replay.
Full-width Type 5a also accepts parallel fixed and floating ALU operations with the MODE1
transfer. Both operations use the old operands, predicates and arithmetic
context. Installed Classic and VISA fixtures pair ADD with an aliased source
register, check divergent SIMD predicates, and compare the Decode hold and
snapshot replay. The floating fixture also checks a simultaneous RND32 change
with a result that distinguishes strict from FastFP32 execution.
A preceding SIMD change still refuses a mode-dependent
compound successor before either operation retires.
Type 14a loads use the same timed effect in ISA and VISA. Other data-mode
changes require a declared mode-independent successor outside live loops and delay
slots. A native grant retires the write, preserves the pending effect and
resumes in the matching prepared mode. Installed fixtures check bank changes,
reserved bits, exact clock bounds and snapshot replay, including a refused
write before a mode-dependent successor. They also check the transition between
SISD and SIMD, DM and PM broadcast, and a sign-extension change within the
same prepared context. Other MODE1 mutations remain open.

An unconditional, immediate RTI without a parallel operation can follow a
data-mode change. The return charges the MODE1 Decode hold before redirecting
to the interrupted address. A programmable interrupt retains the software
restore, and an interrupt with automatic status stacking restores its saved
MODE1 on return. The installed tests exercise a compact and a classic RTI,
active frames, snapshot replay and the register bank after return.

The final slot of a prepared, unconditional direct delayed jump may update
MODE1 outside live loops. The refill clock also ages the mode effect, as
inferred from the delayed-jump pipeline in PGR Table 4-7 and MODE1 latency in
Appendix A. The target executes in the newly prepared mode. An installed
mixed-width fixture checks the old bank in the first slot, the new bank at
the destination and restoration from the saved final-slot boundary.

LIRPTL BIT SET, CLR and TGL update the ten source masks and programmable
latches while preserving service pointers and reserved bits. Mask-only
writes with IRPTEN enabled require clear interrupt latches and service
pointers in both banks. A write selecting latch bits requires IRPTEN clear
and no active interrupt service. A request arriving during the one-clock
mask effect interval stays latched and waits for recognition. Synthetic
tests cover readback, exact retirement, snapshot replay, IRQ admission,
RTI clearing, and refusal during interrupt activity. Classic and full-width
VISA Type 17a and compact VISA Type 17b also replace the interrupt latches
and masks while IRPTEN is clear and neither interrupt bank has active
service. Installed fixtures check unrelated latch and mask replacement,
reserved-bit preservation, admission through MODE1 and RTI, both parcel
widths and exact replay. Classic and full-width VISA Type 5a and compact VISA
Type 5b admit predicated data-register moves to the same fields. PEx selects
the shared write. The installed cases check PEy-only selection, precise refusal
of pointer bits and live service, the effective interrupt clock and RTI after
replay. Classic and full-width VISA Type 5a also qualify the data-register
move alongside a single supported fixed or floating ALU operation. The write
samples the old PEx source. The ALU uses the old operands and conditions in
both lanes. Installed fixtures check an aliased fixed result, floating results
and flags, divergent lane predicates, atomic refusal and replay. Classic and
full-width VISA Type 14a admit an absolute normal-word load from backed
internal DM. The installed cases use a single PEx word in SISD and SIMD, test
the interrupt sequence and reject unbacked access before any owner callback.
Classic and full-width VISA Type 15a and compact VISA Type 15b use the same
guarded load with a signed immediate displacement. Installed cases check the
unchanged DAG index, rejection of external backing and exact IRQ replay.
Classic and full-width VISA Type 3a and compact VISA Type 3b also admit
predicated register-indexed internal DM loads. Type 3a permits a supported
single fixed or floating ALU operation, register-count LSHIFT, ASHIFT,
ROT, OR LSHIFT or OR ASHIFT, unsigned integer product (UUI), or floating
product in parallel with the load. PEx selects the shared write. Either
lane can update a postmodified index. The installed tests check lane
predicates, signed modifiers, shift direction, sign fill, rotation and
the old OR destination, atomic arithmetic and memory refusal, and exact
snapshot replay. Other memory forms and programmable pointer latency
remain open. See
Programming Reference 2.4, sections 9-53 and 9-56 to 9-58, and Table A-13.

`Core::lower` emits unoptimized LLVM bitcode. The standalone compiler uses LLVM
O3 and eagerly resolves every export before installation; `run` does not decode
or compile. Artifacts include bitcode and mode-unit metadata, a compiler/input
identity and an integrity checksum. `load` parses and verifies those artifacts
without lowering. The two public headers expose no LLVM types or register layout.

Contract v9 fault attribution is implemented: `NativeSymbols::fault_map` supplies
linked executable section ranges and guest line intervals, validated and copied
by `bind`. The standalone compiler obtains them from LLVM's linker and DWARF
line tables. Guest locations use file `sharc-variant-<id>` and line `PC + 1`;
compiler-generated locations use line zero. Independent consumer linking tests
cover PC zero, the highest classic PC, full 32-bit variant IDs and malformed
maps, and compare native text with debug information stripped before O3.
JITLink supplies allocated executable sections and relocated debug objects
where supported. For Mach-O Direct, the standalone compiler selects RTDyld
to obtain both the original line table and the loaded section addresses.
Each interval must fit entirely in a text section before relocation. The
independent provider queries each object byte and records the runtime PC.
Exact and other object formats retain the default linker.
Exact/Direct preparation has separate artifact identities. Direct initialized
complete normal-word views use ordered volatile word accesses with host
protection. Linux x86-64 and macOS ARM64 signal tests cover PM/DM reads/writes,
SIMD second-word faults, dead loads, overwritten stores, top-to-zero wrapping,
native unit transitions, consumer-bound artifacts, mask restoration, chaining,
nested owners and independent threads in both numerical modes. A claimed fault
is terminal: diagnostics and completed-owner progress are defined, register
backing is not a snapshot. Exact checked faults remain precise and resumable.
Other views and peripheral fault emulation remain open. These checks cover
a subset of memory behavior in the v9 execution profile.

Contract v10 `Memory::complete` read/write views with optional mirrored tails
are implemented for packed initialized normal-word layouts. Construction and
installation validate geometry; the consumer declares backing and tail aliases.
Linux x86-64 and macOS ARM64 tests cover distinct read/write aliases in PM/DM,
store/load visibility, paired wrapping, rebinding and snapshot replay, Exact
checked denials and actual Direct write-view faults in both numerical modes.
Both memory modes use volatile word operations to preserve physical aliases.
Other formats remain unqualified.
Ordinary initialized views may keep native reads and route writes through the
synchronous owner callback. Installed fixtures cover visibility of callback
writes to subsequent native loads, the write issue clock, and a refused write
with an unchanged backing and exact retired prefix in both numerical modes.
Streamed native preparation accepts consumer-provided objects at the export
boundary before emitting their IR. The installed split-image fixture checks
cold preparation, each possible single hit, a fully reused image and an input
change that invalidates both units. It compares execution across the native
continuation with the independently prepared whole image.
Preparation partitioned for concurrent consumer compilation remains open. Public
`lower`, `load` and `bind` pass a cold-start concurrent preparation test: four
workers prepare eight independent images with distinct code variants, both
numerical modes and both memory contracts. Serialized artifacts, consumer-linked
native text, complete final state and memory match serial preparation; arithmetic
and stored bytes also have literal independent expectations. This qualifies
concurrent whole-image preparation, not partitioning within one image. The current
complete normal-word layout binds read and write directions separately and
explicitly wraps paired word addresses at the top of the space.

Classic ISA support currently includes NOP, immediate moves into data/DAG registers,
IMASK and IRPTL, and
conditional compute with the 21 fixed ALU opcodes ADD/SUB, carry/borrow forms,
AVG, CMP/COMP, PASS, NEG, INC/DEC, ABS, AND/OR/XOR/NOT, MIN/MAX and CLIP.
Fixed dual ADD/SUB with distinct outputs uses both old inputs and combines
the two ALU flag and sticky results. Installed-image tests check both numerical
modes, SISD and SIMD, every lane predicate, ALUSAT, distinct and aliased inputs
and outputs, and independent low/high register banks. The packet matrix covers
types 1a, 2a, 3a, 4a, 5a, 7a and 9a, including `ELSE` compute. It checks
old store and register-move sources, transfer writeback priority, shared index
updates and branch decisions based on the old flags. Each matrix compares
complete state at an instruction boundary and through a longer grant.
Direct non-delayed absolute and PC-relative jumps use both-lane AND predicates in
SIMD, link known successors inside one LLVM function and preserve backward edges.
Taken jumps cost four nominal base cycles; a conditional jump immediately after
a compute adds one interlock cycle, including when not taken (Programming
Reference 2.4, 4-19–4-21 and 4-115–4-116). The preceding-compute history is SSA
state, stored at exits and included in snapshots. Cycle bounds may cross the
deadline to finish the current instruction; cycle credit cannot wrap under zero.
Timer evolution and additional shifter and memory forms remain open.

Type 17a writes and Type 18a BIT SET, CLR and TGL on IMASK and IRPTL preserve
read-only and reserved bits. The new value is readable at retirement, with one
further processor clock before it affects primary interrupt eligibility or
latching (PRM 2.4, Tables A-11 and A-12). Installed-image tests cover consecutive
writes, unrelated interrupt sources, cycle and instruction budgets, snapshot
replay, and in-service latch suppression in both numerical modes.
Classic Type 5a and compact VISA Type 5b moves from data registers to IMASK
or IRPTL use the same effect clock. PEx selects the shared write. The
installed fixtures check that a PEy-only predicate leaves an older pending
effect in order, preserve reserved bits and verify snapshot replay in both
numeric modes. Classic and full-width VISA Type 5a also admit the supported
single ALU operations with a data-register write to IMASK, IRPTL or MMASK.
The move takes the old PEx source and predicate, and each arithmetic lane uses
its own old predicate. The fixtures cover overlapping arithmetic and move
operands, opposite lane predicates, the effect clock and snapshot replay.
Classic and VISA Type 14a, Type 15a/15b and Type 3a/3b also load IMASK and
IRPTL through PEx. Both internal and external memory loads have one effect
clock for these registers (Table A-11). The installed fixtures check visible
readback, reserved bits, delayed eligibility or latching, PEx selection,
postmodification, precise refusal and snapshot replay.
Immediate and data-register writes, BIT SET, BIT CLR and BIT TGL also admit
MMASK. Register readback updates at retirement. An interrupt that
pushes the status stack samples the mask after its one-clock effect latency
(Programming Reference 2.4, section 4-40 and Table A-11). Installed fixtures
check entry before and after that clock, pending-mask snapshot replay, and
MODE1 restoration on RTI. Classic and VISA Type 14a, Type 15a/15b and
Type 3a/3b memory transfers use the same shared register. Internal data has
one effect clock and external data has two (Table A-11). The fixtures cover
Classic and compact VISA addressing, PEx selection, fault ordering, postmodification,
overlapping effect deadlines and snapshot replay.

Classic and full-width VISA Type 20a PUSH STS and POP STS save
and restore MODE1 and both ASTAT lanes. PUSH STS applies the effective MMASK
and the following decode cycle accounts for the MODE1 write on either
operation. The installed fixtures check both numeric modes, exact clock
counts, snapshots and precise refusal at the stack limits. The instructions
may include FLUSH CACHE. The flush starts only after the stack operation
retires. Other combined stack opcodes and hardware overflow effects remain open.

Standalone Classic and full-width VISA Type 20a PUSH LOOP and POP LOOP
move both loop stack pointers together when no hardware loop is active.
The raw address and counter cells, PC stack and LCNTR are preserved.
Installed fixtures check exposed cells, empty readback, the empty STKYx
flag, bounded execution, exact snapshot replay and precise empty-pop
refusal. A Classic POP LOOP before the Fetch1 sample can discard a sole
active long counted frame when a separate POP PCSTK follows (Programming
Reference, Listing 4-6). The installed tests check retirement in separate
and grouped runs, preserve the raw cells, continue past the old endpoint
and refuse the operation at Fetch1 before changing the stacks. Two forward
long counted frames may be popped in this order when their consecutive
untagged PC cells are the only PC stack entries and both pop pairs precede
the relevant Fetch1 samples. Active sequencer reconstruction and loop
overflow effects remain open.
The sole active long counted frame can also be discarded by one combined
POP LOOP and POP PCSTK before Fetch1 in Classic and full-width VISA. The
VISA loop can contain compact packets before the Fetch1 sample. Installed
fixtures check the measured parcel boundary, both pointer changes on the issue
clock, preserved raw cells, continuation past the former endpoint and precise
refusal at Fetch1. A sole active frame can include FLUSH CACHE in the same
packet, with or without POP STS. The installed Classic, full VISA and mixed
VISA fixtures check the cache deadline, the status Decode hold, saved state
and refusal before any cache or stack effect.
The combined form can also discard the two nested Classic frames when its
two untagged PC cells are the only PC stack entries and both retirement
sites precede Fetch1. The fixture checks the preserved parent frame
and refusal with an extra PC entry. A sole live long counted frame can
also retire with POP STS in the same Classic or full-width VISA packet.
The installed cases check atomic retirement of all three pointers, both
restored ASTAT lanes and MODE1, the following Decode hold, and refusal
before any change on an empty status stack or at the Fetch1 sample.
The sole live frame pop can also restore MODE1 SIMD and ALUSAT when its
successor admits the pending MODE1 change. Classic and mixed-width VISA
fixtures check that both lanes saturate after the Decode hold and that a
snapshot replays the same clocks and results.

Standalone Classic and full-width VISA Type 20a PUSH PCSTK in a settled
linear stream store the untagged successor address and increase PCSTKP.
The qualified profile stops before the stack overflow interrupt boundary.
Installed tests check both address units, occupied and empty entry, the
following PCSTK read, exact replay and precise refusal near overflow.
PUSH PCSTK with FLUSH CACHE also retires in that linear profile. The cache
invalidation matures after one following instruction for an internal packet or
two for an external packet. The fixtures check both clocks, the retained
successor, snapshot replay and complete refusal at the PC stack limit.
In the same linear profile, Type 20a can combine PUSH PCSTK with PUSH STS.
The two frames retire together. PUSH STS applies MMASK and holds Decode
for its usual one clock. Adding FLUSH CACHE starts the same invalidation
deadline on that issue clock. The held follower can observe the pushed PC
after either cache delay. A full status or PC stack refuses all effects.
Installed fixtures check the untagged successor, saved MODE1 and ASTAT lanes,
retained cells after the paired pop and grouped replay. A settled linear
packet can also push LOOP and PCSTK together, or push all three stacks
when the loop stacks start empty. The installed fixtures check distinct raw
loop cells, the status Decode hold,
cache deadlines and refusal before any effect if a required stack is full.
See Programming Reference 2.4, section 9-70.

Classic and full-width VISA Type 20a POP PCSTK move the PC stack pointer
and retain the stored cells. POP PCSTK with FLUSH CACHE retires both
operations together. Installed tests check an immediately following PCSTK
read, full and empty status, internal and external cache effect clocks,
and exact replay. An empty stack or an owned interrupt continuation
refuses the explicit pop before changing either operation's state.
Classic and full-width VISA Type 20a also combine POP PCSTK with POP STS,
with or without FLUSH CACHE. Both stack pointers retire together and the
stored cells persist. The installed fixtures check both restored ASTAT lanes,
the POP STS Decode hold, cache settlement and grouped replay. An empty
stack refuses the packet before either pointer moves or the cache flushes.

Classic and full-width VISA Type 20a can also pop LOOP and STS in one
packet when the loop stack contains inactive frames. The status restore
can change MODE1 with the usual Decode hold while the PC stack stays
unchanged. Adding POP PC restores the prior PC stack pointer while the
saved MODE1 takes effect with the same Decode hold. Installed fixtures
check all affected stack cells, optional cache latency and grouped replay.

Classic and full-width VISA Type 20a FLUSH CACHE invalidate the tracked cache
after one processor clock from internal RAM or two from external memory. The
next retired instruction cannot use the program data bus. Snapshots retain
both the effect deadline and the follower restriction. A PM data access
can make entry validity unknown until the next flush. Cache tags and
conflict-dependent fetch timing and delay-slot forms remain open.

Classic and full-width VISA MODE2 bit operations and qualified immediate and
data-register transfers change CADIS without invalidating retained entries.
A compact VISA Type 17b immediate or Type 5b data-register transfer supports
the same qualified changes.
A change prevents a PM data access in the immediately following instruction
(Programming Reference 2.4, pp. 4-89–4-90). Once disabled, PM reads do not
mark the cache as possibly filled. Installed fixtures cover both execution
modes, joint TIMEN changes, unchanged writes and follower replay.

Classic and full-width VISA Type 18a bit writes change CAFRZ readback at
retirement. The cache allocation policy retains its previous value for the
following instruction and uses the new value from the second instruction
onward. The installed fixtures distinguish both PM read boundaries, adjacent
opposite writes, combined CADIS and timer controls, and snapshot replay.
Qualified immediate and data-register writes use the same CAFRZ pipe.
Classic and full-width VISA test an immediate set and register clear.
Compact VISA tests PEx selection when a data register sets CAFRZ and the
sixteen-bit immediate clears it. In both arithmetic modes the PM follower
observes the old setting, and the next PM access observes the new one.
EXTCADIS and exact cache hit/miss timing remain open.

Single fixed multiplier computations include register and MR destinations,
integer and fractional signedness combinations, MAC, MSUB, convergent rounding,
saturation, clear, and MR0/MR1/MR2 transfers. Native code carries both logical
80-bit accumulators in SSA and applies SRCU to the physical banks at its boundary.
`test/core/compute.cpp` checks generated independent expectations in Strict and
FastFP32, with SISD, SIMD, and both bank selections. A multiply-accumulate sequence
also checks conditional write suppression and snapshot replay across owner bounds.
When MODE1 changes SRCU, an immediately following unconditional Classic or
full-width VISA MR transfer uses the old bank names through the Decode hold.
The next instruction uses the new names. Installed tests verify both swap
directions, physical accumulator preservation, SISD/SIMD and snapshot replay.
The old naming is independently observed in the
[CCES ADSP-21489 simulator probe](https://raw.githubusercontent.com/ymatrix1/nd-matrix-1/main/docs/research/sharc-core-facts-probes.md).
The Decode hold follows the Programming Reference rev. 2.4, p. A-34.
The fixed multifunction packets from Programming Reference Table 12-12 include
multiply or accumulate with ADD, SUB or AVG, plus the multiply/ADD/SUB
butterfly. Installed-image expectations check both lanes and numerical modes,
accumulator limbs, separate ALU and multiplier flags, old operands and ALU
write priority over the multiplier. The suite also checks per-lane predicate
suppression and simultaneous ALU writes to one register. The sum wins over
the difference in the observed ADSP-21489 simulator behavior. Independently
checked fixed and floating fixtures preserve both operations' flags, including
when all three butterfly outputs name one register. Silicon confirmation of
the tied result remains open.

Classic type 1a pairs normal-word PM and DM loads/stores with supported fixed
compute. Installed images exercise all four direction pairs, old operands,
DM-before-PM bus effects through an alias, per-lane DM/PM/compute writeback
priority, SISD broadcast, cross-bank modification and its DAG interlock,
circular loads and overflow, and BR0/BR8 address reversal in SIMD. A checked
refusal preserves the completed prefix before a missing PM lane. Linux
protected-page fixtures exercise ordering and terminal fault attribution on
both buses through the default and consumer-linked image providers.

Classic `IDLE` stops at retirement under either run bound. Tests cover both
numerical modes, frozen progression, reset and snapshot replay. VISA Type 22a
and Type 22c retire their full packet before entering the same sleep state.
The installed mixed-width fixture checks both IRQ return PCs and snapshot
replay. Classic, full-width VISA and compact VISA EMUIDLE execute the
no-effect instruction defined for disabled emulation control (Programming
Reference, 8-6). Installed images check exact retirement, subsequent compute
and grouped snapshot replay in both numerical modes. Debugger-enabled
emulation control remains open. IDLE in either slot of a taken delayed
branch keeps the delayed transfer pending. An eligible
declared interrupt wakes ordinary IDLE. Public installed-image tests cover
vector entry, masks, nesting, RTI and RTI (DB), absolute deadlines, a suspended
long DO fetch, short counted and arithmetic termination shadows, nested refills,
and replay into another Core. See [state.md](state.md) for the
admitted event model and open cases.

Classic and full-width VISA `BIT SET`, `BIT CLR` and `BIT TGL` on `MODE2.TIMEN`
select a two-CCLK enable delay and a one-CCLK disable delay. The clock that
settles the enable state uses its new value. A retiring write to `TCOUNT`
takes priority over a timer update on that edge. At expiry, the core latches
both `TMZHI` and `TMZLI`, and the next active edge reloads `TPERIOD`. The
model treats a zero-period reload as a one-clock interval. The documentation
specifies `TPERIOD + 1` but the zero-period case has no separate silicon trace.
Reset disables the timer while preserving the count and period registers.
[Programming Reference 2.4, chapter 5](https://www.analog.com/media/en/dsp-documentation/processor-manuals/ADSP-2136x_2137x_214xx_pgr_rev2.4.pdf#page=243)

Type 17a immediate and Type 5a data-register writes can update TIMEN with
the same deadlines in Classic and full-width VISA. PEx selects the shared
transfer. The installed fixture checks reserved-bit preservation, a PEy-only
predicate, the two timer effect clocks, exact snapshot replay and refusal
before a change to another documented MODE2 control.
Type 14a absolute internal normal-word DM loads can change TIMEN in Classic
and full-width VISA. The core preserves the remaining register state and
requires direct SRAM backing before reading the loaded word. Installed
cases check both timer effect clocks, disabled counter edges, precise
refusal of callback reads and other writable controls, and absolute-clock
replay in both numerical modes. These loads also admit CADIS changes.
The installed fixture checks the refused immediate PM follower after both
toggling directions, continued allocation after a NOP and exact replay.
Classic and full-width VISA Type 3a and compact VISA Type 3b accept an
unconditional, non-modifying indexed DM load to MODE2 without parallel
computation. The installed fixtures check a negative modifier, both CADIS
directions, the unchanged DAG register, the PM follower and refusal before
an external read. Their postmodified forms read the original internal DM
address and apply the DAG update at retirement. Installed fixtures check a
negative modifier, the TIMEN enable deadline and snapshot replay. A loaded
external-cache control bit refuses the instruction before the DAG update.
Other MODE2 memory effects remain open.
Predicated preindexed and postmodified MODE2 loads select the shared register
through PEx. Either SIMD predicate can update a postmodified index. The
installed fixtures check both unequal lane predicates and both false, an
unselected external source, precise callback refusal, the exact DAG update,
and the selected TIMEN enable edge. See Programming Reference 2.4, section
4-103 and the Type 3a and 3b instruction definitions.
Compact VISA Types 17b and 5b use the same PEx selection and timing. A mixed
16-/32-/48-bit fixture checks the resulting count and the CADIS follower
constraint in both execution modes.
Indexed Type 3a internal DM loads to MODE2 also admit fixed single-ALU
operations in Classic and full-width VISA. The ADD fixtures exercise
opposite lane predicates, pre- and postmodification, refusal before ALU
or index writeback and the saved TIMEN transition. See the Type 3a
parallel execution rules in Programming Reference 2.4, pp. 9-13 to 9-15.
The same indexed Type 3a loads and Type 5a register transfers can pair the
single floating ALU operations qualified for MODE1 transfers with a MODE2
write. Classic and full-width VISA fixtures check addition, subtraction,
compare history without a register destination, binary scaling and fixed to
floating conversion. Each fixture checks the lane predicates, arithmetic
state, precise refusal and the saved TIMEN effect.
Classic and full-width VISA Type 15a and compact VISA Type 15b also load
MODE2 from direct internal normal-word DM. The fixed immediate displacement
does not alter the address index. Installed cases check the signed offset,
both MODE1 SIMD choices, the compact instruction width, external-address
refusal and exact TIMEN latency and replay. See Programming Reference 2.4,
pp. 9-56 to 9-58.

Classic and full-width VISA MODE2 writes can set, clear or toggle U64MAE.
Absolute internal DM loads to MODE2 can also set and clear the monitor.
The immediately following odd normal-word forced-long load observes the
new monitor bit. Installed fixtures check the data pair, U64MA sticky bit,
illegal-input latch, unaffected MODE2 bits and grouped snapshot replay.
See Programming Reference 2.4, sections 7-26, A-9 and A-34.

Nominal execution and vector-refill cycles advance the timer internally.
The owner uses `timer_expiry_in` and `clock_core_timer` for CCLK edges during
IDLE or an external stall, without charging those edges to instruction
progress. A timer latch becoming eligible after a delayed branch returns to
the owner before the first target instruction. The snapshot retains the
pending enable effect as well as the count and latches.

The ADSP-21489 core exposes the nominal timer output pulse in remaining CCLKs.
The model uses four PCLKs, or eight CCLKs with PCLK at half the core clock,
from expiry. A repeated expiry refreshes the pulse. A count write suppresses
expiry on its retiring edge. The pulse survives a timer disable until its
output interval ends. The owner checks the falling deadline alongside the
next expiry, and models the SYSCTL mux and physical pin. The data sheet
specifies a pin-level minimum with tolerance, so the nominal duration and
disable interaction remain model assumptions pending a hardware trace.
The installed classic and VISA fixtures cover expiry, suppression, output
timing, disable, reset, snapshot replay and long owner-clock spans.
[ADSP-21489 data sheet, Rev. I, Table 24](https://www.analog.com/media/en/technical-documentation/data-sheets/adsp-21483_21486_21487_21488_21489.pdf#page=28)

Non-delayed direct CALL and plain conditional RTS keep static call targets and
known return addresses inside the same LLVM function. CALL and RTS access one
architectural PC-stack cell at a time, with the depth in SSA until a unit exit.
Popped cells retain their contents. CALL writes the
return address with its CALL tag, updates PEx full/empty status and latches the
almost-full interrupt at depth 29. A return address altered by the owner takes a
cold path to another declared entry; owner dispatch uses a loop, not host recursion.
A completed return respects the current bound before requiring a new entry.
Empty/overflowed stacks and plain RTS on a loop or interrupt continuation fail
at the instruction boundary, retaining the preceding completed prefix. Admitted
reentry uses RTS (LR), and admitted interrupt return uses RTI. Architectural
stack exceptions remain open.

Type 11a RTS accepts single-function fixed and floating-point ALU computation,
register-count LSHIFT, ASHIFT, ROT and the OR forms of LSHIFT and ASHIFT, and
register-selected BSET, BCLR, BTGL and BTST in Classic and full-width VISA.
LEFTZ and LEFTO count leading zeros and ones in the same return forms.
Register-selected FEXT and FDEP also execute, including sign extension and
deposit combined with OR into the previous destination.
Fixed-point and floating-point dual ALU operations publish the sum and
difference in the selected processing elements.
Multifunction multiplication with one or two ALU operations uses the same
register and accumulator writeback on computed returns.
Single-function multiplication, MAC, MSUB, saturation, rounding,
accumulator clear and MR0–MR2 transfers also execute in both
formats. Immediate and delayed transfers use the same compute subset.
The return tests the old flags. Without ELSE, SISD computes
unconditionally and SIMD computes in lanes that satisfy the condition. ELSE
selects active lanes with the inverse condition. A refused stack pop publishes
no compute effect.
Installed fixtures cover the lane predicates, old SZ and MV, split delays,
snapshot replay, and a return from VISA to Classic with a short and a wide
delay slot. The single-function multiplier cases check the physical
accumulators, SRCU, conditional and ELSE writeback, exact clock bounds,
and the continuation in Strict and FastFP32.

Type 11a RTI accepts the same compute subset in Classic and full-width VISA.
Installed tests exercise IRQ2 status restore, P6 immediate and delayed
return, and refusal before compute for an invalid frame. The programming
restriction on delayed return from an IRQx or timer ISR with an automatic
status frame produces a precise refusal before the return or either slot.
See Programming Reference 2.4, page 4-15.

Type 11a RTS (LR) accepts the same compute subset in Classic and full-width
VISA, with immediate and delayed reentry. Installed
fixtures check writeback before the delay slots, the inherited loop endpoints
and counters, the termination frame, and replay from a split delay into a
Classic counted loop in Strict and FastFP32.

Classic type 9 adds non-delayed DAG2-indirect and signed six-bit PC-relative
jumps and calls, optionally with supported single-function fixed ALU computation.
Indirect targets use the old I+M value, wrap to 24 bits and leave I unchanged;
I and M independently select their physical DAG quarter banks. Branch predicates
read the old flags. Without ELSE, SISD computes unconditionally while SIMD
computes in lanes satisfying the condition; ELSE computes in active lanes with
the inverse condition (Programming Reference 2.4, 9-35–9-38, 10-14).
Taken transfers clear the compute interlock; a fallthrough retains its parallel
compute history across bounds and snapshots. A refused full-stack parallel CALL
commits neither the computation nor the call.

Cross-unit RTS dispatch recognizes prepared CALL continuations without requiring
them to be public entries. Ordinary indirect jumps and calls still require
declared entries. Resolving a return exactly at the run bound preserves the
caller root for later execution and cross-Core snapshots; unknown targets retain
their completed prefix. `test/isa/indirect.cpp` checks both numeric identities,
all I8–I15/M8–M15 selector fields, independent DAG quarters, displacement extremes
and wrap, EQ lane combinations with/without ELSE, complete call/return prefixes,
cycle bounds, cross-Core snapshots, interlocks and refusal before parallel effects.
`test/core/native.cpp` also exercises a cached, consumer-linked indirect call.
The pin-predicated fixed ADD in this fixture also runs as full-width VISA.
Other parallel compute classes and architectural stack exceptions still need
independent coverage. The K4 benchmark below exercises nested direct/indirect
calls.

Classic delayed jumps, calls and plain RTS latch the destination and commit
the stack effect at the transfer. A taken CALL records PC+3. Both declared
slots execute before the redirect, with one refill cycle charged at the
second slot. Slots inherit pipeline dependencies from the branch and can
fault at their own PC. A false transfer follows the ordinary sequential
path. Preparation admits adjacent complementary delayed jumps without
parallel computation and rejects other branches in slots. The ISA tests in
`test/isa/delay.cpp` cover instruction and cycle prefixes, cross-Core replay,
absolute, relative and DAG2 calls, 24-bit PC wrap, stack refusal and a slot
memory fault. `test/core/interrupt.cpp` qualifies RTI (DB) for sources without
automatic status stacking.

Long classic DO bodies of at least five words support immediate and admitted
register counts, LCNTR, arithmetic termination and FOREVER. Counted loops
update the current counter when the end word reaches Fetch1. On the final
turn the stack can pop several words ahead of the end. Arithmetic loops
test both lanes in SIMD and account for the trailing pipeline refill.
Counted nesting and complete-turn LLVM grants for eligible counted,
arithmetic and FOREVER bodies are exercised through the public interface. Tests cover zero
count wrap, retained stack cells, exact instruction and cycle prefixes,
cross-Core replay and fault attribution.
Classic immediate MODIFY can stay within an eligible counted grant when
ordinary index addition updates the same register in I0–I6 or I8–I14.
The owned fixture checks 32-bit address wraparound, signed circular
wraparound, guest clocks and exact snapshot replay at the turn boundary.

Counted classic DO bodies of one through four words retain buffered
instructions after the loop and PC stacks pop. The short-loop fixtures cover
startup and drain cycles, the count thresholds for fetch redirection, retained
stack cells, fetch and decode addresses, and snapshot replay after an early
pop. Eligible steady turns execute in the same bounded LLVM loop as long
counted bodies.

Short condition-terminated DO has separate sample points for one-, two- and
three-word bodies. It preserves the remaining pass or iterations after the stack
pop and charges the two-clock arithmetic refill at the final retirement. The
four-word arithmetic loop uses the regular five-stage fetch schedule. Authored
tests cover old ASTAT sampling, a flag changing on either word of a two-word
loop, SIMD lane agreement, FOREVER, exact bounds and cross-Core replay.
Short arithmetic fetch and decode observations derive from the documented
sample points and five-stage pipeline. They have no hardware trace comparison.
Type 13a also accepts external FLAG termination in Classic and full-width VISA.
The shared pin sample qualifies both SIMD lanes at the loop condition boundary.
An installed six-instruction body checks both FLAG1 polarities, a level change
after the sample, an opposite output latch, buffered tail retirement, and
snapshot replay in both numerical modes. This follows the non-counter loop
timing and FLAG condition documented in PRM 2.4, pages 4-53 through 4-55 and 9-50.
An immediate CALL on any of the last three words of an admitted counted
four-word DO suspends the remaining buffered words. The callee can run its
own DO. On a repeating endpoint CALL, the saved PC is the loop header and
the replacement end fetch samples the count at the return boundary. On
the final endpoint CALL, the saved PC is the word after the loop. `RTS (LR)`
restores a suspended buffer after both slots of a delayed return. The
installed-image tests cover a popped loop frame, a live frame, the
zero-encoded full count, false CALL predicates and snapshot replay. The
combined CALL and refill timing awaits hardware comparison.
Endpoint CALLs in counted two- and three-word bodies resume the remaining
buffer at the loop header or return to the linear successor on the final
pass. In a two-word body the return refill reaches the next counter sample
after the frozen clocks. In a three-word body the penultimate word already
sampled the count. A taken CALL in a single-iteration two-word body fails
at the CALL boundary. A false predicate retires the ordinary
loop tail. When a three-word body terminates with the endpoint CALL in
Address, the saved PC carries the loop-termination tag. Fixtures cover
direct and indirect calls, both return forms, buffered passes after a
stack pop and snapshot replay. These combined pipeline observations await
hardware comparison.
An immediate CALL on the penultimate word of a counted three-word DO
suspends the pending end sample. The return refill samples before the
endpoint executes, after both slots of a delayed RTS. The compact
single-iteration buffer keeps its drain clocks. When the replayed sample
terminates the loop with a following CALL in Address, that CALL carries
the termination tag. A false predicate takes the ordinary sample in
place. Fixtures cover both return forms, the compact drain, consecutive
calls and snapshot replay. This combined timing awaits hardware comparison.
An immediate CALL on the first word of a counted two-, three- or four-word DO
saves the buffered suffix after any startup count sample. The CALL flush
replaces the rest of the entry fill. A single-iteration three-word loop
restores the compact buffer and samples during its second word. Fixtures
cover taken and false predicates, startup termination, both return forms,
and a callee that runs a short DO of its own. Four-word fixtures also
cover the full-count encoding, IF NOT LCE on the resumed suffix and a
precise fault for an ordinary RTS on the suspended buffer. The combined
timing awaits hardware comparison.
A delayed CALL at the header of a counted four-word DO executes both
sequential slots and saves the remaining body word across a plain RTS.
The installed-image fixture checks the startup cycle, the steady final
turn's return-frame tag, and replay from the first delay slot. The
count-one startup stack arbitration still needs hardware comparison.
Immediate CALLs in two- and three-word arithmetic and FOREVER bodies
retain either the active loop or its buffered exit across `RTS (LR)` and
`RTS (DB, LR)`. A CALL at the two-word endpoint or the three-word header
can defer the arithmetic sample to the fourth return fetch. That sample
sees flags from the callee, including the last slot of a delayed return.
A following CALL in Address carries the termination tag. Tests cover both
sample outcomes, continuation after a tagged CALL, a taken endpoint CALL
that replaces the final refill, and a callee that uses its own short DO.
Single-word bodies exclude CALL. The combined timing awaits hardware
comparison.
Admitted immediate CALLs in the tail of a long DO preserve the sampled loop
decision across `RTS (LR)` and `RTS (DB, LR)`. The PC stack records a separate
tag when the loop terminates during the call's address stage. Tests cover
continued and terminating counted turns, a DAG2 call into a separate prepared
entry, delayed return slots, suspension of an arithmetic refill while the callee
runs its own DO, and a precise fault for an ordinary RTS on a suspended tail.
An interlock that holds the CALL in Decode delays its address stage past
the counter sample. The saved PC has no termination tag in that case.
Installed-image fixtures exercise this timing in short and long bodies.
Qualified classic IF NOT LCE uses the end-fetch decision in long counted
DO tails and in buffered one- through four-word bodies. At a counted
header reached from its DO, the predicate observes the newly loaded
count with a one-cycle compute or two-cycle branch interlock.
A backedge to the same header follows the normal sample history.
The tests exercise immediate, register and LCNTR setup, SIMD compute,
both header CALL predicate outcomes, and snapshot replay.
The startup timing is derived from the programming reference's
conditional-branch stalls and loop timing tables.
Buffered passes retain sampled decisions after the loop stacks pop and
across CALL and RTS (LR). A held startup fetch ages through its entry
bubble. The tests exercise the separate branch and Execute latencies,
a DAG2 interlock and complete-turn grants for nonterminating counted passes.
An admitted long counted parent tracks the sample clock during a short
child's drain or a long arithmetic child's refill. A counted child preserves
its own observation while the parent samples. Installed-image fixtures cover
simultaneous pops, all four endpoint gaps for long counted children and
arithmetic children of one to three words, parent samples preceding child
setup, and parent outcomes at successive refill clocks. The long counted
child is also exercised across immediate and delayed `RTS (LR)`.
Three- and four-word counted outer loops keep their own expiry observation
while a short child runs or drains. A counted child has an independent
observation. Tests exercise both outcomes in the overlapping buffers,
a parent sample on the last clock of a child refill, and preservation of
the parent's sampled expiry across both return forms after the child drains.
Explicit loop-resource changes, other overlapping configurations, predicates
in the middle of long bodies and unlooped predicates remain unqualified.
Combined condition timing awaits hardware comparison.
An immediate CALL at the endpoint stores the next loop header or the word
after the loop as its return address. On a terminating arithmetic turn the
taken call replaces the loop refill. A false predicate keeps the normal
loop backedge or exit refill. Installed-image fixtures cover both backedge
and exit returns through the connected and separate prepared entries.
The endpoint CALL timing is derived from the branch and loop pipeline
tables. Comparison with a hardware trace remains open.
An immediate CALL at the instruction whose retirement would sample the
end fetch or arithmetic condition defers that sample to the return refill.
The ordinary RTS form admits a return to the first, still-unsampled end
fetch. A deferred arithmetic condition uses the callee flags, including
the final `RTS (DB, LR)` slot. A false CALL samples on the ordinary loop
path. Installed-image tests cover counter timing, direct and separate
DAG2 callee entries, SIMD lane disagreement, both return slots and
snapshot replay. The sample executes at the prepared return address
before admitting another guest instruction. The combined timing follows
the documented pipeline and awaits hardware comparison.
An in-loop JUMP can reach the last four words before the ordinary end fetch.
The target refill samples a long counted endpoint once or selects the
speculative arithmetic backedge and tests its condition. Delayed jumps
advance that fetch stream at each slot boundary, preserving the sampled
state and fetch address in snapshots. The arithmetic test sees the first
slot's flags if it coincides with the second slot, and the second slot's
flags if it occurs in the refill bubble. Installed-image programs cover
absolute, PC-relative and declared DAG2 targets, both count outcomes, a
delayed one-level abort into a parent tail and an arithmetic child whose
branch refill reaches a counted parent's end. In the fourth- and
fifth-last words of the source loop, plain JUMP needs a static in-loop
target.
This timing is derived from the documented pipeline and awaits hardware
comparison.
Classic JUMP (LA) handles qualified long-loop exits through absolute,
PC-relative and DAG2 targets, with either immediate transfer or two delay
slots. A false predicate leaves the hardware loop's outstanding decision
active. A taken exit uses the active frame or the already-popped counted
tail, preserving the parent frame. Authored tests cover precise refusal for
targets inside the current loop, exits across two levels and exits to the
endpoint of an arithmetic parent.
When an admitted long arithmetic child finishes within four words of the
parent endpoint, the parent's Fetch1 event follows the child's actual drain
and refill clocks. A parent arithmetic sample in the final refill clock sees
the flags written by the child's last instruction. The checked path and the
LLVM grant for full child turns share the transition logic. Installed-image
tests cover countdown timing at all four gaps, snapshot replay, an arithmetic
parent and a child refill overlapping an already-popped counted parent with
a pending CALL. These combined pipeline timings are derived from the manual.
For short children within long loops, Fetch1 can reach a parent endpoint
while buffered child words still execute, including during a compact entry
or exit bubble. The parent keeps any earlier fetch decision across the
short child fill. Tests exercise counted bodies of one through four words,
a short arithmetic child, a late arithmetic parent sample and snapshot
replay with both active and already-popped frames. The overlap timing is
derived from the documented pipeline observations.
Counted three- and four-word outer loops and three-word `DO FOREVER`
can nest a short DO with a distinct earlier endpoint. The outer buffer
survives the child, including when the outer counted frame has already
popped. Tests cover one- and two-word counted children, a one-word
arithmetic child, both child positions in a four-word parent, and a
counted child that admits complete native turns. Fetch and decode
observations across the handoff are derived from the short-loop timing.
When both short buffers are nested in a long DO, their fetch stream still
reaches the long endpoint at the correct point in the drain. Tests exercise
all four counted outer endpoint gaps, another middle pass, a compact
middle loop, and a long arithmetic condition sampled across the handoff.
The authored expectations use the documented fetch and decode timing.
An immediate CALL in an overlapping short child saves the outside fetch
position, sampled conditions and any suspended short parent. `RTS (LR)`
and `RTS (DB, LR)` restore that context. The return can finish a displaced
ancestor sample or resume a short parent after a terminal child CALL.
Fixtures exercise an already sampled ancestor, an unsampled ancestor,
callee-owned nested short loops and the last return slot's arithmetic
flags.
An immediate CALL on either of the final two words of a long arithmetic
child suspends the enclosing tail and the child's pending refill.
`RTS (LR)` and `RTS (DB, LR)` restore the tail. On a returning backedge
the child continues at its header. On a terminating pass the return
refill reaches enclosing end fetches displaced by the CALL. A taken
endpoint CALL replaces the child's own final two refill clocks.
Fixtures exercise all four gaps to a counted parent, its `NOT LCE`
latency and termination tag, and a displaced arithmetic parent sample
after a separate callee runs its own DO and sets SIMD flags in the last
return slot. Consecutive CALLs can independently sample two counted
ancestors.
Immediate CALLs in shared long tails restore sampled conditions and
defer an outstanding fetch or arithmetic test to the return refill.
The terminating pass of a counted child can reach the parent's sample.
A repeating endpoint CALL returns to the child header. Fixtures cover the four
counted parent gaps, a CALL following a sampled parent, false `NOT LCE`
predicates, a prepared edge that bypasses the child setup, and the
arithmetic child and parent tests across separate return entries.
Other branches in an overlapping refill remain unqualified. The combined
timing awaits hardware comparison.

Type 5a in ISA and VISA transfers raw data among R/S and I/M/L/B registers, including
cross-PE data moves and raw40 register swaps, with supported single-function fixed
ALU computation. Both effects read the old operands and predicates; admitted UREG
writes take priority over ALU data while the ALU flags and sticky effects survive.
Complementary data destinations use their own lane predicates; a shared DAG
destination uses PEx only. This follows PRM 2.4 tables 4-39/4-44 and the discussion
on 4-102–4-103. The type-5 example on 9-24 describes an AND predicate. The
functional simulator confirms independent lane admission for the raw data move
paired with a floating butterfly below. Full Strict qualification of other
type-5 combinations remains open. The installed VISA test checks three-parcel
advances, pre-instruction source reads and raw40 exchange priority over a
conflicting ALU result in both numerical modes. Immediate type 17 also writes
S0–S15 and all DAG fields. An admitted Bx write also initializes Ix in the same
physical DAG bank, as described in PRM 2.4, page 6-21. Register and memory transfers use
the same writeback. Raw transfers retain their extension bytes in FastFP32.

Classic type 18a implements BIT SET, CLR, TGL, TST and XOR for USTAT1–4.
SISD changes the named register or PEx BTF. SIMD uses the named register
for PEx and its peer for PEy. TST checks all selected bits, and XOR compares
the entire word. Both set or clear only the corresponding BTF. The installed
ISA tests check complete state, both numerical modes and each named/peer
direction. They also exercise TF and NOT TF predicated transfers, an adjacent
conditional branch's interlock, snapshot replay and a batched backward branch.
BIT TST and XOR also read MODE1/2, MMASK, FLAGS, ASTATx/y, STKYx/y, IRPTL,
IMASK, IMASKP and LIRPTL. With SIMD on, unpaired sources supply the same word
to both BTF evaluations. ASTAT and STKY supply their named and complementary
words independently. Fixtures check complete state after each test, including
when ASTAT supplies the old BTF. See [the simulator probes](numeric-reference.md#control-register-bit-tests).
FLAGS accepts Type 18a SET, CLR and TGL for output selections and output
levels. Even readback bits are the owner's external samples. A level toggle
inverts the sampled pin. Output-select changes update the direction latch.
The output latch changes the effective drive one processor clock after retirement.
The installed Classic and full-width VISA fixture supplies feedback after four
wait states, as described on pages 4-90 and 4-91 of Programming Reference 2.4.
It checks distinct latch and sample values, unselected pins and snapshot
replay. A level write to an input faults before retirement. A single operation
that selects both the direction and level of the same pin is invalid.
The stopped-owner query certifies a six-clock `BIT TST FLAGS` and backward
`IF NOT TF JUMP` turn when the selected input and bit-test flags are already
low. Classic and full-width VISA fixtures check the Address interlock,
branch refill, exact owner grant and snapshot continuation in both arithmetic
modes and in SISD and SIMD. They also check that a new input sample, output
direction or an existing bit-test flag prevents certification. The owner
also keeps a separate boundary for an active or transitioning timer and
executes certified work before publishing the core state.
Classic and full-width VISA Type 2a compute accepts FLAG0_IN through FLAG3_IN
and their complements. It samples the owner's pin level for PEx and both
SIMD lanes. The installed fixture varies pin levels independently of the
output latches, checks suppressed writeback and ASTAT, and repeats a sample
update after restoring a snapshot. Classic and full-width VISA Type 5a and
compact Type 5b register transfers use the same predicate for both lanes.
The installed fixture checks a parallel ADD using the old operand, moved
40-bit words, suppressed effects and the mixed-width VISA PC. See
Programming Reference 2.4, pages 4-93 through 4-97 and 9-22 through 9-24.
Classic and full-width VISA Type 3a and compact Type 3b use the owner pin
sample for register-offset memory transfers. The installed fixtures check
positive and complemented predicates, suppressed accesses and DAG updates,
old store operands with parallel ADD, and ordered SIMD callback refusal.
Type 4a/b immediate-offset transfers, Type 6a immediate shifts with or without
a parallel memory transfer, and Type 7a/b register `MODIFY` also use the
sample. Classic and VISA fixtures exercise enabled and suppressed execution,
both SIMD lanes, shared DAG updates, and compact instruction widths.
Classic and full-width VISA Type 8a direct JUMP and CALL accept FLAG0_IN
through FLAG3_IN and their complements, including delayed branches. The
owner supplies the pin sample for both lanes. The branch has the
second-instruction FLAGS write interlock described in Programming Reference
2.4, A-35. Installed immediate transfer fixtures check preceding ALU
operations and FLAGS writes, distinct pin and latch values, the tagged
return address and snapshot replay. The Classic and mixed-width VISA delayed
fixtures change the pin after issue and verify both slot boundaries and the
saved continuation. VISA also checks compact RTS with a restored snapshot.
Classic and full-width VISA Type 9a share the pin sample with parallel compute.
Installed fixtures vary FLAG2 independently of ASTAT and check non-delayed
DAG-indirect JUMP and CALL, fixed ADD with and without ELSE, SISD and SIMD lane
selection, tagged continuations and snapshot replay in both numeric modes.
Separate Classic Type 9a and two-parcel VISA Type 9b fixtures without parallel
compute check the signed index modifier, unchanged DAG state, both branch
decisions, two VISA caller slots and the tagged continuation. Plain Classic
Type 11a and compact Type 11c RTS sample the same pin. Their installed fixtures check the saved call frame,
untaken fallthrough and snapshot replay in SISD and SIMD. FLAG-qualified
Classic and VISA RTS (LR) restore a Classic counted loop after the saved
call. Immediate and delayed cases exercise both pin polarities, compute,
return slots, a retained frame on a false predicate and snapshot replay.
RTI also accepts
pin predicates in Classic, full-width VISA and compact VISA
(Programming Reference 2.4, pages 9-44 through 9-47).
The installed fixtures verify taken and untaken paths, the sampled pin
versus the output latch, status frame ownership, the original continuation,
and snapshot replay in both numeric modes. Delayed P6 fixtures restore the
interrupted instruction set after both slots and verify mixed VISA slot
widths, the refill clock and replay from the second slot. Pin-predicated RTS
with loop reentry or parallel compute, other loop-abort shapes and hardware
DO/UNTIL remain open.

Classic and full-width VISA Type 8a/9a and two-parcel VISA Type 9b JUMP (CI)
support immediate transfers and delayed transfers from sources that do not
automatically save status. A taken CI releases the interrupt source and
restores any automatic status frame. Programming Reference 2.4, page
4-15 excludes DB when leaving IRQ or timer ISRs with automatic status
frames. Those cases refuse precisely on a taken branch.
The tagged PC continuation and suspended loop state stay available for
RTS (LR), including after a new interrupt from the same source. A CI taken
outside an active interrupt frame fails before altering registers. Declared
variant transfers hand the cleared source to the owner. A reduced return
resumes the saved code identity and variant with the interrupted instruction
set and loop state. See Programming Reference 2.4, pages 4-36 and 4-74 for
self-nesting and return into counted loops.

Type 5a ISA and Type 5b VISA accept data-register moves to FLAGS without a
parallel compute. The PEx predicate selects the write. Input samples survive
the write, and pin levels can change on outputs whose direction is unchanged.
A direction change preserves the output latch and is refused if the operand
also changes that pin's level. Installed fixtures check the pending effect,
a false VISA predicate, a direction change, and a conflicting operand.
Full-width Type 5a also accepts fixed and floating ALU operations with a FLAGS transfer.
The Classic and VISA fixtures check the aliased old source, the pre-compute
PEx predicate, independent SIMD compute, driver timing and snapshot replay.
Classic and full-width VISA Type 17a and compact Type 17b use the same
timed FLAGS write. Installed fixtures check mixed-width PC advance,
unchanged input samples, effective driver order, refusal and snapshot replay.
Classic and VISA Type 14a also load FLAGS from absolute DM or PM. Installed
fixtures cover the scalar SIMD transfer, high word selection in a PM long
word, the driver deadline and precise refusal of a conflicting update.
Types 3a/3b and 15a/15b accept unconditional indexed FLAGS loads at natural
width with no parallel compute. The installed program checks the circular
DM post-modifier, the low word of an indexed PM long word, a signed compact
offset, mixed instruction widths, driver timing, refusal and snapshot replay.
Classic and full-width VISA Type 3a also accept conditional FLAGS loads. PEx
selects the transfer. Either predicate advances a post-modified index in SIMD
(Programming Reference 2.4, page 4-103). The installed fixtures check all
four predicate pairs, including a PEy-only update with an unmapped source.
The indexed FLAGS transfer can share an instruction with supported compute.
The fixtures check that an ADD which clears AZ still performs the load under
the old PEx predicate, while a PEy-only ADD advances the DAG and leaves FLAGS
unchanged. They cover Classic, full-width VISA and snapshot replay.
The same Type 3a fixtures exercise the forced-long normal-word override.
PEx selects the two-word access and the explicit word supplies FLAGS.
Type 18a SET, CLR and TGL also write MODE1.IRPTEN and MODE1.NESTM. The
register readback changes at retirement. Interrupt admission sees the new
mode after one additional processor clock. The Decode hold applies to the
next instruction even when the write leaves the value unchanged. Installed
fixtures check successive writes, a nesting toggle, interrupt entry during
a pending effect, and snapshot replay. Other MODE1 writes remain open.
The owner can latch a maskable primary or extended interrupt independently of
its mask and vector admission. A new primary event survives a pending software
latch write, and the active interrupt suppresses events for its own source.
The owner can also query whether settled masks or interrupt priority exclude a
source. The interrupt fixture checks global, primary and extended masks,
nested priority and delayed-transfer admission. The query returns false while a
mask effect or delayed transfer is pending.
Other SREG operands and their architectural effects are tracked in #27.

DAG loads retain two recent physical-register dependency tags across owner
bounds, native transfers and snapshots. Address generation after I/B/L loads of
the same index stalls two cycles, or one with an intervening unrelated cycle;
M dependencies require the same M register (PRM 4-111–4-116). Nominal cycles
include the actual stall and a deadline finishes the entire instruction. Branch
bubbles drain that history; concurrent Decode/Address interlocks use the longest
stall. Acyclic grants reserve the worst case and account actual cycles. Current
fixed-cost loop grants require empty incoming DAG load history and no DAG loads
in the loop; other cases use the same lowering in the cold exact path until
proved cyclic dependency costs are available. Standalone MODIFY/BITREV does not
create a UREG-load tag; its existing consumer-timing qualification gap below
remains open.

`test/isa/register.cpp` compares complete register state for every prefix, both
numeric identities, all DAG fields and register selector fields, independent DAG
quarter/data bank configurations, conditional SISD/SIMD moves/swaps, extension
bytes and old-operand/ALU-priority cases. Memory and indirect-branch fixtures check
zero/one/two intervening instructions, matching and unrelated I/M/L/B loads,
consecutive pending loads, conditional loads, overlapping compute/branch stalls,
cycle deadlines and cross-Core snapshots. Cached consumer-linked IR also loads
B/L/I and consumes them in a circular MODIFY. This is ISA evidence; K4
performance is measured separately in the benchmark layer.

Register-count ROT projects the full signed 32-bit count, rotates the fixed-point
word modulo 32, clears the destination extension byte, updates SZ and clears
SV/SS while preserving other flags and STKY (PRM 2.4, 11-63). It uses the same
conditional lane and writeback machinery as other computations.
`test/isa/rotate.cpp` checks every source bit, zero/full words, large positive and
negative counts including both signed extrema, destination/source/count aliases,
independent data banks, SISD/SIMD predicates, ALUSAT/RND32 preservation and both
numeric identities against an independent bit permutation. A shifter-condition
branch checks its interlock across a cross-Core snapshot. Standalone classic
type-6 immediate ROT uses the same LLVM rotation and writeback with a signed
8-bit immediate count. Its installed fixtures cover all 256 count encodings,
zero/full words and every source bit, source/destination aliases, distinct
physical read/write banks, SISD/SIMD predicates, raw extensions, flags and sticky
preservation under all bank/SIMD/ALUSAT/RND32 selections, both numerical modes
and whole-unit runs against instruction/cycle prefixes with snapshot replay.
Both count forms check the shifter-condition branch interlock.

Classic LSHIFT and ASHIFT, including their OR forms, lower the full signed
register count and standalone signed-byte immediate. Installed fixtures in
`test/isa/rotate.cpp` exercise the signed extrema, both edges of the word,
arithmetic sign fill, source/destination aliases, old OR data, raw writeback,
lane-local predicates, bank selection and shifter flags in both numerical
modes. The native results are checked against independent bit routing and
leading-sign counts at instruction and cycle boundaries. The simulator-backed
ASHIFT overflow rules are recorded in
[numeric-reference.md](numeric-reference.md#shifter-and-bit-fifo-details).
Signed-byte immediate forms consume DATA alone. DATAEX extends the separate
12-bit field and FIFO operands. Owned LSHIFT and ROT packets with nonzero
DATAEX verify the distinction in the installed image.

The same ISA fixture runs 608 independent paired expectations for single-bit
modify/test, exponent and leading counts, and all six field operations through
installed Strict and FastFP32 images. It covers unsigned off-scale bit
positions, non-writing BTST, the input AV and sign for EXP (EX), and register
and standalone immediate field operands. The field cases check the DATAEX
extension, empty fields, exactly full and off-scale fields, sign extension and
OR with the old destination. Both PE predicates, physical banks and full raw
writeback are checked at instruction and cycle boundaries. Type 6 also lowers
the immediate shifter with a simultaneous data-register transfer. See
`encoding.md` for the two type-6 formats.

Classic BITDEP, BITEXT, BITEXT (NU) and both BFFWRP directions run through
installed images in both numerical modes. The paired fixtures cover register
and standalone immediate operands, stale raw storage, zero and full lengths,
pointer thresholds, bank selection and lane predicates. A five-instruction
sequence checks raw FIFO state and write pointers at a bound and after replay
on a second Core. Selected lanes with prohibited operands fault at the
instruction with its raw encoding and the retired prefix preserved.
Software and counted hardware loops check that a second-turn FIFO fault
preserves the first turn's state and progress. Multi-turn grants use the
per-instruction path for FIFO transfers that can refuse an operand.
`test/core/memory.cpp` checks that such a refusal leaves both transfers of an
unconditional type-1 packet untouched. The reference uses the documented
left shift for extraction. Silicon behavior of the simulator's differing
unoccupied bits remains unverified.

Classic type 14 absolute data-register transfers cover both PM and DM, both
data bank halves, explicit R and S registers, and paired normal-word offsets.
Type 16 immediate stores cover short, normal, long and extended declared
views, including zero extension, long-word replication, alternate DAG banks,
signed post-modification and circular sticky/interrupt effects. Installed
fixtures compare complete registers and padded storage in both numerical
modes. The Exact callback fixture checks explicit-before-implicit stores,
the retained first write on refusal, and retirement before yield with the
single shared index update.
VISA Types 16a and 16b share these indexed store semantics. Type 16a supplies
all 32 data bits and Type 16b sign-extends the 16-bit payload. The mixed-width
installed fixture checks signed bounds, a full immediate, both memory spaces,
SIMD lane order and post-modification. Preparation checks the reserved fields
and reports the original width in each encoding.

Classic type 15 transfers use direct normal-word PM/DM layouts, pre-indexed
32-bit displacements, physical DAG/data banks, explicit R/S registers, SIMD and
read broadcast. Full raw registers and padded storage are checked at every
instruction/cycle prefix by `test/isa/memory.cpp`. `test/core/memory.cpp` checks
precise access/refusal prefixes, rebinding, declared code-storage reads, protected
code-alias writes, ambiguous/truncated layouts and missing implicit SIMD storage.
The core memory suite checks short-word SSE and SIMD stride, PM/DM aliases,
long-word neighbor registers and broadcast, and raw 40-bit transfers. It checks
declared callbacks for access order, refusal, yield, delay-slot continuation and
replay, including 40-bit payloads. The Core control suite checks prepared
handoffs on direct, computed and delayed control flow, rejected installations,
generation rebinding and snapshot replay. The memory suite checks coherent
short and normal stores through PM/DM code aliases, including unchanged bytes
and binding revocation on a later I/O fault. It also checks transfer in a live
delay slot. The native suite checks active counted-loop handoff and rejection of
an incompatible loop plan through a cached, consumer-linked artifact.
It also checks consumer-linked read and write roles through a cached artifact,
including owner binding, yield after retirement, access fault and replay.
Types 14 and 15 now lower the data-register forced-long form. Normal-word
fixtures check the same-PE neighbor, explicit R5 loads and S5 stores, both
buses, both address forms, data/DAG banks, SIMD, broadcast and odd-address
alignment latches. Short, long and extended native views retain their own
transfer widths. A checked callback test retains the first write when the
second callback refuses the transfer without retiring the guest instruction.
The odd-address placement and short-word override differences between CCES
and Programming Reference 2.4 remain unverified on silicon. See
[memory.md](memory.md) for the storage contract.

Type 7a register `MODIFY` in ISA and VISA supports the implicit source destination and
an explicit destination in the same DAG. Computation evaluates each lane's
predicate independently. Either active lane can trigger the single shared
index update. Wrap uses the source B/L independently of CBUFEN and reports
I7/I15 overflow from the source, including an enhanced destination. Installed
tests cover both DAGs, physical quarters, signed modifiers, circular overflow,
combined fixed ADD, both lane predicates, complete state under instruction and
cycle bounds, and both numerical modes. A following dependent memory read
uses the updated index without a DAG register-load stall. Explicit I/M/B/L
loads before `MODIFY` retain the corresponding two-, one- and zero-cycle
interlocks. See the simulator observations in
[numeric-reference.md](numeric-reference.md#register-modify-and-dag-interlocks).
VISA also supports two-parcel Type 7b without a compute operation. A mixed-width
test checks a PEy-only predicate causing shared circular address writeback and a
compact update with a negative modifier in the other DAG.

Classic type 19 implements immediate MODIFY/BITREV, including distinct source
and destination I registers. The source B/L define circular adjustment before
bit reversal; MODIFY ignores CBUFEN for nonzero L. All sixteen I registers, all
within-DAG destination choices, both physical banks in each DAG quarter,
positive/negative adjustment, wrapping and raw bit reversal are exercised by
`test/isa/dag.cpp` in both numeric identities. Each prefix compares all registers
under instruction and cycle bounds. SIMD does not duplicate the DAG operation.
Canonical I7/I15 updates test the documented sticky/interrupt latches, including
CBUFEN with L zero. Overflow routing when an enhanced I7/I15 operation writes a
different I remains unverified: the implementation follows the source buffer,
and the enhanced matrix deliberately does not claim that overflow case. Immediate
consumption timing after a standalone MODIFY/BITREV has not been observed on a
primary implementation; the current nominal one-cycle operation follows the DAG
operation model. These gaps prevent complete Strict profile qualification.

Changing I values remain SSA across loop grants. Complete normal-word spaces
use the current index directly without access guards. Changing sparse mappings
currently select the cold exact path pending their affine proof. Core fixtures
check moving-index scalar/SIMD copy and checksum loops, exact sparse failure and
cross-Core snapshots. Cached consumer-bound IR preserves circular mode and DAG
bank metadata. The installed SDK also executes an index update and a subsequent
load. These authored controls are not K5 measurements.

Single-packet counted Classic loops with ordinary read-only DM/PM transfers
group the program-cache check and possible fill. Fixed multiplier packets
publish sticky overflow throughout the grant and ordinary multiplier flags
from its final turn. In circular mode the linear DAG version proves both
index trajectories before executing the grant. Short prefixes, positive and
negative modifiers, wrapping, cache modes and final multiplier flags are
checked against independent operands and scalar snapshots.

A whole-turn grant can reduce a scalar, signed fractional MAC into a 64-bit
sum. The two ordinary streams consume consecutive words in opposite
directions. One pass computes the integer sum and the maximum unsigned
magnitude of the right operands. The maximum and starting accumulator bound
every partial sum to signed 64 bits before publishing the result. Unproven
grants retain the 80-bit multiplier path. The fixture checks both register and
memory operands at the signed minimum, exact deadline and final states, the
last loads, the inactive processing element and sticky overflow after
cancellation.

An eligible long counted loop can issue the fixed-cost prefix of its terminal
pass within the remaining instruction and cycle budgets. The exact sequencer
handles the Fetch1 count sample, frame pop and remaining words. The fixture
checks full snapshots immediately before and after Fetch1 against scalar issue.
Long counted grants can use direct DAG additions when every update has a
nonnegative step and the full trajectory fits each circular buffer. The
terminal fixture compares whole and split execution with scalar issue for
in-range trajectories and circular wrapping.

An isolated literal DO with an eligible long counted body can issue its
setup and complete body in one grant under both run limits. The preceding
turns use proven in-range DAG additions. The terminal turn keeps circular
updates, expires the counter and pops the frame at Fetch1. The grant
checks the program-cache follower before the first read and publishes
possible cache fill once. The fixture checks a final wrap and an earlier
wrap, final PM data and cache state, and IRQ eligibility against split
execution.

If every changed index covers exactly one complete circular buffer and
only its final update wraps, the admitted grant writes the original
index at that update. The ordinary grant remains available for other
in-range trajectories. The same terminal fixture covers both admissions
and falls back to exact issue when an earlier update wraps.

An ordinary backward jump can group complete outer turns containing
one eligible literal DO when the inner DAG paths return to their
starting indices. The grant retains the taken redirect clocks and
writes the final loop and PC stack cells and overflow latch. Its budget
reserves a complete taken turn before each grouped issue. An authored
fixture checks the independent clock count, a stop at the backedge,
interrupt entry and return, the PC stack near overflow and PM updates
supplied between native calls.

An admitted scalar outer grant can read invariant, guest-read-only PM
operands once before its first complete turn. Signed fractional chains
seeded by a clear or signed MR1 value can use a 64-bit unscaled accumulator
when the two largest PM operand magnitudes in each inner turn sum to at most
2^31. Other operand ranges use the architectural 80-bit accumulator. The fixture
checks both signed rails, a coefficient sum above the limit, ties to even,
sticky overflow, underflow, reads after a circular wrap and a coefficient
register overwritten by a rounded result.

An eligible noncompact one-word counted loop can issue its buffered tail
within a single grant. The first packet still expires the count and sets the
interrupt shadow. The final continuation preserves all admitted words and
clocks. The MAC fixture also checks IRQ2 eligibility on the expiry boundary
and through snapshot restore.

A literal DO with an eligible one-word fractional MAC body can execute
as one native grant when its setup, startup hold and complete body fit
both budgets. The grant retains the Fetch1 expiry clock, interrupt shadow,
final memory loads and circular index updates. The fixture compares the
whole grant with execution split at the instruction deadline and with
one-instruction issue.

An outer software loop can group complete short counted MAC turns with
a matching preload, final MAC, signed rounding and saturation. Exact
ordinary memory, stable read-only PM, linear data indices and a bound on
all signed fractional partial sums admit the vector reduction. The
grant projects the final operand registers, loop stack and Fetch1 IRQ
deadline. The fixture checks the scalar state, a stop at the outer
backedge, IRQ return and a PM update that selects the wide path on the
following call.

Accumulator rounding adds the exact half-word bias selected by the retained
word's parity and clears the discarded bits. Signed saturation tests whether
the truncated word sign-extends to the original 80-bit value, then clamps an
out-of-range value according to its wide sign. The numeric fixtures cover
ties, saturation boundaries and accumulator continuation.
SISD fixed-point products widen the active lane's operands and multiply them
as scalars. The product extends to 80 bits before fractional scaling and the
normal accumulator and flag updates.

`test/isa/fixed.cpp` obtains 116 paired-lane expectations from the independent
Python reference and executes them under both numerical identities, both register
halves, four physical bank selections and SISD/SIMD. It compares complete visible
register state after exact partial bounds and fully admitted blocks. This is
integer execution in FastFP32, not qualification of its floating contract.
`test/isa/control.cpp` consumes 2,944 independent paired-status/condition cases
under absolute/relative targets and both numerical identities. It checks full
visible state after instruction and cycle bounds, scalar and SIMD predicates,
24-bit address wrapping and an authored backward loop's flags and cycle costs.
`test/core/control.cpp` checks precise missing-target faults and replay in another
Core, including a snapshot between the compute and conditional branch. A million-iteration native
control loop checks progress and EMUCLK carry without recursive guest transfers.
Nested authored calls check full raw state at every instruction/cycle boundary
in SISD/SIMD and both mode identities, including nonempty initial stacks. A
callee snapshot replays in another Core; changing its return cell exercises the
guarded cold transfer and undeclared-target boundary. Absolute/relative CALL
and RTS predicates reuse independent paired-status records under both numerical
identities. False predicates preserve unsupported stack states; unsupported
empty, overflowed or tagged returns stop without retiring or changing registers.
Reserved branch fields refuse preparation; legal but unimplemented modifiers
refuse explicitly. These are ISA checks, not K4 benchmark results.
Each prepared unit starts at a declared entry. Direct calls and fallthrough
into adjacent spans may transfer to another declared entry. The saved root
then identifies the successor, including at an exact entry bound. Artifact
metadata preserves that root across loading and binding. Disconnected and
overlapping entry paths, owner PC replacement and cross-Core replay compare
complete state.
`test/core/native.cpp` checks six sequential spans with nested calls against
an independently specified order and cycle count for each of 60 instructions,
a single-span execution and a snapshot at an owner boundary. Additional
Strict and FastFP32 fixtures place span entries inside a counted loop and
delayed jump and exercise VISA saturation changes across span boundaries.
A restricted callee test checks a high bank omitted by the owner at a target
whose MODE1 mask includes more bits than the caller's.
Simple contiguous backedge loops receive a whole-turn grant and account on exit;
acyclic control flow uses a conservative unit grant. Other cycles use the cold
exact path until their loop plan is implemented. Independent five-turn programs
compare complete state at every instruction and deadline, in both numerical
identities, SISD/SIMD and both low data banks. The optional poisoned-state build
runs the same tests with stale pinned fields guarded. Full PM/DM virtual mappings
and cross-unit flag recipes remain open; no performance result is claimed here.

`test/core/native.cpp` checks cache round trips/refusal, consumer-linked LLVM IR,
precise bounds and undeclared exits, stopped installation, code validation,
memory rebinding and snapshot replay in another Core. The installed CMake
consumer executes its own literal instruction program, snapshots inside a callee
and replays the return. Cached bitcode also executes a call/return after loading
and binding through consumer-linked IR. Cached memory IR is also loaded and
bound with alternate DAG/data banks and broadcast.

The Linux x86-64 Release regression for PR #35 passed 24 CTest checks with
Clang/LLVM 19.1.7, including both ISA suites and an installed CMake consumer.
The [benchmark report](../test/bench/README.md) records checked K1–K6 results
and Linux hardware counts for its measured revision. Final macOS ARM64 and
sanitizer qualification remain open.

## Single-function floating compute

Classic type 2a lowers floating ADD, SUB, their absolute forms, average,
multiply, PASS, negate, ABS, RND, COMP, COPYSIGN, MIN, MAX and CLIP. It also
lowers FLOAT, FIX and TRUNC with and without a scale, SCALB, MANT, LOGB,
FPACK, FUNPACK, RECIPS and RSQRTS. Strict applies the instruction-specific
guest rounding and precision rules. FastFP32 rounds
computational inputs and results to binary32 with the guest rounding direction.
Both identities use the raw register file and leave guest MODE1 visible.

`test/isa/floating.cpp` runs independently authored instruction fields and
14,712 paired expectations, split evenly between Strict and FastFP32,
through installed images. It checks full register state,
arithmetic flags, comparison history, sticky flags, and progress for admitted
blocks and partial bounds in SISD and SIMD, with alternate banks and separate
lane predicates. A raw register move carries an extended midpoint between
physical banks. A floating compare of that copy drives a conditional fixed
PASS across the mode-specific precision boundary, and a later compare preserves
CACC through an overwrite of the ordinary ALU flags. The sequence runs with upward
host rounding and checks the unchanged host rounding mode. The preparation
suite round-trips the Strict artifact and checks cross-mode refusal.

Strict extended round-to-nearest uses two integer lanes for significand
products and aligned sums. Conversion of the exact unsigned sum (at most
36 bits) to binary64 supplies the leading bit and exponent. Integer rounding
keeps the guard, round and sticky information. A special operand or a result
at risk of underflow or overflow in either lane takes both through the full
range and flag computation. Signed integer to extended conversion is exact
before scaling. A separate five-instruction SIMD test swaps finite halfway
rounding and cancellation with overflow and invalid operations between lanes,
checking the full state and the host floating environment under downward
rounding. No fast-math permissions are required.

The matrix verifies negative zero and NaN flags, RND32 and explicit RND
classification and output widths, COMP history on unordered inputs, and the
minimum-normal boundary. It distinguishes Strict RND32 truncation from
FastFP32 operand rounding and handles extension-only NaN inputs in each mode.
It verifies the signed invalid result from floating multiplication. The
original operands and guest MODE1 retain their full contents. The observed
Strict boundaries and their reproduction procedure are recorded in
[numeric-reference.md](numeric-reference.md#adsp-21489-simulator-observations).
Classic FLOAT and FLOAT BY preserve signed fixed-point inputs and scale
operands, and produce extended Strict or binary32 FastFP32 results. The
matrix covers integer low bits, ignored raw operand extension, exact zero,
overflow, signed underflow, and extreme scales in both widths and rounding
modes. SCALB covers signed fixed scaling, infinity and NaN classification,
and the midpoint where minimum normal and AUS occur together.
FIX and TRUNC check signed rounding and saturation, with full invalid-result
flags and raw widths. MANT and LOGB check projected mantissas, fixed exponent
outputs, signed-zero and infinity handling, and NaN sentinels. FPACK and
FUNPACK cover short subnormals, inexact packing, clipping and shifter flags.
RECIPS and RSQRTS exercise both endpoints of every observed seed bin,
with signed and exceptional inputs and unchanged inactive lanes. Preparation
tests also load an artifact containing a seed table.
Floating-workload performance is tracked separately from the fixed K1–K6 identities.

## Floating dual and multifunction compute

Classic compute lowers the dual floating ADD/SUB and the floating product
paired with ADD, SUB, scaled FLOAT, scaled FIX, average, ABS, MAX, or MIN.
The floating butterfly issues the product, sum and difference together.
Each operation consumes old operands and retains its scalar rounding and
exception rules. Dual ALU flags and sticky effects are combined. The product
owns the multiplier flags and leaves the accumulator unchanged.

An aliased ALU destination takes precedence over a binary multifunction
product. In the floating butterfly the sum wins over the product, and the
product wins over the difference. All operations still contribute flags.
Identical sum and difference destinations are explicitly refused. The ADI
assembler diagnoses that encoding as ambiguous. The supporting simulator
observations are in [numeric-reference.md](numeric-reference.md#parallel-arithmetic-and-lane-expectations).

`test/isa/floating.cpp` runs 1,008 paired expectations through installed
images, evenly split between Strict and FastFP32. The matrix checks raw
destinations, untouched accumulator and register state, lane-local ASTAT and
STKY, rounding directions, SISD, SIMD, alternate banks and each lane's
predicated admission. It checks one- and two-instruction bounds with snapshot
replay. A separate type 5a case pairs the butterfly with a raw register move,
checking the move's old source, the shared destination and both lane predicates.

`test/core/memory.cpp` checks floating compute with a type 1a dual transfer in
both numerical modes. It verifies PM/DM alias order, old extended operands,
the numerical modes' distinct rounding points, register and DAG writeback,
and callback yield and failure after earlier bus effects. A declaration
refusal preserves RAM and retires only the preceding instruction.
`test/core/hostfault.cpp` checks the committed store prefix and fault metadata
for Direct protected accesses paired with floating compute.

The same-destination dual-load fixture follows the documented DAG1 writeback
priority. The CCES functional simulator selects the PM value with both shared
and separate internal memory blocks. Silicon confirmation of the conflicting
loads remains open. Both reference observations are recorded in
[numeric-reference.md](numeric-reference.md#parallel-arithmetic-and-lane-expectations).

Classic type 3a data-register transfers, signed six-bit type 4a transfers and
type 6 transfers with immediate shift run with supported compute in installed
images in both numerical modes. The fixtures check both buses, reads and
writes, register and immediate pre-indexing and post-modification, circular
wrap, SISD and SIMD predicates, separate data and DAG banks, broadcast and
explicit S registers. Computation and stores use the old operands. Loads
write back after compute and take priority when they share its destination.
The memory tests also check an implicit-only short-word load, long-word loads
and stores with one lane selected, the pre-index modifier interlock, selected
I/O callbacks, ordered refusal and precise FIFO faults before a parallel store.
The core follows the manual for type-6 lane selection and SISD broadcast.
See [the simulator observations](numeric-reference.md#predicated-single-bus-transfers)
for the cases where CCES diverges.

Classic 3a, 14a and 15a transfer I, M, L and B through the selected physical
bank. `test/isa/memory.cpp` checks both buses, absolute, immediate and
register-modified addresses, SIMD predicates, short-word extension, raw
extended transfers, and natural and forced long-word neighbors. The forced
pair callback test checks that a second read fault leaves both DAG registers,
the post-modifier and the computation uncommitted. Preparation rejects an
indexed transfer to or from a register in its addressing DAG.
`test/isa/dag.cpp` checks two/one/zero stalls on the explicit target and the
forced neighbor across bounds and snapshot replay. Normal and natural
long-word loads reserve the explicit register. Forced long-word encodings
reserve both before evaluating the predicate. Simulator timing, including
the additional PM access clock in the probe, is recorded separately in
[the reference notes](numeric-reference.md#dag-registers-as-memory-operands).

USTAT1–4 and PX1/PX2 support classic register and immediate moves and
types 3a, 14a and 15a memory transfers. Combined PX supports its raw40
register moves with R/S, moves with its own halves, the 64-bit self-move,
the documented USTAT pair and DAG word transfers, immediate replication and
full long-word and 48-bit memory transfers. Installed
fixtures cover independent predicates, register aliases, old sources in parallel
compute, all four physical DAG bank selectors, a dependent DAG2 jump across
bounds and snapshot replay, both buses, and broadcast. Tests also check refused
pair and triplet callbacks, overlapping ordinary and packed data views, and
declared code replacement through a packed store. See
[the register and memory observations](numeric-reference.md#user-status-and-bus-exchange-registers-as-memory-operands)
for the simulator differences in absolute long-word stores and register moves.

Type 5a reads LCNTR, MODE1, MODE2, MMASK, FLAGS, ASTATx/y, STKYx/y, IRPTL,
IMASK, IMASKP and LIRPTL. Types 3a, 14a and 15a also accept them as store
sources. Installed fixtures check raw 32-bit projections, lane and bank
selection, old flags with parallel compute, memory footprints across widths,
and IRPTL after a DAG overflow in the same native grant. LCNTR can also be
written by type 5a, an immediate type 17a or a load in types 3a, 14a and 15a.
Installed tests cover masked writes, a fault in a forced pair, and immediate
use of the preload by a type 13a DO UNTIL LCE across public execution bounds.
An in-loop write leaves the current frame's iteration count intact.
ASTATx/y writes execute through types 3a, 5a, 14a, 15a and 17a and through
BIT SET, CLR and TGL. Installed fixtures cover old operands in parallel
compute, the independent SIMD predicates, narrow and wide memory loads, and
the distinction between raw readback and predicate effect across a snapshot.
STKYx/y support the same explicit forms. Their tests cover independent lane
writes, read-only sequencer flags, priority over a parallel compute result,
readback and `BIT TST` immediately after a write, and a refused second read
of a forced long load.
EMUCLK and EMUCLK2 are program-readable sources for type 5a and for stores
in types 3a, 14a and 15a. Fixtures check both halves across rollover, SIMD,
snapshot replay, a post-modifying store after a DAG interlock, and execute
timing inside a short DO. See [emulation clock reads](numeric-reference.md#emulation-clock-reads).
PC, PCSTK, PCSTKP, LADDR and CURLCNTR are read sources in the same classic
forms. Installed fixtures cover the executing address in a delay slot, raw
PC-stack tags, empty-stack values, a CALL and return across a snapshot,
and the loop sequencer's early pop. Stack observers inside a hardware loop
use the per-instruction path. See [sequencer register reads](numeric-reference.md#sequencer-register-reads).
PCSTK accepts type 5a and 17a writes and types 3a, 14a and 15a loads
in the qualified views. Native fixtures check the shared X predicate,
the 26-bit raw value, empty and overflowed pointers, absolute long-word
selection and snapshot replay after replacing the return address in either
CALL delay slot. Writes to sequencer-owned top cells fail explicitly.
See [PC stack top writes](numeric-reference.md#pc-stack-top-writes).
PCSTKP accepts the same register and memory forms. Indexed long-word
loads can update both ports. The core retains the pending five-bit write
across public bounds and snapshots and uses the older return address
for the qualified RTS sequences. Writes while a loop or interrupt owns
stack frames still fail explicitly. The cold PM fetch stall can age the
pending pointer sooner and remains open with instruction-cache timing.
See [PC stack pointer writes](numeric-reference.md#pc-stack-pointer-writes).
CURLCNTR accepts register and immediate writes and qualified types 3a, 14a
and 15a loads. Installed fixtures cover long counted-loop replacement on
both sides of the fetch sample, an inner pop exposing the outer frame,
snapshot replay, the DAG stall at the sample, and PEx selection of the
shared counter. Absolute long-word loads use the upper word and leave
LADDR unchanged. Writes into buffered counted loops and cache-dependent
PM timing at the sample fail explicitly. See
[current loop counter writes](numeric-reference.md#current-loop-counter-writes).
LADDR accepts the same register and memory forms on empty or manually
occupied frames. Installed fixtures check PEx selection, both memory
buses, and paired writes to LADDR and CURLCNTR in indexed wide loads.
Plain register and immediate writes can also move the endpoint of an
outermost counted DO longer than four words while preserving its type and
condition. Installed fixtures cover shorter and longer bodies, both sides
of the fetch sample, a missed endpoint, FADDR and snapshot replay. Active
arithmetic, nested, buffered and memory-write forms remain open. See
[loop address stack writes](numeric-reference.md#loop-address-stack-write-observations).
A backward arithmetic DO sets up a deferred frame outside its end-fetch
window. An untagged immediate write to the owned PCSTK entry changes only
the start address. The fixture checks the original arithmetic loop type,
snapshot continuation, rejection of a tagged rewrite and a precise stop
at unsupported branches. A direct unconditional delayed JUMP can target
the owned start of a deferred two-word arithmetic frame with IDLE in its
first slot. A latched and enabled P1I releases IDLE and retains the second
slot. The fixture checks frozen progress, masked wake failure, the
second-slot IMASK write, redirect and snapshot replay. At the owned loop
start, P1I recognition sees the mask from before the redirect refill
settles the second-slot write. The interrupt pushes its tagged return
above the live loop. The fixture executes RTI and checks that it restores
the loop start, the original PC stack depth and the P1I service state.
A prepared image can resume a deferred two-word type-0 frame at its owned
start. Installation checks the live PC stack, LADDR and condition before
entering the existing short arithmetic sequencer without retiring code.
A replacement image with the same loop declaration can bind at the
header while the frame or its buffered tail is live. The owner may select
a late fetch after a parallel PM store at the endpoint. With this input
the loop samples the flags produced by that packet. The owned fixture
checks the condition mismatch, unchanged architectural state on binding,
late sampling, and retirement of a replacement word during the drain.
General deferred frame shapes and mixed nested reentry remain open.
Classic and full-width VISA Type 5a MODE2 transfers can pair a fixed ALU
operation with a qualified TIMEN write. Installed SIMD cases check each
predicate, the original arithmetic inputs, the two-clock enable latency,
a refused change to another writable MODE2 bit and snapshot replay.
Classic and full-width VISA Type 11a accept sampled FLAG conditions on
immediate RTI with parallel or ELSE compute. P6 fixtures also qualify the
delayed form, including a change to the sampled pin after issue, both
slot effects, source acknowledgement and snapshot replay. IRQ2 immediate
cases check the automatic status save with the default MMASK and with
PEYEN retained. The core refuses a taken RTI (DB) or JUMP (CI) (DB)
from an IRQx or core timer handler that owns an automatic status frame.
ADI documents incorrect status popping for those forms on ADSP-21489
revisions 0.2 and 0.3. The timer fixture checks zero retirement, unchanged
stack and timer state, and snapshot replay at both affected exits.
[ADSP-21489 anomaly 15000002](https://www.analog.com/media/en/dsp-documentation/integrated-circuit-anomalies/ADSP-21483_21486_21487_21488_21489_SHARC-anomaly.pdf#page=3)
Classic Type 5a transfers read FADDR and DADDR into data registers in
linear code and qualified slots of a direct Classic delayed JUMP.
Installed fixtures check the two ordinary stage distances, Fetch1 into
the target in both slots, Decode into the target in the second slot,
SISD and SIMD predicates, false jumps, bounded retirement and snapshot
replay in both numerical modes. A first-slot DADDR read and reads in
unqualified loop or transfer contexts stop at the issuing instruction.
Full-width VISA Type 5a can read FADDR and DADDR through a register move
in a linear full-width VISA variant without PM data accesses. The fetch
stages advance in three-parcel units. The installed fixture checks both
stage addresses, per-lane predicates and exact clock-bound replay in
Strict and FastFP32. See Programming Reference 2.4, Table 4-2.
A declared full-width VISA direct delayed JUMP to full-width VISA code
also admits Fetch1 in both slots and redirected Decode in the second slot.
The installed SIMD cases check both branch outcomes, the two parcel bursts,
lane predicates and absolute clock-bound snapshot replay. A first-slot
DADDR read on a taken path remains guarded. See Tables 4-1 and 4-7.
The second-slot DADDR register read and normal-word DM store also accept
a compact fallthrough packet after a full-width prefix, delayed JUMP and
two full-width slots when the target starts with a full-width packet.
Installed tests distinguish the redirected Decode address from the
sequential one and two-parcel successors and compare both lanes,
the continuations and bounded replay.
The linear full-width VISA cases also admit absolute and postmodified
normal-word DM stores. Installed fixtures check both parcel samples,
predicated SIMD lanes, the shared DAG update, bounded replay and mixed-stream
FADDR refusal. Full-width direct delayed JUMP also admits normal-word DM stores
of FADDR in both slots and redirected DADDR in the second slot. Installed
fixtures check taken and untaken branch timing, the two parcel bursts, SIMD
selection, DAG update and bounded snapshot replay in both numerical modes.
In a qualified linear mixed-width stream, the DADDR operand follows the
parcel lengths of the issuing instruction and its first successor. The
fixture uses 16-bit NOPs and 32-bit immediates between 48-bit DADDR reads,
checks both parcel addresses and replays at an exact clock bound. Both
successor instructions must be declared. Absolute and postmodified normal-word
DM stores use the same Decode address in this stream. Installed fixtures check
both successor widths, lane selection, the shared DAG update, missing successor
refusal and bounded replay in both numerical modes. General instruction
alignment buffer timing remains open. See Table 4-3.
A full-width linear prefix of a mixed VISA stream also admits FADDR register
transfers and normal-word DM stores before a compact instruction reaches
Fetch1. The issuing instruction and four declared successors must be
full-width, and the contiguous prefix must contain no compact predecessor,
including across the 24-bit PC wrap.
Both numeric modes verify the 12-parcel Fetch1 sample and snapshot replay
across the later compact packet. See Tables 4-2 and 4-3.
A contiguous linear VISA stream in one internal SRAM block with one entry
also admits 32-bit and 48-bit FADDR register reads after compact packets.
One variant can contain several disjoint streams and project each entry's
Fetch1 history independently. The qualified streams have no data memory
packets or transfers of control. The installed fixture distinguishes a new
Fetch1 request from its retained address across backpressure, checks SIMD
lanes and exposes the same phase through the stopped FADDR and DADDR
registers. Both entries replay a bounded snapshot. An additional entry within
an existing stream remains ambiguous and is refused. Independently installed
variants also retain their own refill phase when they share a parcel address.
An installed fixture observes different Fetch1 values at the same address
after two entry positions and checks snapshot replay in both variants.
Classic and full-width VISA Type 5a admit the qualified reads alongside a
fixed ALU operation. Installed fixtures compare original register operands,
transfer write priority on an aliased destination, arithmetic flags, SISD
and SIMD, and the redirected stage samples in bounded execution. The linear
mixed-width Decode case also checks its compact successor. A selected
first-slot Decode read on a taken VISA jump stops before its ALU effect.
Classic and full-width linear VISA Type 5a also admit qualified FADDR and
DADDR reads with parallel register-count LSHIFT, ASHIFT, ROT, OR LSHIFT
and OR ASHIFT. The installed tests check directional counts, signed fill,
rotate wrap and transfer
priority on the aliased destination. The OR cases preserve the old
combined destination and derive SZ from the combined result. Both
numerical modes check exact retirement and snapshot replay.
Both instruction sets also pair these register reads with floating FADD and FSUB.
Installed SISD and SIMD cases compare the old input, ALU type and sign
flags, the aliased move result, both predicates and exact saved-state replay
in Strict and FastFP32.
Floating average, absolute sum and absolute difference use the same port
and predicate rules. Installed tests check each arithmetic result and
sign in both lanes, including an aliased move and snapshot replay.
Floating minimum, maximum and clipping retain the same transfer
priority. The installed cases compare both lane results and flags, the
bounded pipeline sample and snapshot replay in both numerical modes.
Classic and full-width VISA Type 5a pair these address reads with floating
PASS, NEG, ABS and COPYSIGN. Installed cases check the old operands, selected lane results,
sign and input-sign flags, address transfer and snapshot replay.
A parallel floating product preserves the earlier ALU flags and sets the
multiplier sign according to the old operand values.
Parallel fixed products to a data register accept all twelve integer,
fractional and rounded fractional sign combinations. The installed cases
check the old operand of the aliased FADDR or DADDR transfer, selected lane
products, multiplier status and sticky overflow, and stepped/grouped replay
in both numerical modes.
Absolute and post-modified Classic DM stores also sample both
registers in 32-bit normal word views. Installed fixtures cover the distinct
stage values, SISD and SIMD lanes, predicates, the exact postmodify and
refusal before a store in an occupied loop or unqualified delayed context.
A declared direct Classic delayed jump to Classic code also admits Fetch1
in both slots and redirected Decode in the second. Installed fixtures
check masks, postmodify, grouped and stepped retirement, replay and
the ordinary sample after an untaken branch. Buffered, remaining
delayed, VISA and PM forms remain open. The simulator probes give
separately qualified expectations for the program-fetch cache conflict.
Classic Type 15a DM stores also accept FADDR and DADDR with 32-bit
immediate offsets and normal-word destinations. The installed fixture
checks negative and positive offsets, unchanged DAG state, both SIMD
lanes, and the exact samples during taken and untaken delayed jumps.
Register-premodified Type 3a DM stores accept the same sources. A negative
DAG modifier selects the effective address without updating either DAG
register. The installed DADDR fixture checks both predicate outcomes for
each SIMD lane and the same samples under grouped and stepped retirement.
Classic and full-width VISA Type 3a normal-word DM stores from either
register also admit a parallel fixed ALU operation. Mixed-width linear
VISA retains the same qualified Decode sample. A two-parcel Type 5b register
move can read DADDR in the qualified linear stream. Its installed fixture
checks both lane conditions, the untouched raw register state, the nominal
Decode sample after a one-parcel successor and exact continuation replay.
Installed premodified and
postmodified ADD cases check Fetch1 and Decode samples, both lane
predicates, old arithmetic operands, status, shared DAG update and bounded
replay in both numerical modes.
The same Type 3a stores admit fixed products whose destination is a data
register. Installed cases exercise Classic, full-width VISA and linear
mixed-width VISA Decode samples. They check the address, old product operands,
raw result, multiplier status, destination lanes, DAG update and bounded replay.
The same Type 3a store forms accept a floating product. The premodified and
postmodified fixtures check distinct lane signs, preservation of ALU state
and the old operands through the memory effect in both numerical modes.
Normal-word Type 3a DM stores also admit LSHIFT, ASHIFT, ROT, OR LSHIFT and
OR ASHIFT by register count. The Classic and VISA fixtures cover both DAG
addressing forms, mixed-width Decode, per-lane selection, signed shifts, the
old OR target and exact clock and snapshot replay in both numerical modes.
A two-parcel Type 3b normal-word DM store also admits DADDR in the qualified
linear stream. Installed cases check separate SIMD lane predicates, both
addressing forms, the Decode sample after the compact successor, and exact
clock and snapshot replay. Pre-indexed and postmodified Type 3b normal-word
DM stores can sample Fetch1 at the head of a single-entry internal VISA
stream. The effective DM address must stay in internal SRAM and issue without
a DAG stall. The independent expected parcel comes from the 5-parcel IAB and
three-parcel fetches described in Programming Reference 2.4, Figure 4-3.
The fixture checks saved predicates, writeback only for the selected
postmodified store, exact external and ambiguous-entry refusal, original
clocks and replay. Other mixed Fetch1, PM and forced-long forms remain open.
Classic Type 15a normal-word PM stores with a signed immediate offset use
the same uncached linear sequencer as the indexed register-offset forms.
Installed fixtures check both pipeline stages, negative and positive offsets,
both lanes, the unchanged index, exact CCLK timing and replay. The source index
and effective address must be within internal SRAM. See Programming Reference
2.4, section 9-56 and the Type 15a fields on page 10-21.
Classic Type 14a absolute normal-word internal PM stores admit FADDR and
DADDR with effective MODE2.CADIS in the linear, hazard-free sequencer.
The missed fetch samples one word earlier and extends the following
execute interval by one CCLK. SISD and SIMD fixtures check both addresses,
EMUCLK, exact replay, empty cache and refusal with cache enabled in both
numerical modes. See the independent cache-conflict observations below.
Classic Type 3a postmodified normal-word PM stores use the same qualified
fetch miss with an internal indexed address and effective CADIS. The
address stage accounts for the miss when both predicates are false.
Installed cases check all SIMD predicate pairs, both sampled addresses,
the shared DAG update, EMUCLK and exact replay. BR8 qualifies the effective
PM address and preserves the raw index update. External effective
addresses refuse before changing architectural state.
Pre-indexed Type 3a stores use the same address-stage conflict with a
signed register displacement and no index writeback. Fixtures check both
sampled addresses, separate SIMD predicates and precise refusal when the
effective address leaves internal PM. See Programming Reference 2.4,
Figure 6-5 and page 4-103.
Classic Type 3a indexed PM stores of FADDR or DADDR pair the same
qualified cache-disabled fetch miss with the fixed single-ALU operations.
The instruction's saved predicate selects the ALU operation and store
together. Installed fixtures cover signed and unsigned comparison, carry
and borrow, average rounding, saturation, absolute value and selection.
They check raw results, ASTAT, sticky overflow, the SRAM word and the
fetch stall for all SIMD lane predicates, and refusal before either
effect when the effective address is external. The indexed forms also pair
with register-count LSHIFT, ASHIFT, ROT and both OR shifts. The installed PM
fixtures check signed counts, wrap and sign fill, the old destination for OR,
and the independent ALU and shifter status across the fetch conflict.
The same indexed forms also admit fixed and floating register products.
The installed cases check integer signedness, fractional rounding,
raw floating results, multiplier status and sticky overflow in SISD
and SIMD, with the same PM sample and external refusal.
Parallel single floating ALU arithmetic and selection use that same fetch
conflict. The installed cases check raw sums, differences, averages, absolute
arithmetic, signed selection and sign transfer. They preserve independent
multiplier and shifter state and check both saved lane predicates, guest
clocks, external-address refusal and replay.
Fixed and floating simultaneous add and subtract also pair with these stores.
The installed cases check signed overflow, the union of both ALU results'
flags, and the sum's use of the old operand when the difference overwrites it.
Rounded signed fractional multiply and floating multiply can pair with
parallel add, subtract, or average under the same qualified fetch conflict.
The fixtures preserve old multiply inputs when the ALU overwrites one of them
and verify both results and the independent multiplier and ALU flags.
Fixed average covers half-way values in rounding and truncation modes.
Floating multiply also pairs with ABS, MAX and MIN. Both lane operands select
independent results. The installed cases preserve the separate absolute input
sign, multiplier sign, PM fetch timing and snapshot replay. See Programming
Reference 2.4, Table 12-12.
Scaled FLOAT and FIX complete the parallel floating multiply and single-ALU
opcode group for these indexed stores. Installed cases check independent
positive and negative scales and both FIX rounding modes, with the same
memory effect, flags, exact clocks and snapshot replay.
Other system-register writes and unresolved event semantics remain open. See
[the simulator probes](numeric-reference.md#control-register-read-operands)
and the observations on [loop preload](numeric-reference.md#loop-preload-writes),
[arithmetic status writes](numeric-reference.md#explicit-arithmetic-status-writes)
and [sticky status writes](numeric-reference.md#explicit-sticky-status-writes).

Classic and VISA Type 3a and compact Type 3b admit unconditional MODE1 loads
from pre-indexed and post-modified DM and PM through the prepared-mode
transition. Classic and full-width VISA Type 3a also admit predicated loads
with supported parallel compute. PEx selects the MODE1 write and its Decode
hold. Either SIMD predicate selects postmodification. Installed DM and PM
fixtures check all four predicate pairs, including a PEy-only update at an
unmapped address. The parallel ADD fixtures check that each compute lane uses
the issuing predicate and register bank while the next instructions receive
the normal MODE1 transition. The fixtures also verify snapshot replay.
Forced-long Type 3a fixtures use an odd normal-word address with alignment
monitoring enabled. They check the explicit word, alignment sticky bit and
IICDI latch on a taken PEx transfer. A PEy-only update skips the access and
its alignment effects. See Programming Reference 2.4, pages 6-8 and 7-25.
Classic and VISA Type 15a and compact Type 15b apply an immediate
offset without writing back the index. VISA fixtures enter from Classic and
check the parcel advance. The installed fixtures check the access space,
old index and modifier, negative immediate offsets and circular writeback
to the old DAG bank. They verify the one-clock deadline, replay, Decode
hold and following data bank in Strict and FastFP32.

Remaining system UREG transfers, DAG addressing variants and silicon
confirmation of contended register writeback are tracked in #26. Remaining
compound control forms and system-register effects are tracked in #27.

## Partial grants with mixed memory

The installed `memory` and `finite_banks` fixtures exercise alternating
storage aliases, a masked owner cell, a refused read and its retry at the
same issue, and both SIMD lanes of an indexed transfer. Parallel tests
reverse the physical banks and share them between PM and DM. A simultaneous
PM read observes the DM store. A fault on either bus leaves the complete
packet unretired. The checks cover an unaligned first page, split pairs,
an unreadable PM bank and the last cell in both numerical modes.
The sparse fixture transfers absolute words and moves an indexed word
through I8. It changes I0, stops for a timed publication before reading
the last unaligned bank, then stops before a callback adjacent to that
bank. A single resumed instruction must read the device exactly once.
A stationary SIMD pair repeats a load across a publication in aligned
and unaligned maps. It checks both lanes, including a split pair in
reversed backing and a fault one word below the first region.

A local data fence can retire in either delay slot and inside a counted
hardware loop. A classic and full-width VISA test schedules a transfer
after each issue, including deadline 3 settled at CCLK 4 by the delayed
jump refill. It checks every intermediate stop and resumption, the slot
and two loop reads, empty loop stacks, final issue clock and an unserved
fence before a FLAGS write. A separate unaligned long load must inhibit
a pending callback both within its unit and across a direct transfer to
an adjacent entry. Both tests exercise Strict and FastFP32.

With local cycle fences enabled, short straight-line runs can bind ordinary
word addresses together on the partial path. Preparation stops the run
before a sequencer boundary or reuse of a modified index. Admission checks
the instruction budget, a conservative cycle bound and all potential memory
cells. Only addresses are bound. Loads and stores execute in guest order.
A miss leaves the first instruction on the ordinary checked path.

Both modes check every word in 16 banks, the final PC and index, the data
register and elapsed clocks. Every prefix before the final jump is compared
with single stepping and a local transfer followed by resume. Separate
fixtures check a stalled first address, a late read-only or refused write,
retry at the same issue clock and masked SIMD stores through paired aliases.

## Finite SRAM grants for short fixed-point MAC loops

The grouped short MAC path proves the sample and coefficient windows against
initialized, contiguous, native normal-word regions. It caps the turn count at
both the input and output bank boundaries. Coefficients and output must use
distinct canonical storage because the grant loads the coefficients once.
Other regions may use callbacks. A requested access that cannot be proved
native resumes exact issue. The finite K1 fixture uses separate physical output
banks, Harvard aliases and an unused IOP aperture. It independently checks
every output sample and guest instruction and clock counts under continuous,
bounded and interrupt schedules in both numerical modes.

## Bounded unconditional branch repetition

Prepared classic and VISA unconditional nondelayed self-branches can account
for complete branch turns within a native grant. The stopped owner can query
the exact period after the first native execution. Active interrupts, timer
events and pending architectural changes constrain the grant. Installed
fixtures compare exact retirement, registers and resumption after split
bounds in Strict and FastFP32 and exercise timer expiry inside a grant.

An image can also opt into a native stop before synchronous owner I/O.
Installed fixtures verify a direct native load followed by a timed write,
repeated refusal to advance the untouched packet, selected SIMD lanes and
parallel PM I/O with a native DM store. A regular grant then observes the
same issue clock and ordered effects in Strict and FastFP32.

Ordinary regions can select `journal_mixed_stores`. A pure RAM packet
uses native stores. If any active lane on either bus uses a callback,
all stores in that packet use the owner's write callback in issue order.
The owner updates aliased storage and journals effects through retirement.
The parallel SIMD fixture checks direct PM readback after DM stores, an
owner fence, missing write callback and rejection of the last PM lane.

The owner-local callback fixtures check private RAM access, declared and
timed control stops, and the issue clock after a grouped absolute or indirect
JUMP. A DAG dependency adds two CCLKs to a grouped prefix before JUMP.
A bounded fixed-point JUMP checks the final issue before its refill.
An IRQ2 fixture holds RTI with the in-service frame intact and replays the
return across a snapshot under ordinary dispatch.

The arithmetic policy fixture compares all 17 CCLK deadlines of a sequence
of BIT SET and BIT CLR writes against stepped execution after restore. It
checks the Decode holds, pipeline state and final issue stamp in Classic
and full-width VISA, in both numerical modes. Opposite overflows saturate,
wrap and then leave the disabled lane untouched. The same image checks the
older callback policy, a declared stop, an unserved fence before MODE1 and
a local publication in the tail. Mixed masks, interrupt enables, TRUNC
and FLAG controls keep their stops.

The mixed Classic/VISA fixture replays the saved VISA continuation with
16-, 32- and 48-bit instructions in the same grant and compares the two
owner cuts with the scalar clock and register sequence. It also verifies
addressed refusal of interior parcels and a truncated full-width JUMP.

## S2 independent expectations (complete milestone, numerical gaps retained)

`test/support/reference.py` supplies a separate exact integer/rational numeric
model. `generate_expectations.py` checks 318 numeric/conversion/accumulator/shifter
anchors, 48,768 normal-range rounding positions and 27,648 limb-based multiplier
cases and can emit deterministic machine-readable expectations without loading
production code. Fixed ALU records include complete
modeled scalar flags and sticky effects, including fixed 80-bit arithmetic,
saturation, rounding and accumulator transfers. FIX/TRUNC records cover
integer, saturated and invalid results with flags, including post-round range
checks and pre-round AUS. 12,800 signed-quotient comparisons cross-check both
conversion instructions. Floating value-only records remain
separate from new qualified complete ALU, compare, MANT/LOGB and multiply effects.
The latter pass 35,088 independent full-result checks.
Another 135,002 shifter, 15,449 bit FIFO and 65,536 short-float unpack cases use
independent bit routing, bit lists and rational value checks. Scalar shifter
expectations preserve unrelated flags and sticky bits. FIFO records refuse
undefined data/pointer results rather than supplying a guessed complete state.
Another 13,072 multifunction cases check dual-ALU flag unions, disjoint ALU/
multiplier flags, old operands and accumulator effects. Authored paired-lane
records include different old status/sticky bits and independent exceptions.
The installed fixed multifunction fixture uses an independently generated subset
of these numerical expectations. The remaining records do not qualify native
execution.
Another 134,092 FPACK field checks and 896 complete seed-special-case checks
cover exact and inexact short values, exponent clipping, signed zeros, infinities
and invalid seed inputs. The installed fixture adds full FPACK storage and status
checks and compares native seeds with independently observed words at every ROM index.
Another 928 numeric/status predicate and lane-aggregation checks use independent
truth tables. Conditional numerical records preserve inactive raw destinations,
old flags and SISD PEy state. These are not sequencer, DAG, memory-transfer or
pipeline execution checks.

Another 10,112 bank/writeback checks cover the documented producer priorities,
both PE files, all logical data registers and primary/alternate bank combinations;
256 winning-priority ties require explicit refusal. Complete raw-bank records
preserve old operands and compose overwritten ALU data with its independently
computed flags. This is numerical expectation generation; it does not qualify
parallel memory order, conditional transfers or native writeback execution.

Another 16,384 raw40 swap checks cover every Rx/Sy pair, all bank selections,
SISD/SIMD and all independent predicate pairs. Full raw cells, including distinct
extension bytes, come from old sources. In SISD PEx admits both halves; in SIMD
each half has its own predicate. Authored ADD/swap expectations preserve old AZ
selection and new ALU flags even when a swap replaces the ALU data result.
This is expectation generation, not installed-image swap coverage.

The S2 generation criterion is met. Remaining shifter and FIFO cases,
full conditional execution/bank composition
and parallel memory ordering expectations are still required. See
[numeric-reference.md](numeric-reference.md) for the exact scope, source sections
and gaps. Oracle validation is not installed-image ISA execution coverage. No
complete numerical or profile acceptance follows from these oracle checks.
