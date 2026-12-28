# Prepared memory access

The core executes classic absolute type 14, pre-indexed type 15 and parallel
post-indexed type 1a data-register transfers, and type 16 immediate stores.
Types 14 and 15 include the data-register long-word override. These forms use
the declared storage views and checked runtime I/O. The reference is Programming
Reference 2.4, sections 2-6–2-13, 4-110, 6-10–6-31, 7-36–7-40, 9-7–9-9,
9-53–9-61 and 10-5/20–22, pinned in `reference-manifest.json`.

## Layout and storage

A region in the instruction's program or data address space selects the view and
permissions. Instruction-fetch views, packed 48-bit data views and ordinary data
views are each disjoint within their own group and address space. For example,
one address can select three views for a classic instruction fetch, a combined
PX move and a normal 32-bit data move. Zero-length regions contribute no
addresses. A region must fit the 32-bit address space.

Values are serialized little-endian. Short, normal, long and extended words
occupy 2, 4, 8 and 5 bytes respectively. Packed 48-bit data and classic
instruction words occupy 6 bytes. The address selects
`byte_offset + (address - first) * byte_stride` in the lent storage id. An
initialized data region needs a stride at least as large as its word width and
storage for its entire declared range. Padding and unaligned byte offsets are
supported.
Installation validates geometry and binds actual host pointers. Borrowed nonempty
byte ranges must not overlap under different storage ids: physical storage has
one canonical id, and logical aliases use that id in their layouts. For example,
an extended-word alias can select the five significant bytes of a six-byte word
by using a one-byte offset and six-byte stride. No host address or memory contents
enter LLVM artifacts. Loading an artifact does not lower code.

A normal-word load fills register bits 39:8 and clears the extension byte. A
short-word load fills bits 23:8 and extends through bit 39 according to MODE1.SSE.
Their stores use the corresponding bits. A long word transfers the low 32 bits
through the explicit register and the upper 32 bits through its same-PE neighbor
(`register ^ 1`). An extended word transfers all 40 raw bits. Transfers preserve
flags and use the same raw format in Strict and FastFP32.

The `(LW)` qualifier on a normal-word address uses the original address and
the following word. The explicit register supplies the first word and its
same-PE neighbor supplies the second, including in SIMD. An indexed broadcast
read copies both results into the other PE. The qualifier leaves the short,
long and extended addressing rules unchanged, as specified by Programming
Reference 2.4, section 6-8. The core resolves both normal-word layouts before
access and uses their declared strides and callbacks in address order. A
completed odd-address normal-word pair sets STKYx.U64MA and IRPTL.IICDI when
MODE2.U64MAE is set. See `numeric-reference.md` for the unaligned placement
and short-word differences observed in CCES.

## Partial grants across banks

With ordinary regions and Exact memory, a partial grant can still resolve
the whole packet before its first effect. For layouts of at least ten
regions the lowerer shares the indirect region walk within a unit. It
returns a binding, view and failure reason. The caller retains the current
PC, clock, fault context and callback order. Absolute normal words with
unconditional admission reuse the prepared binding in the exact tail.
An indexed transfer with an invariant address can reuse the grant's
binding check. The proof never retains a loaded value across an issue
or an owner publication. PX keeps its inline checks.

Indexed transfers to and from data and DAG registers use one table per
bus and direction. Only contiguous 32-bit words with the requested
permission qualify. Owner stores and writes that may alias prepared
instructions take the checked path. Dense maps use up to 256 pages
containing the installation slot and guest origin. Here both cells of
an implicit pair must fit one page.

For a sparse map with 16-bit lengths and slot numbers, 64 buckets can
instead name candidate banks. Each bucket holds a 32-bit origin, a
16-bit length and a 16-bit slot. An empty bucket has length zero. The
unsigned offset of the last potential lane must be below the bank length.
The offset is widened before adding a lane. This also rejects a pair
starting one word below the bank. Collisions affect the hit rate only.
A previously proved pair can use two separately bound words.

Both buses must qualify before the first effect of a parallel packet.
On a miss the original resolver sees the whole packet, including the lane
masks. Both routes use the same transfer, compute, DAG and writeback code.
A load to a DAG register ends any earlier straight-line group to prevent
reusing an index or modifier that the load may change. No operand value
or host pointer enters the table.

## Address and lane behavior

