// SPDX-License-Identifier: GPL-3.0-only
#include "compiler_identity.hpp"
#include "core_timer.hpp"
#include "escape.hpp"
#include "jit/decode.hpp"
#include "jit/native.hpp"
#include "sharc/memory.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <llvm/ADT/ScopeExit.h>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <sharc/core.hpp>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sharc {
namespace {
[[noreturn]] void unavailable(std::string message, std::uint32_t pc = 0) {
  detail::refuse(
      FaultReason::unsupported_feature, Core::compiler_identity(), 0, pc, std::move(message));
}

std::uint32_t read_io(const Io *io,
                      MemorySpace space,
                      MemoryView view,
                      std::uint32_t address,
                      std::uint64_t &word) noexcept {
  return static_cast<std::uint32_t>(io->read(io->owner, space, view, address, word));
}

std::uint32_t write_io(const Io *io,
                       MemorySpace space,
                       MemoryView view,
                       std::uint32_t address,
                       const std::uint64_t &word) noexcept {
  return static_cast<std::uint32_t>(io->write(io->owner, space, view, address, word));
}
} // namespace

PreparationError::PreparationError(Fault fault)
    : std::runtime_error(fault.identity + ": variant " + std::to_string(fault.variant) + ", PC " +
                         std::to_string(fault.address) + ": " + fault.detail),
      fault_(std::move(fault)) {}

const Fault &PreparationError::fault() const noexcept {
  return fault_;
}

struct SemanticImage::Impl {
  std::shared_ptr<const detail::PreparedImage> image;
};

namespace {
struct FaultAccess {
  std::uint32_t variant{}, pc{};
  std::uint64_t word{};
  std::uint8_t bits{};
  std::array<unsigned, 2> spaces{}; // Read and write separately.
};

unsigned space_mask(MemorySpace space) {
  return 1U << static_cast<unsigned>(space);
}

std::vector<FaultAccess> fault_accesses(std::span<const detail::Instruction> decoded) {
  std::vector<FaultAccess> accesses;
  for (const auto &op : decoded) {
    const auto moves = detail::memory_moves(op);
    if (moves.count == 0) { continue; }
    FaultAccess access{.variant = op.variant, .pc = op.address, .word = op.word, .bits = op.bits};
    for (const auto &move : moves) { access.spaces[move.write ? 1 : 0] |= space_mask(move.space); }
    accesses.push_back(access);
  }
  return accesses;
}

std::vector<AbsoluteDataAccess> absolute_dm_operands(std::span<const detail::Instruction> decoded) {
  std::vector<AbsoluteDataAccess> accesses;
  for (const auto &op : decoded) {
    if (op.type != detail::absolute_memory_type) { continue; }
    const auto move = detail::memory_move(op);
    if (move.space != MemorySpace::data || move.force_long) { continue; }
    accesses.push_back({.variant = op.variant,
                        .pc = op.address,
                        .address = move.address_operand,
                        .write = move.write});
  }
  return accesses;
}

std::uint64_t instruction_key(std::uint32_t variant, std::uint32_t address) {
  return (std::uint64_t{variant} << std::numeric_limits<std::uint32_t>::digits) | address;
}

struct FixedPointBranch {
  std::uint64_t address;
  unsigned int cycles;
  InstructionSet set;
};

std::vector<FixedPointBranch> fixed_point_branches(std::span<const detail::Instruction> decoded) {
  std::vector<FixedPointBranch> out;
  for (const auto &instruction : decoded) {
    const auto cycles = detail::fixed_point_branch_cycles(instruction);
    if (cycles != 0) {
      out.push_back({.address = instruction_key(instruction.variant, instruction.address),
                     .cycles = cycles,
                     .set = instruction.instruction_set});
    }
  }
  std::ranges::sort(out, {}, &FixedPointBranch::address);
  return out;
}

struct FixedFlagPoll {
  std::uint64_t entry;
  std::uint32_t branch;
  detail::FlagPoll poll;
  InstructionSet set;
};

std::vector<FixedFlagPoll> fixed_flag_polls(std::span<const detail::Instruction> decoded) {
  std::vector<FixedFlagPoll> result;
  for (std::size_t index = 1; index < decoded.size(); ++index) {
    const auto &test = decoded[index - 1];
    const auto &branch = decoded[index];
    const auto poll = detail::fixed_flag_poll(test, branch);
    if (poll.mask != 0) {
      result.push_back({.entry = instruction_key(test.variant, test.address),
                        .branch = branch.address,
                        .poll = poll,
                        .set = test.instruction_set});
    }
  }
  std::ranges::sort(result, {}, &FixedFlagPoll::entry);
  return result;
}

struct RegisterStep {
  std::uint64_t address;
  std::uint32_t prefix{1};
  InstructionSet set;
  std::uint8_t width;
};

std::vector<RegisterStep> register_steps(std::span<const detail::Instruction> decoded,
                                         const CodeImage &image) {
  std::set<std::uint64_t> owner_boundaries;
  for (const auto &variant : image.variants) {
    for (const auto pc : variant.owner_boundaries) {
      owner_boundaries.insert(instruction_key(variant.id, pc));
    }
  }
  std::vector<RegisterStep> steps;
  for (const auto &op : decoded) {
    const auto address = instruction_key(op.variant, op.address);
    if (!detail::foreground_register_op(op) || owner_boundaries.contains(address)) { continue; }
    const auto width =
        op.instruction_set == InstructionSet::isa ? 1U : op.bits / detail::short_instruction_bits;
    const auto next = op.address + width;
    if (next > detail::maximum_pc) { continue; }
    steps.push_back(
        {.address = address, .set = op.instruction_set, .width = static_cast<std::uint8_t>(width)});
  }
  std::ranges::sort(steps, {}, &RegisterStep::address);
  std::optional<RegisterStep> following;
  for (auto &step : steps | std::views::reverse) {
    if (following && step.address + step.width == following->address &&
        step.set == following->set) {
      step.prefix += following->prefix;
    }
    following = step;
  }
  return steps;
}
} // namespace

struct NativeImage::Impl {
  std::shared_ptr<const detail::PreparedImage> image;
  std::vector<detail::NativeEntry> entries;
  std::shared_ptr<void> lifetime;
  PreparationReport report;
  std::vector<NativeSymbols::TextRange> text_ranges;
  std::vector<NativeSymbols::Site> sites;
  std::vector<FaultAccess> accesses;
  std::vector<AbsoluteDataAccess> absolute_data;
  std::vector<RegisterStep> register_steps;
  std::vector<FixedPointBranch> fixed_point_branches;
  std::vector<FixedFlagPoll> flag_polls;
  std::map<std::uint64_t, unsigned> compressed_widths;
  std::map<std::uint64_t, detail::VisaPipelineSample> visa_pipeline;
  std::unordered_map<std::uint64_t, std::vector<std::size_t>> units_by_entry;
};

std::span<const std::byte> SemanticImage::bitcode() const noexcept {
  return impl_ ? std::span<const std::byte>(impl_->image->bitcode) : std::span<const std::byte>{};
}

std::span<const std::string> SemanticImage::exports() const noexcept {
  return impl_ ? std::span<const std::string>(impl_->image->exports)
               : std::span<const std::string>{};
}

std::string_view SemanticImage::identity() const noexcept {
  return impl_ ? std::string_view(impl_->image->identity) : std::string_view{};
}

std::vector<std::byte> SemanticImage::artifact() const {
  if (!impl_) { unavailable("empty semantic image"); }
  return detail::serialize_image(*impl_->image);
}

PreparationReport NativeImage::report() const {
  if (!impl_) { unavailable("empty native image"); }
  return impl_->report;
}

std::span<const AbsoluteDataAccess> NativeImage::absolute_data_accesses() const noexcept {
  if (!impl_) { return {}; }
  return impl_->absolute_data;
}

namespace {
void validate_fault_map(const detail::PreparedImage &image,
                        std::vector<NativeSymbols::TextRange> &ranges,
                        std::vector<NativeSymbols::Site> &sites,
                        std::span<const detail::Instruction> decoded) {
  const auto invalid = [&] {
    detail::refuse(FaultReason::invalid_image, image.identity, 0, 0, "invalid native fault map");
  };
  const auto valid = [](const auto &range) {
    return range.address != 0 && range.size != 0 &&
           range.size <= std::numeric_limits<std::uintptr_t>::max() - range.address;
  };
  std::ranges::sort(ranges, {}, &NativeSymbols::TextRange::address);
  std::uintptr_t end{};
  for (const auto &range : ranges) {
    if (!valid(range) || range.address < end) { invalid(); }
    end = range.address + range.size;
  }
  std::set<std::pair<std::uint64_t, std::uint32_t>> instructions;
  for (const auto &op : decoded) { instructions.emplace(op.variant, op.address); }
  std::ranges::sort(sites, {}, &NativeSymbols::Site::address);
  end = 0;
  for (const auto &site : sites) {
    if (!valid(site) || site.address < end ||
        !instructions.contains({site.variant, site.guest_pc})) {
      invalid();
    }
    end = site.address + site.size;
    auto covered = site.address;
    for (const auto &range : ranges) {
      if (range.address > covered) { break; }
      const auto next = range.address + static_cast<std::uintptr_t>(range.size);
      covered = std::max(covered, next);
      if (covered >= end) { break; }
    }
    if (covered < end) { invalid(); }
  }
}

struct Resume {
  std::string identity;
  std::uint32_t variant{}, address{}, entry{};
};

struct PendingTransfer {
  std::string identity;
  std::vector<std::uint32_t> targets;
  bool preserve_resume{};

  [[nodiscard]] bool accepts(const detail::PreparedImage &image, std::uint32_t variant) const {
    return image.identity == identity && std::ranges::find(targets, variant) != targets.end();
  }
};

std::optional<std::uint64_t> declared_isa_word(const CodeVariant &variant, std::uint32_t pc) {
  constexpr auto parcels_per_word = detail::full_instruction_bits / detail::short_instruction_bits;
  for (const auto &span : variant.spans) {
    if (span.instruction_set != InstructionSet::isa || pc < span.address) { continue; }
    const auto index = std::size_t{pc - span.address} * parcels_per_word;
    if (index + parcels_per_word > span.parcels.size()) { continue; }
    std::uint64_t word{};
    for (const auto parcel : std::span(span.parcels).subspan(index, parcels_per_word)) {
      word = (word << detail::short_instruction_bits) | parcel;
    }
    return word;
  }
  return std::nullopt;
}

struct LoopPipeline {
  std::array<std::uint32_t, detail::loop_stack_capacity> frames{};
  std::uint32_t retarget{};
  std::uint64_t refill{};
  std::array<std::uint64_t, detail::loop_stack_capacity> counted_tails{};
  std::uint64_t short_counted_tail{};
  std::uint64_t short_parent_tail{};
  std::array<std::uint64_t, detail::short_state_words> short_loop{};
  std::array<std::uint64_t, Registers::pc_stack_capacity> calls{};
  std::array<std::uint64_t, Registers::pc_stack_capacity * detail::suspended_call_state_words>
      suspended_calls{};
  std::uint64_t return_tail{};
  std::uint64_t interrupt_deadline{};

  [[nodiscard]] bool active() const {
    return has_pending_effects() ||
           std::ranges::any_of(frames, [](auto frame) { return frame != 0; });
  }

  [[nodiscard]] bool has_pending_effects() const {
    return short_loop[detail::short_remaining] != 0 ||
           short_loop[detail::short_parent_remaining] != 0 || refill != 0 ||
           short_counted_tail != 0 || short_parent_tail != 0 || return_tail != 0 ||
           std::ranges::any_of(counted_tails, [](auto tail) { return tail != 0; }) ||
           std::ranges::any_of(calls, [](auto call) { return call != 0; });
  }

  [[nodiscard]] bool at_deferred_arithmetic_start(const Registers &registers) const noexcept {
    const auto depth = registers.loop_address_depth;
    if (depth == 0) { return false; }
    const auto frame = frames[depth - 1];
    if ((frame & detail::loop_frame_deferred) == 0) { return false; }
    const auto pc_slot = frame & detail::loop_pc_index_mask;
    constexpr auto end_and_type = detail::maximum_pc | (7U << 29);
    return pc_slot + 1 == registers.pc_stack_pointer &&
           registers.pc_stack[pc_slot] == registers.pc &&
           (registers.loop_address_stack[depth - 1] & end_and_type) == registers.pc + 1;
  }

  void enter_deferred_arithmetic(const Registers &registers) noexcept {
    frames[registers.loop_address_depth - 1] &= ~detail::loop_frame_deferred;
    short_loop = {};
    short_loop[detail::short_remaining] = detail::short_unbounded;
    short_loop[detail::short_descriptor] = registers.pc + 1;
  }

  [[nodiscard]] bool blocks_interrupt_at_setup(const Registers &registers,
                                               bool p1i_at_deferred_start) const noexcept {
    const auto descriptor = short_loop[detail::short_descriptor];
    const auto depth = registers.loop_address_depth;
    if (depth == 0) { return false; }
    if ((frames[depth - 1] & detail::loop_frame_deferred) != 0) { return !p1i_at_deferred_start; }
    if ((descriptor & detail::short_startup) == 0) { return false; }
    const auto address = registers.loop_address_stack[depth - 1];
    constexpr unsigned termination_shift = 24;
    constexpr unsigned termination_mask = 31;
    constexpr unsigned counter_expired = 15;
    constexpr unsigned type_shift = 29;
    constexpr unsigned three_word_counted_type = 6;
    // A counted DO with one, two or four body words blocks the following cycle.
    return (address & detail::maximum_pc) == (descriptor & detail::maximum_pc) &&
           ((address >> termination_shift) & termination_mask) == counter_expired &&
           (address >> type_shift) != three_word_counted_type;
  }

