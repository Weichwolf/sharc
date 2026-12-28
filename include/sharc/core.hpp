// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <sharc/memory.hpp>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace sharc {
enum class ExecutionMode : std::uint8_t { strict, fast_fp32 };
enum class InstructionSet : std::uint8_t { isa, visa };
enum class ExecutionState : std::uint8_t {
  stopped,
  running,
  sleeping,
  yielded,
  faulted,
  code_transfer
};
enum class FaultReason : std::uint8_t {
  invalid_image,
  truncated_instruction,
  invalid_encoding,
  undeclared_entry,
  unsupported_instruction,
  unprepared,
  unsupported_feature,
  access_fault
};

// Raw little-significance limbs, not host floating-point values.
struct Accumulator {
  std::uint32_t low{}, middle{};
  std::uint16_t high{};
  bool operator==(const Accumulator &) const = default;
};

struct ProcessingElement {
  // [physical bank: primary, alternate][register], low 40 bits significant.
  std::array<std::array<std::uint64_t, 16>, 2> data{};
  std::array<Accumulator, 2> multiplier{}; // Foreground, background.
  std::uint64_t bit_fifo{};
  std::uint8_t bit_fifo_write_pointer{};
  std::uint32_t astat{}, stky{};
  bool operator==(const ProcessingElement &) const = default;
};

struct AddressGenerator {
  std::uint32_t index{}, modifier{}, length{}, base{};
  bool operator==(const AddressGenerator &) const = default;
};

struct StatusFrame {
  std::uint32_t mode1{}, astat_x{}, astat_y{};
  bool operator==(const StatusFrame &) const = default;
};

struct Registers {
  static constexpr std::size_t pc_stack_capacity = 30;
  static constexpr std::size_t status_stack_capacity = 15;
  std::array<ProcessingElement, 2> pe{};                 // PEx, PEy.
  std::array<std::array<AddressGenerator, 16>, 2> dag{}; // Primary, alternate.
  std::uint32_t pc{}, faddr{}, daddr{};
  std::array<std::uint32_t, pc_stack_capacity> pc_stack{}; // Includes the two PCSTK tag bits.
  std::uint8_t pc_stack_pointer{};
  std::array<std::uint32_t, 6> loop_address_stack{}, loop_counter_stack{};
  std::uint8_t loop_address_depth{}, loop_counter_depth{};
  std::array<StatusFrame, status_stack_capacity> status_stack{};
  std::uint8_t status_depth{};
  std::uint32_t lcntr{};
  std::uint64_t px{}; // PX1 = low 32 bits; PX2 = high 32 bits.
  std::uint32_t mode1{}, mode2{}, mmask{};
  std::uint32_t flags{};        // Directions in odd bits, external pin samples in even bits.
  std::uint32_t flag_latches{}; // Output latches in the even FLAGS bit positions.
  std::uint32_t irptl{}, imask{}, imaskp{}, lirptl{};
  std::array<std::uint32_t, 4> ustat{};
  std::uint32_t tperiod{}, tcount{};
  std::uint64_t emuclk{}; // EMUCLK = low 32 bits; EMUCLK2 = high 32 bits.
  bool operator==(const Registers &) const = default;
};

struct Progress {
  std::uint64_t instructions{}, base_cycles{};
  bool operator==(const Progress &) const = default;
};

struct IoInstruction {
  std::uint64_t base_cycle{}; // Absolute CCLK count before the instruction retires.
  std::uint32_t pc{}, variant{};
  bool operator==(const IoInstruction &) const = default;
};

struct InstructionCacheState {
  bool known_empty{};
  bool invalidation_pending{};
  bool operator==(const InstructionCacheState &) const = default;
};

struct Fault {
  FaultReason reason{FaultReason::unprepared};
  std::string identity;
  std::uint32_t variant{}, address{};
  std::uint64_t instruction{}; // MSB-aligned in a 48-bit word.
  std::uint8_t instruction_bits{};
  std::string detail;
  bool operator==(const Fault &) const = default;
};

class PreparationError : public std::runtime_error {
public:
  explicit PreparationError(Fault fault);
  [[nodiscard]] const Fault &fault() const noexcept;

private:
  Fault fault_;
};