Type 15 takes its address from I plus the instruction's 32-bit displacement.
It leaves I unchanged. Circular and bit-reverse post-modification do not apply
to this pre-indexed operation. Programs must obey the manual's restriction
that pre-indexing does not change the address space.

Type 14 takes the full unsigned address from the instruction. It leaves the
DAGs unchanged and ignores their broadcast and bit-reverse settings. An
explicit S register selects PEy first, with the complementary register used
for a paired access.

Classic type 3a selects a DAG modifier register, type 4a carries a signed
six-bit modifier, and type 6 pairs an immediate shifter operation with a DAG
register post-modification. Types 3a and 4a can pre-index without changing I,
or access the old I and post-modify it once. Circular and bit-reverse settings
apply to the post-modified form. The type-3a data-register forms can also
select S registers and the long-word override.

In conditional single-bus packets, SIMD predicates gate the explicit and
complementary transfers independently. With explicit S, the PEx predicate
still controls the explicit memory transfer. SISD broadcast copies an admitted
read to both data files. An inactive transfer performs no permission check,
callback or store check. The explicit address's declared view determines the
stride even when only the complementary transfer is active. If that view is
absent, the checked path can infer it from a unique normal word at offset one
or short word at offset two. Two matching views are ambiguous and cause an
explicit memory refusal. A fault-free post-modifying packet updates the shared
index once if either predicate is true, including an implicit-only wide read
whose explicit register pair is masked. Either selected lane admits a long-word
store from the explicit register pair. Compute and stores use the old operands,
and an admitted load takes precedence over an aliased compute result.

Classic types 3a, 14a and 15a also transfer I, M, L or B. Indexed transfers
must use a register from the other DAG. The register operand and address use
their independently selected physical banks. A load into a DAG register
uses the explicit address when either PE is selected. SIMD normal- and
short-word stores use the same DAG register for each selected word.
Short loads apply SSE. Extended transfers use bits 39:8 for the 32-bit
register and store with a zero extension byte. A long access transfers the
named register and its even/odd neighbor within the same register class,
with the named register supplying or receiving the low word. A forced
long access uses successive normal-word addresses, including when the
address is odd. Register writeback waits for both reads to succeed.

USTAT1/2, USTAT3/4 and PX1/PX2 each form a complementary pair. In scalar
memory views the explicit and implicit transfers use separate lane predicates.
An indexed long-word load or store uses the named register for the low word
and its peer for the high word. Broadcast copies the pair in complementary
order when the implicit read is selected. Absolute long-word loads into one
USTAT or PX half select the high word, following the simulator observations.
Absolute stores use the named register and its peer as specified for USTAT
in the programming reference. The simulator duplicates the named word in
this form, so silicon confirmation remains open for both register classes.

Types 3a, 14a and 15a also store the current loop preload, mode, flag and
interrupt registers listed in [ISA coverage](isa-coverage.md). ASTATx/y and
STKYx/y supply the named register to the explicit transfer and its counterpart
to the implicit transfer. An unconditional extended store uses the named
word in bits 39:8. The named register supplies the low word in a long store,
including forced normal-word pairs. ASTAT and STKY supply their counterpart
as the high word, and an unpaired register supplies the same word twice.
Parallel compute leaves the old status available to the store.

Loads into LCNTR in types 3a, 14a and 15a use one register destination.
The explicit predicate enables the read and writeback. An implicit-only
post-modifying packet still advances the shared index. Short loads use SSE
and extended loads discard the extension byte. A long load selects the upper
word for absolute addressing and the lower word for indexed addressing. Both
normal-word reads of a forced long pair must succeed before the register,
parallel compute or index changes.

Loads into ASTATx/y and STKYx/y use separate explicit and complementary predicates in
normal and short views. Indexed long loads deliver the low word to the named
register and the high word to its peer when the explicit lane is selected.
Absolute long loads use the high word and write only the named register.
A forced long load in a normal view follows the same writeback rules after
both reads. ASTAT readback and the conditional pipeline observe the result
at different points. STKY readback reflects the completed load immediately
and preserves the sequencer-managed stack flags in STKYx.