  void observe(Registers &registers, unsigned units, const auto &lookahead) const {
    if (observe_short(registers, units)) { return; }
    const auto pc = registers.pc;
    const bool refilling = observe_refill(registers, units);
    for (auto depth = registers.loop_address_depth; depth != 0; --depth) {
      const auto frame = frames[depth - 1];
      if ((frame & detail::loop_repeat_scheduled) == 0) { continue; }
      const auto pc_slot = frame & detail::loop_pc_index_mask;
      if (pc_slot + 1 != registers.pc_stack_pointer) { continue; }
      const auto end =
          (retarget != 0 ? retarget : registers.loop_address_stack[depth - 1]) & detail::maximum_pc;
      const auto parcels = (end - pc) & detail::maximum_pc;
      const auto distance = parcels / units;
      if (parcels % units != 0 || distance >= detail::loop_fetch_distance) { continue; }
      const auto start = registers.pc_stack[pc_slot];
      if (refilling) {
        // The child owns Decode, but Fetch1 may already have reached
        // the parent ending immediately after the child.
        const auto child_end = static_cast<std::uint32_t>(refill >> detail::loop_refill_end_shift) &
                               detail::maximum_pc;
        if (pc == child_end && distance == 1) { registers.faddr = start; }
        return;
      }
      registers.faddr = lookahead(start, detail::loop_fetch_distance - distance - 1);
      if (distance < detail::loop_decode_distance) {
        registers.daddr = lookahead(start, detail::loop_decode_distance - distance - 1);
      }
      return;
    }
  }

private:
  bool observe_short(Registers &registers, unsigned units) const {
    const auto addresses = short_loop[detail::short_addresses];
    if ((addresses & detail::short_addresses_live) == 0) { return false; }
    const auto end =
        static_cast<std::uint32_t>(short_loop[detail::short_descriptor]) & detail::maximum_pc;
    if (short_loop[detail::short_remaining] == 0 &&
        registers.pc != ((end + units) & detail::maximum_pc)) {
      return false;
    }
    registers.faddr = static_cast<std::uint32_t>(addresses) & detail::maximum_pc;
    registers.daddr =
        static_cast<std::uint32_t>(addresses >> detail::short_decode_shift) & detail::maximum_pc;
    return true;
  }

  bool observe_refill(Registers &registers, unsigned units) const {
    if ((refill & detail::loop_refill_live) == 0) { return false; }
    const auto start = static_cast<std::uint32_t>(refill) & detail::maximum_pc;
    const auto end =
        static_cast<std::uint32_t>(refill >> detail::loop_refill_end_shift) & detail::maximum_pc;
    const auto parcels = (end - registers.pc) & detail::maximum_pc;
    const auto distance = parcels / units;
    if (parcels % units != 0 || distance >= detail::loop_decode_distance) { return false; }
    registers.faddr =
        (end + (detail::loop_decode_distance - distance) * units) & detail::maximum_pc;
    registers.daddr =
        (start + (detail::loop_decode_distance - distance - 1) * units) & detail::maximum_pc;
    return true;
  }
};

constexpr std::uint32_t nesting_enable = 1U << 11;
constexpr std::uint32_t interrupt_enable = 1U << 12;
constexpr std::uint32_t stack_overflow_interrupt = 1U << 3;
constexpr std::uint32_t pc_stack_full = 1U << 21;
constexpr std::uint32_t pc_stack_empty = 1U << 22;
constexpr std::uint32_t status_stack_empty = 1U << 24;
constexpr unsigned vector_refill_cycles = 4;

std::uint8_t pc_depth_after_pending_write(const Registers &registers,
                                          std::uint32_t pipeline) noexcept {
  if ((pipeline & detail::pending_pc_stack_mask) == 0) { return registers.pc_stack_pointer; }
  return static_cast<std::uint8_t>((pipeline >> detail::pending_pc_stack_shift) &
                                   detail::pc_stack_pointer_mask);
}

constexpr unsigned reserved_interrupt_source = 7;
constexpr std::uint8_t p1i_source = 12;

bool maskable_interrupt(std::uint8_t source) noexcept {
  constexpr unsigned first_maskable = 2;
  return source >= first_maskable && source != reserved_interrupt_source &&
         source < detail::interrupt_source_count;
}

struct InterruptLine {
  std::uint32_t latch, enable, active;
  bool extended{};

  [[nodiscard]] bool enabled(const Registers &registers, std::uint32_t imask) const noexcept {
    return ((extended ? registers.lirptl : imask) & enable) != 0;
  }

  [[nodiscard]] bool latched(const Registers &registers, std::uint32_t irptl) const noexcept {
    return ((extended ? registers.lirptl : irptl) & latch) != 0;
  }

  [[nodiscard]] bool in_service(const Registers &registers) const noexcept {
    return ((extended ? registers.lirptl : registers.imaskp) & active) != 0;
  }

  void set_service(Registers &registers, bool begin) const noexcept {
    auto &latches = extended ? registers.lirptl : registers.irptl;
    auto &pointers = extended ? registers.lirptl : registers.imaskp;
    latches &= ~latch;
    if (begin) {
      pointers |= active;
    } else {
      pointers &= ~active;
    }
  }
};

// Table B-2 gives vector priorities; Tables A-12 and A-13 map them to registers.
constexpr InterruptLine interrupt_line(unsigned source) noexcept {
  constexpr unsigned p6 = 17;
  constexpr unsigned p14 = 25;
  constexpr unsigned p17 = 28;
  constexpr unsigned cb7 = 30;
  if ((source >= p6 && source < p14) || (source >= p17 && source < cb7)) {
    const auto index = source < p14 ? source - p6 : (p14 - p6) + (source - p17);
    const auto bit = 1U << index;
    return {.latch = bit,
            .enable = bit << detail::lirptl_enable_shift,
            .active = bit << detail::lirptl_pointer_shift,
            .extended = true};
  }
  const auto skipped = (source >= p14 ? p14 - p6 : 0U) + (source >= cb7 ? cb7 - p17 : 0U);
  const auto bit = 1U << (source - skipped);
  return {.latch = bit, .enable = bit, .active = bit};
}

void clear_in_service_latches(Registers &registers) noexcept {
  registers.irptl &= ~registers.imaskp;
  registers.lirptl &=
      ~((registers.lirptl >> detail::lirptl_pointer_shift) & detail::lirptl_latch_mask);
}

bool saves_interrupt_status(unsigned source) noexcept {
  constexpr unsigned irq2 = 8;
  constexpr unsigned irq0 = 10;
  return (source >= irq2 && source <= irq0) || source == detail::timer_high ||
         source == detail::timer_low;
}

struct InterruptFrame {
  Resume resume;
  LoopPipeline loops;
  InstructionSet instruction_set{};
  std::uint64_t entry_instruction{};
  std::uint8_t source{}, pc_depth{};
  bool reduced{};
};

struct RegisterEffect {
  std::uint64_t deadline{};
  std::uint32_t previous{};

  [[nodiscard]] std::uint32_t value(std::uint64_t cycle, std::uint32_t current) const noexcept {
    return cycle < deadline ? previous : current;
  }

  void clear_if(bool replaced) noexcept {
    if (replaced) { *this = {}; }
  }
};

struct ModeMaskEffect {
  RegisterEffect latest, earlier;

  [[nodiscard]] std::uint32_t value(std::uint64_t cycle, std::uint32_t current) const noexcept {
    return earlier.value(cycle, latest.value(cycle, current));
  }

  void clear_if(bool replaced) noexcept {
    latest.clear_if(replaced);
    earlier.clear_if(replaced);
  }
};

enum class CacheFollower : std::uint8_t { unrestricted, flush, mode_change };

struct CacheControl {
  std::uint64_t invalidate_at{};
  std::uint32_t allocation_controls{};
  CacheFollower follower{};
  bool freeze_pending{}, may_contain_entries{};

  [[nodiscard]] bool needs_step(std::uint64_t now) const {
    return follower != CacheFollower::unrestricted || freeze_pending || invalidate_at > now;
  }
};

std::uint32_t flag_drivers(const Registers &registers) noexcept {
  return (registers.flags & detail::flag_direction_mask) | registers.flag_latches;
}
} // namespace

struct Core::Impl {
  explicit Impl(Memory input, ExecutionMode input_mode)
      : memory(std::move(input)), mode(input_mode), pointers(detail::register_pointer_count) {
    for (unsigned lane = 0; lane < 2; ++lane) {
      for (unsigned bank = 0; bank < 2; ++bank) {
        for (unsigned reg = 0; reg < 16; ++reg) {
          pointers[(lane * 32) + (bank * 16) + reg] = &state.registers.pe[lane].data[bank][reg];
        }
      }
      for (unsigned bank = 0; bank < detail::accumulator_banks; ++bank) {
        auto &mr = state.registers.pe[lane].multiplier[bank];
        pointers[detail::mr_slot(lane, bank, 0)] = &mr.low;
        pointers[detail::mr_slot(lane, bank, 1)] = &mr.middle;
        pointers[detail::mr_slot(lane, bank, 2)] = &mr.high;
      }
      pointers[detail::astat_slot + lane] = &state.registers.pe[lane].astat;
      pointers[detail::stky_slot + lane] = &state.registers.pe[lane].stky;
      pointers[detail::fifo_slot + lane] = &state.registers.pe[lane].bit_fifo;
      pointers[detail::fifo_pointer_slot + lane] = &state.registers.pe[lane].bit_fifo_write_pointer;
    }
    pointers[detail::pc_slot] = &state.registers.pc;
    pointers[detail::faddr_slot] = &state.registers.faddr;
    pointers[detail::daddr_slot] = &state.registers.daddr;
    pointers[detail::clock_slot] = &state.registers.emuclk;
    pointers[detail::pipeline_slot] = &pipeline_history;
    pointers[detail::delayed_target_slot] = &delayed_target;
    pointers[detail::mode_slot] = &state.registers.mode1;
    pointers[detail::stack_slot] = state.registers.pc_stack.data();
    pointers[detail::stack_depth_slot] = &state.registers.pc_stack_pointer;
    pointers[detail::loop_address_slot] = state.registers.loop_address_stack.data();
    pointers[detail::loop_counter_slot] = state.registers.loop_counter_stack.data();
    pointers[detail::loop_address_depth_slot] = &state.registers.loop_address_depth;
    pointers[detail::loop_counter_depth_slot] = &state.registers.loop_counter_depth;
    pointers[detail::lcntr_slot] = &state.registers.lcntr;
    pointers[detail::loop_frames_slot] = loops.frames.data();
    pointers[detail::loop_retarget_slot] = &loops.retarget;
    pointers[detail::loop_refill_slot] = &loops.refill;
    pointers[detail::short_loop_slot] = loops.short_loop.data();
    pointers[detail::loop_call_slot] = loops.calls.data();
    pointers[detail::return_loop_tail_slot] = &loops.return_tail;
    for (std::size_t index = 0; index < loops.counted_tails.size(); ++index) {
      pointers[detail::counted_tail_slot + index] = &loops.counted_tails[index];
    }
    pointers[detail::short_counted_tail_slot] = &loops.short_counted_tail;
    pointers[detail::short_parent_tail_slot] = &loops.short_parent_tail;
    pointers[detail::suspended_call_state_slot] = loops.suspended_calls.data();
    pointers[detail::interrupt_latch_slot] = &state.registers.irptl;
    pointers[detail::mode2_slot] = &state.registers.mode2;
    pointers[detail::mode_mask_slot] = &state.registers.mmask;
    pointers[detail::flags_slot] = &state.registers.flags;
    pointers[detail::interrupt_mask_slot] = &state.registers.imask;
    pointers[detail::interrupt_mask_pointer_slot] = &state.registers.imaskp;
    pointers[detail::extended_interrupt_slot] = &state.registers.lirptl;
    pointers[detail::astat_effect_slot] = &astat_effect;
    pointers[detail::px_slot] = &state.registers.px;
    for (std::size_t reg = 0; reg < state.registers.ustat.size(); ++reg) {
      pointers[detail::ustat_slot + reg] = &state.registers.ustat[reg];
    }
    pointers[detail::interrupt_frame_slot] = &interrupt_frame_guard;
    pointers[detail::status_depth_slot] = &state.registers.status_depth;
    for (std::size_t index = 0; index < state.registers.status_stack.size(); ++index) {
      auto &frame = state.registers.status_stack[index];
      const auto slot = detail::status_frame_slot + (index * detail::status_frame_words);
      pointers[slot] = &frame.mode1;
      pointers[slot + 1] = &frame.astat_x;
      pointers[slot + 2] = &frame.astat_y;
    }
    pointers[detail::progress_cycle_slot] = &state.progress.base_cycles;
    pointers[detail::interrupt_deadline_slot] = &loops.interrupt_deadline;
    pointers[detail::previous_interrupt_mask_slot] = &interrupt_mask_effect.previous;
    pointers[detail::interrupt_mask_effect_slot] = &interrupt_mask_effect.deadline;
    pointers[detail::previous_interrupt_latch_slot] = &interrupt_latch_effect.previous;
    pointers[detail::interrupt_latch_effect_slot] = &interrupt_latch_effect.deadline;
    pointers[detail::flag_latch_slot] = &state.registers.flag_latches;
    pointers[detail::previous_flag_output_slot] = &flag_effect.previous;
    pointers[detail::flag_effect_slot] = &flag_effect.deadline;
    pointers[detail::previous_interrupt_mode_slot] = &interrupt_mode_effect.previous;
    pointers[detail::interrupt_mode_effect_slot] = &interrupt_mode_effect.deadline;
    pointers[detail::previous_mode_mask_slot] = &mode_mask_effect.latest.previous;
    pointers[detail::mode_mask_effect_slot] = &mode_mask_effect.latest.deadline;
    pointers[detail::earlier_mode_mask_slot] = &mode_mask_effect.earlier.previous;
    pointers[detail::earlier_mode_mask_effect_slot] = &mode_mask_effect.earlier.deadline;
    pointers[detail::lirptl_mask_effect_slot] = &lirptl_mask_effect;
    pointers[detail::cache_follower_slot] = &cache.follower;
    pointers[detail::cache_allocation_controls_slot] = &cache.allocation_controls;
    pointers[detail::timer_period_slot] = &state.registers.tperiod;
    pointers[detail::timer_count_slot] = &state.registers.tcount;
    pointers[detail::io_slot] = &memory.io;
    pointers[detail::owner_events_slot] = &owner_events;
    pointers[detail::code_owner_slot] = this;
    pointers[detail::code_check_slot] = std::bit_cast<void *>(&check_code_write);
    for (unsigned bank = 0; bank < 2; ++bank) {
      for (unsigned index = 0; index < 16; ++index) {
        auto &dag = state.registers.dag[bank][index];
        const std::array fields{&dag.index, &dag.modifier, &dag.length, &dag.base};
        for (unsigned field = 0; field < fields.size(); ++field) {
          pointers[detail::dag_slot(bank, index, field)] = fields[field];
        }
      }
    }
  }