struct State {
  Registers registers;
  Progress progress;
  ExecutionState execution{ExecutionState::stopped};
  InstructionSet instruction_set{InstructionSet::isa};
  bool has_fault{};
  Fault fault;
  bool operator==(const State &) const = default;
};

enum class OwnerIoPolicy : std::uint8_t { fence_callbacks, local_callbacks, local_arithmetic };

struct LocalCycleFence {
  void *context{};
  // Receives the scheduled fence and the settled CCLK after any retiring refill.
  // Return the next absolute fence or zero to return to the owner at this one.
  std::uint64_t (*advance)(void *, std::uint64_t, std::uint64_t) noexcept {};
  std::uint64_t first{};
};

struct RunResult {
  Progress progress;
  ExecutionState execution{ExecutionState::stopped};
  bool has_fault{};
  Fault fault;
  bool before_owner_io{};
  // Local-callback grant clock at the start of the last retired instruction,
  // relative to the beginning of the grant. An aggregate with an unknown
  // final instruction clock carries no stamp.
  std::optional<std::uint64_t> last_instruction_start = std::nullopt;
};

struct CodeSpan {
  std::uint32_t address{};
  InstructionSet instruction_set{InstructionSet::isa};
  // Numerical 16-bit parcels in fetch order, most significant parcel first.
  // An ISA word is three parcels at one PC; VISA PCs count individual parcels.
  std::vector<std::uint16_t> parcels;
};

struct VariantLayout {
  std::vector<RegionLayout> regions;
  // Bind this variant through canonical regions without complete views.
  bool ordinary_regions{};
  // On ordinary regions, route every store in a packet with an active
  // callback through the owner. Its write callback journals the packet
  // and updates shared backing in issue order. Pure RAM stays native.
  bool journal_mixed_stores{};
};

struct InterruptRequest {
  // Priority slot in the IVT (0 through 41); the consumer supplies the vector PC.
  std::uint8_t source{};
  std::uint32_t vector{};
};

struct DeferredArithmeticLoop {
  std::uint32_t start{};
  std::uint8_t condition{};
  // The owner completes a conflicting end fetch after the parallel PM store.
  bool program_store_before_fetch{};
  bool operator==(const DeferredArithmeticLoop &) const = default;
};

struct CodeVariant {
  std::uint32_t id{};
  std::vector<CodeSpan> spans;
  std::vector<std::uint32_t> entries;
  std::vector<InterruptRequest> interrupt_vectors;
  VariantLayout layout;
  // A two-word type-0 loop already established by guest code.
  std::optional<DeferredArithmeticLoop> deferred_loop = std::nullopt;
  // Fenced execution returns at these addresses. A boundary outside the
  // executable spans gives the owner a chance to install the next image.
  std::vector<std::uint32_t> owner_boundaries;
};

struct CodeTransition {
  // The destination PC must be an entry in each listed target variant.
  std::uint32_t from_variant{}, address{};
  std::vector<std::uint32_t> to_variants;
};

struct CodeImage {
  std::vector<CodeVariant> variants;
  std::vector<CodeTransition> transitions;
};

struct CallbackBinding {
  // The read and write roles name consumer-linked functions using the runtime I/O ABI.
  std::string role, symbol;
};

struct CompileOptions {
  enum class MemoryMode : std::uint8_t { exact, direct };
  ExecutionMode mode{ExecutionMode::strict};
  MemoryMode memory_mode{MemoryMode::exact};
  std::vector<CallbackBinding> callbacks;
  // When supplied, compile only the relevant MODE1 bits of these contexts.
  // A single context is included alongside the list. Execution checks the
  // relevant bits at each native entry or resume.
  std::optional<std::uint32_t> mode1_context = std::nullopt;
  std::optional<std::vector<std::uint32_t>> mode1_contexts = std::nullopt;
  // Prepare for grants that may pause before an owner data access.
  bool owner_io_boundaries{};
  // Prepare native continuations across synchronous owner-local data fences.
  bool local_cycle_fences{};
};

struct NativeSymbol {
  std::string name;
  std::uintptr_t address{};
};