Combined PX can transfer all 64 bits through a long-word view or a forced
long-word access to two successive normal words. Long-word broadcast selects
the reversed halves if its implicit transfer is selected. For an unqualified
move at a normal-word address, declare a `MemoryView::packed_48` layout for
the three-column access, alongside any ordinary layout at the same addresses.
The packed access takes PX bits 63:16 as a six-byte payload and clears the
low 16 bits on a load. At a short-word address, three consecutive 16-bit
cells hold the same payload, with the lowest address supplying bits 31:16.
The `(LW)` override applies to normal-word layouts. Masked reads have no
memory effects. A 48-bit load needs PEx or an enabled broadcast selected
by PEy. Either selected lane permits a store of the complete payload. A
post-modifying transfer updates the shared index once if either lane is selected.
Checked short-word callbacks run in address order and report the faulting
cell. A refused callback keeps the instruction from retiring. Successful
earlier stores remain visible, and the register, compute and index effects
wait for the whole transfer. Code coherence checks use the selected physical
view, including for a packed layout that aliases executable storage.

Type 1a transfers address DM using DAG1 and PM using DAG2. Both addresses use
their old I. The packet updates each I once using the selected signed M from the
same DAG. CBUFEN enables circular limits and the documented I7/I15 overflow
effects. BR0 and BR8 reverse the I0/I8 bus address before the paired lane offset.
The post-modifier still updates the original unreversed I.

Type 16 uses the same post-modification for its selected bus. Paired stores
use the same immediate in both lanes. The extended view receives the 32-bit
immediate in bits 39:8 with a zero extension, and the long view receives the
32-bit value in both halves. The shared index update follows the transfer. If
an implicit callback refuses a store, a completed explicit write remains
visible and the index retains its original value.

The I register comes from the selected physical DAG bank: I0–3, I4–7, I8–11 and
I12–15 have independent bank selections. Data-file bank selection remains separate.
An explicit S register can transfer in SISD. SIMD transfers the explicit register
and its complement at offsets 0 and 1 for normal words and 0 and 2 for short words,
including odd explicit addresses. Both addresses must resolve to the same view.
An extended or long word uses the explicit PE. Read broadcast through I1 or I9
loads both PEs from one word independently of PEYEN, including both neighboring
registers for a long word. Broadcast does not duplicate stores.

Type 1a stores and compute read the original register values. Same-packet
loads write back over compute results, with DM taking precedence over PM for
each targeted lane. The DM bus completes first when the accesses contend for
the same storage. Exact mode checks both buses and every selected lane before
an access, compute writeback or index update can take effect. Direct protection
can fault after an earlier bus or lane has written memory. When overlapping
Direct reservations admit more than one possible logical word address for the
same host fault, diagnostics include each matching view.

For an index unchanged within a unit, LLVM computes the normal-word host
addresses and combines layout, permission
and code-alias proofs before entering the admitted unit or loop. Its loads and
stores use those proven pointers without access checks. If any proof fails, the
same raw transfer lowering runs in the cold exact tail with precise access
failures. An invalid access on an unexecuted branch does not fault early.
Values stay in SSA across known control flow; memory accesses do not split
ordinary blocks for budget accounting. A consumer can lend a complete
normal-word space: `first = 0`, `count = 2^32`, stride four and a 16 GiB virtual
reservation. Its address proof is constant true, so the generated access needs
only base plus the word address scaled by four. The host-fault fixture lends
such a lazily committed reservation and checks SISD/SIMD wrapping from the last
word to word zero in both numerical modes.

`CompileOptions::memory_mode` defaults to `MemoryMode::exact`. An explicitly
prepared `direct` image uses host protection for initialized complete normal-word
spaces. Those accesses have no range, permission or code-alias admission checks;
the consumer protects absent, read-only and executable backing pages. Other
layouts retain checked lowering. Memory mode is part of the artifact identity,
independent of the Strict/FastFP32 numerical selection.

`Memory::complete(regions, views)` copies the region and view descriptors and
borrows their storage. `Memory::Views::read` and `write` are indexed by
`MemorySpace` (program zero, data one). Each nonempty pair supplies page-aligned
16 GiB normal-word reservations. Either both directions are present or neither
is; empty pairs retain ordinary region bindings. Packed initialized normal-word
layouts bind through those reservations at their logical word addresses. Padded
layouts continue to use canonical region storage. Region declarations still
supply permissions, storage identity and code-alias information, and their
canonical storage must cover the declared range.