  void idle_owner() const {
    if (executing) { throw std::logic_error("a running Core cannot be mutated or re-entered"); }
  }

  void stopped_owner() const {
    idle_owner();
    if (terminal_fault) {
      throw std::logic_error("a Core terminated by a host fault cannot be resumed");
    }
  }

  void clear_continuation() noexcept {
    resume.reset();
    pipeline_history = 0;
    astat_effect = 0;
    delayed_target = 0;
    loops = {};
  }

  void replace_registers(const Registers &registers) {
    const auto &old = state.registers;
    const bool new_entry = registers.pc != old.pc;
    if (new_entry) { clear_continuation(); }
    interrupt_mask_effect.clear_if(new_entry || registers.imask != old.imask);
    interrupt_latch_effect.clear_if(new_entry || registers.irptl != old.irptl);
    flag_effect.clear_if(new_entry || flag_drivers(registers) != flag_drivers(old));
    interrupt_mode_effect.clear_if(new_entry || registers.mode1 != old.mode1);
    mode_mask_effect.clear_if(new_entry || registers.mmask != old.mmask);
    if (new_entry || ((registers.lirptl ^ old.lirptl) & detail::lirptl_enable_mask) != 0) {
      lirptl_mask_effect = 0;
    }
    const auto cache_changes = (registers.mode2 ^ old.mode2) & detail::cache_allocation_controls;
    if (new_entry || cache_changes != 0) {
      cache.allocation_controls = registers.mode2 & detail::cache_allocation_controls;
      cache.freeze_pending = false;
    }
    if (((registers.mode2 ^ old.mode2) & detail::timer_enable) != 0) {
      timer.replace_enable((registers.mode2 & detail::timer_enable) != 0);
    }
    state.registers = registers;
  }

  RunResult fail(FaultReason reason, std::string detail) {
    state.has_fault = true;
    state.execution = ExecutionState::faulted;
    state.fault = {.reason = reason,
                   .identity = installed ? installed->image->identity
                                         : std::string(Core::compiler_identity()),
                   .variant = variant,
                   .address = state.registers.pc,
                   .instruction = 0,
                   .instruction_bits = 0,
                   .detail = std::move(detail)};
    return {.progress = {}, .execution = state.execution, .has_fault = true, .fault = state.fault};
  }

  RunResult encoded_failure(const detail::ControlWords &control,
                            std::string message,
                            FaultReason reason = FaultReason::unsupported_feature) {
    auto result = fail(reason, std::move(message));
    result.fault.instruction = control[detail::fault_instruction];
    result.fault.instruction_bits =
        static_cast<std::uint8_t>(control[detail::fault_instruction_bits]);
    state.fault = result.fault;
    return result;
  }

  RunResult memory_failure(const detail::ControlWords &control, detail::NativeExit reason) {
    const char *message = ": access denied or no prepared data binding";
    if (reason == detail::NativeExit::code_alias) {
      message = ": store may alias prepared instruction storage";
    } else if (reason == detail::NativeExit::unsupported_memory_width) {
      message = ": combined PX requires a short, packed 48-bit or long-word access";
    }
    return encoded_failure(
        control,
        "memory space " + std::to_string(control[detail::memory_space]) + ", address " +
            std::to_string(control[detail::memory_address]) +
            (control[detail::fault_memory_write] != 0 ? ", write" : ", read") + message,
        reason == detail::NativeExit::access_fault ? FaultReason::access_fault
                                                   : FaultReason::unsupported_feature);
  }

  RunResult full_width_failure(const detail::ControlWords &control, const char *message) {
    auto result = fail(FaultReason::unsupported_feature, message);
    result.fault.instruction = control[detail::fault_instruction];
    result.fault.instruction_bits = detail::full_instruction_bits;
    state.fault = result.fault;
    return result;
  }

  std::optional<RunResult> native_failure(const detail::ControlWords &control, Progress progress) {
    const auto reason = static_cast<detail::NativeExit>(control[detail::exit_reason]);
    RunResult result;
    switch (reason) {
      case detail::NativeExit::unsupported_memory:
      case detail::NativeExit::unsupported_memory_width:
      case detail::NativeExit::access_fault:
      case detail::NativeExit::code_alias: result = memory_failure(control, reason); break;
      case detail::NativeExit::unsupported_stack:
        result = fail(FaultReason::unsupported_feature,
                      "PC stack underflow, overflow or tagged continuation is not implemented");
        break;
      case detail::NativeExit::unsupported_pc_pop:
        result = encoded_failure(control, "PC stack pop requires an occupied, settled pointer");
        break;
      case detail::NativeExit::unsupported_pc_push:
        result = encoded_failure(
            control, "PC stack push requires a settled linear continuation before overflow");
        break;
      case detail::NativeExit::unsupported_status_stack:
        result = encoded_failure(control, "status stack overflow or underflow");
        break;
      case detail::NativeExit::unsupported_pc_stack_write:
      case detail::NativeExit::unsupported_pc_stack_pointer_write:
        result = full_width_failure(control,
                                    reason == detail::NativeExit::unsupported_pc_stack_write
                                        ? "PCSTK write to a sequencer-owned frame"
                                        : "PCSTKP write while the sequencer owns stack frames");
        break;
      case detail::NativeExit::unsupported_loop_stack:
      case detail::NativeExit::unsupported_deferred_loop:
        result = full_width_failure(control,
                                    reason == detail::NativeExit::unsupported_deferred_loop
                                        ? "branch or endpoint fetch with a deferred arithmetic DO"
                                        : "invalid or exhausted hardware loop stack");
        break;
      case detail::NativeExit::unsupported_loop_counter_write:
      case detail::NativeExit::unsupported_pm_loop_counter_write:
      case detail::NativeExit::unsupported_loop_address_write: {
        const char *message = "unsupported LADDR edit or event in an edited DO frame";
        if (reason == detail::NativeExit::unsupported_loop_counter_write) {
          message = "CURLCNTR write to a buffered counted DO";
        } else if (reason == detail::NativeExit::unsupported_pm_loop_counter_write) {
          message = "PM transfer at a CURLCNTR write or its loop sample needs cache timing";
        }
        result = full_width_failure(control, message);
        break;
      }
      case detail::NativeExit::unsupported_loop_reentry:
        result = fail(FaultReason::unsupported_feature, "loop continuation requires RTS (LR)");
        result.fault.instruction = control[detail::fault_instruction];
        result.fault.instruction_bits = detail::full_instruction_bits;
        state.fault = result.fault;
        break;
      case detail::NativeExit::invalid_loop_abort:
        result = fail(FaultReason::unsupported_feature,
                      "JUMP (LA) requires a valid exit from the innermost loop");
        result.fault.instruction = control[detail::fault_instruction];
        result.fault.instruction_bits = detail::full_instruction_bits;
        state.fault = result.fault;
        break;
      case detail::NativeExit::invalid_short_loop_call:
        result = fail(FaultReason::unsupported_feature, "CALL in a two-word, single-iteration DO");
        result.fault.instruction = control[detail::fault_instruction];
        result.fault.instruction_bits = detail::full_instruction_bits;
        state.fault = result.fault;
        break;
      case detail::NativeExit::invalid_interrupt_return:
        result = encoded_failure(
            control, "RTI has no matching stack frame or uses DB with automatic status restore");
        break;
      case detail::NativeExit::invalid_interrupt_clear:
        result = encoded_failure(control,
                                 "JUMP (CI) has no matching active interrupt frame or uses DB with "
                                 "automatic status restore");
        break;
      case detail::NativeExit::invalid_fifo:
        result = fail(FaultReason::unsupported_feature,
                      "bit FIFO transfer has a prohibited length or pointer, or insufficient data "
                      "or capacity");
        result.fault.instruction = control[detail::fault_instruction];
        result.fault.instruction_bits = detail::full_instruction_bits;
        state.fault = result.fault;
        break;
      case detail::NativeExit::unsupported_flag_write:
        result =
            encoded_failure(control, "FLAGS level write requires an unchanged output selection");
        break;
      case detail::NativeExit::unsupported_mode_write:
        result = encoded_failure(
            control, "MODE1 write needs qualified data controls and a mode-independent successor");
        break;
      case detail::NativeExit::unsupported_mode2_write:
        result =
            encoded_failure(control, "MODE2 transfer changes a control other than TIMEN or CADIS");
        break;
      case detail::NativeExit::unsupported_lirptl_write:
        result = encoded_failure(control, "LIRPTL write overlaps interrupt activity");
        break;
      case detail::NativeExit::unsupported_pipeline_address:
        result = encoded_failure(control, "FADDR or DADDR read during a loop or delayed transfer");
        break;
      case detail::NativeExit::invalid_cache_follower:
        result = encoded_failure(control,
                                 cache.follower == CacheFollower::mode_change
                                     ? "program data access immediately after a CADIS change"
                                     : "program data access immediately after FLUSH CACHE");
        break;
      case detail::NativeExit::undeclared:
        result = fail(FaultReason::undeclared_entry, "execution reached an undeclared instruction");
        break;
      default: return std::nullopt;
    }
    result.progress = progress;
    return result;
  }

  [[nodiscard]] bool continuing() const {
    return resume && resume->identity == installed->image->identity && resume->variant == variant &&
           resume->address == state.registers.pc;
  }

  [[nodiscard]] bool owner_handoff(const detail::ControlWords &control) const {
    return (control[detail::owner_boundary_mask] & detail::declared_owner_boundary) != 0 &&
           control[detail::retired_instructions] != 0 &&
           std::ranges::contains(owner_handoffs, state.registers.pc);
  }

  [[nodiscard]] RunResult yield_owner_boundary(Progress progress) {
    auto result = yield(progress);
    result.before_owner_io = true;
    return result;
  }

  [[nodiscard]] const CodeVariant *installed_variant() const noexcept {
    const auto &variants = installed->image->code.variants;
    const auto code = std::ranges::find(variants, variant, &CodeVariant::id);
    return code != variants.end() ? &*code : nullptr;
  }

  [[nodiscard]] std::optional<InstructionSet> instruction_set_at(std::uint32_t pc) const {
    if (!has_visa) { return InstructionSet::isa; }
    const auto &spans = installed_variant()->spans;
    const auto span = std::ranges::find_if(spans, [pc](const CodeSpan &code) {
      return pc >= code.address && pc - code.address < detail::code_extent(code);
    });
    if (span == spans.end()) { return std::nullopt; }
    return span->instruction_set;
  }

  void observe_loop_pipeline(Registers &registers, unsigned units) const {
    const auto lookahead = [&](std::uint32_t pc, unsigned words) {
      const auto &widths = installed->compressed_widths;
      if (state.instruction_set == InstructionSet::isa || widths.empty()) {
        return (pc + words * units) & detail::maximum_pc;
      }
      for (unsigned index = 0; index < words; ++index) {
        const auto found = widths.find(instruction_key(variant, pc));
        const auto width = found != widths.end() ? found->second : units;
        pc = (pc + width) & detail::maximum_pc;
      }
      return pc;
    };
    loops.observe(registers, units, lookahead);
  }

  [[nodiscard]] bool declared_interrupt(const InterruptRequest &request) const noexcept {
    const auto *code = installed_variant();
    return code != nullptr && std::ranges::any_of(code->interrupt_vectors, [&](const auto &entry) {
             return entry.source == request.source && entry.vector == request.vector;
           });
  }

  [[nodiscard]] bool has_stack_pointer_history() const noexcept {
    constexpr auto stack_history = detail::pending_pc_stack_mask | detail::prior_pc_stack_mask;
    return (pipeline_history & stack_history) != 0;
  }

  [[nodiscard]] bool declared_root() const {
    const auto *code = installed_variant();
    return code != nullptr &&
           (std::ranges::find(code->entries, state.registers.pc) != code->entries.end() ||
            std::ranges::any_of(code->interrupt_vectors, [&](const auto &request) {
              return request.vector == state.registers.pc;
            }));
  }