struct NativeSymbols {
  struct TextRange {
    std::uintptr_t address{};
    std::uint64_t size{};
  };

  struct Site {
    std::uintptr_t address{};
    std::uint64_t size{}, variant{};
    std::uint32_t guest_pc{};
  };

  struct FaultMap {
    std::span<const TextRange> text_ranges;
    std::span<const Site> sites;
  };

  std::vector<NativeSymbol> entries;
  std::shared_ptr<void> lifetime;
  // Linked executable sections and guest debug-line intervals; copied by bind.
  FaultMap fault_map{};
};

// The builder receives one native unit at a time. Each bitcode span is valid
// through its emit call. The final binding resolves all units and their links.
struct NativeBuilder {
  void *owner{};
  void (*emit)(void *owner, std::string_view name, std::span<const std::byte> bitcode){};
  NativeSymbols (*finish)(void *owner, std::span<const std::string> exports){};
  // True means the consumer supplied this unit and emit will be skipped.
  bool (*reuse)(void *owner, std::string_view name){};
};

struct PreparationReport {
  std::string identity;
  double seconds{};
  std::size_t native_bytes{};
};

struct AbsoluteDataAccess {
  std::uint32_t variant{}, pc{}, address{};
  bool write{};
  bool operator==(const AbsoluteDataAccess &) const = default;
};

class SemanticImage {
public:
  SemanticImage() = default;
  [[nodiscard]] std::span<const std::byte> bitcode() const noexcept;
  [[nodiscard]] std::span<const std::string> exports() const noexcept;
  [[nodiscard]] std::string_view identity() const noexcept;
  [[nodiscard]] std::vector<std::byte> artifact() const;

private:
  struct Impl;
  std::shared_ptr<const Impl> impl_;
  friend class Core;
};

class NativeImage {
public:
  NativeImage() = default;
  [[nodiscard]] PreparationReport report() const;
  // Static absolute DM word operands. The owner decides which addresses are devices.
  // Indexed, PM and forced long-word forms are outside this list.
  [[nodiscard]] std::span<const AbsoluteDataAccess> absolute_data_accesses() const noexcept;

private:
  struct Impl;
  std::shared_ptr<const Impl> impl_;
  friend class Core;
};

class Snapshot {
public:
  Snapshot() = default;

private:
  struct Impl;
  std::shared_ptr<const Impl> impl_;
  friend class Core;
};

// One owner thread. The numerical mode is fixed for the entire lifetime.
class Core {
public:
  explicit Core(Memory memory = {}, ExecutionMode mode = ExecutionMode::strict);
  ~Core();
  Core(const Core &other) = delete;
  Core &operator=(const Core &other) = delete;

  [[nodiscard]] static std::string_view compiler_identity() noexcept;
  // Inspect the same structural operand metadata that a bound image reports.
  // The owner can declare timed sites before generating a native image.
  [[nodiscard]] static std::vector<AbsoluteDataAccess>
  absolute_data_accesses(const CodeImage &image);
  [[nodiscard]] static SemanticImage lower(const CodeImage &image,
                                           const CompileOptions &options = {});
  [[nodiscard]] static SemanticImage
  load(const CodeImage &image, const CompileOptions &options, std::span<const std::byte> artifact);
  [[nodiscard]] static NativeImage bind(const SemanticImage &image, const NativeSymbols &symbols);
  [[nodiscard]] static NativeImage compile(const CodeImage &image,
                                           const CompileOptions &options = {});
  [[nodiscard]] static NativeImage
  compile(const CodeImage &image, const CompileOptions &options, const NativeBuilder &builder);
  // Called with the interrupted signal mask in effect. A claimed host fault is terminal;
  // Only fault diagnostics and progress at the last completed owner return are defined.
  // Register backing may be partially materialized; it is not an architectural snapshot.
  [[nodiscard]] static bool
  host_fault(std::uintptr_t address, bool writing, std::uintptr_t native_pc) noexcept;
  [[nodiscard]] PreparationReport install(const NativeImage &image, std::uint32_t variant);
  [[nodiscard]] RunResult run(std::uint64_t instruction_budget);
  [[nodiscard]] RunResult run_until(std::uint64_t base_cycle_deadline);
  // Stop before a declared owner boundary or a packet that calls the owner.
  // The owner resumes the same instruction with a regular grant.
  // Requires an installed image prepared with owner_io_boundaries.
  [[nodiscard]] RunResult run_until_before_io(std::uint64_t base_cycle_deadline);