A `Memory::View` has a `data` span and an optional `mirrored_tail`: exactly one
host page immediately after the reservation. The consumer maps the same backing
in both directions and aliases the first page at the tail. Read-only pages may
be absent from the write view. Construction rejects malformed geometry with
`std::invalid_argument`; installation rechecks it and reports `PreparationError`.
Backing identity and tail aliasing are consumer declarations and are not probed.
The implemented paired normal-word transfers explicitly wrap their second word;
formats that require a contiguous access across the tail remain unimplemented.

The default layout uses volatile LLVM word accesses in both memory modes because
distinct virtual views can alias physical storage without LLVM knowing it. An
ordinary-region variant declares canonical storage with
`VariantLayout::ordinary_regions`. The declaration is part of the prepared
identity and installation rejects complete-view bindings for that variant.
Ordinary-region variants without host protection use ordinary LLVM accesses.
Variants with Direct host protection retain volatile accesses so host faults
stay observable, including where regions share the protected backing.
Each volatile access must occur
at its original width and in guest order, including a load whose result is dead
or a store overwritten later. This preserves the first protected access as the
faulting instruction. SIMD uses separate explicit and implicit word accesses;
an implicit access can fault after the explicit store has changed memory.

The consumer installs the process-wide handler for SIGSEGV/SIGBUS. It extracts
the native PC, fault address and read/write direction, restores the interrupted
signal mask and calls `Core::host_fault(address, writing, native_pc)`. If that
returns false, it restores the handler mask before chaining its previous handler.
The core claims only faults in its active generated text and a complete view
lent to that owner. A fixed record and a small POSIX C23 landing frame leave C++
execution scopes intact. The processor implementation remains C++23. A successful entry performs no signal-mask syscall;
attribution and diagnostic formatting happen after the escape.

A claimed fault permanently terminates the instance. Only fault diagnostics are
defined; register backing can be partially materialized and is not an
architectural snapshot. Progress reports completed owner returns, excluding any
prefix inside the interrupted native call. Further runs return the latched fault;
mutation, saving and restoring that instance are rejected. Use Exact for precise
resumable faults.

The Linux x86-64 and macOS ARM64 fixtures exercise actual protected-page
and truncated-file faults, mask restoration, handler chaining, nested owners
and independent owner threads. The macOS test uses the PC and the data abort
syndrome's write bit from the interrupted thread context. Both protected
and past-end mappings deliver SIGBUS in the tested Darwin environment.
The consumer owns the signal handlers on both hosts. Protected-page
peripheral emulation remains open. A declared callback region
uses the checked path in either prepared memory mode.

Classic type 19 immediate MODIFY/BITREV updates I in SSA, selecting source and
destination DAG banks independently. Its circular adjustment uses the source B/L,
independently of CBUFEN when L is nonzero; BITREV reverses the adjusted 32-bit
value. The source remains unchanged for a distinct destination. No register-file
lane or floating value is involved. Source I7/I15 wrap events update STKYx and
IRPTL; enhanced overflow routing and immediate-consumer timing retain the
qualification gaps described in `isa-coverage.md`.

For a changing index, a complete normal-word space needs only a fresh address
calculation at each access; no range comparison is emitted. Sparse layouts with
changing indices currently use the cold exact path until their affine proof is
implemented. Both forms use the same raw transfer and DAG instruction lowering.
They never reuse a host pointer computed from an obsolete I value.

## Boundaries and current gaps

In Exact and checked fallback, denied reads/writes report `access_fault`.
Unprepared addresses, missing callback bindings, unsupported views and
unqualified code-alias stores report `unsupported_feature`. Diagnostics
retain image identity, guest PC, instruction
and data-space/address context. The failed instruction does not retire; completed
instructions and their effects remain. Both SIMD destinations are validated
before a store changes memory, so a missing implicit binding produces no partial
store. These are preparation/access boundaries, not a complete model of hardware
memory exceptions.

Declared byte aliases share the same physical storage. A checked store whose
range may overlap prepared code compares the outgoing bytes with the declared
instruction bytes before transfer. It can write non-code bytes and repeat
the existing instruction bytes without invalidation. This comparison requires
initialized instruction layouts and known physical backing. Callback paths with
an opaque code alias are refused. A store that would change code is refused when
the source declares no transition.