  [[nodiscard]] bool entry_allowed() const {
    if (continuing()) { return true; }
    return delayed_target == 0 && !loops.active() && !has_stack_pointer_history() &&
           declared_root();
  }

  [[nodiscard]] bool can_bind_deferred(const CodeVariant &destination) const {
    const auto &loop = destination.deferred_loop;
    if (!loop || !installed || !continuing() || delayed_target != 0 || transfer ||
        !interrupt_frames.empty() || state.has_fault ||
        state.execution == ExecutionState::sleeping ||
        state.instruction_set != InstructionSet::isa || state.registers.pc != loop->start) {
      return false;
    }
    const auto &registers = state.registers;
    if (loops.at_deferred_arithmetic_start(registers)) {
      constexpr unsigned condition_shift = 24;
      const auto address = registers.loop_address_stack[registers.loop_address_depth - 1];
      return registers.loop_address_depth == 1 && loops.refill == 0 && loops.retarget == 0 &&
             loops.short_loop[detail::short_remaining] == 0 &&
             (address >> condition_shift) == loop->condition;
    }
    return installed_variant()->deferred_loop == loop &&
           loops.short_loop[detail::short_remaining] != 0;
  }

  [[nodiscard]] std::optional<std::size_t> prepared_unit(std::uint32_t mode) const {
    const auto &units = installed->image->units;
    const auto entry = resume && continuing() ? resume->entry : state.registers.pc;
    if (selection && selection->entry == entry && selection->mode == mode) {
      return selection->index;
    }
    const auto &entries = installed->units_by_entry;
    const auto found = entries.find(instruction_key(variant, entry));
    if (found == entries.end()) { return std::nullopt; }
    for (const auto index : found->second) {
      const auto &candidate = units[index];
      if ((mode & candidate.mask) == candidate.context) { return index; }
    }
    return std::nullopt;
  }

  RunResult execute(std::uint64_t instructions,
                    std::uint64_t cycles,
                    detail::OwnerBoundary owner_boundaries = detail::no_owner_boundary,
                    std::optional<std::uint64_t> *last_instruction = nullptr,
                    const LocalCycleFence *fence = nullptr);

  void remember_resume(const detail::ControlWords &control) {
    const auto &identity = installed->image->identity;
    if (!resume || resume->identity != identity) { resume.emplace(Resume{.identity = identity}); }
    resume->variant = variant;
    resume->address = state.registers.pc;
    resume->entry = static_cast<std::uint32_t>(control[detail::resume_entry]);
  }

  std::optional<RunResult> open_run(bool has_budget);
  std::optional<RunResult> native_stop(const detail::ControlWords &control, Progress progress);
  [[nodiscard]] const CodeTransition *transfer_target(bool allow_resident_destination) const;
  [[nodiscard]] bool accepts_delay(std::uint32_t target) const;
  [[nodiscard]] bool accepts_loop(std::uint32_t target) const;
  RunResult start_transfer(const CodeTransition &edge, Progress progress);
  [[nodiscard]] bool reduced_return_requires_transfer() const;
  RunResult transfer_reduced_return(Progress progress);
  RunResult stop_after_code_write(const detail::ControlWords &control, Progress progress);

  static std::uint32_t check_code_write(const Impl &core,
                                        std::uint64_t payload,
                                        MemorySpace space,
                                        MemoryView view,
                                        std::uint32_t address) noexcept {
    return detail::changes_code(*core.installed_variant(), payload, space, view, address)
               ? detail::code_write_event
               : 0U;
  }

  void bind_memory(const std::shared_ptr<const NativeImage::Impl> &source,
                   const CodeVariant &target);

  void revoke_binding() noexcept {
    installed.reset();
    selection.reset();
    views.clear();
    native_call.bind({}, {});
  }

  RunResult yield(Progress progress) noexcept {
    owner_events = 0;
    state.execution = ExecutionState::yielded;
    return {.progress = progress, .execution = state.execution, .has_fault = false, .fault = {}};
  }

  [[nodiscard]] bool
  continue_after(detail::NativeExit reason, bool cache_step = false, Progress retired = {});
  void enter_idle();
  void refresh_interrupt_frame() noexcept;
  void restore_interrupt_status(const InterruptFrame &frame);
  void clear_current_interrupt();
  void return_from_interrupt();
  void observe_pipeline(Progress retired);
  void observe_cache(const detail::ControlWords &control,
                     Progress retired,
                     std::uint32_t previous_mode2);
  [[nodiscard]] bool interrupt_latched(std::uint8_t source) const noexcept;
  [[nodiscard]] bool visa_loop_blocks_interrupt() const noexcept;
  [[nodiscard]] bool interrupt_masks_allow(const InterruptRequest &request,
                                           std::uint64_t sample) const noexcept;
  [[nodiscard]] bool interrupt_ready(const InterruptRequest &request) const noexcept;
  void latch_interrupt(std::uint8_t source) noexcept;
  [[nodiscard]] bool timer_interrupt_latched() const noexcept;
  [[nodiscard]] bool timer_interrupt_on_return(bool expired) const noexcept;
  [[nodiscard]] bool needs_instruction_boundary(std::uint32_t issue_mode) const noexcept;
  [[nodiscard]] bool quiet_execution() const;
  [[nodiscard]] bool control_effects_settled() const noexcept;
  [[nodiscard]] bool latch_timer_expiry() noexcept;
  [[nodiscard]] bool clock_timer(std::uint64_t edges) noexcept;
  [[nodiscard]] bool observe_timer(const detail::ControlWords &control,
                                   Progress retired,
                                   std::uint32_t previous_count,
                                   std::uint32_t previous_period) noexcept;
  RunResult host_failure(Progress progress);
  bool enter(std::size_t index, detail::ControlWords &control);

  Memory memory;
  const ExecutionMode mode;
  State state;
  std::uint8_t owner_events{};
  bool executing{};
  const detail::ControlWords *active_control{};
  bool terminal_fault{};
  detail::NativeCall native_call;
  std::vector<detail::HostView> views;
  std::uint32_t pipeline_history{};
  std::uint64_t astat_effect{};
  std::uint64_t delayed_target{}; // Latched PC, next slot and optional loop fetch address.
  LoopPipeline loops;
  RegisterEffect interrupt_mask_effect, interrupt_latch_effect, flag_effect, interrupt_mode_effect;
  ModeMaskEffect mode_mask_effect;
  std::uint64_t lirptl_mask_effect{};
  CacheControl cache;
  detail::CoreTimer timer;

  // A binding is local to one Core and one Memory. Hold the executable
  // weakly, so replacing an image can release its code immediately.
  struct Binding {
    std::weak_ptr<const NativeImage::Impl> source;
    std::uint32_t variant{};
    detail::RegisterPointers pointers;
    std::vector<std::uint32_t> handoffs;
    bool visa{};
  };

  std::vector<Binding> bindings;
  std::shared_ptr<const NativeImage::Impl> installed;
  std::vector<std::uint32_t> owner_handoffs;

  struct UnitSelection {
    std::size_t index;
    std::uint32_t entry;
    std::uint32_t mode;
  };

  std::optional<UnitSelection> selection;
  bool has_visa{};
  std::uint32_t variant{};
  std::optional<Resume> resume;
  std::optional<PendingTransfer> transfer;
  std::vector<InterruptFrame> interrupt_frames;
  std::uint32_t interrupt_frame_guard{};
  detail::RegisterPointers pointers;
};

struct Snapshot::Impl {
  ExecutionMode mode;
  State state;
  bool yield_requested{};
  std::optional<Resume> resume;
  std::optional<PendingTransfer> transfer;
  std::uint32_t pipeline_history{};
  std::uint64_t astat_effect{};
  std::uint64_t delayed_target{};
  LoopPipeline loops;
  RegisterEffect interrupt_mask_effect, interrupt_latch_effect, flag_effect, interrupt_mode_effect;
  ModeMaskEffect mode_mask_effect;
  std::uint64_t lirptl_mask_effect{};
  CacheControl cache;
  detail::CoreTimer timer;
  std::vector<InterruptFrame> interrupt_frames;
};

Core::Core(Memory memory, ExecutionMode mode)
    : impl_(std::make_unique<Impl>(std::move(memory), mode)) {
  if (mode != ExecutionMode::strict && mode != ExecutionMode::fast_fp32) {
    throw std::invalid_argument("unknown execution mode");
  }
}

Core::~Core() = default;

std::string_view Core::compiler_identity() noexcept {
  return SHARC_COMPILER_IDENTITY;
}

std::vector<AbsoluteDataAccess> Core::absolute_data_accesses(const CodeImage &image) {
  const auto identity = detail::input_identity(image, {});
  return absolute_dm_operands(detail::decode(image, identity));
}

SemanticImage Core::lower(const CodeImage &image, const CompileOptions &options) {
  SemanticImage result;
  result.impl_ = std::make_shared<const SemanticImage::Impl>(
      SemanticImage::Impl{detail::lower_image(image, options)});
  return result;
}

SemanticImage Core::load(const CodeImage &image,
                         const CompileOptions &options,
                         std::span<const std::byte> artifact) {
  SemanticImage result;
  result.impl_ = std::make_shared<const SemanticImage::Impl>(
      SemanticImage::Impl{detail::load_image(image, options, artifact)});
  return result;
}

NativeImage Core::bind(const SemanticImage &image, const NativeSymbols &symbols) {
  if (!image.impl_) { unavailable("empty semantic image"); }
  auto bound = std::make_shared<NativeImage::Impl>();
  bound->image = image.impl_->image;
  bound->lifetime = symbols.lifetime;
  // Preserve the prepared order of masked MODE1 contexts for each entry.
  const auto &units = bound->image->units;
  for (std::size_t index = 0; index < units.size(); ++index) {
    const auto &unit = units[index];
    bound->units_by_entry[instruction_key(unit.variant, unit.entry)].push_back(index);
  }
  bound->report.identity = bound->image->identity;
  bound->text_ranges.assign(symbols.fault_map.text_ranges.begin(),
                            symbols.fault_map.text_ranges.end());
  bound->sites.assign(symbols.fault_map.sites.begin(), symbols.fault_map.sites.end());
  const auto decoded = detail::decode(bound->image->code, image.identity());
  validate_fault_map(*bound->image, bound->text_ranges, bound->sites, decoded);
  bound->absolute_data = absolute_dm_operands(decoded);
  bound->register_steps = register_steps(decoded, bound->image->code);
  bound->fixed_point_branches = fixed_point_branches(decoded);
  bound->flag_polls = fixed_flag_polls(decoded);
  for (const auto &[variant, samples] :
       detail::linear_visa_pipeline_samples(bound->image->code, decoded)) {
    for (const auto &[address, sample] : samples) {
      bound->visa_pipeline.emplace(instruction_key(variant, address), sample);
    }
  }
  for (const auto &op : decoded) {
    if (op.instruction_set == InstructionSet::visa && op.bits < detail::full_instruction_bits) {
      bound->compressed_widths.emplace(instruction_key(op.variant, op.address),
                                       op.bits / detail::short_instruction_bits);
    }
  }
  if (bound->image->options.memory_mode == CompileOptions::MemoryMode::direct) {
    if (bound->text_ranges.empty() || bound->sites.empty()) {
      detail::refuse(FaultReason::invalid_image,
                     image.identity(),
                     0,
                     0,
                     "direct image requires native fault attribution");
    }
    bound->accesses = fault_accesses(decoded);
  }
  std::map<std::string, std::uintptr_t> addresses;
  for (const auto &symbol : symbols.entries) {
    if (symbol.name.empty() || symbol.address == 0 ||
        !addresses.emplace(symbol.name, symbol.address).second) {
      detail::refuse(FaultReason::invalid_image,
                     image.identity(),
                     0,
                     0,
                     "invalid or duplicated native symbol");
    }
  }
  for (const auto &name : image.exports()) {
    const auto found = addresses.find(name);
    if (found == addresses.end()) {
      detail::refuse(
          FaultReason::invalid_image, image.identity(), 0, 0, "missing native export " + name);
    }
    if (!bound->text_ranges.empty() &&
        !std::ranges::any_of(bound->text_ranges, [&](const auto &range) {
          return found->second >= range.address && found->second - range.address < range.size;
        })) {
      detail::refuse(FaultReason::invalid_image,
                     image.identity(),
                     0,
                     0,
                     "native export outside executable text");
    }
    bound->entries.push_back(std::bit_cast<detail::NativeEntry>(found->second));
  }
  NativeImage result;
  result.impl_ = std::move(bound);
  return result;
}

NativeImage Core::compile(const CodeImage &image, const CompileOptions &options) {
  const auto start = std::chrono::steady_clock::now();
  const auto semantic = lower(image, options);
  auto compiled = detail::compile_image(*semantic.impl_->image);
  auto result = bind(semantic, compiled.symbols);
  auto report = std::make_shared<NativeImage::Impl>(*result.impl_);
  report->report.seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  report->report.native_bytes = compiled.native_bytes;
  result.impl_ = std::move(report);
  return result;
}