  // local_callbacks permits synchronous callbacks and fences timed control writes.
  // local_arithmetic also permits MODE1 BIT writes limited to ALUSAT and PEYEN.
  // Both refuse a grant with unsettled control effects or an active core timer.
  // Callbacks and writable memory must remain local to the owner during the grant.
  [[nodiscard]] RunResult run_until_before_io(std::uint64_t base_cycle_deadline,
                                              OwnerIoPolicy policy);

  // Let a synchronous owner-local data transfer extend a native grant.
  // The callback runs before the next packet issues. It may access local
  // writable data backing. It must leave the installed code and core state alone.
  // The owner handles a returned fence if the native path did not call it.
  [[nodiscard]] RunResult run_until_before_io(std::uint64_t base_cycle_deadline,
                                              OwnerIoPolicy policy,
                                              LocalCycleFence fence);

  // Stopped-owner foreground guarantee in nominal cycles, excluding asynchronous IRQs.
  // Only straight-line register work is certified. The owner maintains the code and
  // input bindings. State or binding changes require a new query. Zero is uncertified.
  [[nodiscard]] std::uint64_t foreground_prefix() const;
  // The stopped branch has an unchanged PC and no data or pin effects.
  // The owner still executes through the native grant before publishing state.
  [[nodiscard]] unsigned int fixed_point_branch_cycles() const;

  // Nominal cycles for the stopped BIT TST / IF NOT TF JUMP pair when one
  // sampled input is already low and the pair preserves the bit test flag.
  // The owner preserves the pin sample and checks asynchronous events. It
  // still executes both instructions before publishing state. Zero is uncertified.
  [[nodiscard]] unsigned int fixed_flag_poll_cycles() const;

  // Available inside a synchronous data callback on this core's thread.
  // Both transfers of one guest instruction report the same preceding clock.
  [[nodiscard]] std::optional<IoInstruction> current_io_instruction() const noexcept;
  void request_yield() noexcept;
  // Effective FLAGS outputs. Odd bits enable the drivers, even bits are driven high.
  [[nodiscard]] std::uint32_t flag_outputs() const noexcept;
  [[nodiscard]] InstructionCacheState instruction_cache() const noexcept;
  // CCLK edges until the next timer expiry, including a pending enable effect.
  [[nodiscard]] std::optional<std::uint64_t> timer_expiry_in() const noexcept;
  // While the nominal ADSP-21489 timer output is high, CCLK edges until it
  // falls unless a new expiry retriggers it. The owner controls pin muxing.
  [[nodiscard]] std::optional<unsigned> timer_output_clocks() const noexcept;
  // Clock the timer during an owner-supplied idle or stall with no retirement.
  void clock_core_timer(std::uint64_t edges);
  [[nodiscard]] bool interrupt_latched(std::uint8_t source) const noexcept;
  // Sample a maskable interrupt event at an owner boundary.
  void latch_interrupt(std::uint8_t source);
  // Release a held first delay slot on the selected, enabled P1I event.
  [[nodiscard]] bool wake_delayed_idle(std::uint8_t source);
  // True when settled masks or interrupt priority exclude this source.
  // A native owner grant must still end before writes to interrupt controls.
  [[nodiscard]] bool interrupt_masked(const InterruptRequest &request) const noexcept;
  [[nodiscard]] bool interrupt_ready(const InterruptRequest &request) const noexcept;
  void interrupt(const InterruptRequest &request);
  // Reset at the consumer's restart address, keeping the installed image and elapsed progress.
  void reset(std::uint32_t address = 0, InstructionSet instruction_set = InstructionSet::isa);
  void resume_from_stop();
  void set_memory(Memory memory);
  [[nodiscard]] Registers registers() const;
  void set_registers(const Registers &registers);
  [[nodiscard]] const State &state() const noexcept;
  [[nodiscard]] Snapshot save() const;
  void restore(const Snapshot &snapshot);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace sharc