An uninitialized data region calls the corresponding `Io` function on the owner
thread with the declared bus, view and resolved word address. A payload uses
the low bits of the `uint64_t` for its view. The core checks permissions and
callback availability for all selected lanes before executing the first
transfer. DM completes before PM, and
each explicit lane completes before its implicit lane. A false result faults
at that transfer. Earlier effects remain visible, and the faulting instruction
has no register writeback, index update or retirement. Callback code may call
`request_yield()` to return at the next complete instruction boundary, including
the resolved destination after a delay slot. Execution re-entry is rejected.

`NativeImage::absolute_data_accesses()` lists the variant, guest PC, word
address and direction of prepared absolute DM operands. The consumer can
match these against its device map before scheduling a transfer. Indexed, PM
and forced long-word operands are outside this list.
`Core::absolute_data_accesses(code)` supplies the same structural operands
before lowering, so a consumer can declare timed instruction boundaries in
its code variants. Structural decode errors use the normal preparation
diagnostics. Lowering validates the selected execution options separately.

`CompileOptions::callbacks` can bind `read` and `write` to definitions
provided by the consumer's LLVM link. The semantic artifact declares each used
symbol with this C calling convention:

```llvm
declare i32 @consumer_io(ptr %owner, i8 zeroext %space, i8 zeroext %view,
                        i32 %address, ptr %word) nounwind
```

The owner comes from `Memory::io.owner` at installation. A nonzero return
accepts the transfer. On read, the callback writes the unsigned payload to the
64-bit `word` cell. On write, that cell contains the guest payload. The cell
is borrowed for the duration of the call. Any role without a linked binding
uses its `Memory::io` function pointer. Instruction validation continues to
read the owner-provided storage or instruction-read callback during installation.
For an image that uses a named symbol, the consumer links the result of `lower`
or `load` and supplies the resolved native image to `bind`. Standalone
compilation reports the unresolved role.

`set_memory` revokes bindings. A subsequent install binds the new lent storage.
Replacing a loan with the same host address and a new generation also revokes
the old binding. Installation validates the declared words against the current
storage before it accepts execution.
Snapshots restore processor state and continuation, including I registers, and
leave consumer memory alone. No obsolete host pointer is restored with a snapshot.

## Prepared code handoff

`CodeTransition` names a source variant, the destination PC and the allowed
destination variants of the same image. The PC must be a declared entry in each
destination. An ordinary branch, return or sequential flow to a declared PC
outside the active variant retires its completed prefix and reports
`ExecutionState::code_transfer`. A delayed branch completes its slots and
redirection before the handoff. Resident code continues in the active variant.
For a handoff inside an active delay, the destination must declare the same
branch at its origin. The target entry includes the remaining slot and uses the
latched redirect. An active hardware loop requires matching prepared loop
shapes, continuation layouts and relevant jump targets. Preparation records
those compatible destinations in the artifact and includes the associated
loop bodies at the target entry. If no declared destination can preserve the
active sequencer context, the core reports a fault at the handoff boundary.

A checked store that changes prepared bytes revokes the active binding and
stops at the complete instruction boundary, even when the successor was
resident. The resolved PC must have a transition declaration. If it does not,
the core reports a fault with the retired store and its bytes intact. A later
I/O rejection in the same packet keeps earlier stores visible, revokes the
binding and reports the I/O fault at the unretired instruction. A Direct
protected access continues to rely on the consumer's page permissions.

The consumer selects an allowed target with `install`. A failed installation
leaves the pending transfer and processor progress intact. A run with a positive
budget consumes the transfer once a matching binding is installed. Snapshots
preserve the pending target set and image identity. The consumer manages loans
and installs the destination separately when replaying on another Core.

The installed-image ISA fixtures compare full registers and padded RAM under both
numerical identities, all sixteen index registers, both DAG banks, all data-bank
selections, SISD/SIMD, broadcast and every instruction/cycle prefix. Core fixtures
cover complete fault prefixes, rebinding, code aliases, invalid layouts/storage
and missing implicit SIMD storage. Both hosts also test distinct
read and write aliases, store/load visibility,
PM/DM selection, wrapping, optional tails, geometry validation, rebinding and
snapshot replay. They check actual protected-write faults in Direct and precise
checked denials in Exact under both numerical identities.
Cached consumer-bound IR and the installed
two-header SDK also execute memory accesses. K4/K5 check both numerical and memory
modes. Published hardware measurements are in the
[benchmark results](../test/bench/README.md).