void Core::Impl::bind_memory(const std::shared_ptr<const NativeImage::Impl> &source,
                             const CodeVariant &target) {
  const bool reusable = target.layout.ordinary_regions &&
                        source->image->options.memory_mode == CompileOptions::MemoryMode::exact;
  if (reusable) {
    for (const auto &entry : bindings) {
      if (entry.variant != target.id || entry.source.owner_before(source) ||
          source.owner_before(entry.source)) {
        continue;
      }
      // The mapping is fixed. Its contents, including every declared
      // instruction, remain under the owner's control between installs.
      detail::validate_code_storage(*source->image, target, memory);
      pointers = entry.pointers;
      owner_handoffs = entry.handoffs;
      has_visa = entry.visa;
      return;
    }
  }
  const auto storage = detail::direct_memory(pointers, *source->image, target, memory);
  pointers[detail::io_owner_slot] = memory.io.owner;
  pointers[detail::io_read_slot] =
      memory.io.read == nullptr ? nullptr : std::bit_cast<void *>(&read_io);
  pointers[detail::io_write_slot] =
      memory.io.write == nullptr ? nullptr : std::bit_cast<void *>(&write_io);
  detail::validate_code_storage(*source->image, target, memory);
  if (source->image->options.memory_mode == CompileOptions::MemoryMode::direct) {
    views = detail::host_views(target.layout.regions, storage, memory.views());
  }
  owner_handoffs.clear();
  for (const auto address : target.owner_boundaries) {
    const auto in_span = [address](const CodeSpan &span) {
      return address >= span.address && address - span.address < detail::code_extent(span);
    };
    if (std::ranges::none_of(target.spans, in_span)) { owner_handoffs.push_back(address); }
  }
  has_visa = std::ranges::any_of(target.spans, [](const CodeSpan &span) {
    return span.instruction_set == InstructionSet::visa;
  });
  if (reusable) {
    constexpr std::size_t capacity = 64;
    if (bindings.size() == capacity) { bindings.clear(); }
    bindings.push_back({source, target.id, pointers, owner_handoffs, has_visa});
  }
}

PreparationReport Core::install(const NativeImage &image, std::uint32_t variant) {
  impl_->stopped_owner();
  if (!image.impl_) { unavailable("empty native image", impl_->state.registers.pc); }
  if (image.impl_->image->options.mode != impl_->mode) {
    detail::refuse(FaultReason::invalid_image,
                   image.impl_->image->identity,
                   variant,
                   impl_->state.registers.pc,
                   "native image uses a different numerical mode");
  }
  const auto &pending = impl_->transfer;
  if (pending && !pending->accepts(*image.impl_->image, variant)) {
    detail::refuse(FaultReason::invalid_image,
                   image.impl_->image->identity,
                   variant,
                   impl_->state.registers.pc,
                   "installation is outside the pending code transition");
  }
  const auto &variants = image.impl_->image->code.variants;
  const auto target = std::ranges::find(variants, variant, &CodeVariant::id);
  const auto &resume = impl_->resume;
  const bool matching_resume = resume && resume->identity == image.impl_->image->identity &&
                               resume->variant == variant &&
                               resume->address == impl_->state.registers.pc;
  const auto loop = target == variants.end() ? std::nullopt : target->deferred_loop;
  std::optional<Resume> deferred_resume;
  if (loop && !matching_resume) {
    const auto start = loop->start;
    if (!impl_->can_bind_deferred(*target)) {
      detail::refuse(FaultReason::invalid_image,
                     image.impl_->image->identity,
                     variant,
                     impl_->state.registers.pc,
                     "deferred loop image does not match the live continuation");
    }
    deferred_resume.emplace(Resume{.identity = image.impl_->image->identity,
                                   .variant = variant,
                                   .address = start,
                                   .entry = start});
  }
  impl_->revoke_binding();
  {
    impl_->executing = true;
    const auto release = llvm::make_scope_exit([&] { impl_->executing = false; });
    if (target == variants.end()) {
      detail::refuse(FaultReason::invalid_image,
                     image.impl_->image->identity,
                     variant,
                     0,
                     "unknown memory variant");
    }
    impl_->bind_memory(image.impl_, *target);
  }
  impl_->installed = image.impl_;
  impl_->variant = variant;
  impl_->native_call.bind(image.impl_->text_ranges, impl_->views);
  if (deferred_resume) {
    if (impl_->loops.at_deferred_arithmetic_start(impl_->state.registers)) {
      impl_->loops.enter_deferred_arithmetic(impl_->state.registers);
    }
    impl_->resume = std::move(deferred_resume);
  }
  return image.impl_->report;
}

NativeImage
Core::compile(const CodeImage &image, const CompileOptions &options, const NativeBuilder &builder) {
  if (builder.emit == nullptr || builder.finish == nullptr) {
    unavailable("incomplete native builder");
  }
  const auto start = std::chrono::steady_clock::now();
  const auto description = detail::lower_image(image, options, &builder);
  SemanticImage semantic;
  semantic.impl_ = std::make_shared<const SemanticImage::Impl>(SemanticImage::Impl{description});
  auto result = bind(semantic, builder.finish(builder.owner, description->exports));
  auto report = std::make_shared<NativeImage::Impl>(*result.impl_);
  report->report.seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  result.impl_ = std::move(report);
  return result;
}

bool Core::host_fault(std::uintptr_t address, bool writing, std::uintptr_t native_pc) noexcept {
  return detail::NativeCall::claim(address, writing, native_pc);
}

RunResult Core::run(std::uint64_t instruction_budget) {
  return impl_->execute(instruction_budget, std::numeric_limits<std::uint64_t>::max());
}

RunResult Core::run_until(std::uint64_t base_cycle_deadline) {
  const auto now = impl_->state.progress.base_cycles;
  return impl_->execute(std::numeric_limits<std::uint64_t>::max(),
                        base_cycle_deadline > now ? base_cycle_deadline - now : 0);
}

RunResult Core::run_until_before_io(std::uint64_t base_cycle_deadline) {
  return run_until_before_io(base_cycle_deadline, OwnerIoPolicy::fence_callbacks);
}

RunResult Core::run_until_before_io(std::uint64_t base_cycle_deadline, OwnerIoPolicy policy) {
  return run_until_before_io(base_cycle_deadline, policy, {});
}

RunResult Core::run_until_before_io(std::uint64_t base_cycle_deadline,
                                    OwnerIoPolicy policy,
                                    LocalCycleFence fence) {
  if (impl_->installed && !impl_->installed->image->options.owner_io_boundaries) {
    throw std::logic_error("SHARC native image lacks owner I/O boundaries");
  }
  const auto now = impl_->state.progress.base_cycles;
  const bool arithmetic = policy == OwnerIoPolicy::local_arithmetic;
  const bool local = arithmetic || policy == OwnerIoPolicy::local_callbacks;
  if (fence.advance != nullptr && impl_->installed &&
      !impl_->installed->image->options.local_cycle_fences) {
    throw std::logic_error("SHARC native image lacks local cycle fences");
  }
  if (fence.advance != nullptr &&
      (!local || fence.first <= now || fence.first > base_cycle_deadline)) {
    throw std::invalid_argument("SHARC local cycle fence outside its owner grant");
  }
  const auto execution = impl_->state.execution;
  const auto resumable =
      execution == ExecutionState::stopped || execution == ExecutionState::yielded;
  if (local && base_cycle_deadline > now && impl_->installed && resumable &&
      (!impl_->control_effects_settled() || impl_->timer.clocking())) {
    return {.progress = {}, .execution = execution, .fault = {}, .before_owner_io = true};
  }
  const auto boundaries =
      arithmetic ? detail::local_arithmetic_boundaries : detail::local_io_boundaries;
  std::optional<std::uint64_t> last_instruction;
  auto result = impl_->execute(std::numeric_limits<std::uint64_t>::max(),
                               base_cycle_deadline > now ? base_cycle_deadline - now : 0,
                               local ? boundaries : detail::all_io_boundaries,
                               local ? &last_instruction : nullptr,
                               fence.advance == nullptr ? nullptr : &fence);
  result.last_instruction_start = last_instruction;
  return result;
}

bool Core::Impl::quiet_execution() const {
  if (!installed || state.has_fault || state.execution != ExecutionState::stopped ||
      owner_events != 0 || transfer || delayed_target != 0 || loops.active() ||
      state.registers.loop_address_depth != 0 || has_stack_pointer_history() ||
      needs_instruction_boundary(state.registers.mode1) || !entry_allowed() ||
      !prepared_unit(state.registers.mode1) ||
      std::ranges::contains(installed_variant()->owner_boundaries, state.registers.pc)) {
    return false;
  }
  return control_effects_settled();
}

bool Core::Impl::control_effects_settled() const noexcept {
  const auto cycle = state.progress.base_cycles;
  return cycle >= flag_effect.deadline && cycle >= interrupt_latch_effect.deadline &&
         cycle >= interrupt_mask_effect.deadline && cycle >= interrupt_mode_effect.deadline &&
         cycle >= lirptl_mask_effect && cycle >= mode_mask_effect.latest.deadline;
}

std::uint64_t Core::foreground_prefix() const {
  const auto &self = *impl_;
  if (!self.quiet_execution()) { return 0; }
  const auto &steps = self.installed->register_steps;
  const auto key = instruction_key(self.variant, self.state.registers.pc);
  const auto found = std::ranges::partition_point(
      steps, [key](const RegisterStep &step) { return step.address < key; });
  return found != steps.end() && found->address == key && found->set == self.state.instruction_set
             ? found->prefix
             : 0;
}

unsigned int Core::fixed_point_branch_cycles() const {
  const auto &self = *impl_;
  if (!self.quiet_execution() || !self.continuing() || !self.interrupt_frames.empty()) { return 0; }
  const auto key = instruction_key(self.variant, self.state.registers.pc);
  const auto &branches = self.installed->fixed_point_branches;
  const auto entry = std::ranges::partition_point(
      branches, [key](const FixedPointBranch &branch) { return branch.address < key; });
  if (entry == branches.end() || entry->address != key ||
      entry->set != self.state.instruction_set) {
    return 0;
  }
  return entry->cycles;
}

unsigned int Core::fixed_flag_poll_cycles() const {
  const auto &self = *impl_;
  if (!self.quiet_execution() || !self.continuing() || !self.interrupt_frames.empty() ||
      self.pipeline_history != 0 || self.timer.clocking()) {
    return 0;
  }
  const auto &state = self.state;
  const auto key = instruction_key(self.variant, state.registers.pc);
  const auto &polls = self.installed->flag_polls;
  const auto found = std::ranges::partition_point(
      polls, [key](const FixedFlagPoll &poll) { return poll.entry < key; });
  if (found == polls.end() || found->entry != key || found->set != state.instruction_set ||
      std::ranges::contains(self.installed_variant()->owner_boundaries, found->branch)) {
    return 0;
  }
  constexpr std::uint32_t bit_test_flag = 1U << 18;
  const auto input = found->poll.mask;
  const auto &registers = state.registers;
  if ((registers.flags & (input | (input << 1))) != 0 ||
      ((registers.pe[0].astat | registers.pe[1].astat) & bit_test_flag) != 0) {
    return 0;
  }
  return found->poll.cycles;
}

std::optional<IoInstruction> Core::current_io_instruction() const noexcept {
  const auto *control = impl_->active_control;
  if (control == nullptr) { return {}; }
  const auto pc = (*control)[detail::io_instruction_pc];
  if (pc == 0) { return {}; }
  return IoInstruction{.base_cycle = (*control)[detail::io_instruction_clock],
                       .pc = static_cast<std::uint32_t>(pc - 1),
                       .variant = impl_->variant};
}

void Core::request_yield() noexcept {
  impl_->owner_events |= detail::owner_yield_event;
}

std::optional<std::uint64_t> Core::timer_expiry_in() const noexcept {
  const auto &registers = impl_->state.registers;
  return impl_->timer.expiry_in(registers.tcount, registers.tperiod);
}

std::optional<unsigned> Core::timer_output_clocks() const noexcept {
  return impl_->timer.pulse_clocks();
}

void Core::clock_core_timer(std::uint64_t edges) {
  impl_->stopped_owner();
  static_cast<void>(impl_->clock_timer(edges));
}

std::uint32_t Core::flag_outputs() const noexcept {
  const auto &state = impl_->state;
  const auto value =
      impl_->flag_effect.value(state.progress.base_cycles, flag_drivers(state.registers));
  return value & (detail::flag_direction_mask | (value >> 1));
}

bool Core::interrupt_latched(std::uint8_t source) const noexcept {
  return impl_->interrupt_latched(source);
}

bool Core::Impl::interrupt_latched(std::uint8_t source) const noexcept {
  if (source == reserved_interrupt_source || source >= detail::interrupt_source_count) {
    return false;
  }
  const auto &registers = state.registers;
  const auto line = interrupt_line(source);
  const auto irptl = interrupt_latch_effect.value(state.progress.base_cycles, registers.irptl);
  return !line.in_service(registers) && line.latched(registers, irptl);
}

void Core::latch_interrupt(std::uint8_t source) {
  impl_->stopped_owner();
  constexpr unsigned first_maskable = 2;
  if (source < first_maskable || source == reserved_interrupt_source ||
      source >= detail::interrupt_source_count) {
    throw std::invalid_argument("SHARC interrupt is not a maskable source");
  }
  impl_->latch_interrupt(source);
}

void Core::Impl::latch_interrupt(std::uint8_t source) noexcept {
  auto &registers = state.registers;
  const auto line = interrupt_line(source);
  if (line.in_service(registers)) { return; }
  if (line.extended) {
    registers.lirptl |= line.latch;
  } else {
    registers.irptl |= line.latch;
    // The owner event follows the retiring software write in both views.
    interrupt_latch_effect.previous |= line.latch;
  }
}

bool Core::wake_delayed_idle(std::uint8_t source) {
  impl_->stopped_owner();
  auto &state = impl_->state;
  auto &registers = state.registers;
  constexpr auto phase_mask = detail::before_first_delay_slot | detail::before_second_delay_slot |
                              detail::delayed_fetch_live;
  const auto pending = impl_->delayed_target;
  auto &resume = impl_->resume;
  if (source != p1i_source || state.execution != ExecutionState::sleeping ||
      (pending & phase_mask) != detail::before_first_delay_slot || !impl_->installed || !resume ||
      !impl_->continuing() || !impl_->interrupt_frames.empty() || !interrupt_latched(source)) {
    return false;
  }
  const auto now = state.progress.base_cycles;
  const auto mask = impl_->interrupt_mask_effect.value(now, registers.imask);
  const auto mode = impl_->interrupt_mode_effect.value(now, registers.mode1);
  if ((mode & interrupt_enable) == 0 || !interrupt_line(source).enabled(registers, mask)) {
    return false;
  }
  // IDLE has retired. Wake advances to the retained second slot; service
  // waits for that instruction and the branch redirect.
  const auto target = static_cast<std::uint32_t>(pending) & detail::maximum_pc;
  impl_->delayed_target = target | detail::before_second_delay_slot;
  registers.pc = (registers.pc + 1) & detail::maximum_pc;
  resume->address = registers.pc;
  registers.daddr = target;
  registers.faddr = (target + detail::loop_decode_distance) & detail::maximum_pc;
  state.execution = ExecutionState::stopped;
  return true;
}

bool Core::interrupt_masked(const InterruptRequest &request) const noexcept {
  const auto &self = *impl_;
  const auto source = request.source;
  if (!maskable_interrupt(source) || self.executing || !self.installed || self.state.has_fault ||
      self.delayed_target != 0 || !self.control_effects_settled()) {
    return false;
  }
  // P1I at a deferred loop entry can use the preceding clock's mask sample.
  if (source == p1i_source && self.loops.at_deferred_arithmetic_start(self.state.registers)) {
    return false;
  }
  return !self.interrupt_masks_allow(request, self.state.progress.base_cycles);
}

bool Core::interrupt_ready(const InterruptRequest &request) const noexcept {
  return impl_->interrupt_ready(request);
}

bool Core::Impl::visa_loop_blocks_interrupt() const noexcept {
  if (state.instruction_set != InstructionSet::visa) { return false; }
  const auto &registers = state.registers;
  const auto depth = registers.loop_address_depth;
  if (depth == 0) { return loops.active(); }
  constexpr auto counted_long = 0xef000000U;
  constexpr auto units = detail::fetch_address_units(InstructionSet::visa);
  const auto loop = registers.loop_address_stack.front();
  const auto frame = loops.frames.front();
  const auto pc_slot = frame & detail::loop_pc_index_mask;
  if (depth != 1 || registers.loop_counter_depth != 1 ||
      (frame & ~detail::loop_pc_index_mask) != detail::loop_frame_live ||
      (loop & ~detail::maximum_pc) != counted_long || pc_slot + 1 != registers.pc_stack_pointer ||
      has_stack_pointer_history() || loops.retarget != 0 || loops.has_pending_effects()) {
    return true;
  }
  const auto first = registers.pc_stack[pc_slot];
  const auto last = loop & detail::maximum_pc;
  const auto pc = registers.pc;
  // A linear full-width prefix has the nominal parcel stride through Fetch1.
  // A loop setup or endpoint already in that pipeline needs its own timing.
  if (pc <= first || last < pc || last - pc <= units * detail::loop_fetch_distance ||
      (last - first) % units != 0 || (pc - first) % units != 0) {
    return true;
  }
  const auto packets = 1 + ((last - first) / units);
  const auto &steps = installed->register_steps;
  const auto key = instruction_key(variant, first);
  const auto begin = std::ranges::partition_point(
      steps, [key](const RegisterStep &step) { return step.address < key; });
  if (begin == steps.end() || begin->address != key || begin->prefix < packets) { return true; }
  return !std::ranges::all_of(std::span(begin, packets), [](const RegisterStep &step) {
    return step.set == InstructionSet::visa && step.width == units;
  });
}

bool Core::Impl::interrupt_masks_allow(const InterruptRequest &request,
                                       std::uint64_t sample) const noexcept {
  const auto &registers = state.registers;
  const auto source = request.source;
  const auto imask = interrupt_mask_effect.value(sample, registers.imask);
  const auto mode1 = interrupt_mode_effect.value(sample, registers.mode1);
  if ((mode1 & interrupt_enable) == 0 || !interrupt_line(source).enabled(registers, imask)) {
    return false;
  }
  const auto limit = (mode1 & nesting_enable) != 0 ? static_cast<unsigned>(source) + 1
                                                   : detail::interrupt_source_count;
  for (unsigned active = 0; active < limit; ++active) {
    if (interrupt_line(active).in_service(registers)) { return false; }
  }
  return true;
}

bool Core::Impl::interrupt_ready(const InterruptRequest &request) const noexcept {
  const auto &registers = state.registers;
  const bool p1i_at_deferred_start = request.source == p1i_source && interrupt_frames.empty() &&
                                     loops.at_deferred_arithmetic_start(registers) &&
                                     interrupt_latched(p1i_source);
  // The deferred branch reaches its start after a refill clock. Sample P1I
  // at the end of the retained slot, before that clock settles its IMASK write.
  const auto now = state.progress.base_cycles;
  const auto sample = p1i_at_deferred_start && now != 0 ? now - 1 : now;
  if (executing || !installed || state.has_fault || visa_loop_blocks_interrupt() ||
      sample < lirptl_mask_effect || delayed_target != 0 ||
      loops.blocks_interrupt_at_setup(registers, p1i_at_deferred_start) ||
      state.progress.base_cycles < loops.interrupt_deadline || transfer ||
      !maskable_interrupt(request.source) || !interrupt_masks_allow(request, sample) ||
      pc_depth_after_pending_write(registers, pipeline_history) >= Registers::pc_stack_capacity ||
      (saves_interrupt_status(request.source) &&
       registers.status_depth >= registers.status_stack.size()) ||
      !declared_interrupt(request) || instruction_set_at(request.vector) != InstructionSet::isa ||
      !entry_allowed()) {
    return false;
  }
  if (!interrupt_frames.empty() &&
      interrupt_frames.back().entry_instruction == state.progress.instructions) {
    return false; // The first instruction of the current vector must retire.
  }
  return true;
}

void Core::interrupt(const InterruptRequest &request) {
  impl_->stopped_owner();
  if (!impl_->installed) { unavailable("interrupt requires an installed image", request.vector); }
  if (!impl_->declared_interrupt(request)) {
    detail::refuse(FaultReason::undeclared_entry,
                   impl_->installed->image->identity,
                   impl_->variant,
                   request.vector,
                   "interrupt source and vector are not declared together");
  }
  if (!interrupt_ready(request)) {
    throw std::invalid_argument("SHARC interrupt is not eligible at this boundary");
  }
  auto &state = impl_->state;
  auto &registers = state.registers;
  if ((impl_->pipeline_history & detail::pending_pc_stack_mask) != 0) {
    registers.pc_stack_pointer = pc_depth_after_pending_write(registers, impl_->pipeline_history);
    if (registers.pc_stack_pointer == Registers::pc_stack_capacity - 1) {
      registers.irptl |= stack_overflow_interrupt;
    }
  }
  const auto next_depth = static_cast<std::uint8_t>(registers.pc_stack_pointer + 1);
  const auto &continuation = impl_->resume;
  auto from = impl_->continuing() && continuation
                  ? *continuation
                  : Resume{.identity = impl_->installed->image->identity,
                           .variant = impl_->variant,
                           .address = registers.pc,
                           .entry = registers.pc};
  impl_->interrupt_frames.push_back({.resume = std::move(from),
                                     .loops = impl_->loops,
                                     .instruction_set = state.instruction_set,
                                     .entry_instruction = state.progress.instructions,
                                     .source = request.source,
                                     .pc_depth = next_depth});
  impl_->clear_continuation();
  impl_->refresh_interrupt_frame();

  registers.pc_stack[registers.pc_stack_pointer] = registers.pc | detail::pc_sequencer_tag;
  registers.pc_stack_pointer = next_depth;
  registers.pe[0].stky &= ~(pc_stack_full | pc_stack_empty);
  if (next_depth == Registers::pc_stack_capacity) { registers.pe[0].stky |= pc_stack_full; }
  if (next_depth == Registers::pc_stack_capacity - 1) {
    registers.irptl |= stack_overflow_interrupt;
  }
  if (saves_interrupt_status(request.source)) {
    registers.status_stack[registers.status_depth++] = {.mode1 = registers.mode1,
                                                        .astat_x = registers.pe[0].astat,
                                                        .astat_y = registers.pe[1].astat};
    const auto mask = impl_->mode_mask_effect.value(state.progress.base_cycles, registers.mmask);
    registers.mode1 &= ~mask;
    registers.pe[0].stky &= ~status_stack_empty;
  }
  interrupt_line(request.source).set_service(registers, true);
  clear_in_service_latches(registers);
  state.instruction_set = InstructionSet::isa;
  registers.pc = request.vector;
  registers.daddr = (request.vector + detail::loop_decode_distance) & detail::maximum_pc;
  registers.faddr = (request.vector + detail::loop_fetch_distance) & detail::maximum_pc;
  registers.emuclk += vector_refill_cycles;
  state.progress.base_cycles += vector_refill_cycles;
  static_cast<void>(impl_->clock_timer(vector_refill_cycles));
  state.execution = ExecutionState::stopped;
}

void Core::reset(std::uint32_t address, InstructionSet instruction_set) {
  impl_->stopped_owner();
  if (address > detail::maximum_pc) {
    throw std::invalid_argument("reset address exceeds 24 bits");
  }
  if (instruction_set != InstructionSet::isa && instruction_set != InstructionSet::visa) {
    throw std::invalid_argument("unknown reset instruction set");
  }

  constexpr std::uint32_t mode2_reset = 0x42000000;
  constexpr std::uint32_t sticky_reset = 0x05400000;
  constexpr std::uint32_t interrupt_mask_reset = 0x00000003;
  constexpr std::uint32_t interrupt_mode_mask_reset = 0x00200000;
  auto &state = impl_->state;
  auto &registers = state.registers;
  // The consumer supplies the restart address. Fetch and Decode start empty.
  registers.pc = registers.faddr = registers.daddr = address;
  registers.pc_stack_pointer = registers.loop_address_depth = registers.loop_counter_depth = 0;
  registers.status_depth = 0;
  for (auto &pe : registers.pe) {
    pe.astat = 0;
    pe.stky = sticky_reset;
  }
  registers.mode1 = 0;
  registers.mode2 = mode2_reset;
  registers.mmask = interrupt_mode_mask_reset;
  registers.flags &= detail::flag_level_mask;
  registers.flag_latches = 0;
  registers.irptl = registers.imaskp = registers.lirptl = 0;
  registers.imask = interrupt_mask_reset;
  registers.ustat = {};
  impl_->interrupt_mask_effect = {};
  impl_->interrupt_latch_effect = {};
  impl_->flag_effect = {};
  impl_->interrupt_mode_effect = {};
  impl_->mode_mask_effect = {};
  impl_->lirptl_mask_effect = 0;
  impl_->cache = {.allocation_controls = mode2_reset & detail::cache_allocation_controls};
  impl_->timer = {};

  state.instruction_set = instruction_set;
  state.execution = ExecutionState::stopped;
  state.has_fault = false;
  state.fault = {};
  impl_->owner_events = 0;
  impl_->clear_continuation();
  impl_->transfer.reset();
  impl_->interrupt_frames.clear();
  impl_->refresh_interrupt_frame();
}

void Core::resume_from_stop() {
  impl_->stopped_owner();
  unavailable("SHARC IDLE requires interrupt vector entry", impl_->state.registers.pc);
}

void Core::set_memory(Memory memory) {
  impl_->stopped_owner();
  impl_->bindings.clear();
  impl_->memory = std::move(memory);
  impl_->revoke_binding();
}

Registers Core::registers() const {
  return impl_->state.registers;
}

void Core::set_registers(const Registers &registers) {
  impl_->stopped_owner();
  if (impl_->transfer) {
    throw std::logic_error("cannot replace registers during a pending code transition");
  }
  constexpr unsigned data_bits = 40;
  constexpr unsigned maximum_fifo_pointer = 0x7f;
  constexpr unsigned pc_stack_bits = 26;
  constexpr unsigned overflowed_pc_stack_pointer = 31;
  for (const auto &pe : registers.pe) {
    for (const auto &bank : pe.data) {
      for (const auto value : bank) {
        if (value >> data_bits != 0) {
          throw std::invalid_argument("data register exceeds 40 bits");
        }
      }
    }
    if (pe.bit_fifo_write_pointer > maximum_fifo_pointer) {
      throw std::invalid_argument("bit FIFO write pointer exceeds 7 bits");
    }
  }
  if (registers.pc > detail::maximum_pc || registers.faddr > detail::maximum_pc ||
      registers.daddr > detail::maximum_pc ||
      registers.pc_stack_pointer > overflowed_pc_stack_pointer ||
      registers.loop_address_depth > 6 || registers.loop_counter_depth > 6 ||
      registers.status_depth > Registers::status_stack_capacity ||
      (registers.flag_latches & detail::flag_direction_mask) != 0) {
    throw std::invalid_argument("register address, stack pointer or FLAGS latch out of range");
  }
  for (const auto frame : registers.pc_stack) {
    if (frame >> pc_stack_bits != 0) {
      throw std::invalid_argument("PC stack entry exceeds 26 bits");
    }
  }
  impl_->replace_registers(registers);
}

const State &Core::state() const noexcept {
  return impl_->state;
}

InstructionCacheState Core::instruction_cache() const noexcept {
  const auto &cache = impl_->cache;
  const auto now = impl_->state.progress.base_cycles;
  const bool settled = cache.invalidate_at != 0 && cache.invalidate_at <= now;
  return {.known_empty = settled || !cache.may_contain_entries,
          .invalidation_pending = cache.invalidate_at > now};
}

Snapshot Core::save() const {
  impl_->stopped_owner();
  Snapshot snapshot;
  snapshot.impl_ = std::make_shared<const Snapshot::Impl>(
      Snapshot::Impl{.mode = impl_->mode,
                     .state = impl_->state,
                     .yield_requested = (impl_->owner_events & detail::owner_yield_event) != 0,
                     .resume = impl_->resume,
                     .transfer = impl_->transfer,
                     .pipeline_history = impl_->pipeline_history,
                     .astat_effect = impl_->astat_effect,
                     .delayed_target = impl_->delayed_target,
                     .loops = impl_->loops,
                     .interrupt_mask_effect = impl_->interrupt_mask_effect,
                     .interrupt_latch_effect = impl_->interrupt_latch_effect,
                     .flag_effect = impl_->flag_effect,
                     .interrupt_mode_effect = impl_->interrupt_mode_effect,
                     .mode_mask_effect = impl_->mode_mask_effect,
                     .lirptl_mask_effect = impl_->lirptl_mask_effect,
                     .cache = impl_->cache,
                     .timer = impl_->timer,
                     .interrupt_frames = impl_->interrupt_frames});
  return snapshot;
}

void Core::restore(const Snapshot &snapshot) {
  impl_->stopped_owner();
  if (!snapshot.impl_ || snapshot.impl_->mode != impl_->mode) {
    throw std::invalid_argument("empty snapshot or incompatible numerical mode");
  }
  auto restored = *snapshot.impl_;
  impl_->state = std::move(restored.state);
  impl_->owner_events = restored.yield_requested ? detail::owner_yield_event : 0;
  impl_->resume = std::move(restored.resume);
  impl_->transfer = std::move(restored.transfer);
  impl_->pipeline_history = restored.pipeline_history;
  impl_->astat_effect = restored.astat_effect;
  impl_->delayed_target = restored.delayed_target;
  impl_->loops = restored.loops;
  impl_->interrupt_mask_effect = restored.interrupt_mask_effect;
  impl_->interrupt_latch_effect = restored.interrupt_latch_effect;
  impl_->flag_effect = restored.flag_effect;
  impl_->interrupt_mode_effect = restored.interrupt_mode_effect;
  impl_->mode_mask_effect = restored.mode_mask_effect;
  impl_->lirptl_mask_effect = restored.lirptl_mask_effect;
  impl_->cache = restored.cache;
  impl_->timer = restored.timer;
  impl_->interrupt_frames = std::move(restored.interrupt_frames);
  impl_->refresh_interrupt_frame();
}

void Core::Impl::refresh_interrupt_frame() noexcept {
  interrupt_frame_guard = 0;
  if (!interrupt_frames.empty()) {
    const auto &frame = interrupt_frames.back();
    const auto status = saves_interrupt_status(frame.source) ? detail::interrupt_status_frame : 0U;
    interrupt_frame_guard =
        frame.pc_depth | (frame.reduced ? detail::interrupt_reduced_frame : status);
  }
}

void Core::Impl::restore_interrupt_status(const InterruptFrame &frame) {
  auto &registers = state.registers;
  if (!frame.reduced && saves_interrupt_status(frame.source)) {
    const auto &status = registers.status_stack[--registers.status_depth];
    registers.mode1 = status.mode1;
    registers.pe[0].astat = status.astat_x;
    registers.pe[1].astat = status.astat_y;
    if (registers.status_depth == 0) { registers.pe[0].stky |= status_stack_empty; }
  }
}

void Core::Impl::clear_current_interrupt() {
  auto &frame = interrupt_frames.back();
  interrupt_line(frame.source).set_service(state.registers, false);
  restore_interrupt_status(frame);
  frame.reduced = true;
  refresh_interrupt_frame();
}

void Core::Impl::return_from_interrupt() {
  auto &registers = state.registers;
  auto &frame = interrupt_frames.back();
  restore_interrupt_status(frame);
  if (frame.resume.address == registers.pc) { state.instruction_set = frame.instruction_set; }
  resume = std::move(frame.resume);
  frame.loops.interrupt_deadline =
      std::max(frame.loops.interrupt_deadline, loops.interrupt_deadline);
  loops = frame.loops;
  observe_loop_pipeline(registers, detail::fetch_address_units(state.instruction_set));
  interrupt_frames.pop_back();
  refresh_interrupt_frame();
}

bool Core::Impl::enter(std::size_t index, detail::ControlWords &control) {
  executing = true;
  active_control = &control;
  const auto release = llvm::make_scope_exit([&] {
    active_control = nullptr;
    executing = false;
  });
  if (views.empty()) {
    installed->entries[index](pointers.data(), control.data());
    return true;
  }
  return native_call.invoke(installed->entries[index], pointers.data(), control.data());
}

void Core::Impl::observe_pipeline(Progress retired) {
  if (retired.instructions == 0) { return; }
  auto &registers = state.registers;
  if (has_visa) {
    state.instruction_set = instruction_set_at(registers.pc).value_or(state.instruction_set);
  }
  const auto units = detail::fetch_address_units(state.instruction_set);
  if (state.instruction_set == InstructionSet::visa) {
    const auto sample = installed->visa_pipeline.find(instruction_key(variant, registers.pc));
    if (sample != installed->visa_pipeline.end()) {
      registers.daddr = sample->second.decode;
      registers.faddr = sample->second.fetch1;
    } else {
      registers.daddr = (registers.pc + units * detail::loop_decode_distance) & detail::maximum_pc;
      registers.faddr = (registers.pc + units * detail::loop_fetch_distance) & detail::maximum_pc;
    }
  }
  if (!interrupt_frames.empty()) { clear_in_service_latches(registers); }
  if (delayed_target == 0) {
    if (registers.loop_address_depth != 0 || loops.refill != 0 ||
        loops.short_loop[detail::short_addresses] != 0) {
      observe_loop_pipeline(registers, units);
    }
    return;
  }
  const auto target = static_cast<std::uint32_t>(delayed_target) & detail::maximum_pc;
  const bool first = (delayed_target & detail::before_first_delay_slot) != 0;
  const auto buffered = static_cast<std::uint32_t>(delayed_target >> detail::delayed_fetch_shift);
  const auto fetch_units =
      detail::fetch_address_units(instruction_set_at(target).value_or(state.instruction_set));
  registers.faddr = (delayed_target & detail::delayed_fetch_live) != 0
                        ? buffered
                        : (target + fetch_units * (first ? 1U : 2U)) & detail::maximum_pc;
  const auto fallthrough = (delayed_target & detail::delayed_visa_resume_live) != 0
                               ? buffered
                               : (registers.pc + 2) & detail::maximum_pc;
  registers.daddr = first ? fallthrough : target;
}

void Core::Impl::enter_idle() {
  auto &registers = state.registers;
  if (delayed_target == 0 && registers.loop_address_depth == 0 && !loops.active()) {
    // IDLE leaves its successor in Decode and stops Fetch1 two words later.
    registers.daddr = registers.pc;
    registers.faddr = (registers.pc + detail::loop_decode_distance) & detail::maximum_pc;
  }
  state.execution = ExecutionState::sleeping;
}

bool Core::Impl::continue_after(detail::NativeExit reason, bool cache_step, Progress retired) {
  switch (reason) {
    case detail::NativeExit::bound: return cache_step && retired.instructions != 0;
    case detail::NativeExit::cache_flush:
    case detail::NativeExit::mode_transition: return true;
    case detail::NativeExit::interrupt_return:
      interrupt_line(interrupt_frames.back().source).set_service(state.registers, false);
      [[fallthrough]];
    case detail::NativeExit::interrupt_return_redirect:
    case detail::NativeExit::reduced_interrupt_return: return_from_interrupt(); return true;
    case detail::NativeExit::interrupt_return_slots:
      interrupt_line(interrupt_frames.back().source).set_service(state.registers, false);
      return true;
    case detail::NativeExit::interrupt_clear: clear_current_interrupt(); return true;
    case detail::NativeExit::interrupt_clear_indirect: clear_current_interrupt(); [[fallthrough]];
    case detail::NativeExit::indirect:
    case detail::NativeExit::returned:
      if (resume && has_stack_pointer_history() && declared_root()) {
        resume->entry = resume->address;
      } else {
        resume.reset();
      }
      return true;
    case detail::NativeExit::sleeping: enter_idle(); return false;
    default: return false;
  }
}

std::optional<RunResult> Core::Impl::open_run(bool has_budget) {
  if (state.has_fault) {
    return RunResult{
        .progress = {}, .execution = state.execution, .has_fault = true, .fault = state.fault};
  }
  if (state.execution == ExecutionState::sleeping) {
    return RunResult{.progress = {}, .execution = state.execution, .has_fault = false, .fault = {}};
  }
  if (transfer) {
    if (!has_budget || !installed || !transfer->accepts(*installed->image, variant)) {
      return RunResult{.progress = {},
                       .execution = ExecutionState::code_transfer,
                       .has_fault = false,
                       .fault = {}};
    }
    const auto pc = state.registers.pc;
    state.instruction_set = instruction_set_at(pc).value_or(state.instruction_set);
    if (!transfer->preserve_resume) {
      resume =
          Resume{.identity = transfer->identity, .variant = variant, .address = pc, .entry = pc};
    }
    transfer.reset();
  }
  if (!installed) {
    return fail(FaultReason::unprepared, "execution requires an installed native image");
  }
  if (const auto set = instruction_set_at(state.registers.pc);
      set && *set != state.instruction_set) {
    return fail(FaultReason::unsupported_feature, "PC instruction set differs from the image");
  }
  return std::nullopt;
}

const CodeTransition *Core::Impl::transfer_target(bool allow_resident_destination) const {
  const auto pc = state.registers.pc;
  const auto &transitions = installed->image->code.transitions;
  const auto edge = std::ranges::find_if(transitions, [&](const auto &candidate) {
    return candidate.from_variant == variant && candidate.address == pc;
  });
  if (edge == transitions.end()) { return nullptr; }
  if (allow_resident_destination) { return &*edge; }
  const auto resident = std::ranges::any_of(installed_variant()->spans, [&](const CodeSpan &span) {
    return pc >= span.address && pc - span.address < detail::code_extent(span);
  });
  return resident ? nullptr : &*edge;
}

bool Core::Impl::accepts_delay(std::uint32_t target) const {
  if (delayed_target == 0) { return true; }
  if (state.instruction_set == InstructionSet::visa) { return false; }
  const auto slot = (delayed_target & detail::before_second_delay_slot) != 0 ? 2U : 1U;
  const auto origin = (state.registers.pc - slot) & detail::maximum_pc;
  const auto word = declared_isa_word(*installed_variant(), origin);
  const auto &variants = installed->image->code.variants;
  const auto destination = std::ranges::find(variants, target, &CodeVariant::id);
  return word.has_value() && declared_isa_word(*destination, origin) == word;
}

bool Core::Impl::accepts_loop(std::uint32_t target) const {
  return loops.retarget == 0 &&
         std::ranges::any_of(installed->image->loop_handoffs, [&](const auto &edge) {
           return edge.from == variant && edge.to == target && edge.address == state.registers.pc;
         });
}

RunResult Core::Impl::start_transfer(const CodeTransition &edge, Progress progress) {
  auto targets = edge.to_variants;
  const auto live_loop = loops.active();
  std::erase_if(targets, [&](std::uint32_t target) {
    return !accepts_delay(target) || (live_loop && !accepts_loop(target));
  });
  if (targets.empty()) {
    auto result = fail(FaultReason::unsupported_feature,
                       "code transition has no compatible delay or hardware-loop continuation");
    result.progress = progress;
    return result;
  }
  transfer = PendingTransfer{.identity = installed->image->identity, .targets = std::move(targets)};
  state.execution = ExecutionState::code_transfer;
  return {.progress = progress, .execution = state.execution, .has_fault = false, .fault = {}};
}

bool Core::Impl::reduced_return_requires_transfer() const {
  const auto &saved = interrupt_frames.back().resume;
  return saved.variant != variant || saved.identity != installed->image->identity;
}

RunResult Core::Impl::transfer_reduced_return(Progress progress) {
  const auto *edge = transfer_target(true);
  return_from_interrupt();
  if (!resume || edge == nullptr || resume->address != state.registers.pc ||
      resume->identity != installed->image->identity ||
      !std::ranges::contains(edge->to_variants, resume->variant)) {
    auto result = fail(FaultReason::undeclared_entry,
                       "Reduced interrupt return has no transfer to its saved variant");
    result.progress = progress;
    return result;
  }
  transfer = PendingTransfer{
      .identity = resume->identity, .targets = {resume->variant}, .preserve_resume = true};
  state.execution = ExecutionState::code_transfer;
  return {.progress = progress, .execution = state.execution, .has_fault = false, .fault = {}};
}

RunResult Core::Impl::stop_after_code_write(const detail::ControlWords &control,
                                            Progress progress) {
  owner_events &= detail::owner_yield_event;
  const auto revoke = llvm::make_scope_exit([&] { revoke_binding(); });
  const auto reason = static_cast<detail::NativeExit>(control[detail::exit_reason]);
  if (reason != detail::NativeExit::undeclared) {
    if (auto result = native_failure(control, progress)) { return std::move(*result); }
  }
  if (reason == detail::NativeExit::reduced_interrupt_return &&
      reduced_return_requires_transfer()) {
    return transfer_reduced_return(progress);
  }
  (void)continue_after(reason);
  if (const auto *edge = transfer_target(true)) { return start_transfer(*edge, progress); }
  auto result =
      fail(FaultReason::unsupported_feature, "code changed without a declared transition");
  result.progress = progress;
  return result;
}

std::optional<RunResult> Core::Impl::native_stop(const detail::ControlWords &control,
                                                 Progress progress) {
  if ((owner_events & detail::code_write_event) != 0) {
    return stop_after_code_write(control, progress);
  }
  const auto reason = static_cast<detail::NativeExit>(control[detail::exit_reason]);
  switch (reason) {
    case detail::NativeExit::owner_io: return yield_owner_boundary(progress);
    case detail::NativeExit::bound:
    case detail::NativeExit::cache_flush:
    case detail::NativeExit::mode_transition:
    case detail::NativeExit::undeclared:
    case detail::NativeExit::indirect:
    case detail::NativeExit::returned:
    case detail::NativeExit::interrupt_clear:
    case detail::NativeExit::interrupt_clear_indirect:
      if (control[detail::retired_instructions] != 0) {
        if (const auto *edge = transfer_target(false)) {
          if (reason == detail::NativeExit::interrupt_clear ||
              reason == detail::NativeExit::interrupt_clear_indirect) {
            clear_current_interrupt();
          }
          return start_transfer(*edge, progress);
        }
      }
      break;
    case detail::NativeExit::reduced_interrupt_return:
      if (reduced_return_requires_transfer()) { return transfer_reduced_return(progress); }
      break;
    default: break;
  }
  if (reason == detail::NativeExit::undeclared && owner_handoff(control)) {
    return yield_owner_boundary(progress);
  }
  if (const auto failure = native_failure(control, progress)) { return failure; }
  if (reason == detail::NativeExit::sleeping || !owner_handoff(control)) { return {}; }
  static_cast<void>(continue_after(reason));
  return yield_owner_boundary(progress);
}

void Core::Impl::observe_cache(const detail::ControlWords &control,
                               Progress retired,
                               std::uint32_t previous_mode2) {
  if (retired.instructions != 0) {
    cache.follower = CacheFollower::unrestricted;
    // The instruction immediately after a CAFRZ change still observes
    // the old fetch policy. A second write in that slot takes its own delay.
    const auto events = detail::cache_mode_event | detail::cache_freeze_event;
    if (cache.freeze_pending || (owner_events & events) != 0) {
      const auto mode2 = state.registers.mode2;
      const auto frozen = (owner_events & detail::cache_freeze_event) != 0;
      const auto freeze = (frozen ? previous_mode2 : mode2) & detail::cache_freeze;
      cache.allocation_controls = (mode2 & detail::cache_disable) | freeze;
      cache.freeze_pending = frozen;
    }
  }
  if ((owner_events & detail::cache_mode_event) != 0) {
    cache.follower = CacheFollower::mode_change;
  }
  owner_events &=
      static_cast<std::uint8_t>(~(detail::cache_mode_event | detail::cache_freeze_event));
  const auto now = state.progress.base_cycles;
  if (cache.invalidate_at != 0 && cache.invalidate_at <= now) {
    cache.may_contain_entries = false;
    cache.invalidate_at = 0;
  }
  cache.may_contain_entries |= control[detail::cache_possible_fill] != 0;
  const auto latency = control[detail::cache_flush_latency];
  if (latency != 0) {
    cache.invalidate_at = now + std::min(latency, std::numeric_limits<std::uint64_t>::max() - now);
    cache.follower = CacheFollower::flush;
  }
}

bool Core::Impl::latch_timer_expiry() noexcept {
  auto &registers = state.registers;
  const auto previous = registers.irptl;
  latch_interrupt(detail::timer_high);
  latch_interrupt(detail::timer_low);
  return previous != registers.irptl;
}

bool Core::Impl::timer_interrupt_latched() const noexcept {
  constexpr auto timer_latches =
      interrupt_line(detail::timer_high).latch | interrupt_line(detail::timer_low).latch;
  const auto &registers = state.registers;
  const auto sampled = interrupt_latch_effect.value(state.progress.base_cycles, registers.irptl);
  return (sampled & timer_latches & ~registers.imaskp) != 0;
}

bool Core::Impl::timer_interrupt_on_return(bool expired) const noexcept {
  if (state.execution == ExecutionState::sleeping) { return false; }
  if (expired) { return true; }
  if (!timer_interrupt_latched()) { return false; }
  return std::ranges::any_of(installed_variant()->interrupt_vectors, [&](const auto &request) {
    return (request.source == detail::timer_high || request.source == detail::timer_low) &&
           interrupt_latched(request.source) && interrupt_ready(request);
  });
}

bool Core::Impl::needs_instruction_boundary(std::uint32_t issue_mode) const noexcept {
  return issue_mode != state.registers.mode1 || cache.needs_step(state.progress.base_cycles) ||
         timer.clocking() || timer_interrupt_latched();
}

bool Core::Impl::clock_timer(std::uint64_t edges) noexcept {
  auto &registers = state.registers;
  return timer.clock(edges, registers.tcount, registers.tperiod) && latch_timer_expiry();
}

bool Core::Impl::observe_timer(const detail::ControlWords &control,
                               Progress retired,
                               std::uint32_t previous_count,
                               std::uint32_t previous_period) noexcept {
  auto &registers = state.registers;
  bool expired = false;
  if ((timer.clocking() || timer.pulse_clocks()) && retired.base_cycles != 0) {
    if (control[detail::timer_count_written] != 0) {
      // The retiring TCOUNT write takes priority at the last edge.
      expired = timer.clock(retired.base_cycles - 1, previous_count, previous_period);
      timer.write_count_at_edge();
    } else {
      expired = timer.clock(retired.base_cycles, registers.tcount, previous_period);
    }
  }
  if ((owner_events & detail::timer_mode_event) != 0) {
    timer.program_enable((registers.mode2 & detail::timer_enable) != 0);
    owner_events &= static_cast<std::uint8_t>(~detail::timer_mode_event);
  }
  return expired && latch_timer_expiry();
}

namespace {

void observe_last_instruction(const detail::ControlWords &control,
                              Progress progress,
                              Progress retired,
                              std::optional<std::uint64_t> *last_instruction) {
  if (last_instruction == nullptr || retired.instructions == 0) { return; }
  const auto start = control[detail::last_instruction_start];
  if (start == 0 || start > retired.base_cycles) {
    last_instruction->reset();
    return;
  }
  *last_instruction = progress.base_cycles + (start - 1);
}

class CycleAdmission {
public:
  CycleAdmission(std::uint64_t now, std::uint64_t cycles, const LocalCycleFence *fence)
      : limit_(cycles), stop_(fence == nullptr ? cycles : fence->first - now), fence_(fence) {}

  [[nodiscard]] std::uint64_t remaining(std::uint64_t elapsed) const {
    return stop_ - std::min(stop_, elapsed);
  }

  void prepare(detail::ControlWords &control,
               std::uint64_t elapsed,
               const Registers &registers,
               bool single_step) const {
    control[detail::cycle_budget] = remaining(elapsed);
    if (fence_ == nullptr || single_step) { return; }
    control[detail::local_cycle_callback] = reinterpret_cast<std::uintptr_t>(fence_->advance);
    control[detail::local_cycle_context] = reinterpret_cast<std::uintptr_t>(fence_->context);
    control[detail::local_cycle_limit] = limit_ - elapsed;
    control[detail::local_cycle_irq_latch] = registers.irptl;
  }

  void observe(const detail::ControlWords &control, std::uint64_t elapsed) {
    if (fence_ != nullptr) { stop_ = elapsed + control[detail::cycle_budget]; }
  }

private:
  std::uint64_t limit_, stop_;
  const LocalCycleFence *fence_;
};

} // namespace

RunResult Core::Impl::execute(std::uint64_t instructions,
                              std::uint64_t cycles,
                              detail::OwnerBoundary owner_boundaries,
                              std::optional<std::uint64_t> *last_instruction,
                              const LocalCycleFence *fence) {
  idle_owner();
  if (const auto blocked = open_run(instructions != 0 && cycles != 0)) { return *blocked; }
  const auto &image = *installed->image;
  const auto &registers = state.registers;
  Progress progress;
  CycleAdmission admission(state.progress.base_cycles, cycles, fence);
  const auto failure = [&](FaultReason reason, std::string message) {
    auto result = fail(reason, std::move(message));
    result.progress = progress;
    return result;
  };
  for (;;) {
    if (!entry_allowed()) {
      return failure(FaultReason::undeclared_entry,
                     "execution PC is not a declared entry or saved continuation");
    }
    if (owner_events != 0) { return yield(progress); }
    if (instructions == progress.instructions || admission.remaining(progress.base_cycles) == 0) {
      break;
    }
    const auto mode = registers.mode1;
    const auto earlier = interrupt_mode_effect.value(state.progress.base_cycles, mode);
    // The decoded successor keeps the old multiplier bank names and rounding
    // direction through the hold. Stop before issuing under the settled mode.
    constexpr auto delayed_decode = detail::multiplier_swap_mode | detail::truncation_mode;
    const auto issue_mode = (mode & ~delayed_decode) | (earlier & delayed_decode);
    const auto index = prepared_unit(issue_mode);
    if (!index) { return failure(FaultReason::unsupported_feature, "no prepared MODE1 context"); }
    selection =
        UnitSelection{.index = *index, .entry = image.units[*index].entry, .mode = issue_mode};
    detail::ControlWords control{};
    const bool single_step = needs_instruction_boundary(issue_mode);
    control[detail::instruction_budget] = single_step ? 1 : instructions - progress.instructions;
    control[detail::owner_boundary_mask] = owner_boundaries;
    admission.prepare(control, progress.base_cycles, registers, single_step);
    state.execution = ExecutionState::running;
    const auto previous_count = registers.tcount;
    const auto previous_period = registers.tperiod;
    const auto previous_mode2 = registers.mode2;
    if (!enter(*index, control)) { return host_failure(progress); }
    const Progress retired{.instructions = control[detail::retired_instructions],
                           .base_cycles = control[detail::retired_cycles]};
    observe_last_instruction(control, progress, retired, last_instruction);
    observe_pipeline(retired);
    admission.observe(control, progress.base_cycles);
    progress.instructions += retired.instructions;
    progress.base_cycles += retired.base_cycles;
    state.progress.instructions += retired.instructions;
    state.progress.base_cycles += retired.base_cycles;
    constexpr auto mode2_events =
        detail::timer_mode_event | detail::cache_mode_event | detail::cache_freeze_event;
    const bool mode2_transition = (owner_events & mode2_events) != 0;
    observe_cache(control, retired, previous_mode2);
    const bool timer_expired = observe_timer(control, retired, previous_count, previous_period);
    remember_resume(control);
    if (const auto result = native_stop(control, progress)) { return *result; }
    const auto reason = static_cast<detail::NativeExit>(control[detail::exit_reason]);
    const bool can_continue = continue_after(reason, single_step || mode2_transition, retired);
    if (timer_interrupt_on_return(timer_expired)) { return yield(progress); }
    if (!can_continue || owner_events != 0 || progress.instructions == instructions ||
        admission.remaining(progress.base_cycles) == 0) {
      break;
    }
  }
  if (owner_events != 0) { return yield(progress); }
  if (state.execution != ExecutionState::sleeping) { state.execution = ExecutionState::stopped; }
  return {.progress = progress, .execution = state.execution, .has_fault = false, .fault = {}};
}

RunResult Core::Impl::host_failure(Progress progress) {
  terminal_fault = true;
  const auto record = native_call.fault();
  auto result = fail(FaultReason::access_fault,
                     std::string("host ") + (record.writing ? "write" : "read") + ", address " +
                         std::to_string(record.address));
  result.progress = progress;
  const auto site = std::ranges::find_if(installed->sites, [&](const auto &candidate) {
    return record.pc >= candidate.address && record.pc - candidate.address < candidate.size;
  });
  if (site == installed->sites.end()) {
    result.fault.reason = FaultReason::invalid_image;
    result.fault.detail += ": native PC has no guest line attribution";
  } else {
    result.fault.variant = static_cast<std::uint32_t>(site->variant);
    result.fault.address = site->guest_pc;
    const auto access = std::ranges::find_if(installed->accesses, [&](const auto &candidate) {
      return candidate.variant == site->variant && candidate.pc == site->guest_pc;
    });
    if (access == installed->accesses.end()) {
      result.fault.reason = FaultReason::invalid_image;
      result.fault.detail += ": faulting guest instruction has no memory access metadata";
    } else {
      result.fault.instruction = access->word;
      result.fault.instruction_bits = access->bits;
      bool attributed = false;
      const auto spaces = access->spaces[record.writing ? 1 : 0];
      for (const auto &view : views) {
        if ((spaces & space_mask(view.space)) == 0 || view.writing != record.writing ||
            record.address < view.address || record.address - view.address >= view.size) {
          continue;
        }
        result.fault.detail +=
            ", space " + std::to_string(static_cast<unsigned>(view.space)) + ", word address " +
            std::to_string(
                static_cast<std::uint32_t>((record.address - view.address) / view.stride));
        attributed = true;
      }
      if (!attributed) {
        result.fault.reason = FaultReason::invalid_image;
        result.fault.detail += ": fault address is outside the guest instruction's view";
      }
    }
  }
  state.fault = result.fault;
  return result;
}
} // namespace sharc
