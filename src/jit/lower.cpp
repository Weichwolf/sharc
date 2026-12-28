// SPDX-License-Identifier: GPL-3.0-only
#include "../core_timer.hpp"
#include "abi.hpp"
#include "decode.hpp"
#include "floating.hpp"
#include "native.hpp"
#include "sharc/core.hpp"
#include "sharc/memory.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Alignment.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/TypeSize.h>
#include <llvm/Support/raw_ostream.h>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace sharc::detail {
namespace {
constexpr std::uint32_t alu_flags = 0x43f;
constexpr std::uint32_t compare_history = 0xff000000;
constexpr unsigned common_weight = 2000;

namespace alu {
constexpr unsigned add = 0x01, subtract = 0x02, add_carry = 0x05, subtract_carry = 0x06;
constexpr unsigned average = 0x09, compare = 0x0a, compare_unsigned = 0x0b;
constexpr unsigned pass = 0x21, negate = 0x22, add_carry_only = 0x25, subtract_borrow = 0x26;
constexpr unsigned increment = 0x29, decrement = 0x2a, absolute = 0x30;
constexpr unsigned bit_and = 0x40, bit_or = 0x41, bit_xor = 0x42, bit_not = 0x43;
constexpr unsigned minimum = 0x61, maximum = 0x62, clip = 0x63;
} // namespace alu

namespace shift {
constexpr unsigned logical = 0x00, arithmetic = 0x04, rotate = 0x08;
constexpr unsigned logical_or = 0x20, arithmetic_or = 0x24;
constexpr unsigned extract = 0x40, deposit = 0x44, extract_signed = 0x48, deposit_signed = 0x4c;
constexpr unsigned deposit_or = 0x64, deposit_or_signed = 0x6c;
constexpr unsigned fifo_extract = 0x50, fifo_peek = 0x58, fifo_read = 0x70, fifo_deposit = 0x74,
                   fifo_write = 0x7c;
constexpr unsigned fifo_bits = 64;
constexpr unsigned fifo_pointer_mask = 127;
constexpr unsigned fifo_length_limit = 32;
constexpr unsigned exponent = 0x80, exponent_extended = 0x84, leading_zero = 0x88,
                   leading_one = 0x8c;
constexpr unsigned set_bit = 0xc0, clear_bit = 0xc4, toggle_bit = 0xc8, test_bit = 0xcc;
constexpr std::array count_ops{logical,
                               arithmetic,
                               rotate,
                               logical_or,
                               arithmetic_or,
                               set_bit,
                               clear_bit,
                               toggle_bit,
                               test_bit};
constexpr std::array field_ops{
    extract, deposit, extract_signed, deposit_signed, deposit_or, deposit_or_signed};
constexpr std::array leading_ops{exponent, exponent_extended, leading_zero, leading_one};

bool field(unsigned opcode) {
  return std::ranges::find(field_ops, opcode) != field_ops.end();
}

bool fifo_transfer(unsigned opcode) {
  return opcode == fifo_deposit || opcode == fifo_extract || opcode == fifo_peek;
}

bool fifo(const Compute &compute) {
  return ((compute.kind == ComputeKind::shifter || compute.kind == ComputeKind::shift_immediate) &&
          (fifo_transfer(compute.opcode) || compute.opcode == fifo_write)) ||
         (compute.kind == ComputeKind::shifter && compute.opcode == fifo_read);
}

bool fifo_transfer(const Compute &compute) {
  return fifo(compute) && fifo_transfer(compute.opcode);
}
} // namespace shift

constexpr unsigned shadow_register_first = 0x50;
constexpr unsigned system_register_first = 0x60;
constexpr unsigned faddr_register = 0x60, daddr_register = 0x61;
constexpr unsigned pc_register = 0x63, pcstk_register = 0x64, pcstkp_register = 0x65;
constexpr unsigned laddr_register = 0x66, curlcntr_register = 0x67;
constexpr unsigned px_register = 0x6b;
constexpr unsigned px1_register = 0x6c, px2_register = 0x6d;
constexpr unsigned emuclk_register = 0x69, emuclk2_register = 0x6a;
constexpr unsigned ustat1_register = 0x70, ustat3_register = 0x7e;
enum class ControlRegister : std::uint8_t {
  lcntr = 0x68,
  tperiod = 0x6e,
  tcount = 0x6f,
  mode1 = 0x72,
  mmask = 0x73,
  mode2 = 0x74,
  flags = 0x75,
  astat_x = 0x76,
  astat_y = 0x77,
  stky_x = 0x78,
  stky_y = 0x79,
  irptl = 0x7a,
  imask = 0x7b,
  imaskp = 0x7c,
  lirptl = 0x7d
};
constexpr auto interrupt_latch_ureg = static_cast<unsigned>(ControlRegister::irptl);
constexpr auto interrupt_mask_ureg = static_cast<unsigned>(ControlRegister::imask);
constexpr auto mode_mask_ureg = static_cast<unsigned>(ControlRegister::mmask);
constexpr auto flags_ureg = static_cast<unsigned>(ControlRegister::flags);
constexpr auto mode1_ureg = static_cast<unsigned>(ControlRegister::mode1);
constexpr auto mode2_ureg = static_cast<unsigned>(ControlRegister::mode2);
constexpr auto lirptl_ureg = static_cast<unsigned>(ControlRegister::lirptl);
constexpr unsigned ureg_mask = 127, byte_mask = 255;
constexpr unsigned history_older_mask = 0xff00;
constexpr unsigned history_loop_setup = 1U << 16;
constexpr unsigned history_astat_write = 1U << 17, history_astat_effect = 1U << 18;
constexpr unsigned history_astat_mask = history_astat_write | history_astat_effect;
constexpr unsigned history_dag_pair = 1U << 7;
constexpr unsigned history_frame_restore = 1U << 6;
constexpr unsigned history_frame_jump = history_frame_restore | (1U << 5);
constexpr unsigned frame_save_register = 2;
constexpr unsigned conditional_compute_type = 2;
constexpr unsigned register_move_type = 5;
constexpr unsigned register_modify_type = 7;
constexpr unsigned immediate_move_type = 17;
constexpr unsigned system_bit_type = 18;
constexpr unsigned stack_cache_type = 20;
constexpr unsigned nop_type = 21;
constexpr unsigned idle_type = 22;
constexpr std::uint64_t idle_word = std::uint64_t{1} << 39;
constexpr auto compact_idle_word = idle_word | (std::uint64_t{1} << 32);
constexpr std::uint64_t flush_cache_bit = std::uint64_t{1} << 33;
constexpr std::uint64_t flush_cache_word = 0x170200000000;
constexpr std::uint64_t push_status_word = 0x172000000000;
constexpr std::uint64_t pop_status_word = 0x171000000000;
constexpr std::uint64_t push_loop_word = 0x178000000000;
constexpr std::uint64_t pop_loop_word = 0x174000000000;
constexpr std::uint64_t pop_pc_word = 0x170400000000;
constexpr std::uint64_t push_pc_word = 0x170800000000;
constexpr auto pop_pc_status_word = pop_pc_word | pop_status_word;
constexpr auto push_pc_status_word = push_pc_word | push_status_word;
constexpr unsigned direct_branch_type = 8;
constexpr unsigned computed_branch_type = 9;
constexpr unsigned return_branch_type = 11;
constexpr unsigned flow_opcode_shift = 40;
constexpr unsigned rti_opcode = 0x0b;
constexpr unsigned counted_loop_type = 12;
constexpr unsigned conditional_loop_type = 13;
constexpr unsigned index_modify_type = 19;
constexpr std::uint64_t relative_branch = std::uint64_t{1} << 40;
constexpr std::uint64_t call_branch = std::uint64_t{1} << 39;
constexpr std::uint64_t abort_branch = std::uint64_t{1} << 38;
constexpr std::uint64_t delayed_branch = std::uint64_t{1} << 26;
constexpr std::uint64_t else_compute = std::uint64_t{1} << 25;
constexpr std::uint64_t clear_interrupt_branch = std::uint64_t{1} << 24;
constexpr std::uint64_t loop_reentry = std::uint64_t{1} << 24;
constexpr std::uint64_t compact_delayed_return = std::uint64_t{1} << 38;
constexpr std::uint64_t compact_loop_reentry = std::uint64_t{1} << 32;
// Programming Reference 2.4, 4-19: three pipeline bubbles on a taken jump.
constexpr unsigned branch_penalty = 3;
constexpr unsigned delay_slot_count = 2;
constexpr std::uint32_t true_condition = 31;
constexpr unsigned condition_shift = 33;
constexpr unsigned first_flag_condition = 9, last_flag_condition = 12;
constexpr unsigned immediate_register_shift = 32;
constexpr unsigned raw_extension_bits = 8;
constexpr std::uint32_t bit_test_flag = 1U << 18;
constexpr unsigned compute_hazard = 1, bit_test_hazard = 2, hazard_bits = 2;
constexpr unsigned pc_stack_history_shift = pending_pc_stack_shift - hazard_bits;
constexpr unsigned prior_pc_stack_history_shift = prior_pc_stack_shift - hazard_bits;
constexpr std::uint32_t pc_stack_history_mask = pending_pc_stack_mask >> hazard_bits;
constexpr std::uint32_t prior_pc_stack_history_mask = prior_pc_stack_mask >> hazard_bits;
constexpr unsigned loop_opcode_shift = 40;
constexpr unsigned immediate_count_shift = 24;
constexpr unsigned loop_count_register_opcode = 0x0d;
constexpr unsigned loop_counter_expired = 15;
// Programming Reference 4-39: the sample and three subsequent clocks.
constexpr unsigned loop_interrupt_shadow_clocks = 4;
constexpr unsigned loop_type_shift = 29;
constexpr unsigned long_counted_loop_kind = 7;
constexpr std::int64_t fixed_minimum = std::numeric_limits<std::int32_t>::min();
constexpr std::int64_t fixed_maximum = std::numeric_limits<std::int32_t>::max();
constexpr auto unsigned_limit = std::uint64_t{1} << 32;
constexpr unsigned accumulator_bits = 80;
constexpr unsigned mr_limb_bits = 32;
constexpr unsigned mr_guard_bits = 16;
constexpr unsigned mr_guard_shift = 2 * mr_limb_bits;
constexpr unsigned float_multiply_opcode = 0x30;
constexpr unsigned float_dual_opcode = 0xf0;
constexpr unsigned float_multifunction_start = 0x18;
constexpr unsigned float_butterfly_opcode = 7;
constexpr unsigned clear_mrf_opcode = 0x14;
constexpr unsigned round_mr_opcode = 0x18;
constexpr unsigned product_opcode = 0x40;
constexpr unsigned mac_opcode = 0x80;
constexpr unsigned msub_opcode = 0xc0;
constexpr unsigned fractional_product = 0x08;
constexpr unsigned destination_mr = 0x04;
constexpr unsigned background_mr = 0x02;
constexpr unsigned product_signed_x = 0x10;
constexpr unsigned product_signed_y = 0x20;
constexpr std::uint32_t multiplier_negative = 1U << 6;
constexpr std::uint32_t multiplier_overflow = 1U << 7;
constexpr std::uint32_t multiplier_underflow = 1U << 8;
constexpr std::uint32_t multiplier_flags = 0x3c0;
constexpr std::uint32_t multiplier_sticky_overflow = 1U << 6;
constexpr std::array fixed_operations{
    alu::add,       alu::subtract,       alu::add_carry,        alu::subtract_carry,
    alu::average,   alu::compare,        alu::compare_unsigned, alu::pass,
    alu::negate,    alu::add_carry_only, alu::subtract_borrow,  alu::increment,
    alu::decrement, alu::absolute,       alu::bit_and,          alu::bit_or,
    alu::bit_xor,   alu::bit_not,        alu::minimum,          alu::maximum,
    alu::clip};

[[noreturn]] void reject(const Instruction &instruction,
                         std::string_view identity,
                         FaultReason reason,
                         const std::string &message) {
  char suffix = 'c';
  if (instruction.bits == full_instruction_bits) { suffix = 'a'; }
  if (instruction.bits == wide_instruction_bits) { suffix = 'b'; }
  refuse(reason,
         identity,
         instruction.variant,
         instruction.address,
         "type " + std::to_string(instruction.type) + suffix + ": " + message,
         instruction.word,
         instruction.bits);
}

bool fixed_multiplier(const Compute &compute) {
  return compute.kind == ComputeKind::multiplier && compute.opcode != float_multiply_opcode;
}

bool multiplier_register_product(const Compute &compute) {
  const auto opcode = compute.opcode;
  return compute.kind == ComputeKind::multiplier &&
         (opcode == float_multiply_opcode ||
          (opcode >= product_opcode && opcode < mac_opcode && (opcode & destination_mr) == 0));
}

bool floating_compute(const Compute &compute) {
  return (compute.kind == ComputeKind::alu && floating_alu(compute.opcode)) ||
         (compute.kind == ComputeKind::multiplier && compute.opcode == float_multiply_opcode) ||
         (compute.kind == ComputeKind::shifter &&
          (compute.opcode == static_cast<unsigned>(FloatingOp::pack_short) ||
           compute.opcode == static_cast<unsigned>(FloatingOp::unpack_short)));
}

bool floating_dual(const Compute &compute) {
  return compute.kind == ComputeKind::dual_alu && compute.opcode == float_dual_opcode;
}

bool floating_multifunction(const Compute &compute) {
  return (compute.kind == ComputeKind::multiply_alu &&
          compute.opcode >= float_multifunction_start) ||
         (compute.kind == ComputeKind::multiply_dual_alu &&
          compute.opcode == float_butterfly_opcode);
}

bool fixed_multifunction(const Compute &compute) {
  constexpr unsigned fixed_butterfly = 6;
  return (compute.kind == ComputeKind::multiply_alu &&
          compute.opcode < float_multifunction_start) ||
         (compute.kind == ComputeKind::multiply_dual_alu && compute.opcode == fixed_butterfly);
}

FloatingOp floating_multifunction_alu(const Compute &compute) {
  constexpr std::array operations{FloatingOp::add,
                                  FloatingOp::subtract,
                                  FloatingOp::float_scaled,
                                  FloatingOp::fix_scaled,
                                  FloatingOp::average,
                                  FloatingOp::absolute,
                                  FloatingOp::maximum,
                                  FloatingOp::minimum};
  return compute.kind == ComputeKind::multiply_dual_alu
             ? FloatingOp::add
             : operations[compute.opcode - float_multifunction_start];
}

std::uint8_t multifunction_product_opcode(const Compute &compute) {
  constexpr unsigned signed_fraction = fractional_product | product_signed_x | product_signed_y;
  constexpr std::uint8_t rounded_product = product_opcode | signed_fraction | 1;
  if (compute.kind == ComputeKind::multiply_dual_alu) { return rounded_product; }
  // Table 12-12 groups three ALU operations under each multiplier form.
  constexpr std::array<std::uint8_t, 5> products{rounded_product,
                                                 mac_opcode | signed_fraction | destination_mr,
                                                 mac_opcode | signed_fraction | 1,
                                                 msub_opcode | signed_fraction | destination_mr,
                                                 msub_opcode | signed_fraction | 1};
  return products[(compute.opcode >> 2) - 1];
}

unsigned multifunction_alu_opcode(const Compute &compute) {
  constexpr std::array operations{alu::add, alu::subtract, alu::average};
  return compute.kind == ComputeKind::multiply_dual_alu ? alu::add
                                                        : operations[compute.opcode & 3U];
}

bool supported_compute(const Compute &compute) {
  return compute.kind == ComputeKind::none || fixed_multiplier(compute) ||
         floating_compute(compute) || compute.kind == ComputeKind::dual_alu ||
         floating_multifunction(compute) || fixed_multifunction(compute) ||
         compute.kind == ComputeKind::mr_transfer || shift::fifo(compute) ||
         (compute.kind == ComputeKind::alu &&
          std::ranges::find(fixed_operations, compute.opcode) != fixed_operations.end()) ||
         ((compute.kind == ComputeKind::shifter || compute.kind == ComputeKind::shift_immediate) &&
          (std::ranges::find(shift::count_ops, compute.opcode) != shift::count_ops.end() ||
           shift::field(compute.opcode))) ||
         (compute.kind == ComputeKind::shifter &&
          std::ranges::find(shift::leading_ops, compute.opcode) != shift::leading_ops.end());
}

struct IndexModify {
  unsigned source{}, destination{}, modifier{};
  bool reverse{};
};

bool modifies_index(const Instruction &op) {
  return op.type == index_modify_type || op.type == register_modify_type;
}

IndexModify index_modify(const Instruction &instruction) {
  constexpr unsigned dag_shift = 38;
  const auto dag = static_cast<unsigned>((instruction.word >> dag_shift) & 1) * 8;
  if (instruction.type == register_modify_type) {
    constexpr unsigned source_shift = 30;
    constexpr unsigned modifier_shift = 27;
    constexpr unsigned destination_shift = 24;
    const auto source = static_cast<unsigned>((instruction.word >> source_shift) & 7);
    const auto change = static_cast<unsigned>((instruction.word >> destination_shift) & 7);
    return {.source = source + dag,
            .destination = (source ^ change) + dag,
            .modifier = static_cast<unsigned>((instruction.word >> modifier_shift) & 7) + dag};
  }
  constexpr unsigned destination_shift = 35;
  constexpr unsigned source_shift = 32;
  constexpr auto reverse = std::uint64_t{1} << 39;
  const auto source = static_cast<unsigned>((instruction.word >> source_shift) & 7);
  return {.source = source + dag,
          .destination =
              (source ^ static_cast<unsigned>((instruction.word >> destination_shift) & 7)) + dag,
          .reverse = (instruction.word & reverse) != 0};
}

bool counted_turn_index_update(const Instruction &op) {
  if (op.type != index_modify_type) { return false; }
  const auto modify = index_modify(op);
  // I7 and I15 can publish a circular-buffer interrupt.
  return modify.source == modify.destination && !modify.reverse && (modify.source & 7) != 7;
}

struct PipelineEffects {
  llvm::Value *stall{}, *tag{};
};

struct DelayedPipelineRead {
  std::uint64_t pending;
  std::uint32_t value;
};

struct BranchTarget {
  llvm::Value *address{};
  llvm::Value *reduced_interrupt{};
};

struct InstructionCompletion {
  PipelineEffects pipeline;
  llvm::Value *old_status{}, *prior_stalls{};
};

struct Retirement {
  llvm::Value *count{}, *cycles{}, *final_issue_offset{};
};

struct RegisterMove {
  unsigned source{}, destination{};
  bool swap{};
};

RegisterMove register_move(const Instruction &op) {
  constexpr unsigned source_high_shift = 38;
  constexpr unsigned source_low_shift = 31;
  constexpr unsigned destination_shift = 23;
  constexpr auto swap_flag = std::uint64_t{1} << 43;
  if ((op.word & swap_flag) != 0) {
    return {.source =
                shadow_register_first + static_cast<unsigned>((op.word >> source_high_shift) & 15),
            .destination = static_cast<unsigned>((op.word >> destination_shift) & 15),
            .swap = true};
  }
  return {.source = static_cast<unsigned>(((op.word >> source_high_shift) & true_condition) << 2) |
                    static_cast<unsigned>((op.word >> source_low_shift) & 3),
          .destination = static_cast<unsigned>((op.word >> destination_shift) & byte_mask),
          .swap = (op.word & swap_flag) != 0};
}

bool data_register(unsigned reg) {
  return reg < 16 || (reg >= shadow_register_first && reg < system_register_first);
}

bool dag_register(unsigned reg) {
  return reg >= 0x10 && reg < shadow_register_first;
}

bool dag_base_register(unsigned reg) {
  constexpr unsigned base_register_first = 0x40;
  return reg >= base_register_first && reg < shadow_register_first;
}

bool px_half(unsigned reg) {
  return reg == px1_register || reg == px2_register;
}

bool user_status(unsigned reg) {
  return (reg & ~1U) == ustat1_register || (reg & ~1U) == ustat3_register;
}

bool paired_system_register(unsigned reg) {
  return px_half(reg) || user_status(reg);
}

unsigned complementary_register(unsigned reg) {
  return data_register(reg) ? reg ^ shadow_register_first : reg ^ 1;
}

bool ordinary_ureg(unsigned reg) {
  return data_register(reg) || dag_register(reg) || paired_system_register(reg);
}

bool astat_register(unsigned reg) {
  return (reg & ~1U) == static_cast<unsigned>(ControlRegister::astat_x);
}

bool stky_register(unsigned reg) {
  return (reg & ~1U) == static_cast<unsigned>(ControlRegister::stky_x);
}

bool lane_status_register(unsigned reg) {
  return astat_register(reg) || stky_register(reg);
}

bool clock_register(unsigned reg) {
  return reg == emuclk_register || reg == emuclk2_register;
}

bool pipeline_address_register(unsigned reg) {
  return reg == faddr_register || reg == daddr_register;
}

bool stack_register(unsigned reg) {
  return reg == pcstk_register || reg == pcstkp_register || reg == laddr_register ||
         reg == curlcntr_register;
}

std::optional<std::size_t> direct_control_write_slot(unsigned reg) {
  using enum ControlRegister;
  switch (reg) {
    case std::to_underlying(lcntr): return lcntr_slot;
    case std::to_underlying(tperiod): return timer_period_slot;
    case std::to_underlying(tcount): return timer_count_slot;
    default: return std::nullopt;
  }
}

bool writable_ureg(unsigned reg) {
  return ordinary_ureg(reg) || reg == px_register || direct_control_write_slot(reg).has_value() ||
         stack_register(reg) || lane_status_register(reg);
}

std::optional<std::size_t> scalar_control_slot(unsigned reg) {
  using enum ControlRegister;
  switch (reg) {
    case std::to_underlying(mode1): return mode_slot;
    case std::to_underlying(mmask): return mode_mask_slot;
    case std::to_underlying(mode2): return mode2_slot;
    case std::to_underlying(flags): return flags_slot;
    case std::to_underlying(irptl): return interrupt_latch_slot;
    case std::to_underlying(imask): return interrupt_mask_slot;
    case std::to_underlying(imaskp): return interrupt_mask_pointer_slot;
    case std::to_underlying(lirptl): return extended_interrupt_slot;
    default: return direct_control_write_slot(reg);
  }
}

bool unpaired_control_register(unsigned reg) {
  return reg == pc_register || stack_register(reg) || clock_register(reg) ||
         scalar_control_slot(reg).has_value();
}

bool readable_control_register(unsigned reg) {
  return lane_status_register(reg) || unpaired_control_register(reg);
}

std::size_t user_status_slot(unsigned reg) {
  return ustat_slot + ((reg < ustat3_register ? 0U : 2U) + (reg & 1U));
}

enum class SystemBitOperation : std::uint8_t {
  set = 0,
  clear = 1,
  toggle = 2,
  test = 4,
  compare = 5
};

SystemBitOperation system_bit_operation(const Instruction &op) {
  constexpr unsigned operation_shift = 37;
  return static_cast<SystemBitOperation>((op.word >> operation_shift) & 7);
}

bool tests_system_bits(SystemBitOperation operation) {
  return operation == SystemBitOperation::test || operation == SystemBitOperation::compare;
}

unsigned condition_hazard(const Instruction &op) {
  if (op.compute.kind != ComputeKind::none) { return compute_hazard; }
  return op.type == system_bit_type && tests_system_bits(system_bit_operation(op)) ? bit_test_hazard
                                                                                   : 0U;
}

unsigned condition_hazard_mask(unsigned condition) {
  constexpr unsigned bit_test_condition = 13;
  return (condition & 15) == bit_test_condition ? compute_hazard | bit_test_hazard : compute_hazard;
}

unsigned system_bit_register(const Instruction &op) {
  constexpr unsigned register_shift = 32;
  constexpr unsigned sreg_prefix = 0x70;
  return sreg_prefix | static_cast<unsigned>((op.word >> register_shift) & 15);
}

bool writes_flag_bits(const Instruction &op) {
  return op.type == system_bit_type && system_bit_register(op) == flags_ureg &&
         !tests_system_bits(system_bit_operation(op));
}

// Programming Reference rev. 2.4, A-5. Preserve the other bits on full writes.
constexpr std::uint32_t writable_mode_bits = 0x01e1fcff;
constexpr std::uint32_t supported_mode_data_bits =
    circular_mode | rounding32_mode | dag1_low_mode | dag1_high_mode | dag2_low_mode |
    dag2_high_mode | low_bank_mode | high_bank_mode | multiplier_swap_mode | short_sign_mode |
    simd_mode | broadcast1_mode | broadcast9_mode | saturation_mode | truncation_mode;

bool writes_mode_bits(const Instruction &op) {
  constexpr auto writable = interrupt_mode_bits | supported_mode_data_bits;
  return op.type == system_bit_type && system_bit_register(op) == mode1_ureg &&
         !tests_system_bits(system_bit_operation(op)) &&
         (static_cast<std::uint32_t>(op.word) & ~writable) == 0;
}

bool supports_control_move_compute(const Compute &compute) {
  return compute.kind == ComputeKind::none ||
         (compute.kind == ComputeKind::alu &&
          (std::ranges::contains(fixed_operations, compute.opcode) ||
           floating_alu(compute.opcode)));
}

bool writes_mode_value(const Instruction &op) {
  if (op.type == immediate_move_type) {
    return ((op.word >> immediate_register_shift) & ureg_mask) == mode1_ureg;
  }
  if (op.type != register_move_type) { return false; }
  const auto move = register_move(op);
  return !move.swap && move.destination == mode1_ureg &&
         (user_status(move.source) || data_register(move.source)) &&
         supports_control_move_compute(op.compute);
}

bool loads_scalar_from_memory(const Instruction &op, unsigned reg) {
  const bool absolute = op.type == absolute_memory_type;
  const bool register_offset = op.type == register_offset_memory_type;
  if (!absolute && !register_offset && op.type != memory_move_type) { return false; }
  const auto move = memory_move(op);
  return !move.write && move.reg == reg;
}

bool loads_mode_from_memory(const Instruction &op) {
  return loads_scalar_from_memory(op, mode1_ureg);
}

constexpr std::uint32_t internal_dm_first = 0x80000;
constexpr std::uint32_t internal_dm_end = 0x100000;

bool pipeline_register_shift(const Compute &compute) {
  constexpr std::array operations{
      shift::logical, shift::arithmetic, shift::rotate, shift::logical_or, shift::arithmetic_or};
  return compute.kind == ComputeKind::shifter && std::ranges::contains(operations, compute.opcode);
}

bool supports_lirptl_indexed_compute(const Compute &compute) {
  const bool product =
      compute.kind == ComputeKind::multiplier &&
      (compute.opcode == product_opcode || compute.opcode == float_multiply_opcode);
  return supports_control_move_compute(compute) || pipeline_register_shift(compute) || product;
}

bool loads_lirptl_from_memory(const Instruction &op) {
  const bool full_width = op.bits == full_instruction_bits;
  const bool absolute = op.type == absolute_memory_type && full_width;
  const bool compact =
      op.instruction_set == InstructionSet::visa && op.bits == wide_instruction_bits;
  const bool immediate = op.type == memory_move_type && (full_width || compact) &&
                         op.compute.kind == ComputeKind::none;
  const bool indexed = op.type == register_offset_memory_type &&
                       ((full_width && supports_lirptl_indexed_compute(op.compute)) ||
                        (compact && op.compute.kind == ComputeKind::none));
  if (!absolute && !immediate && !indexed) { return false; }
  const auto move = memory_move(op);
  const bool internal =
      move.address_operand >= internal_dm_first && move.address_operand < internal_dm_end;
  return !move.write && move.reg == lirptl_ureg && move.space == MemorySpace::data &&
         !move.force_long && (immediate || indexed || internal);
}

bool loads_mode2_from_memory(const Instruction &op) {
  const bool full_width = op.bits == full_instruction_bits;
  const bool compact =
      op.instruction_set == InstructionSet::visa && op.bits == wide_instruction_bits;
  const bool absolute = op.type == absolute_memory_type && full_width;
  const bool indexed = (op.type == register_offset_memory_type || op.type == memory_move_type) &&
                       (full_width || compact);
  if (!absolute && !indexed) { return false; }
  const auto move = memory_move(op);
  const bool direct_sram = absolute && move.address_operand >= internal_dm_first &&
                           move.address_operand < internal_dm_end;
  const bool indexed_sram = indexed && supports_control_move_compute(op.compute);
  return !move.write && move.reg == mode2_ureg && move.space == MemorySpace::data &&
         !move.force_long && (direct_sram || indexed_sram);
}

constexpr std::uint64_t stack_cache_prefix = 0x170000000000;
constexpr auto push_loop_bit = push_loop_word ^ stack_cache_prefix;
constexpr auto pop_loop_bit = pop_loop_word ^ stack_cache_prefix;
constexpr auto push_status_bit = push_status_word ^ stack_cache_prefix;
constexpr auto pop_status_bit = pop_status_word ^ stack_cache_prefix;
constexpr auto pop_pc_bit = pop_pc_word ^ stack_cache_prefix;
constexpr auto push_pc_bit = push_pc_word ^ stack_cache_prefix;
constexpr auto pop_loop_and_pc_word = pop_loop_word | pop_pc_bit;
constexpr auto pop_all_frames_word = pop_loop_and_pc_word | pop_status_bit;

bool paired_active_loop_pop(std::uint64_t word) {
  const auto stack_effects = word & ~flush_cache_bit;
  return stack_effects == pop_loop_and_pc_word || stack_effects == pop_all_frames_word;
}

bool explicit_loop_stack_operation(const Instruction &op) {
  if (op.type != stack_cache_type) { return false; }
  const auto word = op.word & ~flush_cache_bit;
  return (word & ~(push_status_bit | push_pc_bit)) == push_loop_word ||
         (word & ~(pop_status_bit | pop_pc_bit)) == pop_loop_word;
}

std::uint64_t ordinary_stack_word(const Instruction &op) {
  const auto word = op.word & ~flush_cache_bit;
  return explicit_loop_stack_operation(op) ? word & ~(push_loop_bit | pop_loop_bit) : word;
}

bool status_stack_operation(const Instruction &op) {
  const auto word = ordinary_stack_word(op);
  return op.type == stack_cache_type && (word == push_status_word || word == pop_status_word ||
                                         word == pop_pc_status_word || word == push_pc_status_word);
}

bool pops_pc(const Instruction &op) {
  const auto word = ordinary_stack_word(op);
  return op.type == stack_cache_type && (word == pop_pc_word || word == pop_pc_status_word);
}

bool pushes_pc(const Instruction &op) {
  const auto word = ordinary_stack_word(op);
  return op.type == stack_cache_type && (word == push_pc_word || word == push_pc_status_word);
}

bool pops_status(const Instruction &op) {
  const auto word = ordinary_stack_word(op);
  return op.type == stack_cache_type && (word == pop_status_word || word == pop_pc_status_word);
}

bool writes_mode(const Instruction &op) {
  return writes_mode_bits(op) || writes_mode_value(op) || loads_mode_from_memory(op) ||
         status_stack_operation(op);
}

bool loads_flags_from_memory(const Instruction &op) {
  return loads_scalar_from_memory(op, flags_ureg);
}

bool loads_interrupt_control_from_memory(const Instruction &op) {
  return loads_scalar_from_memory(op, interrupt_mask_ureg) ||
         loads_scalar_from_memory(op, interrupt_latch_ureg) ||
         loads_scalar_from_memory(op, mode_mask_ureg);
}

bool interrupt_control_register(unsigned reg) {
  return reg == interrupt_latch_ureg || reg == interrupt_mask_ureg || reg == mode_mask_ureg;
}

bool writes_interrupt_bits(const Instruction &op) {
  if (op.type != system_bit_type || tests_system_bits(system_bit_operation(op))) { return false; }
  return interrupt_control_register(system_bit_register(op));
}

bool writes_interrupt_move(const Instruction &op) {
  if (op.type != register_move_type) { return false; }
  const auto move = register_move(op);
  return !move.swap && data_register(move.source) && interrupt_control_register(move.destination) &&
         supports_control_move_compute(op.compute);
}

bool writes_lirptl_bits(const Instruction &op) {
  return op.type == system_bit_type &&
         system_bit_register(op) == std::to_underlying(ControlRegister::lirptl) &&
         !tests_system_bits(system_bit_operation(op)) &&
         (static_cast<std::uint32_t>(op.word) & ~(lirptl_enable_mask | lirptl_latch_mask)) == 0;
}

unsigned dag_number(unsigned reg) {
  return reg - 0x10;
}

bool dag_memory_read(const MemoryMove &move) {
  return !move.write && dag_register(move.reg);
}

bool unpaired_control_load(unsigned reg) {
  return direct_control_write_slot(reg).has_value() || reg == mode1_ureg || reg == flags_ureg ||
         reg == mode2_ureg || reg == lirptl_ureg || interrupt_control_register(reg) ||
         stack_register(reg);
}

bool selects_packed_view(const MemoryMove &move) {
  return move.reg == px_register && !move.force_long;
}

bool supported_memory_view(const MemoryMove &move, MemoryView view) {
  if (pipeline_address_register(move.reg) ||
      (!move.write && (move.reg == mode2_ureg || move.reg == lirptl_ureg))) {
    return view == MemoryView::normal_word;
  }
  if (view == MemoryView::packed_48) { return selects_packed_view(move); }
  return move.reg != px_register || view == MemoryView::long_word ||
         view == MemoryView::short_word || (view == MemoryView::normal_word && move.force_long);
}

unsigned loaded_register(const Instruction &op) {
  if (frame_jump(op)) { return frame_pointer_ureg; }
  if (op.type == register_move_type) { return register_move(op).destination; }
  if (op.type == immediate_move_type) {
    return static_cast<unsigned>((op.word >> immediate_register_shift) & ureg_mask);
  }
  if (single_memory_transfer(op) || conditional_memory(op)) {
    const auto move = memory_move(op);
    if (!move.write) { return move.reg; }
  }
  return 0;
}

std::uint32_t immediate_register_value(const Instruction &op) {
  if (op.bits == wide_instruction_bits) {
    constexpr std::uint32_t sign = 0x8000;
    const auto value = static_cast<std::uint16_t>(op.word >> short_instruction_bits);
    return (value ^ sign) - sign;
  }
  return static_cast<std::uint32_t>(op.word);
}

bool writes_lirptl_value(const Instruction &op) {
  if (op.type == immediate_move_type) { return loaded_register(op) == lirptl_ureg; }
  if (op.type != register_move_type || !supports_control_move_compute(op.compute)) { return false; }
  const auto move = register_move(op);
  return !move.swap && move.destination == lirptl_ureg && data_register(move.source);
}

bool writes_mode2_value(const Instruction &op) {
  if (op.bits != full_instruction_bits && op.bits != wide_instruction_bits) { return false; }
  if (op.type == immediate_move_type) { return loaded_register(op) == mode2_ureg; }
  if (op.type != register_move_type || !supports_control_move_compute(op.compute)) { return false; }
  const auto move = register_move(op);
  return !move.swap && move.destination == mode2_ureg && data_register(move.source);
}

constexpr std::uint32_t monitor_long_word_alignment = 1U << 21;
constexpr std::uint32_t mode2_writable_controls =
    timer_enable | cache_allocation_controls | monitor_long_word_alignment;

bool writes_mode2(const Instruction &op) {
  if (writes_mode2_value(op) || loads_mode2_from_memory(op)) { return true; }
  const auto mask = static_cast<std::uint32_t>(op.word);
  return op.type == system_bit_type && system_bit_register(op) == mode2_ureg &&
         !tests_system_bits(system_bit_operation(op)) && mask != 0 &&
         (mask & ~mode2_writable_controls) == 0;
}

bool writes_flag_value(const Instruction &op) {
  if (op.type == immediate_move_type) { return loaded_register(op) == flags_ureg; }
  if (op.type != register_move_type) { return false; }
  const auto move = register_move(op);
  return !move.swap && move.destination == flags_ureg && data_register(move.source) &&
         supports_control_move_compute(op.compute);
}

bool writes_stack_pointer(const Instruction &op) {
  const auto reg = loaded_register(op);
  if (reg == pcstkp_register) { return true; }
  return reg == pcstk_register && (single_memory_transfer(op) || conditional_memory(op)) &&
         memory_move(op).addressing != MemoryAddressing::absolute;
}

bool edits_loop_address(const Instruction &op) {
  return loaded_register(op) == laddr_register &&
         (op.type == immediate_move_type ||
          (op.type == register_move_type && op.compute.kind == ComputeKind::none));
}

bool transfer_branch(const Instruction &op) {
  return op.type == direct_branch_type || op.type == computed_branch_type ||
         op.type == branch_memory_type || frame_jump(op);
}

bool branch(const Instruction &op) {
  return transfer_branch(op) || op.type == return_branch_type;
}

bool idle(const Instruction &op) {
  return op.type == idle_type &&
         op.word == (op.bits == short_instruction_bits ? compact_idle_word : idle_word);
}

// Programming Reference 8-6. Without external emulation control settings,
// the software-breakpoint encoding retires with NOP effects.
bool inactive_emulator_idle(const Instruction &op) {
  constexpr auto emulator_bit = std::uint64_t{1} << 38;
  constexpr auto short_marker = std::uint64_t{1} << 32;
  return op.type == idle_type &&
         op.word ==
             (op.bits == short_instruction_bits ? emulator_bit | short_marker : emulator_bit);
}

bool flush_cache(const Instruction &op) {
  return op.type == stack_cache_type &&
         (op.word == flush_cache_word || ((op.word & flush_cache_bit) != 0 &&
                                          (status_stack_operation(op) || pops_pc(op) ||
                                           pushes_pc(op) || explicit_loop_stack_operation(op))));
}

bool program_data_access(const Instruction &op) {
  return std::ranges::any_of(
      memory_moves(op), [](const MemoryMove &move) { return move.space == MemorySpace::program; });
}

bool interrupt_return(const Instruction &op) {
  return op.type == return_branch_type && (op.word >> flow_opcode_shift) == rti_opcode;
}

bool return_reenters_loop(const Instruction &op) {
  const auto bit = op.bits == short_instruction_bits ? compact_loop_reentry : loop_reentry;
  return (op.word & bit) != 0;
}

bool call_branch_instruction(const Instruction &op) {
  return (op.type == direct_branch_type || op.type == computed_branch_type) &&
         (op.word & call_branch) != 0;
}

bool jump_instruction(const Instruction &op) {
  return transfer_branch(op) && !call_branch_instruction(op);
}

bool loop_abort(const Instruction &op) {
  return (op.type == direct_branch_type || op.type == computed_branch_type) &&
         (op.word & abort_branch) != 0;
}

bool interrupt_clear(const Instruction &op) {
  return (op.type == direct_branch_type || op.type == computed_branch_type) &&
         (op.word & clear_interrupt_branch) != 0;
}

bool indirect_branch(const Instruction &op) {
  constexpr auto pc_relative_branch_memory = std::uint64_t{1} << 45;
  return (op.type == computed_branch_type && (op.word & relative_branch) == 0) ||
         (op.type == branch_memory_type && (op.word & pc_relative_branch_memory) == 0);
}

unsigned branch_condition(const Instruction &op) {
  if ((op.type == conditional_compute_type && op.bits != full_instruction_bits) ||
      compact_dm_transfer(op) || frame_jump(op)) {
    return true_condition;
  }
  return static_cast<unsigned>((op.word >> condition_shift) & true_condition);
}

bool flag_condition(unsigned code) {
  const auto base = code & 15U;
  return base >= first_flag_condition && base <= last_flag_condition;
}

bool observes_not_lce(const Instruction &op) {
  return branch_condition(op) == loop_counter_expired &&
         (branch(op) || op.type == conditional_compute_type || op.type == immediate_shift_type ||
          conditional_memory(op) || op.type == register_move_type ||
          op.type == register_modify_type);
}

bool observes_astat_condition(const Instruction &op) {
  const auto code = branch_condition(op);
  return code != true_condition && !flag_condition(code) && !observes_not_lce(op) &&
         (branch(op) || conditional_memory(op) || op.type == conditional_compute_type ||
          op.type == immediate_shift_type || op.type == register_move_type ||
          op.type == register_modify_type);
}

bool writes_astat(const Instruction &op) {
  return astat_register(loaded_register(op)) ||
         (op.type == system_bit_type && astat_register(system_bit_register(op)) &&
          !tests_system_bits(system_bit_operation(op))) ||
         pops_status(op);
}

bool delayed(const Instruction &op) {
  if (frame_jump(op)) { return true; }
  if (op.type == return_branch_type && op.bits == short_instruction_bits) {
    return (op.word & compact_delayed_return) != 0;
  }
  return branch(op) && op.type != branch_memory_type && (op.word & delayed_branch) != 0;
}

bool direct_pipeline_jump(const Instruction &op) {
  return op.type == direct_branch_type && delayed(op) && jump_instruction(op) && !loop_abort(op);
}

std::uint32_t mode_write_successor_mask(const Instruction &op) {
  if (op.type == nop_type || inactive_emulator_idle(op) || writes_mode_bits(op) ||
      status_stack_operation(op) ||
      (writes_mode_value(op) && op.compute.kind == ComputeKind::none)) {
    return supported_mode_data_bits;
  }
  // A plain unconditional RTI uses only the saved interrupt frame.
  if (interrupt_return(op) && !delayed(op) && branch_condition(op) == true_condition &&
      op.compute.kind == ComputeKind::none) {
    return supported_mode_data_bits;
  }
  if (op.type == conditional_compute_type && op.compute.kind == ComputeKind::mr_transfer &&
      branch_condition(op) == true_condition) {
    return multiplier_swap_mode;
  }
  if (op.type == conditional_compute_type && floating_compute(op.compute) &&
      branch_condition(op) == true_condition) {
    const auto operation = static_cast<FloatingOp>(op.compute.opcode);
    if (operation == FloatingOp::fix || operation == FloatingOp::fix_scaled) {
      return truncation_mode;
    }
  }
  // Literal register writes and absolute transfers do not use ALU saturation.
  // Other MODE1 bits can still select banks, lanes or transfer widths.
  if (op.type == immediate_move_type) { return saturation_mode; }
  if (op.type == absolute_memory_type) {
    // An unconditional absolute DAG load has no implicit SIMD lane.
    if (dag_memory_read(memory_move(op))) { return saturation_mode | simd_mode; }
    return saturation_mode;
  }
  constexpr auto compatible_without_simd = supported_mode_data_bits & ~simd_mode;
  if (op.type == system_bit_type) { return compatible_without_simd; }
  if (op.type != register_move_type || op.compute.kind != ComputeKind::none) { return 0; }
  const auto move = register_move(op);
  const bool status_move = !move.swap && user_status(move.destination) &&
                           (user_status(move.source) || move.source == mode1_ureg);
  if (status_move) { return compatible_without_simd; }
  // A PCSTK read performs no ALU operation. Its destination can still
  // depend on the register-bank and SIMD controls.
  const bool pc_stack_read =
      !move.swap && move.source == pcstk_register && data_register(move.destination);
  return pc_stack_read ? saturation_mode : 0;
}

std::uint32_t next_pc(const Instruction &op, unsigned words = 1) {
  const auto units = op.instruction_set == InstructionSet::visa
                         ? static_cast<unsigned>(op.bits / short_instruction_bits)
                         : 1U;
  return (op.address + words * units) & maximum_pc;
}

struct DelaySlots {
  std::uint32_t first, second, resume;
};

using DelayPlan = std::map<std::uint32_t, DelaySlots>;

std::uint32_t call_resume(const Instruction &op, const DelayPlan &delays) {
  return delayed(op) ? delays.at(op.address).resume : next_pc(op);
}

bool loop_setup(const Instruction &op) {
  return op.type == counted_loop_type || op.type == conditional_loop_type;
}

struct LoopShape {
  std::uint32_t start{}, end{};
  unsigned length{}, term{};
  unsigned address_units{1};
  std::optional<std::uint32_t> fetch_sample;
  std::optional<std::array<std::uint32_t, loop_fetch_distance + 1>> short_visa_tail = std::nullopt;
  bool has_reentry{};
  bool has_tail_abort{};
  bool suspends_enclosing_tail{};
  bool delayed_call{};
  bool program_store_before_fetch{};
  bool deferred{};

  bool operator==(const LoopShape &) const = default;

  [[nodiscard]] bool counted() const { return term == loop_counter_expired; }

  [[nodiscard]] bool arithmetic() const { return !counted() && term != true_condition; }

  [[nodiscard]] bool short_body() const {
    return length < loop_fetch_distance || (counted() && length == loop_fetch_distance);
  }

  [[nodiscard]] std::uint32_t before_end(unsigned words) const {
    return (end - words * address_units) & maximum_pc;
  }

  [[nodiscard]] std::uint32_t fetch_pc() const {
    return fetch_sample.value_or(before_end(loop_fetch_distance));
  }

  [[nodiscard]] bool can_read_count(std::uint32_t pc) const {
    const auto sample = fetch_pc();
    return pc == start || short_body() ||
           ((pc - sample) & maximum_pc) <= ((end - sample) & maximum_pc);
  }

  [[nodiscard]] std::uint32_t condition_pc() const {
    if (length == 1 || length == 2) { return end; }
    return before_end(loop_decode_distance);
  }

  [[nodiscard]] unsigned short_condition_suffix() const {
    return ((end - condition_pc()) & maximum_pc) / address_units;
  }

  [[nodiscard]] unsigned short_condition_tail() const { return length == 1 ? 3U : length; }

  [[nodiscard]] bool contains(std::uint32_t pc) const {
    return ((pc - start) & maximum_pc) < ((end - start) & maximum_pc) + address_units;
  }

  [[nodiscard]] unsigned short_threshold() const {
    constexpr std::array thresholds{4U, 2U, 2U, 1U};
    return thresholds[length - 1];
  }

  [[nodiscard]] std::uint32_t address_word() const {
    const auto counted_type = length < loop_fetch_distance ? length * 2U : long_counted_loop_kind;
    const auto type = counted() ? counted_type : static_cast<unsigned>(length == 1);
    return end | (term << immediate_count_shift) | (type << loop_type_shift);
  }
};

using LoopMap = std::map<std::uint32_t, LoopShape>;

constexpr std::uint64_t return_loop_fetch = 1ULL << 50;
constexpr std::uint64_t return_loop_condition = 1ULL << 51;
constexpr unsigned counted_tail_index_shift = 52;
constexpr std::uint64_t counted_tail_index_mask = 7ULL << counted_tail_index_shift;
constexpr std::uint64_t return_enclosing_tail = 1ULL << 55;
// A four-word loop can have at most 2^34-1 words left after a CALL.
constexpr unsigned return_short_left_shift = 24;
constexpr std::uint64_t return_short_left_mask = (unsigned_limit * loop_fetch_distance) - 1;
constexpr std::uint64_t return_short_loop = 1ULL << 58;
constexpr std::uint64_t return_short_compact = 1ULL << 59;
constexpr std::uint64_t return_short_lce = 1ULL << 60;
constexpr std::uint64_t return_short_done = 1ULL << 61;
constexpr std::uint64_t return_loop_ready = 1ULL << 62;
// The counted tail shares its word with two bits of termination history.
constexpr unsigned lce_age_shift = 56;
constexpr unsigned lce_compute_age = 2;
constexpr unsigned lce_branch_age = 3;
constexpr auto lce_age_mask = std::uint64_t{lce_branch_age} << lce_age_shift;
constexpr auto lce_before_credit = 1ULL << 61;
constexpr auto lce_clock_mask = lce_age_mask | lce_before_credit;

std::uint64_t loop_return_payload(std::uint32_t call_pc, const LoopShape &shape) {
  if (shape.short_body()) { return return_short_loop | ((call_pc + 1) & maximum_pc); }
  if (shape.suspends_enclosing_tail) {
    return return_enclosing_tail | ((call_pc + 1) & maximum_pc);
  }
  const auto address = (std::uint64_t{shape.end} << loop_refill_end_shift) | shape.start;
  if (call_pc == shape.fetch_pc()) { return address | return_loop_fetch; }
  if (shape.arithmetic() && call_pc == shape.condition_pc()) {
    return address | return_loop_condition;
  }
  return 0;
}

const LoopShape *loop_return_at(std::uint32_t pc, const LoopMap &calls) {
  const auto delayed_site = calls.find((pc - (delay_slot_count + 1)) & maximum_pc);
  if (delayed_site != calls.end() && delayed_site->second.delayed_call) {
    return &delayed_site->second;
  }
  const auto call_pc = (pc - 1) & maximum_pc;
  const auto site = calls.find(call_pc);
  if (site != calls.end() && !site->second.delayed_call &&
      loop_return_payload(call_pc, site->second) != 0) {
    return &site->second;
  }
  // A taken short endpoint CALL returns to the live buffer's header.
  for (unsigned distance = 1; distance < loop_fetch_distance; ++distance) {
    const auto end = (pc + distance) & maximum_pc;
    const auto endpoint = calls.find(end);
    if (endpoint != calls.end() && endpoint->second.short_body() && endpoint->second.start == pc &&
        endpoint->second.end == end) {
      return &endpoint->second;
    }
  }
  return nullptr;
}

std::set<std::uint32_t> call_continuations(std::span<const Instruction> code,
                                           const LoopMap &reentry_calls,
                                           const DelayPlan &delays) {
  std::set<std::uint32_t> continuations;
  for (const auto &op : code) {
    if (!call_branch_instruction(op)) { continue; }
    continuations.insert(call_resume(op, delays));
    const auto site = reentry_calls.find(op.address);
    if (site != reentry_calls.end() && site->second.end == op.address) {
      continuations.insert(site->second.start);
    }
  }
  return continuations;
}

struct LoopPlan {
  LoopMap shapes;
  LoopMap short_nested;
  LoopMap reentry_calls;
  LoopMap aborts;
  std::map<std::uint32_t, std::vector<std::uint32_t>> jump_ends;
  LoopMap not_lce;
  std::set<std::uint32_t> lce_endpoints;
  std::set<std::uint32_t> short_parent_tails;
  std::set<std::size_t> lce_slots;
  std::map<std::uint32_t, std::size_t> long_tail_indices;
  std::size_t long_tail_count{};
  bool deferred{};

  bool operator==(const LoopPlan &) const = default;
};

LoopShape loop_shape(const Instruction &op) {
  const auto displacement = static_cast<std::uint32_t>(op.word) & maximum_pc;
  const auto units = fetch_address_units(op.instruction_set);
  return {.start = next_pc(op),
          .end = (op.address + displacement) & maximum_pc,
          .length = displacement / units,
          .term = op.type == counted_loop_type ? loop_counter_expired : branch_condition(op),
          .address_units = units,
          .fetch_sample = std::nullopt,
          .deferred = displacement > maximum_pc / 2};
}

LoopShape planned_loop_shape(const Instruction &op, const LoopMap &shapes) {
  const auto shape = loop_shape(op);
  if (shape.deferred) { return shape; }
  const auto known = shapes.find(shape.end);
  return known != shapes.end() ? known->second : shape;
}

bool register_count(const Instruction &op) {
  return (op.word >> loop_opcode_shift) == loop_count_register_opcode;
}

unsigned count_register(const Instruction &op) {
  return static_cast<unsigned>(op.word >> immediate_register_shift) & ureg_mask;
}

unsigned branch_index(const Instruction &op) {
  constexpr unsigned shift = 30;
  return 8U + static_cast<unsigned>((op.word >> shift) & 7);
}

unsigned branch_modifier(const Instruction &op) {
  constexpr unsigned shift = 27;
  return 8U + static_cast<unsigned>((op.word >> shift) & 7);
}

void validate_condition(const Instruction &instruction, std::string_view identity) {
  const auto type = instruction.type;
  const bool flag_transfer = type == direct_branch_type || type == computed_branch_type ||
                             type == conditional_loop_type || type == return_branch_type;
  if (flag_condition(branch_condition(instruction)) && type != conditional_compute_type &&
      type != register_move_type && type != register_modify_type && type != immediate_shift_type &&
      !conditional_memory(instruction) && !flag_transfer) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "external condition is not lowered");
  }
}

unsigned source_register(const Instruction &op) {
  if (frame_jump(op)) { return stack_pointer_ureg; }
  if (op.type == register_move_type) { return register_move(op).source; }
  if (register_count(op)) { return count_register(op); }
  return 0;
}

unsigned data_source_register(const Instruction &op) {
  if (single_memory_transfer(op) || conditional_memory(op)) {
    const auto move = memory_move(op);
    return move.write ? move.reg : 0U;
  }
  return source_register(op);
}

bool reads_emuclk(const Instruction &op) {
  return clock_register(data_source_register(op));
}

void validate_loop(const Instruction &op, std::string_view identity) {
  const auto shape = loop_shape(op);
  if (shape.length == 0 || (shape.deferred && shape.counted())) {
    reject(op, identity, FaultReason::invalid_encoding, "DO endpoint must follow the setup");
  }
  if (register_count(op)) {
    constexpr auto reserved = (1ULL << 39) | (std::uint64_t{byte_mask} << immediate_count_shift);
    if ((op.word & reserved) != 0) {
      reject(op, identity, FaultReason::invalid_encoding, "reserved register-count bits");
    }
    const auto reg = count_register(op);
    const bool reads_mode = reg == mode1_ureg || reg == mode_mask_ureg ||
                            reg == std::to_underlying(ControlRegister::mode2);
    if (!ordinary_ureg(reg) && !direct_control_write_slot(reg) && !reads_mode &&
        !clock_register(reg)) {
      reject(
          op, identity, FaultReason::unsupported_instruction, "DO count register is unqualified");
    }
  }
  if (op.type == conditional_loop_type) {
    constexpr auto allowed = (0x0eULL << loop_opcode_shift) |
                             (std::uint64_t{true_condition} << condition_shift) | maximum_pc;
    if ((op.word & ~allowed) != 0) {
      reject(op, identity, FaultReason::invalid_encoding, "reserved termination bits");
    }
    if (!shape.counted()) { validate_condition(op, identity); }
  }
}

void validate_jump_modifiers(const Instruction &op, std::string_view identity) {
  if (loop_abort(op) && (op.word & (call_branch | clear_interrupt_branch)) != 0) {
    reject(op, identity, FaultReason::invalid_encoding, "LA requires a jump without CI");
  }
  if (interrupt_clear(op) && call_branch_instruction(op)) {
    reject(op, identity, FaultReason::invalid_encoding, "CI requires a jump");
  }
}

void validate_branch(const Instruction &instruction, std::string_view identity) {
  constexpr auto modifiers = call_branch | abort_branch | delayed_branch | clear_interrupt_branch;
  constexpr auto allowed = (std::uint64_t{7} << 40) |
                           (std::uint64_t{true_condition} << condition_shift) | modifiers |
                           maximum_pc;
  if ((instruction.word & ~allowed) != 0) {
    reject(instruction, identity, FaultReason::invalid_encoding, "reserved direct-branch bits");
  }
  validate_jump_modifiers(instruction, identity);
  validate_condition(instruction, identity);
}

std::uint32_t branch_target(const Instruction &instruction) {
  if (instruction.type == computed_branch_type || instruction.type == branch_memory_type) {
    constexpr unsigned displacement_shift = 27;
    constexpr unsigned displacement_mask = 63;
    constexpr unsigned sign_bit = 32;
    const auto field =
        static_cast<std::uint32_t>(instruction.word >> displacement_shift) & displacement_mask;
    return (instruction.address + (field ^ sign_bit) - sign_bit) & maximum_pc;
  }
  constexpr std::uint64_t relative_frame_jump = std::uint64_t{1} << 38;
  const auto relative = frame_jump(instruction) ? relative_frame_jump : relative_branch;
  const auto base = (instruction.word & relative) != 0 ? instruction.address : 0;
  return (base + static_cast<std::uint32_t>(instruction.word)) & maximum_pc;
}

void validate_computed_branch(const Instruction &instruction, std::string_view identity) {
  constexpr auto reserved_classic = std::uint64_t{1} << 23;
  const auto reserved = instruction.bits == wide_instruction_bits ? reserved_classic | else_compute
                                                                  : reserved_classic;
  if ((instruction.word & reserved) != 0) {
    reject(instruction, identity, FaultReason::invalid_encoding, "reserved computed-branch bit");
  }
  validate_jump_modifiers(instruction, identity);
  if (!supported_compute(instruction.compute)) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "modified branch or parallel compute is not lowered");
  }
  validate_condition(instruction, identity);
}

bool pipeline_fixed_compute(const Compute &compute) {
  return compute.kind == ComputeKind::none ||
         (compute.kind == ComputeKind::alu &&
          std::ranges::contains(fixed_operations, compute.opcode));
}

bool pipeline_float_alu(const Compute &compute) {
  constexpr std::array operations{FloatingOp::minimum,
                                  FloatingOp::maximum,
                                  FloatingOp::clip,
                                  FloatingOp::pass,
                                  FloatingOp::negate,
                                  FloatingOp::absolute,
                                  FloatingOp::copy_sign};
  const auto op = static_cast<FloatingOp>(compute.opcode);
  return compute.kind == ComputeKind::alu &&
         (floating_arithmetic(op) || std::ranges::contains(operations, op));
}

void validate_register_move(const Instruction &instruction, std::string_view identity) {
  const auto move = register_move(instruction);
  constexpr auto swap_allowed = std::uint64_t{0x78} << 40 | (std::uint64_t{15} << 38) |
                                (std::uint64_t{31} << condition_shift) | (std::uint64_t{15} << 23) |
                                0x7fffff;
  if (move.swap && (instruction.word & ~swap_allowed) != 0) {
    reject(instruction, identity, FaultReason::invalid_encoding, "reserved register-swap bits");
  }
  const auto &compute = instruction.compute;
  const bool pipeline_compute = pipeline_fixed_compute(compute) || pipeline_float_alu(compute) ||
                                multiplier_register_product(compute) ||
                                pipeline_register_shift(compute);
  const bool pipeline_read =
      pipeline_address_register(move.source) && data_register(move.destination) && !move.swap &&
      pipeline_compute &&
      (instruction.bits == full_instruction_bits || instruction.bits == wide_instruction_bits);
  const bool readable = ordinary_ureg(move.source) || move.source == px_register ||
                        readable_control_register(move.source) || pipeline_read;
  const bool writable = writable_ureg(move.destination) || writes_mode_value(instruction) ||
                        writes_flag_value(instruction) || writes_interrupt_move(instruction) ||
                        writes_mode2_value(instruction) || writes_lirptl_value(instruction);
  if (!readable || !writable || !supported_compute(instruction.compute)) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "system register or parallel compute is not lowered");
  }
  validate_condition(instruction, identity);
}

void validate_return(const Instruction &instruction, std::string_view identity) {
  constexpr auto prefix = std::uint64_t{rti_opcode} << flow_opcode_shift;
  constexpr auto modifiers = std::uint64_t{7} << 24;
  constexpr auto allowed =
      prefix | (std::uint64_t{true_condition} << condition_shift) | modifiers | 0x7fffff;
  if ((instruction.word & ~allowed) != 0) {
    reject(instruction, identity, FaultReason::invalid_encoding, "reserved return bits");
  }
  const bool parallel = instruction.compute.kind != ComputeKind::none;
  const auto opcode = instruction.compute.opcode;
  const bool fixed = std::ranges::find(fixed_operations, opcode) != fixed_operations.end();
  const bool qualified_alu =
      instruction.compute.kind == ComputeKind::alu && (fixed || floating_alu(opcode));
  const bool leading_count = opcode == shift::leading_zero || opcode == shift::leading_one;
  const bool qualified_shift =
      instruction.compute.kind == ComputeKind::shifter &&
      (std::ranges::contains(shift::count_ops, opcode) || leading_count || shift::field(opcode));
  const bool qualified_multiplier = instruction.compute.kind == ComputeKind::multiplier ||
                                    instruction.compute.kind == ComputeKind::mr_transfer;
  const bool qualified_compute = qualified_alu || qualified_shift || qualified_multiplier ||
                                 instruction.compute.kind == ComputeKind::dual_alu ||
                                 fixed_multifunction(instruction.compute) ||
                                 floating_multifunction(instruction.compute);
  const auto supported = delayed_branch | (interrupt_return(instruction) ? 0 : loop_reentry) |
                         (qualified_compute ? else_compute : 0);
  if ((instruction.word & (modifiers & ~supported)) != 0 || (parallel && !qualified_compute) ||
      ((instruction.word & else_compute) != 0 && branch_condition(instruction) == true_condition)) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "modified return or parallel return compute is not lowered");
  }
  validate_condition(instruction, identity);
}

constexpr std::uint32_t internal_pipeline_first = 0x80000;
constexpr std::uint32_t internal_pipeline_end = 0x100000;

bool compact_fetch_store(const Instruction &op) {
  if (op.instruction_set != InstructionSet::visa || op.bits != wide_instruction_bits ||
      op.type != register_offset_memory_type) {
    return false;
  }
  const auto move = memory_move(op);
  return move.reg == faddr_register && move.space == MemorySpace::data && move.write &&
         !move.force_long &&
         (move.addressing == MemoryAddressing::indexed_offset ||
          move.addressing == MemoryAddressing::postmodified);
}

bool pipeline_multiply_with_alu(const Compute &compute) {
  constexpr unsigned fixed_multiply_add = 4;
  constexpr unsigned fixed_multiply_average = 6;
  constexpr unsigned float_multiply_minimum = float_multifunction_start + 7;
  const auto opcode = compute.opcode;
  const bool fixed = opcode >= fixed_multiply_add && opcode <= fixed_multiply_average;
  const bool floating = opcode >= float_multifunction_start && opcode <= float_multiply_minimum;
  return compute.kind == ComputeKind::multiply_alu && (fixed || floating);
}

bool uncached_pipeline_store(const Instruction &op) {
  if (op.instruction_set != InstructionSet::isa ||
      (op.type != absolute_memory_type && op.type != register_offset_memory_type &&
       op.type != memory_move_type)) {
    return false;
  }
  const auto move = memory_move(op);
  const bool absolute = move.addressing == MemoryAddressing::absolute &&
                        move.address_operand >= internal_pipeline_first &&
                        move.address_operand < internal_pipeline_end;
  const bool indexed =
      move.addressing != MemoryAddressing::absolute &&
      (pipeline_fixed_compute(op.compute) || pipeline_float_alu(op.compute) ||
       pipeline_register_shift(op.compute) || multiplier_register_product(op.compute) ||
       op.compute.kind == ComputeKind::dual_alu || pipeline_multiply_with_alu(op.compute));
  return move.space == MemorySpace::program && move.write && !move.force_long &&
         pipeline_address_register(move.reg) && op.address >= internal_pipeline_first &&
         op.address + loop_fetch_distance < internal_pipeline_end && (absolute || indexed);
}

bool pipeline_address_store(const Instruction &instruction, const MemoryMove &move) {
  if (uncached_pipeline_store(instruction) || compact_fetch_store(instruction)) { return true; }
  const bool width = instruction.bits == full_instruction_bits ||
                     (instruction.bits == wide_instruction_bits && move.reg == daddr_register &&
                      instruction.type == register_offset_memory_type);
  return pipeline_address_register(move.reg) && move.write && move.space == MemorySpace::data &&
         !move.force_long && width &&
         (pipeline_fixed_compute(instruction.compute) ||
          (instruction.bits == full_instruction_bits &&
           pipeline_register_shift(instruction.compute)) ||
          ((instruction.bits == full_instruction_bits || fixed_multiplier(instruction.compute)) &&
           multiplier_register_product(instruction.compute)));
}

void validate_memory_register(const Instruction &instruction, std::string_view identity) {
  const auto move = memory_move(instruction);
  if (pipeline_address_store(instruction, move)) { return; }
  if (move.reg == mode2_ureg && !move.write && !loads_mode2_from_memory(instruction)) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "MODE2 load requires a qualified internal DM form");
  }
  if (move.reg == lirptl_ureg && !move.write && !loads_lirptl_from_memory(instruction)) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "LIRPTL load requires a qualified internal DM form");
  }
  if (move.reg == mode1_ureg && !move.write && !loads_mode_from_memory(instruction)) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "indexed MODE1 memory load is not lowered");
  }
  if (move.reg == flags_ureg && !move.write && !loads_flags_from_memory(instruction)) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "indexed FLAGS memory load is not lowered");
  }
  if (interrupt_control_register(move.reg) && !move.write &&
      !loads_interrupt_control_from_memory(instruction)) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "interrupt-control memory load is not lowered in this instruction format");
  }
  if (data_register(move.reg) || paired_system_register(move.reg) || move.reg == px_register ||
      unpaired_control_load(move.reg) || lane_status_register(move.reg) ||
      (move.write && readable_control_register(move.reg))) {
    return;
  }
  if (!dag_register(move.reg)) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "memory transfer involving a system register is not lowered");
  }
  // An immediate-offset DM load reads the address index before writeback.
  // The ADSP-21489 compatibility forms write a modifier or a distinct base/index pair.
  constexpr unsigned modifier_register_class = 2;
  constexpr unsigned base_register_class = 4;
  const auto register_class = move.reg >> 4;
  const auto target_index = move.reg & 15;
  const bool base_load = register_class == base_register_class && target_index != move.index;
  const bool compatible_load = instruction.type == memory_move_type &&
                               instruction.bits == full_instruction_bits &&
                               move.space == MemorySpace::data && !move.write && !move.force_long &&
                               (register_class == modifier_register_class || base_load);
  const bool same_address_dag = target_index / 8 == move.index / 8;
  if (move.addressing != MemoryAddressing::absolute && same_address_dag && !compatible_load) {
    reject(instruction,
           identity,
           FaultReason::invalid_encoding,
           "indexed memory transfer cannot use a register from its address DAG");
  }
}

void validate_memory_move(const Instruction &instruction, std::string_view identity) {
  if (instruction.type == immediate_memory_store_type) {
    constexpr auto classic_reserved = std::uint64_t{31} << 32;
    constexpr auto compact_reserved = std::uint64_t{3} << 32;
    const auto reserved =
        instruction.bits == wide_instruction_bits ? compact_reserved : classic_reserved;
    if ((instruction.word & reserved) != 0) {
      reject(instruction, identity, FaultReason::invalid_encoding, "reserved immediate store bits");
    }
    return;
  }
  validate_memory_register(instruction, identity);
}

void validate_immediate_move(const Instruction &instruction, std::string_view identity) {
  constexpr std::uint64_t reserved_immediate_bit = std::uint64_t{1} << 39;
  if (instruction.bits == full_instruction_bits &&
      (instruction.word & reserved_immediate_bit) != 0) {
    reject(instruction, identity, FaultReason::invalid_encoding, "reserved ISA immediate-move bit");
  }
  if (writes_lirptl_value(instruction)) {
    constexpr auto writable = lirptl_enable_mask | lirptl_latch_mask;
    if ((immediate_register_value(instruction) & ~writable) != 0) {
      reject(instruction,
             identity,
             FaultReason::unsupported_instruction,
             "LIRPTL immediate can write only its interrupt latches and masks");
    }
    return;
  }
  const auto reg = loaded_register(instruction);
  if (writable_ureg(reg) || interrupt_control_register(reg) || writes_mode_value(instruction) ||
      writes_flag_value(instruction) || writes_mode2_value(instruction)) {
    return;
  }
  reject(instruction,
         identity,
         FaultReason::unsupported_instruction,
         "this universal-register immediate move is not lowered");
}

void validate_system_bit(const Instruction &op, std::string_view identity) {
  constexpr auto reserved_register_bit = std::uint64_t{1} << 36;
  const auto operation = system_bit_operation(op);
  if ((op.word & reserved_register_bit) != 0 ||
      (operation > SystemBitOperation::toggle && !tests_system_bits(operation))) {
    reject(op, identity, FaultReason::invalid_encoding, "reserved system bit operation or SREG");
  }
  const auto reg = system_bit_register(op);
  if (writes_mode_bits(op) || writes_interrupt_bits(op) || writes_lirptl_bits(op) ||
      writes_mode2(op)) {
    return;
  }
  if (writes_flag_bits(op)) {
    const auto mask = static_cast<std::uint32_t>(op.word);
    const auto levels = mask & flag_level_mask;
    if ((mask & (levels << 1)) != 0) {
      reject(op,
             identity,
             FaultReason::invalid_encoding,
             "FLAGS direction and level write to the same pin");
    }
    return;
  }
  if (!user_status(reg) && !lane_status_register(reg) &&
      !(tests_system_bits(operation) && readable_control_register(reg))) {
    reject(op,
           identity,
           FaultReason::unsupported_instruction,
           "system bit operand has effects that are not lowered");
  }
}

void validate_immediate_shift(const Instruction &instruction, std::string_view identity) {
  constexpr unsigned prefix_shift = 40;
  // DATAEX supplies the high four input bits for the 12-bit forms. The
  // eight-bit forms take DATA alone (PRM 10-3 and 11-58).
  constexpr auto data_extension = std::uint64_t{15} << 27;
  constexpr auto canonical_fields = (std::uint64_t{2} << prefix_shift) |
                                    (std::uint64_t{true_condition} << condition_shift) |
                                    data_extension | 0x3fffff;
  const auto allowed =
      conditional_memory(instruction) ? ~(std::uint64_t{1} << 22) : canonical_fields;
  if ((instruction.word & ~allowed) != 0) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "immediate shift requires canonical unused fields");
  }
  validate_condition(instruction, identity);
  constexpr unsigned last_bit = 31;
  if (instruction.compute.opcode == shift::test_bit && instruction.compute.immediate > last_bit) {
    reject(
        instruction, identity, FaultReason::invalid_encoding, "BTST immediate position exceeds 31");
  }
  if (instruction.compute.opcode == shift::fifo_write &&
      instruction.compute.immediate > shift::fifo_pointer_mask) {
    reject(instruction,
           identity,
           FaultReason::invalid_encoding,
           "BFFWRP immediate exceeds seven bits");
  }
  if (!supported_compute(instruction.compute)) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "immediate shifter operation has no LLVM lowering");
  }
}

void validate_conditional_memory(const Instruction &instruction, std::string_view identity) {
  if (instruction.type == immediate_shift_type) {
    validate_immediate_shift(instruction, identity);
    return;
  }
  validate_condition(instruction, identity);
  if (instruction.type == register_offset_memory_type) {
    validate_memory_register(instruction, identity);
  }
  if (!supported_compute(instruction.compute)) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "single-bus compute operation has no LLVM lowering");
  }
}

void validate_register_modify(const Instruction &instruction, std::string_view identity) {
  constexpr auto reserved = (std::uint64_t{1} << 39) | (std::uint64_t{1} << 23);
  if ((instruction.word & reserved) != 0) {
    reject(instruction, identity, FaultReason::invalid_encoding, "reserved register MODIFY bits");
  }
  validate_condition(instruction, identity);
  if (!supported_compute(instruction.compute)) {
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "register MODIFY compute is not lowered");
  }
}

bool visa_compact_flow(const Instruction &op) {
  if (op.bits != short_instruction_bits) { return false; }
  if (op.type == nop_type) { return op.word == (std::uint64_t{1} << 32); }
  return op.type == return_branch_type && (!interrupt_return(op) || !return_reenters_loop(op));
}

bool visa_classic_lowering(const Instruction &op) {
  if (op.type == conditional_compute_type || compact_dm_transfer(op) || idle(op) ||
      inactive_emulator_idle(op)) {
    return true;
  }
  if (op.type == memory_move_type || op.type == immediate_memory_store_type) { return true; }
  if (op.bits == wide_instruction_bits) {
    return op.type == immediate_move_type || op.type == register_move_type ||
           op.type == register_modify_type || op.type == register_offset_memory_type ||
           op.type == immediate_offset_memory_type || op.type == parallel_memory_type ||
           op.type == computed_branch_type;
  }
  if (op.bits != full_instruction_bits) { return false; }
  if (op.type == return_branch_type || op.type == counted_loop_type) { return true; }
  const auto term = branch_condition(op);
  constexpr unsigned int condition_without_complement = 15;
  constexpr unsigned int shifter_zero = 8;
  constexpr unsigned int test_flag = 13;
  constexpr unsigned int fifo_full = 14;
  constexpr std::uint64_t word_parcels = full_instruction_bits / short_instruction_bits;
  const auto base_condition = term & condition_without_complement;
  const auto displacement = op.word & maximum_pc;
  const bool supported_term = base_condition <= shifter_zero || base_condition == test_flag ||
                              base_condition == fifo_full || term == loop_counter_expired ||
                              term == true_condition;
  const bool status_loop = supported_term && displacement >= word_parcels;
  return (op.type == conditional_loop_type && (flag_condition(term) || status_loop)) ||
         op.type == direct_branch_type || op.type == computed_branch_type ||
         op.type == absolute_memory_type || op.type == parallel_memory_type ||
         op.type == register_move_type || op.type == register_modify_type ||
         op.type == register_offset_memory_type || op.type == immediate_offset_memory_type ||
         op.type == immediate_move_type || op.type == index_modify_type ||
         op.type == immediate_shift_type || op.type == system_bit_type || op.type == nop_type ||
         status_stack_operation(op) || pops_pc(op) || pushes_pc(op) || flush_cache(op) ||
         explicit_loop_stack_operation(op);
}

void validate_classic_fields(const Instruction &instruction, std::string_view identity) {
  if ((instruction.type == nop_type && instruction.word == 0) || idle(instruction) ||
      inactive_emulator_idle(instruction) || flush_cache(instruction) ||
      status_stack_operation(instruction) || pops_pc(instruction) || pushes_pc(instruction) ||
      explicit_loop_stack_operation(instruction)) {
    return;
  }
  if (instruction.type == index_modify_type) { return; }
  if (instruction.type == register_modify_type) {
    validate_register_modify(instruction, identity);
    return;
  }
  if (instruction.type == register_move_type) {
    validate_register_move(instruction, identity);
    return;
  }
  if (instruction.type == direct_branch_type) {
    validate_branch(instruction, identity);
    return;
  }
  if (instruction.type == computed_branch_type) {
    validate_computed_branch(instruction, identity);
    return;
  }
  if (instruction.type == return_branch_type) {
    validate_return(instruction, identity);
    return;
  }
  if (loop_setup(instruction)) {
    validate_loop(instruction, identity);
    return;
  }
  if (single_memory_transfer(instruction)) {
    validate_memory_move(instruction, identity);
    return;
  }
  if (conditional_memory(instruction)) {
    validate_conditional_memory(instruction, identity);
    return;
  }
  if (instruction.type == immediate_move_type) {
    validate_immediate_move(instruction, identity);
    return;
  }
  if (instruction.type == system_bit_type) {
    validate_system_bit(instruction, identity);
    return;
  }
  if (instruction.type == immediate_shift_type) {
    validate_immediate_shift(instruction, identity);
    return;
  }
  if (instruction.type == parallel_memory_type && supported_compute(instruction.compute)) {
    return;
  }
  if (instruction.type == conditional_compute_type) {
    if (instruction.bits == full_instruction_bits) {
      constexpr auto allowed =
          (std::uint64_t{1} << 40) | (std::uint64_t{true_condition} << condition_shift) | 0x7fffff;
      if ((instruction.word & ~allowed) != 0) {
        reject(instruction,
               identity,
               FaultReason::invalid_encoding,
               "reserved conditional-compute bits");
      }
      validate_condition(instruction, identity);
    }
    if (supported_compute(instruction.compute)) { return; }
  }
  reject(instruction,
         identity,
         FaultReason::unsupported_instruction,
         "instruction family or compute operation has no LLVM lowering");
}

void validate(const Instruction &instruction, std::string_view identity) {
  if (instruction.type == frame_instruction_type) {
    if (frame_restore(instruction) || frame_jump(instruction)) { return; }
    reject(instruction,
           identity,
           FaultReason::unsupported_instruction,
           "unqualified compiler frame operation");
  }
  if (instruction.instruction_set == InstructionSet::visa) {
    if (visa_compact_flow(instruction)) {
      if (branch(instruction)) { validate_condition(instruction, identity); }
      return;
    }
    if (!visa_classic_lowering(instruction)) {
      reject(instruction,
             identity,
             FaultReason::unsupported_instruction,
             "VISA form has no qualified native lowering");
    }
  }
  validate_classic_fields(instruction, identity);
}

constexpr std::size_t status_value = 16;
constexpr std::size_t sticky_value = status_value + 1;
constexpr std::size_t instruction_remaining_value = sticky_value + 1;
constexpr std::size_t cycle_remaining_value = instruction_remaining_value + 1;
constexpr std::size_t cycle_overrun_value = cycle_remaining_value + 1;
constexpr std::size_t credit_value = cycle_overrun_value + 1;
constexpr std::size_t retirement_stamp_value = credit_value + 1;
constexpr std::size_t hazard_value = retirement_stamp_value + 1;
constexpr std::size_t extra_cycles_value = hazard_value + 1;
constexpr std::size_t pc_stack_depth_value = extra_cycles_value + 1;
constexpr std::size_t interrupt_latch_value = pc_stack_depth_value + 1;
constexpr std::size_t loop_grant_value = interrupt_latch_value + 1;
constexpr std::size_t loop_remaining_value = loop_grant_value + 1;
constexpr std::size_t tail_value = loop_remaining_value + 1;
constexpr std::size_t astat_written_value = tail_value + 1;
constexpr std::size_t dag_history_value = astat_written_value + 1;
constexpr std::size_t index_value = dag_history_value + 1;
constexpr std::size_t modifier_value = index_value + 16;
constexpr std::size_t length_value = modifier_value + 16;
constexpr std::size_t base_value = length_value + 16;
constexpr std::size_t accumulator_value = base_value + 16;
constexpr std::size_t fifo_value = accumulator_value + accumulator_banks;
constexpr std::size_t fifo_pointer_value = fifo_value + 1;
constexpr std::size_t state_value_count = fifo_pointer_value + 1;
using Values = std::array<llvm::Value *, state_value_count>;

struct Node {
  llvm::BasicBlock *block{};
  std::array<llvm::PHINode *, state_value_count> phi{};

  [[nodiscard]] Values values() const {
    Values result{};
    std::ranges::copy(phi, result.begin());
    return result;
  }

  void incoming(const Values &values, llvm::BasicBlock *predecessor) const {
    for (std::size_t i = 0; i < values.size(); ++i) {
      if (phi[i] != nullptr) { phi[i]->addIncoming(values[i], predecessor); }
    }
  }
};

struct Arithmetic {
  llvm::Value *raw{}, *status{}, *sticky{};
};

struct MultiplierFormat {
  bool fractional{}, signed_result{}, saturated{};
};

struct FixedResult {
  llvm::Value *value{}, *carry{}, *overflow{}, *sign{};
};

struct ShiftOperands {
  llvm::Value *source{}, *amount{};
};

struct ShifterResult {
  llvm::Value *word{}, *overflow{}, *sign{};
  bool writes{true}, clears_zero{};
};

struct MemoryPlan {
  std::array<llvm::Value *, 2> pointers{};
  llvm::Value *stable_binding{};
  std::uint64_t stride{};
  llvm::Value *first{};
};

struct MacWindow {
  llvm::Value *pointer{}, *turns{}, *storage{};
};

struct OuterMacAdmission {
  llvm::Value *turns{}, *ready{};
  MemoryPlan store{};
};

struct OuterMacMemory {
  llvm::Value *input{}, *input_first{}, *coefficients{};
};

struct OuterCountedLoop {
  const Instruction *setup{};
  const Instruction *backedge{};
  const LoopShape *body{};
  bool program_invariant{};
  const Instruction *short_preload{};
  unsigned input_index{}, input_step{};
  const Instruction *bounded_store{};
};

struct CountedDagRing {
  llvm::Value *admitted{};
  std::array<const Instruction *, 16> last_updates{};
};

struct CountedDagUpdates {
  llvm::Value *forward{};
  std::array<llvm::Value *, 16> distances{};
  std::array<llvm::Value *, 16> final_steps{};
  std::array<const Instruction *, 16> last_updates{};
};

using MemoryRead = std::array<llvm::Value *, 3>;

void restore_counted_ring(Values &values,
                          const Values &initial,
                          const CountedDagRing &ring,
                          const Instruction &op) {
  for (std::size_t index = 0; index < ring.last_updates.size(); ++index) {
    if (ring.last_updates[index] == &op) {
      values[index_value + index] = initial[index_value + index];
    }
  }
}

using PacketBindings = std::array<llvm::Value *, 2>;

struct HardwareTurnPlan {
  bool cache_admitted{};
  bool linear_dag{};
  const MemoryRead *program_read{};
  PacketBindings bound{};
};

// A packet issued on a partial grant can still use the normal-word plan.
// Resolve its changing addresses immediately before issue.
struct WordPages {
  static constexpr unsigned tag_count = 64;
  static constexpr unsigned slot_shift = 48;
  static constexpr std::uint64_t length_mask = std::numeric_limits<std::uint16_t>::max();
  std::uint32_t first{};
  std::uint64_t count{};
  unsigned shift{};
  bool complete{};
  bool tagged{};
  llvm::GlobalVariable *table{};
};

struct MemoryWord {
  llvm::Value *address{}, *host{}, *view{}, *code_event{};
};

llvm::Value *resolved_phi(llvm::PHINode *phi) {
  auto *value = phi->getNumIncomingValues() == 0 ? llvm::PoisonValue::get(phi->getType())
                                                 : phi->hasConstantValue();
  if (value == nullptr) { return phi; }
  phi->eraseFromParent();
  return value;
}

struct ControlWriteInput {
  llvm::Value *word{};
  llvm::Value *selected{};
  llvm::Value *address{};
};

struct MemoryIssue {
  llvm::Value *selected{}, *direct{};
};

struct MemoryOperands {
  std::array<MemoryWord, 3> words{};
  std::array<llvm::Value *, 2> selected{};
  llvm::Value *callback{};
  llvm::Value *first_enabled{};
  llvm::Value *paired{};
  llvm::Value *forced_pair{};
  llvm::Value *short_px{};
  std::size_t callback_owner{io_slot};
  bool broadcast{};
};

using LinkedIoCallbacks = std::array<llvm::Function *, 2>;

llvm::FunctionType *io_callback_type(llvm::IRBuilder<> &builder) {
  return llvm::FunctionType::get(builder.getInt32Ty(),
                                 {builder.getPtrTy(),
                                  builder.getInt8Ty(),
                                  builder.getInt8Ty(),
                                  builder.getInt32Ty(),
                                  builder.getPtrTy()},
                                 false);
}

LinkedIoCallbacks declare_io_callbacks(llvm::Module &module, const PreparedImage &image) {
  LinkedIoCallbacks callbacks{};
  llvm::IRBuilder<> types(module.getContext());
  for (const auto &binding : image.options.callbacks) {
    auto *existing = module.getFunction(binding.symbol);
    if (module.getNamedValue(binding.symbol) != nullptr &&
        (existing == nullptr || !std::ranges::contains(callbacks, existing))) {
      refuse(FaultReason::invalid_image,
             image.identity,
             0,
             0,
             "I/O callback symbol conflicts with generated code: " + binding.symbol);
    }
    auto *function = existing != nullptr
                         ? existing
                         : llvm::Function::Create(io_callback_type(types),
                                                  llvm::GlobalValue::ExternalLinkage,
                                                  binding.symbol,
                                                  module);
    function->addFnAttr(llvm::Attribute::NoUnwind);
    function->addParamAttr(1, llvm::Attribute::ZExt);
    function->addParamAttr(2, llvm::Attribute::ZExt);
    callbacks[binding.role == io_write_role ? 1U : 0U] = function;
  }
  return callbacks;
}

bool native_backing(const RegionLayout &layout, bool writing) {
  return layout.initialized && !(writing && layout.write_via_io);
}

bool callback_region(const RegionLayout &layout) {
  return !native_backing(layout, true) && !is_instruction_view(layout.view) && layout.count != 0;
}

std::uint32_t broadcast_mode(const MemoryMove &move) {
  if (move.write || dag_memory_read(move) || unpaired_control_load(move.reg) ||
      move.addressing == MemoryAddressing::absolute) {
    return 0;
  }
  if (move.index == 1) { return broadcast1_mode; }
  return move.index == 9 ? broadcast9_mode : 0;
}

bool simd_memory_pair(const MemoryMove &move, std::uint32_t context) {
  return !dag_memory_read(move) && (move.write || !unpaired_control_load(move.reg)) &&
         move.reg != px_register && (context & simd_mode) != 0 &&
         (context & broadcast_mode(move)) == 0;
}

std::uint32_t reverse_mode(unsigned index) {
  if (index == 0) { return reverse0_mode; }
  return index == 8 ? reverse8_mode : 0;
}

bool declared_entry(const CodeVariant &variant, std::uint32_t address) {
  return std::ranges::contains(variant.entries, address) ||
         std::ranges::any_of(variant.interrupt_vectors,
                             [address](const auto &request) { return request.vector == address; });
}

struct Partitions {
  bool calls{};
  std::set<std::uint32_t> spans;
};

bool partitioned_call(const Instruction &op,
                      const CodeVariant &variant,
                      const LoopMap &loops,
                      const DelayPlan &delays) {
  if (!call_branch_instruction(op) || indirect_branch(op) || delayed(op) || variant.deferred_loop) {
    return false;
  }
  const auto target = branch_target(op);
  if (target == op.address || !std::ranges::contains(variant.entries, target)) { return false; }
  // Keep loop spans and branch delay slots in the same machine function.
  return std::ranges::none_of(loops,
                              [&](const auto &loop) {
                                return loop.second.contains(op.address) ||
                                       loop.second.contains(target);
                              }) &&
         std::ranges::none_of(delays, [target](const auto &delay) {
           return delay.second.first == target || delay.second.second == target;
         });
}

struct BlockCost {
  std::uint64_t instructions{1}, cycles{1};
};

struct UnitGrant {
  BlockCost cost;
  llvm::Value *memory;
};

struct LoopFrame {
  llvm::Value *index{}, *metadata{}, *matches{}, *address{}, *start{};
};

struct OverlappingLoopFetch {
  std::uint32_t child_end;
  LoopShape parent;
};

struct LoopConditionSample {
  llvm::Value *status{}, *enabled{}, *interrupt_clocks{};
};

struct LoopFetchSample {
  const LoopShape *shape{};
  llvm::Value *enabled{}, *edited_end{}, *age{};
  bool returning{};
};

struct LoopAddressWrite {
  llvm::Value *raw{}, *selected{};
};

enum class RefillSample : std::uint8_t { instruction, whole_turn, call_return };

struct JumpFetch {
  unsigned clock;
  unsigned clocks_retired;
  llvm::Value *status{};
};

struct JumpRefill {
  std::vector<LoopShape> shapes;
  std::set<std::uint32_t> targets;
};

bool overlapping_tail(const LoopShape &child, const LoopShape &parent) {
  const auto gap = (parent.end - child.end) & maximum_pc;
  return child.address_units == parent.address_units && gap != 0 &&
         gap <= loop_fetch_distance * parent.address_units &&
         parent.contains((child.start - child.address_units) & maximum_pc);
}

bool overlapping_refill(const LoopShape &child, const LoopShape &parent) {
  return child.arithmetic() && !child.short_body() && overlapping_tail(child, parent);
}

bool late_arithmetic_call(const LoopShape &shape, std::uint32_t pc) {
  return shape.arithmetic() && !shape.short_body() &&
         ((shape.end - pc) & maximum_pc) < loop_decode_distance;
}

bool overlapping_short_tail(const LoopShape &child, const LoopShape &parent) {
  return child.short_body() && overlapping_tail(child, parent);
}

void debug_scope(llvm::DIBuilder &debug, llvm::Function &function, const std::string &filename) {
  auto *file = debug.createFile(filename, "");
  function.setSubprogram(
      debug.createFunction(file,
                           function.getName(),
                           function.getName(),
                           file,
                           0,
                           debug.createSubroutineType(debug.getOrCreateTypeArray({})),
                           0,
                           llvm::DINode::FlagZero,
                           llvm::DISubprogram::toSPFlags(false, true, true)));
}

void finalize_debug(llvm::Module &module, llvm::DIBuilder &debug) {
  // Retain inlined guest locations in adapters too; line zero has no guest attribution.
  for (auto &function : module) {
    if (function.isDeclaration()) { continue; }
    if (function.getSubprogram() == nullptr) { debug_scope(debug, function, "sharc-generated"); }
    auto *const unknown =
        llvm::DILocation::get(module.getContext(), 0, 0, function.getSubprogram());
    for (auto &block : function) {
      for (auto &instruction : block) {
        if (!instruction.getDebugLoc()) { instruction.setDebugLoc(unknown); }
      }
    }
  }
  debug.finalize();
}

struct PipelineWrites {
  bool pointer{};
  bool loop_counter{};
  bool loop_address{};
  bool mode{};
};

class Lowering {
public:
  Lowering(llvm::Module &module,
           llvm::DIBuilder &debug,
           const CompileOptions &options,
           const NativeAbi &abi,
           LinkedIoCallbacks linked_io,
           const CodeVariant &variant,
           bool code_transitions,
           const Partitions &partitions,
           std::vector<Instruction> instructions,
           const NativeUnit &unit,
           const LoopPlan &loops,
           const DelayPlan &delays,
           PipelineWrites writes,
           const VisaPipelineSamples &visa_pipeline_samples)
      : module_(module),
        memory_mode_(options.memory_mode),
        owner_io_boundaries_(options.owner_io_boundaries),
        local_cycle_fences_(options.local_cycle_fences),
        execution_mode_(options.mode),
        code_transitions_(code_transitions),
        partitions_(partitions),
        stack_pointer_effects_(writes.pointer),
        loop_counter_writes_(writes.loop_counter),
        loop_address_writes_(writes.loop_address &&
                             std::ranges::any_of(loops.shapes,
                                                 [](const auto &entry) {
                                                   return entry.second.counted() &&
                                                          !entry.second.short_body();
                                                 })),
        deferred_loops_(loops.deferred),
        tracks_mode_writes_(writes.mode),
        tracks_mode2_writes_(std::ranges::any_of(instructions, writes_mode2)),
        abi_(abi),
        linked_io_(linked_io),
        unit_(unit),
        variant_(variant),
        delays_(delays),
        visa_pipeline_samples_(visa_pipeline_samples),
        loop_shapes_(loops.shapes),
        reentry_calls_(loops.reentry_calls),
        aborts_(loops.aborts),
        jump_ends_(loops.jump_ends),
        short_nested_(loops.short_nested),
        not_lce_(loops.not_lce),
        lce_endpoints_(loops.lce_endpoints),
        short_parent_tails_(loops.short_parent_tails),
        lce_slots_(loops.lce_slots),
        long_tail_indices_(loops.long_tail_indices),
        long_tail_count_(loops.long_tail_count),
        instructions_(std::move(instructions)),
        entry_address_(unit.entry),
        context_(unit.context),
        builder_(module.getContext()) {
    function_ = abi_.body(unit);
    function_->addFnAttr(llvm::Attribute::NoUnwind);
    debug_scope(debug, *function_, "sharc-variant-" + std::to_string(variant.id));
  }

  void emit();

private:
  llvm::Value *memory_binding(std::size_t region, bool writing) {
    return pointer(register_pointer_count + region +
                   (writing ? variant_.layout.regions.size() : 0));
  }

  bool host_protected(const RegionLayout &layout) const {
    return memory_mode_ == CompileOptions::MemoryMode::direct && native_backing(layout, true) &&
           layout.view == MemoryView::normal_word && layout.count == (std::uint64_t{1} << 32);
  }

  bool owner_events_possible() const {
    return runtime_io_ || tracks_mode2_writes_ ||
           (code_transitions_ && (code_alias_buses_[0] || code_alias_buses_[1]));
  }

  llvm::Value *owner_stop_pending() {
    return builder_.CreateICmpNE(load(8, owner_events_slot), builder_.getInt8(0));
  }

  llvm::Type *vector_type(unsigned bits) const {
    return llvm::FixedVectorType::get(llvm::IntegerType::get(module_.getContext(), bits), 2);
  }

  llvm::Constant *vector(unsigned bits, std::uint64_t value) const {
    return llvm::ConstantVector::getSplat(
        llvm::ElementCount::getFixed(2),
        llvm::ConstantInt::get(llvm::IntegerType::get(module_.getContext(), bits), value));
  }

  llvm::Value *pointer(llvm::Value *slot) {
    auto *owner = builder_.GetInsertBlock()->getParent();
    auto *address = builder_.CreateGEP(builder_.getPtrTy(), owner->getArg(0), slot);
    return builder_.CreateLoad(builder_.getPtrTy(), address);
  }

  llvm::Value *pointer(std::size_t slot) { return pointer(builder_.getInt64(slot)); }

  llvm::Value *load(unsigned bits, std::size_t slot) {
    return builder_.CreateLoad(llvm::IntegerType::get(module_.getContext(), bits), pointer(slot));
  }

  void store(llvm::Value *value, std::size_t slot) { builder_.CreateStore(value, pointer(slot)); }

  llvm::Value *stack_cell(llvm::Value *index) {
    return builder_.CreateInBoundsGEP(builder_.getInt32Ty(), pointer(stack_slot), index);
  }

  llvm::Value *loop_cell(std::size_t slot, llvm::Value *index, unsigned bits = 32) {
    return builder_.CreateInBoundsGEP(
        llvm::IntegerType::get(module_.getContext(), bits), pointer(slot), index);
  }

  llvm::Value *short_cell(ShortLoopWord slot) {
    return builder_.CreateInBoundsGEP(
        builder_.getInt64Ty(), pointer(short_loop_slot), builder_.getInt64(slot));
  }

  llvm::Value *short_word(ShortLoopWord slot) {
    return builder_.CreateLoad(builder_.getInt64Ty(), short_cell(slot));
  }

  void write_short(ShortLoopWord slot, llvm::Value *word) {
    builder_.CreateStore(word, short_cell(slot));
  }

  std::size_t data_slot(unsigned lane, unsigned reg) const {
    const auto bank_bit = reg < 8 ? low_bank_mode : high_bank_mode;
    const auto bank = (context_ & bank_bit) != 0 ? 1U : 0U;
    return (lane * 32) + (bank * 16) + reg;
  }

  llvm::Value *pair(llvm::Value *x, llvm::Value *y, unsigned bits) {
    auto *partial = builder_.CreateInsertElement(
        llvm::PoisonValue::get(vector_type(bits)), x, builder_.getInt32(0));
    return builder_.CreateInsertElement(partial, y, builder_.getInt32(1));
  }

  llvm::Value *flag(llvm::Value *predicate, std::uint32_t mask) {
    return builder_.CreateSelect(predicate, vector(32, mask), vector(32, 0));
  }

  llvm::Value *bit(llvm::Value *status, std::uint32_t mask) {
    return builder_.CreateICmpNE(builder_.CreateAnd(status, vector(32, mask)), vector(32, 0));
  }

  llvm::Value *fixed_word(llvm::Value *raw) {
    return builder_.CreateTrunc(builder_.CreateLShr(raw, vector(64, raw_extension_bits)),
                                vector_type(32));
  }

  llvm::Value *raw_words(llvm::Value *words) {
    return builder_.CreateShl(builder_.CreateZExt(words, vector_type(64)),
                              vector(64, raw_extension_bits));
  }

  llvm::Value *pending_astat(const Values &values, unsigned phase) {
    return builder_.CreateIsNotNull(
        builder_.CreateAnd(values[dag_history_value], builder_.getInt32(phase)));
  }

  llvm::Value *unit_admitted(const Values &values, const UnitGrant &grant) {
    const auto [cost, memory] = grant;
    auto *enough_instructions = builder_.CreateICmpUGE(values[instruction_remaining_value],
                                                       builder_.getInt64(cost.instructions));
    auto *enough_cycles =
        builder_.CreateICmpUGE(values[cycle_remaining_value], builder_.getInt64(cost.cycles));
    auto *pending =
        builder_.CreateOr(pending_astat(values, history_astat_mask), pending_mode_write(values));
    auto *clean_status = builder_.CreateNot(pending);
    return builder_.CreateAnd(builder_.CreateAnd(memory, clean_status),
                              builder_.CreateAnd(enough_instructions, enough_cycles));
  }

  llvm::Type *state_type(std::size_t index) {
    if (index < status_value || index == fifo_value) { return vector_type(64); }
    if (index < instruction_remaining_value || index == fifo_pointer_value) {
      return vector_type(32);
    }
    if (index >= accumulator_value) { return vector_type(accumulator_bits); }
    if (index == hazard_value) { return builder_.getIntNTy(hazard_bits); }
    if (index == tail_value || index == astat_written_value) { return builder_.getInt1Ty(); }
    if (index >= dag_history_value || index == pc_stack_depth_value ||
        index == interrupt_latch_value) {
      return builder_.getInt32Ty();
    }
    return builder_.getInt64Ty();
  }

  Node node(const std::string &name) {
    Node result;
    result.block = llvm::BasicBlock::Create(module_.getContext(), name, function_);
    llvm::IRBuilder<> start(result.block);
    for (std::size_t i = 0; i < state_value_count; ++i) {
      if (i == retirement_stamp_value && !owner_io_boundaries_) { continue; }
      if (i >= fifo_value ? !uses_fifo_ : i >= accumulator_value && !uses_multiplier_) { continue; }
      if (i >= index_value && i < accumulator_value && dag_[i - index_value] == nullptr) {
        continue;
      }
      result.phi[i] = start.CreatePHI(state_type(i), 2);
    }
    return result;
  }

  void jump(const Node &target, const Values &values) {
    target.incoming(values, builder_.GetInsertBlock());
    builder_.CreateBr(target.block);
  }

  void exit(const Values &values, llvm::Value *pc, NativeExit reason) {
    exit(values, pc, builder_.getInt64(static_cast<std::uint64_t>(reason)));
  }

  void exit(const Values &values, llvm::Value *pc, llvm::Value *reason) {
    auto *predecessor = builder_.GetInsertBlock();
    exit_.incoming(values, predecessor);
    exit_pc_->addIncoming(pc, predecessor);
    exit_reason_->addIncoming(reason, predecessor);
    builder_.CreateBr(exit_.block);
  }

  llvm::Value *condition(const Values &values, unsigned code);
  llvm::Value *condition(const Values &values, const Instruction &op);
  llvm::Value *compute_condition(const Values &values, const Instruction &op);
  Arithmetic arithmetic(const Values &values, const Compute &compute, unsigned opcode);
  Arithmetic floating(const Values &before, const Compute &compute, FloatingOp operation);
  Arithmetic multiplier(Values &values, const Compute &compute, llvm::Value *selected);
  Arithmetic multifunction(Values &values,
                           const Values &before,
                           const Compute &compute,
                           llvm::Value *selected);
  void compute_instruction(Values &values,
                           const Values &before,
                           const Compute &compute,
                           llvm::Value *selected);
  Arithmetic move_accumulator(Values &values, const Compute &compute, llvm::Value *selected);
  Arithmetic multiplier_result(const Values &values, llvm::Value *value, MultiplierFormat format);
  llvm::Value *product(const Values &values, const Compute &compute);
  llvm::Value *round_accumulator(llvm::Value *value);
  llvm::Value *q31_word(llvm::Value *value);
  llvm::Value *q31_accumulator(llvm::Value *value);
  llvm::Value *round_q31(llvm::Value *value);
  Arithmetic q31_result(const Values &values, llvm::Value *sum, bool saturated);
  Arithmetic multiplier_q31(
      Values &values, const Compute &compute, llvm::Value *selected, unsigned bank, bool saturated);
  llvm::Value *saturate_accumulator(llvm::Value *value, MultiplierFormat format);
  void load_accumulators(Values &values);
  void spill_accumulator(unsigned bank, llvm::Value *value);
  void write_accumulator(Values &values, unsigned bank, llvm::Value *value, llvm::Value *selected);
  FixedResult word_step(llvm::Value *input, bool decrement);
  Arithmetic shifter(const Values &values, const Compute &compute);
  Arithmetic shifter_result(const Values &values, ShifterResult result);
  ShifterResult shifting(const Values &values, const Compute &compute, ShiftOperands operands);
  ShifterResult single_bit(unsigned opcode, ShiftOperands operands);
  ShifterResult shift_field(const Values &values, const Compute &compute, ShiftOperands operands);
  ShifterResult leading_bits(const Values &values, unsigned opcode, llvm::Value *source);
  llvm::Value *fifo_operand(const Values &values, const Compute &compute);
  llvm::Value *fifo_length(const Values &values, const Compute &compute);
  void guard_fifo(const Values &values, const Instruction &op, bool partial);
  Arithmetic
  bit_fifo(Values &values, const Values &before, const Compute &compute, llvm::Value *selected);
  void load_fifo(Values &values);
  void spill_fifo(const Values &values);
  Arithmetic status_result(const Values &values,
                           const FixedResult &result,
                           llvm::Value *x,
                           llvm::Value *y,
                           unsigned opcode);
  void instruction(Values &values,
                   const Instruction &op,
                   bool partial,
                   llvm::Value *stall,
                   HardwareTurnPlan plan = {});
  void guard_control_memory_source(const Values &values,
                                   const Instruction &op,
                                   const MemoryOperands &operands,
                                   bool partial);
  void memory_instruction(Values &values,
                          const Instruction &op,
                          bool partial,
                          llvm::Value *stall,
                          const MemoryRead *program_read,
                          llvm::Value *direct);
  bool normal_packet(const Instruction &op);
  void data_transfer(Values &values,
                     const Instruction &op,
                     bool partial,
                     llvm::Value *stall,
                     HardwareTurnPlan plan);
  void parallel_memory_instruction(Values &values,
                                   const Instruction &op,
                                   bool partial,
                                   HardwareTurnPlan plan,
                                   const PacketBindings &direct);
  void modify_instruction(Values &values, const Instruction &op, bool linear);
  void dag_modify(
      Values &values, IndexModify modify, llvm::Value *delta, bool circular, llvm::Value *selected);
  void dag_overflow(Values &values, unsigned index, llvm::Value *overflow);
  void latch_memory_event(Values &values,
                          llvm::Value *raised,
                          std::uint32_t sticky,
                          std::uint32_t interrupt);
  llvm::Value *planned_pointer(const MemoryPlan &plan, llvm::Value *address, unsigned transfer);
  bool plan_changing_memory(const Instruction &op, const MemoryMove &move);
  llvm::Value *effective_address(const MemoryMove &move, llvm::Value *index, llvm::Value *delta);
  void postmodify_memory(Values &values,
                         const MemoryMove &move,
                         llvm::Value *selected,
                         bool linear = false);
  void resolve_memory(const Values &values,
                      const Instruction &op,
                      const MemoryMove &move,
                      MemoryWord &word,
                      llvm::Value *callback);
  std::optional<NativeExit>
  memory_region_failure(const MemoryMove &move, llvm::Value *callback, std::size_t region) const;

  void memory_failure(const Values &values,
                      const Instruction &op,
                      const MemoryMove &move,
                      llvm::Value *address,
                      NativeExit reason) {
    memory_failure(values, op, builder_.getInt64(static_cast<unsigned>(reason)), move, address);
  }

  void memory_failure(const Values &values,
                      const Instruction &op,
                      llvm::Value *reason,
                      const MemoryMove &move,
                      llvm::Value *address);
  WordPages word_pages(const MemoryMove &move);

  const WordPages &page_map(const MemoryMove &move) {
    auto &map = word_maps_[static_cast<std::size_t>(move.space)][move.write ? 1U : 0U];
    if (!map) { map = word_pages(move); }
    return *map;
  }

  std::pair<llvm::Value *, llvm::Value *>
  tagged_pointer(const WordPages &map, llvm::Value *guest, bool pair);
  llvm::Value *normal_binding(const Instruction &op,
                              const MemoryMove &move,
                              llvm::Value *guest,
                              llvm::BasicBlock *slow);

  bool mixed_banks() const {
    // Small layouts still fold well inline, especially with a constant address.
    constexpr std::size_t shared_walk_threshold = 10;
    return memory_mode_ == CompileOptions::MemoryMode::exact && variant_.layout.ordinary_regions &&
           variant_.layout.regions.size() >= shared_walk_threshold;
  }

  void walk_regions(const MemoryMove &move,
                    MemoryWord &word,
                    llvm::Value *callback,
                    llvm::function_ref<void(NativeExit)> on_failure);
  llvm::Function *memory_lookup(const MemoryMove &move, bool expected, bool callback);
  llvm::Value *transfer_address(const Values &values, const MemoryMove &move);
  void return_binding(llvm::Function *lookup,
                      llvm::Value *host,
                      llvm::Value *view,
                      NativeExit error = NativeExit::bound);
  MemoryOperands memory_operands(const Values &values,
                                 const Instruction &op,
                                 const MemoryMove &move,
                                 bool partial,
                                 MemoryIssue issue = {});
  void select_memory_callback(const MemoryMove &move, MemoryOperands &operands);
  void planned_memory_operands(const Instruction &op,
                               const MemoryMove &move,
                               bool simd_pair,
                               MemoryOperands &operands,
                               llvm::Value *direct);
  llvm::Value *packed_view_at(const MemoryMove &move, llvm::Value *address);
  llvm::Value *memory_view(const MemoryMove &move, llvm::Value *address);
  llvm::Value *wide_memory_view(const MemoryMove &move, llvm::Value *view);
  void resolve_masked_explicit(const Values &values,
                               const Instruction &op,
                               const MemoryMove &move,
                               bool simd_pair,
                               MemoryOperands &operands);
  void memory_pair(const MemoryMove &move, bool simd_pair, MemoryOperands &operands);
  void observe_memory_alignment(Values &values, const MemoryOperands &operands);
  void plan_code_writes();
  void build_instruction_nodes();
  llvm::Value *check_code_store(const Values &values,
                                const Instruction &op,
                                const MemoryMove &move,
                                const MemoryOperands &operands,
                                unsigned lane);

  llvm::ConstantInt *view_tag(MemoryView view) {
    return builder_.getInt8(static_cast<std::uint8_t>(view));
  }

  template <typename Emit>
  llvm::Value *optional_memory(llvm::Value *enabled, Emit emit, llvm::Value *skipped) {
    if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(enabled)) {
      return constant->isZero() ? skipped : emit();
    }
    auto *from = builder_.GetInsertBlock();
    auto *access = llvm::BasicBlock::Create(module_.getContext(), "memory.implicit", function_);
    auto *done = llvm::BasicBlock::Create(module_.getContext(), "memory.pair", function_);
    builder_.CreateCondBr(enabled, access, done);
    builder_.SetInsertPoint(access);
    auto *value = emit();
    auto *completed = builder_.GetInsertBlock();
    builder_.CreateBr(done);
    builder_.SetInsertPoint(done);
    if (skipped == nullptr) { return nullptr; }
    auto *joined = builder_.CreatePHI(skipped->getType(), 2);
    joined->addIncoming(skipped, from);
    joined->addIncoming(value, completed);
    return joined;
  }

  MemoryRead memory_transfer(const Values &values,
                             const Instruction &op,
                             const MemoryMove &move,
                             const MemoryOperands &operands);
  llvm::Value *uses_callback(const MemoryOperands &operands);
  void guard_owner_io(const Values &values,
                      const Instruction &op,
                      llvm::Value *uses_owner,
                      bool partial);
  void route_stores(const Values &values,
                    const Instruction &op,
                    const MemoryMove &move,
                    MemoryOperands &operands,
                    llvm::Value *uses_owner,
                    bool partial);
  llvm::Value *direct_word(const MemoryMove &move, const MemoryWord &word, llvm::Value *payload);
  llvm::Value *memory_word(const Values &values,
                           const Instruction &op,
                           const MemoryMove &move,
                           const MemoryOperands &operands,
                           unsigned lane);
  llvm::Value *store_word(const Values &values,
                          const Instruction &op,
                          const MemoryMove &move,
                          const MemoryOperands &operands,
                          unsigned lane);
  llvm::Value *load_word(llvm::Value *payload, llvm::Value *view);
  llvm::Value *high_memory_word(const MemoryOperands &operands, const MemoryRead &read);
  llvm::Value *primary_memory_raw(const MemoryMove &move,
                                  const MemoryOperands &operands,
                                  const MemoryRead &read);
  void write_memory_register(Values &values, unsigned reg, llvm::Value *raw, llvm::Value *enabled);
  void memory_writeback(Values &values,
                        const MemoryMove &move,
                        const MemoryOperands &operands,
                        const MemoryRead &read);
  void finish(Values values, std::uint32_t next, bool partial);
  void finish_instruction(Values values, const Instruction &op, std::uint32_t next, bool partial);
  void observe_program_cache_access();
  void readmit(const Values &values, std::uint32_t next);
  void credit(Values &values,
              llvm::Value *count,
              llvm::Value *cycles,
              bool partial,
              llvm::Value *final_issue_offset = nullptr);
  void stamp_retirement(Values &values, Retirement retirement);
  llvm::Value *retirement_stamp_address();
  llvm::Value *group_issue_offset(llvm::Value *count, const InstructionCompletion &completion);
  void initial_grant_values(Values &values);
  void block_interrupt_after_loop_sample(const Values &values, llvm::Value *clocks = nullptr);
  llvm::Value *short_sample_shadow(const Values &values, llvm::Value *late_sample, bool credited);
  void advance_lce(llvm::Value *cycles, std::size_t slot);
  llvm::Value *lce_age(llvm::Value *tail);
  void complete(Values values,
                const Instruction &op,
                bool partial,
                llvm::Value *lanes,
                const InstructionCompletion &completion);
  void
  delayed_slot(const Values &values, const Instruction &op, bool partial, llvm::Value *old_status);
  void leave_delay_start(const Values &values,
                         const Instruction &op,
                         bool partial,
                         llvm::Value *pending);
  void redirect(Values values, const Instruction &op, llvm::Value *target, bool partial);
  void plan_jump_refills();
  [[nodiscard]] bool prepared_jump_target(const Instruction &op, std::uint32_t target) const;
  llvm::Value *jump_fetch(Values &values,
                          llvm::Value *target,
                          const Instruction &op,
                          llvm::Value *fetch,
                          JumpFetch position);
  llvm::Value *pack_delayed_target(llvm::Value *target, std::uint32_t phase, llvm::Value *fetch);
  [[nodiscard]] bool delay_boundary(std::uint32_t pc) const;
  [[nodiscard]] bool sequencer_boundary(std::uint32_t pc) const;
  void guard_native_instruction(Values &values, const Instruction &op, bool partial);
  void plan_hardware_loops(const LoopMap &shapes);
  void plan_short_body(const LoopShape &shape);
  void plan_overlapping_loop_fetches(const LoopMap &shapes);
  void plan_hardware_grants(const LoopMap &shapes);
  bool bounded_visa_body(const LoopShape &shape, std::span<const Instruction> body) const;
  using SavedPlans = std::vector<std::pair<MemoryPlan *, MemoryPlan>>;
  llvm::Value *plan_visa_banks(const Values &values,
                               const LoopShape &shape,
                               llvm::Value *turns,
                               SavedPlans &saved);
  [[nodiscard]] const LoopShape *complete_long_counted_shape(const Instruction &setup) const;
  void admit_complete_long_counted(const Values &values, const Instruction &setup);
  CountedDagUpdates counted_dag_updates(const Values &values, const LoopShape &shape);
  CountedDagRing
  counted_dag_ring(const Values &values, const CountedDagUpdates &updates, unsigned count);
  void emit_complete_long_counted(Values values,
                                  const Instruction &setup,
                                  const LoopShape &shape,
                                  unsigned count,
                                  const CountedDagRing *ring);
  void admit_hardware_turns(const Values &values, const LoopShape &shape);
  [[nodiscard]] bool groups_program_cache_access(const LoopShape &shape,
                                                 bool bounded = false) const;
  [[nodiscard]] bool can_admit_linear_dag(const LoopShape &shape) const;
  [[nodiscard]] bool can_admit_monotone_dag(const LoopShape &shape) const;
  llvm::Value *
  monotone_dag_turns(const Values &values, const CountedDagUpdates &updates, llvm::Value *turns);
  llvm::Value *linear_update(const Values &values, unsigned reg, llvm::Value *after);
  llvm::Value *linear_dag_turns(const Values &values, const LoopShape &shape, llvm::Value *turns);
  [[nodiscard]] bool narrow_mac_shape(const LoopShape &shape) const;
  [[nodiscard]] bool can_admit_narrow_mac(const LoopShape &shape) const;
  llvm::Value *narrow_mac_turns(const Values &values, const LoopShape &shape, llvm::Value *turns);
  std::pair<llvm::Value *, llvm::Value *>
  mac_reduction(const Values &values, const Instruction &op, llvm::Value *turns);
  [[nodiscard]] const LoopShape *complete_short_mac_shape(const Instruction &setup,
                                                          bool bounded = false) const;
  void admit_complete_short_mac(const Values &values, const Instruction &setup);
  void finish_complete_short_mac(Values values,
                                 const Instruction &setup,
                                 llvm::Value *sum,
                                 const LoopShape &shape,
                                 unsigned count);
  void materialize_mac(Values &values,
                       llvm::Value *sum,
                       const Instruction &op,
                       llvm::Value *turns,
                       bool linear_final_update);
  void emit_mac_reduction(llvm::Value *sum,
                          Values values,
                          const LoopFrame &frame,
                          llvm::Value *count,
                          const LoopShape &shape,
                          llvm::Value *turns);
  [[nodiscard]] bool can_group_short_counted_tail(const LoopShape &shape,
                                                  bool bounded = false) const;
  void finish_short_counted_tail(Values values,
                                 const LoopShape &shape,
                                 llvm::Value *count,
                                 llvm::Value *remaining);
  void finish_counted_turns(Values &values,
                            const LoopFrame &frame,
                            llvm::Value *count,
                            const LoopShape &shape,
                            llvm::Value *turns);
  void finish_counted_prefix(Values &values, const LoopShape &shape, llvm::Value *count);
  void emit_hardware_turns(const Node &body,
                           const LoopFrame &frame,
                           llvm::Value *count,
                           const LoopShape &shape,
                           HardwareTurnPlan plan);
  void loop_push(Values &values, const Instruction &op, bool partial);

  struct LoopStackMove {
    llvm::Value *depth{};
    llvm::Value *releases_pc{};
  };

  [[nodiscard]] LoopStackMove
  guard_explicit_loop_stack(const Values &values, const Instruction &op, bool partial);

  struct ActiveLoopPop {
    llvm::Value *single;
    llvm::Value *nested;
  };

  [[nodiscard]] ActiveLoopPop
  qualified_active_loop_pop(const Values &values, const Instruction &op, llvm::Value *depth);
  [[nodiscard]] llvm::Value *
  nested_loop_pop(const Values &values, const LoopShape &inner, std::uint32_t pc);
  void move_loop_stack(Values &values, llvm::Value *depth, bool push);
  void stack_control_instruction(Values &values,
                                 const Instruction &op,
                                 bool partial,
                                 llvm::Value *stall);
  [[nodiscard]] bool delayed_idle_jump(const Instruction &op) const;
  void guard_deferred_loop(const Values &values, const Instruction &op, bool partial);
  void suspend_short_parent(Values &values,
                            const Instruction &op,
                            const LoopShape &parent,
                            unsigned words,
                            llvm::Value *active);
  void resume_short_parent(Values &values,
                           const LoopShape &child,
                           const LoopShape &parent,
                           llvm::Value *done = nullptr);
  void loop_pop(Values &values, const LoopFrame &frame);
  void project_counted_stack(Values &values,
                             const LoopShape &shape,
                             unsigned initial_count,
                             unsigned terminal_count);
  void
  guard_loop_abort(const Values &values, const Instruction &op, llvm::Value *lanes, bool partial);
  void retire_loop_abort(Values &values, const LoopShape &shape);
  llvm::Value *jump_target(const Values &values, const Instruction &op);
  [[nodiscard]] std::size_t counted_tail_slot_for(const LoopShape &shape) const;
  [[nodiscard]] std::uint64_t counted_tail_word(const LoopShape &shape) const;
  llvm::Value *counted_tail_matches(const LoopShape &shape);
  void save_counted_tail(const LoopShape &shape, llvm::Value *age, bool returning);
  void clear_counted_tail(const LoopShape &shape, llvm::Value *enabled = nullptr);
  llvm::Value *
  abort_target_in_parent(llvm::Value *target, const Values &values, llvm::Value *already_exited);
  void loop_status(Values &values, llvm::Value *depth);
  [[nodiscard]] LoopFrame owned_loop(const Values &values);
  [[nodiscard]] LoopFrame active_loop(const Values &values, const LoopShape &shape);
  llvm::Value *repeat_scheduled(const LoopFrame &frame);
  void clear_loop_repeat(const LoopFrame &frame);
  void loop_fetch(Values &values,
                  const LoopShape &shape,
                  llvm::Value *enabled,
                  bool returning = false,
                  llvm::Value *age = nullptr);
  void commit_loop_fetch(Values &values, const LoopFrame &frame, LoopFetchSample sample);
  void loop_test(Values &values, const LoopShape &shape, LoopConditionSample sample);
  [[nodiscard]] llvm::Value *refill_at(llvm::Value *refill, std::uint32_t child_end);
  void overlapping_loop_fetches(Values &values,
                                std::uint32_t pc,
                                llvm::Value *refill,
                                RefillSample sample = RefillSample::instruction,
                                llvm::Value *refill_clocks = nullptr);
  void loop_samples(Values &values,
                    llvm::Value *old_status,
                    std::uint32_t pc,
                    llvm::Value *refill,
                    RefillSample sample = RefillSample::instruction,
                    bool fetch_already_sampled = false);
  void sample_loop_fetch(Values &values,
                         const LoopShape &shape,
                         std::uint32_t pc,
                         llvm::Value *refill,
                         RefillSample sample);
  void loop_refill(Values &values, const Instruction &op);
  void check_loop_end(const Values &values, const Instruction &op, bool partial);

  struct ShortLookahead {
    llvm::Value *fetch{}, *decode{}, *decode_lag{};
  };

  struct ShortRetirement {
    llvm::Value *left{}, *old_status{};
    // Clocks still to credit at the retirement boundary, null after a return fill.
    llvm::Value *clocks{};
  };

  struct ShortFetchWindow {
    llvm::Value *before{}, *after{}, *old_status{}, *decode_lag{};
  };

  void write_short_addresses(ShortLookahead addresses, llvm::Value *live);
  ShortLookahead project_short_parent(ShortLookahead stages,
                                      const LoopShape &child,
                                      const LoopShape &parent,
                                      llvm::Value *resumes);
  llvm::Value *short_flag(llvm::Value *descriptor, std::uint64_t mask);
  llvm::Value *short_active(const LoopShape &shape, llvm::Value *left);
  void setup_short_loop(const LoopShape &shape, llvm::Value *count);
  void short_loop_retirement(Values values,
                             const Instruction &op,
                             const LoopShape &shape,
                             llvm::Value *old_status,
                             bool partial);
  void short_loop_counter(Values &values,
                          std::uint32_t pc,
                          const LoopShape &shape,
                          llvm::Value *descriptor,
                          bool after_credit = false);
  llvm::Value *
  short_exit_descriptor(llvm::Value *descriptor, const Values &values, llvm::Value *previous_depth);
  llvm::Value *short_words_after(llvm::Value *remaining, const LoopShape &shape);
  llvm::Value *short_loop_test(Values &values,
                               const LoopShape &shape,
                               ShortRetirement retirement,
                               bool after_credit = false);
  llvm::Value *short_loop_refill(const LoopShape &shape, llvm::Value *done);
  llvm::Value *
  short_stage(const LoopShape &shape, std::uint32_t pc, llvm::Value *left, unsigned lag);
  ShortLookahead short_lookahead(std::uint32_t pc,
                                 const LoopShape &shape,
                                 llvm::Value *left,
                                 bool saved_parent = false);
  void short_loop_observation(Values &values,
                              const Instruction &op,
                              const LoopShape &shape,
                              ShortRetirement retirement);
  void observe_short_fetches(Values &values,
                             const LoopShape &shape,
                             ShortLookahead stages,
                             ShortRetirement retirement,
                             bool after_credit);
  ShortLookahead overlapping_short_fetches(Values &values,
                                           const LoopShape &shape,
                                           ShortLookahead stages,
                                           ShortRetirement retirement,
                                           bool after_credit);
  llvm::Value *short_fetch_crossed(ShortFetchWindow window, unsigned offset);
  ShortLookahead redirect_short_parent(ShortLookahead stages,
                                       const LoopShape &child,
                                       const LoopShape &parent,
                                       ShortFetchWindow window,
                                       llvm::Value *selected);
  void retire_short_observation(std::uint32_t pc);
  void
  loop_backedge(const Values &values, const Instruction &op, const LoopShape &shape, bool partial);
  void
  loop_retirement(Values &values, const Instruction &op, llvm::Value *old_status, bool partial);
  llvm::Value *branch_lanes(const Values &values, const Instruction &op, bool partial);
  llvm::Value *branch_taken(llvm::Value *lanes);
  void instruction_guard(const Values &values,
                         const Instruction &op,
                         llvm::Value *allowed,
                         bool partial,
                         NativeExit reason = NativeExit::unsupported_stack);
  void stack_status(Values &values);
  void push_pc(Values &values, llvm::Value *address);
  void
  status_stack_instruction(Values &values, const Instruction &op, bool partial, llvm::Value *stall);
  llvm::Value *effective_mode_mask(llvm::Value *cycle);
  void call(Values &values, const Instruction &op, bool partial);
  llvm::Value *loop_call_address(Values &values, const Instruction &op, const LoopShape &shape);
  llvm::Value *parent_exit_before_call(const LoopShape &shape, std::uint32_t pc);
  llvm::Value *enclosing_call_live(const Values &values, const LoopShape &shape, std::uint32_t pc);
  llvm::Value *
  call_termination_tag(const Values &values, const Instruction &op, llvm::Value *terminated);
  llvm::Value *suspend_short_call(Values &values, const Instruction &op, const LoopShape &shape);
  [[nodiscard]] bool overlapping_short_call(const LoopShape &shape) const;
  void transfer_call_state(llvm::Value *depth, bool saving);
  void suspend_call_state(const Values &values, llvm::Value *live);
  void restore_short_call(Values &values,
                          const LoopShape &shape,
                          std::uint32_t pc,
                          llvm::Value *payload);
  llvm::Value *resume_short_count(Values &values,
                                  const LoopShape &shape,
                                  std::uint32_t pc,
                                  llvm::Value *payload);
  BranchTarget pop(Values &values, const Instruction &op, bool partial);
  void guard_interrupt_clear(const Values &values,
                             const Instruction &op,
                             llvm::Value *lanes,
                             bool partial);
  void leave_reduced_interrupt(const Values &values, BranchTarget target);
  llvm::Value *plain_short_return(llvm::Value *payload);
  llvm::Value *check_loop_return(const Values &values,
                                 const Instruction &op,
                                 llvm::Value *popped_depth,
                                 bool partial);
  void restore_loop_tail(llvm::Value *tail);
  void resume_loop_tail(const Values &values, llvm::Value *target);
  void finish_loop_return(Values &values, const Instruction &op);
  void finish_enclosing_tail(Values &values,
                             const LoopShape &shape,
                             std::uint32_t pc,
                             llvm::Value *payload);
  void return_to_caller(Values values, llvm::Value *target, bool partial);
  std::vector<BlockCost> block_costs() const;
  void transfer(const Values &values, std::uint32_t address);
  void emit_exits();
  void emit_exit(const Node &source, llvm::Value *pc, llvm::Value *reason, llvm::Function *target);
  void load_indices();
  void load_memory_indices(const MemoryMove &move);
  void load_modified_index(const Instruction &op);
  void load_dag(unsigned reg);
  void plan_dag_write(unsigned reg);
  llvm::Value *read_system_register(unsigned reg);
  void write_system_register(unsigned reg, llvm::Value *raw, llvm::Value *selected);
  void write_px(llvm::Value *word, llvm::Value *enabled);
  void system_instruction(Values &values, const Instruction &op, llvm::Value *stall, bool partial);
  void system_bit_instruction(Values &values, const Instruction &op);
  llvm::Value *change_system_bits(llvm::Value *word, llvm::Value *mask, SystemBitOperation op);
  void write_mode2(const Values &values,
                   const Instruction &op,
                   bool partial,
                   llvm::Value *memory_word = nullptr);
  void
  write_flag_bits(const Values &values, const Instruction &op, bool partial, llvm::Value *stall);
  llvm::Value *scalar_move_word(const Values &values, const Instruction &op);
  void write_flag_value(const Values &values,
                        const Instruction &op,
                        llvm::Value *word,
                        bool partial,
                        llvm::Value *stall);
  void
  write_parallel_control(Values &values, const Instruction &op, llvm::Value *stall, bool partial);
  void write_mode(const Values &values,
                  const Instruction &op,
                  llvm::Value *stall,
                  bool partial,
                  ControlWriteInput input = {});
  llvm::Value *mode_write_loop_ready(const Values &values,
                                     const Instruction &op,
                                     std::uint32_t write_mask,
                                     llvm::Value *changed);
  std::optional<std::uint32_t> mode_write_jump_target(const Instruction &op) const;
  void finish_mode_write(Values values, std::uint32_t next, bool partial);
  llvm::Value *updated_mode(const Values &values,
                            const Instruction &op,
                            llvm::Value *previous,
                            std::uint32_t mask,
                            llvm::Value *replacement);
  llvm::Value *pending_mode_write(const Values &values);
  llvm::Value *control_effect_deadline(const Values &values, llvm::Value *stall);
  llvm::Value *read_register(const Values &values, const Instruction &op, unsigned reg);
  std::optional<DelayedPipelineRead> delayed_pipeline_read(const Instruction &op,
                                                           unsigned reg) const;
  void guard_pipeline_address(const Values &values, const Instruction &op, bool partial);
  [[nodiscard]] std::uint32_t linear_pipeline_address(const Instruction &op, unsigned reg) const;
  llvm::Value *read_stack_register(const Values &values, unsigned reg);
  llvm::Value *pc_stack_depth(const Values &values);
  llvm::Value *pc_stack_top_present(llvm::Value *depth);
  llvm::Value *scalar_move_condition(const Values &values, const Instruction &op);
  llvm::Value *pending_pc_stack(const Values &values);
  llvm::Value *forwarded_pc_stack_depth(const Values &values);
  void apply_pc_stack_pointer(Values &values, llvm::Value *enabled);
  void apply_pc_stack_stall(Values &values, llvm::Value *stall);
  void guard_pc_stack_write(const Values &values,
                            const Instruction &op,
                            bool partial,
                            llvm::Value *releases_pc = nullptr);
  llvm::Value *guard_explicit_pc_pop(const Values &values,
                                     const Instruction &op,
                                     bool partial,
                                     llvm::Value *releases_pc);
  void guard_explicit_pc_push(const Values &values, const Instruction &op, bool partial);
  void guard_pc_stack_pointer_write(const Values &values,
                                    const Instruction &op,
                                    llvm::Value *enabled,
                                    bool partial);
  void guard_loop_counter_write(const Values &values, const Instruction &op, bool partial);
  void guard_loop_address_write(const Values &values,
                                const Instruction &op,
                                llvm::Value *selected,
                                bool partial);
  llvm::Value *loop_address_frame_live();
  void prepare_loop_address_write(Values &values, const Instruction &op, LoopAddressWrite operands);
  void guard_retargeted_loop(const Values &values,
                             const Instruction &op,
                             llvm::Value *lanes,
                             PipelineEffects pipeline);
  void sample_retargeted_loop(Values &values, std::uint32_t pc);
  llvm::Value *decrement_loop_counter(const LoopFrame &frame);
  void retargeted_backedge(const Values &values, std::uint32_t pc);
  void emit_retargeted_dispatch();
  void age_loop_counter_write(const Values &values,
                              const Instruction &op,
                              llvm::Value *stall,
                              bool partial);
  [[nodiscard]] bool loop_fetch_before_write(const Instruction &op, bool partial) const;
  void sample_before_loop_write(Values &values, const Instruction &op, bool partial);
  void mark_loop_counter_write(const Values &values, const Instruction &op);
  llvm::Value *stack_top(llvm::Value *depth, std::size_t slot, llvm::ConstantInt *empty_value);
  void write_register(Values &values, unsigned reg, llvm::Value *raw, llvm::Value *selected);
  void immediate_instruction(Values &values, const Instruction &op, bool partial);
  void write_interrupt_control(Values &values,
                               const Instruction &op,
                               llvm::Value *stall,
                               ControlWriteInput input = {});
  void write_mode_mask(const Values &values, ControlWriteInput input, llvm::Value *stall);
  void write_lirptl(const Values &values,
                    const Instruction &op,
                    llvm::Value *stall,
                    bool partial,
                    llvm::Value *memory_word = nullptr);
  void write_lane_status(Values &values, unsigned reg, llvm::Value *words, llvm::Value *selected);
  void
  register_instruction(Values &values, const Instruction &op, const Values &before, bool partial);
  llvm::Value *branch_address_stall(const Values &values, unsigned condition);
  llvm::Value *pipeline_stall(const Values &values, const Instruction &op);
  llvm::Value *elapsed_cycles(const Values &values);
  unsigned dag_access_tag(unsigned slot, bool paired = false) const;
  llvm::Value *loop_count_loaded(const Values &values);
  llvm::Value *loaded_tag(const Values &values, const Instruction &op);
  PipelineEffects
  begin_pipeline(Values &values, const Instruction &op, llvm::Value *lanes, bool partial);
  void retire_pipeline(Values &values, PipelineEffects effects);
  void plan_memory_aliases();
  [[nodiscard]] std::vector<llvm::Value *> plan_memory();
  [[nodiscard]] llvm::Value *plan_memory(const Instruction &op, const MemoryMove &move);
  std::pair<llvm::Value *, llvm::Value *> plan_pointer(const MemoryMove &move,
                                                       llvm::Value *address);
  void emit_instruction(std::size_t i, const std::optional<UnitGrant> &grant, bool dead_status);
  void emit_partial_instruction(std::size_t i);
  void plan_bound_runs();
  bool plain_packet(const Instruction &op);
  void issue_bound_run(std::size_t first, Values values);
  void issue_partial(Values &values, std::size_t i, const PacketBindings *bindings);
  [[nodiscard]] std::pair<llvm::BasicBlock *, llvm::Value *> emit_local_cycle_fence(
      const Values &values, llvm::Value *may_continue, llvm::BasicBlock &execute);
  [[nodiscard]] std::vector<bool> dead_alu_status() const;
  void plan_loops();
  void plan_outer_counted_loops();
  [[nodiscard]] bool immutable_outer_program() const;
  [[nodiscard]] bool outer_q31_chains(const OuterCountedLoop &outer) const;
  llvm::Value *outer_q31_range(std::span<const MemoryRead> reads, unsigned words);
  std::vector<MemoryRead> preread_outer_program(Values values,
                                                const LoopShape &shape,
                                                const CountedDagRing &ring,
                                                unsigned count);
  [[nodiscard]] std::optional<OuterCountedLoop> outer_counted_loop(std::size_t first,
                                                                   std::size_t last) const;
  [[nodiscard]] bool outer_counted_packet(const Instruction &op) const;
  [[nodiscard]] std::optional<OuterCountedLoop> outer_short_mac(std::size_t first,
                                                                std::size_t last) const;
  [[nodiscard]] bool outer_short_mac_tail(std::span<const Instruction> tail,
                                          const Instruction &packet,
                                          unsigned input_index) const;
  [[nodiscard]] const Instruction *bounded_mac_store(std::span<const Instruction> tail,
                                                     const Instruction &packet,
                                                     unsigned input_index) const;
  [[nodiscard]] bool native_mac_bank(const MemoryMove &move, std::size_t region) const;
  MacWindow
  mac_window(const MemoryMove &move, llvm::Value *first, llvm::Value *width_end, unsigned step);
  OuterMacMemory outer_mac_memory(const Values &values,
                                  const OuterCountedLoop &outer,
                                  OuterMacAdmission &admission);
  void admit_outer_short_mac(const Values &values,
                             const Instruction &start,
                             const OuterCountedLoop &outer);
  void emit_outer_short_mac(const Node &body,
                            const Instruction &start,
                            const OuterCountedLoop &outer,
                            BlockCost cost,
                            unsigned count,
                            llvm::Value *coefficients,
                            const OuterMacMemory &memory);
  llvm::Value *complete_counted_ready(const Values &values, bool bounded = false);
  void admit_outer_counted(const Values &values,
                           const Instruction &start,
                           const OuterCountedLoop &outer);
  void emit_outer_counted(const Node &body,
                          const Instruction &start,
                          const OuterCountedLoop &outer,
                          const CountedDagRing &ring,
                          BlockCost cost,
                          std::span<const MemoryRead> program_reads,
                          bool narrow_q31);
  void finish_outer_counted(Values values,
                            const Instruction &start,
                            const OuterCountedLoop &outer,
                            BlockCost cost,
                            llvm::Value *taken,
                            std::size_t interrupt_offset = 0);
  bool issue_complete_long_counted(Values &values,
                                   const Instruction &setup,
                                   const LoopShape &shape,
                                   unsigned count,
                                   const CountedDagRing *ring,
                                   bool issue_stack = true,
                                   std::span<const MemoryRead> program_reads = {});
  void complete_loop(Values values, const Instruction &op);
  [[nodiscard]] std::vector<std::optional<UnitGrant>>
  unit_grants(std::span<llvm::Value *const> memory);

  llvm::Module &module_;
  CompileOptions::MemoryMode memory_mode_;
  bool owner_io_boundaries_, local_cycle_fences_;
  ExecutionMode execution_mode_;
  bool runtime_io_{};
  bool code_transitions_{};
  const Partitions &partitions_;
  bool code_storage_known_{};
  bool stack_pointer_effects_{};
  bool loop_counter_writes_{};
  bool loop_address_writes_{};
  bool deferred_loops_{};
  bool tracks_mode_writes_{};
  bool tracks_mode2_writes_{};
  bool narrow_q31_{};
  std::array<bool, 2> code_alias_buses_{};
  std::array<llvm::MDNode *, 2> memory_alias_scopes_{};
  bool mark_outer_memory_{};
  const NativeAbi &abi_;
  LinkedIoCallbacks linked_io_;
  const NativeUnit &unit_;
  const CodeVariant &variant_;
  const DelayPlan &delays_;
  const VisaPipelineSamples &visa_pipeline_samples_;
  const LoopMap &loop_shapes_;
  const LoopMap &reentry_calls_;
  const LoopMap &aborts_;
  const std::map<std::uint32_t, std::vector<std::uint32_t>> &jump_ends_;
  const LoopMap &short_nested_;
  const LoopMap &not_lce_;
  const std::set<std::uint32_t> &lce_endpoints_;
  const std::set<std::uint32_t> &short_parent_tails_;
  const std::set<std::size_t> &lce_slots_;
  const std::map<std::uint32_t, std::size_t> &long_tail_indices_;
  std::size_t long_tail_count_;
  std::vector<Instruction> instructions_;
  std::uint32_t entry_address_;
  std::uint32_t context_;
  llvm::IRBuilder<> builder_;
  llvm::Function *function_{};
  std::map<std::uint32_t, std::size_t> addresses_;
  std::set<std::uint32_t> loop_address_edits_;
  Node retarget_dispatch_;
  llvm::PHINode *retarget_start_{};
  std::set<std::uint32_t> delay_slots_;
  std::set<std::uint32_t> timed_control_writes_;
  std::set<std::uint32_t> delayed_short_returns_;
  std::map<std::uint32_t, const Instruction *> delay_starts_, delay_ends_;
  std::map<std::uint32_t, LoopShape> loop_fetches_, loop_tests_, hardware_ends_;
  std::map<std::uint32_t, std::vector<OverlappingLoopFetch>> overlapping_fetches_;
  std::map<std::uint32_t, std::vector<LoopShape>> short_parents_;
  std::set<std::uint32_t> shifted_fetches_;
  std::map<std::uint32_t, JumpRefill> jump_refills_;
  std::map<std::uint32_t, LoopShape> hardware_grants_, short_bodies_;
  std::set<std::uint32_t> short_successors_;
  std::set<std::uint32_t> loop_setups_;
  std::set<std::uint32_t> clock_reads_, pipeline_address_reads_;
  std::vector<Node> admission_, fast_entry_, fast_, partial_;
  std::map<std::pair<std::uint32_t, MemorySpace>, MemoryPlan> memory_plan_;
  llvm::Value *memory_admitted_{};
  using LookupKey = std::tuple<MemorySpace, bool, bool, bool, bool>;
  std::map<LookupKey, llvm::Function *> memory_lookups_;
  std::array<std::array<std::optional<WordPages>, 2>, 2> word_maps_;
  llvm::Value *clock_sample_{};
  llvm::Value *pc_stack_write_{};
  llvm::Value *loop_count_written_{};
  std::set<unsigned> written_;
  std::set<unsigned> y_written_;
  std::array<bool, accumulator_banks> accumulator_written_{};
  bool uses_multiplier_{};
  bool uses_fifo_{}, fifo_written_{}, fifo_pointer_written_{};
  std::array<llvm::Value *, 64> dag_{};
  std::set<unsigned> dag_written_;
  bool interrupt_latch_written_{};
  bool has_plain_loop_returns_{};
  bool has_loop_sample_returns_{};
  bool has_short_loop_returns_{};
  bool has_enclosing_tail_returns_{};
  std::vector<BlockCost> costs_;
  std::map<std::size_t, std::size_t> bound_runs_;
  std::map<std::size_t, std::size_t> loop_headers_;
  std::map<std::uint32_t, OuterCountedLoop> outer_counted_;
  std::map<std::size_t, BlockCost> loop_ends_;
  bool stack_written_{};

  struct Transfer {
    Node source;
    llvm::Function *target;
  };

  std::map<std::uint32_t, Transfer> transfers_;
  Node exit_;
  llvm::PHINode *exit_pc_{}, *exit_reason_{};
};

llvm::Value *Lowering::condition(const Values &values, unsigned code) {
  if (flag_condition(code)) {
    const auto pin = (code & 15U) - first_flag_condition;
    auto *sample = builder_.CreateIsNotNull(
        builder_.CreateAnd(load(32, flags_slot), builder_.getInt32(1U << (2 * pin))));
    if ((code & 16U) != 0) { sample = builder_.CreateNot(sample); }
    return pair(sample, (context_ & simd_mode) != 0 ? sample : builder_.getFalse(), 1);
  }
  llvm::Value *result = vector(1, 1);
  auto *status = values[status_value];
  if (code != true_condition) {
    const auto base = code & 15U;
    auto *zero = bit(status, 1);
    auto *negative = bit(status, 4);
    auto *floating = bit(status, 1U << 10);
    auto *fixed_negative = negative;
    if ((context_ & saturation_mode) == 0) {
      fixed_negative = builder_.CreateXor(negative, bit(status, 2));
    }
    if (base == 0) {
      result = zero;
    } else if (base <= 2) {
      auto *floating_negative =
          base == 1 ? builder_.CreateAnd(negative, builder_.CreateNot(zero)) : negative;
      result = builder_.CreateSelect(floating, floating_negative, fixed_negative);
      if (base == 2) { result = builder_.CreateOr(result, zero); }
    } else {
      constexpr std::array<std::uint32_t, 16> masks{
          0, 0, 0, 8, 2, 128, 64, 2048, 4096, 0, 0, 0, 0, bit_test_flag, 1U << 14, 0};
      result = bit(status, masks[base]);
    }
    if ((code & 16U) != 0) { result = builder_.CreateNot(result); }
  }
  if ((context_ & simd_mode) == 0) {
    result = builder_.CreateInsertElement(result, builder_.getFalse(), builder_.getInt32(1));
  }
  return result;
}

llvm::Value *Lowering::condition(const Values &values, const Instruction &op) {
  const auto code = branch_condition(op);
  const auto site = not_lce_.find(op.address);
  if (site == not_lce_.end()) {
    if (!observes_astat_condition(op)) { return condition(values, code); }
    auto sample = values;
    auto *early =
        builder_.CreateAnd(pending_astat(values, history_astat_write),
                           builder_.CreateICmpEQ(pipeline_stall(values, op), builder_.getInt64(0)));
    auto *prior = builder_.CreateBitCast(load(64, astat_effect_slot), vector_type(32));
    sample[status_value] = builder_.CreateSelect(early, prior, values[status_value]);
    return condition(sample, code);
  }
  auto *age = lce_age(load(64, counted_tail_slot_for(site->second)));
  age = builder_.CreateAdd(age, pipeline_stall(values, op));
  const auto limit = branch(op) ? lce_branch_age : lce_compute_age;
  llvm::Value *expired = builder_.CreateAnd(counted_tail_matches(site->second),
                                            builder_.CreateICmpUGE(age, builder_.getInt64(limit)));
  if (op.address == site->second.start) {
    // The DO just copied LCNTR to CURLCNTR. Its interlock makes the loaded
    // count visible before the first predicate. A backedge uses fetch history.
    auto *single = builder_.CreateICmpEQ(load(32, lcntr_slot), builder_.getInt32(1));
    expired = builder_.CreateSelect(loop_count_loaded(values), single, expired);
  }
  auto *enabled = builder_.CreateNot(expired);
  return pair(enabled, (context_ & simd_mode) != 0 ? enabled : builder_.getFalse(), 1);
}

Arithmetic Lowering::arithmetic(const Values &values, const Compute &compute, unsigned opcode) {
  auto *x = fixed_word(values[compute.inputs[0]]);
  auto *y = fixed_word(values[compute.inputs[1]]);
  auto *sx = builder_.CreateSExt(x, vector_type(64));
  auto *sy = builder_.CreateSExt(y, vector_type(64));
  auto *ux = builder_.CreateZExt(x, vector_type(64));
  auto *uy = builder_.CreateZExt(y, vector_type(64));
  auto *old_status = values[status_value];
  auto *carry_in = builder_.CreateZExt(bit(old_status, 8), vector_type(64));
  llvm::Value *value = sx;
  llvm::Value *carry = vector(1, 0);
  llvm::Value *overflow = vector(1, 0);
  llvm::Value *sign = vector(1, 0);
  bool range_check{};
  switch (opcode) {
    case alu::add:
    case alu::add_carry: {
      auto *extra = opcode == alu::add_carry ? carry_in : vector(64, 0);
      value = builder_.CreateAdd(builder_.CreateAdd(sx, sy), extra);
      carry = builder_.CreateICmpUGE(builder_.CreateAdd(builder_.CreateAdd(ux, uy), extra),
                                     vector(64, unsigned_limit));
      range_check = true;
      break;
    }
    case alu::subtract:
    case alu::subtract_carry: {
      auto *borrow = opcode == alu::subtract_carry ? builder_.CreateSub(vector(64, 1), carry_in)
                                                   : vector(64, 0);
      value = builder_.CreateSub(builder_.CreateSub(sx, sy), borrow);
      carry = builder_.CreateICmpSGE(builder_.CreateSub(builder_.CreateSub(ux, uy), borrow),
                                     vector(64, 0));
      range_check = true;
      break;
    }
    case alu::add_carry_only:
    case alu::subtract_borrow: {
      const bool subtract = opcode == alu::subtract_borrow;
      auto *extra = subtract ? builder_.CreateSub(carry_in, vector(64, 1)) : carry_in;
      value = builder_.CreateAdd(sx, extra);
      auto *unsigned_value = builder_.CreateAdd(ux, extra);
      carry = subtract ? builder_.CreateICmpSGE(unsigned_value, vector(64, 0))
                       : builder_.CreateICmpUGE(unsigned_value, vector(64, unsigned_limit));
      range_check = true;
      break;
    }
    case alu::increment:
    case alu::decrement:
      return status_result(values, word_step(x, opcode == alu::decrement), x, y, opcode);
    case alu::negate:
      value = builder_.CreateNeg(sx);
      carry = builder_.CreateICmpEQ(x, vector(32, 0));
      range_check = true;
      break;
    case alu::absolute:
      sign = builder_.CreateICmpSLT(x, vector(32, 0));
      value = builder_.CreateSelect(sign, builder_.CreateNeg(sx), sx);
      range_check = true;
      break;
    case alu::average: {
      auto *sum = builder_.CreateAdd(sx, sy);
      value = builder_.CreateAShr(sum, vector(64, 1));
      auto *odd = builder_.CreateICmpNE(builder_.CreateAnd(sum, vector(64, 1)), vector(64, 0));
      auto *increment =
          (context_ & truncation_mode) != 0
              ? builder_.CreateICmpSLT(sum, vector(64, 0))
              : builder_.CreateICmpNE(builder_.CreateAnd(value, vector(64, 1)), vector(64, 0));
      value = builder_.CreateAdd(
          value, builder_.CreateZExt(builder_.CreateAnd(odd, increment), vector_type(64)));
      carry = builder_.CreateICmpUGE(builder_.CreateAdd(ux, uy), vector(64, unsigned_limit));
      break;
    }
    case alu::bit_and: value = builder_.CreateAnd(sx, sy); break;
    case alu::bit_or: value = builder_.CreateOr(sx, sy); break;
    case alu::bit_xor: value = builder_.CreateXor(sx, sy); break;
    case alu::bit_not: value = builder_.CreateNot(sx); break;
    case alu::minimum:
    case alu::maximum:
      value = builder_.CreateSelect(opcode == alu::minimum ? builder_.CreateICmpSLT(sx, sy)
                                                           : builder_.CreateICmpSGT(sx, sy),
                                    sx,
                                    sy);
      break;
    case alu::clip: {
      auto *negative = builder_.CreateICmpSLT(sx, vector(64, 0));
      auto *a = builder_.CreateSelect(negative, builder_.CreateNeg(sx), sx);
      auto *b = builder_.CreateSelect(
          builder_.CreateICmpSLT(sy, vector(64, 0)), builder_.CreateNeg(sy), sy);
      auto *magnitude = builder_.CreateSelect(builder_.CreateICmpULT(a, b), a, b);
      value = builder_.CreateSelect(negative, builder_.CreateNeg(magnitude), magnitude);
      break;
    }
    default: break;
  }
  if (range_check) {
    overflow = builder_.CreateOr(
        builder_.CreateICmpSLT(value, vector(64, static_cast<std::uint64_t>(fixed_minimum))),
        builder_.CreateICmpSGT(value, vector(64, fixed_maximum)));
    if ((context_ & saturation_mode) != 0) {
      auto *limit = builder_.CreateSelect(builder_.CreateICmpSLT(value, vector(64, 0)),
                                          vector(64, static_cast<std::uint64_t>(fixed_minimum)),
                                          vector(64, fixed_maximum));
      value = builder_.CreateSelect(overflow, limit, value);
    }
  }
  return status_result(
      values, {.value = value, .carry = carry, .overflow = overflow, .sign = sign}, x, y, opcode);
}

FixedResult Lowering::word_step(llvm::Value *input, bool decrement) {
  auto *limit = vector(32, decrement ? static_cast<std::uint32_t>(fixed_minimum) : fixed_maximum);
  auto *one = vector(32, 1);
  auto *word = decrement ? builder_.CreateSub(input, one) : builder_.CreateAdd(input, one);
  auto *overflow = builder_.CreateICmpEQ(input, limit);
  auto *carry =
      decrement
          ? builder_.CreateICmpNE(input, vector(32, 0))
          : builder_.CreateICmpEQ(input, vector(32, std::numeric_limits<std::uint32_t>::max()));
  if ((context_ & saturation_mode) != 0) { word = builder_.CreateSelect(overflow, limit, word); }
  return {.value = builder_.CreateZExt(word, vector_type(64)),
          .carry = carry,
          .overflow = overflow,
          .sign = vector(1, 0)};
}

Arithmetic Lowering::status_result(const Values &values,
                                   const FixedResult &result,
                                   llvm::Value *x,
                                   llvm::Value *y,
                                   unsigned opcode) {
  const auto &[value, carry, overflow, sign] = result;
  auto *old_status = values[status_value];
  auto *word = builder_.CreateTrunc(value, vector_type(32));
  auto *zero = builder_.CreateICmpEQ(word, vector(32, 0));
  auto *negative = builder_.CreateICmpSLT(word, vector(32, 0));
  auto *status = builder_.CreateAnd(old_status, vector(32, ~alu_flags));
  llvm::Value *raw = builder_.CreateShl(builder_.CreateZExt(word, vector_type(64)),
                                        vector(64, raw_extension_bits));
  if (opcode == alu::compare || opcode == alu::compare_unsigned) {
    zero = builder_.CreateICmpEQ(x, y);
    negative = opcode == alu::compare_unsigned ? builder_.CreateICmpULT(x, y)
                                               : builder_.CreateICmpSLT(x, y);
    auto *greater = opcode == alu::compare_unsigned ? builder_.CreateICmpUGT(x, y)
                                                    : builder_.CreateICmpSGT(x, y);
    auto *history = builder_.CreateAnd(builder_.CreateLShr(old_status, vector(32, 1)),
                                       vector(32, compare_history));
    status = builder_.CreateOr(
        builder_.CreateAnd(status, vector(32, ~compare_history)),
        builder_.CreateOr(
            history,
            flag(greater, std::uint32_t{1} << (std::numeric_limits<std::uint32_t>::digits - 1))));
    raw = nullptr;
  }
  status = builder_.CreateOr(status, builder_.CreateOr(flag(zero, 1), flag(negative, 4)));
  status = builder_.CreateOr(status, builder_.CreateOr(flag(carry, 8), flag(overflow, 2)));
  status = builder_.CreateOr(status, flag(sign, 16));
  auto *sticky = opcode == alu::absolute
                     ? values[sticky_value]
                     : builder_.CreateOr(values[sticky_value], flag(overflow, 4));
  return {.raw = raw, .status = status, .sticky = sticky};
}

llvm::Value *Lowering::read_system_register(unsigned reg) {
  if (user_status(reg)) {
    auto *first = load(32, user_status_slot(reg));
    auto *second = load(32, user_status_slot(reg ^ 1));
    return raw_words(pair(first, second, 32));
  }
  auto *px = load(64, px_slot);
  if (reg == px_register) {
    constexpr unsigned register_alignment = 24;
    auto *raw = builder_.CreateLShr(px, builder_.getInt64(register_alignment));
    return pair(raw, raw, 64);
  }
  constexpr unsigned word_bits = 32;
  auto *low = builder_.CreateTrunc(px, builder_.getInt32Ty());
  auto *high = builder_.CreateTrunc(builder_.CreateLShr(px, builder_.getInt64(word_bits)),
                                    builder_.getInt32Ty());
  return raw_words(reg == px1_register ? pair(low, high, 32) : pair(high, low, 32));
}

void Lowering::write_px(llvm::Value *word, llvm::Value *enabled) {
  store(builder_.CreateSelect(enabled, word, load(64, px_slot)), px_slot);
}

void Lowering::write_system_register(unsigned reg, llvm::Value *raw, llvm::Value *selected) {
  if (const auto slot = direct_control_write_slot(reg)) {
    auto *first = builder_.getInt32(0);
    auto *word = builder_.CreateExtractElement(fixed_word(raw), first);
    auto *enabled = builder_.CreateExtractElement(selected, first);
    store(builder_.CreateSelect(enabled, word, load(32, *slot)), *slot);
    if (*slot == timer_count_slot) {
      auto *record = builder_.CreateGEP(builder_.getInt64Ty(),
                                        function_->getArg(unit_controls),
                                        builder_.getInt64(timer_count_written));
      builder_.CreateStore(builder_.CreateZExt(enabled, builder_.getInt64Ty()), record);
    }
    return;
  }
  if (reg == px_register) {
    constexpr unsigned register_alignment = 24;
    auto *word = builder_.CreateExtractElement(raw, builder_.getInt32(0));
    write_px(builder_.CreateShl(word, builder_.getInt64(register_alignment)),
             builder_.CreateExtractElement(selected, builder_.getInt32(0)));
    return;
  }
  auto *merged = builder_.CreateSelect(selected, raw, read_system_register(reg));
  auto *words = builder_.CreateTrunc(builder_.CreateLShr(merged, vector(64, raw_extension_bits)),
                                     vector_type(32));
  auto *first = builder_.CreateExtractElement(words, builder_.getInt32(0));
  auto *second = builder_.CreateExtractElement(words, builder_.getInt32(1));
  if (user_status(reg)) {
    store(first, user_status_slot(reg));
    store(second, user_status_slot(reg ^ 1));
    return;
  }
  constexpr unsigned word_bits = 32;
  auto *low = builder_.CreateZExt(reg == px1_register ? first : second, builder_.getInt64Ty());
  auto *high = builder_.CreateZExt(reg == px1_register ? second : first, builder_.getInt64Ty());
  store(builder_.CreateOr(low, builder_.CreateShl(high, builder_.getInt64(word_bits))), px_slot);
}

llvm::Value *
Lowering::change_system_bits(llvm::Value *word, llvm::Value *mask, SystemBitOperation op) {
  switch (op) {
    case SystemBitOperation::set: return builder_.CreateOr(word, mask);
    case SystemBitOperation::clear: return builder_.CreateAnd(word, builder_.CreateNot(mask));
    case SystemBitOperation::toggle: return builder_.CreateXor(word, mask);
    default: std::unreachable();
  }
}

constexpr std::uint64_t control_effect_cycles = 2; // Retirement plus one processor clock.

llvm::Value *Lowering::control_effect_deadline(const Values &values, llvm::Value *stall) {
  auto *now = builder_.CreateAdd(load(64, progress_cycle_slot), elapsed_cycles(values));
  return builder_.CreateAdd(now,
                            builder_.CreateAdd(stall, builder_.getInt64(control_effect_cycles)));
}

std::optional<std::uint32_t> Lowering::mode_write_jump_target(const Instruction &op) const {
  if (!writes_mode(op)) { return {}; }
  const auto last = delay_ends_.find(op.address);
  if (last == delay_ends_.end()) { return {}; }
  const auto &jump = *last->second;
  if (jump.type != direct_branch_type || !jump_instruction(jump) || loop_abort(jump) ||
      branch_condition(jump) != true_condition || jump_refills_.contains(jump.address)) {
    return {};
  }
  const auto target = branch_target(jump);
  if (!addresses_.contains(target)) { return {}; }
  return target;
}

llvm::Value *Lowering::mode_write_loop_ready(const Values &values,
                                             const Instruction &op,
                                             std::uint32_t write_mask,
                                             llvm::Value *changed) {
  if (explicit_loop_stack_operation(op) && pops_status(op)) {
    // The stack guard excludes buffered loops and qualifies a sole live frame
    // before Fetch1 for a simultaneous PC and loop pop.
    auto *first_frame = loop_cell(loop_frames_slot, builder_.getInt32(0));
    auto *frame = builder_.CreateLoad(builder_.getInt32Ty(), first_frame);
    auto *inactive = builder_.CreateIsNull(frame);
    if (op.word != pop_all_frames_word) { return inactive; }
    constexpr auto loop_modes = saturation_mode | simd_mode;
    auto *other_change = builder_.CreateAnd(changed, builder_.getInt32(~loop_modes));
    return builder_.CreateOr(inactive, builder_.CreateIsNull(other_change));
  }
  auto *depth = load(8, loop_address_depth_slot);
  auto *loop_free = builder_.CreateIsNull(depth);
  constexpr auto loop_modes = saturation_mode | simd_mode;
  if (op.type != system_bit_type || (write_mask & ~loop_modes) != 0) { return loop_free; }
  const auto successor = next_pc(op);
  const auto loop = std::ranges::find_if(loop_shapes_, [successor, &op](const auto &entry) {
    const auto &shape = entry.second;
    return shape.counted() && !shape.short_body() && shape.contains(op.address) &&
           ((successor - shape.start) & maximum_pc) <
               ((shape.fetch_pc() - shape.start) & maximum_pc);
  });
  if (loop == loop_shapes_.end()) { return loop_free; }
  // Redispatch has its original long-loop state. Limit the supported write
  // to an owned frame before its end fetch and outside nested loops.
  auto *single = builder_.CreateICmpEQ(depth, builder_.getInt8(1));
  auto *owned = active_loop(values, loop->second).matches;
  return builder_.CreateOr(loop_free, builder_.CreateAnd(single, owned));
}

void Lowering::write_parallel_control(Values &values,
                                      const Instruction &op,
                                      llvm::Value *stall,
                                      bool partial) {
  const auto before = values;
  auto *selected = op.compute.kind == ComputeKind::none ? nullptr : compute_condition(before, op);
  if (writes_mode2(op)) {
    write_mode2(before, op, partial);
  } else if (writes_mode(op)) {
    auto *pex = selected == nullptr ? nullptr
                                    : builder_.CreateExtractElement(selected, builder_.getInt32(0));
    write_mode(before, op, stall, partial, {.selected = pex});
  } else if (writes_lirptl_value(op)) {
    write_lirptl(before, op, stall, partial);
  } else {
    write_flag_value(before, op, scalar_move_word(before, op), partial, stall);
  }
  if (selected != nullptr) { compute_instruction(values, before, op.compute, selected); }
}

void Lowering::write_mode(const Values &values,
                          const Instruction &op,
                          llvm::Value *stall,
                          bool partial,
                          ControlWriteInput input) {
  const bool full = writes_mode_value(op) || input.word != nullptr;
  const auto write_mask = full ? writable_mode_bits : static_cast<std::uint32_t>(op.word);
  auto *previous = load(32, mode_slot);
  auto *updated = updated_mode(values, op, previous, write_mask, input.word);
  auto *selected = input.selected;
  if (selected == nullptr && op.type == register_move_type &&
      branch_condition(op) != true_condition) {
    selected = scalar_move_condition(values, op);
  }
  if (selected != nullptr) { updated = builder_.CreateSelect(selected, updated, previous); }
  constexpr auto unsupported =
      writable_mode_bits & ~(supported_mode_data_bits | interrupt_mode_bits);
  if (full) {
    auto *change =
        builder_.CreateAnd(builder_.CreateXor(previous, updated), builder_.getInt32(unsupported));
    instruction_guard(
        values, op, builder_.CreateIsNull(change), partial, NativeExit::unsupported_mode_write);
  }
  if ((write_mask & supported_mode_data_bits) != 0) {
    auto *changed = builder_.CreateAnd(builder_.CreateXor(previous, updated),
                                       builder_.getInt32(supported_mode_data_bits));
    llvm::Value *qualified = builder_.getFalse();
    auto *pending = load(64, delayed_target_slot);
    const auto next = addresses_.find(next_pc(op));
    if (next != addresses_.end()) {
      // The successor either ignores the change or has an explicit issue context.
      const auto &successor = instructions_[next->second];
      const auto compatible = mode_write_successor_mask(successor);
      if (compatible != 0) {
        auto *sensitive_change = builder_.CreateAnd(changed, builder_.getInt32(~compatible));
        qualified = builder_.CreateAnd(builder_.CreateIsNull(pending),
                                       builder_.CreateIsNull(sensitive_change));
      }
    }
    if (const auto target = mode_write_jump_target(op)) {
      constexpr auto mask = before_first_delay_slot | before_second_delay_slot | maximum_pc;
      auto *position = builder_.CreateAnd(pending, builder_.getInt64(mask));
      auto *expected = builder_.getInt64(before_second_delay_slot | *target);
      qualified = builder_.CreateOr(qualified, builder_.CreateICmpEQ(position, expected));
    }
    auto *loop_ready = mode_write_loop_ready(values, op, write_mask, changed);
    auto *allowed = builder_.CreateOr(builder_.CreateIsNull(changed),
                                      builder_.CreateAnd(loop_ready, qualified));
    instruction_guard(values, op, allowed, partial, NativeExit::unsupported_mode_write);
  }
  auto *deadline = control_effect_deadline(values, stall);
  if (selected != nullptr) {
    previous = builder_.CreateSelect(selected, previous, load(32, previous_interrupt_mode_slot));
    deadline = builder_.CreateSelect(selected, deadline, load(64, interrupt_mode_effect_slot));
  }
  store(previous, previous_interrupt_mode_slot);
  store(deadline, interrupt_mode_effect_slot);
  store(updated, mode_slot);
}

llvm::Value *Lowering::updated_mode(const Values &values,
                                    const Instruction &op,
                                    llvm::Value *previous,
                                    std::uint32_t mask,
                                    llvm::Value *replacement) {
  if (op.type == system_bit_type) {
    return change_system_bits(previous, builder_.getInt32(mask), system_bit_operation(op));
  }
  if (replacement == nullptr) {
    if (op.type == immediate_move_type) {
      replacement = builder_.getInt32(immediate_register_value(op));
    } else {
      auto *source = read_register(values, op, register_move(op).source);
      replacement = builder_.CreateExtractElement(fixed_word(source), builder_.getInt32(0));
    }
  }
  return builder_.CreateOr(builder_.CreateAnd(previous, builder_.getInt32(~mask)),
                           builder_.CreateAnd(replacement, builder_.getInt32(mask)));
}

llvm::Value *Lowering::pending_mode_write(const Values &values) {
  if (!tracks_mode_writes_) { return builder_.getFalse(); }
  auto *now = builder_.CreateAdd(load(64, progress_cycle_slot), elapsed_cycles(values));
  return builder_.CreateICmpULT(now, load(64, interrupt_mode_effect_slot));
}

void Lowering::write_flag_bits(const Values &values,
                               const Instruction &op,
                               bool partial,
                               llvm::Value *stall) {
  const auto mask = static_cast<std::uint32_t>(op.word);
  const auto directions = mask & flag_direction_mask;
  const auto levels = mask & flag_level_mask;
  auto *flags = load(32, flags_slot);
  if (levels != 0) {
    auto *required = builder_.getInt32(levels << 1);
    auto *output = builder_.CreateICmpEQ(builder_.CreateAnd(flags, required), required);
    instruction_guard(values, op, output, partial, NativeExit::unsupported_flag_write);
  }
  auto *latches = load(32, flag_latch_slot);
  auto *old =
      builder_.CreateOr(builder_.CreateAnd(flags, builder_.getInt32(flag_direction_mask)), latches);
  store(old, previous_flag_output_slot);
  store(control_effect_deadline(values, stall), flag_effect_slot);
  const auto operation = system_bit_operation(op);
  store(change_system_bits(flags, builder_.getInt32(directions), operation), flags_slot);
  if (levels != 0) {
    auto *mask = builder_.getInt32(levels);
    auto *source = latches;
    if (operation == SystemBitOperation::toggle) {
      // FLAG readback supplies pin feedback, including for configured outputs.
      auto *feedback = builder_.CreateAnd(flags, mask);
      auto *untouched = builder_.CreateAnd(latches, builder_.getInt32(~levels));
      source = builder_.CreateOr(untouched, feedback);
    }
    store(change_system_bits(source, mask, operation), flag_latch_slot);
  }
}

llvm::Value *Lowering::scalar_move_word(const Values &values, const Instruction &op) {
  if (op.type == immediate_move_type) { return builder_.getInt32(immediate_register_value(op)); }
  auto *raw = read_register(values, op, register_move(op).source);
  return builder_.CreateExtractElement(fixed_word(raw), builder_.getInt32(0));
}

void Lowering::write_flag_value(const Values &values,
                                const Instruction &op,
                                llvm::Value *word,
                                bool partial,
                                llvm::Value *stall) {
  auto *selected = scalar_move_condition(values, op);
  auto *flags = load(32, flags_slot);
  auto *latches = load(32, flag_latch_slot);
  auto *direction_mask = builder_.getInt32(flag_direction_mask);
  auto *old_directions = builder_.CreateAnd(flags, direction_mask);
  auto *new_directions = builder_.CreateAnd(word, direction_mask);
  auto *old_outputs = builder_.CreateLShr(old_directions, 1);
  auto *input_samples = builder_.CreateAnd(flags, builder_.getInt32(flag_level_mask));
  auto *old_levels =
      builder_.CreateOr(builder_.CreateAnd(latches, old_outputs),
                        builder_.CreateAnd(input_samples, builder_.CreateNot(old_outputs)));
  // PRM A-13 requires separate writes for a direction change and a new pin level.
  auto *changed_directions =
      builder_.CreateLShr(builder_.CreateXor(old_directions, new_directions), 1);
  auto *conflict = builder_.CreateAnd(changed_directions, builder_.CreateXor(old_levels, word));
  auto *allowed = builder_.CreateOr(builder_.CreateNot(selected), builder_.CreateIsNull(conflict));
  instruction_guard(values, op, allowed, partial, NativeExit::unsupported_flag_write);

  auto *stable_outputs = builder_.CreateAnd(old_outputs, builder_.CreateLShr(new_directions, 1));
  auto *new_latches =
      builder_.CreateOr(builder_.CreateAnd(word, stable_outputs),
                        builder_.CreateAnd(latches, builder_.CreateNot(stable_outputs)));
  auto *old_drivers = builder_.CreateOr(old_directions, latches);
  store(builder_.CreateSelect(selected, old_drivers, load(32, previous_flag_output_slot)),
        previous_flag_output_slot);
  store(builder_.CreateSelect(
            selected, control_effect_deadline(values, stall), load(64, flag_effect_slot)),
        flag_effect_slot);
  store(builder_.CreateSelect(selected, builder_.CreateOr(new_directions, input_samples), flags),
        flags_slot);
  store(builder_.CreateSelect(selected, new_latches, latches), flag_latch_slot);
}

void Lowering::system_bit_instruction(Values &values, const Instruction &op) {
  const auto operation = system_bit_operation(op);
  const auto reg = system_bit_register(op);
  auto *selected = condition(values, true_condition);
  auto *word = fixed_word(read_register(values, op, reg));
  auto *immediate = vector(32, static_cast<std::uint32_t>(op.word));
  if (tests_system_bits(operation)) {
    auto *tested =
        operation == SystemBitOperation::test ? builder_.CreateAnd(word, immediate) : word;
    auto *match = builder_.CreateICmpEQ(tested, immediate);
    auto *old = values[status_value];
    auto *updated = builder_.CreateOr(builder_.CreateAnd(old, vector(32, ~bit_test_flag)),
                                      flag(match, bit_test_flag));
    values[status_value] = builder_.CreateSelect(selected, updated, old);
    return;
  }
  auto *updated = change_system_bits(word, immediate, operation);
  write_register(values, reg, raw_words(updated), selected);
}

llvm::Value *
Lowering::stack_top(llvm::Value *depth, std::size_t slot, llvm::ConstantInt *empty_value) {
  auto *empty = builder_.CreateIsNull(depth);
  auto *index = builder_.CreateSub(
      depth, builder_.CreateZExt(builder_.CreateNot(empty), builder_.getInt32Ty()));
  auto *word = builder_.CreateLoad(builder_.getInt32Ty(), loop_cell(slot, index));
  return builder_.CreateSelect(empty, empty_value, word);
}

llvm::Value *Lowering::pc_stack_depth(const Values &values) {
  return stack_written_ ? values[pc_stack_depth_value]
                        : builder_.CreateZExt(load(8, stack_depth_slot), builder_.getInt32Ty());
}

llvm::Value *Lowering::pc_stack_top_present(llvm::Value *depth) {
  auto *index = builder_.CreateSub(depth, builder_.getInt32(1));
  return builder_.CreateICmpULT(index, builder_.getInt32(Registers::pc_stack_capacity));
}

llvm::Value *Lowering::pending_pc_stack(const Values &values) {
  return builder_.CreateLShr(
      builder_.CreateAnd(values[dag_history_value], builder_.getInt32(pc_stack_history_mask)),
      builder_.getInt32(pc_stack_history_shift));
}

llvm::Value *Lowering::forwarded_pc_stack_depth(const Values &values) {
  auto *depth = pc_stack_depth(values);
  if (!stack_pointer_effects_) { return depth; }
  auto *pending = pending_pc_stack(values);
  return builder_.CreateSelect(
      builder_.CreateIsNotNull(pending),
      builder_.CreateAnd(pending, builder_.getInt32(pc_stack_pointer_mask)),
      depth);
}

void Lowering::apply_pc_stack_pointer(Values &values, llvm::Value *enabled) {
  if (!stack_pointer_effects_) { return; }
  auto *pending = pending_pc_stack(values);
  auto *apply = builder_.CreateAnd(enabled, builder_.CreateIsNotNull(pending));
  auto *depth = builder_.CreateAnd(pending, builder_.getInt32(pc_stack_pointer_mask));
  auto *old_sticky = values[sticky_value];
  values[pc_stack_depth_value] = builder_.CreateSelect(apply, depth, values[pc_stack_depth_value]);
  stack_status(values);
  values[sticky_value] = builder_.CreateSelect(apply, values[sticky_value], old_sticky);
  constexpr unsigned almost_full = Registers::pc_stack_capacity - 1;
  constexpr std::uint32_t stack_overflow_interrupt = 1U << 3;
  auto *requests_overflow =
      builder_.CreateAnd(apply, builder_.CreateICmpEQ(depth, builder_.getInt32(almost_full)));
  values[interrupt_latch_value] = builder_.CreateOr(
      values[interrupt_latch_value],
      builder_.CreateSelect(
          requests_overflow, builder_.getInt32(stack_overflow_interrupt), builder_.getInt32(0)));
  auto *history = values[dag_history_value];
  values[dag_history_value] = builder_.CreateSelect(
      apply, builder_.CreateAnd(history, builder_.getInt32(~pc_stack_history_mask)), history);
}

void Lowering::apply_pc_stack_stall(Values &values, llvm::Value *stall) {
  if (stack_pointer_effects_) { apply_pc_stack_pointer(values, builder_.CreateIsNotNull(stall)); }
}

llvm::Value *Lowering::read_stack_register(const Values &values, unsigned reg) {
  if (reg == pcstk_register || reg == pcstkp_register) {
    auto *depth = pc_stack_depth(values);
    if (reg == pcstkp_register) { return depth; }
    auto *occupied =
        builder_.CreateSelect(pc_stack_top_present(depth), depth, builder_.getInt32(0));
    constexpr std::uint32_t empty_pc_stack = maximum_pc | pc_call_tag | pc_sequencer_tag;
    return stack_top(occupied, stack_slot, builder_.getInt32(empty_pc_stack));
  }
  const bool counter = reg == curlcntr_register;
  auto *depth = builder_.CreateZExt(
      load(8, counter ? loop_counter_depth_slot : loop_address_depth_slot), builder_.getInt32Ty());
  return stack_top(depth,
                   counter ? loop_counter_slot : loop_address_slot,
                   builder_.getInt32(std::numeric_limits<std::uint32_t>::max()));
}

std::optional<DelayedPipelineRead> Lowering::delayed_pipeline_read(const Instruction &op,
                                                                   unsigned reg) const {
  const bool visa = op.instruction_set == InstructionSet::visa;
  if (op.type != register_move_type && !single_memory_transfer(op) && !conditional_memory(op)) {
    return {};
  }
  const auto first = delay_starts_.find(op.address);
  const auto second = delay_ends_.find(op.address);
  const bool first_slot = first != delay_starts_.end();
  if (first_slot == (second != delay_ends_.end()) || (first_slot && reg == daddr_register)) {
    return {};
  }
  const auto &jump = *(first_slot ? first->second : second->second);
  if (!direct_pipeline_jump(jump) || jump.instruction_set != op.instruction_set) { return {}; }
  const auto target = branch_target(jump);
  const auto destination = addresses_.find(target);
  if (destination == addresses_.end() ||
      instructions_[destination->second].instruction_set != op.instruction_set) {
    return {};
  }
  const auto phase = first_slot ? before_first_delay_slot : before_second_delay_slot;
  std::uint64_t pending = target | phase;
  if (visa && first_slot) {
    const auto resume = std::uint64_t{delays_.at(jump.address).resume} << delayed_fetch_shift;
    pending |= resume | delayed_visa_resume_live;
  }
  const auto stages = first_slot ? 1U : 2U;
  const auto fetch = (target + stages * fetch_address_units(op.instruction_set)) & maximum_pc;
  return DelayedPipelineRead{.pending = pending, .value = reg == faddr_register ? fetch : target};
}

std::uint32_t Lowering::linear_pipeline_address(const Instruction &op, unsigned reg) const {
  if (reg == faddr_register && op.instruction_set == InstructionSet::visa) {
    const auto sample = visa_pipeline_samples_.find(op.address);
    if (sample != visa_pipeline_samples_.end()) { return sample->second.fetch1; }
  }
  if (op.instruction_set == InstructionSet::visa && reg == daddr_register) {
    const auto following = addresses_.find(next_pc(op));
    if (following != addresses_.end()) {
      const auto &successor = instructions_[following->second];
      if (successor.instruction_set == InstructionSet::visa) { return next_pc(successor); }
    }
  }
  const auto distance = reg == faddr_register ? loop_fetch_distance : loop_decode_distance;
  // An uncached internal PM data access postpones the conflicting fetch.
  const auto advance = distance - unsigned{uncached_pipeline_store(op)};
  return (op.address + advance * fetch_address_units(op.instruction_set)) & maximum_pc;
}

llvm::Value *Lowering::read_register(const Values &values, const Instruction &op, unsigned reg) {
  if (dag_register(reg)) {
    auto *word = values[index_value + dag_number(reg)];
    return raw_words(pair(word, word, 32));
  }
  if (lane_status_register(reg)) {
    auto *words = values[astat_register(reg) ? status_value : sticky_value];
    return raw_words((reg & 1) != 0 ? builder_.CreateShuffleVector(words, {1, 0}) : words);
  }
  if (clock_register(reg)) {
    constexpr unsigned word_bits = 32;
    auto *clock = reg == emuclk2_register
                      ? builder_.CreateLShr(clock_sample_, builder_.getInt64(word_bits))
                      : clock_sample_;
    auto *word = builder_.CreateTrunc(clock, builder_.getInt32Ty());
    return raw_words(pair(word, word, 32));
  }
  if (reg == pc_register) { return vector(64, std::uint64_t{op.address} << raw_extension_bits); }
  if (pipeline_address_register(reg)) {
    const auto address = linear_pipeline_address(op, reg);
    auto *linear = vector(64, std::uint64_t{address} << raw_extension_bits);
    if (const auto redirected = delayed_pipeline_read(op, reg)) {
      auto *pending = load(64, delayed_target_slot);
      auto *matches = builder_.CreateICmpEQ(pending, builder_.getInt64(redirected->pending));
      auto *sample = vector(64, std::uint64_t{redirected->value} << raw_extension_bits);
      return builder_.CreateSelect(matches, sample, linear);
    }
    return linear;
  }
  if (stack_register(reg)) {
    auto *word = read_stack_register(values, reg);
    return raw_words(pair(word, word, 32));
  }
  if (const auto slot = scalar_control_slot(reg)) {
    auto *word = *slot == interrupt_latch_slot && (stack_written_ || interrupt_latch_written_)
                     ? values[interrupt_latch_value]
                     : load(32, *slot);
    return raw_words(pair(word, word, 32));
  }
  if (reg >= system_register_first) { return read_system_register(reg); }
  auto *raw = values[reg & 15];
  return reg < 16 ? raw : builder_.CreateShuffleVector(raw, {1, 0});
}

void Lowering::write_lane_status(Values &values,
                                 unsigned reg,
                                 llvm::Value *words,
                                 llvm::Value *selected) {
  if ((reg & 1) != 0) {
    words = builder_.CreateShuffleVector(words, {1, 0});
    selected = builder_.CreateShuffleVector(selected, {1, 0});
  }
  const bool astat = astat_register(reg);
  const auto slot = astat ? status_value : sticky_value;
  auto *old = values[slot];
  llvm::Value *writable{};
  llvm::Value *retained{};
  if (astat) {
    auto *written =
        builder_.CreateOr(builder_.CreateExtractElement(selected, builder_.getInt32(0)),
                          builder_.CreateExtractElement(selected, builder_.getInt32(1)));
    // A wide memory write can update both destinations in sequence. Retain
    // the sample taken before the first selected destination.
    auto *saved = builder_.CreateSelect(values[astat_written_value],
                                        load(64, astat_effect_slot),
                                        builder_.CreateBitCast(old, builder_.getInt64Ty()));
    store(saved, astat_effect_slot);
    values[astat_written_value] = builder_.CreateOr(values[astat_written_value], written);
    constexpr std::uint32_t astat_writable = 0xff043fff;
    constexpr std::uint32_t fifo_flag = 1U << 14;
    writable = vector(32, astat_writable);
    retained = vector(32, fifo_flag);
  } else {
    constexpr std::uint32_t arithmetic_sticky = 0x000003e7;
    constexpr std::uint32_t dag_and_memory_sticky = 0x001e0000;
    constexpr std::uint32_t sequencer_stack_flags = 0x07e00000;
    writable = pair(builder_.getInt32(arithmetic_sticky | dag_and_memory_sticky),
                    builder_.getInt32(arithmetic_sticky),
                    32);
    retained = pair(builder_.getInt32(sequencer_stack_flags), builder_.getInt32(0), 32);
  }
  auto *update =
      builder_.CreateOr(builder_.CreateAnd(old, retained), builder_.CreateAnd(words, writable));
  values[slot] = builder_.CreateSelect(selected, update, old);
}

void Lowering::write_register(Values &values,
                              unsigned reg,
                              llvm::Value *raw,
                              llvm::Value *selected) {
  if (lane_status_register(reg)) {
    write_lane_status(values, reg, fixed_word(raw), selected);
    return;
  }
  if (reg == laddr_register || reg == curlcntr_register) {
    const bool counter = reg == curlcntr_register;
    auto *depth =
        builder_.CreateZExt(load(8, counter ? loop_counter_depth_slot : loop_address_depth_slot),
                            builder_.getInt32Ty());
    auto *word = builder_.CreateExtractElement(fixed_word(raw), builder_.getInt32(0));
    auto *enabled =
        builder_.CreateAnd(builder_.CreateIsNotNull(depth),
                           builder_.CreateExtractElement(selected, builder_.getInt32(0)));
    if (counter) { loop_count_written_ = enabled; }
    optional_memory(
        enabled,
        [&] {
          auto *index = builder_.CreateSub(depth, builder_.getInt32(1));
          auto *cell = loop_cell(counter ? loop_counter_slot : loop_address_slot, index);
          return builder_.CreateStore(word, cell);
        },
        nullptr);
    return;
  }
  if (reg == pcstkp_register) {
    auto *first = builder_.getInt32(0);
    auto *word = builder_.CreateExtractElement(fixed_word(raw), first);
    auto *depth = forwarded_pc_stack_depth(values);
    auto *enabled =
        builder_.CreateAnd(builder_.CreateExtractElement(selected, first),
                           builder_.CreateICmpNE(depth, builder_.getInt32(pc_stack_pointer_mask)));
    auto *request =
        builder_.CreateOr(builder_.CreateAnd(word, builder_.getInt32(pc_stack_pointer_mask)),
                          builder_.getInt32(pending_pc_stack_valid));
    pc_stack_write_ = builder_.CreateSelect(enabled, request, builder_.getInt32(0));
    return;
  }
  if (reg == pcstk_register) {
    auto *depth = forwarded_pc_stack_depth(values);
    auto *first = builder_.getInt32(0);
    auto *enabled = builder_.CreateAnd(builder_.CreateExtractElement(selected, first),
                                       pc_stack_top_present(depth));
    optional_memory(
        enabled,
        [&] {
          auto *word = builder_.CreateExtractElement(fixed_word(raw), first);
          auto *masked = builder_.CreateAnd(
              word, builder_.getInt32(maximum_pc | pc_call_tag | pc_sequencer_tag));
          auto *index = builder_.CreateSub(depth, builder_.getInt32(1));
          return builder_.CreateStore(masked, stack_cell(index));
        },
        nullptr);
    return;
  }
  if (dag_register(reg)) {
    const auto slot = index_value + dag_number(reg);
    auto *word = builder_.CreateTrunc(
        builder_.CreateLShr(builder_.CreateExtractElement(raw, builder_.getInt32(0)),
                            builder_.getInt64(raw_extension_bits)),
        builder_.getInt32Ty());
    auto *enabled = builder_.CreateExtractElement(selected, builder_.getInt32(0));
    values[slot] = builder_.CreateSelect(enabled, word, values[slot]);
    if (dag_base_register(reg)) {
      // Loading Bx also initializes Ix in the same physical bank (PRM 6-21).
      const auto index = index_value + (reg & 15);
      values[index] = builder_.CreateSelect(enabled, word, values[index]);
    }
    return;
  }
  if (reg >= system_register_first) {
    write_system_register(reg, raw, selected);
    return;
  }
  if (reg >= 16) {
    raw = builder_.CreateShuffleVector(raw, {1, 0});
    selected = builder_.CreateShuffleVector(selected, {1, 0});
    y_written_.insert(reg & 15);
  }
  values[reg & 15] = builder_.CreateSelect(selected, raw, values[reg & 15]);
  written_.insert(reg & 15);
}

void Lowering::register_instruction(Values &values,
                                    const Instruction &op,
                                    const Values &before,
                                    bool partial) {
  const auto move = register_move(op);
  if (move.source == px_register && move.destination == px_register) { return; }
  auto *selected = condition(before, op);
  if (move.source == pcstkp_register && move.destination == pcstkp_register) {
    // The pointer write port forwards a pending value to itself.
    auto *depth = forwarded_pc_stack_depth(before);
    write_register(values, move.destination, raw_words(pair(depth, depth, 32)), selected);
    return;
  }
  if (move.source == px_register &&
      (dag_register(move.destination) || user_status(move.destination) ||
       unpaired_control_load(move.destination))) {
    // These destinations take PX1 from the combined register.
    auto *x = builder_.CreateExtractElement(selected, builder_.getInt32(0));
    auto *low = builder_.CreateTrunc(load(64, px_slot), builder_.getInt32Ty());
    auto *raw = builder_.CreateShl(builder_.CreateZExt(low, builder_.getInt64Ty()),
                                   builder_.getInt64(raw_extension_bits));
    auto *source = pair(raw, raw, 64);
    auto *lanes = pair(x, builder_.getFalse(), 1);
    if (partial && loop_address_edits_.contains(op.address)) {
      prepare_loop_address_write(values, op, {.raw = source, .selected = lanes});
    } else {
      sample_before_loop_write(values, op, partial);
    }
    write_register(values, move.destination, source, lanes);
    return;
  }
  if (move.destination == px_register && (dag_register(move.source) || user_status(move.source) ||
                                          readable_control_register(move.source))) {
    constexpr unsigned half_bits = 32;
    // read_register places the named USTAT first and its complement second.
    // Other system registers supply the named word to both halves.
    auto *words =
        builder_.CreateLShr(read_register(before, op, move.source), vector(64, raw_extension_bits));
    auto *low = builder_.CreateExtractElement(words, builder_.getInt32(0));
    auto *high =
        user_status(move.source) ? builder_.CreateExtractElement(words, builder_.getInt32(1)) : low;
    auto *x = builder_.CreateExtractElement(selected, builder_.getInt32(0));
    write_px(builder_.CreateOr(low, builder_.CreateShl(high, builder_.getInt64(half_bits))), x);
    return;
  }
  if (!move.swap) {
    auto *raw = read_register(before, op, move.source);
    if (partial && loop_address_edits_.contains(op.address)) {
      prepare_loop_address_write(values, op, {.raw = raw, .selected = selected});
    } else {
      sample_before_loop_write(values, op, partial);
    }
    write_register(values, move.destination, raw, selected);
    return;
  }
  auto *x = builder_.CreateExtractElement(selected, builder_.getInt32(0));
  auto *y = (context_ & simd_mode) != 0
                ? builder_.CreateExtractElement(selected, builder_.getInt32(1))
                : x;
  write_register(values,
                 move.destination,
                 read_register(before, op, move.source),
                 pair(x, builder_.getFalse(), 1));
  write_register(values,
                 move.source,
                 read_register(before, op, move.destination),
                 pair(y, builder_.getFalse(), 1));
}

unsigned Lowering::dag_access_tag(unsigned slot, bool paired) const {
  const auto index = slot & 15;
  const auto bank = (context_ & dag_bank_mode(index)) != 0 ? 1U : 0U;
  const bool modifier = slot >= 16 && slot < 32;
  const auto tag = 1 + (paired ? index & ~1U : index) + (bank * 16) + (modifier ? 32U : 0U);
  return tag | (paired ? history_dag_pair : 0U);
}

llvm::Value *Lowering::loaded_tag(const Values &values, const Instruction &op) {
  if (loop_setup(op) && not_lce_.contains(next_pc(op))) {
    return builder_.getInt32(history_loop_setup);
  }
  const auto reg = loaded_register(op);
  if (!dag_register(reg)) { return builder_.getInt32(0); }
  const auto slot = dag_number(reg);
  if (frame_restore(op)) { return builder_.getInt32(dag_access_tag(slot) | history_frame_restore); }
  if (frame_jump(op)) { return builder_.getInt32(dag_access_tag(slot) | history_frame_jump); }
  if (single_memory_transfer(op) || conditional_memory(op)) {
    // Decode reserves the encoded destination before the memory predicate is known.
    return builder_.getInt32(dag_access_tag(slot, memory_move(op).force_long));
  }
  auto *selected =
      op.type == immediate_move_type ? condition(values, true_condition) : condition(values, op);
  return builder_.CreateSelect(builder_.CreateExtractElement(selected, builder_.getInt32(0)),
                               builder_.getInt32(dag_access_tag(slot)),
                               builder_.getInt32(0));
}

llvm::Value *Lowering::loop_count_loaded(const Values &values) {
  auto *setup =
      builder_.CreateAnd(values[dag_history_value], builder_.getInt32(history_loop_setup));
  return builder_.CreateICmpNE(setup, builder_.getInt32(0));
}

llvm::Value *Lowering::branch_address_stall(const Values &values, unsigned condition) {
  if (flag_condition(condition)) {
    // PRM A-35 interlocks the second instruction after a FLAGS write if it
    // branches on a pin. The owner's pin sample stays independent of the latch.
    auto *deadline = load(64, flag_effect_slot);
    auto *now = builder_.CreateAdd(load(64, progress_cycle_slot), elapsed_cycles(values));
    auto *hold = builder_.CreateAnd(builder_.CreateIsNotNull(deadline),
                                    builder_.CreateICmpEQ(now, deadline));
    return builder_.CreateZExt(hold, builder_.getInt64Ty());
  }
  auto *pending = builder_.CreateAnd(
      values[hazard_value], builder_.getIntN(hazard_bits, condition_hazard_mask(condition)));
  auto *interlock = builder_.CreateIsNotNull(pending);
  auto *previous = builder_.CreateAnd(interlock, pending_astat(values, history_astat_write));
  return builder_.CreateAdd(builder_.CreateZExt(interlock, builder_.getInt64Ty()),
                            builder_.CreateZExt(previous, builder_.getInt64Ty()));
}

llvm::Value *Lowering::pipeline_stall(const Values &values, const Instruction &op) {
  auto *stall = builder_.CreateZExt(pending_mode_write(values), builder_.getInt64Ty());
  std::vector<unsigned> dependencies;
  for (const auto &move : memory_moves(op)) {
    if (move.addressing == MemoryAddressing::absolute) { continue; }
    dependencies.push_back(move.index);
    if (move.modifier) { dependencies.push_back(16 + *move.modifier); }
  }
  if (modifies_index(op)) {
    const auto modify = index_modify(op);
    dependencies.push_back(modify.source);
    if (op.type == register_modify_type) { dependencies.push_back(16 + modify.modifier); }
  }
  if (indirect_branch(op)) {
    dependencies.push_back(branch_index(op));
    dependencies.push_back(16 + branch_modifier(op));
  }
  auto *previous = builder_.CreateAnd(values[dag_history_value], builder_.getInt32(byte_mask));
  auto *older =
      builder_.CreateAnd(values[dag_history_value], builder_.getInt32(history_older_mask));
  auto *earlier = builder_.CreateLShr(older, builder_.getInt32(8));
  llvm::Value *recent_match = builder_.getFalse();
  llvm::Value *earlier_match = builder_.getFalse();
  for (const auto dependency : dependencies) {
    auto *tag = builder_.getInt32(dag_access_tag(dependency));
    auto *paired = builder_.getInt32(dag_access_tag(dependency, true));
    const auto matches = [&](llvm::Value *history) {
      return builder_.CreateOr(builder_.CreateICmpEQ(history, tag),
                               builder_.CreateICmpEQ(history, paired));
    };
    recent_match = builder_.CreateOr(recent_match, matches(previous));
    earlier_match = builder_.CreateOr(earlier_match, matches(earlier));
  }
  const auto frame_input = [](unsigned reg) {
    return reg == frame_pointer_ureg || reg == stack_pointer_ureg;
  };
  const bool uses_frame_data = frame_input(source_register(op)) ||
                               std::ranges::any_of(memory_moves(op), [&](const auto &move) {
                                 return move.write && frame_input(move.reg);
                               });
  const bool uses_frame_address =
      std::ranges::find(dependencies, frame_pointer_index) != dependencies.end();
  const auto frame_match = [&](unsigned effect) {
    auto *const tag = builder_.getInt32(dag_access_tag(frame_pointer_index) | effect);
    recent_match = builder_.CreateOr(recent_match, builder_.CreateICmpEQ(previous, tag));
    earlier_match = builder_.CreateOr(earlier_match, builder_.CreateICmpEQ(earlier, tag));
  };
  if (uses_frame_data || uses_frame_address ||
      std::ranges::find(dependencies, stack_pointer_index) != dependencies.end()) {
    frame_match(history_frame_restore);
  }
  if (uses_frame_data || uses_frame_address) { frame_match(history_frame_jump); }
  stall = builder_.CreateSelect(recent_match,
                                builder_.getInt64(2),
                                builder_.CreateSelect(earlier_match, builder_.getInt64(1), stall));
  if (branch(op) && branch_condition(op) != true_condition && !observes_not_lce(op)) {
    // Concurrent Decode/Address hazards overlap.
    auto *address = branch_address_stall(values, branch_condition(op));
    stall = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umax, stall, address);
  }
  if (observes_astat_condition(op)) {
    auto *interlock =
        builder_.CreateZExt(pending_astat(values, history_astat_effect), builder_.getInt64Ty());
    stall = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umax, stall, interlock);
  }
  const auto lce = not_lce_.find(op.address);
  if (lce != not_lce_.end() && op.address == lce->second.start) {
    auto *interlock = builder_.CreateSelect(
        loop_count_loaded(values), builder_.getInt64(branch(op) ? 2 : 1), builder_.getInt64(0));
    stall = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umax, stall, interlock);
  }
  return stall;
}

PipelineEffects
Lowering::begin_pipeline(Values &values, const Instruction &op, llvm::Value *lanes, bool partial) {
  const PipelineEffects pipeline{.stall = pipeline_stall(values, op),
                                 .tag = loaded_tag(values, op)};
  if (partial) { guard_retargeted_loop(values, op, lanes, pipeline); }
  age_loop_counter_write(values, op, pipeline.stall, partial);
  apply_pc_stack_stall(values, pipeline.stall);
  return pipeline;
}

void Lowering::retire_pipeline(Values &values, PipelineEffects effects) {
  const auto [stall, tag] = effects;
  auto *history =
      builder_.CreateAnd(builder_.CreateShl(values[dag_history_value], builder_.getInt32(8)),
                         builder_.getInt32(history_older_mask));
  auto *effect =
      builder_.CreateAnd(builder_.CreateShl(values[dag_history_value], builder_.getInt32(1)),
                         builder_.getInt32(history_astat_effect));
  history = builder_.CreateOr(history, effect);
  history = builder_.CreateSelect(
      builder_.CreateICmpEQ(stall, builder_.getInt64(0)), history, builder_.getInt32(0));
  auto *write = builder_.CreateSelect(
      values[astat_written_value], builder_.getInt32(history_astat_write), builder_.getInt32(0));
  history = builder_.CreateOr(history, write);
  if (stack_pointer_effects_) {
    auto *pending = builder_.CreateIsNotNull(pending_pc_stack(values));
    auto *old_depth = builder_.CreateAdd(values[pc_stack_depth_value], builder_.getInt32(1));
    auto *prior = builder_.CreateSelect(pending, old_depth, builder_.getInt32(0));
    history = builder_.CreateOr(
        history, builder_.CreateShl(prior, builder_.getInt32(prior_pc_stack_history_shift)));
    apply_pc_stack_pointer(values, pending);
    if (pc_stack_write_ != nullptr) {
      history = builder_.CreateOr(
          history, builder_.CreateShl(pc_stack_write_, builder_.getInt32(pc_stack_history_shift)));
      pc_stack_write_ = nullptr;
    }
  }
  values[dag_history_value] = builder_.CreateOr(history, tag);
  values[astat_written_value] = builder_.getFalse();
  values[extra_cycles_value] = builder_.CreateAdd(values[extra_cycles_value], stall);
}

Arithmetic Lowering::shifter(const Values &values, const Compute &compute) {
  auto *source = fixed_word(values[compute.inputs[0]]);
  if (std::ranges::find(shift::leading_ops, compute.opcode) != shift::leading_ops.end()) {
    return shifter_result(values, leading_bits(values, compute.opcode, source));
  }
  const bool immediate = compute.kind == ComputeKind::shift_immediate;
  ShiftOperands operands{.source = source,
                         .amount = immediate ? vector(32, compute.immediate)
                                             : fixed_word(values[compute.inputs[1]])};
  if (shift::field(compute.opcode)) {
    return shifter_result(values, shift_field(values, compute, operands));
  }
  const bool bit_operation = compute.opcode >= shift::set_bit && compute.opcode <= shift::test_bit;
  if (bit_operation) { return shifter_result(values, single_bit(compute.opcode, operands)); }
  if (immediate) {
    operands.amount =
        builder_.CreateSExt(vector(8, compute.immediate & byte_mask), vector_type(32));
  }
  return shifter_result(values, shifting(values, compute, operands));
}

Arithmetic Lowering::shifter_result(const Values &values, ShifterResult result) {
  constexpr std::uint32_t shifter_flags = 0x3800;
  constexpr std::uint32_t shifter_zero = 0x1000;
  constexpr std::uint32_t shifter_overflow = 0x800;
  constexpr std::uint32_t shifter_sign = 0x2000;
  auto *status = builder_.CreateAnd(values[status_value], vector(32, ~shifter_flags));
  if (!result.clears_zero) {
    auto *zero = builder_.CreateICmpEQ(result.word, vector(32, 0));
    status = builder_.CreateOr(status, flag(zero, shifter_zero));
  }
  if (result.overflow != nullptr) {
    status = builder_.CreateOr(status, flag(result.overflow, shifter_overflow));
  }
  if (result.sign != nullptr) {
    status = builder_.CreateOr(status, flag(result.sign, shifter_sign));
  }
  auto *raw = result.writes ? builder_.CreateShl(builder_.CreateZExt(result.word, vector_type(64)),
                                                 vector(64, raw_extension_bits))
                            : nullptr;
  return {.raw = raw, .status = status, .sticky = values[sticky_value]};
}

ShifterResult
Lowering::shifting(const Values &values, const Compute &compute, ShiftOperands operands) {
  const auto [source, count] = operands;
  if (compute.opcode == shift::rotate) {
    return {.word = builder_.CreateIntrinsic(
                llvm::Intrinsic::fshl, {vector_type(32)}, {source, source, count})};
  }
  const bool arithmetic =
      compute.opcode == shift::arithmetic || compute.opcode == shift::arithmetic_or;
  auto *wide_type = vector_type(64);
  auto *left = builder_.CreateICmpSGT(count, vector(32, 0));
  auto *magnitude = builder_.CreateSelect(left, count, builder_.CreateNeg(count));
  // Unsigned clamping also handles the two's-complement magnitude of INT32_MIN.
  auto *bounded = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, magnitude, vector(32, 32));
  auto *distance = builder_.CreateZExt(bounded, wide_type);
  auto *wide =
      arithmetic ? builder_.CreateSExt(source, wide_type) : builder_.CreateZExt(source, wide_type);
  auto *up = builder_.CreateShl(wide, distance);
  auto *down =
      arithmetic ? builder_.CreateAShr(wide, distance) : builder_.CreateLShr(wide, distance);
  auto *result = builder_.CreateTrunc(builder_.CreateSelect(left, up, down), vector_type(32));
  auto *overflow = left;
  if (arithmetic) {
    overflow =
        builder_.CreateAnd(left, builder_.CreateICmpNE(up, builder_.CreateSExt(result, wide_type)));
  }
  if (compute.opcode == shift::logical_or || compute.opcode == shift::arithmetic_or) {
    result = builder_.CreateOr(result, fixed_word(values[compute.outputs[0]]));
  }
  if (compute.opcode == shift::arithmetic_or) {
    overflow = builder_.CreateOr(overflow, builder_.CreateICmpSGE(count, vector(32, 32)));
  }
  return {.word = result, .overflow = overflow};
}

ShifterResult Lowering::single_bit(unsigned opcode, ShiftOperands operands) {
  const auto [source, position] = operands;
  constexpr unsigned last_bit = 31;
  auto *outside = builder_.CreateICmpUGT(position, vector(32, last_bit));
  auto *distance = builder_.CreateAnd(position, vector(32, last_bit));
  auto *mask =
      builder_.CreateSelect(outside, vector(32, 0), builder_.CreateShl(vector(32, 1), distance));
  switch (opcode) {
    case shift::set_bit: return {.word = builder_.CreateOr(source, mask), .overflow = outside};
    case shift::clear_bit:
      return {.word = builder_.CreateAnd(source, builder_.CreateNot(mask)), .overflow = outside};
    case shift::toggle_bit: return {.word = builder_.CreateXor(source, mask), .overflow = outside};
    default:
      return {.word = builder_.CreateAnd(source, mask), .overflow = outside, .writes = false};
  }
}

ShifterResult
Lowering::shift_field(const Values &values, const Compute &compute, ShiftOperands operands) {
  constexpr unsigned field_bits = 6;
  constexpr unsigned field_mask = (1U << field_bits) - 1;
  constexpr unsigned sign_extension = 8;
  constexpr unsigned word_bits = 32;
  const bool extract = compute.opcode == shift::extract || compute.opcode == shift::extract_signed;
  const auto [source, argument] = operands;
  auto *start = builder_.CreateAnd(argument, vector(32, field_mask));
  auto *length = builder_.CreateAnd(builder_.CreateLShr(argument, vector(32, field_bits)),
                                    vector(32, field_mask));
  auto *end = builder_.CreateAdd(start, length);
  auto *overflow = builder_.CreateICmpUGT(end, vector(32, word_bits));
  auto *wide_type = vector_type(64);
  auto *wide_start = builder_.CreateZExt(start, wide_type);
  auto *wide_length = builder_.CreateZExt(length, wide_type);
  auto *wide_source = builder_.CreateZExt(source, wide_type);
  auto *mask = builder_.CreateSub(builder_.CreateShl(vector(64, 1), wide_length), vector(64, 1));
  auto *field = extract ? builder_.CreateAnd(builder_.CreateLShr(wide_source, wide_start), mask)
                        : builder_.CreateShl(builder_.CreateAnd(wide_source, mask), wide_start);
  auto *word = builder_.CreateTrunc(field, vector_type(32));
  if ((compute.opcode & sign_extension) != 0) {
    auto *sign_end = extract ? length : end;
    auto *shift_by = builder_.CreateAnd(builder_.CreateSub(vector(32, word_bits), sign_end),
                                        vector(32, word_bits - 1));
    auto *extended = builder_.CreateAShr(builder_.CreateShl(word, shift_by), shift_by);
    auto *nonempty = builder_.CreateICmpNE(length, vector(32, 0));
    auto *sign_valid = builder_.CreateAnd(nonempty, builder_.CreateNot(overflow));
    word = builder_.CreateSelect(sign_valid, extended, word);
  }
  if (compute.opcode == shift::deposit_or || compute.opcode == shift::deposit_or_signed) {
    word = builder_.CreateOr(word, fixed_word(values[compute.outputs[0]]));
  }
  return {.word = word, .overflow = overflow};
}

ShifterResult Lowering::leading_bits(const Values &values, unsigned opcode, llvm::Value *source) {
  const auto count_zeros = [&](llvm::Value *word) {
    return builder_.CreateIntrinsic(
        llvm::Intrinsic::ctlz, {vector_type(32)}, {word, builder_.getFalse()});
  };
  auto *inverse = builder_.CreateNot(source);
  if (opcode == shift::leading_zero || opcode == shift::leading_one) {
    auto *count = count_zeros(opcode == shift::leading_zero ? source : inverse);
    return {.word = count, .overflow = builder_.CreateICmpEQ(count, vector(32, 32))};
  }
  auto *sign = builder_.CreateICmpSLT(source, vector(32, 0));
  auto *count = count_zeros(builder_.CreateSelect(sign, inverse, source));
  auto *exponent = builder_.CreateSub(vector(32, 1), count);
  if (opcode == shift::exponent_extended) {
    constexpr std::uint32_t alu_overflow = 2;
    auto *extended = bit(values[status_value], alu_overflow);
    exponent = builder_.CreateSelect(extended, vector(32, 1), exponent);
    sign = builder_.CreateXor(sign, extended);
  }
  return {.word = exponent, .sign = sign};
}

llvm::Value *Lowering::fifo_operand(const Values &values, const Compute &compute) {
  return compute.kind == ComputeKind::shift_immediate ? vector(32, compute.immediate)
                                                      : fixed_word(values[compute.inputs[1]]);
}

llvm::Value *Lowering::fifo_length(const Values &values, const Compute &compute) {
  auto *operand = fifo_operand(values, compute);
  constexpr unsigned length_mask = 63;
  return compute.kind == ComputeKind::shift_immediate
             ? operand
             : builder_.CreateAnd(operand, vector(32, length_mask));
}

void Lowering::guard_fifo(const Values &values, const Instruction &op, bool partial) {
  if (!shift::fifo_transfer(op.compute)) { return; }
  auto *pointer = values[fifo_pointer_value];
  auto *length = fifo_length(values, op.compute);
  auto *capacity = vector(32, shift::fifo_bits);
  auto *available =
      op.compute.opcode == shift::fifo_deposit ? builder_.CreateSub(capacity, pointer) : pointer;
  auto *invalid =
      builder_.CreateOr(builder_.CreateICmpUGT(length, vector(32, shift::fifo_length_limit)),
                        builder_.CreateOr(builder_.CreateICmpUGT(pointer, capacity),
                                          builder_.CreateICmpUGT(length, available)));
  auto *admitted = compute_condition(values, op);
  auto *fault = builder_.CreateOrReduce(builder_.CreateAnd(admitted, invalid));
  instruction_guard(values, op, builder_.CreateNot(fault), partial, NativeExit::invalid_fifo);
}

Arithmetic Lowering::bit_fifo(Values &values,
                              const Values &before,
                              const Compute &compute,
                              llvm::Value *selected) {
  constexpr std::uint32_t fifo_full = 0x4000;
  auto *pointer = before[fifo_pointer_value];
  if (compute.opcode == shift::fifo_read) {
    return shifter_result(before, {.word = pointer, .clears_zero = true});
  }
  ShifterResult result{.writes = false, .clears_zero = true};
  if (compute.opcode == shift::fifo_write) {
    pointer =
        builder_.CreateAnd(fifo_operand(before, compute), vector(32, shift::fifo_pointer_mask));
    result.overflow = builder_.CreateICmpUGT(pointer, vector(32, shift::fifo_bits));
  } else {
    auto *length = fifo_length(before, compute);
    auto *old = before[fifo_value];
    auto *wide = vector_type(64);
    auto *max_shift = vector(64, shift::fifo_bits - 1);
    auto *distance = builder_.CreateAnd(builder_.CreateZExt(length, wide), max_shift);
    const auto right_shift = [&](llvm::Value *width) {
      return builder_.CreateAnd(builder_.CreateSub(vector(64, shift::fifo_bits), width), max_shift);
    };
    if (compute.opcode == shift::fifo_deposit) {
      auto *old_shift = right_shift(builder_.CreateZExt(pointer, wide));
      auto *prefix = builder_.CreateShl(vector(64, ~std::uint64_t{0}), old_shift);
      prefix = builder_.CreateSelect(
          builder_.CreateICmpEQ(pointer, vector(32, 0)), vector(64, 0), prefix);
      pointer = builder_.CreateAdd(pointer, length);
      auto *input = builder_.CreateZExt(fixed_word(before[compute.inputs[0]]), wide);
      auto *mask = builder_.CreateSub(builder_.CreateShl(vector(64, 1), distance), vector(64, 1));
      auto *appended = builder_.CreateShl(builder_.CreateAnd(input, mask),
                                          right_shift(builder_.CreateZExt(pointer, wide)));
      auto *next = builder_.CreateOr(builder_.CreateAnd(old, prefix), appended);
      values[fifo_value] = builder_.CreateSelect(selected, next, old);
    } else {
      auto *word =
          builder_.CreateTrunc(builder_.CreateLShr(old, right_shift(distance)), vector_type(32));
      auto *empty = builder_.CreateICmpEQ(length, vector(32, 0));
      result = {.word = builder_.CreateSelect(empty, vector(32, 0), word)};
      if (compute.opcode == shift::fifo_peek) { return shifter_result(before, result); }
      pointer = builder_.CreateSub(pointer, length);
      values[fifo_value] = builder_.CreateSelect(selected, builder_.CreateShl(old, distance), old);
    }
    fifo_written_ = true;
  }
  fifo_pointer_written_ = true;
  values[fifo_pointer_value] = builder_.CreateSelect(selected, pointer, before[fifo_pointer_value]);
  auto effect = shifter_result(before, result);
  effect.status = builder_.CreateOr(
      builder_.CreateAnd(effect.status, vector(32, ~fifo_full)),
      flag(builder_.CreateICmpUGE(pointer, vector(32, shift::fifo_length_limit)), fifo_full));
  return effect;
}

void Lowering::load_fifo(Values &values) {
  if (!uses_fifo_) { return; }
  const bool simd = (context_ & simd_mode) != 0;
  values[fifo_value] =
      pair(load(64, fifo_slot), simd ? load(64, fifo_slot + 1) : builder_.getInt64(0), 64);
  auto *x = builder_.CreateZExt(load(8, fifo_pointer_slot), builder_.getInt32Ty());
  auto *y = simd ? builder_.CreateZExt(load(8, fifo_pointer_slot + 1), builder_.getInt32Ty())
                 : builder_.getInt32(0);
  values[fifo_pointer_value] = pair(x, y, 32);
}

void Lowering::spill_fifo(const Values &values) {
  const unsigned lanes = (context_ & simd_mode) != 0 ? 2U : 1U;
  for (unsigned lane = 0; lane < lanes; ++lane) {
    auto *index = builder_.getInt32(lane);
    if (fifo_written_) {
      store(builder_.CreateExtractElement(values[fifo_value], index), fifo_slot + lane);
    }
    if (fifo_pointer_written_) {
      auto *pointer = builder_.CreateExtractElement(values[fifo_pointer_value], index);
      store(builder_.CreateTrunc(pointer, builder_.getInt8Ty()), fifo_pointer_slot + lane);
    }
  }
}

void Lowering::load_accumulators(Values &values) {
  if (!uses_multiplier_) { return; }
  const auto swap = (context_ & multiplier_swap_mode) != 0 ? 1U : 0U;
  auto *type = llvm::IntegerType::get(module_.getContext(), accumulator_bits);
  for (unsigned bank = 0; bank < accumulator_banks; ++bank) {
    const auto physical = bank ^ swap;
    const auto load_lane = [&](unsigned lane) {
      auto *low = builder_.CreateZExt(load(mr_limb_bits, mr_slot(lane, physical, 0)), type);
      auto *middle = builder_.CreateZExt(load(mr_limb_bits, mr_slot(lane, physical, 1)), type);
      auto *high = builder_.CreateZExt(load(mr_guard_bits, mr_slot(lane, physical, 2)), type);
      return builder_.CreateOr(builder_.CreateOr(low, builder_.CreateShl(middle, mr_limb_bits)),
                               builder_.CreateShl(high, mr_guard_shift));
    };
    auto *x = load_lane(0);
    auto *y = (context_ & simd_mode) != 0 ? load_lane(1) : llvm::ConstantInt::get(type, 0);
    values[accumulator_value + bank] = pair(x, y, accumulator_bits);
  }
}

void Lowering::spill_accumulator(unsigned bank, llvm::Value *value) {
  const auto physical = bank ^ ((context_ & multiplier_swap_mode) != 0 ? 1U : 0U);
  const unsigned lanes = (context_ & simd_mode) != 0 ? 2U : 1U;
  for (unsigned lane = 0; lane < lanes; ++lane) {
    auto *raw = builder_.CreateExtractElement(value, builder_.getInt32(lane));
    store(builder_.CreateTrunc(raw, builder_.getInt32Ty()), mr_slot(lane, physical, 0));
    store(builder_.CreateTrunc(builder_.CreateLShr(raw, mr_limb_bits), builder_.getInt32Ty()),
          mr_slot(lane, physical, 1));
    store(builder_.CreateTrunc(builder_.CreateLShr(raw, mr_guard_shift), builder_.getInt16Ty()),
          mr_slot(lane, physical, 2));
  }
}

void Lowering::write_accumulator(Values &values,
                                 unsigned bank,
                                 llvm::Value *value,
                                 llvm::Value *selected) {
  const auto slot = accumulator_value + bank;
  values[slot] = builder_.CreateSelect(selected, value, values[slot]);
  accumulator_written_[bank] = true;
}

llvm::Value *Lowering::product(const Values &values, const Compute &compute) {
  const bool signed_x = (compute.opcode & product_signed_x) != 0;
  const bool signed_y = (compute.opcode & product_signed_y) != 0;
  const bool scalar = (context_ & simd_mode) == 0;
  const auto lane_type = [&](unsigned bits) -> llvm::Type * {
    return scalar ? static_cast<llvm::Type *>(builder_.getIntNTy(bits)) : vector_type(bits);
  };
  const auto operand = [&](unsigned reg, bool is_signed) {
    auto *raw =
        scalar ? builder_.CreateExtractElement(values[reg], builder_.getInt32(0)) : values[reg];
    auto *word = builder_.CreateTrunc(builder_.CreateLShr(raw, raw_extension_bits), lane_type(32));
    return builder_.CreateIntCast(word, lane_type(64), is_signed);
  };
  auto *narrow = builder_.CreateMul(operand(compute.inputs[0], signed_x),
                                    operand(compute.inputs[1], signed_y));
  auto *wide = builder_.CreateIntCast(narrow, lane_type(accumulator_bits), signed_x || signed_y);
  if (signed_x && signed_y && (compute.opcode & fractional_product) != 0) {
    wide = builder_.CreateShl(wide, 1);
  }
  if (scalar) {
    return pair(wide, llvm::Constant::getNullValue(lane_type(accumulator_bits)), accumulator_bits);
  }
  return wide;
}

llvm::Value *Lowering::q31_word(llvm::Value *value) {
  // Signed fractional products and the admitted MR1 seeds have zero bit 0.
  // Remove the implicit doubling used by the architectural accumulator.
  auto *lane = builder_.CreateExtractElement(value, builder_.getInt32(0));
  return builder_.CreateTrunc(builder_.CreateAShr(lane, 1), builder_.getInt64Ty());
}

llvm::Value *Lowering::q31_accumulator(llvm::Value *value) {
  auto *wide = builder_.getIntNTy(accumulator_bits);
  auto *lane = builder_.CreateShl(builder_.CreateSExt(value, wide), 1);
  return pair(lane, llvm::ConstantInt::get(wide, 0), accumulator_bits);
}

llvm::Value *Lowering::round_q31(llvm::Value *value) {
  constexpr unsigned fractional_bits = 31;
  constexpr auto fraction = (std::uint64_t{1} << fractional_bits) - 1;
  constexpr auto half_minus_one = fraction / 2;
  auto *middle = builder_.CreateLShr(value, fractional_bits);
  auto *odd = builder_.CreateAnd(middle, builder_.getInt64(1));
  auto *adjusted =
      builder_.CreateAdd(value, builder_.CreateAdd(builder_.getInt64(half_minus_one), odd));
  return builder_.CreateAnd(adjusted, builder_.getInt64(~fraction));
}

Arithmetic Lowering::q31_result(const Values &values, llvm::Value *sum, bool saturated) {
  constexpr unsigned fractional_bits = 31;
  constexpr auto fraction = (std::uint64_t{1} << fractional_bits) - 1;
  auto *zero = builder_.getInt64(0);
  auto *word = builder_.CreateAShr(sum, fractional_bits);
  auto *tiny =
      builder_.CreateICmpULT(builder_.CreateAdd(word, builder_.getInt64(1)), builder_.getInt64(2));
  auto *inexact = builder_.CreateIsNotNull(builder_.CreateAnd(sum, builder_.getInt64(fraction)));
  const auto select_flag = [&](llvm::Value *condition, std::uint32_t mask) {
    return builder_.CreateSelect(condition, builder_.getInt32(mask), builder_.getInt32(0));
  };
  auto *negative = select_flag(builder_.CreateICmpSLT(sum, zero), multiplier_negative);
  auto *underflow = select_flag(builder_.CreateAnd(tiny, inexact), multiplier_underflow);
  auto *flags = builder_.CreateOr(negative, underflow);
  auto *sticky = values[sticky_value];
  if (saturated) {
    const auto signed_word = [&](std::int32_t value) {
      return builder_.getInt64(static_cast<std::uint64_t>(static_cast<std::int64_t>(value)));
    };
    word = builder_.CreateBinaryIntrinsic(
        llvm::Intrinsic::smax, word, signed_word(std::numeric_limits<std::int32_t>::min()));
    word = builder_.CreateBinaryIntrinsic(
        llvm::Intrinsic::smin, word, signed_word(std::numeric_limits<std::int32_t>::max()));
  } else {
    // Architectural doubling overflows the signed 64-bit limb exactly
    // when the two highest bits of the unscaled sum differ.
    auto *shifted = builder_.CreateShl(sum, 1);
    auto *outside = builder_.CreateICmpSLT(builder_.CreateXor(sum, shifted), zero);
    flags = builder_.CreateOr(flags, select_flag(outside, multiplier_overflow));
    auto *x = builder_.CreateExtractElement(sticky, builder_.getInt32(0));
    x = builder_.CreateOr(x, select_flag(outside, multiplier_sticky_overflow));
    sticky = builder_.CreateInsertElement(sticky, x, builder_.getInt32(0));
  }
  auto *status = values[status_value];
  auto *x = builder_.CreateExtractElement(status, builder_.getInt32(0));
  x = builder_.CreateOr(builder_.CreateAnd(x, builder_.getInt32(~multiplier_flags)), flags);
  status = builder_.CreateInsertElement(status, x, builder_.getInt32(0));
  auto *raw = builder_.CreateShl(
      builder_.CreateZExt(builder_.CreateTrunc(word, builder_.getInt32Ty()), builder_.getInt64Ty()),
      raw_extension_bits);
  return {.raw = pair(raw, zero, 64), .status = status, .sticky = sticky};
}

llvm::Value *Lowering::round_accumulator(llvm::Value *value) {
  auto *middle = builder_.CreateLShr(value, mr_limb_bits);
  auto *odd = builder_.CreateTrunc(middle, vector_type(1));
  constexpr auto half_minus_one = (std::uint64_t{1} << (mr_limb_bits - 1)) - 1;
  // An even retained word rounds up above half. An odd retained word
  // rounds up at half. Adding the bias puts that carry into the word.
  auto *bias = builder_.CreateAdd(vector(accumulator_bits, half_minus_one),
                                  builder_.CreateZExt(odd, vector_type(accumulator_bits)));
  auto *fraction = vector(accumulator_bits, std::numeric_limits<std::uint32_t>::max());
  return builder_.CreateAnd(builder_.CreateAdd(value, bias), builder_.CreateNot(fraction));
}

llvm::Value *Lowering::saturate_accumulator(llvm::Value *value, MultiplierFormat format) {
  const unsigned width = format.fractional ? 64U : 32U;
  const auto sign = std::uint64_t{1} << (width - 1);
  const auto maximum = format.signed_result ? sign - 1 : (sign | (sign - 1));
  auto *upper = vector(accumulator_bits, maximum);
  if (!format.signed_result) {
    return builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, value, upper);
  }
  auto *lower = builder_.CreateSExt(vector(width, sign), vector_type(accumulator_bits));
  auto *truncated = builder_.CreateTrunc(value, vector_type(width));
  auto *extended = builder_.CreateSExt(truncated, vector_type(accumulator_bits));
  auto *in_range = builder_.CreateICmpEQ(value, extended);
  auto *negative = builder_.CreateICmpSLT(value, vector(accumulator_bits, 0));
  return builder_.CreateSelect(in_range, value, builder_.CreateSelect(negative, lower, upper));
}

Arithmetic
Lowering::multiplier_result(const Values &values, llvm::Value *value, MultiplierFormat format) {
  auto *zero = vector(accumulator_bits, 0);
  auto *negative = builder_.CreateICmpSLT(value, zero);
  auto *status =
      builder_.CreateOr(builder_.CreateAnd(values[status_value], vector(32, ~multiplier_flags)),
                        flag(negative, multiplier_negative));
  auto *sticky = values[sticky_value];
  if (!format.saturated) {
    const unsigned width = format.fractional ? 64U : 32U;
    auto *narrow = builder_.CreateTrunc(value, vector_type(width));
    auto *extended =
        builder_.CreateIntCast(narrow, vector_type(accumulator_bits), format.signed_result);
    auto *overflow = builder_.CreateICmpNE(value, extended);
    status = builder_.CreateOr(status, flag(overflow, multiplier_overflow));
    sticky = builder_.CreateOr(sticky, flag(overflow, multiplier_sticky_overflow));
  }
  auto *word = value;
  if (format.fractional) {
    word = builder_.CreateLShr(value, mr_limb_bits);
    auto *upper_zero = builder_.CreateICmpEQ(word, zero);
    if (format.signed_result) {
      auto *sign_fill = builder_.CreateLShr(builder_.CreateNot(zero), mr_limb_bits);
      upper_zero = builder_.CreateOr(upper_zero, builder_.CreateICmpEQ(word, sign_fill));
    }
    auto *low = builder_.CreateTrunc(value, vector_type(32));
    auto *underflow = builder_.CreateAnd(upper_zero, builder_.CreateICmpNE(low, vector(32, 0)));
    status = builder_.CreateOr(status, flag(underflow, multiplier_underflow));
  }
  auto *raw = builder_.CreateShl(
      builder_.CreateZExt(builder_.CreateTrunc(word, vector_type(32)), vector_type(64)),
      vector(64, raw_extension_bits));
  return {.raw = raw, .status = status, .sticky = sticky};
}

Arithmetic Lowering::multiplier_q31(
    Values &values, const Compute &compute, llvm::Value *selected, unsigned bank, bool saturated) {
  auto *sum = q31_word(values[accumulator_value + bank]);
  if (saturated) { return q31_result(values, sum, true); }
  const auto opcode = compute.opcode;
  if (opcode < product_opcode) {
    sum = round_q31(sum);
  } else {
    auto *term = q31_word(product(values, compute));
    if (opcode >= msub_opcode) {
      sum = builder_.CreateSub(sum, term);
    } else if (opcode >= mac_opcode) {
      sum = builder_.CreateAdd(sum, term);
    } else {
      sum = term;
    }
  }
  auto result = q31_result(values, sum, false);
  if ((opcode & destination_mr) != 0) {
    write_accumulator(values, bank, q31_accumulator(sum), selected);
    result.raw = nullptr;
  }
  return result;
}

Arithmetic Lowering::multiplier(Values &values, const Compute &compute, llvm::Value *selected) {
  const auto opcode = compute.opcode;
  const auto bank = (opcode & background_mr) != 0 ? 1U : 0U;
  const bool binary = opcode >= product_opcode;
  const bool fractional = (opcode & fractional_product) != 0;
  const bool signed_result =
      binary ? (opcode & (product_signed_x | product_signed_y)) != 0 : (opcode & 1U) != 0;
  const bool saturated = opcode < clear_mrf_opcode;
  const MultiplierFormat format{
      .fractional = fractional, .signed_result = signed_result, .saturated = saturated};
  if (narrow_q31_ && fractional && signed_result) {
    return multiplier_q31(values, compute, selected, bank, saturated);
  }
  llvm::Value *value = values[accumulator_value + bank];
  if (binary) {
    auto *term = product(values, compute);
    if (opcode >= msub_opcode) {
      value = builder_.CreateSub(value, term);
    } else if (opcode >= mac_opcode) {
      value = builder_.CreateAdd(value, term);
    } else {
      value = term;
    }
    if ((opcode & 1U) != 0) { value = round_accumulator(value); }
  } else if (saturated) {
    value = saturate_accumulator(value, format);
  } else if (opcode >= round_mr_opcode) {
    value = round_accumulator(value);
  } else {
    value = vector(accumulator_bits, 0);
  }
  auto result = multiplier_result(values, value, format);
  if ((opcode & destination_mr) != 0) {
    write_accumulator(values, bank, value, selected);
    result.raw = nullptr;
  }
  return result;
}

Arithmetic
Lowering::move_accumulator(Values &values, const Compute &compute, llvm::Value *selected) {
  constexpr unsigned transfer_bank = 4;
  constexpr unsigned transfer_write = 1U << 16;
  const auto bank = (compute.opcode & transfer_bank) != 0 ? 1U : 0U;
  const auto part = compute.opcode & (transfer_bank - 1);
  const auto shift = part * mr_limb_bits;
  auto *old = values[accumulator_value + bank];
  llvm::Value *raw = nullptr;
  if ((compute.raw & transfer_write) != 0) {
    auto *word = builder_.CreateTrunc(
        builder_.CreateLShr(values[compute.inputs[0]], vector(64, raw_extension_bits)),
        vector_type(32));
    if (part == 2) { word = builder_.CreateTrunc(word, vector_type(mr_guard_bits)); }
    auto *input = builder_.CreateIntCast(word, vector_type(accumulator_bits), part == 1);
    const auto preserved =
        part == 2 ? std::numeric_limits<std::uint64_t>::max() : unsigned_limit - 1;
    auto *keep = vector(accumulator_bits, preserved);
    llvm::Value *mask = part == 0 ? builder_.CreateNot(keep) : keep;
    auto *next = builder_.CreateOr(builder_.CreateAnd(old, mask),
                                   builder_.CreateShl(input, vector(accumulator_bits, shift)));
    write_accumulator(values, bank, next, selected);
  } else {
    const unsigned width = part == 2 ? mr_guard_bits : mr_limb_bits;
    auto *word = builder_.CreateTrunc(builder_.CreateLShr(old, vector(accumulator_bits, shift)),
                                      vector_type(width));
    auto *normal = builder_.CreateIntCast(word, vector_type(32), part == 2);
    raw = builder_.CreateShl(builder_.CreateZExt(normal, vector_type(64)),
                             vector(64, raw_extension_bits));
  }
  return {.raw = raw,
          .status = builder_.CreateAnd(values[status_value], vector(32, ~multiplier_flags)),
          .sticky = values[sticky_value]};
}

Arithmetic Lowering::floating(const Values &before, const Compute &compute, FloatingOp operation) {
  const auto effect = emit_floating(builder_,
                                    operation,
                                    {.rnd32 = (context_ & rounding32_mode) != 0,
                                     .truncate = (context_ & truncation_mode) != 0,
                                     .fast_fp32 = execution_mode_ == ExecutionMode::fast_fp32,
                                     .saturate = (context_ & saturation_mode) != 0},
                                    {.left = before[compute.inputs[0]],
                                     .right = before[compute.inputs[1]],
                                     .status = before[status_value],
                                     .sticky = before[sticky_value]});
  return {.raw = effect.raw, .status = effect.status, .sticky = effect.sticky};
}

Arithmetic Lowering::multifunction(Values &values,
                                   const Values &before,
                                   const Compute &compute,
                                   llvm::Value *selected) {
  const bool is_floating = floating_multifunction(compute);
  Arithmetic multiplied;
  if (is_floating) {
    multiplied = floating(before, compute, FloatingOp::multiply);
  } else {
    auto multiply = compute;
    multiply.opcode = multifunction_product_opcode(compute);
    multiplied = multiplier(values, multiply, selected);
  }
  if (multiplied.raw != nullptr) {
    write_register(values, compute.outputs[0], multiplied.raw, selected);
  }
  auto alu_inputs = compute;
  alu_inputs.inputs[0] = compute.inputs[2];
  alu_inputs.inputs[1] = compute.inputs[3];
  auto result = is_floating ? floating(before, alu_inputs, floating_multifunction_alu(compute))
                            : arithmetic(before, alu_inputs, multifunction_alu_opcode(compute));
  // ALU writeback outranks the multiplier on a shared register (2-5).
  write_register(values, compute.outputs[1], result.raw, selected);
  if (compute.kind == ComputeKind::multiply_dual_alu) {
    const auto difference = is_floating ? floating(before, alu_inputs, FloatingOp::subtract)
                                        : arithmetic(before, alu_inputs, alu::subtract);
    // The simulator gives the sum priority over the difference on a shared output.
    // Floating butterflies also give the product priority over the difference.
    if (compute.outputs[1] != compute.outputs[2] &&
        (!is_floating || compute.outputs[0] != compute.outputs[2])) {
      write_register(values, compute.outputs[2], difference.raw, selected);
    }
    result.status = builder_.CreateOr(result.status, difference.status);
    result.sticky = builder_.CreateOr(result.sticky, difference.sticky);
  }
  result.raw = nullptr;
  result.status =
      builder_.CreateOr(builder_.CreateAnd(result.status, vector(32, ~multiplier_flags)),
                        builder_.CreateAnd(multiplied.status, vector(32, multiplier_flags)));
  result.sticky = builder_.CreateOr(result.sticky, multiplied.sticky);
  return result;
}

void Lowering::compute_instruction(Values &values,
                                   const Values &before,
                                   const Compute &compute,
                                   llvm::Value *selected) {
  Arithmetic result;
  if (floating_compute(compute)) {
    result = floating(before, compute, static_cast<FloatingOp>(compute.opcode));
  } else if (shift::fifo(compute)) {
    result = bit_fifo(values, before, compute, selected);
  } else if (compute.kind == ComputeKind::dual_alu) {
    const bool is_floating = floating_dual(compute);
    result = is_floating ? floating(before, compute, FloatingOp::add)
                         : arithmetic(before, compute, alu::add);
    const auto difference = is_floating ? floating(before, compute, FloatingOp::subtract)
                                        : arithmetic(before, compute, alu::subtract);
    result.status = builder_.CreateOr(result.status, difference.status);
    result.sticky = builder_.CreateOr(result.sticky, difference.sticky);
    // The common writeback below commits the sum after the difference.
    write_register(values, compute.outputs[1], difference.raw, selected);
  } else if (compute.kind == ComputeKind::shifter || compute.kind == ComputeKind::shift_immediate) {
    result = shifter(before, compute);
  } else if (fixed_multiplier(compute)) {
    result = multiplier(values, compute, selected);
  } else if (fixed_multifunction(compute) || floating_multifunction(compute)) {
    result = multifunction(values, before, compute, selected);
  } else if (compute.kind == ComputeKind::mr_transfer) {
    result = move_accumulator(values, compute, selected);
  } else {
    result = arithmetic(before, compute, compute.opcode);
  }
  if (result.raw != nullptr) { write_register(values, compute.outputs[0], result.raw, selected); }
  values[status_value] = builder_.CreateSelect(selected, result.status, before[status_value]);
  values[sticky_value] = builder_.CreateSelect(selected, result.sticky, before[sticky_value]);
}

llvm::Value *Lowering::compute_condition(const Values &values, const Instruction &op) {
  if (op.type == parallel_memory_type) { return condition(values, true_condition); }
  auto *selected = condition(values, op);
  if (op.type == branch_memory_type) {
    return builder_.CreateAnd(builder_.CreateNot(selected), condition(values, true_condition));
  }
  if (op.type != computed_branch_type && op.type != return_branch_type) { return selected; }
  if ((op.word & else_compute) != 0) {
    return builder_.CreateAnd(builder_.CreateNot(selected), condition(values, true_condition));
  }
  return (context_ & simd_mode) == 0 ? condition(values, true_condition) : selected;
}

void Lowering::immediate_instruction(Values &values, const Instruction &op, bool partial) {
  const auto reg = loaded_register(op);
  if (interrupt_control_register(reg)) {
    write_interrupt_control(values, op, builder_.getInt64(0));
    return;
  }
  const auto word = std::uint64_t{immediate_register_value(op)};
  if (reg == px_register) {
    constexpr unsigned word_bits = 32;
    store(builder_.getInt64((word << word_bits) | word), px_slot);
    return;
  }
  auto *raw = vector(64, word << raw_extension_bits);
  auto *selected = condition(values, true_condition);
  if (partial && loop_address_edits_.contains(op.address)) {
    prepare_loop_address_write(values, op, {.raw = raw, .selected = selected});
  } else {
    sample_before_loop_write(values, op, partial);
  }
  write_register(values, reg, raw, selected);
}

void Lowering::write_mode2(const Values &values,
                           const Instruction &op,
                           bool partial,
                           llvm::Value *memory_word) {
  auto *prior = load(32, mode2_slot);
  constexpr auto memory_controls = timer_enable | cache_disable | monitor_long_word_alignment;
  const auto supported = memory_word == nullptr ? mode2_writable_controls : memory_controls;
  auto *mask = builder_.getInt32(supported);
  llvm::Value *updated{};
  if (op.type == system_bit_type) {
    auto *bits = builder_.getInt32(static_cast<std::uint32_t>(op.word));
    updated = change_system_bits(prior, bits, system_bit_operation(op));
  } else {
    // Refuse changes to the other writable controls (PRM Table A-2).
    constexpr std::uint32_t writable_mode2 = 0x00380077;
    auto *word = memory_word == nullptr ? scalar_move_word(values, op) : memory_word;
    auto *selected =
        memory_word == nullptr ? scalar_move_condition(values, op) : builder_.getTrue();
    auto *change = builder_.CreateAnd(builder_.CreateXor(prior, word),
                                      builder_.getInt32(writable_mode2 & ~supported));
    auto *allowed = builder_.CreateOr(builder_.CreateNot(selected), builder_.CreateIsNull(change));
    instruction_guard(values, op, allowed, partial, NativeExit::unsupported_mode2_write);
    auto *next = builder_.CreateOr(builder_.CreateAnd(prior, builder_.CreateNot(mask)),
                                   builder_.CreateAnd(word, mask));
    updated = builder_.CreateSelect(selected, next, prior);
  }
  store(updated, mode2_slot);
  auto *changed = builder_.CreateXor(prior, updated);
  const auto event = [&](std::uint32_t bit, std::uint8_t kind) {
    auto *affected = builder_.CreateAnd(changed, builder_.getInt32(bit));
    return builder_.CreateSelect(
        builder_.CreateIsNotNull(affected), builder_.getInt8(kind), builder_.getInt8(0));
  };
  auto *events = builder_.CreateOr(event(timer_enable, timer_mode_event),
                                   event(cache_disable, cache_mode_event));
  events = builder_.CreateOr(events, event(cache_freeze, cache_freeze_event));
  store(builder_.CreateOr(load(8, owner_events_slot), events), owner_events_slot);
}

void Lowering::system_instruction(Values &values,
                                  const Instruction &op,
                                  llvm::Value *stall,
                                  bool partial) {
  if (writes_flag_bits(op)) {
    write_flag_bits(values, op, partial, stall);
  } else if (writes_interrupt_bits(op) || writes_interrupt_move(op)) {
    const auto before = values;
    write_interrupt_control(values, op, stall);
    if (op.compute.kind != ComputeKind::none) {
      compute_instruction(values, before, op.compute, compute_condition(before, op));
    }
  } else if (writes_lirptl_bits(op)) {
    write_lirptl(values, op, stall, partial);
  } else {
    system_bit_instruction(values, op);
  }
}

void Lowering::instruction(Values &values,
                           const Instruction &op,
                           bool partial,
                           llvm::Value *stall,
                           HardwareTurnPlan plan) {
  values[astat_written_value] = builder_.getFalse();
  loop_count_written_ = nullptr;
  if (frame_jump(op)) {
    auto *raw = read_register(values, op, frame_pointer_ureg);
    write_register(values, frame_save_register, raw, condition(values, true_condition));
    values[index_value + frame_pointer_index] = values[index_value + stack_pointer_index];
    return;
  }
  switch (loaded_register(op)) {
    case pcstk_register: guard_pc_stack_write(values, op, partial); break;
    case pcstkp_register:
      guard_pc_stack_pointer_write(values, op, scalar_move_condition(values, op), partial);
      break;
    case laddr_register:
      if (!partial || !loop_address_edits_.contains(op.address)) {
        guard_loop_address_write(values, op, scalar_move_condition(values, op), partial);
      }
      break;
    case curlcntr_register: guard_loop_counter_write(values, op, partial); break;
    default: break;
  }
  if (clock_reads_.contains(op.address)) {
    // Clock readers run after the preceding instructions have been charged.
    // Their own decode and address stalls precede the sampled execute cycle.
    auto *clock = builder_.CreateAdd(load(64, clock_slot), elapsed_cycles(values));
    clock_sample_ = builder_.CreateAdd(clock, pipeline_stall(values, op));
  }
  if (loop_setup(op)) {
    apply_pc_stack_pointer(values, builder_.getTrue());
    loop_push(values, op, partial);
    values[hazard_value] = builder_.getIntN(hazard_bits, 0);
    return;
  }
  if (single_memory_transfer(op) || conditional_memory(op) || op.type == parallel_memory_type) {
    data_transfer(values, op, partial, stall, plan);
    return;
  }
  if (!branch(op)) { values[hazard_value] = builder_.getIntN(hazard_bits, condition_hazard(op)); }
  if (op.type == stack_cache_type) {
    stack_control_instruction(values, op, partial, stall);
    return;
  }
  if (writes_mode(op) || writes_flag_value(op) || writes_mode2(op) || writes_lirptl_value(op)) {
    write_parallel_control(values, op, stall, partial);
    return;
  }
  if (op.type == immediate_move_type) {
    immediate_instruction(values, op, partial);
    return;
  }
  if (op.type == system_bit_type || writes_interrupt_move(op)) {
    system_instruction(values, op, stall, partial);
    return;
  }
  if (modifies_index(op)) {
    modify_instruction(values, op, plan.linear_dag);
    return;
  }
  const auto before = values;
  const auto &compute = op.compute;
  if (compute.kind == ComputeKind::none || op.type == return_branch_type) {
    if (op.type == register_move_type) { register_instruction(values, op, before, partial); }
    return;
  }
  compute_instruction(values, before, compute, compute_condition(before, op));
  if (op.type == register_move_type) { register_instruction(values, op, before, partial); }
}

void Lowering::memory_failure(const Values &values,
                              const Instruction &op,
                              llvm::Value *reason,
                              const MemoryMove &move,
                              llvm::Value *address) {
  for (const auto [slot, value] :
       {std::pair{memory_address, builder_.CreateZExt(address, builder_.getInt64Ty())},
        std::pair{memory_space,
                  static_cast<llvm::Value *>(builder_.getInt64(static_cast<unsigned>(move.space)))},
        std::pair{fault_instruction, static_cast<llvm::Value *>(builder_.getInt64(op.word))},
        std::pair{fault_instruction_bits, static_cast<llvm::Value *>(builder_.getInt64(op.bits))},
        std::pair{fault_memory_write, static_cast<llvm::Value *>(builder_.getInt64(move.write))}}) {
    builder_.CreateStore(
        value,
        builder_.CreateGEP(builder_.getInt64Ty(), function_->getArg(1), builder_.getInt64(slot)));
  }
  exit(values, builder_.getInt32(op.address), reason);
}

void Lowering::modify_instruction(Values &values, const Instruction &op, bool linear) {
  const auto modify = index_modify(op);
  if (op.type == index_modify_type) {
    dag_modify(values,
               modify,
               builder_.getInt32(static_cast<std::uint32_t>(op.word)),
               !linear,
               builder_.getTrue());
    return;
  }
  const auto before = values;
  auto *selected = compute_condition(before, op);
  if (op.compute.kind != ComputeKind::none) {
    compute_instruction(values, before, op.compute, selected);
  }
  dag_modify(values,
             modify,
             before[modifier_value + modify.modifier],
             true,
             builder_.CreateOrReduce(selected));
}

void Lowering::dag_modify(
    Values &values, IndexModify modify, llvm::Value *delta, bool circular, llvm::Value *selected) {
  auto *index = values[index_value + modify.source];
  auto *sum = builder_.CreateAdd(index, delta);
  llvm::Value *result = sum;
  if (circular) {
    auto *length = values[length_value + modify.source];
    auto *base = values[base_value + modify.source];
    auto *negative = builder_.CreateICmpSLT(delta, builder_.getInt32(0));
    auto *extended = builder_.getInt64Ty();
    auto *wide_sum = builder_.CreateAdd(builder_.CreateZExt(index, extended),
                                        builder_.CreateSExt(delta, extended));
    auto *wide_base = builder_.CreateZExt(base, extended);
    auto *end = builder_.CreateAdd(wide_base, builder_.CreateZExt(length, extended));
    auto *limit = builder_.CreateSelect(negative, wide_base, end);
    auto *wrapped = builder_.CreateXor(builder_.CreateICmpSGE(wide_sum, limit), negative);
    auto *nonempty = builder_.CreateICmpNE(length, builder_.getInt32(0));
    auto *adjusted = builder_.CreateSelect(
        negative, builder_.CreateAdd(sum, length), builder_.CreateSub(sum, length));
    auto *adjust = builder_.CreateAnd(nonempty, wrapped);
    result = builder_.CreateSelect(adjust, adjusted, sum);
    if ((modify.source & 7) == 7) {
      auto *overflow = adjust;
      if ((context_ & circular_mode) != 0) {
        auto *past_base = builder_.CreateXor(negative, builder_.CreateICmpUGE(sum, base));
        overflow = builder_.CreateSelect(nonempty, wrapped, past_base);
      }
      dag_overflow(values, modify.source, builder_.CreateAnd(selected, overflow));
    }
  }
  if (modify.reverse) {
    result = builder_.CreateUnaryIntrinsic(llvm::Intrinsic::bitreverse, result);
  }
  auto &destination = values[index_value + modify.destination];
  destination = builder_.CreateSelect(selected, result, destination);
}

void Lowering::dag_overflow(Values &values, unsigned index, llvm::Value *overflow) {
  constexpr unsigned first_sticky_bit = 17;
  constexpr unsigned first_interrupt_bit = 20;
  const auto dag = index / 8;
  latch_memory_event(
      values, overflow, 1U << (first_sticky_bit + dag), 1U << (first_interrupt_bit + dag));
}

void Lowering::latch_memory_event(Values &values,
                                  llvm::Value *raised,
                                  std::uint32_t sticky_mask,
                                  std::uint32_t interrupt_mask) {
  auto *sticky = builder_.CreateExtractElement(values[sticky_value], builder_.getInt32(0));
  sticky = builder_.CreateOr(
      sticky, builder_.CreateSelect(raised, builder_.getInt32(sticky_mask), builder_.getInt32(0)));
  values[sticky_value] =
      builder_.CreateInsertElement(values[sticky_value], sticky, builder_.getInt32(0));
  values[interrupt_latch_value] = builder_.CreateOr(
      values[interrupt_latch_value],
      builder_.CreateSelect(raised, builder_.getInt32(interrupt_mask), builder_.getInt32(0)));
}

llvm::Value *
Lowering::planned_pointer(const MemoryPlan &plan, llvm::Value *address, unsigned transfer) {
  if (plan.stride == 0) { return plan.pointers[transfer]; }
  auto *index = builder_.CreateZExt(address, builder_.getInt64Ty());
  if (plan.first != nullptr) { index = builder_.CreateSub(index, plan.first); }
  auto *offset = builder_.CreateMul(index, builder_.getInt64(plan.stride));
  return builder_.CreateGEP(builder_.getInt8Ty(), plan.pointers[0], offset);
}

bool Lowering::plan_changing_memory(const Instruction &op, const MemoryMove &move) {
  auto &plan = memory_plan_[{op.address, move.space}];
  plan.pointers.fill(llvm::PoisonValue::get(builder_.getPtrTy()));
  if (!supported_memory_view(move, MemoryView::normal_word)) { return false; }
  for (std::size_t i = 0; i < variant_.layout.regions.size(); ++i) {
    const auto &layout = variant_.layout.regions[i];
    if (layout.space != move.space || layout.count != (std::uint64_t{1} << 32) ||
        layout.view != MemoryView::normal_word || !native_backing(layout, move.write) ||
        (!host_protected(layout) && (!(move.write ? layout.writable : layout.readable) ||
                                     (move.write && aliases_code(variant_, i))))) {
      continue;
    }
    plan.pointers.fill(memory_binding(i, move.write));
    plan.stride = layout.byte_stride;
    return true;
  }
  return false;
}

std::optional<NativeExit> Lowering::memory_region_failure(const MemoryMove &move,
                                                          llvm::Value *callback,
                                                          std::size_t region) const {
  const auto &layout = variant_.layout.regions[region];
  const bool protected_view = host_protected(layout);
  if (!protected_view && !(move.write ? layout.writable : layout.readable)) {
    return NativeExit::access_fault;
  }
  if (!supported_memory_view(move, layout.view)) { return NativeExit::unsupported_memory_width; }
  const bool direct = native_backing(layout, move.write);
  if (!direct && callback == nullptr) { return NativeExit::unsupported_memory; }
  if (!protected_view && move.write && (!direct || !code_storage_known_) &&
      aliases_code(variant_, region)) {
    return NativeExit::code_alias;
  }
  return std::nullopt;
}

// A resolver is private to its unit. It has no access to the current packet or registers.
// Keep callback issue, fault context and the precise exit in the caller.
void Lowering::return_binding(llvm::Function *lookup,
                              llvm::Value *host,
                              llvm::Value *view,
                              NativeExit error) {
  llvm::Value *result = llvm::PoisonValue::get(lookup->getReturnType());
  result = builder_.CreateInsertValue(result, host, 0);
  result = builder_.CreateInsertValue(result, view, 1);
  builder_.CreateRet(
      builder_.CreateInsertValue(result, builder_.getInt8(static_cast<std::uint8_t>(error)), 2));
}

llvm::Function *Lowering::memory_lookup(const MemoryMove &move, bool expected, bool callback) {
  // PX has a separate width rule and never shares a resolver. For the other
  // registers the short view distinguishes normal-only from all data widths.
  const LookupKey key{move.space,
                      move.write,
                      supported_memory_view(move, MemoryView::short_word),
                      expected,
                      callback};
  auto *&lookup = memory_lookups_[key];
  if (lookup != nullptr) { return lookup; }
  auto *pointer = builder_.getPtrTy();
  auto *tag = builder_.getInt8Ty();
  auto *type = llvm::FunctionType::get(llvm::StructType::get(pointer, tag, tag),
                                       {pointer, builder_.getInt32Ty(), tag, pointer},
                                       false);
  lookup =
      llvm::Function::Create(type, llvm::GlobalValue::InternalLinkage, "memory.lookup", module_);
  lookup->addFnAttr(llvm::Attribute::NoInline);
  lookup->addFnAttr(llvm::Attribute::NoUnwind);
  lookup->addFnAttr(llvm::Attribute::WillReturn);
  lookup->setOnlyReadsMemory();
  const llvm::IRBuilderBase::InsertPointGuard save(builder_);
  builder_.SetCurrentDebugLocation({});
  builder_.SetInsertPoint(llvm::BasicBlock::Create(module_.getContext(), "entry", lookup));
  MemoryWord resolved{.address = lookup->getArg(1), .view = expected ? lookup->getArg(2) : nullptr};
  walk_regions(move, resolved, callback ? lookup->getArg(3) : nullptr, [&](NativeExit error) {
    return_binding(
        lookup, llvm::ConstantPointerNull::get(builder_.getPtrTy()), builder_.getInt8(0), error);
  });
  return_binding(lookup, resolved.host, resolved.view);
  return lookup;
}

struct WordBank {
  std::uint32_t first;
  std::uint64_t count;
  std::uint64_t slot;
};

// Each bucket suggests a bank. Only a successful range check for the
// entire access licenses a load or store. Prefer the longer bank on a
// collision, keeping the checked resolver for every miss.
void tag_word_banks(const std::vector<WordBank> &banks,
                    std::uint64_t span,
                    unsigned &shift,
                    std::vector<std::uint64_t> &slots) {
  constexpr auto count = WordPages::tag_count;
  shift = std::max(1U, static_cast<unsigned>(std::bit_width((span - 1) / (count - 1))));
  slots.assign(count, 0);
  for (const auto &bank : banks) {
    const auto last = (bank.first + bank.count - 1) >> shift;
    for (std::uint64_t j = bank.first >> shift; j <= last; ++j) {
      auto &entry = slots[j % count];
      if (((entry >> 32) & WordPages::length_mask) < bank.count) {
        entry = (bank.slot << WordPages::slot_shift) | (bank.count << 32) | bank.first;
      }
    }
  }
}

WordPages Lowering::word_pages(const MemoryMove &move) {
  const auto &regions = variant_.layout.regions;
  constexpr auto space_size = std::uint64_t{1} << 32;
  if (register_pointer_count + 2 * regions.size() >= space_size) { return {}; }
  std::uint64_t first = space_size;
  std::uint64_t end{};
  std::vector<WordBank> banks;
  for (std::size_t i = 0; i < regions.size(); ++i) {
    const auto &layout = regions[i];
    if (layout.space != move.space || layout.count == 0 || layout.view != MemoryView::normal_word ||
        layout.byte_stride != sizeof(std::uint32_t) || !native_backing(layout, move.write) ||
        (move.write ? (!layout.writable || aliases_code(variant_, i)) : !layout.readable)) {
      continue;
    }
    first = std::min(first, std::uint64_t{layout.first});
    end = std::max(end, layout.first + layout.count);
    banks.push_back({.first = layout.first,
                     .count = layout.count,
                     .slot = register_pointer_count + i + (move.write ? regions.size() : 0)});
  }
  if (banks.empty()) { return {}; }
  // Dense maps need just a slot and origin per whole page. Reserve
  // one more slot for a possibly unaligned first page.
  constexpr unsigned page_limit = 256;
  auto shift = static_cast<unsigned>(std::bit_width((end - first - 1) / (page_limit - 1)));
  const auto width = std::uint64_t{1} << shift;
  first &= ~(width - 1);
  std::vector<std::uint64_t> slots((end - first + width - 1) >> shift);
  for (const auto &bank : banks) {
    const auto start = (bank.first - first + width - 1) >> shift;
    for (auto j = start;
         j < slots.size() && std::min(first + ((j + 1) * width), end) <= bank.first + bank.count;
         ++j) {
      slots[j] = bank.slot * space_size + bank.first;
    }
  }
  const bool complete = std::ranges::find(slots, 0) == slots.end();
  const bool tagged = !complete && std::ranges::all_of(banks, [](const WordBank &bank) {
    return bank.slot <= WordPages::length_mask && bank.count <= WordPages::length_mask;
  });
  if (tagged) { tag_word_banks(banks, end - first, shift, slots); }
  if (std::ranges::none_of(slots, [](auto entry) { return entry != 0; })) { return {}; }
  auto *data =
      llvm::ConstantDataArray::get(module_.getContext(), llvm::ArrayRef<std::uint64_t>(slots));
  auto *table = new llvm::GlobalVariable(
      module_, data->getType(), true, llvm::GlobalValue::PrivateLinkage, data, "word.pages");
  table->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
  return {.first = static_cast<std::uint32_t>(first),
          .count = end - first,
          .shift = shift,
          .complete = complete,
          .tagged = tagged,
          .table = table};
}

std::pair<llvm::Value *, llvm::Value *>
Lowering::tagged_pointer(const WordPages &map, llvm::Value *guest, bool pair) {
  auto *index = builder_.CreateAnd(builder_.CreateLShr(guest, map.shift),
                                   builder_.getInt32(WordPages::tag_count - 1));
  auto *where =
      builder_.CreateGEP(map.table->getValueType(), map.table, {builder_.getInt64(0), index});
  auto *entry = builder_.CreateLoad(builder_.getInt64Ty(), where);
  auto *start = builder_.CreateTrunc(entry, builder_.getInt32Ty());
  auto *delta = builder_.CreateZExt(builder_.CreateSub(guest, start), builder_.getInt64Ty());
  // Extend before adding the second lane so an address one word
  // before a region cannot wrap the test to zero.
  auto *last = pair ? builder_.CreateAdd(delta, builder_.getInt64(1)) : delta;
  auto *length =
      builder_.CreateAnd(builder_.CreateLShr(entry, 32), builder_.getInt64(WordPages::length_mask));
  auto *base = pointer(builder_.CreateLShr(entry, WordPages::slot_shift));
  return {builder_.CreateGEP(builder_.getInt32Ty(), base, delta),
          builder_.CreateICmpULT(last, length)};
}

llvm::Value *Lowering::normal_binding(const Instruction &op,
                                      const MemoryMove &move,
                                      llvm::Value *guest,
                                      llvm::BasicBlock *slow) {
  const auto &map = page_map(move);
  const auto guard = [&](llvm::Value *condition) {
    auto *next = llvm::BasicBlock::Create(module_.getContext(), "word.backing", function_);
    builder_.CreateCondBr(
        condition,
        next,
        slow,
        llvm::MDBuilder(module_.getContext()).createBranchWeights(common_weight, 1));
    builder_.SetInsertPoint(next);
  };
  const auto &plan = memory_plan_.at({op.address, move.space});
  if (plan.stable_binding != nullptr) {
    guard(plan.stable_binding);
    return plan.pointers[0];
  }
  if (map.tagged) {
    const auto [host, valid] =
        tagged_pointer(map, guest, simd_memory_pair(move, context_) || move.force_long);
    guard(valid);
    return host;
  }
  auto *offset = builder_.CreateSub(guest, builder_.getInt32(map.first));
  auto *index = builder_.CreateZExt(offset, builder_.getInt64Ty());
  const bool pair = simd_memory_pair(move, context_) || move.force_long;
  auto *matches = builder_.CreateICmpULT(index, builder_.getInt64(map.count - (pair ? 1 : 0)));
  if (pair) {
    auto *mask = builder_.getInt64((std::uint64_t{1} << map.shift) - 1);
    matches =
        builder_.CreateAnd(matches, builder_.CreateICmpNE(builder_.CreateAnd(index, mask), mask));
  }
  guard(matches);
  auto *page = builder_.CreateLShr(index, map.shift);
  auto *address =
      builder_.CreateGEP(map.table->getValueType(), map.table, {builder_.getInt64(0), page});
  auto *entry = builder_.CreateLoad(builder_.getInt64Ty(), address);
  if (!map.complete) { guard(builder_.CreateIsNotNull(entry)); }
  auto *base = pointer(builder_.CreateLShr(entry, 32));
  auto *origin = builder_.CreateTrunc(entry, builder_.getInt32Ty());
  auto *displacement = builder_.CreateSub(guest, origin);
  return builder_.CreateGEP(
      builder_.getInt32Ty(), base, builder_.CreateZExt(displacement, builder_.getInt64Ty()));
}

void Lowering::resolve_memory(const Values &values,
                              const Instruction &op,
                              const MemoryMove &move,
                              MemoryWord &word,
                              llvm::Value *callback) {
  if (llvm::isa<llvm::Constant>(word.address) || move.reg == px_register || !mixed_banks()) {
    walk_regions(move, word, callback, [&](NativeExit error) {
      memory_failure(values, op, move, word.address, error);
    });
    return;
  }
  auto *lookup = memory_lookup(move, word.view != nullptr, callback != nullptr);
  auto *result = builder_.CreateCall(
      lookup,
      {function_->getArg(unit_pointers),
       word.address,
       word.view != nullptr ? word.view : builder_.getInt8(0),
       callback != nullptr ? callback : llvm::ConstantPointerNull::get(builder_.getPtrTy())});
  word.host = builder_.CreateExtractValue(result, 0);
  if (word.view == nullptr) { word.view = builder_.CreateExtractValue(result, 1); }
  auto *reason = builder_.CreateExtractValue(result, 2);
  auto *valid = llvm::BasicBlock::Create(module_.getContext(), "memory.bound", function_);
  auto *failed = llvm::BasicBlock::Create(module_.getContext(), "cold.memory.failure", function_);
  builder_.CreateCondBr(
      builder_.CreateIsNull(reason),
      valid,
      failed,
      llvm::MDBuilder(module_.getContext()).createBranchWeights(common_weight, 1));
  builder_.SetInsertPoint(failed);
  memory_failure(
      values, op, builder_.CreateZExt(reason, builder_.getInt64Ty()), move, word.address);
  builder_.SetInsertPoint(valid);
}

void Lowering::walk_regions(const MemoryMove &move,
                            MemoryWord &word,
                            llvm::Value *callback,
                            llvm::function_ref<void(NativeExit)> on_failure) {
  auto *owner = builder_.GetInsertBlock()->getParent();
  auto *address = word.address;
  auto *done = llvm::BasicBlock::Create(module_.getContext(), "memory.address", owner);
  llvm::IRBuilder<> join(done);
  auto *hosts = join.CreatePHI(builder_.getPtrTy(), 2);
  auto *views = join.CreatePHI(builder_.getInt8Ty(), 2);
  auto *packed = packed_view_at(move, address);
  if (word.view != nullptr) {
    packed = builder_.CreateAnd(packed,
                                builder_.CreateICmpEQ(word.view, view_tag(MemoryView::packed_48)));
  }
  // All regions of this operand share its address, direction and pre-issue
  // state. Check permissions per region before joining equivalent paths.
  std::map<NativeExit, llvm::BasicBlock *> failures;
  std::map<MemoryView, llvm::BasicBlock *> callbacks;
  const auto block_for = [this, owner](auto &blocks, auto key, const char *name) {
    auto *&block = blocks[key];
    if (block == nullptr) { block = llvm::BasicBlock::Create(module_.getContext(), name, owner); }
    return block;
  };
  const auto failure = [&](NativeExit reason) {
    return block_for(failures, reason, "cold.memory.fault");
  };
  const auto check_view = [&](MemoryView view) {
    if (word.view == nullptr) { return; }
    auto *matched = llvm::BasicBlock::Create(module_.getContext(), "memory.view", owner);
    builder_.CreateCondBr(builder_.CreateICmpEQ(word.view, view_tag(view)),
                          matched,
                          failure(NativeExit::access_fault));
    builder_.SetInsertPoint(matched);
  };
  const auto &regions = variant_.layout.regions;
  for (std::size_t i = 0; i < regions.size(); ++i) {
    const auto &layout = regions[i];
    const bool packed_layout = layout.view == MemoryView::packed_48;
    if (layout.space != move.space || is_instruction_view(layout.view) || layout.count == 0 ||
        (packed_layout && !selects_packed_view(move))) {
      continue;
    }
    auto *next = llvm::BasicBlock::Create(module_.getContext(), "memory.next", owner);
    auto *index = builder_.CreateSub(address, builder_.getInt32(layout.first));
    auto *inside = layout.count == (std::uint64_t{1} << 32)
                       ? static_cast<llvm::Value *>(builder_.getTrue())
                       : builder_.CreateICmpULT(
                             index, builder_.getInt32(static_cast<std::uint32_t>(layout.count)));
    if (packed_layout || packed != builder_.getFalse()) {
      inside = builder_.CreateAnd(inside, packed_layout ? packed : builder_.CreateNot(packed));
    }
    if (const auto reason = memory_region_failure(move, callback, i)) {
      builder_.CreateCondBr(inside, failure(*reason), next);
    } else if (native_backing(layout, move.write)) {
      auto *hit = llvm::BasicBlock::Create(module_.getContext(), "memory.region", owner);
      builder_.CreateCondBr(inside, hit, next);
      builder_.SetInsertPoint(hit);
      check_view(layout.view);
      auto *offset = builder_.CreateMul(builder_.CreateZExt(index, builder_.getInt64Ty()),
                                        builder_.getInt64(layout.byte_stride));
      auto *host = builder_.CreateGEP(builder_.getInt8Ty(), memory_binding(i, move.write), offset);
      hosts->addIncoming(host, builder_.GetInsertBlock());
      views->addIncoming(view_tag(layout.view), builder_.GetInsertBlock());
      builder_.CreateBr(done);
    } else {
      builder_.CreateCondBr(inside, block_for(callbacks, layout.view, "memory.callback"), next);
    }
    builder_.SetInsertPoint(next);
  }
  builder_.CreateBr(failure(NativeExit::unsupported_memory));
  for (const auto &[view, block] : callbacks) {
    builder_.SetInsertPoint(block);
    check_view(view);
    hosts->addIncoming(llvm::ConstantPointerNull::get(builder_.getPtrTy()),
                       builder_.GetInsertBlock());
    views->addIncoming(view_tag(view), builder_.GetInsertBlock());
    builder_.CreateCondBr(
        builder_.CreateIsNotNull(callback), done, failure(NativeExit::unsupported_memory));
  }
  for (const auto &[reason, block] : failures) {
    builder_.SetInsertPoint(block);
    on_failure(reason);
  }
  builder_.SetInsertPoint(done);
  word.host = resolved_phi(hosts);
  auto *view = resolved_phi(views);
  if (word.view == nullptr) { word.view = view; }
}

bool Lowering::normal_packet(const Instruction &op) {
  if (!mixed_banks()) { return false; }
  return std::ranges::all_of(memory_moves(op), [this](const MemoryMove &move) {
    if ((!data_register(move.reg) && !dag_register(move.reg)) ||
        move.addressing == MemoryAddressing::absolute) {
      return false;
    }
    const auto &map = page_map(move);
    return map.table != nullptr &&
           (map.shift != 0 || !(move.force_long || simd_memory_pair(move, context_)));
  });
}

void Lowering::data_transfer(Values &values,
                             const Instruction &op,
                             bool partial,
                             llvm::Value *stall,
                             HardwareTurnPlan plan) {
  const bool program = !plan.cache_admitted && program_data_access(op);
  if (program) {
    instruction_guard(values,
                      op,
                      builder_.CreateIsNull(load(8, cache_follower_slot)),
                      partial,
                      NativeExit::invalid_cache_follower);
  }
  const auto issue = [&](Values &state, const PacketBindings &bindings) {
    if (op.type == parallel_memory_type) {
      parallel_memory_instruction(state, op, partial, plan, bindings);
    } else {
      memory_instruction(state, op, partial, stall, plan.program_read, bindings[0]);
      state[hazard_value] = builder_.getIntN(hazard_bits, condition_hazard(op));
    }
  };
  // Validate both buses, including any potential implicit lanes, before
  // allowing the first access. A miss, even for a masked lane, takes the
  // same checked path as an ordinary mixed packet, with no effects yet.
  if (plan.bound[0] != nullptr) {
    issue(values, plan.bound);
  } else if (partial && normal_packet(op)) {
    auto *fallback =
        llvm::BasicBlock::Create(module_.getContext(), "cold.memory.resolve", function_);
    auto *joined = llvm::BasicBlock::Create(module_.getContext(), "memory.join", function_);
    PacketBindings bindings{};
    std::size_t binding{};
    for (const auto &move : memory_moves(op)) {
      bindings[binding++] = normal_binding(op, move, transfer_address(values, move), fallback);
    }
    auto fast = values;
    issue(fast, bindings);
    auto *hit = builder_.GetInsertBlock();
    builder_.CreateBr(joined);
    builder_.SetInsertPoint(fallback);
    issue(values, {});
    auto *miss = builder_.GetInsertBlock();
    builder_.CreateBr(joined);
    builder_.SetInsertPoint(joined);
    for (std::size_t i = 0; i < values.size(); ++i) {
      if (fast[i] == values[i]) { continue; }
      auto *phi = builder_.CreatePHI(fast[i]->getType(), 2);
      phi->addIncoming(fast[i], hit);
      phi->addIncoming(values[i], miss);
      values[i] = phi;
    }
  } else {
    issue(values, {});
  }
  if (program) { observe_program_cache_access(); }
  if (uncached_pipeline_store(op)) {
    values[extra_cycles_value] =
        builder_.CreateAdd(values[extra_cycles_value], builder_.getInt64(1));
  }
}

void Lowering::guard_control_memory_source(const Values &values,
                                           const Instruction &op,
                                           const MemoryOperands &operands,
                                           bool partial) {
  const bool lirptl_load = loads_lirptl_from_memory(op);
  if (!lirptl_load && !loads_mode2_from_memory(op)) { return; }
  // The loaded bits can make the control write refuse the packet.
  // Only backing SRAM can supply them without a prior owner effect.
  const auto &source = operands.words[0];
  auto *internal = builder_.CreateAnd(
      builder_.CreateICmpUGE(source.address, builder_.getInt32(internal_dm_first)),
      builder_.CreateICmpULT(source.address, builder_.getInt32(internal_dm_end)));
  auto *backed = builder_.CreateAnd(internal, builder_.CreateIsNotNull(source.host));
  // The suppressed lane has no resolved address binding.
  auto *allowed = builder_.CreateSelect(operands.first_enabled, backed, builder_.getTrue());
  const auto fault =
      lirptl_load ? NativeExit::unsupported_lirptl_write : NativeExit::unsupported_mode2_write;
  instruction_guard(values, op, allowed, partial, fault);
}

void Lowering::memory_instruction(Values &values,
                                  const Instruction &op,
                                  bool partial,
                                  llvm::Value *stall,
                                  const MemoryRead *program_read,
                                  llvm::Value *direct) {
  const auto move = memory_move(op);
  auto *selected = conditional_memory(op) ? compute_condition(values, op) : nullptr;
  auto operands =
      memory_operands(values, op, move, partial, {.selected = selected, .direct = direct});
  if (!move.write && move.reg == pcstk_register && move.addressing != MemoryAddressing::absolute) {
    auto *wide = wide_memory_view(move, operands.words[0].view);
    if (wide != builder_.getFalse()) {
      auto *writes_pointer = builder_.CreateAnd(wide, operands.selected[0]);
      guard_pc_stack_pointer_write(values, op, writes_pointer, partial);
    }
  }
  if (!move.write && move.reg == curlcntr_register &&
      move.addressing != MemoryAddressing::absolute) {
    auto *wide = wide_memory_view(move, operands.words[0].view);
    if (wide != builder_.getFalse()) {
      auto *writes_address = builder_.CreateAnd(wide, operands.selected[0]);
      guard_loop_address_write(values, op, writes_address, partial);
    }
  }
  const bool mode2_load = loads_mode2_from_memory(op);
  const bool lirptl_load = loads_lirptl_from_memory(op);
  guard_control_memory_source(values, op, operands, partial);
  auto *uses_owner = uses_callback(operands);
  guard_owner_io(values, op, uses_owner, partial);
  route_stores(values, op, move, operands, uses_owner, partial);
  const auto read =
      program_read == nullptr ? memory_transfer(values, op, move, operands) : *program_read;
  const bool mode_load = loads_mode_from_memory(op);
  const bool flag_load = loads_flags_from_memory(op);
  const bool interrupt_load = loads_interrupt_control_from_memory(op);
  const bool timed_load = mode_load || mode2_load || flag_load || interrupt_load || lirptl_load;
  if (timed_load) {
    auto *raw = primary_memory_raw(move, operands, read);
    auto *word = builder_.CreateTrunc(
        builder_.CreateLShr(raw, builder_.getInt64(raw_extension_bits)), builder_.getInt32Ty());
    switch (move.reg) {
      case mode1_ureg:
        write_mode(
            values,
            op,
            stall,
            partial,
            {.word = word, .selected = selected != nullptr ? operands.selected[0] : nullptr});
        break;
      case mode2_ureg:
        write_mode2(values,
                    op,
                    partial,
                    builder_.CreateSelect(operands.first_enabled, word, load(32, mode2_slot)));
        break;
      case flags_ureg: write_flag_value(values, op, word, partial, stall); break;
      case lirptl_ureg: write_lirptl(values, op, stall, partial, word); break;
      default:
        write_interrupt_control(
            values,
            op,
            stall,
            {.word = word, .selected = operands.selected[0], .address = operands.words[0].address});
        break;
    }
  }
  if (op.compute.kind != ComputeKind::none) {
    const auto before = values;
    compute_instruction(values, before, op.compute, selected);
  }
  if (!timed_load) {
    if (frame_restore(op)) {
      values[index_value + stack_pointer_index] = values[index_value + frame_pointer_index];
    }
    memory_writeback(values, move, operands, read);
  }
  if (move.force_long) { observe_memory_alignment(values, operands); }
  if (move.addressing == MemoryAddressing::postmodified) {
    auto *implicit = builder_.CreateAnd(operands.selected[1], builder_.getInt1(!interrupt_load));
    postmodify_memory(values, move, builder_.CreateOr(operands.first_enabled, implicit));
  }
}

void Lowering::parallel_memory_instruction(Values &values,
                                           const Instruction &op,
                                           bool partial,
                                           HardwareTurnPlan plan,
                                           const PacketBindings &direct) {
  const auto [data, program] = memory_moves(op).transfers;
  auto data_operands = memory_operands(values, op, data, partial, {.direct = direct[0]});
  auto program_operands = memory_operands(values, op, program, partial, {.direct = direct[1]});
  auto *uses_owner =
      builder_.CreateOr(uses_callback(data_operands), uses_callback(program_operands));
  guard_owner_io(values, op, uses_owner, partial);
  route_stores(values, op, data, data_operands, uses_owner, partial);
  route_stores(values, op, program, program_operands, uses_owner, partial);
  // A contended memory block completes the DM access before the PM access.
  const auto data_read = memory_transfer(values, op, data, data_operands);
  const auto program_read = plan.program_read == nullptr
                                ? memory_transfer(values, op, program, program_operands)
                                : *plan.program_read;
  if (op.compute.kind != ComputeKind::none) {
    const auto before = values;
    compute_instruction(values, before, op.compute, compute_condition(before, op));
  }
  // Register priority is DAG1, DAG2, then the compute units.
  memory_writeback(values, program, program_operands, program_read);
  memory_writeback(values, data, data_operands, data_read);
  postmodify_memory(values, data, builder_.getTrue(), plan.linear_dag);
  postmodify_memory(values, program, builder_.getTrue(), plan.linear_dag);
  values[hazard_value] = builder_.getIntN(hazard_bits, condition_hazard(op));
}

void Lowering::postmodify_memory(Values &values,
                                 const MemoryMove &move,
                                 llvm::Value *selected,
                                 bool linear) {
  auto *delta = move.modifier ? values[modifier_value + *move.modifier]
                              : builder_.getInt32(move.address_operand);
  dag_modify(values,
             {.source = move.index, .destination = move.index},
             delta,
             !linear && (context_ & circular_mode) != 0,
             selected);
}

llvm::Value *
Lowering::effective_address(const MemoryMove &move, llvm::Value *index, llvm::Value *delta) {
  if (move.addressing == MemoryAddressing::absolute) {
    return builder_.getInt32(move.address_operand);
  }
  if (move.addressing == MemoryAddressing::indexed_offset) {
    return builder_.CreateAdd(index, delta);
  }
  if ((context_ & reverse_mode(move.index)) != 0) {
    return builder_.CreateUnaryIntrinsic(llvm::Intrinsic::bitreverse, index);
  }
  return index;
}

void Lowering::select_memory_callback(const MemoryMove &move, MemoryOperands &operands) {
  if (!runtime_io_) { return; }
  const bool journal = move.write && variant_.layout.journal_mixed_stores;
  if (!journal && std::ranges::none_of(variant_.layout.regions, [&](const auto &layout) {
        return callback_region(layout) && !native_backing(layout, move.write) &&
               layout.space == move.space && (move.write ? layout.writable : layout.readable);
      })) {
    return;
  }
  if (auto *linked = linked_io_[move.write ? 1U : 0U]) {
    operands.callback = linked;
    operands.callback_owner = io_owner_slot;
  } else {
    operands.callback = pointer(move.write ? io_write_slot : io_read_slot);
  }
}

llvm::Value *Lowering::transfer_address(const Values &values, const MemoryMove &move) {
  auto *delta = move.modifier ? values[modifier_value + *move.modifier]
                              : builder_.getInt32(move.address_operand);
  return effective_address(move, values[index_value + move.index], delta);
}

MemoryOperands Lowering::memory_operands(const Values &values,
                                         const Instruction &op,
                                         const MemoryMove &move,
                                         bool partial,
                                         MemoryIssue issue) {
  const auto [selected, direct] = issue;
  auto *address = transfer_address(values, move);
  MemoryOperands operands;
  operands.words[0].address = address;
  operands.broadcast = (context_ & broadcast_mode(move)) != 0;
  operands.paired = builder_.getFalse();
  operands.forced_pair = builder_.getFalse();
  operands.short_px = builder_.getFalse();
  operands.selected.fill(builder_.getTrue());
  if (selected != nullptr) {
    operands.selected[0] = builder_.CreateExtractElement(selected, builder_.getInt32(0));
    operands.selected[1] = operands.broadcast && (context_ & simd_mode) == 0
                               ? operands.selected[0]
                               : builder_.CreateExtractElement(selected, builder_.getInt32(1));
  }
  if (dag_memory_read(move) || (move.reg == px_register && move.write)) {
    operands.selected[0] = builder_.CreateOr(operands.selected[0], operands.selected[1]);
  }
  operands.first_enabled = operands.broadcast
                               ? builder_.CreateOr(operands.selected[0], operands.selected[1])
                               : operands.selected[0];
  const bool simd_pair = simd_memory_pair(move, context_);
  if (!partial || direct != nullptr ||
      (move.addressing == MemoryAddressing::absolute &&
       memory_plan_.at({op.address, move.space}).stable_binding == builder_.getTrue())) {
    planned_memory_operands(op, move, simd_pair, operands, direct);
    return operands;
  }
  select_memory_callback(move, operands);
  if (operands.first_enabled == builder_.getTrue()) {
    resolve_memory(values, op, move, operands.words[0], operands.callback);
  } else {
    resolve_masked_explicit(values, op, move, simd_pair, operands);
  }
  memory_pair(move, simd_pair, operands);
  const std::array enabled{operands.first_enabled, operands.paired, operands.short_px};
  for (unsigned cell = 1; cell < enabled.size(); ++cell) {
    auto &word = operands.words[cell];
    word.host = optional_memory(
        enabled[cell],
        [&] {
          resolve_memory(values, op, move, word, operands.callback);
          return word.host;
        },
        llvm::PoisonValue::get(builder_.getPtrTy()));
  }
  if (move.write && code_alias_buses_[static_cast<std::size_t>(move.space)]) {
    for (unsigned cell = 0; cell < enabled.size(); ++cell) {
      operands.words[cell].code_event = optional_memory(
          enabled[cell],
          [&] { return check_code_store(values, op, move, operands, cell); },
          builder_.getInt8(0));
    }
  }
  return operands;
}

void Lowering::planned_memory_operands(const Instruction &op,
                                       const MemoryMove &move,
                                       bool simd_pair,
                                       MemoryOperands &operands,
                                       llvm::Value *direct) {
  const auto pointer_at = [&](llvm::Value *address, unsigned offset) {
    const auto &plan = memory_plan_.at({op.address, move.space});
    // A stable pair can straddle two independently backed regions.
    if (direct == nullptr || plan.stable_binding != nullptr) {
      return planned_pointer(plan, address, offset);
    }
    return offset == 0
               ? direct
               : builder_.CreateGEP(builder_.getInt32Ty(), direct, builder_.getInt64(offset));
  };
  auto &first = operands.words[0];
  first.host = pointer_at(first.address, 0);
  first.view = view_tag(MemoryView::normal_word);
  if (move.write && move.force_long) {
    operands.first_enabled = builder_.CreateOr(operands.first_enabled, operands.selected[1]);
  }
  memory_pair(move, simd_pair, operands);
  if (operands.paired != builder_.getFalse()) {
    auto &second = operands.words[1];
    second.host = pointer_at(second.address, 1);
  }
}

llvm::Value *Lowering::check_code_store(const Values &values,
                                        const Instruction &op,
                                        const MemoryMove &move,
                                        const MemoryOperands &operands,
                                        unsigned lane) {
  const auto &word = operands.words[lane];
  auto *type = llvm::FunctionType::get(builder_.getInt32Ty(),
                                       {builder_.getPtrTy(),
                                        builder_.getInt64Ty(),
                                        builder_.getInt8Ty(),
                                        builder_.getInt8Ty(),
                                        builder_.getInt32Ty()},
                                       false);
  auto *result = builder_.CreateCall(type,
                                     pointer(code_check_slot),
                                     {pointer(code_owner_slot),
                                      store_word(values, op, move, operands, lane),
                                      builder_.getInt8(static_cast<std::uint8_t>(move.space)),
                                      word.view,
                                      word.address});
  result->setDoesNotThrow();
  result->addParamAttr(2, llvm::Attribute::ZExt);
  result->addParamAttr(3, llvm::Attribute::ZExt);
  if (code_transitions_) { return builder_.CreateTrunc(result, builder_.getInt8Ty()); }
  auto *accepted = llvm::BasicBlock::Create(module_.getContext(), "code.unchanged", function_);
  auto *refused = llvm::BasicBlock::Create(module_.getContext(), "cold.code.changed", function_);
  builder_.CreateCondBr(builder_.CreateICmpEQ(result, builder_.getInt32(0)), accepted, refused);
  builder_.SetInsertPoint(refused);
  memory_failure(values, op, move, word.address, NativeExit::code_alias);
  builder_.SetInsertPoint(accepted);
  return builder_.getInt8(0);
}

llvm::Value *Lowering::packed_view_at(const MemoryMove &move, llvm::Value *address) {
  llvm::Value *packed = builder_.getFalse();
  if (!selects_packed_view(move)) { return packed; }
  for (const auto &layout : variant_.layout.regions) {
    if (layout.space != move.space || layout.view != MemoryView::packed_48 || layout.count == 0) {
      continue;
    }
    if (layout.count == (std::uint64_t{1} << 32)) { return builder_.getTrue(); }
    auto *index = builder_.CreateSub(address, builder_.getInt32(layout.first));
    auto *inside =
        builder_.CreateICmpULT(index, builder_.getInt32(static_cast<std::uint32_t>(layout.count)));
    packed = builder_.CreateOr(packed, inside);
  }
  return packed;
}

llvm::Value *Lowering::memory_view(const MemoryMove &move, llvm::Value *address) {
  llvm::Value *view = view_tag(MemoryView::instruction);
  for (const auto &layout : variant_.layout.regions) {
    if (layout.space != move.space || is_instruction_view(layout.view) ||
        layout.view == MemoryView::packed_48 || layout.count == 0) {
      continue;
    }
    if (layout.count == (std::uint64_t{1} << 32)) {
      view = view_tag(layout.view);
      break;
    }
    auto *index = builder_.CreateSub(address, builder_.getInt32(layout.first));
    auto *inside =
        builder_.CreateICmpULT(index, builder_.getInt32(static_cast<std::uint32_t>(layout.count)));
    view = builder_.CreateSelect(inside, view_tag(layout.view), view);
  }
  return builder_.CreateSelect(
      packed_view_at(move, address), view_tag(MemoryView::packed_48), view);
}

llvm::Value *Lowering::wide_memory_view(const MemoryMove &move, llvm::Value *view) {
  auto *wide = builder_.CreateICmpEQ(view, view_tag(MemoryView::long_word));
  if (move.force_long) {
    wide = builder_.CreateOr(wide, builder_.CreateICmpEQ(view, view_tag(MemoryView::normal_word)));
  }
  return wide;
}

void Lowering::resolve_masked_explicit(const Values &values,
                                       const Instruction &op,
                                       const MemoryMove &move,
                                       bool simd_pair,
                                       MemoryOperands &operands) {
  auto &first = operands.words[0];
  first.view = memory_view(move, first.address);
  if (simd_pair) {
    auto *missing = builder_.CreateICmpEQ(first.view, view_tag(MemoryView::instruction));
    auto *normal = memory_view(move, builder_.CreateAdd(first.address, builder_.getInt32(1)));
    auto *short_word = memory_view(move, builder_.CreateAdd(first.address, builder_.getInt32(2)));
    auto *normal_match = builder_.CreateICmpEQ(normal, view_tag(MemoryView::normal_word));
    auto *short_match = builder_.CreateICmpEQ(short_word, view_tag(MemoryView::short_word));
    auto *only_implicit =
        builder_.CreateAnd(builder_.CreateNot(operands.first_enabled), operands.selected[1]);
    auto *ambiguous = builder_.CreateAnd(builder_.CreateAnd(missing, only_implicit),
                                         builder_.CreateAnd(normal_match, short_match));
    auto *known = llvm::BasicBlock::Create(module_.getContext(), "memory.view.known", function_);
    auto *unknown =
        llvm::BasicBlock::Create(module_.getContext(), "cold.memory.view.ambiguous", function_);
    builder_.CreateCondBr(ambiguous, unknown, known);
    builder_.SetInsertPoint(unknown);
    memory_failure(values, op, move, first.address, NativeExit::unsupported_memory);
    builder_.SetInsertPoint(known);
    auto *inferred = builder_.CreateSelect(
        short_match, view_tag(MemoryView::short_word), view_tag(MemoryView::normal_word));
    first.view = builder_.CreateSelect(missing, inferred, first.view);
  }
  if (move.write) {
    operands.first_enabled = builder_.CreateOr(
        operands.first_enabled,
        builder_.CreateAnd(wide_memory_view(move, first.view), operands.selected[1]));
  }
  first.host = optional_memory(
      operands.first_enabled,
      [&] {
        resolve_memory(values, op, move, first, operands.callback);
        return first.host;
      },
      llvm::PoisonValue::get(builder_.getPtrTy()));
}

void Lowering::memory_pair(const MemoryMove &move, bool simd_pair, MemoryOperands &operands) {
  if (!simd_pair && !move.force_long && move.reg != px_register) { return; }
  const auto &first = operands.words[0];
  auto *short_word = builder_.CreateICmpEQ(first.view, view_tag(MemoryView::short_word));
  auto *normal_word = builder_.CreateICmpEQ(first.view, view_tag(MemoryView::normal_word));
  if (move.force_long && normal_word != builder_.getFalse()) {
    operands.forced_pair = normal_word;
    operands.paired = builder_.CreateAnd(operands.forced_pair, operands.first_enabled);
  }
  if (move.reg == px_register && short_word != builder_.getFalse()) {
    operands.short_px = builder_.CreateAnd(short_word, operands.first_enabled);
    operands.paired = builder_.CreateOr(operands.paired, operands.short_px);
    if (operands.short_px != builder_.getFalse()) {
      operands.words[2].address = builder_.CreateAdd(first.address, builder_.getInt32(2));
      operands.words[2].view = first.view;
    }
  }
  if (simd_pair) {
    auto *lanes = builder_.CreateAnd(builder_.CreateOr(short_word, normal_word),
                                     builder_.CreateNot(operands.forced_pair));
    operands.paired =
        builder_.CreateOr(operands.paired, builder_.CreateAnd(lanes, operands.selected[1]));
  }
  if (operands.paired == builder_.getFalse()) { return; }
  auto *offset =
      move.reg == px_register
          ? builder_.getInt32(1)
          : builder_.CreateSelect(short_word, builder_.getInt32(2), builder_.getInt32(1));
  auto &second = operands.words[1];
  second.address = builder_.CreateAdd(first.address, offset);
  second.view = first.view;
}

void Lowering::observe_memory_alignment(Values &values, const MemoryOperands &operands) {
  if (operands.forced_pair == builder_.getFalse()) { return; }
  constexpr std::uint32_t sticky_bit = 1U << 20;
  constexpr std::uint32_t interrupt_bit = 1U << 2;
  auto *address = operands.words[0].address;
  auto *odd = builder_.CreateTrunc(address, builder_.getInt1Ty());
  if (odd == builder_.getFalse()) { return; }
  auto *mask =
      builder_.CreateAnd(load(32, mode2_slot), builder_.getInt32(monitor_long_word_alignment));
  auto *monitor = builder_.CreateICmpNE(mask, builder_.getInt32(0));
  latch_memory_event(values,
                     builder_.CreateAnd(operands.paired,
                                        builder_.CreateAnd(operands.forced_pair,
                                                           builder_.CreateAnd(odd, monitor))),
                     sticky_bit,
                     interrupt_bit);
}

llvm::Value *
Lowering::direct_word(const MemoryMove &move, const MemoryWord &word, llvm::Value *payload) {
  // Checked regions can share backing with protected Direct views.
  const bool observable =
      !variant_.layout.ordinary_regions ||
      std::ranges::any_of(variant_.layout.regions,
                          [&](const RegionLayout &layout) { return host_protected(layout); });
  const auto mark = [&](llvm::Instruction &access) {
    const auto bus = static_cast<std::size_t>(move.space);
    if (!mark_outer_memory_ || memory_alias_scopes_[bus] == nullptr) { return; }
    access.setMetadata(llvm::LLVMContext::MD_alias_scope, memory_alias_scopes_[bus]);
    access.setMetadata(llvm::LLVMContext::MD_noalias, memory_alias_scopes_[bus ^ 1]);
  };
  const auto transfer = [&](MemoryView view) -> llvm::Value * {
    constexpr unsigned bits_per_byte = 8;
    const auto bits = memory_bytes(view) * bits_per_byte;
    auto *type = llvm::IntegerType::get(module_.getContext(), bits);
    if (move.write) {
      auto *value = builder_.CreateTruncOrBitCast(payload, type);
      mark(*builder_.CreateAlignedStore(value, word.host, llvm::Align(1), observable));
      return nullptr;
    }
    auto *read = builder_.CreateAlignedLoad(type, word.host, llvm::Align(1), observable);
    mark(*read);
    return builder_.CreateZExtOrBitCast(read, builder_.getInt64Ty());
  };
  if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(word.view)) {
    return transfer(static_cast<MemoryView>(constant->getZExtValue()));
  }
  auto *unknown = llvm::BasicBlock::Create(module_.getContext(), "memory.bad.view", function_);
  llvm::IRBuilder<>(unknown).CreateUnreachable();
  auto *done = llvm::BasicBlock::Create(module_.getContext(), "memory.word", function_);
  auto *choose = builder_.CreateSwitch(word.view, unknown);
  constexpr std::array views{MemoryView::normal_word,
                             MemoryView::short_word,
                             MemoryView::long_word,
                             MemoryView::extended,
                             MemoryView::packed_48};
  auto *result =
      move.write ? nullptr : llvm::IRBuilder<>(done).CreatePHI(builder_.getInt64Ty(), views.size());
  for (const auto view : views) {
    if (std::ranges::none_of(variant_.layout.regions, [&](const auto &layout) {
          return layout.space == move.space && layout.view == view &&
                 native_backing(layout, move.write);
        })) {
      continue;
    }
    auto *access = llvm::BasicBlock::Create(module_.getContext(), "memory.width", function_);
    choose->addCase(view_tag(view), access);
    builder_.SetInsertPoint(access);
    auto *value = transfer(view);
    if (result != nullptr) { result->addIncoming(value, access); }
    builder_.CreateBr(done);
  }
  builder_.SetInsertPoint(done);
  if (result != nullptr && result->getNumIncomingValues() == 0) {
    result->eraseFromParent();
    return llvm::PoisonValue::get(builder_.getInt64Ty());
  }
  return result;
}

llvm::Value *Lowering::memory_word(const Values &values,
                                   const Instruction &op,
                                   const MemoryMove &move,
                                   const MemoryOperands &operands,
                                   unsigned lane) {
  const auto &word = operands.words[lane];
  auto *payload = move.write ? store_word(values, op, move, operands, lane) : nullptr;
  const auto direct_access = [&] {
    auto *result = direct_word(move, word, payload);
    if (code_transitions_ && word.code_event != nullptr) {
      auto *events = builder_.CreateOr(load(8, owner_events_slot), word.code_event);
      store(events, owner_events_slot);
    }
    return result;
  };
  if (operands.callback == nullptr) { return direct_access(); }
  auto *direct = llvm::BasicBlock::Create(module_.getContext(), "memory.native", function_);
  auto *callback = llvm::BasicBlock::Create(module_.getContext(), "cold.memory.io", function_);
  auto *failed = llvm::BasicBlock::Create(module_.getContext(), "cold.io.fault", function_);
  auto *accepted = llvm::BasicBlock::Create(module_.getContext(), "io.complete", function_);
  auto *done = llvm::BasicBlock::Create(module_.getContext(), "memory.complete", function_);
  builder_.CreateCondBr(builder_.CreateIsNotNull(word.host), direct, callback);
  builder_.SetInsertPoint(direct);
  auto *native_word = direct_access();
  auto *native_done = builder_.GetInsertBlock();
  builder_.CreateBr(done);
  builder_.SetInsertPoint(callback);
  const auto control_pointer = [&](unsigned slot) {
    return builder_.CreateGEP(
        builder_.getInt64Ty(), function_->getArg(unit_controls), builder_.getInt64(slot));
  };
  auto *buffer = control_pointer(io_word);
  auto *instruction_pc = control_pointer(io_instruction_pc);
  builder_.CreateStore(move.write ? payload : builder_.getInt64(0), buffer);
  builder_.CreateStore(builder_.getInt64(std::uint64_t{op.address} + 1), instruction_pc);
  builder_.CreateStore(builder_.CreateAdd(load(64, progress_cycle_slot), elapsed_cycles(values)),
                       control_pointer(io_instruction_clock));
  auto *result = builder_.CreateCall(io_callback_type(builder_),
                                     operands.callback,
                                     {pointer(operands.callback_owner),
                                      builder_.getInt8(static_cast<std::uint8_t>(move.space)),
                                      word.view,
                                      word.address,
                                      buffer});
  result->setDoesNotThrow();
  result->addParamAttr(1, llvm::Attribute::ZExt);
  result->addParamAttr(2, llvm::Attribute::ZExt);
  builder_.CreateStore(builder_.getInt64(0), instruction_pc);
  builder_.CreateCondBr(builder_.CreateICmpNE(result, builder_.getInt32(0)), accepted, failed);
  builder_.SetInsertPoint(failed);
  memory_failure(values, op, move, word.address, NativeExit::access_fault);
  builder_.SetInsertPoint(accepted);
  auto *io_read = move.write ? nullptr : builder_.CreateLoad(builder_.getInt64Ty(), buffer);
  builder_.CreateBr(done);
  builder_.SetInsertPoint(done);
  if (move.write) { return nullptr; }
  auto *joined = builder_.CreatePHI(builder_.getInt64Ty(), 2);
  joined->addIncoming(native_word, native_done);
  joined->addIncoming(io_read, accepted);
  return joined;
}

MemoryRead Lowering::memory_transfer(const Values &values,
                                     const Instruction &op,
                                     const MemoryMove &move,
                                     const MemoryOperands &operands) {
  const std::array enabled{operands.first_enabled, operands.paired, operands.short_px};
  MemoryRead read{};
  for (unsigned cell = 0; cell < read.size(); ++cell) {
    read[cell] = optional_memory(
        enabled[cell],
        [&] { return memory_word(values, op, move, operands, cell); },
        move.write ? nullptr : builder_.getInt64(0));
  }
  return read;
}

llvm::Value *Lowering::uses_callback(const MemoryOperands &operands) {
  if ((!owner_io_boundaries_ && !variant_.layout.journal_mixed_stores) ||
      operands.callback == nullptr) {
    return builder_.getFalse();
  }
  const std::array enabled{operands.first_enabled, operands.paired, operands.short_px};
  llvm::Value *uses_owner = builder_.getFalse();
  for (std::size_t cell = 0; cell < enabled.size(); ++cell) {
    auto *host = operands.words[cell].host;
    if (host == nullptr || enabled[cell] == builder_.getFalse()) { continue; }
    auto *selected =
        builder_.CreateSelect(enabled[cell], builder_.CreateIsNull(host), builder_.getFalse());
    uses_owner = builder_.CreateOr(uses_owner, selected);
  }
  return uses_owner;
}

void Lowering::route_stores(const Values &values,
                            const Instruction &op,
                            const MemoryMove &move,
                            MemoryOperands &operands,
                            llvm::Value *uses_owner,
                            bool partial) {
  if (!move.write || !variant_.layout.journal_mixed_stores || uses_owner == builder_.getFalse() ||
      operands.callback == nullptr) {
    return;
  }
  // Resolve every enabled lane first. A later callback may refuse its
  // access, so the owner must see even the first store of a mixed packet.
  auto *available = builder_.CreateOr(builder_.CreateNot(uses_owner),
                                      builder_.CreateIsNotNull(operands.callback));
  instruction_guard(values, op, available, partial, NativeExit::unsupported_memory);
  auto *callback = llvm::ConstantPointerNull::get(builder_.getPtrTy());
  for (auto &word : operands.words) {
    if (word.host != nullptr) {
      word.host = builder_.CreateSelect(uses_owner, callback, word.host);
    }
  }
}

void Lowering::guard_owner_io(const Values &values,
                              const Instruction &op,
                              llvm::Value *uses_owner,
                              bool partial) {
  if (!owner_io_boundaries_ || uses_owner == builder_.getFalse()) { return; }
  auto *limit = builder_.CreateGEP(builder_.getInt64Ty(),
                                   function_->getArg(unit_controls),
                                   builder_.getInt64(owner_boundary_mask));
  auto *mask = builder_.CreateLoad(builder_.getInt64Ty(), limit);
  auto *stop = builder_.CreateIsNotNull(builder_.CreateAnd(mask, callback_owner_boundary));
  auto *allowed = builder_.CreateNot(builder_.CreateAnd(stop, uses_owner));
  instruction_guard(values, op, allowed, partial, NativeExit::owner_io);
}

llvm::Value *Lowering::store_word(const Values &values,
                                  const Instruction &op,
                                  const MemoryMove &move,
                                  const MemoryOperands &operands,
                                  unsigned lane) {
  constexpr unsigned normal_bits = 32;
  const auto &word = operands.words[lane];
  if (move.reg == px_register) {
    constexpr std::uint64_t short_bits = 16;
    auto *px = load(64, px_slot);
    auto *part16 = builder_.CreateLShr(px, builder_.getInt64(short_bits * (lane + 1)));
    auto *cell =
        builder_.CreateAnd(part16, builder_.getInt64(std::numeric_limits<std::uint16_t>::max()));
    if (lane == 2) { return cell; }
    auto *packed = builder_.CreateLShr(px, builder_.getInt64(short_bits));
    auto *part = builder_.CreateLShr(px, builder_.getInt64(lane == 0 ? 0U : normal_bits));
    auto *raw =
        builder_.CreateAnd(part, builder_.getInt64(std::numeric_limits<std::uint32_t>::max()));
    auto *long_word = builder_.CreateICmpEQ(word.view, view_tag(MemoryView::long_word));
    auto *short_word = builder_.CreateICmpEQ(word.view, view_tag(MemoryView::short_word));
    auto *packed_word = builder_.CreateICmpEQ(word.view, view_tag(MemoryView::packed_48));
    auto *normal = builder_.CreateSelect(long_word, px, raw);
    return builder_.CreateSelect(
        short_word, cell, builder_.CreateSelect(packed_word, packed, normal));
  }
  auto *element = builder_.getInt32(lane);
  const bool unpaired = unpaired_control_register(move.reg) || pipeline_address_register(move.reg);
  const auto wide_peer = unpaired ? move.reg : move.reg ^ 1;
  auto *raw = move.immediate.has_value()
                  ? builder_.getInt64(std::uint64_t{*move.immediate} << raw_extension_bits)
                  : builder_.CreateExtractElement(read_register(values, op, move.reg), element);
  if (lane != 0 && operands.forced_pair != builder_.getFalse()) {
    auto *neighbor =
        builder_.CreateExtractElement(read_register(values, op, wide_peer), builder_.getInt32(0));
    raw = builder_.CreateSelect(operands.forced_pair, neighbor, raw);
  }
  auto *normal = builder_.CreateLShr(raw, builder_.getInt64(raw_extension_bits));
  if (word.view == view_tag(MemoryView::normal_word)) { return normal; }
  auto *short_word = builder_.CreateZExt(builder_.CreateTrunc(normal, builder_.getInt16Ty()),
                                         builder_.getInt64Ty());
  auto *upper = normal;
  if (!move.immediate.has_value()) {
    auto *neighbor = builder_.CreateExtractElement(read_register(values, op, wide_peer), element);
    upper = builder_.CreateLShr(neighbor, builder_.getInt64(raw_extension_bits));
  }
  auto *wide = builder_.CreateOr(normal, builder_.CreateShl(upper, builder_.getInt64(normal_bits)));
  auto *fixed = builder_.CreateSelect(
      builder_.CreateICmpEQ(word.view, view_tag(MemoryView::short_word)), short_word, normal);
  auto *integer = builder_.CreateSelect(
      builder_.CreateICmpEQ(word.view, view_tag(MemoryView::long_word)), wide, fixed);
  return builder_.CreateSelect(
      builder_.CreateICmpEQ(word.view, view_tag(MemoryView::extended)), raw, integer);
}

llvm::Value *Lowering::load_word(llvm::Value *payload, llvm::Value *view) {
  const auto raw = [&](llvm::Value *word) {
    return builder_.CreateShl(builder_.CreateZExt(word, builder_.getInt64Ty()),
                              builder_.getInt64(raw_extension_bits));
  };
  auto *normal = raw(builder_.CreateTrunc(payload, builder_.getInt32Ty()));
  if (view == view_tag(MemoryView::normal_word) || view == view_tag(MemoryView::long_word)) {
    return normal;
  }
  auto *short_word = builder_.CreateTrunc(payload, builder_.getInt16Ty());
  auto *live_mode = tracks_mode_writes_ ? load(32, mode_slot) : function_->getArg(unit_mode);
  auto *mode = builder_.CreateAnd(live_mode, builder_.getInt32(short_sign_mode));
  auto *sign = builder_.CreateICmpNE(mode, builder_.getInt32(0));
  auto *short_value = builder_.CreateSelect(sign,
                                            builder_.CreateSExt(short_word, builder_.getInt32Ty()),
                                            builder_.CreateZExt(short_word, builder_.getInt32Ty()));
  auto *fixed = builder_.CreateSelect(
      builder_.CreateICmpEQ(view, view_tag(MemoryView::short_word)), raw(short_value), normal);
  constexpr unsigned extended_mask_bits = 40;
  constexpr auto extended_mask = (std::uint64_t{1} << extended_mask_bits) - 1;
  return builder_.CreateSelect(builder_.CreateICmpEQ(view, view_tag(MemoryView::extended)),
                               builder_.CreateAnd(payload, builder_.getInt64(extended_mask)),
                               fixed);
}

void Lowering::write_memory_register(Values &values,
                                     unsigned reg,
                                     llvm::Value *raw,
                                     llvm::Value *enabled) {
  if (enabled == builder_.getFalse()) { return; }
  write_register(values, reg, pair(raw, raw, 64), pair(enabled, builder_.getFalse(), 1));
}

llvm::Value *Lowering::high_memory_word(const MemoryOperands &operands, const MemoryRead &read) {
  constexpr unsigned word_bits = 32;
  auto *high = builder_.CreateLShr(read[0], builder_.getInt64(word_bits));
  return builder_.CreateSelect(operands.forced_pair, read[1], high);
}

llvm::Value *Lowering::primary_memory_raw(const MemoryMove &move,
                                          const MemoryOperands &operands,
                                          const MemoryRead &read) {
  auto *view = operands.words[0].view;
  auto *raw = load_word(read[0], view);
  const bool system = unpaired_control_load(move.reg) || paired_system_register(move.reg) ||
                      lane_status_register(move.reg);
  if (system && move.addressing == MemoryAddressing::absolute) {
    auto *upper = load_word(high_memory_word(operands, read), view_tag(MemoryView::normal_word));
    return builder_.CreateSelect(wide_memory_view(move, view), upper, raw);
  }
  return raw;
}

void Lowering::memory_writeback(Values &values,
                                const MemoryMove &move,
                                const MemoryOperands &operands,
                                const MemoryRead &read) {
  if (move.write) { return; }
  if (move.reg == px_register) {
    constexpr unsigned word_bits = 32;
    auto *low =
        builder_.CreateAnd(read[0], builder_.getInt64(std::numeric_limits<std::uint32_t>::max()));
    auto *high = high_memory_word(operands, read);
    if (operands.broadcast) {
      auto *swap = operands.selected[1];
      auto *original_low = low;
      low = builder_.CreateSelect(swap, high, low);
      high = builder_.CreateSelect(swap, original_low, high);
    }
    auto *wide = builder_.CreateOr(builder_.CreateShl(high, builder_.getInt64(word_bits)), low);
    constexpr std::uint64_t short_bits = 16;
    auto *packed_word =
        builder_.CreateICmpEQ(operands.words[0].view, view_tag(MemoryView::packed_48));
    auto *packed = builder_.CreateShl(read[0], builder_.getInt64(short_bits));
    if (operands.short_px != builder_.getFalse()) {
      llvm::Value *short_px = builder_.getInt64(0);
      for (unsigned cell = 0; cell < read.size(); ++cell) {
        auto *word = builder_.CreateAnd(
            read[cell], builder_.getInt64(std::numeric_limits<std::uint16_t>::max()));
        auto *aligned = builder_.CreateShl(word, builder_.getInt64(short_bits * (cell + 1)));
        short_px = builder_.CreateOr(short_px, aligned);
      }
      packed = builder_.CreateSelect(operands.short_px, short_px, packed);
    }
    auto *narrow = builder_.CreateOr(packed_word, operands.short_px);
    write_px(builder_.CreateSelect(narrow, packed, wide), operands.first_enabled);
    return;
  }
  auto *view = operands.words[0].view;
  auto *raw = primary_memory_raw(move, operands, read);
  const bool unpaired = unpaired_control_load(move.reg);
  const bool system_pair =
      unpaired || paired_system_register(move.reg) || lane_status_register(move.reg);
  const bool absolute_system = system_pair && move.addressing == MemoryAddressing::absolute;
  auto *wide = wide_memory_view(move, view);
  write_memory_register(values, move.reg, raw, operands.selected[0]);
  if (unpaired) {
    if (stack_register(move.reg) && !absolute_system) {
      auto *neighbor_enabled = builder_.CreateAnd(wide, operands.selected[0]);
      auto *neighbor_raw =
          load_word(high_memory_word(operands, read), view_tag(MemoryView::normal_word));
      write_memory_register(values, move.reg ^ 1, neighbor_raw, neighbor_enabled);
    }
    return;
  }
  const auto implicit = complementary_register(move.reg);
  if (!operands.broadcast && !dag_register(move.reg) && operands.paired != builder_.getFalse()) {
    auto *other_lane =
        builder_.CreateAnd(operands.paired, builder_.CreateNot(operands.forced_pair));
    write_memory_register(values, implicit, load_word(read[1], view), other_lane);
  }
  if (absolute_system) { return; }
  auto *neighbor_raw =
      load_word(high_memory_word(operands, read), view_tag(MemoryView::normal_word));
  const auto neighbor = move.reg ^ 1;
  write_memory_register(
      values, neighbor, neighbor_raw, builder_.CreateAnd(wide, operands.selected[0]));
  if (operands.broadcast) {
    write_memory_register(values, implicit, raw, operands.selected[1]);
    write_memory_register(
        values, implicit ^ 1, neighbor_raw, builder_.CreateAnd(wide, operands.selected[1]));
  }
}

llvm::Value *Lowering::scalar_move_condition(const Values &values, const Instruction &op) {
  if (op.type != register_move_type && !conditional_memory(op)) { return builder_.getTrue(); }
  return builder_.CreateExtractElement(condition(values, op), builder_.getInt32(0));
}

void Lowering::guard_pc_stack_write(const Values &values,
                                    const Instruction &op,
                                    bool partial,
                                    llvm::Value *releases_pc) {
  auto *depth = forwarded_pc_stack_depth(values);
  auto *occupied = pc_stack_top_present(depth);
  auto *index = builder_.CreateSelect(
      occupied, builder_.CreateSub(depth, builder_.getInt32(1)), builder_.getInt32(0));
  auto *loop_depth = builder_.CreateZExt(load(8, loop_address_depth_slot), builder_.getInt32Ty());
  auto *loop_index =
      builder_.CreateBinaryIntrinsic(llvm::Intrinsic::usub_sat, loop_depth, builder_.getInt32(1));
  auto *frame = builder_.CreateLoad(builder_.getInt32Ty(), loop_cell(loop_frames_slot, loop_index));
  auto *loop_owner = builder_.CreateAnd(frame, builder_.getInt32(loop_pc_index_mask));
  auto *live =
      builder_.CreateIsNotNull(builder_.CreateAnd(frame, builder_.getInt32(loop_frame_live)));
  auto *loop_top =
      builder_.CreateAnd(builder_.CreateIsNotNull(loop_depth),
                         builder_.CreateAnd(live, builder_.CreateICmpEQ(loop_owner, index)));
  if (deferred_loops_ && op.type == immediate_move_type &&
      (op.word & (pc_call_tag | pc_sequencer_tag)) == 0) {
    auto *deferred =
        builder_.CreateIsNotNull(builder_.CreateAnd(frame, builder_.getInt32(loop_frame_deferred)));
    loop_top = builder_.CreateAnd(loop_top, builder_.CreateNot(deferred));
  }
  if (releases_pc != nullptr) {
    loop_top = builder_.CreateAnd(loop_top, builder_.CreateNot(releases_pc));
  }
  auto *call = builder_.CreateLoad(builder_.getInt64Ty(), loop_cell(loop_call_slot, index, 64));
  auto *interrupt =
      builder_.CreateAnd(load(32, interrupt_frame_slot), builder_.getInt32(loop_pc_index_mask));
  auto *owned = builder_.CreateOr(loop_top, builder_.CreateIsNotNull(call));
  owned = builder_.CreateOr(owned, builder_.CreateICmpEQ(interrupt, depth));
  auto *selected = scalar_move_condition(values, op);
  auto *refused = builder_.CreateAnd(selected, builder_.CreateAnd(occupied, owned));
  instruction_guard(
      values, op, builder_.CreateNot(refused), partial, NativeExit::unsupported_pc_stack_write);
}

llvm::Value *Lowering::guard_explicit_pc_pop(const Values &values,
                                             const Instruction &op,
                                             bool partial,
                                             llvm::Value *releases_pc) {
  auto *depth = pc_stack_depth(values);
  auto *valid = pc_stack_top_present(depth);
  if (stack_pointer_effects_) {
    valid = builder_.CreateAnd(valid, builder_.CreateIsNull(pending_pc_stack(values)));
  }
  instruction_guard(values, op, valid, partial, NativeExit::unsupported_pc_pop);
  guard_pc_stack_write(values, op, partial, releases_pc);
  return depth;
}

void Lowering::guard_explicit_pc_push(const Values &values, const Instruction &op, bool partial) {
  // CCES ADSP-21489 exposes the next instruction address in a linear push.
  // Overflow interrupt timing and delayed-branch arbitration have separate rules.
  constexpr unsigned before_overflow_request = Registers::pc_stack_capacity - 2;
  auto *depth = pc_stack_depth(values);
  auto *allowed = builder_.getInt1(!delay_boundary(op.address));
  llvm::Value *valid = builder_.CreateAnd(
      allowed, builder_.CreateICmpULT(depth, builder_.getInt32(before_overflow_request)));
  for (auto *pending : {load(64, delayed_target_slot),
                        load(8, loop_address_depth_slot),
                        load(8, loop_counter_depth_slot),
                        load(64, loop_refill_slot),
                        load(32, loop_retarget_slot),
                        load(64, return_loop_tail_slot),
                        load(64, short_counted_tail_slot),
                        load(64, short_parent_tail_slot),
                        short_word(short_remaining),
                        short_word(short_parent_remaining),
                        short_word(short_addresses)}) {
    valid = builder_.CreateAnd(valid, builder_.CreateIsNull(pending));
  }
  for (std::uint32_t index = 0; index < loop_stack_capacity; ++index) {
    valid = builder_.CreateAnd(valid, builder_.CreateIsNull(load(64, counted_tail_slot + index)));
  }
  if (stack_pointer_effects_) {
    valid = builder_.CreateAnd(valid, builder_.CreateIsNull(pending_pc_stack(values)));
  }
  instruction_guard(values, op, valid, partial, NativeExit::unsupported_pc_push);
}

void Lowering::guard_loop_counter_write(const Values &values, const Instruction &op, bool partial) {
  if (single_memory_transfer(op) || conditional_memory(op)) {
    const auto next_fetch = loop_fetches_.find(next_pc(op));
    if (next_fetch != loop_fetches_.end() && next_fetch->second.counted() &&
        memory_move(op).space == MemorySpace::program) {
      const auto frame = active_loop(values, next_fetch->second);
      auto *writes = builder_.CreateAnd(frame.matches, scalar_move_condition(values, op));
      instruction_guard(values,
                        op,
                        builder_.CreateNot(writes),
                        partial,
                        NativeExit::unsupported_pm_loop_counter_write);
    }
  }
  llvm::Value *short_counter = nullptr;
  llvm::Value *address = nullptr;
  for (const auto &[end, shape] : loop_shapes_) {
    (void)end;
    if (!shape.short_body() || !shape.counted()) { continue; }
    if (address == nullptr) {
      address = read_stack_register(values, laddr_register);
      short_counter = builder_.getFalse();
    }
    auto *same = builder_.CreateICmpEQ(address, builder_.getInt32(shape.address_word()));
    short_counter = builder_.CreateOr(short_counter, same);
  }
  if (short_counter == nullptr) { return; }
  auto *buffered = builder_.CreateAnd(short_counter, loop_address_frame_live());
  const auto short_body = short_bodies_.find(op.address);
  if (short_body != short_bodies_.end() && short_body->second.counted()) {
    buffered =
        builder_.CreateOr(buffered, short_active(short_body->second, short_word(short_remaining)));
  }
  auto *refused = builder_.CreateAnd(buffered, scalar_move_condition(values, op));
  instruction_guard(
      values, op, builder_.CreateNot(refused), partial, NativeExit::unsupported_loop_counter_write);
}

llvm::Value *Lowering::loop_address_frame_live() {
  auto *depth = builder_.CreateZExt(load(8, loop_address_depth_slot), builder_.getInt32Ty());
  auto *metadata = stack_top(depth, loop_frames_slot, builder_.getInt32(0));
  return builder_.CreateIsNotNull(builder_.CreateAnd(metadata, builder_.getInt32(loop_frame_live)));
}

void Lowering::guard_loop_address_write(const Values &values,
                                        const Instruction &op,
                                        llvm::Value *selected,
                                        bool partial) {
  auto *refused = builder_.CreateAnd(loop_address_frame_live(), selected);
  instruction_guard(
      values, op, builder_.CreateNot(refused), partial, NativeExit::unsupported_loop_address_write);
}

void Lowering::prepare_loop_address_write(Values &values,
                                          const Instruction &op,
                                          LoopAddressWrite operands) {
  constexpr auto counted =
      (long_counted_loop_kind << loop_type_shift) | (loop_counter_expired << immediate_count_shift);
  auto *write = builder_.CreateExtractElement(operands.selected, builder_.getInt32(0));
  auto *address = builder_.CreateExtractElement(fixed_word(operands.raw), builder_.getInt32(0));
  const auto before = owned_loop(values);
  const auto is_long_counted = [&](llvm::Value *word) {
    auto *tag = builder_.CreateAnd(word, builder_.getInt32(~maximum_pc));
    auto *span =
        builder_.CreateAnd(builder_.CreateSub(word, before.start), builder_.getInt32(maximum_pc));
    return builder_.CreateAnd(builder_.CreateICmpEQ(tag, builder_.getInt32(counted)),
                              builder_.CreateICmpUGE(span, builder_.getInt32(loop_fetch_distance)));
  };
  auto *outer = builder_.CreateAnd(
      builder_.CreateIsNull(before.index),
      builder_.CreateICmpEQ(load(8, loop_counter_depth_slot), builder_.getInt8(1)));
  auto *eligible = builder_.CreateAnd(before.matches,
                                      builder_.CreateAnd(outer, is_long_counted(before.address)));
  eligible = builder_.CreateAnd(eligible, is_long_counted(address));
  auto *refused = builder_.CreateAnd(loop_address_frame_live(),
                                     builder_.CreateAnd(write, builder_.CreateNot(eligible)));
  instruction_guard(
      values, op, builder_.CreateNot(refused), true, NativeExit::unsupported_loop_address_write);
  sample_before_loop_write(values, op, true);
  const auto frame = owned_loop(values);
  auto *unmodified = builder_.CreateIsNull(load(32, loop_retarget_slot));
  auto *change = builder_.CreateAnd(write, builder_.CreateICmpNE(frame.address, address));
  auto *activate = builder_.CreateAnd(frame.matches, builder_.CreateAnd(unmodified, change));
  // If Fetch1 has committed a repeat already, keep its endpoint for this pass.
  optional_memory(
      activate,
      [&] {
        auto *end = builder_.CreateAnd(frame.address, builder_.getInt32(maximum_pc));
        auto *latch = builder_.CreateOr(end, builder_.getInt32(loop_retarget_live));
        return builder_.CreateStore(latch, pointer(loop_retarget_slot));
      },
      nullptr);
}

void Lowering::guard_retargeted_loop(const Values &values,
                                     const Instruction &op,
                                     llvm::Value *lanes,
                                     PipelineEffects pipeline) {
  if (!loop_address_writes_) { return; }
  const bool program_bus = std::ranges::any_of(
      memory_moves(op), [](const MemoryMove &move) { return move.space == MemorySpace::program; });
  const bool uncertain = loop_setup(op) || idle(op) || observes_not_lce(op) ||
                         loaded_register(op) == curlcntr_register || program_bus;
  auto *blocks = uncertain ? builder_.getTrue() : builder_.CreateIsNotNull(pipeline.stall);
  if (branch(op)) { blocks = builder_.CreateOr(blocks, branch_taken(lanes)); }
  if (blocks == builder_.getFalse()) { return; }
  auto *refused =
      builder_.CreateAnd(blocks, builder_.CreateIsNotNull(load(32, loop_retarget_slot)));
  instruction_guard(
      values, op, builder_.CreateNot(refused), true, NativeExit::unsupported_loop_address_write);
}

void Lowering::age_loop_counter_write(const Values &values,
                                      const Instruction &op,
                                      llvm::Value *stall,
                                      bool partial) {
  if (!loop_counter_writes_) { return; }
  const auto fetch = loop_fetches_.find(op.address);
  if (fetch == loop_fetches_.end() || !fetch->second.counted()) { return; }
  const auto pm_transfer = std::ranges::any_of(
      memory_moves(op), [](const MemoryMove &move) { return move.space == MemorySpace::program; });
  auto *stalled = builder_.CreateIsNotNull(stall);
  if (!pm_transfer && stalled == builder_.getFalse()) { return; }
  const auto frame = active_loop(values, fetch->second);
  auto *written = builder_.CreateAnd(frame.metadata, builder_.getInt32(loop_counter_written));
  auto *pending = builder_.CreateAnd(frame.matches, builder_.CreateIsNotNull(written));
  if (pm_transfer) {
    auto *unknown = builder_.CreateAnd(pending, builder_.CreateNot(stalled));
    instruction_guard(values,
                      op,
                      builder_.CreateNot(unknown),
                      partial,
                      NativeExit::unsupported_pm_loop_counter_write);
  }
  // A stall at the sampling instruction separates the fetch from the write.
  optional_memory(
      builder_.CreateAnd(pending, stalled),
      [&] {
        auto *metadata =
            builder_.CreateAnd(frame.metadata, builder_.getInt32(~loop_counter_written));
        return builder_.CreateStore(metadata, loop_cell(loop_frames_slot, frame.index));
      },
      nullptr);
}

void Lowering::guard_pc_stack_pointer_write(const Values &values,
                                            const Instruction &op,
                                            llvm::Value *enabled,
                                            bool partial) {
  auto *depth = forwarded_pc_stack_depth(values);
  auto *accepts_write = builder_.CreateICmpNE(depth, builder_.getInt32(pc_stack_pointer_mask));
  auto *owned = builder_.CreateOr(builder_.CreateIsNotNull(load(8, loop_address_depth_slot)),
                                  builder_.CreateIsNotNull(load(32, interrupt_frame_slot)));
  if (!reentry_calls_.empty()) {
    auto *type = llvm::FixedVectorType::get(builder_.getInt64Ty(), Registers::pc_stack_capacity);
    auto *calls = builder_.CreateAlignedLoad(type, pointer(loop_call_slot), llvm::Align(8));
    owned = builder_.CreateOr(owned, builder_.CreateIsNotNull(builder_.CreateOrReduce(calls)));
  }
  auto *refused = builder_.CreateAnd(owned, builder_.CreateAnd(enabled, accepts_write));
  instruction_guard(values,
                    op,
                    builder_.CreateNot(refused),
                    partial,
                    NativeExit::unsupported_pc_stack_pointer_write);
}

void Lowering::instruction_guard(const Values &values,
                                 const Instruction &op,
                                 llvm::Value *allowed,
                                 bool partial,
                                 NativeExit reason) {
  auto *admitted =
      llvm::BasicBlock::Create(module_.getContext(), "instruction.admitted", function_);
  auto *refused = llvm::BasicBlock::Create(module_.getContext(), "cold.instruction", function_);
  builder_.CreateCondBr(
      allowed,
      admitted,
      refused,
      llvm::MDBuilder(module_.getContext()).createBranchWeights(common_weight, 1));
  builder_.SetInsertPoint(refused);
  auto prefix = values;
  if (!partial) {
    const auto pending = costs_[addresses_.at(op.address)].instructions;
    auto *completed = builder_.CreateSub(values[credit_value], builder_.getInt64(pending));
    credit(prefix, completed, builder_.CreateAdd(completed, values[extra_cycles_value]), false);
  }
  if (reason != NativeExit::unsupported_stack && reason != NativeExit::owner_io) {
    auto *word = builder_.CreateGEP(builder_.getInt64Ty(),
                                    function_->getArg(unit_controls),
                                    builder_.getInt64(fault_instruction));
    builder_.CreateStore(builder_.getInt64(op.word), word);
    auto *bits = builder_.CreateGEP(builder_.getInt64Ty(),
                                    function_->getArg(unit_controls),
                                    builder_.getInt64(fault_instruction_bits));
    builder_.CreateStore(builder_.getInt64(op.bits), bits);
  }
  exit(prefix, builder_.getInt32(op.address), reason);
  builder_.SetInsertPoint(admitted);
}

void Lowering::stack_status(Values &values) {
  constexpr std::uint32_t full = 1U << 21;
  constexpr std::uint32_t empty = 1U << 22;
  auto *depth = values[pc_stack_depth_value];
  auto *status = builder_.CreateExtractElement(values[sticky_value], builder_.getInt32(0));
  status = builder_.CreateAnd(status, builder_.getInt32(~(full | empty)));
  status =
      builder_.CreateOr(status,
                        builder_.CreateSelect(builder_.CreateICmpEQ(depth, builder_.getInt32(0)),
                                              builder_.getInt32(empty),
                                              builder_.getInt32(0)));
  status = builder_.CreateOr(
      status,
      builder_.CreateSelect(
          builder_.CreateICmpUGE(depth, builder_.getInt32(Registers::pc_stack_capacity)),
          builder_.getInt32(full),
          builder_.getInt32(0)));
  values[sticky_value] =
      builder_.CreateInsertElement(values[sticky_value], status, builder_.getInt32(0));
}

void Lowering::push_pc(Values &values, llvm::Value *address) {
  constexpr unsigned almost_full = Registers::pc_stack_capacity - 1;
  constexpr std::uint32_t stack_overflow_interrupt = 1U << 3;
  auto *depth = values[pc_stack_depth_value];
  builder_.CreateStore(address, stack_cell(depth));
  depth = builder_.CreateAdd(depth, builder_.getInt32(1));
  values[pc_stack_depth_value] = depth;
  values[interrupt_latch_value] = builder_.CreateOr(
      values[interrupt_latch_value],
      builder_.CreateSelect(builder_.CreateICmpEQ(depth, builder_.getInt32(almost_full)),
                            builder_.getInt32(stack_overflow_interrupt),
                            builder_.getInt32(0)));
  stack_status(values);
}

llvm::Value *Lowering::effective_mode_mask(llvm::Value *cycle) {
  auto *latest =
      builder_.CreateSelect(builder_.CreateICmpULT(cycle, load(64, mode_mask_effect_slot)),
                            load(32, previous_mode_mask_slot),
                            load(32, mode_mask_slot));
  return builder_.CreateSelect(
      builder_.CreateICmpULT(cycle, load(64, earlier_mode_mask_effect_slot)),
      load(32, earlier_mode_mask_slot),
      latest);
}

void Lowering::status_stack_instruction(Values &values,
                                        const Instruction &op,
                                        bool partial,
                                        llvm::Value *stall) {
  const bool push = !pops_status(op);
  auto *depth = load(8, status_depth_slot);
  const auto capacity = static_cast<std::uint8_t>(Registers::status_stack_capacity);
  auto *valid = push ? builder_.CreateICmpULT(depth, builder_.getInt8(capacity))
                     : builder_.CreateIsNotNull(depth);
  instruction_guard(values, op, valid, partial, NativeExit::unsupported_status_stack);
  auto *index = push ? depth : builder_.CreateSub(depth, builder_.getInt8(1));
  auto *frame = builder_.CreateMul(builder_.CreateZExt(index, builder_.getInt64Ty()),
                                   builder_.getInt64(status_frame_words));
  auto *mode = pointer(builder_.CreateAdd(frame, builder_.getInt64(status_frame_slot)));
  auto *x = pointer(builder_.CreateAdd(frame, builder_.getInt64(status_frame_slot + 1)));
  auto *y = pointer(builder_.CreateAdd(frame, builder_.getInt64(status_frame_slot + 2)));
  if (push) {
    auto *previous = load(32, mode_slot);
    auto *retirement =
        builder_.CreateSub(control_effect_deadline(values, stall), builder_.getInt64(1));
    auto *masked =
        builder_.CreateAnd(previous, builder_.CreateNot(effective_mode_mask(retirement)));
    write_mode(values, op, stall, partial, {.word = masked});
    builder_.CreateStore(previous, mode);
    builder_.CreateStore(builder_.CreateExtractElement(values[status_value], builder_.getInt32(0)),
                         x);
    builder_.CreateStore(builder_.CreateExtractElement(values[status_value], builder_.getInt32(1)),
                         y);
  } else {
    write_mode(
        values, op, stall, partial, {.word = builder_.CreateLoad(builder_.getInt32Ty(), mode)});
    store(builder_.CreateBitCast(values[status_value], builder_.getInt64Ty()), astat_effect_slot);
    values[status_value] = pair(builder_.CreateLoad(builder_.getInt32Ty(), x),
                                builder_.CreateLoad(builder_.getInt32Ty(), y),
                                32);
    values[astat_written_value] = builder_.getTrue();
  }
  auto *next = push ? builder_.CreateAdd(index, builder_.getInt8(1)) : index;
  store(next, status_depth_slot);
  constexpr auto empty = 1U << 24;
  auto *sticky = builder_.CreateExtractElement(values[sticky_value], builder_.getInt32(0));
  auto *flag = builder_.CreateSelect(
      builder_.CreateIsNull(next), builder_.getInt32(empty), builder_.getInt32(0));
  sticky = builder_.CreateOr(builder_.CreateAnd(sticky, builder_.getInt32(~empty)), flag);
  values[sticky_value] =
      builder_.CreateInsertElement(values[sticky_value], sticky, builder_.getInt32(0));
}

void Lowering::call(Values &values, const Instruction &op, bool partial) {
  if (op.compute.kind == ComputeKind::none) {
    instruction_guard(values,
                      op,
                      builder_.CreateICmpULT(values[pc_stack_depth_value],
                                             builder_.getInt32(Registers::pc_stack_capacity)),
                      partial);
  }
  const auto site = reentry_calls_.find(op.address);
  auto *address = site == reentry_calls_.end()
                      ? builder_.getInt32(call_resume(op, delays_) | pc_call_tag)
                      : loop_call_address(values, op, site->second);
  push_pc(values, address);
}

llvm::Value *
Lowering::loop_call_address(Values &values, const Instruction &op, const LoopShape &shape) {
  if (shape.short_body()) { return suspend_short_call(values, op, shape); }
  const auto tail_slot = shape.counted() ? counted_tail_slot_for(shape) : loop_refill_slot;
  auto *pending = load(64, tail_slot);
  const auto signature = (std::uint64_t{shape.end} << loop_refill_end_shift) | shape.start |
                         (shape.counted() ? counted_loop_tail : loop_refill_live);
  auto *terminating = shape.counted()
                          ? counted_tail_matches(shape)
                          : builder_.CreateICmpEQ(pending, builder_.getInt64(signature));
  const auto frame = active_loop(values, shape);
  llvm::Value *in_loop = builder_.CreateOr(terminating, frame.matches);
  const bool endpoint = op.address == shape.end;
  // CALL at E replaces the remainder of the loop's pipeline refill.
  auto *saved = endpoint ? static_cast<llvm::Value *>(builder_.getInt64(0))
                         : builder_.CreateSelect(terminating, pending, builder_.getInt64(0));
  // The call redirects Fetch1 before the unsampled word arrives. The
  // return refill reaches that fetch after the three frozen fetch clocks.
  const auto sample_payload = loop_return_payload(op.address, shape);
  llvm::Value *exited = builder_.getFalse();
  // PCSTK bit 25 is set when the sample exits while CALL is in Address.
  const auto previous = shape.counted() ? shape.before_end(loop_fetch_distance - 1)
                                        : (shape.condition_pc() + 1) & maximum_pc;
  if (shape.term != true_condition && op.address == previous) { exited = terminating; }
  if (shape.suspends_enclosing_tail) {
    exited = builder_.CreateOr(exited, parent_exit_before_call(shape, op.address));
    in_loop = builder_.CreateOr(in_loop, enclosing_call_live(values, shape, op.address));
    suspend_call_state(values, in_loop);
    saved = builder_.getInt64(sample_payload);
  } else {
    store(builder_.CreateSelect(terminating, builder_.getInt64(0), pending), tail_slot);
    if (sample_payload != 0) {
      auto *unsampled = frame.matches;
      if ((sample_payload & return_loop_fetch) != 0) {
        unsampled = builder_.CreateAnd(unsampled, builder_.CreateNot(repeat_scheduled(frame)));
      }
      saved = builder_.CreateSelect(unsampled, builder_.getInt64(sample_payload), saved);
    }
  }
  auto *call_state = builder_.CreateSelect(
      in_loop, builder_.CreateOr(saved, builder_.getInt64(loop_call_live)), builder_.getInt64(0));
  builder_.CreateStore(call_state, loop_cell(loop_call_slot, values[pc_stack_depth_value], 64));
  auto *address = builder_.CreateOr(builder_.getInt32(call_resume(op, delays_) | pc_call_tag),
                                    call_termination_tag(values, op, exited));
  if (endpoint) {
    auto *repeat = builder_.CreateAnd(frame.matches, repeat_scheduled(frame));
    auto *backedge = llvm::BasicBlock::Create(module_.getContext(), "call.loop.repeat", function_);
    auto *ready = llvm::BasicBlock::Create(module_.getContext(), "call.loop.resume", function_);
    builder_.CreateCondBr(repeat, backedge, ready);
    builder_.SetInsertPoint(backedge);
    clear_loop_repeat(frame);
    builder_.CreateBr(ready);
    builder_.SetInsertPoint(ready);
    return builder_.CreateSelect(repeat, builder_.getInt32(shape.start | pc_call_tag), address);
  }
  return address;
}

llvm::Value *Lowering::parent_exit_before_call(const LoopShape &shape, std::uint32_t pc) {
  const auto previous = (pc - 1) & maximum_pc;
  llvm::Value *exited = builder_.getFalse();
  const auto nominal = loop_fetches_.find(previous);
  if (nominal != loop_fetches_.end() && overlapping_tail(shape, nominal->second)) {
    exited = counted_tail_matches(nominal->second);
  }
  // An arithmetic child's refill can move the sample to its penultimate word.
  const auto shifted = overlapping_fetches_.find(previous);
  if (shifted != overlapping_fetches_.end()) {
    const auto &samples = shifted->second;
    const auto parent = std::ranges::find(samples, shape.end, &OverlappingLoopFetch::child_end);
    if (parent != samples.end()) {
      auto *refill = refill_at(load(64, loop_refill_slot), shape.end);
      exited = builder_.CreateOr(exited,
                                 builder_.CreateAnd(refill, counted_tail_matches(parent->parent)));
    }
  }
  return exited;
}

llvm::Value *
Lowering::enclosing_call_live(const Values &values, const LoopShape &shape, std::uint32_t pc) {
  // A prepared control edge can reach this CALL without executing the child DO.
  llvm::Value *live = builder_.getFalse();
  for (unsigned gap = 1; gap <= loop_fetch_distance; ++gap) {
    const auto parent = loop_shapes_.find((shape.end + gap) & maximum_pc);
    if (parent == loop_shapes_.end() || !overlapping_tail(shape, parent->second) ||
        ((parent->first - pc) & maximum_pc) > loop_fetch_distance) {
      continue;
    }
    live = builder_.CreateOr(live, active_loop(values, parent->second).matches);
    live = builder_.CreateOr(live, counted_tail_matches(parent->second));
  }
  return live;
}

llvm::Value *Lowering::call_termination_tag(const Values &values,
                                            const Instruction &op,
                                            llvm::Value *terminated) {
  // An interlock holds the CALL in Decode while the previous word retires.
  auto *same_clock = builder_.CreateICmpEQ(pipeline_stall(values, op), builder_.getInt64(0));
  return builder_.CreateSelect(builder_.CreateAnd(terminated, same_clock),
                               builder_.getInt32(pc_sequencer_tag),
                               builder_.getInt32(0));
}

llvm::Value *
Lowering::suspend_short_call(Values &values, const Instruction &op, const LoopShape &shape) {
  auto *remaining = short_word(short_remaining);
  auto *active = short_active(shape, remaining);
  auto *descriptor = short_word(short_descriptor);
  if (shape.counted() && op.address == shape.start) {
    // The initial fetch belongs to the DO fill. The CALL replaces the
    // rest of that fill and saves the buffer after the count sample.
    short_loop_counter(values, op.address, shape, descriptor);
  }
  auto *zero = builder_.getInt64(0);
  auto *left = short_words_after(remaining, shape);
  if (shape.delayed_call) {
    // The two sequential slots are executed before entering the callee.
    left = builder_.CreateSub(left, builder_.getInt64(delay_slot_count));
    auto *fill = builder_.CreateAnd(active, short_flag(descriptor, short_startup));
    values[extra_cycles_value] = builder_.CreateAdd(
        values[extra_cycles_value], builder_.CreateZExt(fill, builder_.getInt64Ty()));
  }
  auto *packed = left;
  if (!shape.counted()) {
    // A present short payload with zero words encodes an unbounded pass.
    packed = builder_.CreateSelect(
        builder_.CreateICmpEQ(left, builder_.getInt64(short_unbounded)), zero, left);
  }
  llvm::Value *target = builder_.getInt32(call_resume(op, delays_));
  if (op.address == shape.end) {
    auto *repeat = builder_.CreateAnd(active, builder_.CreateICmpNE(left, zero));
    target = builder_.CreateSelect(repeat, builder_.getInt32(shape.start), target);
  }
  auto *buffer =
      builder_.CreateOr(builder_.CreateShl(packed, builder_.getInt64(return_short_left_shift)),
                        builder_.CreateZExt(target, builder_.getInt64Ty()));
  if (shape.counted() && shape.length == 3 && op.address != shape.end) {
    auto *compact = short_flag(descriptor, short_compact_count);
    buffer = builder_.CreateOr(
        buffer, builder_.CreateSelect(compact, builder_.getInt64(return_short_compact), zero));
  }
  if (lce_endpoints_.contains(shape.end)) {
    auto *expired = counted_tail_matches(shape);
    buffer = builder_.CreateOr(
        buffer, builder_.CreateSelect(expired, builder_.getInt64(return_short_lce), zero));
    clear_counted_tail(shape, active);
  }
  auto *done = builder_.CreateICmpEQ(left, zero);
  auto *payload = builder_.CreateOr(buffer, builder_.getInt64(loop_call_live | return_short_loop));
  llvm::Value *terminal = builder_.getInt64(loop_call_live);
  if (overlapping_short_call(shape)) {
    // Even a final endpoint CALL has to finish the enclosing fetch stream on return.
    terminal = builder_.CreateOr(payload, builder_.getInt64(return_short_done));
    suspend_call_state(values, active);
  }
  auto *saved = builder_.CreateSelect(done, terminal, payload);
  auto *slot = loop_cell(loop_call_slot, values[pc_stack_depth_value], 64);
  builder_.CreateStore(builder_.CreateSelect(active, saved, zero), slot);
  write_short(short_remaining, builder_.CreateSelect(active, zero, remaining));
  write_short(short_addresses, builder_.CreateSelect(active, zero, short_word(short_addresses)));
  llvm::Value *tags = builder_.getInt32(pc_call_tag);
  if (shape.delayed_call || shape.arithmetic() || (shape.counted() && shape.length == 3) ||
      overlapping_short_call(shape)) {
    auto *exit = short_flag(descriptor, short_call_exit);
    tags =
        builder_.CreateOr(tags, call_termination_tag(values, op, builder_.CreateAnd(active, exit)));
  }
  return builder_.CreateOr(target, tags);
}

bool Lowering::overlapping_short_call(const LoopShape &shape) const {
  return short_nested_.contains(shape.end) || short_parents_.contains(shape.end);
}

void Lowering::suspend_call_state(const Values &values, llvm::Value *live) {
  auto *save = llvm::BasicBlock::Create(module_.getContext(), "loop.call.save", function_);
  auto *next = llvm::BasicBlock::Create(module_.getContext(), "loop.call.ready", function_);
  builder_.CreateCondBr(live, save, next);
  builder_.SetInsertPoint(save);
  transfer_call_state(values[pc_stack_depth_value], true);
  builder_.CreateBr(next);
  builder_.SetInsertPoint(next);
}

void Lowering::transfer_call_state(llvm::Value *depth, bool saving) {
  auto *first = builder_.CreateMul(depth, builder_.getInt32(suspended_call_state_words));
  unsigned word = 0;
  const auto transfer = [&](llvm::Value *cell, bool has_age = false) {
    auto *index = builder_.CreateAdd(first, builder_.getInt32(word++));
    auto *saved = loop_cell(suspended_call_state_slot, index, 64);
    auto *source = saving ? cell : saved;
    auto *target = saving ? saved : cell;
    llvm::Value *value = builder_.CreateLoad(builder_.getInt64Ty(), source);
    if (!saving && has_age) {
      auto *mature =
          builder_.CreateOr(builder_.CreateAnd(value, builder_.getInt64(~lce_clock_mask)),
                            builder_.getInt64(lce_age_mask));
      value = builder_.CreateSelect(short_flag(value, lce_clock_mask), mature, value);
    }
    builder_.CreateStore(value, target);
    builder_.CreateStore(builder_.getInt64(0), source);
  };
  transfer(short_cell(short_fetch_progress));
  transfer(short_cell(short_parent_remaining));
  transfer(short_cell(short_parent_descriptor));
  transfer(pointer(loop_refill_slot));
  for (std::size_t i = 0; i < long_tail_count_; ++i) {
    const auto slot = counted_tail_slot + i;
    transfer(pointer(slot), lce_slots_.contains(slot));
  }
  for (const auto slot : {short_counted_tail_slot, short_parent_tail_slot}) {
    if (lce_slots_.contains(slot)) { transfer(pointer(slot), true); }
  }
}

BranchTarget Lowering::pop(Values &values, const Instruction &op, bool partial) {
  auto *depth = values[pc_stack_depth_value];
  if (interrupt_return(op)) {
    auto *guard = load(32, interrupt_frame_slot);
    auto *pc_depth = builder_.CreateAnd(guard, builder_.getInt32(loop_pc_index_mask));
    auto *active = builder_.CreateIsNull(
        builder_.CreateAnd(guard, builder_.getInt32(interrupt_reduced_frame)));
    auto *matches = builder_.CreateAnd(builder_.CreateICmpEQ(depth, pc_depth), active);
    auto *has_frame = builder_.CreateAnd(matches, builder_.CreateIsNotNull(depth));
    auto *status_bit = builder_.CreateAnd(guard, builder_.getInt32(interrupt_status_frame));
    auto *pops_status = builder_.CreateICmpNE(status_bit, builder_.getInt32(0));
    auto *status_ready = delayed(op)
                             ? builder_.CreateNot(pops_status)
                             : builder_.CreateOr(builder_.CreateNot(pops_status),
                                                 builder_.CreateICmpNE(load(8, status_depth_slot),
                                                                       builder_.getInt8(0)));
    instruction_guard(values,
                      op,
                      builder_.CreateAnd(has_frame, status_ready),
                      partial,
                      NativeExit::invalid_interrupt_return);
    auto *popped_depth = builder_.CreateSub(depth, builder_.getInt32(1));
    auto *top = builder_.CreateLoad(builder_.getInt32Ty(), stack_cell(popped_depth));
    auto *tag = builder_.CreateAnd(top, builder_.getInt32(pc_call_tag | pc_sequencer_tag));
    instruction_guard(values,
                      op,
                      builder_.CreateICmpEQ(tag, builder_.getInt32(pc_sequencer_tag)),
                      partial,
                      NativeExit::invalid_interrupt_return);
    values[pc_stack_depth_value] = popped_depth;
    stack_status(values);
    return {.address = builder_.CreateAnd(top, builder_.getInt32(maximum_pc))};
  }
  instruction_guard(values,
                    op,
                    builder_.CreateAnd(builder_.CreateICmpNE(depth, builder_.getInt32(0)),
                                       builder_.CreateICmpULE(
                                           depth, builder_.getInt32(Registers::pc_stack_capacity))),
                    partial);
  auto *popped_depth = builder_.CreateSub(depth, builder_.getInt32(1));
  auto *target_index = popped_depth;
  if (stack_pointer_effects_) {
    // RTS captures the target earlier than it updates the physical stack pointer.
    auto *prior =
        builder_.CreateLShr(builder_.CreateAnd(values[dag_history_value],
                                               builder_.getInt32(prior_pc_stack_history_mask)),
                            builder_.getInt32(prior_pc_stack_history_shift));
    auto *target_depth = builder_.CreateSelect(
        builder_.CreateIsNotNull(prior), builder_.CreateSub(prior, builder_.getInt32(1)), depth);
    instruction_guard(values, op, pc_stack_top_present(target_depth), partial);
    target_index = builder_.CreateSub(target_depth, builder_.getInt32(1));
  }
  auto *top = builder_.CreateLoad(builder_.getInt32Ty(), stack_cell(target_index));
  auto *tagged = builder_.CreateICmpNE(builder_.CreateAnd(top, builder_.getInt32(pc_sequencer_tag)),
                                       builder_.getInt32(0));
  auto *allowed = builder_.CreateNot(tagged);
  const bool reentry = return_reenters_loop(op);
  llvm::Value *reduced = nullptr;
  if (reentry) {
    auto *call = builder_.CreateICmpNE(builder_.CreateAnd(top, builder_.getInt32(pc_call_tag)),
                                       builder_.getInt32(0));
    auto *guard = load(32, interrupt_frame_slot);
    auto *reduced_depth = builder_.CreateOr(depth, builder_.getInt32(interrupt_reduced_frame));
    reduced = builder_.CreateAnd(builder_.CreateICmpEQ(guard, reduced_depth),
                                 builder_.CreateAnd(tagged, builder_.CreateNot(call)));
    allowed = builder_.CreateOr(builder_.CreateOr(allowed, call), reduced);
  }
  auto *payload =
      reentry_calls_.empty() ? nullptr : check_loop_return(values, op, popped_depth, partial);
  if (payload != nullptr) { allowed = builder_.CreateOr(allowed, plain_short_return(payload)); }
  instruction_guard(values, op, allowed, partial);
  if (payload != nullptr && (reentry || has_plain_loop_returns_)) {
    store(builder_.CreateAnd(payload, builder_.getInt64(~loop_call_live)), return_loop_tail_slot);
    builder_.CreateStore(builder_.getInt64(0), loop_cell(loop_call_slot, popped_depth, 64));
  }
  values[pc_stack_depth_value] = popped_depth;
  stack_status(values);
  return {.address = builder_.CreateAnd(top, builder_.getInt32(maximum_pc)),
          .reduced_interrupt = reduced};
}

void Lowering::guard_interrupt_clear(const Values &values,
                                     const Instruction &op,
                                     llvm::Value *lanes,
                                     bool partial) {
  auto *frame = load(32, interrupt_frame_slot);
  auto *depth = builder_.CreateAnd(frame, builder_.getInt32(loop_pc_index_mask));
  auto *index = builder_.CreateSub(depth, builder_.getInt32(1));
  auto *bounded = builder_.CreateICmpULT(index, builder_.getInt32(Registers::pc_stack_capacity));
  auto *safe_index = builder_.CreateSelect(bounded, index, builder_.getInt32(0));
  auto *top = builder_.CreateLoad(builder_.getInt32Ty(), stack_cell(safe_index));
  auto *tag = builder_.CreateAnd(top, builder_.getInt32(pc_call_tag | pc_sequencer_tag));
  auto *active =
      builder_.CreateIsNull(builder_.CreateAnd(frame, builder_.getInt32(interrupt_reduced_frame)));
  auto *pops_status = builder_.CreateIsNotNull(
      builder_.CreateAnd(frame, builder_.getInt32(interrupt_status_frame)));
  // Programming Reference 2.4, p. 4-15 excludes DB when the IRQ or
  // timer entry automatically saved a status frame.
  auto *status_ready =
      delayed(op) ? builder_.CreateNot(pops_status)
                  : builder_.CreateOr(builder_.CreateNot(pops_status),
                                      builder_.CreateIsNotNull(load(8, status_depth_slot)));
  auto *owned =
      builder_.CreateAnd(bounded, builder_.CreateICmpULE(depth, forwarded_pc_stack_depth(values)));
  auto *valid = builder_.CreateAnd(
      builder_.CreateAnd(active, owned),
      builder_.CreateAnd(status_ready,
                         builder_.CreateICmpEQ(tag, builder_.getInt32(pc_sequencer_tag))));
  instruction_guard(values,
                    op,
                    builder_.CreateOr(builder_.CreateNot(branch_taken(lanes)), valid),
                    partial,
                    NativeExit::invalid_interrupt_clear);
}

void Lowering::leave_reduced_interrupt(const Values &values, BranchTarget target) {
  if (target.reduced_interrupt == nullptr) { return; }
  auto *resume = llvm::BasicBlock::Create(module_.getContext(), "reduced.irq.return", function_);
  auto *ordinary = llvm::BasicBlock::Create(module_.getContext(), "ordinary.return", function_);
  builder_.CreateCondBr(target.reduced_interrupt, resume, ordinary);
  builder_.SetInsertPoint(resume);
  exit(values, target.address, NativeExit::reduced_interrupt_return);
  builder_.SetInsertPoint(ordinary);
}

llvm::Value *Lowering::plain_short_return(llvm::Value *payload) {
  if (delayed_short_returns_.empty()) { return builder_.getFalse(); }
  auto *pc = builder_.CreateAnd(payload, builder_.getInt64(maximum_pc | return_short_loop));
  llvm::Value *matches = builder_.getFalse();
  for (const auto target : delayed_short_returns_) {
    matches = builder_.CreateOr(
        matches, builder_.CreateICmpEQ(pc, builder_.getInt64(target | return_short_loop)));
  }
  return matches;
}

llvm::Value *Lowering::check_loop_return(const Values &values,
                                         const Instruction &op,
                                         llvm::Value *popped_depth,
                                         bool partial) {
  auto *slot = loop_cell(loop_call_slot, popped_depth, 64);
  auto *pending = builder_.CreateLoad(builder_.getInt64Ty(), slot);
  if (!return_reenters_loop(op)) {
    llvm::Value *ordinary = builder_.CreateICmpEQ(pending, builder_.getInt64(0));
    if (has_plain_loop_returns_) {
      // A CALL before the end word reached Fetch1 has no sampled count
      // to freeze. Its ordinary RTS reaches the first sample naturally.
      auto *fetch =
          builder_.CreateAnd(pending, builder_.getInt64(return_loop_fetch | return_short_loop));
      ordinary = builder_.CreateOr(
          ordinary, builder_.CreateICmpEQ(fetch, builder_.getInt64(return_loop_fetch)));
    }
    ordinary = builder_.CreateOr(ordinary, plain_short_return(pending));
    instruction_guard(values, op, ordinary, partial, NativeExit::unsupported_loop_reentry);
  }
  return pending;
}

void Lowering::restore_loop_tail(llvm::Value *tail) {
  auto *refill = short_flag(tail, loop_refill_live);
  store(builder_.CreateSelect(refill, tail, load(64, loop_refill_slot)), loop_refill_slot);
  auto *counted = short_flag(tail, counted_loop_tail);
  for (std::size_t index = 0; index < long_tail_count_; ++index) {
    const auto slot = counted_tail_slot + index;
    auto *present = counted;
    if (long_tail_count_ > 1) {
      auto *saved = builder_.CreateAnd(tail, builder_.getInt64(counted_tail_index_mask));
      auto *selected = builder_.CreateICmpEQ(
          saved, builder_.getInt64(std::uint64_t{index} << counted_tail_index_shift));
      present = builder_.CreateAnd(counted, selected);
    }
    auto *restored = tail;
    if (lce_slots_.contains(slot)) {
      auto *mature =
          builder_.CreateOr(builder_.CreateAnd(tail, builder_.getInt64(~lce_before_credit)),
                            builder_.getInt64(lce_age_mask));
      restored = builder_.CreateSelect(short_flag(tail, lce_clock_mask), mature, tail);
    }
    store(builder_.CreateSelect(present, restored, load(64, slot)), slot);
  }
}

void Lowering::resume_loop_tail(const Values &values, llvm::Value *target) {
  auto *payload = load(64, return_loop_tail_slot);
  auto *zero = builder_.getInt64(0);
  llvm::Value *short_ready = builder_.getFalse();
  llvm::Value *long_payload = payload;
  if (has_short_loop_returns_) {
    auto *kind = builder_.CreateAnd(payload, builder_.getInt64(return_short_loop));
    auto *is_short = builder_.CreateICmpNE(kind, zero);
    auto *address = builder_.CreateAnd(builder_.CreateTrunc(payload, builder_.getInt32Ty()),
                                       builder_.getInt32(maximum_pc));
    short_ready = builder_.CreateAnd(is_short, builder_.CreateICmpEQ(target, address));
    long_payload = builder_.CreateSelect(is_short, zero, payload);
  }
  restore_loop_tail(long_payload);
  llvm::Value *valid = short_ready;
  if (has_enclosing_tail_returns_) {
    auto *saved = short_flag(long_payload, return_enclosing_tail);
    auto *restore = llvm::BasicBlock::Create(module_.getContext(), "loop.call.restore", function_);
    auto *next = llvm::BasicBlock::Create(module_.getContext(), "loop.call.continue", function_);
    builder_.CreateCondBr(saved, restore, next);
    builder_.SetInsertPoint(restore);
    transfer_call_state(values[pc_stack_depth_value], false);
    builder_.CreateBr(next);
    builder_.SetInsertPoint(next);
    auto *address = builder_.CreateTrunc(long_payload, builder_.getInt32Ty());
    valid =
        builder_.CreateOr(valid, builder_.CreateAnd(saved, builder_.CreateICmpEQ(target, address)));
  }
  if (has_loop_sample_returns_) {
    auto *kind = builder_.CreateAnd(long_payload,
                                    builder_.getInt64(return_loop_fetch | return_loop_condition));
    auto *is_fetch = builder_.CreateICmpEQ(kind, builder_.getInt64(return_loop_fetch));
    auto *distance = builder_.CreateSelect(is_fetch,
                                           builder_.getInt32(loop_fetch_distance - 1),
                                           builder_.getInt32(loop_decode_distance - 1));
    auto *end = builder_.CreateTrunc(
        builder_.CreateLShr(long_payload, builder_.getInt64(loop_refill_end_shift)),
        builder_.getInt32Ty());
    auto *resume =
        builder_.CreateAnd(builder_.CreateSub(end, distance), builder_.getInt32(maximum_pc));
    valid = builder_.CreateOr(valid,
                              builder_.CreateAnd(builder_.CreateICmpNE(kind, zero),
                                                 builder_.CreateICmpEQ(target, resume)));
  }
  auto *ready = builder_.CreateSelect(
      valid, builder_.CreateOr(payload, builder_.getInt64(return_loop_ready)), zero);
  store(ready, return_loop_tail_slot);
}

void Lowering::finish_loop_return(Values &values, const Instruction &op) {
  const auto *shape = loop_return_at(op.address, reentry_calls_);
  if (shape == nullptr) { return; }
  auto *payload = load(64, return_loop_tail_slot);
  if (shape->short_body()) {
    restore_short_call(values, *shape, op.address, payload);
    return;
  }
  if (shape->suspends_enclosing_tail) {
    finish_enclosing_tail(values, *shape, op.address, payload);
    return;
  }
  const auto sample = loop_return_payload((op.address - 1) & maximum_pc, *shape);
  auto *ready = builder_.CreateICmpEQ(payload, builder_.getInt64(sample | return_loop_ready));
  store(builder_.CreateSelect(ready, builder_.getInt64(0), payload), return_loop_tail_slot);
  if ((sample & return_loop_fetch) != 0) {
    loop_fetch(values, *shape, ready, true);
  } else {
    loop_test(values,
              *shape,
              {.status = values[status_value],
               .enabled = ready,
               .interrupt_clocks = builder_.getInt64(loop_interrupt_shadow_clocks - 1)});
  }
}

void Lowering::finish_enclosing_tail(Values &values,
                                     const LoopShape &shape,
                                     std::uint32_t pc,
                                     llvm::Value *payload) {
  auto *ready = builder_.CreateICmpEQ(
      payload, builder_.getInt64(pc | return_enclosing_tail | return_loop_ready));
  auto *fetch = llvm::BasicBlock::Create(module_.getContext(), "loop.return.fetch", function_);
  auto next = node("loop.return.continue");
  next.incoming(values, builder_.GetInsertBlock());
  builder_.CreateCondBr(ready, fetch, next.block);
  builder_.SetInsertPoint(fetch);
  store(builder_.getInt64(0), return_loop_tail_slot);
  const auto call_pc = (pc - 1) & maximum_pc;
  auto *refill = load(64, loop_refill_slot);
  if (call_pc == shape.end && shape.counted()) { clear_counted_tail(shape); }
  if (call_pc == shape.end && shape.arithmetic()) {
    // The taken endpoint CALL replaces the child's exit refill. Keep its
    // identity for the enclosing samples reached by the return fill.
    store(builder_.CreateSelect(refill_at(refill, shape.end), builder_.getInt64(0), refill),
          loop_refill_slot);
  }
  loop_samples(values, values[status_value], call_pc, refill, RefillSample::call_return);
  jump(next, values);
  builder_.SetInsertPoint(next.block);
  values = next.values();
}

void Lowering::restore_short_call(Values &values,
                                  const LoopShape &shape,
                                  std::uint32_t pc,
                                  llvm::Value *payload) {
  constexpr auto flags = return_short_loop | return_loop_ready;
  auto *signature = builder_.CreateAnd(payload, builder_.getInt64(maximum_pc | flags));
  auto *ready = builder_.CreateICmpEQ(signature, builder_.getInt64(pc | flags));
  auto *restore = llvm::BasicBlock::Create(module_.getContext(), "short.return", function_);
  auto next = node("short.return.continue");
  next.incoming(values, builder_.GetInsertBlock());
  builder_.CreateCondBr(ready, restore, next.block);
  builder_.SetInsertPoint(restore);
  auto *left =
      builder_.CreateAnd(builder_.CreateLShr(payload, builder_.getInt64(return_short_left_shift)),
                         builder_.getInt64(return_short_left_mask));
  const bool overlap = overlapping_short_call(shape);
  if (overlap) {
    transfer_call_state(values[pc_stack_depth_value], false);
  } else {
    write_short(short_fetch_progress, builder_.getInt64(0));
  }
  auto *done = short_flag(payload, return_short_done);
  if (lce_endpoints_.contains(shape.end)) {
    auto *expired = short_flag(payload, return_short_lce);
    auto *tail = builder_.getInt64(counted_tail_word(shape) | lce_age_mask);
    const auto slot = counted_tail_slot_for(shape);
    store(builder_.CreateSelect(expired, tail, load(64, slot)), slot);
  }
  const auto call_pc = pc == shape.start ? shape.end : ((pc - 1) & maximum_pc);
  llvm::Value *descriptor = builder_.getInt64(shape.end);
  if (shape.counted()) {
    descriptor = resume_short_count(values, shape, pc, payload);
  } else {
    auto *unbounded = builder_.CreateAnd(builder_.CreateNot(done),
                                         builder_.CreateICmpEQ(left, builder_.getInt64(0)));
    left = builder_.CreateSelect(unbounded, builder_.getInt64(short_unbounded), left);
    if (shape.arithmetic() && call_pc == shape.condition_pc()) {
      // The fourth return fetch reaches the condition word after the freeze.
      auto *depth = values[pc_stack_depth_value];
      left =
          short_loop_test(values, shape, {.left = left, .old_status = values[status_value]}, true);
      if (reentry_calls_.contains(pc)) {
        descriptor = short_exit_descriptor(descriptor, values, depth);
      }
    }
  }
  write_short(short_remaining, left);
  write_short(short_descriptor, descriptor);
  auto stages = short_lookahead(call_pc, shape, left);
  if (shape.counted() && shape.length == 3 && call_pc == shape.start) {
    // The compact entry still holds E for the sample at its second word.
    auto *compact = short_flag(descriptor, short_compact_count);
    stages.fetch = builder_.CreateSelect(compact, builder_.getInt64(shape.end), stages.fetch);
  }
  if (overlap) {
    auto *depth = values[pc_stack_depth_value];
    stages.decode = builder_.CreateSelect(
        done, builder_.getInt64((pc + loop_decode_distance) & maximum_pc), stages.decode);
    const auto lag = shape.length == loop_fetch_distance ? 3U : loop_decode_distance;
    stages.decode_lag = builder_.CreateSelect(
        done, builder_.getInt64(loop_decode_distance), builder_.getInt64(lag));
    observe_short_fetches(
        values, shape, stages, {.left = left, .old_status = values[status_value]}, true);
    if (const auto parent = short_nested_.find(shape.end); parent != short_nested_.end()) {
      resume_short_parent(values, shape, parent->second, done);
    }
    if (reentry_calls_.contains(pc)) {
      write_short(short_descriptor,
                  short_exit_descriptor(short_word(short_descriptor), values, depth));
    }
  } else {
    write_short_addresses(stages, builder_.getTrue());
  }
  store(builder_.getInt64(0), return_loop_tail_slot);
  jump(next, values);
  builder_.SetInsertPoint(next.block);
  values = next.values();
}

llvm::Value *Lowering::resume_short_count(Values &values,
                                          const LoopShape &shape,
                                          std::uint32_t pc,
                                          llvm::Value *payload) {
  llvm::Value *descriptor = builder_.getInt64(shape.end);
  if (shape.length == 3) {
    auto *compact = short_flag(payload, return_short_compact);
    descriptor = builder_.CreateSelect(
        compact, builder_.getInt64(shape.end | short_compact_count), descriptor);
    // E, B, B+1, E puts the steady sample after the frozen fetches.
    // A one-pass loop retains its unsampled end and compact drain state.
    if (pc == shape.end) {
      auto *depth = values[pc_stack_depth_value];
      short_loop_counter(values, (pc - 1) & maximum_pc, shape, descriptor, true);
      if (reentry_calls_.contains(pc)) {
        descriptor = short_exit_descriptor(descriptor, values, depth);
      }
    }
  } else if (pc == shape.start) {
    // The repeating two- and four-word endpoints sample on the fourth fetch.
    short_loop_counter(values, shape.end, shape, descriptor, true);
  }
  return descriptor;
}

void Lowering::return_to_caller(Values values, llvm::Value *target, bool partial) {
  auto *unknown = llvm::BasicBlock::Create(module_.getContext(), "cold.return", function_);
  auto *dispatch = builder_.CreateSwitch(target, unknown);
  for (const auto address : call_continuations(instructions_, reentry_calls_, delays_)) {
    const auto found = addresses_.find(address);
    if (found == addresses_.end()) { continue; }
    const bool admission = !partial || loop_return_at(address, reentry_calls_) != nullptr;
    auto &destination = admission ? admission_[found->second] : partial_[found->second];
    destination.incoming(values, builder_.GetInsertBlock());
    dispatch->addCase(builder_.getInt32(address), destination.block);
  }
  builder_.SetInsertPoint(unknown);
  exit(values, target, NativeExit::returned);
}

void Lowering::credit(Values &values,
                      llvm::Value *count,
                      llvm::Value *cycles,
                      bool partial,
                      llvm::Value *final_issue_offset) {
  if (owner_io_boundaries_) {
    stamp_retirement(values,
                     {.count = count, .cycles = cycles, .final_issue_offset = final_issue_offset});
  }
  for (const auto slot : lce_slots_) { advance_lce(cycles, slot); }
  values[instruction_remaining_value] =
      builder_.CreateSub(values[instruction_remaining_value], count);
  auto *available = values[cycle_remaining_value];
  auto *remaining = builder_.CreateSub(available, cycles);
  if (partial) {
    remaining = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::usub_sat, available, cycles);
    values[cycle_overrun_value] =
        builder_.CreateBinaryIntrinsic(llvm::Intrinsic::usub_sat, cycles, available);
  }
  values[cycle_remaining_value] = remaining;
  values[extra_cycles_value] = builder_.getInt64(0);
}

void Lowering::stamp_retirement(Values &values, Retirement retirement) {
  const auto [count, cycles, final_issue_offset] = retirement;
  if (final_issue_offset != nullptr) {
    values[retirement_stamp_value] = builder_.CreateAdd(elapsed_cycles(values), final_issue_offset);
    return;
  }
  // Each instruction consumes at least one CCLK. A unit-cost aggregate
  // therefore has a known last start. A single instruction starts before its
  // stalls and refill, just as it would in a one-instruction grant.
  auto *unit_cost = builder_.CreateICmpEQ(count, cycles);
  auto *known = builder_.CreateOr(unit_cost, builder_.CreateICmpEQ(count, builder_.getInt64(1)));
  auto *offset = builder_.CreateSelect(unit_cost, count, builder_.getInt64(1));
  auto *one_based = builder_.CreateSelect(
      known, builder_.CreateAdd(elapsed_cycles(values), offset), builder_.getInt64(0));
  values[retirement_stamp_value] = builder_.CreateSelect(
      builder_.CreateIsNull(count), values[retirement_stamp_value], one_based);
}

llvm::Value *Lowering::retirement_stamp_address() {
  return builder_.CreateGEP(builder_.getInt64Ty(),
                            function_->getArg(unit_controls),
                            builder_.getInt64(last_instruction_start));
}

llvm::Value *Lowering::group_issue_offset(llvm::Value *count,
                                          const InstructionCompletion &completion) {
  if (!owner_io_boundaries_ || completion.prior_stalls == nullptr) { return nullptr; }
  // Count includes the final instruction and supplies the one-based offset.
  return builder_.CreateAdd(count, completion.prior_stalls);
}

void Lowering::initial_grant_values(Values &values) {
  values[instruction_remaining_value] = function_->getArg(unit_instructions);
  values[cycle_remaining_value] = function_->getArg(unit_cycles);
  values[cycle_overrun_value] = function_->getArg(unit_cycle_overrun);
  values[credit_value] = builder_.getInt64(0);
  // A tail dispatch may already have retired work in this native call.
  if (owner_io_boundaries_) {
    values[retirement_stamp_value] =
        builder_.CreateLoad(builder_.getInt64Ty(), retirement_stamp_address());
  }
  values[loop_grant_value] = builder_.getInt64(0);
  values[loop_remaining_value] = builder_.getInt64(0);
  values[tail_value] = builder_.getFalse();
  values[extra_cycles_value] = builder_.getInt64(0);
}

llvm::Value *Lowering::elapsed_cycles(const Values &values) {
  auto *budget = builder_.CreateGEP(
      builder_.getInt64Ty(), function_->getArg(unit_controls), builder_.getInt64(cycle_budget));
  auto *spent = builder_.CreateSub(builder_.CreateLoad(builder_.getInt64Ty(), budget),
                                   values[cycle_remaining_value]);
  return builder_.CreateAdd(spent, values[cycle_overrun_value]);
}

struct InterruptWrite {
  std::size_t current, previous, deadline;
  std::uint32_t preserved;
};

InterruptWrite interrupt_write(unsigned reg) {
  constexpr std::uint32_t primary_reserved = (1U << 7) | 3U;
  switch (reg) {
    case interrupt_latch_ureg:
      return {.current = interrupt_latch_slot,
              .previous = previous_interrupt_latch_slot,
              .deadline = interrupt_latch_effect_slot,
              .preserved = primary_reserved};
    case interrupt_mask_ureg:
      return {.current = interrupt_mask_slot,
              .previous = previous_interrupt_mask_slot,
              .deadline = interrupt_mask_effect_slot,
              .preserved = primary_reserved};
    case mode_mask_ureg:
      return {.current = mode_mask_slot,
              .previous = previous_mode_mask_slot,
              .deadline = mode_mask_effect_slot,
              .preserved = 0};
    default: std::unreachable();
  }
}

void Lowering::write_interrupt_control(Values &values,
                                       const Instruction &op,
                                       llvm::Value *stall,
                                       ControlWriteInput input) {
  const bool bit_write = op.type == system_bit_type;
  const auto reg = bit_write ? system_bit_register(op) : loaded_register(op);
  const auto write = interrupt_write(reg);
  const bool latch = reg == interrupt_latch_ureg;
  auto *old = latch ? values[interrupt_latch_value] : load(32, write.current);
  auto *requested = input.word;
  if (requested == nullptr) {
    requested = bit_write
                    ? change_system_bits(old,
                                         builder_.getInt32(static_cast<std::uint32_t>(op.word)),
                                         system_bit_operation(op))
                    : scalar_move_word(values, op);
  }
  auto *selected = input.selected == nullptr ? scalar_move_condition(values, op) : input.selected;
  if (reg == mode_mask_ureg) {
    write_mode_mask(
        values, {.word = requested, .selected = selected, .address = input.address}, stall);
    return;
  }
  auto *visible =
      builder_.CreateOr(builder_.CreateAnd(old, builder_.getInt32(write.preserved)),
                        builder_.CreateAnd(requested, builder_.getInt32(~write.preserved)));
  const auto publish = [&](unsigned width, std::size_t slot, llvm::Value *value) {
    if (selected != builder_.getTrue()) {
      value = builder_.CreateSelect(selected, value, load(width, slot));
    }
    store(value, slot);
  };
  publish(32, write.previous, old);
  publish(64, write.deadline, control_effect_deadline(values, stall));
  if (latch) {
    auto *in_service = builder_.CreateAnd(load(32, interrupt_mask_pointer_slot),
                                          builder_.getInt32(~write.preserved));
    auto *requested_latch = builder_.CreateAnd(visible, builder_.CreateNot(in_service));
    values[interrupt_latch_value] = builder_.CreateSelect(selected, requested_latch, old);
  } else {
    store(builder_.CreateSelect(selected, visible, old), write.current);
  }
}

void Lowering::write_mode_mask(const Values &values, ControlWriteInput input, llvm::Value *stall) {
  auto *deadline = control_effect_deadline(values, stall);
  auto *retirement = builder_.CreateSub(deadline, builder_.getInt64(1));
  if (input.address != nullptr) {
    // ADSP-2148x data sheet, Tables 5–7. External data adds one effect clock.
    constexpr std::uint32_t external_first = 0x200000;
    auto *external = builder_.CreateICmpUGE(input.address, builder_.getInt32(external_first));
    deadline = builder_.CreateAdd(deadline, builder_.CreateZExt(external, builder_.getInt64Ty()));
  }
  auto *old = load(32, mode_mask_slot);
  auto *previous = load(32, previous_mode_mask_slot);
  auto *old_deadline = load(64, mode_mask_effect_slot);
  auto *pending = builder_.CreateICmpULT(retirement, old_deadline);
  auto *ordered = builder_.CreateAnd(pending, builder_.CreateICmpULT(old_deadline, deadline));
  auto *effective = builder_.CreateSelect(pending, previous, old);
  const auto publish = [&](unsigned width, std::size_t slot, llvm::Value *value) {
    if (input.selected != builder_.getTrue()) {
      value = builder_.CreateSelect(input.selected, value, load(width, slot));
    }
    store(value, slot);
  };
  // Consecutive external loads can leave both masks pending. The earlier
  // effect is already settled at this retirement if it predates the last write.
  publish(32, earlier_mode_mask_slot, effective);
  publish(64,
          earlier_mode_mask_effect_slot,
          builder_.CreateSelect(ordered, old_deadline, builder_.getInt64(0)));
  publish(32, previous_mode_mask_slot, builder_.CreateSelect(ordered, old, effective));
  publish(64, mode_mask_effect_slot, deadline);
  publish(32, mode_mask_slot, input.word);
}

void Lowering::write_lirptl(const Values &values,
                            const Instruction &op,
                            llvm::Value *stall,
                            bool partial,
                            llvm::Value *memory_word) {
  constexpr std::uint32_t irpten = 1U << 12;
  auto *previous = load(32, extended_interrupt_slot);
  auto *deadline = control_effect_deadline(values, stall);
  auto *cycle = builder_.CreateSub(deadline, builder_.getInt64(control_effect_cycles));
  auto *irptl = stack_written_ || interrupt_latch_written_ ? values[interrupt_latch_value]
                                                           : load(32, interrupt_latch_slot);
  auto *primary_settled = builder_.CreateICmpUGE(cycle, load(64, interrupt_latch_effect_slot));
  auto *old_requests = builder_.CreateSelect(
      primary_settled, builder_.getInt32(0), load(32, previous_interrupt_latch_slot));
  auto *primary_service = load(32, interrupt_mask_pointer_slot);
  auto *secondary =
      builder_.CreateAnd(previous, builder_.getInt32(lirptl_latch_mask | lirptl_pointer_mask));
  auto *requests = builder_.CreateOr(builder_.CreateOr(irptl, old_requests), secondary);
  requests = builder_.CreateOr(requests, primary_service);
  auto *settled = builder_.CreateICmpUGE(cycle, load(64, lirptl_mask_effect_slot));
  auto *quiet = builder_.CreateAnd(builder_.CreateIsNull(requests), settled);
  auto *masked =
      builder_.CreateIsNull(builder_.CreateAnd(load(32, mode_slot), builder_.getInt32(irpten)));
  constexpr auto writable = lirptl_enable_mask | lirptl_latch_mask;
  const bool move = op.type != system_bit_type;
  const auto mask = static_cast<std::uint32_t>(op.word);
  auto *value = memory_word;
  if (value == nullptr) { value = move ? scalar_move_word(values, op) : builder_.getInt32(mask); }
  auto *selected = scalar_move_condition(values, op);
  auto *allowed = builder_.CreateOr(masked, quiet);
  if (move || (mask & lirptl_latch_mask) != 0) {
    // A latch written during service can be cleared by the interrupt controller.
    auto *secondary_service = builder_.CreateAnd(previous, builder_.getInt32(lirptl_pointer_mask));
    allowed = builder_.CreateAnd(
        masked, builder_.CreateIsNull(builder_.CreateOr(primary_service, secondary_service)));
  }
  if (move) {
    auto *outside = builder_.CreateAnd(value, builder_.getInt32(~writable));
    allowed = builder_.CreateAnd(allowed, builder_.CreateIsNull(outside));
  }
  instruction_guard(values,
                    op,
                    builder_.CreateOr(builder_.CreateNot(selected), allowed),
                    partial,
                    NativeExit::unsupported_lirptl_write);
  auto *updated =
      move ? builder_.CreateOr(builder_.CreateAnd(previous, builder_.getInt32(~writable)), value)
           : change_system_bits(previous, value, system_bit_operation(op));
  if (selected != builder_.getTrue()) {
    updated = builder_.CreateSelect(selected, updated, previous);
    deadline = builder_.CreateSelect(selected, deadline, load(64, lirptl_mask_effect_slot));
  }
  store(updated, extended_interrupt_slot);
  store(deadline, lirptl_mask_effect_slot);
}

void Lowering::block_interrupt_after_loop_sample(const Values &values, llvm::Value *clocks) {
  if (variant_.interrupt_vectors.empty()) { return; }
  auto *now = builder_.CreateAdd(load(64, progress_cycle_slot), elapsed_cycles(values));
  if (clocks == nullptr) {
    clocks = builder_.CreateAdd(values[extra_cycles_value],
                                builder_.getInt64(loop_interrupt_shadow_clocks));
  }
  auto *deadline = builder_.CreateAdd(now, clocks);
  store(builder_.CreateBinaryIntrinsic(
            llvm::Intrinsic::umax, load(64, interrupt_deadline_slot), deadline),
        interrupt_deadline_slot);
}

llvm::Value *
Lowering::short_sample_shadow(const Values &values, llvm::Value *late_sample, bool credited) {
  if (credited) { return builder_.getInt64(loop_interrupt_shadow_clocks - 1); }
  auto *sample = builder_.CreateAdd(values[extra_cycles_value],
                                    builder_.CreateZExt(late_sample, builder_.getInt64Ty()));
  return builder_.CreateAdd(sample, builder_.getInt64(loop_interrupt_shadow_clocks));
}

llvm::Value *Lowering::lce_age(llvm::Value *tail) {
  auto *masked = builder_.CreateAnd(tail, builder_.getInt64(lce_age_mask));
  return builder_.CreateLShr(masked, builder_.getInt64(lce_age_shift));
}

void Lowering::advance_lce(llvm::Value *cycles, std::size_t slot) {
  auto *tail = load(64, slot);
  auto *age = lce_age(tail);
  auto *limit = builder_.getInt64(lce_branch_age);
  auto *elapsed = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, cycles, limit);
  auto *advanced = builder_.CreateBinaryIntrinsic(
      llvm::Intrinsic::umin, builder_.CreateAdd(age, elapsed), limit);
  // The sampling instruction records just the clocks from its own fetch to
  // retirement. Its earlier stalls must not age a newly sampled termination.
  auto *next = builder_.CreateSelect(short_flag(tail, lce_before_credit), age, advanced);
  auto *clocked = builder_.CreateOr(builder_.CreateAnd(tail, builder_.getInt64(~lce_clock_mask)),
                                    builder_.CreateShl(next, builder_.getInt64(lce_age_shift)));
  auto *live = builder_.CreateAnd(short_flag(tail, lce_clock_mask),
                                  builder_.CreateICmpNE(cycles, builder_.getInt64(0)));
  store(builder_.CreateSelect(live, clocked, tail), slot);
}

llvm::Value *Lowering::branch_taken(llvm::Value *lanes) {
  auto *taken = builder_.CreateExtractElement(lanes, builder_.getInt32(0));
  if ((context_ & simd_mode) != 0) {
    taken = builder_.CreateAnd(taken, builder_.CreateExtractElement(lanes, builder_.getInt32(1)));
  }
  return taken;
}

llvm::Value *Lowering::branch_lanes(const Values &values, const Instruction &op, bool partial) {
  if (!branch(op)) { return nullptr; }
  auto *lanes = condition(values, op);
  if (call_branch_instruction(op) && op.compute.kind != ComputeKind::none) {
    auto *room = builder_.CreateICmpULT(forwarded_pc_stack_depth(values),
                                        builder_.getInt32(Registers::pc_stack_capacity));
    instruction_guard(
        values, op, builder_.CreateOr(builder_.CreateNot(branch_taken(lanes)), room), partial);
  }
  const auto site = reentry_calls_.find(op.address);
  if (site != reentry_calls_.end() && site->second.counted() && site->second.length == 2) {
    auto *one_turn = short_flag(short_word(short_descriptor), short_compact_count);
    auto *active = short_active(site->second, short_word(short_remaining));
    auto *invalid = builder_.CreateAnd(branch_taken(lanes), builder_.CreateAnd(active, one_turn));
    instruction_guard(
        values, op, builder_.CreateNot(invalid), partial, NativeExit::invalid_short_loop_call);
  }
  if (loop_abort(op)) { guard_loop_abort(values, op, lanes, partial); }
  if (interrupt_clear(op)) { guard_interrupt_clear(values, op, lanes, partial); }
  return lanes;
}

llvm::Value *Lowering::jump_target(const Values &values, const Instruction &op) {
  if (!indirect_branch(op)) { return builder_.getInt32(branch_target(op)); }
  auto *address = builder_.CreateAdd(values[index_value + branch_index(op)],
                                     values[modifier_value + branch_modifier(op)]);
  return builder_.CreateAnd(address, builder_.getInt32(maximum_pc));
}

void Lowering::complete(Values values,
                        const Instruction &op,
                        bool partial,
                        llvm::Value *lanes,
                        const InstructionCompletion &completion) {
  if (!partial && loop_ends_.contains(addresses_.at(op.address))) {
    complete_loop(values, op);
    return;
  }
  const auto &pipeline = completion.pipeline;
  auto *old_status = completion.old_status;
  auto *count = partial ? builder_.getInt64(1) : values[credit_value];
  auto *final_issue = group_issue_offset(count, completion);
  const auto next = next_pc(op);
  if (!branch(op)) {
    retire_short_observation(op.address);
    credit(
        values, count, builder_.CreateAdd(count, values[extra_cycles_value]), partial, final_issue);
    finish_instruction(values, op, next, partial);
    return;
  }
  auto *taken = branch_taken(lanes);
  auto *branch = llvm::BasicBlock::Create(module_.getContext(), "jump", function_);
  auto *fallthrough = llvm::BasicBlock::Create(module_.getContext(), "fallthrough", function_);
  builder_.CreateCondBr(taken, branch, fallthrough);
  builder_.SetInsertPoint(branch);
  auto branch_values = values;
  if (call_branch_instruction(op)) {
    apply_pc_stack_pointer(branch_values, builder_.getTrue());
    call(branch_values, op, partial);
  }
  if (loop_abort(op)) { retire_loop_abort(branch_values, aborts_.at(op.address)); }
  const bool parallel_return =
      op.type == return_branch_type && op.compute.kind != ComputeKind::none;
  auto target = op.type == return_branch_type ? pop(branch_values, op, partial) : BranchTarget{};
  if (parallel_return) {
    // Stack refusal leaves both compute lanes unchanged. Its successful pop
    // shares old operands with the computation, then publishes PC stack flags.
    const auto &before = values;
    compute_instruction(branch_values, before, op.compute, compute_condition(before, op));
    stack_status(branch_values);
  }
  retire_short_observation(op.address);
  if (indirect_branch(op)) { target.address = jump_target(values, op); }
  auto *cycles = builder_.CreateAdd(builder_.CreateAdd(count, branch_values[extra_cycles_value]),
                                    pipeline.stall);
  retire_pipeline(branch_values, pipeline);
  if (delayed(op)) {
    if (target.address == nullptr) { target.address = builder_.getInt32(branch_target(op)); }
    branch_values[hazard_value] = builder_.getIntN(hazard_bits, condition_hazard(op));
    credit(branch_values, count, cycles, partial, final_issue);
    auto *fetch = jump_refills_.contains(op.address) ? jump_fetch(branch_values,
                                                                  target.address,
                                                                  op,
                                                                  target.address,
                                                                  {.clock = 0, .clocks_retired = 1})
                                                     : nullptr;
    auto *pending = pack_delayed_target(target.address, before_first_delay_slot, fetch);
    if (op.instruction_set == InstructionSet::visa) {
      const auto resume = std::uint64_t{delays_.at(op.address).resume} << delayed_fetch_shift;
      pending = builder_.CreateOr(pending, builder_.getInt64(resume | delayed_visa_resume_live));
    }
    if (target.reduced_interrupt != nullptr) {
      auto *flag = builder_.CreateSelect(target.reduced_interrupt,
                                         builder_.getInt64(delayed_reduced_return),
                                         builder_.getInt64(0));
      pending = builder_.CreateOr(pending, flag);
    }
    leave_delay_start(branch_values, op, partial, pending);
  } else {
    branch_values[hazard_value] = builder_.getIntN(hazard_bits, 0);
    branch_values[dag_history_value] = builder_.getInt32(0);
    credit(branch_values,
           count,
           builder_.CreateAdd(cycles, builder_.getInt64(branch_penalty)),
           partial,
           final_issue);
    leave_reduced_interrupt(branch_values, target);
    redirect(branch_values, op, target.address, partial);
  }
  builder_.SetInsertPoint(fallthrough);
  if (parallel_return) {
    const auto before = values;
    compute_instruction(values, before, op.compute, compute_condition(before, op));
  }
  retire_short_observation(op.address);
  retire_pipeline(values, pipeline);
  values[hazard_value] = builder_.getIntN(hazard_bits, condition_hazard(op));
  if ((partial && loop_address_writes_) || loop_abort(op) || loop_fetches_.contains(op.address) ||
      hardware_ends_.contains(op.address) || reentry_calls_.contains(op.address)) {
    loop_retirement(values, op, old_status, partial);
  }
  credit(
      values, count, builder_.CreateAdd(count, values[extra_cycles_value]), partial, final_issue);
  finish(values, next, partial);
}

void Lowering::leave_delay_start(const Values &values,
                                 const Instruction &op,
                                 bool partial,
                                 llvm::Value *pending) {
  store(pending, delayed_target_slot);
  const auto next = next_pc(op);
  if (interrupt_return(op)) {
    exit(values, builder_.getInt32(next), NativeExit::interrupt_return_slots);
  } else if (interrupt_clear(op)) {
    exit(values, builder_.getInt32(next), NativeExit::interrupt_clear);
  } else {
    finish(values, next, partial);
  }
}

void Lowering::redirect(Values values, const Instruction &op, llvm::Value *target, bool partial) {
  if (interrupt_return(op)) {
    const auto reason =
        delayed(op) ? NativeExit::interrupt_return_redirect : NativeExit::interrupt_return;
    exit(values, target, reason);
    return;
  }
  if (!delayed(op) && jump_refills_.contains(op.address)) {
    auto *entry = target != nullptr ? target : builder_.getInt32(branch_target(op));
    auto *fetch = entry;
    for (unsigned clock = 0; clock < loop_fetch_distance; ++clock) {
      fetch = jump_fetch(
          values,
          entry,
          op,
          fetch,
          {.clock = clock, .clocks_retired = loop_fetch_distance, .status = values[status_value]});
    }
  }
  if (!delayed(op) && interrupt_clear(op)) {
    if (target == nullptr) {
      exit(values, builder_.getInt32(branch_target(op)), NativeExit::interrupt_clear);
    } else {
      exit(values, target, NativeExit::interrupt_clear_indirect);
    }
  } else if (op.type == return_branch_type) {
    if (!reentry_calls_.empty() && (return_reenters_loop(op) || has_plain_loop_returns_)) {
      resume_loop_tail(values, target);
    }
    return_to_caller(values, target, partial);
  } else if (indirect_branch(op)) {
    exit(values, target, NativeExit::indirect);
  } else if (partitions_.calls && !addresses_.contains(branch_target(op)) &&
             partitioned_call(op, variant_, loop_shapes_, delays_)) {
    // The prepared entry takes live arguments through the native ABI.
    transfer(values, branch_target(op));
  } else {
    finish(values, branch_target(op), partial);
  }
}

llvm::Value *
Lowering::pack_delayed_target(llvm::Value *target, std::uint32_t phase, llvm::Value *fetch) {
  auto *word = builder_.CreateZExt(builder_.CreateOr(target, builder_.getInt32(phase)),
                                   builder_.getInt64Ty());
  if (fetch == nullptr) { return word; }
  auto *cursor = builder_.CreateShl(builder_.CreateZExt(fetch, builder_.getInt64Ty()),
                                    builder_.getInt64(delayed_fetch_shift));
  return builder_.CreateOr(builder_.CreateOr(word, builder_.getInt64(delayed_fetch_live)), cursor);
}

void Lowering::delayed_slot(const Values &values,
                            const Instruction &op,
                            bool partial,
                            llvm::Value *old_status) {
  if (!delay_slots_.contains(op.address)) { return; }
  auto *pending = load(64, delayed_target_slot);
  auto *slot = llvm::BasicBlock::Create(module_.getContext(), "delay.slot", function_);
  auto *ordinary = llvm::BasicBlock::Create(module_.getContext(), "delay.none", function_);
  builder_.CreateCondBr(builder_.CreateICmpNE(pending, builder_.getInt64(0)), slot, ordinary);
  builder_.SetInsertPoint(slot);
  auto retired = values;
  if (idle(op)) {
    // The pending branch blocks interrupt service even though this slot idles.
    credit(retired,
           builder_.getInt64(1),
           builder_.CreateAdd(builder_.getInt64(1), retired[extra_cycles_value]),
           partial);
    exit(retired, builder_.getInt32(op.address), NativeExit::sleeping);
    builder_.SetInsertPoint(ordinary);
    return;
  }
  if (branch(op)) {
    // An adjacent complementary delayed JUMP is suppressed on the taken path.
    retired[hazard_value] = builder_.getIntN(hazard_bits, 0);
    retire_pipeline(retired, {.stall = builder_.getInt64(0), .tag = builder_.getInt32(0)});
  }
  auto *address = builder_.CreateTrunc(pending, builder_.getInt32Ty());
  auto *target = builder_.CreateAnd(address, builder_.getInt32(maximum_pc));
  auto *reduced = builder_.CreateAnd(address, builder_.getInt32(delayed_reduced_return));
  auto *fetch = builder_.CreateTrunc(
      builder_.CreateLShr(pending, builder_.getInt64(delayed_fetch_shift)), builder_.getInt32Ty());
  const auto origin = delay_ends_.find(op.address);
  llvm::BasicBlock *last = nullptr;
  if (origin != delay_ends_.end()) {
    last = llvm::BasicBlock::Create(module_.getContext(), "delay.last", function_);
    auto *first = llvm::BasicBlock::Create(module_.getContext(), "delay.first", function_);
    auto *phase = builder_.CreateAnd(address, builder_.getInt32(before_second_delay_slot));
    builder_.CreateCondBr(builder_.CreateICmpNE(phase, builder_.getInt32(0)), last, first);
    builder_.SetInsertPoint(first);
  }
  auto first_values = retired;
  credit(first_values,
         builder_.getInt64(1),
         builder_.CreateAdd(builder_.getInt64(1), retired[extra_cycles_value]),
         partial);
  const auto first_origin = delay_starts_.find(op.address);
  llvm::Value *first_fetch = nullptr;
  if (first_origin != delay_starts_.end() &&
      jump_refills_.contains(first_origin->second->address)) {
    first_fetch = jump_fetch(
        first_values, target, *first_origin->second, fetch, {.clock = 1, .clocks_retired = 2});
  }
  auto *next_slot = pack_delayed_target(target, before_second_delay_slot, first_fetch);
  store(builder_.CreateOr(next_slot, builder_.CreateZExt(reduced, builder_.getInt64Ty())),
        delayed_target_slot);
  finish(first_values, next_pc(op), partial);
  if (last != nullptr) {
    builder_.SetInsertPoint(last);
    store(builder_.getInt64(0), delayed_target_slot);
    retired[hazard_value] = builder_.getIntN(hazard_bits, 0);
    // One refill cycle follows the second slot. It also ages the DAG dependency.
    retire_pipeline(retired, {.stall = builder_.getInt64(0), .tag = builder_.getInt32(0)});
    credit(retired,
           builder_.getInt64(1),
           builder_.CreateAdd(builder_.getInt64(2), retired[extra_cycles_value]),
           partial);
    if (jump_refills_.contains(origin->second->address)) {
      auto *next_fetch = jump_fetch(retired,
                                    target,
                                    *origin->second,
                                    fetch,
                                    {.clock = 2, .clocks_retired = 4, .status = old_status});
      (void)jump_fetch(retired,
                       target,
                       *origin->second,
                       next_fetch,
                       {.clock = 3, .clocks_retired = 4, .status = retired[status_value]});
    }
    const auto destination = mode_write_jump_target(op);
    if (return_reenters_loop(*origin->second) && !interrupt_return(*origin->second) &&
        origin->second->type == return_branch_type) {
      leave_reduced_interrupt(
          retired, {.address = target, .reduced_interrupt = builder_.CreateIsNotNull(reduced)});
    }
    if (destination && (unit_.mask & supported_mode_data_bits) != 0) {
      // The refill clock after the last slot also ages its MODE1 write.
      finish_mode_write(retired, *destination, partial);
    } else {
      redirect(retired, *origin->second, target, partial);
    }
  }
  builder_.SetInsertPoint(ordinary);
}

bool Lowering::delay_boundary(std::uint32_t pc) const {
  return delay_slots_.contains(pc) || delays_.contains(pc);
}

bool Lowering::sequencer_boundary(std::uint32_t pc) const {
  return delay_boundary(pc) || loop_setups_.contains(pc) || loop_fetches_.contains(pc) ||
         loop_tests_.contains(pc) || hardware_ends_.contains(pc) || hardware_grants_.contains(pc) ||
         short_bodies_.contains(pc) || short_successors_.contains(pc) || aborts_.contains(pc) ||
         overlapping_fetches_.contains(pc) || jump_refills_.contains(pc) || not_lce_.contains(pc) ||
         clock_reads_.contains(pc) || pipeline_address_reads_.contains(pc) ||
         loop_address_edits_.contains(pc) || timed_control_writes_.contains(pc) ||
         std::ranges::contains(variant_.owner_boundaries, pc);
}

void Lowering::guard_pipeline_address(const Values &values, const Instruction &op, bool partial) {
  auto *pending = load(64, delayed_target_slot);
  auto *redirect = builder_.CreateIsNotNull(pending);
  if (const auto supported = delayed_pipeline_read(op, data_source_register(op))) {
    redirect = builder_.CreateAnd(
        redirect, builder_.CreateICmpNE(pending, builder_.getInt64(supported->pending)));
  }
  auto *occupied =
      builder_.CreateOr(redirect, builder_.CreateIsNotNull(load(8, loop_address_depth_slot)));
  for (auto *pending : {load(64, loop_refill_slot),
                        load(64, return_loop_tail_slot),
                        load(64, short_counted_tail_slot),
                        load(64, short_parent_tail_slot),
                        short_word(short_remaining),
                        short_word(short_parent_remaining),
                        short_word(short_addresses)}) {
    occupied = builder_.CreateOr(occupied, builder_.CreateIsNotNull(pending));
  }
  for (std::size_t index = 0; index < loop_stack_capacity; ++index) {
    auto *tail = builder_.CreateIsNotNull(load(64, counted_tail_slot + index));
    occupied = builder_.CreateOr(occupied, tail);
  }
  llvm::Value *selected = builder_.getTrue();
  if (op.type == register_move_type || conditional_memory(op)) {
    selected = builder_.CreateOrReduce(condition(values, op));
  }
  auto *allowed = builder_.CreateNot(builder_.CreateAnd(occupied, selected));
  if (compact_fetch_store(op)) {
    const auto move = memory_move(op);
    auto *index = values[index_value + move.index];
    auto *delta = move.modifier ? values[modifier_value + *move.modifier]
                                : builder_.getInt32(move.address_operand);
    auto *address = effective_address(move, index, delta);
    auto *offset = builder_.CreateSub(address, builder_.getInt32(internal_pipeline_first));
    const auto lanes = simd_memory_pair(move, context_) ? 2U : 1U;
    auto *in_sram = builder_.CreateICmpULE(
        offset, builder_.getInt32(internal_pipeline_end - internal_pipeline_first - lanes));
    auto *qualified =
        builder_.CreateAnd(in_sram, builder_.CreateIsNull(pipeline_stall(values, op)));
    allowed =
        builder_.CreateAnd(allowed, builder_.CreateOr(builder_.CreateNot(selected), qualified));
  }
  if (uncached_pipeline_store(op)) {
    const auto move = memory_move(op);
    auto *disabled = builder_.CreateAnd(load(32, cache_allocation_controls_slot),
                                        builder_.getInt32(cache_disable));
    auto *qualified = builder_.CreateAnd(builder_.CreateIsNotNull(disabled),
                                         builder_.CreateIsNull(pipeline_stall(values, op)));
    if (move.addressing != MemoryAddressing::absolute) {
      const auto internal = [&](llvm::Value *address) {
        auto *offset = builder_.CreateSub(address, builder_.getInt32(internal_pipeline_first));
        return builder_.CreateICmpULT(
            offset, builder_.getInt32(internal_pipeline_end - internal_pipeline_first));
      };
      auto *index = values[index_value + move.index];
      auto *delta = move.modifier ? values[modifier_value + *move.modifier]
                                  : builder_.getInt32(move.address_operand);
      auto *address = effective_address(move, index, delta);
      qualified = builder_.CreateAnd(qualified, internal(address));
      if (move.addressing == MemoryAddressing::indexed_offset) {
        qualified = builder_.CreateAnd(qualified, internal(index));
      }
    }
    auto *linear = builder_.CreateAnd(qualified, builder_.CreateIsNull(pending));
    // The PM address stage arbitrates the fetch even for an untaken predicate.
    allowed = builder_.CreateAnd(builder_.CreateNot(occupied), linear);
  }
  instruction_guard(values, op, allowed, partial, NativeExit::unsupported_pipeline_address);
}

void Lowering::guard_native_instruction(Values &values, const Instruction &op, bool partial) {
  std::uint64_t mask{};
  if (std::ranges::contains(variant_.owner_boundaries, op.address)) {
    mask |= declared_owner_boundary;
  }
  if (owner_io_boundaries_ && timed_control_writes_.contains(op.address)) {
    // A constant ALUSAT/PEYEN edit cannot change interrupt eligibility or
    // delayed multiplier/rounding decode. The regular MODE1 path still
    // checks the successor, publishes the effect and switches contexts.
    constexpr auto arithmetic = saturation_mode | simd_mode;
    const bool local =
        writes_mode_bits(op) && (static_cast<std::uint32_t>(op.word) & ~arithmetic) == 0;
    mask |= local ? arithmetic_owner_boundary : control_owner_boundary;
  }
  if (mask != 0) {
    auto *slot = builder_.CreateGEP(builder_.getInt64Ty(),
                                    function_->getArg(unit_controls),
                                    builder_.getInt64(owner_boundary_mask));
    auto *state = builder_.CreateLoad(builder_.getInt64Ty(), slot);
    auto *allowed = builder_.CreateIsNull(builder_.CreateAnd(state, mask));
    instruction_guard(values, op, allowed, partial, NativeExit::owner_io);
  }
  guard_deferred_loop(values, op, partial);
  guard_fifo(values, op, partial);
  if (pipeline_address_reads_.contains(op.address)) { guard_pipeline_address(values, op, partial); }
}

void Lowering::plan_hardware_loops(const LoopMap &shapes) {
  for (const auto &op : instructions_) {
    if (loop_setup(op)) { loop_setups_.insert(op.address); }
    if (reads_emuclk(op)) { clock_reads_.insert(op.address); }
    if (pipeline_address_register(data_source_register(op))) {
      pipeline_address_reads_.insert(op.address);
    }
    if (op.instruction_set == InstructionSet::isa && loop_address_writes_ && not_lce_.empty() &&
        edits_loop_address(op) && !delay_boundary(op.address)) {
      loop_address_edits_.insert(op.address);
    }
  }
  const auto sample_site = [this](std::uint32_t pc, std::uint32_t successor) {
    // An explicitly prepared return entry may exclude the preceding CALL.
    return addresses_.contains(pc) || addresses_.contains(successor);
  };
  for (const auto &[end, shape] : shapes) {
    if (shape.short_body()) {
      plan_short_body(shape);
      continue;
    }
    if (addresses_.contains(end)) { hardware_ends_.emplace(end, shape); }
    const auto fetch = shape.fetch_pc();
    if (sample_site(fetch, shape.before_end(loop_fetch_distance - 1))) {
      loop_fetches_.emplace(fetch, shape);
    }
    const auto test = shape.condition_pc();
    if (shape.arithmetic() && sample_site(test, (test + shape.address_units) & maximum_pc)) {
      loop_tests_.emplace(test, shape);
    }
  }
  plan_overlapping_loop_fetches(shapes);
  plan_jump_refills();
}

bool Lowering::prepared_jump_target(const Instruction &op, std::uint32_t target) const {
  if (!indirect_branch(op)) { return target == branch_target(op); }
  return declared_entry(variant_, target);
}

void Lowering::plan_jump_refills() {
  if (jump_ends_.empty()) { return; }
  for (const auto &op : instructions_) {
    const auto site = jump_ends_.find(op.address);
    if (site == jump_ends_.end()) { continue; }
    JumpRefill refill;
    for (const auto end : site->second) {
      bool reaches_end = false;
      for (unsigned distance = 0; distance < loop_fetch_distance; ++distance) {
        const auto target = (end - distance) & maximum_pc;
        if (!prepared_jump_target(op, target)) { continue; }
        refill.targets.insert(target);
        reaches_end = true;
      }
      if (reaches_end) { refill.shapes.push_back(loop_shapes_.at(end)); }
    }
    if (!refill.shapes.empty()) { jump_refills_.emplace(op.address, std::move(refill)); }
  }
}

void Lowering::plan_short_body(const LoopShape &shape) {
  for (unsigned i = 0; i < shape.length; ++i) {
    const auto pc = (shape.start + i * shape.address_units) & maximum_pc;
    if (!addresses_.contains(pc)) { continue; }
    const auto [site, inserted] = short_bodies_.try_emplace(pc, shape);
    if (!inserted && shape.length < site->second.length) { site->second = shape; }
  }
  if (shape.length == loop_fetch_distance || shape.short_visa_tail) {
    short_successors_.insert((shape.end + shape.address_units) & maximum_pc);
  }
}

void Lowering::plan_overlapping_loop_fetches(const LoopMap &shapes) {
  for (const auto &[end, child] : shapes) {
    if (!child.arithmetic() && !child.short_body()) { continue; }
    // A given child appends the candidate fetches in refill clock order.
    // Events for other children are gated by the active refill identity.
    for (unsigned gap = 1; gap <= loop_fetch_distance; ++gap) {
      const auto parent = shapes.find((end + gap) & maximum_pc);
      if (parent == shapes.end()) { continue; }
      if (!parent->second.short_body() && overlapping_short_tail(child, parent->second)) {
        short_parents_[end].push_back(parent->second);
      }
      if (!overlapping_refill(child, parent->second)) { continue; }
      const auto pc = (end - (gap == 1 ? 1U : 0U)) & maximum_pc;
      if (!addresses_.contains(pc) && !addresses_.contains((pc + 1) & maximum_pc)) { continue; }
      overlapping_fetches_[pc].push_back({.child_end = end, .parent = parent->second});
      shifted_fetches_.insert(parent->first);
    }
  }
}

void Lowering::stack_control_instruction(Values &values,
                                         const Instruction &op,
                                         bool partial,
                                         llvm::Value *stall) {
  const auto loop = explicit_loop_stack_operation(op)
                        ? guard_explicit_loop_stack(values, op, partial)
                        : LoopStackMove{};
  const bool push_pc_frame = pushes_pc(op);
  if (push_pc_frame) { guard_explicit_pc_push(values, op, partial); }
  auto *pc = pops_pc(op) ? guard_explicit_pc_pop(values, op, partial, loop.releases_pc) : nullptr;
  if (status_stack_operation(op)) { status_stack_instruction(values, op, partial, stall); }
  if (loop.depth != nullptr) {
    move_loop_stack(values, loop.depth, (op.word & push_loop_bit) != 0);
  }
  if (push_pc_frame) {
    push_pc(values, builder_.getInt32(next_pc(op)));
  } else if (pc != nullptr) {
    values[pc_stack_depth_value] = builder_.CreateSub(pc, builder_.getInt32(1));
    stack_status(values);
  }
}

Lowering::ActiveLoopPop Lowering::qualified_active_loop_pop(const Values &values,
                                                            const Instruction &op,
                                                            llvm::Value *depth) {
  const ActiveLoopPop refused{.single = builder_.getFalse(), .nested = builder_.getFalse()};
  const bool together = paired_active_loop_pop(op.word);
  const bool visa = op.instruction_set == InstructionSet::visa;
  if (visa ? !together || op.bits != full_instruction_bits
           : !together && op.word != pop_loop_word) {
    return refused;
  }
  if (!together) {
    const auto next = addresses_.find(next_pc(op));
    if (next == addresses_.end() || instructions_[next->second].word != pop_pc_word) {
      return refused;
    }
  }
  llvm::Value *single = builder_.getFalse();
  llvm::Value *nested = builder_.getFalse();
  for (const auto &shape : loop_shapes_ | std::views::values) {
    const auto offset = (op.address - shape.start) & maximum_pc;
    const auto fetch = (shape.fetch_pc() - shape.start) & maximum_pc;
    if (!shape.counted() || shape.short_body() || shape.deferred || (!visa && shape.fetch_sample) ||
        shape.address_units != fetch_address_units(op.instruction_set) ||
        !shape.contains(op.address) || offset >= fetch) {
      continue;
    }
    auto *active = active_loop(values, shape).matches;
    single = builder_.CreateOr(single, active);
    if (!visa && op.word != pop_all_frames_word && (op.word & flush_cache_bit) == 0) {
      nested = builder_.CreateOr(
          nested, builder_.CreateAnd(active, nested_loop_pop(values, shape, next_pc(op))));
    }
  }
  if (together) {
    single = builder_.CreateAnd(
        single, builder_.CreateICmpEQ(values[pc_stack_depth_value], builder_.getInt32(1)));
  }
  return {.single = builder_.CreateAnd(builder_.CreateICmpEQ(depth, builder_.getInt32(1)), single),
          .nested = builder_.CreateAnd(builder_.CreateICmpEQ(depth, builder_.getInt32(2)), nested)};
}

llvm::Value *
Lowering::nested_loop_pop(const Values &values, const LoopShape &inner, std::uint32_t pc) {
  if (inner.end < inner.start) { return builder_.getFalse(); }
  const auto parent = std::ranges::find_if(loop_shapes_, [&](const auto &pair) {
    const auto &shape = pair.second;
    // The paired frame retirement or separate PC pop precedes the parent's Fetch1.
    return shape.counted() && !shape.short_body() && !shape.deferred && !shape.fetch_sample &&
           shape.start < inner.start && inner.start <= pc && pc < shape.fetch_pc() &&
           inner.end < shape.end && shape.contains(pc);
  });
  if (parent == loop_shapes_.end()) { return builder_.getFalse(); }
  auto *slot = builder_.getInt32(0);
  auto *frame = builder_.CreateLoad(builder_.getInt32Ty(), loop_cell(loop_frames_slot, slot));
  auto *address = builder_.CreateLoad(builder_.getInt32Ty(), loop_cell(loop_address_slot, slot));
  auto *start = builder_.CreateLoad(builder_.getInt32Ty(), stack_cell(slot));
  auto *two_pc_cells = builder_.CreateICmpEQ(values[pc_stack_depth_value], builder_.getInt32(2));
  auto *matches = builder_.CreateICmpEQ(frame, builder_.getInt32(loop_frame_live));
  matches = builder_.CreateAnd(matches, two_pc_cells);
  matches = builder_.CreateAnd(
      matches, builder_.CreateICmpEQ(address, builder_.getInt32(parent->second.address_word())));
  return builder_.CreateAnd(matches,
                            builder_.CreateICmpEQ(start, builder_.getInt32(parent->second.start)));
}

Lowering::LoopStackMove
Lowering::guard_explicit_loop_stack(const Values &values, const Instruction &op, bool partial) {
  const bool push = (op.word & push_loop_bit) != 0;
  auto *address_depth = load(8, loop_address_depth_slot);
  auto *counter_depth = load(8, loop_counter_depth_slot);
  auto *synchronized = builder_.CreateICmpEQ(address_depth, counter_depth);
  auto *depth = builder_.CreateZExt(address_depth, builder_.getInt32Ty());
  auto *valid_depth = push ? builder_.CreateICmpULT(depth, builder_.getInt32(loop_stack_capacity))
                           : builder_.CreateIsNotNull(depth);
  // The active top frame must still precede Fetch1. A paired pop releases
  // precisely this frame's PC cell on the same instruction.
  const auto active_pop = qualified_active_loop_pop(values, op, depth);
  llvm::Value *quiet = builder_.getTrue();
  for (auto *pending : {load(64, delayed_target_slot),
                        load(64, loop_refill_slot),
                        load(32, loop_retarget_slot),
                        load(64, return_loop_tail_slot),
                        load(64, short_counted_tail_slot),
                        load(64, short_parent_tail_slot),
                        short_word(short_remaining),
                        short_word(short_parent_remaining),
                        short_word(short_addresses)}) {
    quiet = builder_.CreateAnd(quiet, builder_.CreateIsNull(pending));
  }
  for (std::uint32_t index = 0; index < loop_stack_capacity; ++index) {
    auto *frame = builder_.CreateLoad(builder_.getInt32Ty(),
                                      loop_cell(loop_frames_slot, builder_.getInt32(index)));
    auto *clear_frame = builder_.CreateIsNull(frame);
    if (index == 0) { clear_frame = builder_.CreateOr(clear_frame, active_pop.single); }
    if (index < 2) { clear_frame = builder_.CreateOr(clear_frame, active_pop.nested); }
    auto *clear_tail = builder_.CreateIsNull(load(64, counted_tail_slot + index));
    quiet = builder_.CreateAnd(quiet, builder_.CreateAnd(clear_frame, clear_tail));
  }
  instruction_guard(values,
                    op,
                    builder_.CreateAnd(synchronized, builder_.CreateAnd(valid_depth, quiet)),
                    partial,
                    NativeExit::unsupported_loop_stack);
  auto *releases_pc = paired_active_loop_pop(op.word)
                          ? builder_.CreateOr(active_pop.single, active_pop.nested)
                          : nullptr;
  return {.depth = depth, .releases_pc = releases_pc};
}

void Lowering::move_loop_stack(Values &values, llvm::Value *depth, bool push) {
  auto *next = push ? builder_.CreateAdd(depth, builder_.getInt32(1))
                    : builder_.CreateSub(depth, builder_.getInt32(1));
  auto *raw = builder_.CreateTrunc(next, builder_.getInt8Ty());
  store(raw, loop_address_depth_slot);
  store(raw, loop_counter_depth_slot);
  builder_.CreateStore(builder_.getInt32(0), loop_cell(loop_frames_slot, push ? depth : next));
  loop_status(values, next);
}

void Lowering::loop_push(Values &values, const Instruction &op, bool partial) {
  auto *depth = builder_.CreateZExt(load(8, loop_address_depth_slot), builder_.getInt32Ty());
  auto *counter_depth =
      builder_.CreateZExt(load(8, loop_counter_depth_slot), builder_.getInt32Ty());
  auto *pc_depth = values[pc_stack_depth_value];
  const auto shape = planned_loop_shape(op, loop_shapes_);
  auto *room = builder_.CreateAnd(
      builder_.CreateICmpULT(depth, builder_.getInt32(loop_stack_capacity)),
      builder_.CreateICmpULT(pc_depth, builder_.getInt32(Registers::pc_stack_capacity)));
  if (shape.deferred) { room = builder_.CreateAnd(room, builder_.CreateIsNull(depth)); }
  const auto parent = short_nested_.find(shape.end);
  llvm::Value *parent_active = nullptr;
  if (shape.short_body()) {
    auto *left = short_word(short_remaining);
    auto *available = builder_.CreateICmpEQ(left, builder_.getInt64(0));
    if (parent != short_nested_.end()) {
      parent_active = short_active(parent->second, left);
      auto *free = builder_.CreateICmpEQ(short_word(short_parent_remaining), builder_.getInt64(0));
      available = builder_.CreateOr(available, builder_.CreateAnd(parent_active, free));
    }
    room = builder_.CreateAnd(room, available);
  }
  instruction_guard(values,
                    op,
                    builder_.CreateAnd(room, builder_.CreateICmpEQ(depth, counter_depth)),
                    partial,
                    NativeExit::unsupported_loop_stack);
  if (parent_active != nullptr) {
    suspend_short_parent(values, op, parent->second, shape.length + 1, parent_active);
    depth = builder_.CreateZExt(load(8, loop_address_depth_slot), builder_.getInt32Ty());
    pc_depth = values[pc_stack_depth_value];
  }
  auto *count = load(32, lcntr_slot);
  if (op.type == counted_loop_type) {
    if (register_count(op)) {
      auto *raw = builder_.CreateExtractElement(read_register(values, op, count_register(op)),
                                                builder_.getInt32(0));
      count = builder_.CreateTrunc(builder_.CreateLShr(raw, builder_.getInt64(raw_extension_bits)),
                                   builder_.getInt32Ty());
    } else {
      count = builder_.getInt32(static_cast<std::uint16_t>(op.word >> immediate_count_shift));
    }
    store(count, lcntr_slot);
  }
  if (shape.short_body()) { setup_short_loop(shape, count); }
  builder_.CreateStore(builder_.getInt32(shape.address_word()),
                       loop_cell(loop_address_slot, depth));
  builder_.CreateStore(count, loop_cell(loop_counter_slot, depth));
  const auto flags = shape.deferred ? loop_frame_live | loop_frame_deferred : loop_frame_live;
  auto *metadata = builder_.CreateOr(pc_depth, builder_.getInt32(flags));
  builder_.CreateStore(metadata, loop_cell(loop_frames_slot, depth));
  auto *next_depth = builder_.CreateAdd(depth, builder_.getInt32(1));
  auto *raw_depth = builder_.CreateTrunc(next_depth, builder_.getInt8Ty());
  store(raw_depth, loop_address_depth_slot);
  store(raw_depth, loop_counter_depth_slot);
  push_pc(values, builder_.getInt32(shape.start));
  loop_status(values, next_depth);
}

bool Lowering::delayed_idle_jump(const Instruction &op) const {
  if (op.instruction_set != InstructionSet::isa || op.type != direct_branch_type || !delayed(op) ||
      !jump_instruction(op) || loop_abort(op) || branch_condition(op) != true_condition) {
    return false;
  }
  const auto slot = addresses_.find(next_pc(op));
  return slot != addresses_.end() && idle(instructions_[slot->second]);
}

void Lowering::guard_deferred_loop(const Values &values, const Instruction &op, bool partial) {
  if (!deferred_loops_) { return; }
  auto *depth = builder_.CreateZExt(load(8, loop_address_depth_slot), builder_.getInt32Ty());
  auto *metadata = stack_top(depth, loop_frames_slot, builder_.getInt32(0));
  auto *deferred = builder_.CreateIsNotNull(
      builder_.CreateAnd(metadata, builder_.getInt32(loop_frame_deferred)));
  llvm::Value *unsafe = builder_.getTrue();
  if (delayed_idle_jump(op)) {
    const auto target = branch_target(op);
    auto *pc_depth = values[pc_stack_depth_value];
    auto *start = stack_top(pc_depth, stack_slot, builder_.getInt32(0));
    auto *address = stack_top(depth, loop_address_slot, builder_.getInt32(0));
    auto *owns_top = builder_.CreateICmpEQ(
        builder_.CreateAdd(builder_.CreateAnd(metadata, builder_.getInt32(loop_pc_index_mask)),
                           builder_.getInt32(1)),
        pc_depth);
    auto *at_start = builder_.CreateICmpEQ(start, builder_.getInt32(target));
    constexpr std::uint32_t loop_type_mask = 7U << loop_type_shift;
    auto *end_and_type =
        builder_.CreateAnd(address, builder_.getInt32(maximum_pc | loop_type_mask));
    auto *arithmetic_pair = builder_.CreateICmpEQ(end_and_type, builder_.getInt32(target + 1));
    unsafe = builder_.CreateNot(
        builder_.CreateAnd(owns_top, builder_.CreateAnd(at_start, arithmetic_pair)));
  } else if (!branch(op) && !loop_setup(op)) {
    auto *address = stack_top(depth, loop_address_slot, builder_.getInt32(0));
    auto *distance = builder_.CreateAnd(builder_.CreateSub(address, builder_.getInt32(op.address)),
                                        builder_.getInt32(maximum_pc));
    unsafe = builder_.CreateICmpULE(
        distance, builder_.getInt32(loop_fetch_distance * fetch_address_units(op.instruction_set)));
  }
  instruction_guard(values,
                    op,
                    builder_.CreateNot(builder_.CreateAnd(deferred, unsafe)),
                    partial,
                    NativeExit::unsupported_deferred_loop);
}

void Lowering::suspend_short_parent(Values &values,
                                    const Instruction &op,
                                    const LoopShape &parent,
                                    unsigned words,
                                    llvm::Value *active) {
  auto next = node("short.child.enter");
  auto *suspend = llvm::BasicBlock::Create(module_.getContext(), "short.parent.suspend", function_);
  next.incoming(values, builder_.GetInsertBlock());
  builder_.CreateCondBr(active, suspend, next.block);
  builder_.SetInsertPoint(suspend);
  auto *descriptor = short_word(short_descriptor);
  auto *left = short_word(short_remaining);
  if (parent.counted()) {
    short_loop_counter(values, op.address, parent, descriptor);
    left = builder_.CreateSub(left, builder_.getInt64(words));
  }
  if (parent.length == loop_fetch_distance) {
    auto *startup = short_flag(descriptor, short_startup);
    values[extra_cycles_value] = builder_.CreateAdd(
        values[extra_cycles_value], builder_.CreateZExt(startup, builder_.getInt64Ty()));
    auto *history = values[dag_history_value];
    auto *older = builder_.CreateAnd(builder_.CreateShl(history, builder_.getInt32(8)),
                                     builder_.getInt32(history_older_mask));
    values[dag_history_value] = builder_.CreateSelect(startup, older, history);
  }
  write_short(short_parent_remaining, left);
  write_short(short_parent_descriptor,
              builder_.CreateAnd(descriptor, builder_.getInt64(~short_startup)));
  jump(next, values);
  builder_.SetInsertPoint(next.block);
  values = next.values();
}

void Lowering::resume_short_parent(Values &values,
                                   const LoopShape &child,
                                   const LoopShape &parent,
                                   llvm::Value *done) {
  auto *left = short_word(short_parent_remaining);
  auto *resume = llvm::BasicBlock::Create(module_.getContext(), "short.parent.resume", function_);
  auto next = node("short.child.leave");
  next.incoming(values, builder_.GetInsertBlock());
  auto *ready = builder_.CreateICmpNE(left, builder_.getInt64(0));
  if (done != nullptr) { ready = builder_.CreateAnd(ready, done); }
  builder_.CreateCondBr(ready, resume, next.block);
  builder_.SetInsertPoint(resume);
  auto *descriptor = short_word(short_parent_descriptor);
  if (parent.counted()) { short_loop_counter(values, child.end, parent, descriptor, true); }
  write_short(short_remaining, left);
  write_short(short_descriptor, descriptor);
  write_short(short_parent_remaining, builder_.getInt64(0));
  llvm::Value *progress = builder_.getInt64(0);
  if (short_parents_.contains(child.end)) {
    const auto gap = (parent.end - child.end) & maximum_pc;
    progress = builder_.CreateBinaryIntrinsic(
        llvm::Intrinsic::usub_sat, short_word(short_fetch_progress), builder_.getInt64(gap));
  }
  write_short(short_fetch_progress, progress);
  jump(next, values);
  builder_.SetInsertPoint(next.block);
  values = next.values();
}

llvm::Value *Lowering::short_flag(llvm::Value *descriptor, std::uint64_t mask) {
  return builder_.CreateICmpNE(builder_.CreateAnd(descriptor, builder_.getInt64(mask)),
                               builder_.getInt64(0));
}

llvm::Value *Lowering::short_active(const LoopShape &shape, llvm::Value *left) {
  auto *end = builder_.CreateAnd(short_word(short_descriptor), builder_.getInt64(maximum_pc));
  return builder_.CreateAnd(builder_.CreateICmpNE(left, builder_.getInt64(0)),
                            builder_.CreateICmpEQ(end, builder_.getInt64(shape.end)));
}

void Lowering::write_short_addresses(ShortLookahead addresses, llvm::Value *live) {
  auto *packed = builder_.CreateOr(
      builder_.CreateAnd(addresses.fetch, builder_.getInt64(maximum_pc)),
      builder_.CreateShl(builder_.CreateAnd(addresses.decode, builder_.getInt64(maximum_pc)),
                         builder_.getInt64(short_decode_shift)));
  write_short(
      short_addresses,
      builder_.CreateSelect(live,
                            builder_.CreateOr(packed, builder_.getInt64(short_addresses_live)),
                            builder_.getInt64(0)));
}

void Lowering::setup_short_loop(const LoopShape &shape, llvm::Value *count) {
  // The startup states hold or substitute prefetched words for the short bodies.
  constexpr std::array fetch_offsets{0U, 1U, 1U, 3U};
  constexpr std::array decode_offsets{0U, 1U, 2U, 1U};
  const auto index = shape.length - 1;
  llvm::Value *remaining = builder_.getInt64(short_unbounded);
  llvm::Value *descriptor = builder_.getInt64(shape.end | short_startup);
  if (shape.counted()) {
    auto *zero = builder_.CreateICmpEQ(count, builder_.getInt32(0));
    auto *iterations = builder_.CreateSelect(
        zero, builder_.getInt64(unsigned_limit), builder_.CreateZExt(count, builder_.getInt64Ty()));
    remaining = builder_.CreateMul(iterations, builder_.getInt64(shape.length));
    auto *compact = builder_.CreateAnd(
        builder_.CreateNot(zero),
        builder_.CreateICmpULT(count, builder_.getInt32(shape.short_threshold())));
    descriptor = builder_.CreateOr(descriptor,
                                   builder_.CreateSelect(compact,
                                                         builder_.getInt64(short_compact_count),
                                                         builder_.getInt64(0)));
  }
  write_short(short_remaining, remaining);
  write_short(short_descriptor, descriptor);
  write_short(short_fetch_progress, builder_.getInt64(0));
  write_short_addresses(
      {.fetch = builder_.getInt64(shape.start + (fetch_offsets[index] * shape.address_units)),
       .decode = builder_.getInt64(shape.start + (decode_offsets[index] * shape.address_units))},
      builder_.getTrue());
}

void Lowering::short_loop_counter(Values &values,
                                  std::uint32_t pc,
                                  const LoopShape &shape,
                                  llvm::Value *descriptor,
                                  bool after_credit) {
  const auto frame = active_loop(values, shape);
  auto *startup = short_flag(descriptor, short_startup);
  auto *compact = short_flag(descriptor, short_compact_count);
  const auto second = (shape.start + shape.address_units) & maximum_pc;
  if (shape.length == 3) { startup = builder_.CreateAnd(startup, builder_.CreateNot(compact)); }
  // Once started, Fetch1 encounters the end when E executes (lengths 1/2/4),
  // or when the second word executes (length 3). The startup can count a
  // held end word before the ordinary rolling window is established.
  const bool steady_fetch = pc == (shape.length == 3 ? second : shape.end);
  auto *attempts = builder_.CreateAdd(builder_.getInt32(steady_fetch ? 1 : 0),
                                      builder_.CreateZExt(startup, builder_.getInt32Ty()));
  auto *consider = llvm::BasicBlock::Create(module_.getContext(), "short.fetch.end", function_);
  auto next = node("short.fetch.continue");
  next.incoming(values, builder_.GetInsertBlock());
  builder_.CreateCondBr(
      builder_.CreateAnd(frame.matches, builder_.CreateICmpNE(attempts, builder_.getInt32(0))),
      consider,
      next.block);
  builder_.SetInsertPoint(consider);
  auto *cell = loop_cell(loop_counter_slot, frame.index);
  auto *current = builder_.CreateLoad(builder_.getInt32Ty(), cell);
  auto *threshold = builder_.CreateSelect(
      compact, builder_.getInt32(1), builder_.getInt32(shape.short_threshold()));
  auto *terminate = builder_.CreateICmpULT(builder_.CreateSub(current, threshold), attempts);
  auto *updated = builder_.CreateSelect(terminate,
                                        builder_.CreateSub(threshold, builder_.getInt32(1)),
                                        builder_.CreateSub(current, attempts));
  builder_.CreateStore(updated, cell);
  auto *pop = llvm::BasicBlock::Create(module_.getContext(), "short.fetch.pop", function_);
  next.incoming(values, builder_.GetInsertBlock());
  builder_.CreateCondBr(terminate, pop, next.block);
  builder_.SetInsertPoint(pop);
  loop_pop(values, frame);
  if (!variant_.interrupt_vectors.empty() && shape.length < loop_fetch_distance) {
    // In the startup of a one-word DO the held fetch can sample twice.
    // If the first decrement reaches the threshold, expiry is on the bubble.
    auto *late_sample =
        steady_fetch && !after_credit
            ? builder_.CreateAnd(startup, builder_.CreateICmpUGT(current, threshold))
            : builder_.getFalse();
    block_interrupt_after_loop_sample(values,
                                      short_sample_shadow(values, late_sample, after_credit));
  }
  if (lce_endpoints_.contains(shape.end)) {
    llvm::Value *age = builder_.getInt64(1);
    if (shape.length != 3 && !after_credit) {
      // A held startup fetch ages through its entry bubble.
      age = builder_.CreateAdd(age, builder_.CreateZExt(startup, builder_.getInt64Ty()));
    }
    save_counted_tail(shape, age, after_credit);
  }
  jump(next, values);
  builder_.SetInsertPoint(next.block);
  values = next.values();
}

llvm::Value *Lowering::short_exit_descriptor(llvm::Value *descriptor,
                                             const Values &values,
                                             llvm::Value *previous_depth) {
  // A following CALL can be in Address when the sample pops the loop.
  auto *popped = builder_.CreateICmpNE(previous_depth, values[pc_stack_depth_value]);
  return builder_.CreateOr(
      descriptor,
      builder_.CreateSelect(popped, builder_.getInt64(short_call_exit), builder_.getInt64(0)));
}

llvm::Value *Lowering::short_words_after(llvm::Value *remaining, const LoopShape &shape) {
  auto *left = builder_.CreateSub(remaining, builder_.getInt64(1));
  if (shape.counted()) { return left; }
  auto *unbounded = builder_.CreateICmpEQ(remaining, builder_.getInt64(short_unbounded));
  return builder_.CreateSelect(unbounded, remaining, left);
}

llvm::Value *Lowering::short_loop_test(Values &values,
                                       const LoopShape &shape,
                                       ShortRetirement retirement,
                                       bool after_credit) {
  auto *left = retirement.left;
  auto *unbounded = builder_.CreateICmpEQ(left, builder_.getInt64(short_unbounded));
  auto before = values;
  before[status_value] = retirement.old_status;
  auto *satisfied = branch_taken(condition(before, shape.term));
  llvm::Value *late_sample = builder_.getFalse();
  if (shape.length == 1) {
    // The single-word loop samples on the startup bubble as well.
    auto *startup = short_flag(short_word(short_descriptor), short_startup);
    auto *bubble = builder_.CreateAnd(startup, branch_taken(condition(values, shape.term)));
    if (!variant_.interrupt_vectors.empty()) {
      late_sample = builder_.CreateAnd(bubble, builder_.CreateNot(satisfied));
    }
    satisfied = builder_.CreateOr(satisfied, bubble);
  }
  const auto frame = active_loop(values, shape);
  auto *done = builder_.CreateAnd(builder_.CreateAnd(frame.matches, unbounded), satisfied);
  auto *pop = llvm::BasicBlock::Create(module_.getContext(), "short.condition.pop", function_);
  auto next = node("short.condition.continue");
  next.incoming(values, builder_.GetInsertBlock());
  builder_.CreateCondBr(done, pop, next.block);
  builder_.SetInsertPoint(pop);
  loop_pop(values, frame);
  if (!variant_.interrupt_vectors.empty()) {
    block_interrupt_after_loop_sample(values,
                                      short_sample_shadow(values, late_sample, after_credit));
  }
  jump(next, values);
  builder_.SetInsertPoint(next.block);
  values = next.values();
  // The sample commits the rest of this pass and the documented extra passes.
  const auto current_suffix = shape.short_condition_suffix();
  return builder_.CreateSelect(
      done, builder_.getInt64(current_suffix + shape.short_condition_tail()), left);
}

llvm::Value *
Lowering::short_stage(const LoopShape &shape, std::uint32_t pc, llvm::Value *left, unsigned lag) {
  const auto stride = shape.address_units;
  const auto position = (((pc - shape.start) & maximum_pc) / stride) + 1;
  const auto body_pc = shape.start + (((position + lag) % shape.length) * stride);
  auto *following = builder_.CreateSub(builder_.getInt64(shape.end + ((1 + lag) * stride)),
                                       builder_.CreateMul(left, builder_.getInt64(stride)));
  if (shape.short_visa_tail) {
    for (unsigned offset = 0; offset <= lag; ++offset) {
      const auto address = shape.short_visa_tail->at(offset);
      if (address == ((shape.end + (offset + 1) * stride) & maximum_pc)) { continue; }
      following =
          builder_.CreateSelect(builder_.CreateICmpEQ(left, builder_.getInt64(lag - offset)),
                                builder_.getInt64(address),
                                following);
    }
  }
  return builder_.CreateSelect(
      builder_.CreateICmpUGT(left, builder_.getInt64(lag)), builder_.getInt64(body_pc), following);
}

Lowering::ShortLookahead Lowering::short_lookahead(std::uint32_t pc,
                                                   const LoopShape &shape,
                                                   llvm::Value *left,
                                                   bool saved_parent) {
  if (!shape.counted()) {
    auto *repeat = builder_.getInt64(short_unbounded);
    auto *fetch = short_stage(shape, pc, repeat, loop_fetch_distance);
    auto *decode = short_stage(shape, pc, repeat, loop_decode_distance);
    auto *redirect = builder_.CreateICmpULE(left, builder_.getInt64(loop_decode_distance));
    fetch =
        builder_.CreateSelect(redirect, short_stage(shape, pc, left, loop_decode_distance), fetch);
    if (shape.short_visa_tail) {
      // Once the two bubbles drain, both stages name complete successor
      // instructions. Their parcel addresses need not have the loop's stride.
      auto *done = builder_.CreateICmpEQ(left, builder_.getInt64(0));
      const auto &tail = *shape.short_visa_tail;
      fetch = builder_.CreateSelect(done, builder_.getInt64(tail[loop_fetch_distance]), fetch);
      decode = builder_.CreateSelect(done, builder_.getInt64(tail[loop_decode_distance]), decode);
    }
    return {.fetch = fetch, .decode = decode};
  }
  auto *descriptor = short_word(saved_parent ? short_parent_descriptor : short_descriptor);
  auto *fetch = short_stage(shape, pc, left, loop_fetch_distance);
  auto *decode =
      short_stage(shape, pc, left, shape.length == loop_fetch_distance ? 1U : loop_decode_distance);
  auto *startup = short_flag(descriptor, short_startup);
  auto *compact = short_flag(descriptor, short_compact_count);
  if (shape.length == 1) {
    auto *last = builder_.CreateICmpEQ(left, builder_.getInt64(1));
    auto *compact_fetch = builder_.CreateSelect(
        last, builder_.getInt64(shape.end + shape.address_units), builder_.getInt64(shape.start));
    fetch = builder_.CreateSelect(compact, compact_fetch, fetch);
    // A suppressed decode still names the held short-loop instruction.
    decode = builder_.CreateSelect(compact, builder_.getInt64(shape.start), decode);
  } else if (shape.length == 2) {
    auto *compact_fill = builder_.CreateAnd(startup, compact);
    decode = builder_.CreateSelect(compact_fill, builder_.getInt64(shape.end), decode);
    const auto following = shape.short_visa_tail ? (*shape.short_visa_tail)[1] : shape.end + 2;
    fetch = builder_.CreateSelect(compact_fill, builder_.getInt64(following), fetch);
  } else if (shape.length == 3) {
    auto *pending = compact;
    if (shape.short_visa_tail) {
      pending = builder_.CreateAnd(compact, builder_.CreateICmpNE(left, builder_.getInt64(0)));
    }
    auto *compact_fetch = builder_.CreateSelect(
        startup, builder_.getInt64(shape.end), builder_.getInt64(shape.end + shape.address_units));
    fetch = builder_.CreateSelect(pending, compact_fetch, fetch);
    decode = builder_.CreateSelect(pending, builder_.getInt64(shape.end), decode);
  }
  if (shape.length == 1 && shape.short_visa_tail) {
    auto *done = builder_.CreateICmpEQ(left, builder_.getInt64(0));
    const auto &tail = *shape.short_visa_tail;
    fetch = builder_.CreateSelect(done, builder_.getInt64(tail[loop_fetch_distance]), fetch);
    decode = builder_.CreateSelect(done, builder_.getInt64(tail[loop_decode_distance]), decode);
  }
  return {.fetch = fetch, .decode = decode};
}

void Lowering::short_loop_observation(Values &values,
                                      const Instruction &op,
                                      const LoopShape &shape,
                                      ShortRetirement retirement) {
  observe_short_fetches(
      values, shape, short_lookahead(op.address, shape, retirement.left), retirement, false);
}

void Lowering::observe_short_fetches(Values &values,
                                     const LoopShape &shape,
                                     ShortLookahead stages,
                                     ShortRetirement retirement,
                                     bool after_credit) {
  auto *live = builder_.CreateICmpNE(retirement.left, builder_.getInt64(0));
  const bool has_ancestors = short_parents_.contains(shape.end);
  if (has_ancestors) {
    stages.fetch = builder_.CreateSelect(
        live, stages.fetch, builder_.getInt64(shape.end + 1 + loop_fetch_distance));
  }
  const auto parent = short_nested_.find(shape.end);
  if (parent != short_nested_.end()) {
    auto *saved = builder_.CreateICmpNE(short_word(short_parent_remaining), builder_.getInt64(0));
    auto *resumes = builder_.CreateAnd(builder_.CreateNot(live), saved);
    stages = project_short_parent(stages, shape, parent->second, resumes);
    live = builder_.CreateOr(live, resumes);
  }
  if (has_ancestors) {
    stages = overlapping_short_fetches(values, shape, stages, retirement, after_credit);
  }
  if (shape.length == loop_fetch_distance || shape.short_visa_tail) { live = builder_.getTrue(); }
  write_short_addresses(stages, live);
}

Lowering::ShortLookahead Lowering::project_short_parent(ShortLookahead stages,
                                                        const LoopShape &child,
                                                        const LoopShape &parent,
                                                        llvm::Value *resumes) {
  const auto gap = (parent.end - child.end) & maximum_pc;
  auto *left = short_word(short_parent_remaining);
  auto *distance =
      builder_.CreateAnd(builder_.CreateSub(stages.fetch, builder_.getInt64(child.end)),
                         builder_.getInt64(maximum_pc));
  auto *wrap = builder_.CreateAnd(builder_.CreateICmpUGT(left, builder_.getInt64(gap)),
                                  builder_.CreateICmpUGT(distance, builder_.getInt64(gap)));
  wrap = builder_.CreateAnd(
      wrap, builder_.CreateICmpULE(distance, builder_.getInt64(loop_fetch_distance + 1)));
  const auto address_at = [&](llvm::Value *step) {
    auto *offset = builder_.CreateAdd(step, builder_.getInt64(parent.length - gap));
    auto *body = builder_.CreateAdd(builder_.getInt64(parent.start),
                                    builder_.CreateURem(offset, builder_.getInt64(parent.length)));
    auto *outside =
        builder_.CreateSub(builder_.CreateAdd(builder_.getInt64(parent.end + 1), step), left);
    return builder_.CreateSelect(builder_.CreateICmpULT(step, left), body, outside);
  };
  auto *index = builder_.CreateSub(distance, builder_.getInt64(1));
  auto *decode = builder_.CreateAnd(
      wrap, builder_.CreateICmpUGT(distance, builder_.getInt64(gap + loop_decode_distance)));
  auto *fetch = builder_.CreateSelect(wrap, address_at(index), stages.fetch);
  auto *decoded = builder_.CreateSelect(
      decode,
      address_at(builder_.CreateSub(index, builder_.getInt64(loop_decode_distance))),
      stages.decode);
  // At the handoff the restored buffer owns both visible addresses.
  const auto restored = short_lookahead(child.end, parent, left, true);
  const auto lag = parent.length == loop_fetch_distance ? 3U : loop_decode_distance;
  return {.fetch = builder_.CreateSelect(resumes, restored.fetch, fetch),
          .decode = builder_.CreateSelect(resumes, restored.decode, decoded),
          .decode_lag = builder_.CreateSelect(
              resumes, builder_.getInt64(lag), builder_.getInt64(loop_decode_distance))};
}

llvm::Value *Lowering::short_fetch_crossed(ShortFetchWindow window, unsigned offset) {
  auto *limit = builder_.getInt64(offset);
  return builder_.CreateAnd(builder_.CreateICmpULE(window.before, limit),
                            builder_.CreateICmpUGT(window.after, limit));
}

Lowering::ShortLookahead Lowering::redirect_short_parent(ShortLookahead stages,
                                                         const LoopShape &child,
                                                         const LoopShape &parent,
                                                         ShortFetchWindow window,
                                                         llvm::Value *selected) {
  const auto gap = (parent.end - child.end) & maximum_pc;
  auto *delta = builder_.CreateSub(window.after, builder_.getInt64(gap));
  auto *fetch = builder_.CreateAdd(builder_.getInt64(parent.start - 1), delta);
  if (parent.arithmetic()) {
    auto *terminating = refill_at(load(64, loop_refill_slot), parent.end);
    auto *following =
        builder_.CreateAdd(builder_.getInt64(parent.end - loop_decode_distance), delta);
    fetch = builder_.CreateSelect(terminating, following, fetch);
  }
  auto *decoder_redirected =
      builder_.CreateAnd(selected, builder_.CreateICmpUGT(delta, window.decode_lag));
  auto *decode = builder_.CreateSub(builder_.CreateAdd(builder_.getInt64(parent.start - 1), delta),
                                    window.decode_lag);
  return {.fetch = builder_.CreateSelect(selected, fetch, stages.fetch),
          .decode = builder_.CreateSelect(decoder_redirected, decode, stages.decode)};
}

Lowering::ShortLookahead Lowering::overlapping_short_fetches(Values &values,
                                                             const LoopShape &shape,
                                                             ShortLookahead stages,
                                                             ShortRetirement retirement,
                                                             bool after_credit) {
  auto *distance =
      builder_.CreateAnd(builder_.CreateSub(stages.fetch, builder_.getInt64(shape.end)),
                         builder_.getInt64(maximum_pc));
  auto *linear = builder_.CreateICmpULE(distance, builder_.getInt64(loop_fetch_distance + 1));
  auto *lag = stages.decode_lag;
  if (lag == nullptr) {
    lag = builder_.getInt64(shape.length == loop_fetch_distance ? 3U : loop_decode_distance);
  }
  const ShortFetchWindow window{.before = short_word(short_fetch_progress),
                                .after =
                                    builder_.CreateSelect(linear, distance, builder_.getInt64(0)),
                                .old_status = retirement.old_status,
                                .decode_lag = lag};
  write_short(short_fetch_progress, window.after);
  llvm::Value *redirected = builder_.getFalse();
  for (const auto &parent : short_parents_.at(shape.end)) {
    const auto gap = (parent.end - shape.end) & maximum_pc;
    auto *reachable = builder_.CreateNot(redirected);
    llvm::Value *age = nullptr;
    if (lce_endpoints_.contains(parent.end)) {
      // The remaining linear fetches are clocks after this sample, including
      // clocks inside a held or draining short instruction.
      auto *after_sample = builder_.CreateSub(window.after, builder_.getInt64(gap));
      age = builder_.CreateBinaryIntrinsic(
          llvm::Intrinsic::umin, after_sample, builder_.getInt64(lce_branch_age));
    }
    loop_fetch(values,
               parent,
               builder_.CreateAnd(reachable, short_fetch_crossed(window, gap)),
               after_credit,
               age);
    const auto frame = active_loop(values, parent);
    auto *repeat = builder_.CreateAnd(frame.matches, repeat_scheduled(frame));
    llvm::Value *selection = repeat;
    if (parent.arithmetic()) {
      const auto sample = gap + loop_decode_distance;
      auto *at_execute = builder_.CreateICmpEQ(window.before, builder_.getInt64(sample));
      auto *status = builder_.CreateSelect(at_execute, window.old_status, values[status_value]);
      auto *sampled = builder_.CreateAnd(builder_.CreateAnd(reachable, repeat),
                                         short_fetch_crossed(window, sample));
      llvm::Value *interrupt_clocks = nullptr;
      if (!variant_.interrupt_vectors.empty()) {
        auto *clocks = builder_.getInt64(loop_interrupt_shadow_clocks);
        llvm::Value *limit = clocks;
        if (retirement.clocks != nullptr) { limit = builder_.CreateAdd(retirement.clocks, clocks); }
        auto *age = builder_.CreateSub(window.after, builder_.getInt64(sample));
        interrupt_clocks = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::usub_sat, limit, age);
      }
      loop_test(values,
                parent,
                {.status = status, .enabled = sampled, .interrupt_clocks = interrupt_clocks});
      selection = builder_.CreateOr(repeat, refill_at(load(64, loop_refill_slot), parent.end));
    }
    auto *selected =
        builder_.CreateAnd(builder_.CreateAnd(reachable, selection),
                           builder_.CreateICmpUGT(window.after, builder_.getInt64(gap)));
    stages = redirect_short_parent(stages, shape, parent, window, selected);
    redirected = builder_.CreateOr(redirected, selected);
  }
  return stages;
}

llvm::Value *Lowering::short_loop_refill(const LoopShape &shape, llvm::Value *done) {
  auto *descriptor = short_word(short_descriptor);
  llvm::Value *refill = builder_.getInt64(0);
  if (shape.counted()) {
    auto *compact = short_flag(descriptor, short_compact_count);
    refill = builder_.CreateSelect(builder_.CreateAnd(compact, done),
                                   builder_.getInt64(shape.length == 2 ? 2 : 3),
                                   builder_.getInt64(0));
  } else if (shape.arithmetic()) {
    refill =
        builder_.CreateSelect(done, builder_.getInt64(loop_decode_distance), builder_.getInt64(0));
  }
  if (shape.length == 3) { return refill; }
  auto *startup = short_flag(descriptor, short_startup);
  return builder_.CreateAdd(refill, builder_.CreateZExt(startup, builder_.getInt64Ty()));
}

bool short_counted_call_sample(const Instruction &op, const LoopShape &shape, bool delayed_call) {
  return shape.counted() && ((shape.length == 3 && next_pc(op) == shape.end) ||
                             (delayed_call && op.address == shape.end));
}

void Lowering::short_loop_retirement(Values values,
                                     const Instruction &op,
                                     const LoopShape &shape,
                                     llvm::Value *old_status,
                                     bool partial) {
  auto *remaining = short_word(short_remaining);
  auto *descriptor = short_word(short_descriptor);
  auto *active = short_active(shape, remaining);
  auto *advance = llvm::BasicBlock::Create(module_.getContext(), "short.retire", function_);
  auto *ordinary = llvm::BasicBlock::Create(module_.getContext(), "short.inactive", function_);
  builder_.CreateCondBr(active, advance, ordinary);
  builder_.SetInsertPoint(advance);
  auto *depth = values[pc_stack_depth_value];
  auto *next_descriptor =
      builder_.CreateAnd(descriptor, builder_.getInt64(~(short_startup | short_call_exit)));
  auto *left = short_words_after(remaining, shape);
  const bool arithmetic_sample = shape.arithmetic() && op.address == shape.condition_pc();
  if (shape.counted()) {
    short_loop_counter(values, op.address, shape, descriptor);
  } else if (arithmetic_sample) {
    const bool late_sample = shape.program_store_before_fetch && op.type == parallel_memory_type &&
                             memory_moves(op).transfers[1].write;
    auto *status = late_sample ? values[status_value] : old_status;
    left = short_loop_test(values, shape, {.left = left, .old_status = status});
  }
  const auto following = op.address == shape.end ? shape.start : next_pc(op);
  const auto call_site = reentry_calls_.find(following);
  if (call_site != reentry_calls_.end() &&
      (arithmetic_sample || short_counted_call_sample(op, shape, call_site->second.delayed_call))) {
    next_descriptor = short_exit_descriptor(next_descriptor, values, depth);
  }
  auto *done = builder_.CreateICmpEQ(left, builder_.getInt64(0));
  auto *refill = short_loop_refill(shape, done);
  auto *stalled = builder_.CreateICmpNE(refill, builder_.getInt64(0));
  values[hazard_value] =
      builder_.CreateSelect(stalled, builder_.getIntN(hazard_bits, 0), values[hazard_value]);
  auto *older =
      builder_.CreateAnd(builder_.CreateShl(values[dag_history_value], builder_.getInt32(8)),
                         builder_.getInt32(history_older_mask));
  values[dag_history_value] = builder_.CreateSelect(
      stalled,
      builder_.CreateSelect(
          builder_.CreateICmpEQ(refill, builder_.getInt64(1)), older, builder_.getInt32(0)),
      values[dag_history_value]);
  auto *cycles = builder_.CreateAdd(builder_.CreateAdd(builder_.getInt64(1), refill),
                                    values[extra_cycles_value]);
  auto *before_fetch = values[pc_stack_depth_value];
  short_loop_observation(
      values, op, shape, {.left = left, .old_status = old_status, .clocks = cycles});
  const bool overlapping = short_parents_.contains(shape.end);
  if (overlapping && reentry_calls_.contains(following)) {
    next_descriptor = short_exit_descriptor(next_descriptor, values, before_fetch);
  }
  credit(values, builder_.getInt64(1), cycles, partial);
  write_short(short_remaining, left);
  write_short(short_descriptor, next_descriptor);
  if (op.address == shape.end) {
    if (lce_endpoints_.contains(shape.end)) { clear_counted_tail(shape, done); }
    auto *repeat = llvm::BasicBlock::Create(module_.getContext(), "short.repeat", function_);
    auto *finished = llvm::BasicBlock::Create(module_.getContext(), "short.finished", function_);
    builder_.CreateCondBr(done, finished, repeat);
    builder_.SetInsertPoint(repeat);
    finish_instruction(values, op, shape.start, partial);
    builder_.SetInsertPoint(finished);
    if (const auto parent = short_nested_.find(shape.end); parent != short_nested_.end()) {
      resume_short_parent(values, shape, parent->second);
      if (reentry_calls_.contains(next_pc(op))) {
        write_short(short_descriptor,
                    short_exit_descriptor(short_word(short_descriptor), values, before_fetch));
      }
    }
  }
  finish_instruction(values, op, next_pc(op), partial);
  builder_.SetInsertPoint(ordinary);
}

void Lowering::loop_status(Values &values, llvm::Value *depth) {
  constexpr auto empty_mask = 1U << 26;
  auto *sticky = builder_.CreateExtractElement(values[sticky_value], builder_.getInt32(0));
  sticky = builder_.CreateAnd(sticky, builder_.getInt32(~empty_mask));
  sticky =
      builder_.CreateOr(sticky,
                        builder_.CreateSelect(builder_.CreateICmpEQ(depth, builder_.getInt32(0)),
                                              builder_.getInt32(empty_mask),
                                              builder_.getInt32(0)));
  values[sticky_value] =
      builder_.CreateInsertElement(values[sticky_value], sticky, builder_.getInt32(0));
}

LoopFrame Lowering::owned_loop(const Values &values) {
  auto *depth = builder_.CreateZExt(load(8, loop_address_depth_slot), builder_.getInt32Ty());
  auto *occupied =
      builder_.CreateAnd(builder_.CreateICmpNE(depth, builder_.getInt32(0)),
                         builder_.CreateICmpULE(depth, builder_.getInt32(loop_stack_capacity)));
  auto *index = builder_.CreateSelect(
      occupied, builder_.CreateSub(depth, builder_.getInt32(1)), builder_.getInt32(0));
  auto *metadata = builder_.CreateLoad(builder_.getInt32Ty(), loop_cell(loop_frames_slot, index));
  auto *address = builder_.CreateLoad(builder_.getInt32Ty(), loop_cell(loop_address_slot, index));
  auto *pc_index = builder_.CreateAnd(metadata, builder_.getInt32(loop_pc_index_mask));
  auto *pc = builder_.CreateLoad(builder_.getInt32Ty(), stack_cell(pc_index));
  auto *live = builder_.CreateICmpNE(
      builder_.CreateAnd(metadata, builder_.getInt32(loop_frame_live)), builder_.getInt32(0));
  auto *pc_depth = builder_.CreateAdd(pc_index, builder_.getInt32(1));
  return {.index = index,
          .metadata = metadata,
          .matches =
              builder_.CreateAnd(builder_.CreateAnd(occupied, live),
                                 builder_.CreateICmpEQ(pc_depth, values[pc_stack_depth_value])),
          .address = address,
          .start = pc};
}

LoopFrame Lowering::active_loop(const Values &values, const LoopShape &shape) {
  auto frame = owned_loop(values);
  auto *same = builder_.CreateAnd(
      builder_.CreateICmpEQ(frame.address, builder_.getInt32(shape.address_word())),
      builder_.CreateICmpEQ(frame.start, builder_.getInt32(shape.start)));
  frame.matches = builder_.CreateAnd(frame.matches, same);
  if (loop_address_writes_) {
    frame.matches =
        builder_.CreateAnd(frame.matches, builder_.CreateIsNull(load(32, loop_retarget_slot)));
  }
  return frame;
}

void Lowering::loop_pop(Values &values, const LoopFrame &frame) {
  auto *depth = builder_.CreateTrunc(frame.index, builder_.getInt8Ty());
  store(depth, loop_address_depth_slot);
  store(depth, loop_counter_depth_slot);
  builder_.CreateStore(builder_.getInt32(0), loop_cell(loop_frames_slot, frame.index));
  values[pc_stack_depth_value] =
      builder_.CreateSub(values[pc_stack_depth_value], builder_.getInt32(1));
  stack_status(values);
  loop_status(values, frame.index);
}

void Lowering::project_counted_stack(Values &values,
                                     const LoopShape &shape,
                                     unsigned initial_count,
                                     unsigned terminal_count) {
  auto *frame = builder_.getInt32(0);
  auto *pc_depth = values[pc_stack_depth_value];
  store(builder_.getInt32(initial_count), lcntr_slot);
  builder_.CreateStore(builder_.getInt32(shape.address_word()),
                       loop_cell(loop_address_slot, frame));
  builder_.CreateStore(builder_.getInt32(terminal_count), loop_cell(loop_counter_slot, frame));
  builder_.CreateStore(builder_.getInt32(0), loop_cell(loop_frames_slot, frame));
  push_pc(values, builder_.getInt32(shape.start));
  values[pc_stack_depth_value] = pc_depth;
  stack_status(values);
  loop_status(values, frame);
}

std::size_t Lowering::counted_tail_slot_for(const LoopShape &shape) const {
  if (shape.short_body()) {
    return short_parent_tails_.contains(shape.end) ? short_parent_tail_slot
                                                   : short_counted_tail_slot;
  }
  const auto index = long_tail_indices_.find(shape.end);
  return counted_tail_slot + (index == long_tail_indices_.end() ? 0 : index->second);
}

std::uint64_t Lowering::counted_tail_word(const LoopShape &shape) const {
  const auto index = shape.short_body() ? 0 : counted_tail_slot_for(shape) - counted_tail_slot;
  return counted_loop_tail | (std::uint64_t{index} << counted_tail_index_shift) |
         (std::uint64_t{shape.end} << loop_refill_end_shift) | shape.start;
}

llvm::Value *Lowering::counted_tail_matches(const LoopShape &shape) {
  if (!shape.counted()) { return builder_.getFalse(); }
  auto *saved = load(64, counted_tail_slot_for(shape));
  if (lce_endpoints_.contains(shape.end)) {
    saved = builder_.CreateAnd(saved, builder_.getInt64(~lce_clock_mask));
  }
  return builder_.CreateICmpEQ(saved, builder_.getInt64(counted_tail_word(shape)));
}

void Lowering::save_counted_tail(const LoopShape &shape, llvm::Value *age, bool returning) {
  const bool tracked = lce_endpoints_.contains(shape.end);
  const auto marker = tracked && !returning ? lce_before_credit : 0;
  llvm::Value *tail = builder_.getInt64(counted_tail_word(shape) | marker);
  if (tracked) {
    tail = builder_.CreateOr(tail, builder_.CreateShl(age, builder_.getInt64(lce_age_shift)));
  }
  store(tail, counted_tail_slot_for(shape));
}

void Lowering::clear_counted_tail(const LoopShape &shape, llvm::Value *enabled) {
  auto *clear = counted_tail_matches(shape);
  if (enabled != nullptr) { clear = builder_.CreateAnd(clear, enabled); }
  const auto slot = counted_tail_slot_for(shape);
  store(builder_.CreateSelect(clear, builder_.getInt64(0), load(64, slot)), slot);
}

llvm::Value *Lowering::abort_target_in_parent(llvm::Value *target,
                                              const Values &values,
                                              llvm::Value *already_exited) {
  auto *remove = builder_.CreateZExt(builder_.CreateNot(already_exited), builder_.getInt32Ty());
  auto *depth = builder_.CreateSub(
      builder_.CreateZExt(load(8, loop_address_depth_slot), builder_.getInt32Ty()), remove);
  auto *occupied =
      builder_.CreateAnd(builder_.CreateICmpNE(depth, builder_.getInt32(0)),
                         builder_.CreateICmpULE(depth, builder_.getInt32(loop_stack_capacity)));
  auto *index = builder_.CreateSelect(
      occupied, builder_.CreateSub(depth, builder_.getInt32(1)), builder_.getInt32(0));
  auto *metadata = builder_.CreateLoad(builder_.getInt32Ty(), loop_cell(loop_frames_slot, index));
  auto *parent_pc_slot = builder_.CreateAnd(metadata, builder_.getInt32(loop_pc_index_mask));
  auto *parent_pc_depth = builder_.CreateAdd(parent_pc_slot, builder_.getInt32(1));
  auto *remaining_pc_depth = builder_.CreateSub(values[pc_stack_depth_value], remove);
  // A hardware loop in a caller is suspended behind a CALL stack slot.
  auto *same_scope = builder_.CreateICmpEQ(parent_pc_depth, remaining_pc_depth);
  auto *live = builder_.CreateICmpNE(
      builder_.CreateAnd(metadata, builder_.getInt32(loop_frame_live)), builder_.getInt32(0));
  auto *parent = builder_.CreateAnd(occupied, builder_.CreateAnd(same_scope, live));
  auto *start = builder_.CreateLoad(builder_.getInt32Ty(), stack_cell(parent_pc_slot));
  auto *end = builder_.CreateLoad(builder_.getInt32Ty(), loop_cell(loop_address_slot, index));
  auto *mask = builder_.getInt32(maximum_pc);
  auto *offset = builder_.CreateAnd(builder_.CreateSub(target, start), mask);
  auto *last = builder_.CreateAnd(builder_.CreateSub(end, start), mask);
  auto *term =
      builder_.CreateAnd(builder_.CreateLShr(end, builder_.getInt32(immediate_count_shift)),
                         builder_.getInt32(true_condition));
  auto *arithmetic =
      builder_.CreateAnd(builder_.CreateICmpNE(term, builder_.getInt32(loop_counter_expired)),
                         builder_.CreateICmpNE(term, builder_.getInt32(true_condition)));
  // A nested LA cannot skip to the endpoint of an arithmetic parent.
  auto *within = builder_.CreateOr(
      builder_.CreateICmpULT(offset, last),
      builder_.CreateAnd(builder_.CreateNot(arithmetic), builder_.CreateICmpEQ(offset, last)));
  return builder_.CreateOr(builder_.CreateNot(parent), within);
}

void Lowering::guard_loop_abort(const Values &values,
                                const Instruction &op,
                                llvm::Value *lanes,
                                bool partial) {
  const auto &shape = aborts_.at(op.address);
  const auto frame = active_loop(values, shape);
  auto *already_exited = counted_tail_matches(shape);
  auto *target = jump_target(values, op);
  auto *offset = builder_.CreateAnd(builder_.CreateSub(target, builder_.getInt32(shape.start)),
                                    builder_.getInt32(maximum_pc));
  const auto body_units = ((shape.end - shape.start) & maximum_pc) + shape.address_units;
  auto *outside = builder_.CreateICmpUGE(offset, builder_.getInt32(body_units));
  auto *one_level =
      builder_.CreateAnd(outside, abort_target_in_parent(target, values, already_exited));
  auto *stack_matches =
      builder_.CreateICmpEQ(load(8, loop_address_depth_slot), load(8, loop_counter_depth_slot));
  auto *owned = builder_.CreateAnd(stack_matches, builder_.CreateOr(frame.matches, already_exited));
  auto *allowed = builder_.CreateOr(builder_.CreateNot(branch_taken(lanes)),
                                    builder_.CreateAnd(owned, one_level));
  instruction_guard(values, op, allowed, partial, NativeExit::invalid_loop_abort);
}

void Lowering::retire_loop_abort(Values &values, const LoopShape &shape) {
  const auto frame = active_loop(values, shape);
  auto *pop = llvm::BasicBlock::Create(module_.getContext(), "loop.abort.pop", function_);
  auto next = node("loop.abort.continue");
  next.incoming(values, builder_.GetInsertBlock());
  builder_.CreateCondBr(frame.matches, pop, next.block);
  builder_.SetInsertPoint(pop);
  loop_pop(values, frame);
  jump(next, values);
  builder_.SetInsertPoint(next.block);
  values = next.values();
  if (shape.counted()) {
    // If the count already popped this loop, consume its tail without
    // popping the parent or applying the discarded loop's redirect.
    clear_counted_tail(shape);
  }
}

llvm::Value *Lowering::decrement_loop_counter(const LoopFrame &frame) {
  auto *cell = loop_cell(loop_counter_slot, frame.index);
  auto *count = builder_.CreateLoad(builder_.getInt32Ty(), cell);
  auto *remaining = builder_.CreateSub(count, builder_.getInt32(1));
  auto *update = remaining;
  if (loop_counter_writes_) {
    auto *written = builder_.CreateAnd(frame.metadata, builder_.getInt32(loop_counter_written));
    update = builder_.CreateSelect(builder_.CreateIsNotNull(written), count, remaining);
  }
  builder_.CreateStore(update, cell);
  return remaining;
}

void Lowering::loop_fetch(Values &values,
                          const LoopShape &shape,
                          llvm::Value *enabled,
                          bool returning,
                          llvm::Value *age) {
  commit_loop_fetch(values,
                    active_loop(values, shape),
                    {.shape = &shape, .enabled = enabled, .age = age, .returning = returning});
}

void Lowering::commit_loop_fetch(Values &values, const LoopFrame &frame, LoopFetchSample sample) {
  const auto *shape = sample.shape;
  auto *consider = llvm::BasicBlock::Create(module_.getContext(), "loop.fetch.end", function_);
  auto continuation = node("loop.fetch.continue");
  continuation.incoming(values, builder_.GetInsertBlock());
  auto *ready = builder_.CreateAnd(frame.matches, builder_.CreateNot(repeat_scheduled(frame)));
  builder_.CreateCondBr(builder_.CreateAnd(sample.enabled, ready), consider, continuation.block);
  builder_.SetInsertPoint(consider);
  if (shape == nullptr || shape->counted()) {
    auto *remaining = decrement_loop_counter(frame);
    auto *repeat = llvm::BasicBlock::Create(module_.getContext(), "loop.fetch.repeat", function_);
    auto *terminate = llvm::BasicBlock::Create(module_.getContext(), "loop.fetch.exit", function_);
    builder_.CreateCondBr(
        builder_.CreateICmpEQ(remaining, builder_.getInt32(0)), terminate, repeat);
    builder_.SetInsertPoint(terminate);
    auto popped = values;
    loop_pop(popped, frame);
    if (sample.edited_end != nullptr) { store(builder_.getInt32(0), loop_retarget_slot); }
    if (shape != nullptr &&
        (shape->has_reentry || shape->has_tail_abort || lce_endpoints_.contains(shape->end))) {
      auto *age = sample.age != nullptr ? sample.age : builder_.getInt64(1);
      save_counted_tail(*shape, age, sample.returning);
    }
    jump(continuation, popped);
    builder_.SetInsertPoint(repeat);
  }
  if (sample.edited_end != nullptr) {
    auto *latch = builder_.CreateOr(sample.edited_end, builder_.getInt32(loop_retarget_live));
    store(latch, loop_retarget_slot);
  }
  auto *metadata =
      loop_counter_writes_
          ? builder_.CreateAnd(frame.metadata, builder_.getInt32(~loop_counter_written))
          : frame.metadata;
  auto *scheduled = builder_.CreateOr(metadata, builder_.getInt32(loop_repeat_scheduled));
  builder_.CreateStore(scheduled, loop_cell(loop_frames_slot, frame.index));
  jump(continuation, values);
  builder_.SetInsertPoint(continuation.block);
  values = continuation.values();
}

void Lowering::sample_retargeted_loop(Values &values, std::uint32_t pc) {
  const auto frame = owned_loop(values);
  auto *end = builder_.CreateAnd(frame.address, builder_.getInt32(maximum_pc));
  auto *fetch = builder_.getInt32((pc + loop_fetch_distance) & maximum_pc);
  auto *enabled = builder_.CreateAnd(builder_.CreateICmpEQ(end, fetch),
                                     builder_.CreateIsNotNull(load(32, loop_retarget_slot)));
  commit_loop_fetch(values, frame, {.enabled = enabled, .edited_end = end});
}

void Lowering::loop_test(Values &values, const LoopShape &shape, LoopConditionSample sample) {
  const auto frame = active_loop(values, shape);
  auto before = values;
  before[status_value] = sample.status;
  auto *done = branch_taken(condition(before, shape.term));
  auto *leave = llvm::BasicBlock::Create(module_.getContext(), "loop.condition.exit", function_);
  auto next = node("loop.condition.continue");
  next.incoming(values, builder_.GetInsertBlock());
  builder_.CreateCondBr(builder_.CreateAnd(sample.enabled, builder_.CreateAnd(frame.matches, done)),
                        leave,
                        next.block);
  builder_.SetInsertPoint(leave);
  auto popped = values;
  loop_pop(popped, frame);
  block_interrupt_after_loop_sample(popped, sample.interrupt_clocks);
  const auto refill =
      loop_refill_live | (std::uint64_t{shape.end} << loop_refill_end_shift) | shape.start;
  store(builder_.getInt64(refill), loop_refill_slot);
  jump(next, popped);
  builder_.SetInsertPoint(next.block);
  values = next.values();
}

llvm::Value *Lowering::jump_fetch(Values &values,
                                  llvm::Value *target,
                                  const Instruction &op,
                                  llvm::Value *fetch,
                                  JumpFetch position) {
  const auto &refill = jump_refills_.at(op.address);
  llvm::Value *declared = builder_.getTrue();
  if (indirect_branch(op)) {
    declared = builder_.getFalse();
    for (const auto entry : refill.targets) {
      declared =
          builder_.CreateOr(declared, builder_.CreateICmpEQ(target, builder_.getInt32(entry)));
    }
  }
  auto *mask = builder_.getInt32(maximum_pc);
  auto *next = builder_.CreateAnd(builder_.CreateAdd(fetch, builder_.getInt32(1)), mask);
  const auto age = std::min(position.clocks_retired - position.clock, lce_branch_age);
  for (const auto &shape : refill.shapes) {
    // All positions use the address present at the start of this clock. A
    // backedge or a cancelled speculative backedge changes the next fetch.
    auto *at_end =
        builder_.CreateAnd(declared, builder_.CreateICmpEQ(fetch, builder_.getInt32(shape.end)));
    loop_fetch(values, shape, at_end, true, builder_.getInt64(age));
    const auto frame = active_loop(values, shape);
    auto *scheduled = builder_.CreateAnd(frame.matches, repeat_scheduled(frame));
    next = builder_.CreateSelect(
        builder_.CreateAnd(at_end, scheduled), builder_.getInt32(shape.start), next);
    if (!shape.arithmetic() || position.clock < loop_decode_distance) { continue; }
    const auto offset = position.clock - loop_decode_distance;
    const auto reached_end = (shape.end - offset) & maximum_pc;
    auto *tests =
        builder_.CreateAnd(declared, builder_.CreateICmpEQ(target, builder_.getInt32(reached_end)));
    tests = builder_.CreateAnd(
        tests, builder_.CreateICmpEQ(fetch, builder_.getInt32((shape.start + 1) & maximum_pc)));
    tests = builder_.CreateAnd(tests, scheduled);
    const auto sample_age = position.clocks_retired - position.clock;
    loop_test(values,
              shape,
              {.status = position.status,
               .enabled = tests,
               .interrupt_clocks = builder_.getInt64(loop_interrupt_shadow_clocks - sample_age)});
    auto *exited = builder_.CreateAnd(tests, refill_at(load(64, loop_refill_slot), shape.end));
    next = builder_.CreateSelect(exited, builder_.getInt32((shape.end + 1) & maximum_pc), next);
  }
  return next;
}

void Lowering::loop_refill(Values &values, const Instruction &op) {
  auto *pending = load(64, loop_refill_slot);
  auto *end =
      builder_.CreateAnd(builder_.CreateLShr(pending, builder_.getInt64(loop_refill_end_shift)),
                         builder_.getInt64(maximum_pc));
  auto *active = builder_.CreateICmpNE(
      builder_.CreateAnd(pending, builder_.getInt64(loop_refill_live)), builder_.getInt64(0));
  auto *at_end = builder_.CreateICmpEQ(end, builder_.getInt64(op.address));
  auto *here = builder_.CreateAnd(active, at_end);
  store(builder_.CreateSelect(at_end, builder_.getInt64(0), pending), loop_refill_slot);
  values[extra_cycles_value] = builder_.CreateAdd(
      values[extra_cycles_value],
      builder_.CreateSelect(here, builder_.getInt64(loop_decode_distance), builder_.getInt64(0)));
  values[hazard_value] =
      builder_.CreateSelect(here, builder_.getIntN(hazard_bits, 0), values[hazard_value]);
  values[dag_history_value] =
      builder_.CreateSelect(here, builder_.getInt32(0), values[dag_history_value]);
}

void Lowering::check_loop_end(const Values &values, const Instruction &op, bool partial) {
  const auto shape = hardware_ends_.find(op.address);
  if (shape == hardware_ends_.end()) { return; }
  const auto frame = active_loop(values, shape->second);
  auto *known = builder_.CreateOr(builder_.CreateNot(frame.matches), repeat_scheduled(frame));
  instruction_guard(values, op, known, partial, NativeExit::unsupported_loop_stack);
}

llvm::Value *Lowering::repeat_scheduled(const LoopFrame &frame) {
  auto *pending = builder_.CreateAnd(frame.metadata, builder_.getInt32(loop_repeat_scheduled));
  return builder_.CreateICmpNE(pending, builder_.getInt32(0));
}

void Lowering::clear_loop_repeat(const LoopFrame &frame) {
  auto *metadata = builder_.CreateAnd(frame.metadata, builder_.getInt32(~loop_repeat_scheduled));
  builder_.CreateStore(metadata, loop_cell(loop_frames_slot, frame.index));
}

void Lowering::loop_backedge(const Values &values,
                             const Instruction &op,
                             const LoopShape &shape,
                             bool partial) {
  const auto frame = active_loop(values, shape);
  auto *repeat = llvm::BasicBlock::Create(module_.getContext(), "loop.repeat", function_);
  auto *next = llvm::BasicBlock::Create(module_.getContext(), "loop.next", function_);
  builder_.CreateCondBr(builder_.CreateAnd(frame.matches, repeat_scheduled(frame)), repeat, next);
  builder_.SetInsertPoint(repeat);
  clear_loop_repeat(frame);
  auto turn = values;
  credit(turn,
         builder_.getInt64(1),
         builder_.CreateAdd(builder_.getInt64(1), values[extra_cycles_value]),
         partial);
  finish_instruction(turn, op, shape.start, partial);
  builder_.SetInsertPoint(next);
}

void Lowering::retargeted_backedge(const Values &values, std::uint32_t pc) {
  const auto frame = owned_loop(values);
  auto *matches = builder_.CreateICmpEQ(load(32, loop_retarget_slot),
                                        builder_.getInt32(loop_retarget_live | pc));
  auto *taken =
      builder_.CreateAnd(matches, builder_.CreateAnd(frame.matches, repeat_scheduled(frame)));
  auto *repeat = llvm::BasicBlock::Create(module_.getContext(), "edited.loop.backedge", function_);
  auto *next = llvm::BasicBlock::Create(module_.getContext(), "edited.loop.next", function_);
  builder_.CreateCondBr(taken, repeat, next);
  builder_.SetInsertPoint(repeat);
  clear_loop_repeat(frame);
  auto turn = values;
  credit(turn,
         builder_.getInt64(1),
         builder_.CreateAdd(builder_.getInt64(1), values[extra_cycles_value]),
         true);
  retarget_start_->addIncoming(frame.start, builder_.GetInsertBlock());
  jump(retarget_dispatch_, turn);
  builder_.SetInsertPoint(next);
}

void Lowering::emit_retargeted_dispatch() {
  builder_.SetInsertPoint(retarget_dispatch_.block);
  const auto values = retarget_dispatch_.values();
  auto *unknown =
      llvm::BasicBlock::Create(module_.getContext(), "edited.loop.undeclared", function_);
  auto *dispatch = builder_.CreateSwitch(retarget_start_, unknown);
  for (const auto &[end, shape] : loop_shapes_) {
    (void)end;
    if (!shape.counted() || shape.short_body() || !addresses_.contains(shape.start)) { continue; }
    auto *target = llvm::BasicBlock::Create(module_.getContext(), "edited.loop.start", function_);
    dispatch->addCase(builder_.getInt32(shape.start), target);
    builder_.SetInsertPoint(target);
    finish(values, shape.start, true);
  }
  builder_.SetInsertPoint(unknown);
  exit(values, retarget_start_, NativeExit::undeclared);
}

void Lowering::retire_short_observation(std::uint32_t pc) {
  if (!short_successors_.contains(pc)) { return; }
  auto *live = builder_.CreateICmpNE(short_word(short_remaining), builder_.getInt64(0));
  write_short(short_addresses,
              builder_.CreateSelect(live, short_word(short_addresses), builder_.getInt64(0)));
}

llvm::Value *Lowering::refill_at(llvm::Value *refill, std::uint32_t child_end) {
  constexpr auto mask = loop_refill_live | (std::uint64_t{maximum_pc} << loop_refill_end_shift);
  const auto signature = loop_refill_live | (std::uint64_t{child_end} << loop_refill_end_shift);
  return builder_.CreateICmpEQ(builder_.CreateAnd(refill, builder_.getInt64(mask)),
                               builder_.getInt64(signature));
}

void Lowering::overlapping_loop_fetches(Values &values,
                                        std::uint32_t pc,
                                        llvm::Value *refill,
                                        RefillSample sample,
                                        llvm::Value *refill_clocks) {
  const auto overlaps = overlapping_fetches_.find(pc);
  if (overlaps == overlapping_fetches_.end()) { return; }
  llvm::Value *redirected = builder_.getFalse();
  for (const auto &[child_end, parent] : overlaps->second) {
    auto *enabled =
        builder_.CreateAnd(builder_.CreateNot(redirected), refill_at(refill, child_end));
    const auto gap = (parent.end - child_end) & maximum_pc;
    // Gaps 2 through 4 sample during the endpoint or the two refill clocks.
    // Gap 1 samples one word earlier. A whole-turn grant already retired it.
    const auto early_age = sample == RefillSample::whole_turn ? lce_branch_age : 1U;
    const auto age = gap == 1 ? early_age : loop_fetch_distance + 1 - gap;
    loop_fetch(
        values, parent, enabled, sample == RefillSample::call_return, builder_.getInt64(age));
    const auto frame = active_loop(values, parent);
    auto *repeat =
        builder_.CreateAnd(enabled, builder_.CreateAnd(frame.matches, repeat_scheduled(frame)));
    redirected = builder_.CreateOr(redirected, repeat);
    if (parent.arithmetic() && gap == loop_decode_distance) {
      // Fetch1 reaches the parent's second word on the last child refill
      // clock. Decode sees this decision before any more guest work retires.
      llvm::Value *interrupt_clocks = nullptr;
      if (refill_clocks != nullptr && !variant_.interrupt_vectors.empty()) {
        interrupt_clocks =
            builder_.CreateAdd(refill_clocks, builder_.getInt64(loop_interrupt_shadow_clocks - 1));
      } else if (sample == RefillSample::call_return) {
        interrupt_clocks = builder_.getInt64(loop_interrupt_shadow_clocks - 1);
      }
      loop_test(values,
                parent,
                {.status = values[status_value],
                 .enabled = repeat,
                 .interrupt_clocks = interrupt_clocks});
    }
  }
}

void Lowering::loop_retirement(Values &values,
                               const Instruction &op,
                               llvm::Value *old_status,
                               bool partial) {
  const auto body = short_bodies_.find(op.address);
  if (body != short_bodies_.end()) {
    short_loop_retirement(values, op, body->second, old_status, partial);
  }
  const auto end = hardware_ends_.find(op.address);
  const auto fetch = loop_fetches_.find(op.address);
  const bool shifted = fetch != loop_fetches_.end() && shifted_fetches_.contains(fetch->second.end);
  auto *refill = shifted || overlapping_fetches_.contains(op.address) ? load(64, loop_refill_slot)
                                                                      : builder_.getInt64(0);
  if (end != hardware_ends_.end()) {
    if (end->second.arithmetic()) { loop_refill(values, op); }
    if (end->second.counted() && (end->second.has_reentry || end->second.has_tail_abort ||
                                  lce_endpoints_.contains(op.address))) {
      clear_counted_tail(end->second);
    }
  }
  loop_samples(values,
               old_status,
               op.address,
               refill,
               RefillSample::instruction,
               loop_fetch_before_write(op, partial));
  mark_loop_counter_write(values, op);
  if (partial && loop_address_writes_) {
    if (!loop_address_edits_.contains(op.address)) { sample_retargeted_loop(values, op.address); }
    retargeted_backedge(values, op.address);
  }
  if (end != hardware_ends_.end()) { loop_backedge(values, op, end->second, partial); }
}

bool Lowering::loop_fetch_before_write(const Instruction &op, bool partial) const {
  if (loaded_register(op) != curlcntr_register &&
      !(partial && loop_address_edits_.contains(op.address))) {
    return false;
  }
  const auto fetch = loop_fetches_.find(op.address);
  return fetch != loop_fetches_.end() && fetch->second.counted();
}

void Lowering::sample_before_loop_write(Values &values, const Instruction &op, bool partial) {
  if (partial && loop_address_edits_.contains(op.address)) {
    sample_retargeted_loop(values, op.address);
  }
  if (!loop_fetch_before_write(op, partial)) { return; }
  const auto &shape = loop_fetches_.at(op.address);
  auto *refill =
      shifted_fetches_.contains(shape.end) ? load(64, loop_refill_slot) : builder_.getInt64(0);
  // A write concurrent with Fetch1 sees the top left by the sample, including a pop.
  sample_loop_fetch(values, shape, op.address, refill, RefillSample::instruction);
}

void Lowering::mark_loop_counter_write(const Values &values, const Instruction &op) {
  if (loop_count_written_ == nullptr) { return; }
  const auto fetch = loop_fetches_.find(next_pc(op));
  if (fetch == loop_fetches_.end() || !fetch->second.counted()) { return; }
  const auto frame = active_loop(values, fetch->second);
  auto *unsampled = builder_.CreateAnd(frame.matches, builder_.CreateNot(repeat_scheduled(frame)));
  auto *mark = builder_.CreateAnd(unsampled, loop_count_written_);
  optional_memory(
      mark,
      [&] {
        auto *metadata = builder_.CreateOr(frame.metadata, builder_.getInt32(loop_counter_written));
        return builder_.CreateStore(metadata, loop_cell(loop_frames_slot, frame.index));
      },
      nullptr);
}

void Lowering::sample_loop_fetch(Values &values,
                                 const LoopShape &shape,
                                 std::uint32_t pc,
                                 llvm::Value *refill,
                                 RefillSample sample) {
  llvm::Value *enabled = builder_.getTrue();
  if (shifted_fetches_.contains(shape.end)) {
    enabled = builder_.CreateNot(
        builder_.CreateOr(refill_at(refill, pc), refill_at(refill, (pc + 1) & maximum_pc)));
  }
  loop_fetch(values, shape, enabled, sample == RefillSample::call_return);
}

void Lowering::loop_samples(Values &values,
                            llvm::Value *old_status,
                            std::uint32_t pc,
                            llvm::Value *refill,
                            RefillSample sample,
                            bool fetch_already_sampled) {
  const auto fetch = loop_fetches_.find(pc);
  if (fetch != loop_fetches_.end() && !fetch_already_sampled) {
    sample_loop_fetch(values, fetch->second, pc, refill, sample);
  }
  const auto test = loop_tests_.find(pc);
  if (test != loop_tests_.end()) {
    auto *enabled = builder_.CreateNot(refill_at(refill, pc));
    auto *interrupt_clocks = sample == RefillSample::call_return
                                 ? builder_.getInt64(loop_interrupt_shadow_clocks - 1)
                                 : nullptr;
    loop_test(values,
              test->second,
              {.status = old_status, .enabled = enabled, .interrupt_clocks = interrupt_clocks});
  }
  overlapping_loop_fetches(values, pc, refill, sample);
}

bool Lowering::bounded_visa_body(const LoopShape &shape, std::span<const Instruction> body) const {
  if (!shape.counted() || shape.short_body() || !shape.fetch_sample || shape.has_reentry ||
      shape.has_tail_abort || loop_address_writes_ || loop_counter_writes_ ||
      memory_mode_ != CompileOptions::MemoryMode::exact || !variant_.layout.ordinary_regions) {
    return false;
  }
  std::set<unsigned> updates;
  for (const auto &op : body) {
    if (op.bits != full_instruction_bits) { return false; }
    if (op.type == nop_type) { continue; }
    if (op.type != parallel_memory_type && op.type != conditional_compute_type &&
        !conditional_memory(op)) {
      return false;
    }
    // A predicate may suppress an indexed access. It cannot suppress a step
    // used by a later address proof. Leave pin and loop conditions to issue.
    if (op.type != parallel_memory_type && branch_condition(op) != true_condition &&
        (!conditional_memory(op) || !observes_astat_condition(op) ||
         memory_move(op).addressing != MemoryAddressing::indexed_offset)) {
      return false;
    }
    for (const auto &move : memory_moves(op)) {
      if (move.reg >= 16 || move.force_long || move.addressing == MemoryAddressing::absolute) {
        return false;
      }
      if (move.addressing == MemoryAddressing::postmodified &&
          ((move.index & 7) == 7 || (context_ & reverse_mode(move.index)) != 0 ||
           !updates.insert(move.index).second)) {
        return false;
      }
    }
  }
  return !updates.empty();
}

// Each moving index advances once per turn. Prove the complete range for
// each operand separately, including indexed accesses after that advance.
// The native body retains ordinary DM/PM order even on one shared bank.
llvm::Value *Lowering::plan_visa_banks(const Values &values,
                                       const LoopShape &shape,
                                       llvm::Value *turns,
                                       SavedPlans &saved) {
  const auto body = std::span(instructions_).subspan(addresses_.at(shape.start), shape.length);
  std::array<llvm::Value *, 16> steps{};
  const auto delta = [&](const MemoryMove &move) {
    return move.modifier ? values[modifier_value + *move.modifier]
                         : builder_.getInt32(move.address_operand);
  };
  for (const auto &op : body) {
    for (const auto &move : memory_moves(op)) {
      if (move.addressing == MemoryAddressing::postmodified) { steps[move.index] = delta(move); }
    }
  }
  auto *ready = builder_.CreateIsNull(load(8, cache_follower_slot));
  const auto wide = [&](llvm::Value *v) { return builder_.CreateZExt(v, builder_.getInt64Ty()); };
  auto *last = builder_.CreateSub(turns, builder_.getInt64(1));
  auto *max_word = builder_.getInt64(std::numeric_limits<std::uint32_t>::max());
  auto current = values;
  for (const auto &op : body) {
    for (const auto &move : memory_moves(op)) {
      auto *&index = current[index_value + move.index];
      auto *first = wide(effective_address(move, index, delta(move)));
      auto *final = first;
      if (auto *step = steps[move.index]) {
        auto *distance = builder_.CreateMul(last, builder_.CreateSExt(step, builder_.getInt64Ty()));
        final = builder_.CreateAdd(first, distance);
        ready = builder_.CreateAnd(ready, builder_.CreateICmpULE(final, max_word));
      }
      if (move.addressing == MemoryAddressing::postmodified) {
        if ((context_ & circular_mode) != 0) {
          // The final access precedes the last postmodify. Prove that
          // update too, even when no later packet reads its result.
          auto *step = builder_.CreateSExt(steps[move.index], builder_.getInt64Ty());
          auto *after = builder_.CreateAdd(final, step);
          ready = builder_.CreateAnd(ready, linear_update(values, move.index, after));
        }
        index = builder_.CreateAdd(index, steps[move.index]);
      }
      auto *low = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, first, final);
      auto *high = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umax, first, final);
      if (simd_memory_pair(move, context_)) {
        high = builder_.CreateAdd(high, builder_.getInt64(1));
      }
      const auto bank = mac_window(move, low, high, 0);
      ready = builder_.CreateAnd(ready, builder_.CreateIsNotNull(bank.turns));
      auto &plan = memory_plan_.at({op.address, move.space});
      saved.emplace_back(&plan, plan);
      plan = {.pointers = {bank.pointer}, .stride = sizeof(std::uint32_t), .first = low};
    }
  }
  return ready;
}

void Lowering::plan_hardware_grants(const LoopMap &shapes) {
  for (const auto &[end, shape] : shapes) {
    if (shape.program_store_before_fetch) { continue; }
    const auto start = addresses_.find(shape.start);
    const auto last = addresses_.find(end);
    if (start == addresses_.end() || last == addresses_.end() || last->second < start->second ||
        last->second - start->second + 1 != shape.length) {
      continue;
    }
    const auto body = std::span(instructions_).subspan(start->second, shape.length);
    if (shape.address_units != 1 && !bounded_visa_body(shape, body)) { continue; }
    // Whole turns bypass per-instruction guards.
    if (!std::ranges::all_of(body, [this, &shape](const Instruction &op) {
          const auto fetch = loop_fetches_.find(op.address);
          const auto test = loop_tests_.find(op.address);
          return !branch(op) && !idle(op) && !loop_setup(op) && !delay_boundary(op.address) &&
                 !timed_control_writes_.contains(op.address) &&
                 !pipeline_address_reads_.contains(op.address) &&
                 !std::ranges::contains(variant_.owner_boundaries, op.address) &&
                 (test == loop_tests_.end() || test->second.end == shape.end ||
                  overlapping_refill(shape, test->second) ||
                  overlapping_short_tail(shape, test->second)) &&
                 (op.address == shape.end || !hardware_ends_.contains(op.address)) &&
                 (fetch == loop_fetches_.end() || fetch->second.end == shape.end ||
                  overlapping_refill(shape, fetch->second) ||
                  overlapping_short_tail(shape, fetch->second) ||
                  (shape.counted() && fetch->second.counted() &&
                   overlapping_tail(shape, fetch->second))) &&
                 (!modifies_index(op) || (shape.counted() && counted_turn_index_update(op))) &&
                 !dag_register(loaded_register(op)) && !writes_astat(op) &&
                 !stack_register(loaded_register(op)) && !reads_emuclk(op) &&
                 !stack_register(data_source_register(op)) && !shift::fifo_transfer(op.compute);
        })) {
      continue;
    }
    hardware_grants_.emplace(shape.start, shape);
  }
}

bool Lowering::groups_program_cache_access(const LoopShape &shape, bool bounded) const {
  if (!shape.counted() || shape.length != 1 || (runtime_io_ && !bounded) ||
      memory_mode_ != CompileOptions::MemoryMode::exact) {
    return false;
  }
  const auto &op = instructions_[addresses_.at(shape.start)];
  return op.type == parallel_memory_type && program_data_access(op) &&
         std::ranges::none_of(memory_moves(op), &MemoryMove::write);
}

bool Lowering::can_admit_linear_dag(const LoopShape &shape) const {
  if ((context_ & circular_mode) == 0 || !variant_.layout.ordinary_regions) { return false; }
  const auto &op = instructions_[addresses_.at(shape.start)];
  return std::ranges::all_of(memory_moves(op), [](const MemoryMove &move) {
    return move.addressing == MemoryAddressing::postmodified && (move.index & 7) != 7;
  });
}

// The step has one sign throughout a grant. If both endpoints lie in the
// same nonempty buffer and the last index fits, no update can wrap. A zero
// length leaves ordinary 32-bit address arithmetic in effect.
llvm::Value *Lowering::linear_update(const Values &values, unsigned reg, llvm::Value *after) {
  auto *wide = builder_.getInt64Ty();
  auto *length = builder_.CreateZExt(values[length_value + reg], wide);
  auto *base = builder_.CreateZExt(values[base_value + reg], wide);
  const auto inside = [&](llvm::Value *index) {
    return builder_.CreateICmpULT(builder_.CreateSub(index, base), length);
  };
  auto *initial = builder_.CreateZExt(values[index_value + reg], wide);
  auto *fits =
      builder_.CreateICmpULE(after, builder_.getInt64(std::numeric_limits<std::uint32_t>::max()));
  auto *bounded = builder_.CreateAnd(inside(initial), builder_.CreateAnd(inside(after), fits));
  return builder_.CreateOr(builder_.CreateIsNull(length), bounded);
}

llvm::Value *
Lowering::linear_dag_turns(const Values &values, const LoopShape &shape, llvm::Value *turns) {
  const auto &op = instructions_[addresses_.at(shape.start)];
  llvm::Value *linear = builder_.getTrue();
  const auto wide = [&](llvm::Value *word) {
    return builder_.CreateZExt(word, builder_.getInt64Ty());
  };
  for (const auto &move : memory_moves(op)) {
    auto *initial = wide(values[index_value + move.index]);
    auto *delta = move.modifier ? values[modifier_value + *move.modifier]
                                : builder_.getInt32(move.address_operand);
    // At most 2^32 - 1 counted turns with a signed 32-bit step fit in i64.
    auto *distance = builder_.CreateMul(turns, builder_.CreateSExt(delta, builder_.getInt64Ty()));
    auto *final = builder_.CreateAdd(initial, distance);
    linear = builder_.CreateAnd(linear, linear_update(values, move.index, final));
  }
  return linear;
}

bool Lowering::can_admit_monotone_dag(const LoopShape &shape) const {
  if (!shape.counted() || shape.short_body() || runtime_io_ || !variant_.layout.ordinary_regions ||
      (context_ & circular_mode) == 0 || memory_mode_ != CompileOptions::MemoryMode::exact) {
    return false;
  }
  const auto words = std::span(instructions_).subspan(addresses_.at(shape.start), shape.length);
  bool moves_index = false;
  for (const auto &op : words) {
    if (modifies_index(op)) {
      const auto delta = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(op.word));
      if (!counted_turn_index_update(op) || delta < 0) { return false; }
      moves_index = true;
    }
    for (const auto &move : memory_moves(op)) {
      if (move.addressing != MemoryAddressing::postmodified) { continue; }
      if (op.type != parallel_memory_type || (move.index & 7) == 7 ||
          (context_ & reverse_mode(move.index)) != 0) {
        return false;
      }
      moves_index = true;
    }
  }
  return moves_index;
}

llvm::Value *Lowering::monotone_dag_turns(const Values &values,
                                          const CountedDagUpdates &updates,
                                          llvm::Value *turns) {
  auto *monotone = updates.forward;
  const auto wide = [&](llvm::Value *raw) {
    return builder_.CreateZExt(raw, builder_.getInt64Ty());
  };
  auto *last_word = builder_.getInt64(std::numeric_limits<std::uint32_t>::max());
  for (std::size_t index = 0; index < updates.distances.size(); ++index) {
    auto *distance = updates.distances[index];
    if (distance == nullptr) { continue; }
    auto *initial = wide(values[index_value + index]);
    auto *base = wide(values[base_value + index]);
    auto *length = wide(values[length_value + index]);
    auto *count_fits = builder_.CreateICmpULE(distance, last_word);
    auto *final = builder_.CreateAdd(initial, builder_.CreateMul(turns, distance));
    // Nonnegative steps make every intermediate index lie between the
    // first and last. A verified 32-bit per-turn delta and counted grant
    // make their product plus the initial word fit before address checking.
    auto *bounded = builder_.CreateAnd(
        builder_.CreateICmpULT(builder_.CreateSub(initial, base), length),
        builder_.CreateAnd(builder_.CreateICmpULE(final, last_word),
                           builder_.CreateICmpULT(builder_.CreateSub(final, base), length)));
    monotone = builder_.CreateAnd(
        monotone,
        builder_.CreateOr(builder_.CreateIsNull(length), builder_.CreateAnd(count_fits, bounded)));
  }
  return monotone;
}

bool Lowering::narrow_mac_shape(const LoopShape &shape) const {
  if ((context_ & (simd_mode | broadcast1_mode | broadcast9_mode)) != 0) { return false; }
  const auto &op = instructions_[addresses_.at(shape.start)];
  const auto [data, program] = memory_moves(op).transfers;
  constexpr auto signed_accumulate =
      mac_opcode | product_signed_x | product_signed_y | fractional_product | destination_mr;
  return fixed_multiplier(op.compute) &&
         (op.compute.opcode & ~background_mr) == signed_accumulate && data.reg != program.reg &&
         op.compute.inputs[0] == data.reg && op.compute.inputs[1] == program.reg &&
         (context_ & (reverse_mode(data.index) | reverse_mode(program.index))) == 0;
}

bool Lowering::can_admit_narrow_mac(const LoopShape &shape) const {
  if (!narrow_mac_shape(shape)) { return false; }
  const auto &op = instructions_[addresses_.at(shape.start)];
  const auto [data, program] = memory_moves(op).transfers;
  return memory_plan_.at({op.address, data.space}).stride == sizeof(std::uint32_t) &&
         memory_plan_.at({op.address, program.space}).stride == sizeof(std::uint32_t);
}

llvm::Value *
Lowering::narrow_mac_turns(const Values &values, const LoopShape &shape, llvm::Value *turns) {
  const auto &op = instructions_[addresses_.at(shape.start)];
  const auto [data, program] = memory_moves(op).transfers;
  constexpr std::uint64_t maximum_probe_turns = 256;
  const auto stride = [&](const MemoryMove &transfer) {
    return transfer.modifier ? values[modifier_value + *transfer.modifier]
                             : builder_.getInt32(transfer.address_operand);
  };
  auto *steps = builder_.CreateSub(turns, builder_.getInt64(1));
  auto *forward = builder_.CreateZExt(values[index_value + program.index], builder_.getInt64Ty());
  auto *reverse = builder_.CreateZExt(values[index_value + data.index], builder_.getInt64Ty());
  auto *last = builder_.CreateAdd(forward, steps);
  auto *in_address_space =
      builder_.CreateICmpULE(last, builder_.getInt64(std::numeric_limits<std::uint32_t>::max()));
  auto *ready = builder_.CreateAnd(builder_.CreateICmpEQ(stride(program), builder_.getInt32(1)),
                                   builder_.CreateICmpEQ(stride(data), builder_.getInt32(-1U)));
  ready = builder_.CreateAnd(ready, builder_.CreateICmpUGE(reverse, steps));
  ready = builder_.CreateAnd(ready, builder_.CreateICmpUGE(turns, builder_.getInt64(2)));
  return builder_.CreateAnd(
      ready,
      builder_.CreateAnd(in_address_space,
                         builder_.CreateICmpULE(turns, builder_.getInt64(maximum_probe_turns))));
}

std::pair<llvm::Value *, llvm::Value *>
Lowering::mac_reduction(const Values &values, const Instruction &op, llvm::Value *turns) {
  const auto [data, program] = memory_moves(op).transfers;
  const auto bank = unsigned{(op.compute.opcode & background_mr) != 0};
  constexpr unsigned narrow_bits = 64;
  auto *accumulator =
      builder_.CreateExtractElement(values[accumulator_value + bank], builder_.getInt32(0));
  auto *low = builder_.CreateTrunc(accumulator, builder_.getInt64Ty());
  auto *fits = builder_.CreateICmpEQ(accumulator, builder_.CreateSExt(low, accumulator->getType()));
  // The scaled signed 32-bit left operand has magnitude at most 2^32.
  // Bound every product by a share of the smaller distance to the two signed
  // rails. This proves every partial sum fits and cannot set sticky overflow.
  auto *distance =
      builder_.CreateXor(low, builder_.getInt64(std::uint64_t{1} << (narrow_bits - 1)));
  auto *headroom =
      builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, distance, builder_.CreateNot(distance));
  const auto magnitude = [&](llvm::Value *raw) {
    return builder_.CreateBinaryIntrinsic(llvm::Intrinsic::abs, raw, builder_.getFalse());
  };
  auto *register_word =
      builder_.CreateExtractElement(fixed_word(values[program.reg]), builder_.getInt32(0));
  auto *initial_magnitude = magnitude(register_word);
  auto *first = builder_.CreateTrunc(
      builder_.CreateExtractElement(product(values, op.compute), builder_.getInt32(0)),
      builder_.getInt64Ty());
  auto *initial = builder_.CreateAdd(low, first);
  auto *words = builder_.CreateSub(turns, builder_.getInt64(1));
  auto *data_index = builder_.CreateZExt(values[index_value + data.index], builder_.getInt64Ty());
  auto *program_index =
      builder_.CreateZExt(values[index_value + program.index], builder_.getInt64Ty());
  auto *entry = builder_.GetInsertBlock();
  auto &context = module_.getContext();
  auto *loop = llvm::BasicBlock::Create(context, "hardware.mac.dot", function_);
  auto *finish = llvm::BasicBlock::Create(context, "hardware.mac.done", function_);
  builder_.CreateBr(loop);
  builder_.SetInsertPoint(loop);
  auto *offset = builder_.CreatePHI(builder_.getInt64Ty(), 2);
  auto *accumulated = builder_.CreatePHI(builder_.getInt64Ty(), 2);
  auto *maximum = builder_.CreatePHI(builder_.getInt32Ty(), 2);
  offset->addIncoming(builder_.getInt64(0), entry);
  accumulated->addIncoming(builder_.getInt64(0), entry);
  maximum->addIncoming(initial_magnitude, entry);
  const auto load_operand = [&](const MemoryMove &move, llvm::Value *address) {
    const auto &plan = memory_plan_.at({op.address, move.space});
    auto *word = builder_.CreateGEP(builder_.getInt32Ty(), plan.pointers[0], address);
    return builder_.CreateAlignedLoad(builder_.getInt32Ty(), word, llvm::Align(1));
  };
  auto *x = load_operand(data, builder_.CreateSub(data_index, offset));
  auto *y = load_operand(program, builder_.CreateAdd(program_index, offset));
  auto *x_wide = builder_.CreateSExt(x, builder_.getInt64Ty());
  auto *y_wide = builder_.CreateSExt(y, builder_.getInt64Ty());
  auto *sum = builder_.CreateAdd(accumulated, builder_.CreateMul(x_wide, y_wide));
  auto *maximum_now = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umax, maximum, magnitude(y));
  auto *next = builder_.CreateAdd(offset, builder_.getInt64(1));
  offset->addIncoming(next, loop);
  accumulated->addIncoming(sum, loop);
  maximum->addIncoming(maximum_now, loop);
  builder_.CreateCondBr(builder_.CreateICmpULT(next, words), loop, finish);
  builder_.SetInsertPoint(finish);
  // The magnitude is unsigned so INT32_MIN remains 2^31. Multiplying it
  // by the admitted count fits in 64 bits. Compare in units of 2^32 so
  // a product outside the signed accumulator range cannot wrap the bound.
  auto *worst_case =
      builder_.CreateMul(builder_.CreateZExt(maximum_now, builder_.getInt64Ty()), turns);
  auto *enough = builder_.CreateICmpULE(worst_case, builder_.CreateLShr(headroom, mr_limb_bits));
  return {builder_.CreateAnd(fits, enough),
          builder_.CreateAdd(initial, builder_.CreateShl(sum, 1))};
}

void Lowering::materialize_mac(Values &values,
                               llvm::Value *sum,
                               const Instruction &op,
                               llvm::Value *turns,
                               bool linear_final_update) {
  const auto [data, program] = memory_moves(op).transfers;
  auto *steps =
      builder_.CreateTrunc(builder_.CreateSub(turns, builder_.getInt64(1)), builder_.getInt32Ty());
  values[index_value + data.index] = builder_.CreateSub(values[index_value + data.index], steps);
  values[index_value + program.index] =
      builder_.CreateAdd(values[index_value + program.index], steps);
  const auto data_operands = memory_operands(values, op, data, false);
  const auto program_operands = memory_operands(values, op, program, false);
  const auto data_read = memory_transfer(values, op, data, data_operands);
  const auto program_read = memory_transfer(values, op, program, program_operands);
  const auto bank = unsigned{(op.compute.opcode & background_mr) != 0};
  auto *selected = condition(values, true_condition);
  auto *updated =
      builder_.CreateInsertElement(values[accumulator_value + bank],
                                   builder_.CreateSExt(sum, builder_.getIntNTy(accumulator_bits)),
                                   builder_.getInt32(0));
  const auto result =
      multiplier_result(values, updated, {.fractional = true, .signed_result = true});
  write_accumulator(values, bank, updated, selected);
  values[status_value] = builder_.CreateSelect(selected, result.status, values[status_value]);
  values[sticky_value] = builder_.CreateSelect(selected, result.sticky, values[sticky_value]);
  memory_writeback(values, program, program_operands, program_read);
  memory_writeback(values, data, data_operands, data_read);
  postmodify_memory(values, data, builder_.getTrue(), linear_final_update);
  postmodify_memory(values, program, builder_.getTrue(), linear_final_update);
  values[hazard_value] = builder_.getIntN(hazard_bits, condition_hazard(op));
  values[astat_written_value] = builder_.getFalse();
  values[dag_history_value] = builder_.getInt32(0);
  values[extra_cycles_value] = builder_.getInt64(0);
  values[loop_remaining_value] = builder_.getInt64(0);
  observe_program_cache_access();
}

void Lowering::emit_mac_reduction(llvm::Value *sum,
                                  Values values,
                                  const LoopFrame &frame,
                                  llvm::Value *count,
                                  const LoopShape &shape,
                                  llvm::Value *turns) {
  const auto &op = instructions_[addresses_.at(shape.start)];
  materialize_mac(values, sum, op, turns, true);
  finish_counted_turns(values, frame, count, shape, turns);
}

void Lowering::finish_complete_short_mac(Values values,
                                         const Instruction &setup,
                                         llvm::Value *sum,
                                         const LoopShape &shape,
                                         unsigned count) {
  const auto &op = instructions_[addresses_.at(shape.start)];
  instruction(values, setup, false, builder_.getInt64(0));
  const auto frame = active_loop(values, shape);
  materialize_mac(values, sum, op, builder_.getInt64(count), false);
  builder_.CreateStore(builder_.getInt32(shape.short_threshold() - 1),
                       loop_cell(loop_counter_slot, frame.index));
  loop_pop(values, frame);
  // Fetch1 samples the zero count on the first buffered tail packet.
  // The elapsed clocks include DO and the short-loop startup hold.
  const auto clocks = count + 2;
  const auto buffered = shape.short_threshold() + 1;
  const auto sampled = clocks - buffered;
  auto *eligible = builder_.getInt64(sampled + loop_interrupt_shadow_clocks);
  block_interrupt_after_loop_sample(values, eligible);
  write_short(short_remaining, builder_.getInt64(0));
  write_short(short_descriptor, builder_.getInt64(shape.end));
  auto *cycles = builder_.getInt64(clocks);
  short_loop_observation(
      values,
      op,
      shape,
      {.left = builder_.getInt64(0), .old_status = values[status_value], .clocks = cycles});
  credit(values, builder_.getInt64(count + 1), cycles, false, cycles);
  readmit(values, next_pc(op));
}

const LoopShape *Lowering::complete_short_mac_shape(const Instruction &setup, bool bounded) const {
  if (setup.type != counted_loop_type || register_count(setup) || delay_boundary(setup.address) ||
      loop_shapes_.size() != 1 || short_bodies_.size() != 1 ||
      timed_control_writes_.contains(setup.address) ||
      std::ranges::contains(variant_.owner_boundaries, setup.address)) {
    return nullptr;
  }
  const auto body = hardware_grants_.find(next_pc(setup));
  if (body == hardware_grants_.end()) { return nullptr; }
  const auto &shape = body->second;
  const auto count =
      static_cast<unsigned>(static_cast<std::uint16_t>(setup.word >> immediate_count_shift));
  if (!can_group_short_counted_tail(shape, bounded) || !can_admit_linear_dag(shape) ||
      !(bounded ? narrow_mac_shape(shape) : can_admit_narrow_mac(shape)) ||
      count <= shape.short_threshold() + 1) {
    return nullptr;
  }
  return &shape;
}

void Lowering::admit_complete_short_mac(const Values &values, const Instruction &setup) {
  const auto *candidate = complete_short_mac_shape(setup);
  if (candidate == nullptr) { return; }
  const auto &shape = *candidate;
  const auto count =
      static_cast<unsigned>(static_cast<std::uint16_t>(setup.word >> immediate_count_shift));
  auto *turns = builder_.getInt64(count);
  auto *bounded = builder_.CreateAnd(
      builder_.CreateICmpUGE(values[instruction_remaining_value], builder_.getInt64(count + 1)),
      builder_.CreateICmpUGE(values[cycle_remaining_value], builder_.getInt64(count + 2)));
  auto *empty = builder_.CreateAnd(builder_.CreateIsNull(load(8, loop_address_depth_slot)),
                                   builder_.CreateIsNull(load(8, loop_counter_depth_slot)));
  empty = builder_.CreateAnd(empty, builder_.CreateIsNull(short_word(short_remaining)));
  empty = builder_.CreateAnd(empty, builder_.CreateIsNull(short_word(short_parent_remaining)));
  empty = builder_.CreateAnd(empty, builder_.CreateIsNull(short_word(short_addresses)));
  for (const auto slot : {delayed_target_slot, loop_refill_slot, return_loop_tail_slot}) {
    empty = builder_.CreateAnd(empty, builder_.CreateIsNull(load(64, slot)));
  }
  auto *clean = builder_.CreateAnd(builder_.CreateIsNull(values[dag_history_value]),
                                   builder_.CreateNot(pending_mode_write(values)));
  auto *cache = builder_.CreateIsNull(load(8, cache_follower_slot));
  auto *admitted = builder_.CreateAnd(builder_.CreateAnd(empty, clean),
                                      builder_.CreateAnd(cache, memory_admitted_));
  admitted =
      builder_.CreateAnd(admitted,
                         builder_.CreateICmpULT(values[pc_stack_depth_value],
                                                builder_.getInt32(Registers::pc_stack_capacity)));
  auto &context = module_.getContext();
  auto *position = llvm::BasicBlock::Create(context, "hardware.mac.complete.address", function_);
  auto *products = llvm::BasicBlock::Create(context, "hardware.mac.complete.proof", function_);
  auto *complete = llvm::BasicBlock::Create(context, "hardware.mac.complete.issue", function_);
  auto *ordinary = llvm::BasicBlock::Create(context, "hardware.mac.complete.exact", function_);
  builder_.CreateCondBr(builder_.CreateAnd(bounded, admitted), position, ordinary);
  builder_.SetInsertPoint(position);
  auto *linear = linear_dag_turns(values, shape, builder_.getInt64(count - 1));
  auto *ready = builder_.CreateAnd(linear, narrow_mac_turns(values, shape, turns));
  builder_.CreateCondBr(ready, products, ordinary);
  builder_.SetInsertPoint(products);
  const auto &op = instructions_[addresses_.at(shape.start)];
  const auto [holds, sum] = mac_reduction(values, op, turns);
  builder_.CreateCondBr(holds, complete, ordinary);
  builder_.SetInsertPoint(complete);
  finish_complete_short_mac(values, setup, sum, shape, count);
  builder_.SetInsertPoint(ordinary);
}

const LoopShape *Lowering::complete_long_counted_shape(const Instruction &setup) const {
  if (setup.type != counted_loop_type || register_count(setup) || delay_boundary(setup.address) ||
      loop_address_writes_ || loop_counter_writes_ || loop_shapes_.size() != 1 ||
      !variant_.layout.ordinary_regions || runtime_io_ ||
      memory_mode_ != CompileOptions::MemoryMode::exact ||
      std::ranges::contains(variant_.owner_boundaries, setup.address)) {
    return nullptr;
  }
  const auto body = hardware_grants_.find(next_pc(setup));
  if (body == hardware_grants_.end()) { return nullptr; }
  const auto &shape = body->second;
  const auto count =
      static_cast<unsigned>(static_cast<std::uint16_t>(setup.word >> immediate_count_shift));
  constexpr unsigned maximum_unrolled_words = 128;
  if (!shape.counted() || shape.short_body() || count == 0 ||
      count > maximum_unrolled_words / shape.length || shape.fetch_sample ||
      shifted_fetches_.contains(shape.end) || shape.has_reentry || shape.has_tail_abort ||
      lce_endpoints_.contains(shape.end)) {
    return nullptr;
  }
  const auto words = std::span(instructions_).subspan(addresses_.at(shape.start), shape.length);
  const bool ordinary_body = std::ranges::all_of(words, [](const Instruction &op) {
    if (op.type == conditional_compute_type) {
      return branch_condition(op) == true_condition &&
             (op.compute.kind == ComputeKind::none || op.compute.kind == ComputeKind::mr_transfer ||
              fixed_multiplier(op.compute) ||
              (op.compute.kind == ComputeKind::alu && !floating_compute(op.compute)));
    }
    if (op.type == nop_type || counted_turn_index_update(op)) { return true; }
    return (single_memory_transfer(op) || op.type == parallel_memory_type) &&
           op.compute.kind == ComputeKind::none &&
           std::ranges::all_of(memory_moves(op), [](const MemoryMove &move) {
             return move.reg < 16 && !move.force_long &&
                    (!move.write || move.space != MemorySpace::program);
           });
  });
  return ordinary_body && can_admit_monotone_dag(shape) ? &shape : nullptr;
}

bool Lowering::issue_complete_long_counted(Values &values,
                                           const Instruction &setup,
                                           const LoopShape &shape,
                                           unsigned count,
                                           const CountedDagRing *ring,
                                           bool issue_stack,
                                           std::span<const MemoryRead> program_reads) {
  const auto words = std::span(instructions_).subspan(addresses_.at(shape.start), shape.length);
  const auto initial = values;
  LoopFrame frame{};
  if (issue_stack) {
    instruction(values, setup, false, builder_.getInt64(0));
    frame = active_loop(values, shape);
  }
  bool reads_program = false;
  for (unsigned turn = 0; turn < count; ++turn) {
    for (const auto &word : words) {
      builder_.SetCurrentDebugLocation(llvm::DILocation::get(
          module_.getContext(), word.address + 1, 0, function_->getSubprogram()));
      const MemoryRead *program_read = nullptr;
      if (!program_reads.empty()) {
        const auto index = (turn * words.size()) + (word.address - shape.start);
        if (program_reads[index].front() != nullptr) { program_read = &program_reads[index]; }
      }
      instruction(values,
                  word,
                  false,
                  builder_.getInt64(0),
                  {.cache_admitted = true,
                   .linear_dag = ring != nullptr || turn + 1 < count,
                   .program_read = program_read});
      reads_program |= program_data_access(word);
      if (turn + 1 != count) { continue; }
      if (ring != nullptr) { restore_counted_ring(values, initial, *ring, word); }
      if (issue_stack && word.address == shape.fetch_pc()) {
        builder_.CreateStore(builder_.getInt32(0), loop_cell(loop_counter_slot, frame.index));
        loop_pop(values, frame);
      }
    }
  }
  return reads_program;
}

void Lowering::emit_complete_long_counted(Values values,
                                          const Instruction &setup,
                                          const LoopShape &shape,
                                          unsigned count,
                                          const CountedDagRing *ring) {
  if (issue_complete_long_counted(values, setup, shape, count, ring)) {
    observe_program_cache_access();
  }
  auto *retired = builder_.getInt64(1 + (count * shape.length));
  credit(values, retired, retired, false);
  readmit(values, (shape.end + 1) & maximum_pc);
}

CountedDagUpdates Lowering::counted_dag_updates(const Values &values, const LoopShape &shape) {
  CountedDagUpdates updates{.forward = builder_.getTrue()};
  const auto wide = [&](llvm::Value *word) {
    return builder_.CreateZExt(word, builder_.getInt64Ty());
  };
  const auto append = [&](const Instruction &op, unsigned index, llvm::Value *raw) {
    auto *step = wide(raw);
    updates.forward =
        builder_.CreateAnd(updates.forward, builder_.CreateICmpSGE(raw, builder_.getInt32(0)));
    auto *&distance = updates.distances[index];
    distance = distance == nullptr ? step : builder_.CreateAdd(distance, step);
    updates.final_steps[index] = step;
    updates.last_updates[index] = &op;
  };
  const auto words = std::span(instructions_).subspan(addresses_.at(shape.start), shape.length);
  for (const auto &op : words) {
    if (op.type == index_modify_type) {
      append(op, index_modify(op).source, builder_.getInt32(static_cast<std::uint32_t>(op.word)));
    }
    for (const auto &move : memory_moves(op)) {
      if (move.addressing == MemoryAddressing::postmodified) {
        append(op,
               move.index,
               move.modifier ? values[modifier_value + *move.modifier]
                             : builder_.getInt32(move.address_operand));
      }
    }
  }
  return updates;
}

CountedDagRing
Lowering::counted_dag_ring(const Values &values, const CountedDagUpdates &updates, unsigned count) {
  CountedDagRing ring{.admitted = updates.forward, .last_updates = updates.last_updates};
  const auto wide = [&](llvm::Value *word) {
    return builder_.CreateZExt(word, builder_.getInt64Ty());
  };
  auto *last_word = builder_.getInt64(std::numeric_limits<std::uint32_t>::max());
  for (std::size_t index = 0; index < updates.distances.size(); ++index) {
    auto *distance = updates.distances[index];
    if (distance == nullptr) { continue; }
    auto *initial = wide(values[index_value + index]);
    auto *base = wide(values[base_value + index]);
    auto *length = wide(values[length_value + index]);
    auto *total = builder_.CreateMul(distance, builder_.getInt64(count));
    auto *prior =
        builder_.CreateAdd(initial, builder_.CreateSub(total, updates.final_steps[index]));
    // The final step is the sole wrap. Every earlier index is between the
    // initial and pre-terminal indices. One full length returns to the start.
    auto *bounded = builder_.CreateAnd(
        builder_.CreateICmpULT(builder_.CreateSub(initial, base), length),
        builder_.CreateAnd(builder_.CreateICmpULE(prior, last_word),
                           builder_.CreateICmpULT(builder_.CreateSub(prior, base), length)));
    ring.admitted = builder_.CreateAnd(
        ring.admitted, builder_.CreateAnd(builder_.CreateICmpEQ(total, length), bounded));
  }
  return ring;
}

void Lowering::admit_complete_long_counted(const Values &values, const Instruction &setup) {
  const auto *shape = complete_long_counted_shape(setup);
  if (shape == nullptr) { return; }
  const auto count =
      static_cast<unsigned>(static_cast<std::uint16_t>(setup.word >> immediate_count_shift));
  auto *cost = builder_.getInt64(1 + (count * shape->length));
  auto *budget =
      builder_.CreateAnd(builder_.CreateICmpUGE(values[instruction_remaining_value], cost),
                         builder_.CreateICmpUGE(values[cycle_remaining_value], cost));
  auto *admitted = builder_.CreateAnd(complete_counted_ready(values), budget);
  auto &context = module_.getContext();
  auto *body = llvm::BasicBlock::Create(context, "hardware.loop.complete", function_);
  auto *fallback = llvm::BasicBlock::Create(context, "hardware.loop.complete.exact", function_);
  auto *trajectory = llvm::BasicBlock::Create(context, "hardware.loop.complete.dag", function_);
  if (owner_events_possible()) {
    admitted = builder_.CreateAnd(admitted, builder_.CreateNot(owner_stop_pending()));
  }
  builder_.CreateCondBr(admitted, trajectory, fallback);
  builder_.SetInsertPoint(trajectory);
  const auto updates = counted_dag_updates(values, *shape);
  const auto ring = counted_dag_ring(values, updates, count);
  auto *rewind = llvm::BasicBlock::Create(context, "hardware.loop.complete.rewind", function_);
  auto *linear = llvm::BasicBlock::Create(context, "hardware.loop.complete.linear", function_);
  builder_.CreateCondBr(ring.admitted, rewind, linear);
  builder_.SetInsertPoint(rewind);
  emit_complete_long_counted(values, setup, *shape, count, &ring);
  builder_.SetInsertPoint(linear);
  auto *in_range = monotone_dag_turns(values, updates, builder_.getInt64(count - 1));
  builder_.CreateCondBr(in_range, body, fallback);
  builder_.SetInsertPoint(body);
  emit_complete_long_counted(values, setup, *shape, count, nullptr);
  builder_.SetInsertPoint(fallback);
}

void Lowering::admit_hardware_turns(const Values &values, const LoopShape &shape) {
  const auto frame = active_loop(values, shape);
  auto *length = builder_.getInt64(shape.length);
  auto *instructions = builder_.CreateUDiv(values[instruction_remaining_value], length);
  auto *available_cycles = values[cycle_remaining_value];
  if (shape.arithmetic() && !shape.short_body()) {
    // At most one terminating turn in this grant owes a two-cycle refill.
    available_cycles = builder_.CreateBinaryIntrinsic(
        llvm::Intrinsic::usub_sat, available_cycles, builder_.getInt64(loop_decode_distance));
  }
  auto *cycles = builder_.CreateUDiv(available_cycles, length);
  auto *turns = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, instructions, cycles);
  llvm::Value *count = nullptr;
  llvm::Value *steady = builder_.getTrue();
  if (shape.short_body()) {
    steady = builder_.CreateNot(short_flag(short_word(short_descriptor), short_startup));
  }
  if (shape.counted()) {
    count = builder_.CreateLoad(builder_.getInt32Ty(), loop_cell(loop_counter_slot, frame.index));
    // A raw zero represents 2^32 turns. The final turn always takes the exact path.
    llvm::Value *before_last = nullptr;
    if (shape.short_body()) {
      // Leave the fetch that pops the frame and starts draining buffered words to the exact path.
      before_last = builder_.CreateBinaryIntrinsic(
          llvm::Intrinsic::usub_sat, count, builder_.getInt32(shape.short_threshold()));
    } else {
      before_last = builder_.CreateSub(count, builder_.getInt32(1));
    }
    turns = builder_.CreateBinaryIntrinsic(
        llvm::Intrinsic::umin, turns, builder_.CreateZExt(before_last, builder_.getInt64Ty()));
  }
  auto *pending = builder_.CreateAnd(frame.metadata, builder_.getInt32(loop_repeat_scheduled));
  auto *clean = builder_.CreateAnd(
      builder_.CreateAnd(steady, builder_.CreateICmpEQ(pending, builder_.getInt32(0))),
      builder_.CreateICmpEQ(values[dag_history_value], builder_.getInt32(0)));
  SavedPlans saved;
  auto *memory =
      shape.address_units == 1 ? memory_admitted_ : plan_visa_banks(values, shape, turns, saved);
  auto *admitted = builder_.CreateAnd(
      builder_.CreateAnd(frame.matches, clean),
      builder_.CreateAnd(memory, builder_.CreateICmpNE(turns, builder_.getInt64(0))));
  admitted = builder_.CreateAnd(admitted, builder_.CreateNot(pending_mode_write(values)));
  const bool cache_admitted = groups_program_cache_access(shape);
  if (cache_admitted) {
    admitted = builder_.CreateAnd(admitted, builder_.CreateIsNull(load(8, cache_follower_slot)));
  }
  auto body = node("hardware.loop.body");
  auto *fallback = llvm::BasicBlock::Create(module_.getContext(), "hardware.loop.exact", function_);
  auto initial = values;
  initial[loop_grant_value] = turns;
  initial[loop_remaining_value] = turns;
  if (!saved.empty()) {
    body.incoming(initial, builder_.GetInsertBlock());
    builder_.CreateCondBr(admitted, body.block, fallback);
    emit_hardware_turns(body, frame, count, shape, {.linear_dag = true});
    for (const auto &[plan, original] : saved) { *plan = original; }
    builder_.SetInsertPoint(fallback);
    return;
  }
  if (cache_admitted && can_admit_linear_dag(shape)) {
    auto *select = llvm::BasicBlock::Create(module_.getContext(), "hardware.loop.dag", function_);
    builder_.CreateCondBr(admitted, select, fallback);
    builder_.SetInsertPoint(select);
    auto *linear = linear_dag_turns(values, shape, turns);
    const auto linear_body = node("hardware.loop.linear");
    body.incoming(initial, builder_.GetInsertBlock());
    if (can_admit_narrow_mac(shape)) {
      auto *width =
          llvm::BasicBlock::Create(module_.getContext(), "hardware.loop.width", function_);
      builder_.CreateCondBr(linear, width, body.block);
      builder_.SetInsertPoint(width);
      auto *inspect =
          llvm::BasicBlock::Create(module_.getContext(), "hardware.loop.inspect", function_);
      auto *ready = narrow_mac_turns(values, shape, turns);
      linear_body.incoming(initial, builder_.GetInsertBlock());
      builder_.CreateCondBr(ready, inspect, linear_body.block);
      builder_.SetInsertPoint(inspect);
      const auto &op = instructions_[addresses_.at(shape.start)];
      const auto [holds, sum] = mac_reduction(values, op, turns);
      auto *reduce =
          llvm::BasicBlock::Create(module_.getContext(), "hardware.loop.reduce", function_);
      linear_body.incoming(initial, builder_.GetInsertBlock());
      builder_.CreateCondBr(holds, reduce, linear_body.block);
      builder_.SetInsertPoint(reduce);
      emit_mac_reduction(sum, initial, frame, count, shape, turns);
    } else {
      linear_body.incoming(initial, builder_.GetInsertBlock());
      builder_.CreateCondBr(linear, linear_body.block, body.block);
    }
    emit_hardware_turns(
        linear_body, frame, count, shape, {.cache_admitted = true, .linear_dag = true});
  } else if (can_admit_monotone_dag(shape)) {
    auto *select =
        llvm::BasicBlock::Create(module_.getContext(), "hardware.loop.monotone", function_);
    builder_.CreateCondBr(admitted, select, fallback);
    builder_.SetInsertPoint(select);
    const auto updates = counted_dag_updates(values, shape);
    auto *linear = monotone_dag_turns(values, updates, turns);
    const auto linear_body = node("hardware.loop.linear");
    linear_body.incoming(initial, builder_.GetInsertBlock());
    body.incoming(initial, builder_.GetInsertBlock());
    builder_.CreateCondBr(linear, linear_body.block, body.block);
    emit_hardware_turns(linear_body, frame, count, shape, {.linear_dag = true});
  } else {
    body.incoming(initial, builder_.GetInsertBlock());
    builder_.CreateCondBr(admitted, body.block, fallback);
  }
  emit_hardware_turns(body, frame, count, shape, {.cache_admitted = cache_admitted});
  builder_.SetInsertPoint(fallback);
}

void Lowering::emit_hardware_turns(const Node &body,
                                   const LoopFrame &frame,
                                   llvm::Value *count,
                                   const LoopShape &shape,
                                   HardwareTurnPlan plan) {
  const auto start = addresses_.at(shape.start);
  builder_.SetInsertPoint(body.block);
  auto values = body.values();
  values[dag_history_value] = builder_.getInt32(0);
  values[extra_cycles_value] = builder_.getInt64(0);
  const auto words = std::span(instructions_).subspan(start, shape.length);
  auto *const status_before_turn = values[status_value];
  llvm::Value *done = builder_.getFalse();
  for (const auto &op : words) {
    builder_.SetCurrentDebugLocation(
        llvm::DILocation::get(module_.getContext(), op.address + 1, 0, function_->getSubprogram()));
    if (shape.arithmetic() && op.address == shape.condition_pc()) {
      done = branch_taken(condition(values, shape.term));
    }
    instruction(values, op, false, builder_.getInt64(0), plan);
  }
  auto *left = builder_.CreateSub(values[loop_remaining_value], builder_.getInt64(1));
  values[loop_remaining_value] = left;
  auto *account =
      llvm::BasicBlock::Create(module_.getContext(), "hardware.loop.account", function_);
  auto next_turn = values;
  if (plan.cache_admitted && fixed_multiplier(words.front().compute)) {
    // This unconditional read-only packet overwrites ordinary multiplier
    // flags without reading them. Keep sticky flags on every turn and the
    // latest ordinary flags on the exit.
    next_turn[status_value] = status_before_turn;
  }
  body.incoming(next_turn, builder_.GetInsertBlock());
  auto *again = builder_.CreateAnd(builder_.CreateNot(done),
                                   builder_.CreateICmpNE(left, builder_.getInt64(0)));
  builder_.CreateCondBr(again, body.block, account);
  builder_.SetInsertPoint(account);
  // The exact read-only packet cannot change MODE2 or the cache follower
  // latch. Publish its idempotent cache effect once for the admitted turns.
  if (plan.cache_admitted) { observe_program_cache_access(); }
  auto *turns = builder_.CreateSub(values[loop_grant_value], left);
  if (!shape.arithmetic()) {
    finish_counted_turns(values, frame, count, shape, turns);
    return;
  }
  auto *retired = builder_.CreateMul(turns, builder_.getInt64(shape.length));
  auto *finished =
      llvm::BasicBlock::Create(module_.getContext(), "hardware.loop.finished", function_);
  auto *prefix = llvm::BasicBlock::Create(module_.getContext(), "hardware.loop.prefix", function_);
  builder_.CreateCondBr(done, finished, prefix);
  builder_.SetInsertPoint(prefix);
  auto tail = values;
  credit(tail, retired, retired, false);
  jump(partial_[start], tail);
  builder_.SetInsertPoint(finished);
  loop_pop(values, frame);
  if (shape.short_body()) {
    auto *buffered = builder_.getInt64(shape.short_condition_tail());
    write_short(short_remaining, buffered);
    if (!variant_.interrupt_vectors.empty()) {
      const auto age = shape.short_condition_suffix() + 1;
      block_interrupt_after_loop_sample(
          values,
          builder_.CreateAdd(retired, builder_.getInt64(loop_interrupt_shadow_clocks - age)));
    }
    short_loop_observation(
        values,
        words.back(),
        shape,
        {.left = buffered, .old_status = values[status_value], .clocks = retired});
    credit(values, retired, retired, false);
    jump(partial_[start], values);
    return;
  }
  values[hazard_value] = builder_.getIntN(hazard_bits, 0);
  auto *refill = builder_.getInt64(
      loop_refill_live | (std::uint64_t{shape.end} << loop_refill_end_shift) | shape.start);
  overlapping_loop_fetches(values, (shape.end - 1) & maximum_pc, refill, RefillSample::whole_turn);
  auto *refill_clocks = builder_.CreateAdd(retired, builder_.getInt64(loop_decode_distance));
  overlapping_loop_fetches(values, shape.end, refill, RefillSample::instruction, refill_clocks);
  credit(values, retired, refill_clocks, false);
  readmit(values, (shape.end + 1) & maximum_pc);
}

bool Lowering::can_group_short_counted_tail(const LoopShape &shape, bool bounded) const {
  return groups_program_cache_access(shape, bounded) && variant_.layout.ordinary_regions &&
         !loop_address_writes_ && !shape.has_reentry && !shape.has_tail_abort &&
         !short_parents_.contains(shape.end) && !short_nested_.contains(shape.end) &&
         !lce_endpoints_.contains(shape.end) &&
         !reentry_calls_.contains(next_pc(instructions_[addresses_.at(shape.end)]));
}

void Lowering::finish_short_counted_tail(Values values,
                                         const LoopShape &shape,
                                         llvm::Value *count,
                                         llvm::Value *remaining) {
  const auto start = addresses_.at(shape.start);
  const auto threshold = shape.short_threshold();
  const auto tail_turns = threshold + 1;
  auto *span = builder_.getInt64(tail_turns);
  auto *descriptor = short_word(short_descriptor);
  auto *ready = builder_.CreateAnd(
      builder_.CreateICmpEQ(count, builder_.getInt32(threshold)),
      builder_.CreateAnd(builder_.CreateICmpEQ(remaining, span),
                         builder_.CreateNot(short_flag(descriptor, short_compact_count))));
  ready = builder_.CreateAnd(
      ready,
      builder_.CreateAnd(builder_.CreateICmpUGE(values[instruction_remaining_value], span),
                         builder_.CreateICmpUGE(values[cycle_remaining_value], span)));
  if (owner_events_possible()) {
    ready = builder_.CreateAnd(ready, builder_.CreateNot(owner_stop_pending()));
  }
  auto *terminal =
      llvm::BasicBlock::Create(module_.getContext(), "hardware.loop.short.tail", function_);
  partial_[start].incoming(values, builder_.GetInsertBlock());
  builder_.CreateCondBr(ready, terminal, partial_[start].block);
  builder_.SetInsertPoint(terminal);
  const auto &op = instructions_[start];
  builder_.SetCurrentDebugLocation(
      llvm::DILocation::get(module_.getContext(), op.address + 1, 0, function_->getSubprogram()));
  // Fetch1 expires the count on the first of these buffered packets.
  // Preserve the pop and interrupt shadow before issuing the rest.
  instruction(values, op, false, builder_.getInt64(0), {.cache_admitted = true});
  short_loop_counter(values, op.address, shape, descriptor);
  for (unsigned turn = 1; turn < tail_turns; ++turn) {
    instruction(values, op, false, builder_.getInt64(0), {.cache_admitted = true});
  }
  write_short(short_remaining, builder_.getInt64(0));
  write_short(
      short_descriptor,
      builder_.CreateAnd(descriptor, builder_.getInt64(~(short_startup | short_call_exit))));
  short_loop_observation(
      values,
      op,
      shape,
      {.left = builder_.getInt64(0), .old_status = values[status_value], .clocks = span});
  credit(values, span, span, false);
  readmit(values, next_pc(op));
}

void Lowering::finish_counted_turns(Values &values,
                                    const LoopFrame &frame,
                                    llvm::Value *count,
                                    const LoopShape &shape,
                                    llvm::Value *turns) {
  auto *retired = builder_.CreateMul(turns, builder_.getInt64(shape.length));
  auto *updated =
      count == nullptr
          ? nullptr
          : builder_.CreateSub(count, builder_.CreateTrunc(turns, builder_.getInt32Ty()));
  if (updated != nullptr) {
    builder_.CreateStore(updated, loop_cell(loop_counter_slot, frame.index));
  }
  llvm::Value *remaining = nullptr;
  if (shape.short_body() && shape.counted()) {
    // At a steady header, a whole turn leaves FADDR and DADDR at the same body addresses.
    remaining = builder_.CreateSub(short_word(short_remaining), retired);
    write_short(short_remaining, remaining);
  }
  credit(values, retired, retired, false);
  if (can_group_short_counted_tail(shape)) {
    finish_short_counted_tail(values, shape, updated, remaining);
  } else {
    finish_counted_prefix(values, shape, updated);
  }
}

void Lowering::finish_counted_prefix(Values &values, const LoopShape &shape, llvm::Value *count) {
  const auto start = addresses_.at(shape.start);
  if (count == nullptr || shape.short_body() || shape.fetch_sample || runtime_io_ ||
      loop_address_writes_ || hardware_ends_.size() != 1 || !variant_.layout.ordinary_regions ||
      memory_mode_ != CompileOptions::MemoryMode::exact) {
    jump(partial_[start], values);
    return;
  }
  const auto length = shape.length - loop_fetch_distance - 1;
  const auto prefix = std::span(instructions_).subspan(start, length);
  if (prefix.empty() || std::ranges::any_of(prefix.subspan(1), [&](const Instruction &op) {
        return sequencer_boundary(op.address);
      })) {
    jump(partial_[start], values);
    return;
  }
  // The final count is still live until Fetch1 samples the endpoint.
  // Issue its fixed-cost prefix under both remaining limits, then hand
  // the fetch, pop and tail to the exact sequencer.
  auto *retired = builder_.getInt64(length);
  auto *budget =
      builder_.CreateAnd(builder_.CreateICmpUGE(values[instruction_remaining_value], retired),
                         builder_.CreateICmpUGE(values[cycle_remaining_value], retired));
  auto *admitted = builder_.CreateAnd(budget, builder_.CreateICmpEQ(count, builder_.getInt32(1)));
  if (owner_events_possible()) {
    admitted = builder_.CreateAnd(admitted, builder_.CreateNot(owner_stop_pending()));
  }
  auto *terminal =
      llvm::BasicBlock::Create(module_.getContext(), "hardware.loop.terminal", function_);
  partial_[start].incoming(values, builder_.GetInsertBlock());
  builder_.CreateCondBr(admitted, terminal, partial_[start].block);
  builder_.SetInsertPoint(terminal);
  values[dag_history_value] = builder_.getInt32(0);
  for (const auto &op : prefix) {
    builder_.SetCurrentDebugLocation(
        llvm::DILocation::get(module_.getContext(), op.address + 1, 0, function_->getSubprogram()));
    instruction(values, op, false, builder_.getInt64(0));
  }
  credit(values, retired, retired, false);
  jump(partial_[start + length], values);
}

void Lowering::finish_instruction(Values values,
                                  const Instruction &op,
                                  std::uint32_t next,
                                  bool partial) {
  if (flush_cache(op)) {
    // The internal window uses one effect clock, addressed in short words in VISA.
    constexpr std::uint32_t internal_first = 0x80000;
    constexpr std::uint32_t internal_end = 0x100000;
    const auto address = op.instruction_set == InstructionSet::visa ? op.address / 2 : op.address;
    const bool internal = address >= internal_first && address < internal_end;
    auto *latency = builder_.CreateGEP(builder_.getInt64Ty(),
                                       function_->getArg(unit_controls),
                                       builder_.getInt64(cache_flush_latency));
    builder_.CreateStore(builder_.getInt64(internal ? 1 : 2), latency);
    exit(values, builder_.getInt32(next), NativeExit::cache_flush);
  } else if (idle(op)) {
    exit(values, builder_.getInt32(next), NativeExit::sleeping);
  } else if (writes_mode(op) && (unit_.mask & supported_mode_data_bits) != 0 &&
             addresses_.contains(next)) {
    finish_mode_write(values, next, partial);
  } else {
    finish(values, next, partial);
  }
}

void Lowering::finish_mode_write(Values values, std::uint32_t next, bool partial) {
  auto *context = builder_.CreateAnd(load(32, mode_slot), builder_.getInt32(unit_.mask));
  auto *resume = llvm::BasicBlock::Create(module_.getContext(), "mode.transition", function_);
  auto *unchanged = llvm::BasicBlock::Create(module_.getContext(), "mode.unchanged", function_);
  builder_.CreateCondBr(
      builder_.CreateICmpNE(context, builder_.getInt32(context_)), resume, unchanged);
  builder_.SetInsertPoint(resume);
  exit(values, builder_.getInt32(next), NativeExit::mode_transition);
  builder_.SetInsertPoint(unchanged);
  finish(values, next, partial);
}

void Lowering::observe_program_cache_access() {
  auto *controls = load(32, cache_allocation_controls_slot);
  auto *possible = builder_.CreateZExt(builder_.CreateIsNull(controls), builder_.getInt64Ty());
  auto *marker = builder_.CreateGEP(builder_.getInt64Ty(),
                                    function_->getArg(unit_controls),
                                    builder_.getInt64(cache_possible_fill));
  auto *before = builder_.CreateLoad(builder_.getInt64Ty(), marker);
  builder_.CreateStore(builder_.CreateOr(before, possible), marker);
}

void Lowering::finish(Values values, std::uint32_t next, bool partial) {
  const auto target = addresses_.find(next);
  if (target != addresses_.end()) {
    const auto i = target->second;
    if (hardware_grants_.contains(next) || complete_short_mac_shape(instructions_[i]) != nullptr ||
        complete_long_counted_shape(instructions_[i]) != nullptr || outer_counted_.contains(next)) {
      jump(admission_[i], values);
    } else if (sequencer_boundary(next)) {
      jump(partial_[i], values);
    } else if (partial && loop_headers_.contains(i)) {
      partial_[i].incoming(values, builder_.GetInsertBlock());
      admission_[i].incoming(values, builder_.GetInsertBlock());
      builder_.CreateCondBr(values[tail_value], partial_[i].block, admission_[i].block);
    } else {
      jump(partial ? partial_[i] : fast_entry_[i], values);
    }
    return;
  }
  if (partitions_.spans.contains(next)) {
    // The successor admits the live budgets, including an exact stop, so
    // the saved root always contains the PC to be resumed.
    transfer(values, next);
    return;
  }
  auto *bound = llvm::BasicBlock::Create(module_.getContext(), "cold.bound", function_);
  auto *missing = llvm::BasicBlock::Create(module_.getContext(), "cold.undeclared", function_);
  llvm::Value *done = builder_.CreateOr(
      builder_.CreateICmpEQ(values[instruction_remaining_value], builder_.getInt64(0)),
      builder_.CreateICmpEQ(values[cycle_remaining_value], builder_.getInt64(0)));
  if (partial && owner_events_possible()) { done = builder_.CreateOr(done, owner_stop_pending()); }
  builder_.CreateCondBr(done, bound, missing);
  builder_.SetInsertPoint(bound);
  exit(values, builder_.getInt32(next), NativeExit::bound);
  builder_.SetInsertPoint(missing);
  exit(values, builder_.getInt32(next), NativeExit::undeclared);
}

void Lowering::readmit(const Values &values, std::uint32_t next) {
  const auto successor = addresses_.find(next);
  if (successor == addresses_.end()) {
    finish(values, next, false);
  } else {
    jump(admission_[successor->second], values);
  }
}

void Lowering::transfer(const Values &values, std::uint32_t address) {
  auto found = transfers_.find(address);
  if (found == transfers_.end()) {
    auto *target = abi_.successor(unit_, address);
    if (target == nullptr) {
      exit(values, builder_.getInt32(address), NativeExit::indirect);
      return;
    }
    found =
        transfers_.emplace(address, Transfer{.source = node("transfer"), .target = target}).first;
  }
  jump(found->second.source, values);
}

void Lowering::emit_exit(const Node &source,
                         llvm::Value *pc,
                         llvm::Value *reason,
                         llvm::Function *target) {
  builder_.SetInsertPoint(source.block);
  const auto values = source.values();
  if (owner_io_boundaries_) {
    builder_.CreateStore(values[retirement_stamp_value], retirement_stamp_address());
  }
  for (const auto reg : written_) {
    if (reg < pinned_registers) { continue; }
    store(builder_.CreateExtractElement(values[reg], builder_.getInt32(0)), data_slot(0, reg));
    if ((context_ & simd_mode) != 0 || y_written_.contains(reg)) {
      store(builder_.CreateExtractElement(values[reg], builder_.getInt32(1)), data_slot(1, reg));
    }
  }
  for (const auto index : dag_written_) {
    const auto bank = (context_ & dag_bank_mode(index & 15)) != 0 ? 1U : 0U;
    store(values[index_value + index], dag_slot(bank, index & 15, index / 16));
  }
  for (unsigned bank = 0; bank < accumulator_banks; ++bank) {
    if (!accumulator_written_[bank]) { continue; }
    spill_accumulator(bank, values[accumulator_value + bank]);
  }
  if (uses_fifo_) { spill_fifo(values); }
  if (stack_written_) {
    store(builder_.CreateTrunc(values[pc_stack_depth_value], builder_.getInt8Ty()),
          stack_depth_slot);
  }
  if (stack_written_ || interrupt_latch_written_) {
    store(values[interrupt_latch_value], interrupt_latch_slot);
  }
  std::vector<llvm::Value *> args{
      function_->getArg(unit_pointers),
      function_->getArg(unit_controls),
      values[instruction_remaining_value],
      values[cycle_remaining_value],
      values[cycle_overrun_value],
      pc,
      target != nullptr ? pc : builder_.getInt32(entry_address_),
      function_->getArg(unit_mode),
      builder_.CreateOr(
          builder_.CreateZExt(values[hazard_value], builder_.getInt32Ty()),
          builder_.CreateShl(values[dag_history_value], builder_.getInt32(hazard_bits))),
      reason};
  for (unsigned reg = 0; reg < pinned_registers; ++reg) { args.push_back(values[reg]); }
  args.push_back(values[status_value]);
  args.push_back(values[sticky_value]);
  abi_.leave(builder_, unit_, args, target);
}

std::vector<BlockCost> Lowering::block_costs() const {
  std::set<std::uint32_t> leaders(variant_.entries.begin(), variant_.entries.end());
  leaders.insert(delay_slots_.begin(), delay_slots_.end());
  for (const auto &vector : variant_.interrupt_vectors) { leaders.insert(vector.vector); }
  std::vector<BlockCost> result(instructions_.size());
  for (const auto &op : instructions_) {
    if (transfer_branch(op) && !indirect_branch(op)) { leaders.insert(branch_target(op)); }
  }
  for (std::size_t i = instructions_.size(); i != 0; --i) {
    const auto index = i - 1;
    const auto &op = instructions_[index];
    if (sequencer_boundary(op.address)) {
      leaders.insert(op.address);
      continue;
    }
    if (idle(op)) { continue; }
    if (branch(op)) {
      result[index].cycles += branch_penalty;
      if (((op.word >> condition_shift) & true_condition) != true_condition) {
        ++result[index].cycles;
      }
      continue;
    }
    if (i < instructions_.size() && next_pc(op) == instructions_[i].address &&
        !leaders.contains(instructions_[i].address)) {
      result[index].instructions += result[i].instructions;
      result[index].cycles += result[i].cycles;
    }
  }
  return result;
}

void Lowering::load_dag(unsigned reg) {
  if (dag_[reg] != nullptr) { return; }
  const auto bank = (context_ & dag_bank_mode(reg & 15)) != 0 ? 1U : 0U;
  dag_[reg] = load(32, dag_slot(bank, reg & 15, reg / 16));
}

void Lowering::plan_dag_write(unsigned reg) {
  const auto slot = dag_number(reg);
  load_dag(slot);
  dag_written_.insert(slot);
  if (dag_base_register(reg)) {
    const auto index = reg & 15;
    load_dag(index);
    dag_written_.insert(index);
  }
}

void Lowering::load_modified_index(const Instruction &op) {
  const auto modify = index_modify(op);
  dag_written_.insert(modify.destination);
  interrupt_latch_written_ |= (modify.source & 7) == 7;
  for (const auto reg :
       {modify.source, modify.destination, 32 + modify.source, 48 + modify.source}) {
    load_dag(reg);
  }
  if (op.type == register_modify_type) { load_dag(16 + modify.modifier); }
}

void Lowering::load_indices() {
  for (const auto &op : instructions_) {
    const auto destination = loaded_register(op);
    if (dag_register(destination)) { plan_dag_write(destination); }
    if (frame_restore(op)) { plan_dag_write(stack_pointer_ureg); }
    const auto source = source_register(op);
    if (dag_register(source)) { load_dag(dag_number(source)); }
    if (indirect_branch(op)) {
      load_dag(branch_index(op));
      load_dag(16 + branch_modifier(op));
    }
    for (const auto &move : memory_moves(op)) { load_memory_indices(move); }
    if (modifies_index(op)) { load_modified_index(op); }
  }
}

void Lowering::load_memory_indices(const MemoryMove &move) {
  interrupt_latch_written_ |= move.force_long;
  if (dag_register(move.reg)) {
    for (const auto reg : {move.reg, move.reg ^ 1}) {
      if (move.write) {
        load_dag(dag_number(reg));
      } else {
        plan_dag_write(reg);
      }
    }
  }
  if (move.addressing == MemoryAddressing::absolute) { return; }
  load_dag(move.index);
  if (move.modifier) { load_dag(16 + *move.modifier); }
  if (move.addressing != MemoryAddressing::postmodified) { return; }
  dag_written_.insert(move.index);
  if ((context_ & circular_mode) == 0) { return; }
  load_dag(static_cast<unsigned>(base_value - index_value) + move.index);
  load_dag(static_cast<unsigned>(length_value - index_value) + move.index);
  interrupt_latch_written_ |= (move.index & 7) == 7;
}

void Lowering::plan_loops() {
  for (std::size_t end = 0; end < instructions_.size(); ++end) {
    const auto &op = instructions_[end];
    if (op.type != direct_branch_type || (op.word & call_branch) != 0 ||
        flag_condition(branch_condition(op)) || sequencer_boundary(op.address)) {
      continue;
    }
    const auto header = addresses_.find(branch_target(op));
    if (header == addresses_.end() || header->second > end) { continue; }
    const auto start = header->second;
    const auto count = end - start + 1;
    const bool conditional = ((op.word >> condition_shift) & true_condition) != true_condition;
    if ((count == 1 && conditional) || costs_[start].instructions != count) { continue; }
    // A FIFO refusal needs the exact retired prefix, including completed turns.
    bool linear = true;
    for (std::size_t i = start; i < end; ++i) {
      linear = linear && next_pc(instructions_[i]) == instructions_[i + 1].address &&
               !branch(instructions_[i]) && !dag_register(loaded_register(instructions_[i])) &&
               !stack_register(loaded_register(instructions_[i])) &&
               !writes_astat(instructions_[i]) && !reads_emuclk(instructions_[i]) &&
               !shift::fifo_transfer(instructions_[i].compute);
    }
    if (!linear) { continue; }
    const bool stall = conditional && (condition_hazard(instructions_[end - 1]) &
                                       condition_hazard_mask(branch_condition(op))) != 0;
    loop_headers_.emplace(start, end);
    loop_ends_.emplace(
        end,
        BlockCost{.instructions = count, .cycles = count + branch_penalty + (stall ? 1U : 0U)});
  }
}

// Prove each accumulator's source independently for one inner turn.
// A term carries the instruction that loaded its bounded PM operand.
class OuterFractionalProof {
public:
  bool accepts(const Instruction &op) {
    switch (op.compute.kind) {
      case ComputeKind::none: break;
      case ComputeKind::alu: origins_.fill(nullptr); break;
      case ComputeKind::mr_transfer:
        if (!seed(op.compute)) { return false; }
        break;
      case ComputeKind::multiplier:
        if (!multiplier(op.compute)) { return false; }
        break;
      default: return false;
    }
    for (const auto &move : memory_moves(op)) {
      if (!move.write) {
        origins_.at(move.reg) = move.space == MemorySpace::program ? &op : nullptr;
      }
    }
    return true;
  }

  [[nodiscard]] bool has_product() const { return has_product_; }

private:
  struct Chain {
    bool active{}, clear{};
    unsigned terms{};
    const Instruction *first{};
  };

  bool seed(const Compute &compute) {
    constexpr unsigned transfer_write = 1U << 16;
    constexpr unsigned transfer_bank = 4;
    auto &chain = chains_[unsigned{(compute.opcode & transfer_bank) != 0}];
    if (!chain.clear || (compute.raw & transfer_write) == 0 ||
        (compute.opcode & (transfer_bank - 1)) != 1) {
      return false;
    }
    chain.clear = false;
    return true;
  }

  bool product(const Compute &compute, Chain &chain) {
    constexpr auto signed_fraction = fractional_product | product_signed_x | product_signed_y;
    const auto opcode = compute.opcode;
    if ((opcode & signed_fraction) != signed_fraction || (opcode & destination_mr) == 0 ||
        (opcode & 1U) != 0) {
      return false;
    }
    if (opcode < mac_opcode) { chain = {.active = true}; }
    const auto *left = origins_.at(compute.inputs[0]);
    const auto *right = origins_.at(compute.inputs[1]);
    const auto *coefficient = right != nullptr ? right : left;
    if (!chain.active || coefficient == nullptr || chain.terms >= 2 || chain.first == coefficient) {
      return false;
    }
    if (chain.terms == 0) { chain.first = coefficient; }
    ++chain.terms;
    chain.clear = false;
    has_product_ = true;
    return true;
  }

  bool multiplier(const Compute &compute) {
    const auto opcode = compute.opcode;
    auto &chain = chains_[unsigned{(opcode & background_mr) != 0}];
    if (opcode >= product_opcode) { return product(compute, chain); }
    if ((opcode & ~background_mr) == clear_mrf_opcode) {
      chain = {.active = true, .clear = true};
      return true;
    }
    if (!chain.active) { return false; }
    if (opcode < clear_mrf_opcode && (opcode & destination_mr) == 0) {
      origins_.at(compute.outputs[0]) = nullptr;
      return true;
    }
    if (opcode < round_mr_opcode || (opcode & 1U) == 0) { return false; }
    // Rounding may consume the remaining headroom. Require a new seed
    // before accumulating any further products.
    chain.terms = 2;
    chain.clear = false;
    if ((opcode & destination_mr) == 0) { origins_.at(compute.outputs[0]) = nullptr; }
    return true;
  }

  std::array<Chain, accumulator_banks> chains_{};
  std::array<const Instruction *, 16> origins_{};
  bool has_product_{};
};

bool Lowering::outer_q31_chains(const OuterCountedLoop &outer) const {
  if (!outer.program_invariant || !immutable_outer_program() ||
      std::ranges::any_of(variant_.layout.regions, [](const RegionLayout &region) {
        return region.space == MemorySpace::program && !is_instruction_view(region.view) &&
               region.view != MemoryView::normal_word;
      })) {
    return false;
  }
  OuterFractionalProof proof;
  const auto &shape = *outer.body;
  const auto words = std::span(instructions_).subspan(addresses_.at(shape.start), shape.length);
  for (const auto &op : words) {
    if (!proof.accepts(op)) { return false; }
  }
  return proof.has_product();
}

llvm::Value *Lowering::outer_q31_range(std::span<const MemoryRead> reads, unsigned words) {
  llvm::Value *valid = builder_.getTrue();
  for (std::size_t start = 0; start < reads.size(); start += words) {
    llvm::Value *largest = builder_.getInt32(0);
    llvm::Value *second = builder_.getInt32(0);
    for (const auto &packet : reads.subspan(start, words)) {
      if (packet.front() == nullptr) { continue; }
      auto *word = builder_.CreateTrunc(packet.front(), builder_.getInt32Ty());
      auto *magnitude =
          builder_.CreateBinaryIntrinsic(llvm::Intrinsic::abs, word, builder_.getFalse());
      auto *lower = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, magnitude, largest);
      second = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umax, second, lower);
      largest = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umax, largest, magnitude);
    }
    auto *total = builder_.CreateAdd(builder_.CreateZExt(largest, builder_.getInt64Ty()),
                                     builder_.CreateZExt(second, builder_.getInt64Ty()));
    // The largest signed MR1 seed is 2^62 - 2^31. Two distinct
    // coefficient terms totaling at most 2^31 add at most 2^62.
    // The negative rail is inclusive and the positive rail leaves room to round.
    constexpr auto coefficient_limit = std::uint64_t{1} << (mr_limb_bits - 1);
    auto *safe = builder_.CreateICmpULE(total, builder_.getInt64(coefficient_limit));
    valid = builder_.CreateAnd(valid, safe);
  }
  return valid;
}

bool Lowering::immutable_outer_program() const {
  if ((context_ & simd_mode) != 0) { return false; }
  const auto &regions = variant_.layout.regions;
  // The owner can change coefficient words between native calls. Within a
  // grant, disallow every writable view of the same canonical storage.
  return std::ranges::none_of(regions, [&](const RegionLayout &pm) {
    return pm.space == MemorySpace::program &&
           std::ranges::any_of(regions, [&](const RegionLayout &region) {
             return region.storage_id == pm.storage_id && region.writable;
           });
  });
}

std::vector<MemoryRead> Lowering::preread_outer_program(Values values,
                                                        const LoopShape &shape,
                                                        const CountedDagRing &ring,
                                                        unsigned count) {
  const auto initial = values;
  const auto words = std::span(instructions_).subspan(addresses_.at(shape.start), shape.length);
  std::vector<MemoryRead> reads(count * words.size());
  // Project the verified DAG trajectory while leaving architectural
  // writeback and cache publication to the counted issue path.
  for (unsigned turn = 0; turn < count; ++turn) {
    for (const auto &op : words) {
      for (const auto &move : memory_moves(op)) {
        if (move.space == MemorySpace::program) {
          const auto operands = memory_operands(values, op, move, false);
          reads[(turn * words.size()) + (op.address - shape.start)] =
              memory_transfer(values, op, move, operands);
        }
        if (move.addressing == MemoryAddressing::postmodified) {
          postmodify_memory(values, move, builder_.getTrue(), true);
        }
      }
      if (modifies_index(op)) { modify_instruction(values, op, true); }
      if (turn + 1 == count) { restore_counted_ring(values, initial, ring, op); }
    }
  }
  return reads;
}

bool Lowering::outer_counted_packet(const Instruction &op) const {
  if (sequencer_boundary(op.address)) { return false; }
  if (counted_turn_index_update(op) || op.type == nop_type) { return true; }
  if (op.type == conditional_compute_type && branch_condition(op) == true_condition) {
    return !shift::fifo_transfer(op.compute) && !floating_compute(op.compute);
  }
  return single_memory_transfer(op) && !program_data_access(op) &&
         std::ranges::all_of(memory_moves(op), [](const MemoryMove &move) {
           return move.reg < 16 && !move.force_long &&
                  move.addressing != MemoryAddressing::postmodified;
         });
}

std::optional<OuterCountedLoop> Lowering::outer_short_mac(std::size_t first,
                                                          std::size_t last) const {
  constexpr unsigned prefix_words = 4;
  if (last - first <= prefix_words + 2) { return std::nullopt; }
  const auto &copy = instructions_[first];
  const auto &advance = instructions_[first + 1];
  const auto &clear = instructions_[first + 2];
  const auto &preload = instructions_[first + 3];
  const auto &setup = instructions_[first + prefix_words];
  const auto *shape = complete_short_mac_shape(setup);
  const bool bounded = shape == nullptr || !immutable_outer_program();
  if (bounded) { shape = complete_short_mac_shape(setup, true); }
  if (shape == nullptr || !outer_counted_packet(clear) || copy.type != register_move_type ||
      copy.compute.kind != ComputeKind::none || branch_condition(copy) != true_condition ||
      sequencer_boundary(copy.address) || !counted_turn_index_update(advance) ||
      sequencer_boundary(advance.address)) {
    return std::nullopt;
  }
  const auto &packet = instructions_[addresses_.at(shape->start)];
  const auto [data, program] = memory_moves(packet).transfers;
  const auto copy_registers = register_move(copy);
  constexpr unsigned first_index_register = 0x10;
  const auto origin_register = copy_registers.source;
  if (origin_register < first_index_register || origin_register >= first_index_register + 16 ||
      copy_registers.destination != first_index_register + data.index) {
    return std::nullopt;
  }
  const auto origin = origin_register - first_index_register;
  const auto step = static_cast<std::uint32_t>(advance.word);
  if (origin == data.index || origin == program.index || index_modify(advance).source != origin ||
      step == 0 || step > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
    return std::nullopt;
  }
  const auto bank = packet.compute.opcode & background_mr;
  constexpr unsigned compute_bits = 23;
  const auto tail_index = addresses_.at(shape->end) + 1;
  if (tail_index + 2 >= last || clear.compute.kind != ComputeKind::multiplier ||
      clear.compute.opcode != (clear_mrf_opcode | bank) || preload.type != parallel_memory_type ||
      preload.compute.kind != ComputeKind::none || sequencer_boundary(preload.address) ||
      (preload.word >> compute_bits) != (packet.word >> compute_bits)) {
    return std::nullopt;
  }
  for (auto index = first; index < last; ++index) {
    if (next_pc(instructions_[index]) != instructions_[index + 1].address) { return std::nullopt; }
  }
  const auto tail = std::span(instructions_).subspan(tail_index, last - tail_index);
  if (!outer_short_mac_tail(tail, packet, origin)) { return std::nullopt; }
  const auto *store = bounded ? bounded_mac_store(tail.subspan(3), packet, origin) : nullptr;
  if (bounded && store == nullptr) { return std::nullopt; }
  return OuterCountedLoop{.setup = &setup,
                          .backedge = &instructions_[last],
                          .body = shape,
                          .short_preload = &preload,
                          .input_index = origin,
                          .input_step = step,
                          .bounded_store = store};
}

bool Lowering::outer_short_mac_tail(std::span<const Instruction> tail,
                                    const Instruction &packet,
                                    unsigned input_index) const {
  const auto &last_mac = tail.front();
  if (last_mac.type != conditional_compute_type || last_mac.compute.raw != packet.compute.raw ||
      branch_condition(last_mac) != true_condition || sequencer_boundary(last_mac.address)) {
    return false;
  }
  const auto bank = packet.compute.opcode & background_mr;
  constexpr unsigned round_to_mr = round_mr_opcode | destination_mr | 1U;
  constexpr unsigned saturate_signed_fraction = fractional_product | 1U;
  const auto matches = [&](const Instruction &op, unsigned opcode) {
    return op.type == conditional_compute_type && op.compute.kind == ComputeKind::multiplier &&
           op.compute.opcode == (opcode | bank) && branch_condition(op) == true_condition;
  };
  if (!matches(tail[1], round_to_mr) || !matches(tail[2], saturate_signed_fraction)) {
    return false;
  }
  const auto moves = memory_moves(packet);
  const auto data_index = moves.transfers[0].index;
  const auto program_index = moves.transfers[1].index;
  return std::ranges::all_of(tail.subspan(1), [=, this](const Instruction &op) {
    if (!outer_counted_packet(op)) { return false; }
    if (!modifies_index(op)) { return true; }
    const auto destination = index_modify(op).destination;
    return destination != input_index && destination != data_index && destination != program_index;
  });
}

const Instruction *Lowering::bounded_mac_store(std::span<const Instruction> tail,
                                               const Instruction &packet,
                                               unsigned input_index) const {
  const Instruction *store = nullptr;
  unsigned updated_index = 16;
  for (const auto &op : tail) {
    if (counted_turn_index_update(op)) {
      if (updated_index != 16 || static_cast<std::uint32_t>(op.word) != 1) { return nullptr; }
      updated_index = index_modify(op).source;
      continue;
    }
    const auto moves = memory_moves(op);
    if (moves.count == 0) { continue; }
    const auto &move = moves.transfers[0];
    if (store != nullptr || updated_index != 16 || moves.count != 1 || !move.write ||
        move.space != MemorySpace::data || move.addressing != MemoryAddressing::indexed_offset ||
        move.modifier || move.address_operand != 0 || op.compute.kind != ComputeKind::none ||
        move.index == input_index || (context_ & reverse_mode(move.index)) != 0) {
      return nullptr;
    }
    store = &op;
  }
  if (store == nullptr || memory_moves(*store).transfers[0].index != updated_index) {
    return nullptr;
  }
  const auto bank_available = [&](const MemoryMove &move) {
    for (std::size_t region = 0; region < variant_.layout.regions.size(); ++region) {
      if (native_mac_bank(move, region)) { return true; }
    }
    return false;
  };
  return std::ranges::all_of(memory_moves(packet), bank_available) &&
                 bank_available(memory_moves(*store).transfers[0])
             ? store
             : nullptr;
}

bool Lowering::native_mac_bank(const MemoryMove &move, std::size_t region) const {
  const auto &layout = variant_.layout.regions[region];
  return layout.space == move.space && layout.view == MemoryView::normal_word &&
         layout.count != 0 && layout.byte_stride == sizeof(std::uint32_t) &&
         native_backing(layout, move.write) &&
         (move.write ? layout.writable && !aliases_code(variant_, region) : layout.readable);
}

MacWindow Lowering::mac_window(const MemoryMove &move,
                               llvm::Value *first,
                               llvm::Value *width_end,
                               unsigned step) {
  MacWindow window{.pointer = llvm::PoisonValue::get(builder_.getPtrTy()),
                   .turns = builder_.getInt64(0),
                   .storage = builder_.getInt32(0)};
  for (std::size_t region = 0; region < variant_.layout.regions.size(); ++region) {
    if (!native_mac_bank(move, region)) { continue; }
    const auto &layout = variant_.layout.regions[region];
    auto *start = builder_.getInt64(layout.first);
    auto *end = builder_.getInt64(layout.first + layout.count - 1);
    auto *inside = builder_.CreateAnd(builder_.CreateICmpUGE(first, start),
                                      builder_.CreateICmpULE(width_end, end));
    auto *index = builder_.CreateSub(first, start);
    auto *address =
        builder_.CreateGEP(builder_.getInt32Ty(), memory_binding(region, move.write), index);
    auto *turns = builder_.getInt64(1);
    llvm::Value *available = turns;
    if (step != 0) {
      auto *space = builder_.CreateSub(end, width_end);
      available = builder_.CreateAdd(builder_.CreateUDiv(space, builder_.getInt64(step)), turns);
    }
    window.pointer = builder_.CreateSelect(inside, address, window.pointer);
    window.turns = builder_.CreateSelect(inside, available, window.turns);
    window.storage =
        builder_.CreateSelect(inside, builder_.getInt32(layout.storage_id), window.storage);
  }
  return window;
}

std::optional<OuterCountedLoop> Lowering::outer_counted_loop(std::size_t first,
                                                             std::size_t last) const {
  if (const auto short_mac = outer_short_mac(first, last)) { return short_mac; }
  if (runtime_io_) { return std::nullopt; }
  OuterCountedLoop outer{.backedge = &instructions_[last]};
  std::set<unsigned> outside_indices;
  for (auto index = first; index < last; ++index) {
    const auto &op = instructions_[index];
    if (next_pc(op) != instructions_[index + 1].address) { return std::nullopt; }
    if (outer.setup == nullptr && loop_setup(op)) {
      outer.body = complete_long_counted_shape(op);
      if (outer.body == nullptr) { return std::nullopt; }
      const auto end = addresses_.at(outer.body->end);
      if (end >= last || next_pc(instructions_[end]) != instructions_[end + 1].address) {
        return std::nullopt;
      }
      outer.setup = &op;
      index = end;
      continue;
    }
    if (!outer_counted_packet(op)) { return std::nullopt; }
    if (modifies_index(op)) { outside_indices.insert(index_modify(op).source); }
  }
  if (outer.setup == nullptr) { return std::nullopt; }
  const auto start = addresses_.at(outer.body->start);
  const auto words = std::span(instructions_).subspan(start, outer.body->length);
  outer.program_invariant = std::ranges::none_of(words, [&](const Instruction &op) {
    return std::ranges::any_of(memory_moves(op), [&](const MemoryMove &move) {
      return move.space == MemorySpace::program && move.addressing != MemoryAddressing::absolute &&
             outside_indices.contains(move.index);
    });
  });
  const auto shares_index = [&](const Instruction &op) {
    if (modifies_index(op)) { return outside_indices.contains(index_modify(op).source); }
    return std::ranges::any_of(memory_moves(op), [&](const MemoryMove &move) {
      return move.addressing == MemoryAddressing::postmodified &&
             outside_indices.contains(move.index);
    });
  };
  return std::ranges::any_of(words, shares_index) ? std::nullopt
                                                  : std::optional<OuterCountedLoop>{outer};
}

void Lowering::plan_outer_counted_loops() {
  if (code_transitions_ || !variant_.layout.ordinary_regions ||
      memory_mode_ != CompileOptions::MemoryMode::exact) {
    return;
  }
  constexpr std::size_t maximum_outer_words = 64;
  for (const auto &branch : instructions_) {
    if (branch.type != direct_branch_type || !jump_instruction(branch) || delayed(branch) ||
        loop_abort(branch) || branch.compute.kind != ComputeKind::none ||
        observes_not_lce(branch) || flag_condition(branch_condition(branch)) ||
        sequencer_boundary(branch.address)) {
      continue;
    }
    const auto start = addresses_.find(branch_target(branch));
    const auto end = addresses_.at(branch.address);
    if (start == addresses_.end() || start->second >= end ||
        end - start->second > maximum_outer_words ||
        (condition_hazard(instructions_[end - 1]) &
         condition_hazard_mask(branch_condition(branch))) != 0) {
      continue;
    }
    if (const auto outer = outer_counted_loop(start->second, end)) {
      outer_counted_.emplace(start->first, *outer);
    }
  }
  if (!outer_counted_.empty()) { plan_memory_aliases(); }
}

llvm::Value *Lowering::complete_counted_ready(const Values &values, bool bounded) {
  auto *empty = builder_.CreateAnd(builder_.CreateIsNull(load(8, loop_address_depth_slot)),
                                   builder_.CreateIsNull(load(8, loop_counter_depth_slot)));
  for (const auto slot : {delayed_target_slot, loop_refill_slot, return_loop_tail_slot}) {
    empty = builder_.CreateAnd(empty, builder_.CreateIsNull(load(64, slot)));
  }
  for (const auto word : {short_remaining, short_parent_remaining, short_addresses}) {
    empty = builder_.CreateAnd(empty, builder_.CreateIsNull(short_word(word)));
  }
  auto *clean = builder_.CreateAnd(builder_.CreateIsNull(values[dag_history_value]),
                                   builder_.CreateNot(pending_mode_write(values)));
  auto *admitted = builder_.CreateAnd(empty, clean);
  if (!bounded) { admitted = builder_.CreateAnd(admitted, memory_admitted_); }
  admitted = builder_.CreateAnd(admitted, builder_.CreateIsNull(load(8, cache_follower_slot)));
  admitted =
      builder_.CreateAnd(admitted,
                         builder_.CreateICmpULT(values[pc_stack_depth_value],
                                                builder_.getInt32(Registers::pc_stack_capacity)));
  return admitted;
}

void Lowering::admit_outer_counted(const Values &values,
                                   const Instruction &start,
                                   const OuterCountedLoop &outer) {
  if (outer.short_preload != nullptr) {
    admit_outer_short_mac(values, start, outer);
    return;
  }
  const auto count =
      static_cast<unsigned>(static_cast<std::uint16_t>(outer.setup->word >> immediate_count_shift));
  const auto words = addresses_.at(outer.backedge->address) - addresses_.at(start.address) + 1;
  const auto issued = words + ((std::size_t{count} - 1) * outer.body->length);
  const BlockCost cost{.instructions = issued, .cycles = issued + branch_penalty};
  auto *instructions = builder_.CreateUDiv(values[instruction_remaining_value],
                                           builder_.getInt64(cost.instructions));
  auto *clocks = builder_.CreateUDiv(values[cycle_remaining_value], builder_.getInt64(cost.cycles));
  auto *turns = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, instructions, clocks);
  auto *admitted =
      builder_.CreateAnd(complete_counted_ready(values), builder_.CreateIsNotNull(turns));
  auto &context = module_.getContext();
  auto *proof = llvm::BasicBlock::Create(context, "outer.counted.proof", function_);
  auto *fallback = llvm::BasicBlock::Create(context, "outer.counted.exact", function_);
  builder_.CreateCondBr(admitted, proof, fallback);
  builder_.SetInsertPoint(proof);
  const auto updates = counted_dag_updates(values, *outer.body);
  const auto ring = counted_dag_ring(values, updates, count);
  auto initial = values;
  initial[loop_grant_value] = turns;
  initial[loop_remaining_value] = turns;
  const auto wide = node("outer.counted.turn");
  if (outer_q31_chains(outer)) {
    auto *preload = llvm::BasicBlock::Create(context, "outer.counted.preread", function_);
    builder_.CreateCondBr(ring.admitted, preload, fallback);
    builder_.SetInsertPoint(preload);
    const auto reads = preread_outer_program(values, *outer.body, ring, count);
    auto *safe = outer_q31_range(reads, outer.body->length);
    const auto narrow = node("outer.counted.q31");
    narrow.incoming(initial, builder_.GetInsertBlock());
    wide.incoming(initial, builder_.GetInsertBlock());
    builder_.CreateCondBr(safe, narrow.block, wide.block);
    emit_outer_counted(narrow, start, outer, ring, cost, reads, true);
    emit_outer_counted(wide, start, outer, ring, cost, reads, false);
  } else {
    wide.incoming(initial, builder_.GetInsertBlock());
    builder_.CreateCondBr(ring.admitted, wide.block, fallback);
    emit_outer_counted(wide, start, outer, ring, cost, {}, false);
  }
  builder_.SetInsertPoint(fallback);
}

OuterMacMemory Lowering::outer_mac_memory(const Values &values,
                                          const OuterCountedLoop &outer,
                                          OuterMacAdmission &admission) {
  const auto &op = instructions_[addresses_.at(outer.body->start)];
  const auto [data, program] = memory_moves(op).transfers;
  const auto wide = [&](unsigned index) {
    return builder_.CreateZExt(values[index_value + index], builder_.getInt64Ty());
  };
  auto *radius =
      builder_.getInt64(static_cast<std::uint16_t>(outer.setup->word >> immediate_count_shift));
  auto *input = wide(outer.input_index);
  auto *input_first = builder_.CreateSub(input, radius);
  auto *coefficients = wide(program.index);
  auto *coefficient_end = builder_.CreateAdd(coefficients, radius);
  if (outer.bounded_store == nullptr) {
    const auto &pm = memory_plan_.at({op.address, MemorySpace::program});
    const auto &dm = memory_plan_.at({op.address, MemorySpace::data});
    return {.input = dm.pointers[0],
            .input_first = builder_.getInt64(0),
            .coefficients =
                builder_.CreateGEP(builder_.getInt32Ty(), pm.pointers[0], coefficients)};
  }
  const auto move = memory_moves(*outer.bounded_store).transfers[0];
  auto *output = wide(move.index);
  const auto samples = mac_window(data, input_first, input, outer.input_step);
  const auto weights = mac_window(program, coefficients, coefficient_end, 0);
  const auto results = mac_window(move, output, output, 1);
  // Trim the grant before either moving operand leaves its bank. The next
  // grant must prove a new range or resume with exact issue.
  auto *sample_limit =
      builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, admission.turns, samples.turns);
  admission.turns =
      builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, sample_limit, results.turns);
  auto *ready = builder_.CreateAnd(builder_.CreateIsNotNull(admission.turns),
                                   builder_.CreateIsNotNull(weights.turns));
  ready = builder_.CreateAnd(ready, builder_.CreateICmpNE(weights.storage, results.storage));
  ready = builder_.CreateAnd(ready, builder_.CreateIsNull(values[length_value + move.index]));
  // The PM vector is loaded once. PM and DM aliases of the same writable
  // physical bank must use exact issue so subsequent loads see stores.
  admission.ready = builder_.CreateAnd(admission.ready, ready);
  admission.store = {
      .pointers = {results.pointer}, .stride = sizeof(std::uint32_t), .first = output};
  return {.input = samples.pointer, .input_first = input_first, .coefficients = weights.pointer};
}

void Lowering::admit_outer_short_mac(const Values &values,
                                     const Instruction &start,
                                     const OuterCountedLoop &outer) {
  const auto count =
      static_cast<unsigned>(static_cast<std::uint16_t>(outer.setup->word >> immediate_count_shift));
  const auto taps = count + 1;
  constexpr unsigned maximum_taps = 256;
  if (taps > maximum_taps) { return; }
  const auto words = addresses_.at(outer.backedge->address) - addresses_.at(start.address) + 1;
  const auto issued = words + count - 1;
  const BlockCost cost{.instructions = issued, .cycles = issued + branch_penalty + 1};
  auto *instructions = builder_.CreateUDiv(values[instruction_remaining_value],
                                           builder_.getInt64(cost.instructions));
  auto *clocks = builder_.CreateUDiv(values[cycle_remaining_value], builder_.getInt64(cost.cycles));
  const auto &op = instructions_[addresses_.at(outer.body->start)];
  const auto [data, program] = memory_moves(op).transfers;
  const auto wide = [&](llvm::Value *value) {
    return builder_.CreateZExt(value, builder_.getInt64Ty());
  };
  auto *first = values[index_value + outer.input_index];
  auto *coefficients = values[index_value + program.index];
  auto *last_address = builder_.getInt64(std::numeric_limits<std::uint32_t>::max());
  auto *span = builder_.CreateSub(last_address, wide(first));
  auto *input_turns = builder_.CreateUDiv(span, builder_.getInt64(outer.input_step));
  auto *limits = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, instructions, clocks);
  auto *turns = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, limits, input_turns);
  auto *admitted = complete_counted_ready(values, outer.bounded_store != nullptr);
  const auto require = [&](llvm::Value *condition) {
    admitted = builder_.CreateAnd(admitted, condition);
  };
  OuterMacAdmission admission{.turns = turns, .ready = admitted};
  const auto memory = outer_mac_memory(values, outer, admission);
  turns = admission.turns;
  admitted = admission.ready;
  require(builder_.CreateIsNotNull(turns));
  require(builder_.CreateICmpUGE(first, builder_.getInt32(taps - 1)));
  require(builder_.CreateIsNull(values[length_value + outer.input_index]));
  require(builder_.CreateIsNull(values[length_value + data.index]));
  require(builder_.CreateICmpEQ(coefficients, values[base_value + program.index]));
  require(builder_.CreateICmpEQ(values[length_value + program.index], builder_.getInt32(taps)));
  auto *last_coefficient = builder_.CreateAdd(wide(coefficients), builder_.getInt64(taps - 1));
  require(builder_.CreateICmpULE(last_coefficient, last_address));
  const auto stride = [&](const MemoryMove &move) {
    return move.modifier ? values[modifier_value + *move.modifier]
                         : builder_.getInt32(move.address_operand);
  };
  require(builder_.CreateICmpEQ(stride(data), builder_.getInt32(-1U)));
  require(builder_.CreateICmpEQ(stride(program), builder_.getInt32(1)));
  auto &context = module_.getContext();
  auto *check = llvm::BasicBlock::Create(context, "outer.mac.coefficients", function_);
  auto *fallback = llvm::BasicBlock::Create(context, "outer.mac.exact", function_);
  const auto body = node("outer.mac.turn");
  builder_.CreateCondBr(admitted, check, fallback);
  builder_.SetInsertPoint(check);
  auto *lanes = llvm::FixedVectorType::get(builder_.getInt32Ty(), taps);
  auto *coefficients_read = builder_.CreateAlignedLoad(lanes, memory.coefficients, llvm::Align(1));
  auto *magnitudes =
      builder_.CreateBinaryIntrinsic(llvm::Intrinsic::abs, coefficients_read, builder_.getFalse());
  auto *peak = builder_.CreateIntMaxReduce(magnitudes);
  std::vector<int> reversed;
  reversed.reserve(taps);
  for (unsigned tap = 0; tap < taps; ++tap) {
    reversed.push_back(static_cast<int>(taps - tap - 1));
  }
  auto *ascending = builder_.CreateShuffleVector(coefficients_read, reversed);
  auto *extended =
      builder_.CreateSExt(ascending, llvm::FixedVectorType::get(builder_.getInt64Ty(), taps));
  // With a cleared MR, this limits every signed unscaled partial sum to
  // 2^62 - 2^31 in magnitude. The fractional doubling and rounding fit,
  // so projecting the final SAT flags keeps the original sticky bits.
  constexpr auto signed_limit = std::numeric_limits<std::int32_t>::max();
  auto *safe =
      builder_.CreateICmpULE(peak, builder_.getInt32(static_cast<unsigned>(signed_limit) / taps));
  auto initial = values;
  initial[loop_grant_value] = turns;
  initial[loop_remaining_value] = turns;
  body.incoming(initial, builder_.GetInsertBlock());
  builder_.CreateCondBr(safe, body.block, fallback);
  if (outer.bounded_store != nullptr) {
    auto &plan = memory_plan_.at({outer.bounded_store->address, MemorySpace::data});
    const auto original = std::exchange(plan, admission.store);
    emit_outer_short_mac(body, start, outer, cost, count, extended, memory);
    plan = original;
  } else {
    emit_outer_short_mac(body, start, outer, cost, count, extended, memory);
  }
  builder_.SetInsertPoint(fallback);
}

void Lowering::emit_outer_short_mac(const Node &body,
                                    const Instruction &start,
                                    const OuterCountedLoop &outer,
                                    BlockCost cost,
                                    unsigned count,
                                    llvm::Value *coefficients,
                                    const OuterMacMemory &memory) {
  builder_.SetInsertPoint(body.block);
  mark_outer_memory_ = true;
  auto values = body.values();
  const auto begin = addresses_.at(start.address);
  const auto preload = addresses_.at(outer.short_preload->address);
  const auto tail = addresses_.at(outer.body->end) + 1;
  const auto end = addresses_.at(outer.backedge->address);
  auto *input = values[index_value + outer.input_index];
  values[index_value + outer.input_index] =
      builder_.CreateAdd(input, builder_.getInt32(outer.input_step));
  const auto &op = instructions_[addresses_.at(outer.body->start)];
  const auto [data, program] = memory_moves(op).transfers;
  const auto wide = [&](llvm::Value *value) {
    return builder_.CreateZExt(value, builder_.getInt64Ty());
  };
  const auto taps = count + 1;
  auto *first_sample = builder_.CreateSub(wide(input), builder_.getInt64(taps - 1));
  auto *offset = builder_.CreateSub(first_sample, memory.input_first);
  auto *samples_start = builder_.CreateGEP(builder_.getInt32Ty(), memory.input, offset);
  auto *lane_type = llvm::FixedVectorType::get(builder_.getInt32Ty(), taps);
  auto *loaded = builder_.CreateAlignedLoad(lane_type, samples_start, llvm::Align(1));
  auto *samples = builder_.CreateSExt(loaded, coefficients->getType());
  auto *dot = builder_.CreateAddReduce(builder_.CreateMul(samples, coefficients));
  auto *left = builder_.CreateSub(values[loop_remaining_value], builder_.getInt64(1));
  values[loop_remaining_value] = left;
  // The admitted PM traversal wraps back to its start. The last data and
  // PM registers contain the first lanes of the chronological vectors.
  values[index_value + data.index] = builder_.CreateSub(input, builder_.getInt32(taps));
  auto *selected = condition(values, true_condition);
  const auto publish = [&](unsigned reg, llvm::Value *word) {
    auto *scalar = builder_.CreateZExtOrTrunc(word, builder_.getInt64Ty());
    auto *raw = builder_.CreateShl(
        builder_.CreateAnd(scalar, builder_.getInt64(std::numeric_limits<std::uint32_t>::max())),
        raw_extension_bits);
    write_register(values, reg, pair(raw, builder_.getInt64(0), 64), selected);
  };
  publish(data.reg, builder_.CreateExtractElement(loaded, builder_.getInt32(0)));
  publish(program.reg, builder_.CreateExtractElement(coefficients, builder_.getInt32(0)));
  auto *rounded = round_q31(dot);
  const auto bank = unsigned{(op.compute.opcode & background_mr) != 0};
  write_accumulator(values, bank, q31_accumulator(rounded), selected);
  const auto result = q31_result(values, rounded, true);
  values[status_value] = result.status;
  const auto &sat = instructions_[tail + 2];
  write_register(values, sat.compute.outputs[0], result.raw, selected);
  values[hazard_value] = builder_.getIntN(hazard_bits, condition_hazard(sat));
  values[astat_written_value] = builder_.getFalse();
  values[dag_history_value] = builder_.getInt32(0);
  values[extra_cycles_value] = builder_.getInt64(0);
  for (auto index = tail + 3; index < end; ++index) {
    instruction(values, instructions_[index], false, builder_.getInt64(0));
  }
  mark_outer_memory_ = false;
  auto *taken = branch_taken(condition(values, *outer.backedge));
  values[hazard_value] = builder_.getIntN(hazard_bits, 0);
  auto &context = module_.getContext();
  auto *account = llvm::BasicBlock::Create(context, "outer.mac.account", function_);
  body.incoming(values, builder_.GetInsertBlock());
  builder_.CreateCondBr(
      builder_.CreateAnd(taken, builder_.CreateIsNotNull(left)), body.block, account);
  builder_.SetInsertPoint(account);
  observe_program_cache_access();
  project_counted_stack(values, *outer.body, count, outer.body->short_threshold() - 1);
  write_short(short_fetch_progress, builder_.getInt64(0));
  write_short(short_remaining, builder_.getInt64(0));
  write_short(short_descriptor, builder_.getInt64(outer.body->end));
  // The preload precedes DO. Fetch1 samples in the buffered tail after
  // the DO issue, startup hold and all earlier MAC packets.
  const auto from_start = (preload - begin) + 1 + count + 2 - (outer.body->short_threshold() + 1);
  finish_outer_counted(
      values, start, outer, cost, taken, from_start + loop_interrupt_shadow_clocks);
}

void Lowering::emit_outer_counted(const Node &body,
                                  const Instruction &start,
                                  const OuterCountedLoop &outer,
                                  const CountedDagRing &ring,
                                  BlockCost cost,
                                  std::span<const MemoryRead> program_reads,
                                  bool narrow_q31) {
  mark_outer_memory_ = true;
  builder_.SetInsertPoint(body.block);
  auto values = body.values();
  const auto begin = addresses_.at(start.address);
  const auto end = addresses_.at(outer.backedge->address);
  bool reads_program = false;
  for (std::size_t i = begin; i < end; ++i) {
    const auto &word = instructions_[i];
    builder_.SetCurrentDebugLocation(llvm::DILocation::get(
        module_.getContext(), word.address + 1, 0, function_->getSubprogram()));
    if (&word == outer.setup) {
      const auto count =
          static_cast<unsigned>(static_cast<std::uint16_t>(word.word >> immediate_count_shift));
      narrow_q31_ = narrow_q31;
      reads_program = issue_complete_long_counted(
          values, word, *outer.body, count, &ring, false, program_reads);
      narrow_q31_ = false;
      i = addresses_.at(outer.body->end);
    } else {
      instruction(values, word, false, builder_.getInt64(0));
    }
  }
  mark_outer_memory_ = false;
  auto *taken = branch_taken(condition(values, *outer.backedge));
  values[hazard_value] = builder_.getIntN(hazard_bits, 0);
  auto *left = builder_.CreateSub(values[loop_remaining_value], builder_.getInt64(1));
  values[loop_remaining_value] = left;
  auto &context = module_.getContext();
  auto *account = llvm::BasicBlock::Create(context, "outer.counted.account", function_);
  body.incoming(values, builder_.GetInsertBlock());
  builder_.CreateCondBr(
      builder_.CreateAnd(taken, builder_.CreateIsNotNull(left)), body.block, account);
  builder_.SetInsertPoint(account);
  if (reads_program) { observe_program_cache_access(); }
  // The outer grant never exposes an intermediate loop frame. Preserve the
  // cells written by the last DO and the latch caused by its PC stack push.
  const auto count =
      static_cast<unsigned>(static_cast<std::uint16_t>(outer.setup->word >> immediate_count_shift));
  project_counted_stack(values, *outer.body, count, 0);
  finish_outer_counted(values, start, outer, cost, taken);
}

void Lowering::finish_outer_counted(Values values,
                                    const Instruction &start,
                                    const OuterCountedLoop &outer,
                                    BlockCost cost,
                                    llvm::Value *taken,
                                    std::size_t interrupt_offset) {
  auto *turns = builder_.CreateSub(values[loop_grant_value], values[loop_remaining_value]);
  auto *retired = builder_.CreateMul(turns, builder_.getInt64(cost.instructions));
  auto *all_taken = builder_.CreateMul(turns, builder_.getInt64(cost.cycles));
  if (interrupt_offset != 0) {
    auto *start_last = builder_.CreateSub(all_taken, builder_.getInt64(cost.cycles));
    auto *eligible = builder_.CreateAdd(start_last, builder_.getInt64(interrupt_offset));
    block_interrupt_after_loop_sample(values, eligible);
  }
  auto *issue = builder_.CreateSub(all_taken, builder_.getInt64(branch_penalty));
  auto *cycles = builder_.CreateSelect(taken, all_taken, issue);
  credit(values, retired, cycles, false, issue);
  auto &context = module_.getContext();
  auto *again = llvm::BasicBlock::Create(context, "outer.counted.head", function_);
  auto *done = llvm::BasicBlock::Create(context, "outer.counted.exit", function_);
  builder_.CreateCondBr(taken, again, done);
  builder_.SetInsertPoint(again);
  readmit(values, start.address);
  builder_.SetInsertPoint(done);
  readmit(values, next_pc(*outer.backedge));
}

void Lowering::complete_loop(Values values, const Instruction &op) {
  values[extra_cycles_value] = builder_.getInt64(0);
  const auto end = addresses_.at(op.address);
  const auto start = addresses_.at(branch_target(op));
  const auto cost = loop_ends_.at(end);
  auto *lanes = condition(values, op);
  auto *taken = builder_.CreateExtractElement(lanes, builder_.getInt32(0));
  if ((context_ & simd_mode) != 0) {
    taken = builder_.CreateAnd(taken, builder_.CreateExtractElement(lanes, builder_.getInt32(1)));
  }
  values[hazard_value] = builder_.getIntN(hazard_bits, 0);
  // A plain unconditional self-branch has no per-turn architectural writes.
  const bool fixed_point = fixed_point_branch_cycles(op) != 0;
  auto *remaining = fixed_point
                        ? builder_.getInt64(0)
                        : builder_.CreateSub(values[loop_remaining_value], builder_.getInt64(1));
  values[loop_remaining_value] = remaining;
  auto *account = llvm::BasicBlock::Create(module_.getContext(), "grant.account", function_);
  auto *again = builder_.CreateAnd(taken, builder_.CreateICmpNE(remaining, builder_.getInt64(0)));
  fast_[start].incoming(values, builder_.GetInsertBlock());
  builder_.CreateCondBr(again, fast_[start].block, account);
  builder_.SetInsertPoint(account);
  auto *turns = builder_.CreateSub(values[loop_grant_value], remaining);
  auto *count = builder_.CreateMul(turns, builder_.getInt64(cost.instructions));
  auto *cycles = builder_.CreateSub(
      builder_.CreateMul(turns, builder_.getInt64(cost.cycles)),
      builder_.CreateSelect(taken, builder_.getInt64(0), builder_.getInt64(branch_penalty)));
  auto *final_issue = owner_io_boundaries_ && fixed_point
                          ? builder_.CreateSub(cycles, builder_.getInt64(branch_penalty))
                          : nullptr;
  credit(values, count, cycles, false, final_issue);
  values[loop_grant_value] = builder_.getInt64(0);
  values[loop_remaining_value] = builder_.getInt64(0);
  auto *tail = llvm::BasicBlock::Create(module_.getContext(), "cold.loop.tail", function_);
  auto *finished = llvm::BasicBlock::Create(module_.getContext(), "loop.finished", function_);
  builder_.CreateCondBr(taken, tail, finished);
  builder_.SetInsertPoint(tail);
  auto prefix = values;
  prefix[tail_value] = builder_.getTrue();
  jump(partial_[start], prefix);
  builder_.SetInsertPoint(finished);
  readmit(values, next_pc(op));
}

std::pair<llvm::Value *, llvm::Value *> Lowering::plan_pointer(const MemoryMove &move,
                                                               llvm::Value *address) {
  llvm::Value *valid = builder_.getFalse();
  llvm::Value *host = llvm::PoisonValue::get(builder_.getPtrTy());
  if (!supported_memory_view(move, MemoryView::normal_word)) { return {host, valid}; }
  for (std::size_t i = 0; i < variant_.layout.regions.size(); ++i) {
    const auto &layout = variant_.layout.regions[i];
    if (layout.space != move.space || layout.count == 0 || layout.view != MemoryView::normal_word ||
        !native_backing(layout, move.write) ||
        (!host_protected(layout) && (!(move.write ? layout.writable : layout.readable) ||
                                     (move.write && aliases_code(variant_, i))))) {
      continue;
    }
    auto *index = builder_.CreateSub(address, builder_.getInt32(layout.first));
    auto *inside = layout.count == (std::uint64_t{1} << 32)
                       ? static_cast<llvm::Value *>(builder_.getTrue())
                       : builder_.CreateICmpULT(
                             index, builder_.getInt32(static_cast<std::uint32_t>(layout.count)));
    auto *offset = builder_.CreateMul(builder_.CreateZExt(index, builder_.getInt64Ty()),
                                      builder_.getInt64(layout.byte_stride));
    auto *candidate =
        builder_.CreateGEP(builder_.getInt8Ty(), memory_binding(i, move.write), offset);
    host = builder_.CreateSelect(inside, candidate, host);
    valid = builder_.CreateOr(valid, inside);
  }
  return {host, valid};
}

void Lowering::plan_memory_aliases() {
  if (!variant_.layout.ordinary_regions || memory_mode_ != CompileOptions::MemoryMode::exact) {
    return;
  }
  const auto &regions = variant_.layout.regions;
  for (const auto &a : regions) {
    if (a.space != MemorySpace::data) { continue; }
    if (std::ranges::any_of(regions, [&](const RegionLayout &b) {
          return b.space == MemorySpace::program && b.storage_id == a.storage_id;
        })) {
      return;
    }
  }
  // Install rejects overlapping canonical regions with different IDs.
  llvm::MDBuilder metadata(module_.getContext());
  auto *domain = metadata.createAnonymousAliasScopeDomain("canonical guest memory");
  for (auto &scope : memory_alias_scopes_) {
    scope = llvm::MDNode::get(module_.getContext(), {metadata.createAnonymousAliasScope(domain)});
  }
}

std::vector<llvm::Value *> Lowering::plan_memory() {
  memory_admitted_ = builder_.getTrue();
  std::vector<llvm::Value *> planned;
  planned.reserve(instructions_.size());
  for (const auto &op : instructions_) {
    llvm::Value *packet = builder_.getTrue();
    for (const auto &move : memory_moves(op)) {
      packet = builder_.CreateAnd(packet, plan_memory(op, move));
    }
    planned.push_back(packet);
    memory_admitted_ = builder_.CreateAnd(memory_admitted_, packet);
  }
  return planned;
}

llvm::Value *Lowering::plan_memory(const Instruction &op, const MemoryMove &move) {
  const bool index_changes =
      move.addressing != MemoryAddressing::absolute && dag_written_.contains(move.index);
  const bool modifier_changes = move.modifier && dag_written_.contains(16 + *move.modifier);
  if (index_changes || modifier_changes) {
    return builder_.getInt1(plan_changing_memory(op, move));
  }
  const bool paired = move.force_long || simd_memory_pair(move, context_);
  const unsigned transfers = paired ? 2U : 1U;
  auto &plan = memory_plan_[{op.address, move.space}];
  auto *delta = move.modifier ? dag_[16 + *move.modifier] : builder_.getInt32(move.address_operand);
  auto *base = effective_address(move, dag_[move.index], delta);
  const bool reusable = mixed_banks() && (data_register(move.reg) || dag_register(move.reg));
  if (reusable && move.addressing != MemoryAddressing::absolute &&
      supported_memory_view(move, MemoryView::normal_word) && page_map(move).tagged) {
    const auto [host, valid] = tagged_pointer(page_map(move), base, paired);
    plan.pointers[0] = host;
    plan.pointers[1] =
        paired ? builder_.CreateGEP(builder_.getInt32Ty(), host, builder_.getInt64(1)) : host;
    plan.stable_binding = valid;
    return valid;
  }
  llvm::Value *admitted = builder_.getTrue();
  for (unsigned transfer = 0; transfer < transfers; ++transfer) {
    auto *address = builder_.CreateAdd(base, builder_.getInt32(transfer));
    const auto [host, valid] = plan_pointer(move, address);
    plan.pointers[transfer] = host;
    admitted = builder_.CreateAnd(admitted, valid);
  }
  if (transfers == 1) { plan.pointers[1] = plan.pointers[0]; }
  // These pointers only depend on invariant address operands. Reuse the
  // proof for issue on the exact path too. A local publication can change
  // the contents, so never hoist the memory operation itself.
  if (reusable) { plan.stable_binding = admitted; }
  return admitted;
}

std::set<std::uint32_t> grant_successors(const Instruction &op) {
  const bool is_branch = branch(op);
  std::set<std::uint32_t> next;
  if (transfer_branch(op) && !indirect_branch(op)) { next.insert(branch_target(op)); }
  // A taken return ends this grant. Its checked continuation admits a new one.
  if ((!is_branch && !idle(op)) || (is_branch && branch_condition(op) != true_condition)) {
    next.insert(next_pc(op));
  }
  return next;
}

unsigned grant_cycles(const Instruction &op, bool has_astat_writes) {
  auto cycles = 1U;
  if (memory_moves(op).count != 0 || modifies_index(op) || indirect_branch(op)) { cycles += 2; }
  if (branch(op)) { cycles += branch_penalty + unsigned{branch_condition(op) != true_condition}; }
  return cycles + unsigned{has_astat_writes && observes_astat_condition(op)};
}

std::vector<std::optional<UnitGrant>> Lowering::unit_grants(std::span<llvm::Value *const> memory) {
  const bool has_astat_writes = std::ranges::any_of(instructions_, writes_astat);
  std::vector<std::optional<UnitGrant>> result(instructions_.size());
  std::vector<unsigned> visited(instructions_.size());
  const std::function<std::optional<UnitGrant>(std::size_t)> visit =
      [&](std::size_t i) -> std::optional<UnitGrant> {
    if (visited[i] != 0) { return visited[i] == 2 ? result[i] : std::nullopt; }
    visited[i] = 1;
    const auto &op = instructions_[i];
    if (sequencer_boundary(op.address)) { return std::nullopt; }
    const auto next = grant_successors(op);
    UnitGrant suffix{.cost = {.instructions = 0, .cycles = 0}, .memory = memory[i]};
    for (const auto address : next) {
      const auto found = addresses_.find(address);
      if (found == addresses_.end() || sequencer_boundary(address)) { continue; }
      const auto cost = visit(found->second);
      if (!cost.has_value()) {
        visited[i] = 2;
        return std::nullopt;
      }
      suffix.cost.instructions = std::max(suffix.cost.instructions, cost->cost.instructions);
      suffix.cost.cycles = std::max(suffix.cost.cycles, cost->cost.cycles);
      // Every successor that stays in the native grant needs a direct binding.
      suffix.memory = builder_.CreateAnd(suffix.memory, cost->memory);
    }
    ++suffix.cost.instructions;
    suffix.cost.cycles += grant_cycles(op, has_astat_writes);
    visited[i] = 2;
    result[i] = suffix;
    return suffix;
  };
  for (std::size_t i = 0; i < instructions_.size(); ++i) { (void)visit(i); }
  return result;
}

std::vector<bool> Lowering::dead_alu_status() const {
  std::vector<bool> dead(instructions_.size());
  bool overwritten = false;
  for (auto end = instructions_.size(); end != 0; --end) {
    const auto i = end - 1;
    const auto &op = instructions_[i];
    if (costs_[i].instructions == 1 || writes_astat(op) ||
        (single_memory_transfer(op) && astat_register(memory_move(op).reg))) {
      overwritten = false;
    }
    if (op.type == conditional_compute_type && op.compute.kind == ComputeKind::alu &&
        branch_condition(op) == true_condition) {
      const auto opcode = op.compute.opcode;
      // Compare history outlives the ordinary ALU flags.
      dead[i] = overwritten && opcode != alu::compare && opcode != alu::compare_unsigned &&
                opcode != static_cast<unsigned>(FloatingOp::compare);
      overwritten = opcode != alu::add_carry && opcode != alu::subtract_carry &&
                    opcode != alu::add_carry_only && opcode != alu::subtract_borrow;
    } else if (op.type != nop_type && !inactive_emulator_idle(op) &&
               op.type != immediate_move_type && op.type != index_modify_type &&
               !single_memory_transfer(op)) {
      overwritten = false;
    }
  }
  return dead;
}

void Lowering::emit_instruction(std::size_t i,
                                const std::optional<UnitGrant> &grant,
                                bool dead_status) {
  const auto &op = instructions_[i];
  builder_.SetCurrentDebugLocation(
      llvm::DILocation::get(module_.getContext(), op.address + 1, 0, function_->getSubprogram()));
  builder_.SetInsertPoint(admission_[i].block);
  auto values = admission_[i].values();
  if (owner_events_possible()) {
    auto *stop = llvm::BasicBlock::Create(module_.getContext(), "cold.owner.event", function_);
    auto *admit = llvm::BasicBlock::Create(module_.getContext(), "admission", function_);
    builder_.CreateCondBr(owner_stop_pending(), stop, admit);
    builder_.SetInsertPoint(stop);
    exit(values, builder_.getInt32(op.address), NativeExit::bound);
    builder_.SetInsertPoint(admit);
  }
  finish_loop_return(values, op);
  if (const auto outer = outer_counted_.find(op.address); outer != outer_counted_.end()) {
    admit_outer_counted(values, op, outer->second);
  }
  admit_complete_short_mac(values, op);
  admit_complete_long_counted(values, op);
  if (const auto hardware = hardware_grants_.find(op.address); hardware != hardware_grants_.end()) {
    const auto source = builder_.getCurrentDebugLocation();
    admit_hardware_turns(values, hardware->second);
    builder_.SetCurrentDebugLocation(source);
  }
  llvm::Value *admitted = builder_.getFalse();
  const auto loop = loop_headers_.find(i);
  if (loop != loop_headers_.end()) {
    const auto cost = loop_ends_.at(loop->second);
    auto *instructions = builder_.CreateUDiv(values[instruction_remaining_value],
                                             builder_.getInt64(cost.instructions));
    auto *cycles =
        builder_.CreateUDiv(values[cycle_remaining_value], builder_.getInt64(cost.cycles));
    auto *turns =
        builder_.CreateSelect(builder_.CreateICmpULT(instructions, cycles), instructions, cycles);
    values[loop_grant_value] = turns;
    values[loop_remaining_value] = turns;
    admitted = builder_.CreateAnd(
        memory_admitted_,
        builder_.CreateAnd(builder_.CreateICmpEQ(values[dag_history_value], builder_.getInt32(0)),
                           builder_.CreateICmpNE(turns, builder_.getInt64(0))));
    admitted = builder_.CreateAnd(admitted, builder_.CreateNot(pending_mode_write(values)));
  } else if (grant.has_value()) {
    admitted = unit_admitted(values, *grant);
  }
  if (loop_address_writes_ && admitted != builder_.getFalse()) {
    admitted = builder_.CreateAnd(admitted, builder_.CreateIsNull(load(32, loop_retarget_slot)));
  }
  auto hot = values;
  // A fixed-cost loop grant proves that no incoming DAG load is pending.
  if (loop != loop_headers_.end()) { hot[dag_history_value] = builder_.getInt32(0); }
  fast_entry_[i].incoming(hot, builder_.GetInsertBlock());
  auto tail = values;
  tail[tail_value] = builder_.getInt1(loop != loop_headers_.end() || grant.has_value());
  partial_[i].incoming(tail, builder_.GetInsertBlock());
  builder_.CreateCondBr(
      admitted,
      fast_entry_[i].block,
      partial_[i].block,
      llvm::MDBuilder(module_.getContext()).createBranchWeights(common_weight, 1));
  builder_.SetInsertPoint(fast_entry_[i].block);
  values = fast_entry_[i].values();
  values[credit_value] = builder_.getInt64(costs_[i].instructions);
  values[extra_cycles_value] = builder_.getInt64(0);
  jump(fast_[i], values);
  builder_.SetInsertPoint(fast_[i].block);
  values = fast_[i].values();
  auto *const prior_stalls = values[extra_cycles_value];
  guard_native_instruction(values, op, false);
  auto *lanes = branch_lanes(values, op, false);
  auto pipeline = begin_pipeline(values, op, lanes, false);
  auto *old_status = values[status_value];
  if (branch(op)) { delayed_slot(values, op, false, old_status); }
  check_loop_end(values, op, false);
  instruction(values, op, false, pipeline.stall);
  // Admitted memory accesses have no resumable exit inside this block.
  if (dead_status) { values[status_value] = old_status; }
  if (!branch(op)) {
    retire_pipeline(values, pipeline);
    delayed_slot(values, op, false, old_status);
    loop_retirement(values, op, old_status, false);
  }
  if (costs_[i].instructions > 1) {
    jump(fast_[i + 1], values);
  } else {
    complete(values,
             op,
             false,
             lanes,
             {.pipeline = pipeline, .old_status = old_status, .prior_stalls = prior_stalls});
  }
  emit_partial_instruction(i);
}

bool Lowering::plain_packet(const Instruction &op) {
  if (sequencer_boundary(op.address) || branch(op)) { return false; }
  if (op.type == register_move_type) {
    const auto move = register_move(op);
    return move.source < 16 && move.destination < 16;
  }
  if (op.type == conditional_compute_type || op.type == nop_type) { return true; }
  // A load to a DAG register can change the proof for a later packet.
  const auto moves = memory_moves(op);
  return moves.count != 0 && normal_packet(op) && std::ranges::none_of(moves, dag_memory_read);
}

// Stay inside one straight-line block and leave its terminating instruction
// on the ordinary completion path. An index modified in this prefix cannot
// be used by another packet's address proof. No supported packet here
// writes an index or modifier as data, changes MODE1 or requests an owner
// event after the normal-word checks have succeeded.
void Lowering::plan_bound_runs() {
  if (!mixed_banks() || !local_cycle_fences_) { return; }
  constexpr std::size_t minimum = 6;
  constexpr std::size_t maximum = 12;
  for (std::size_t i = 0; i < instructions_.size();) {
    std::set<unsigned> modified;
    std::size_t count{};
    std::size_t transfers{};
    const auto limit = std::min<std::size_t>(maximum, costs_[i].instructions - 1);
    while (count < limit) {
      const auto &op = instructions_[i + count];
      if (!plain_packet(op)) { break; }
      const auto moves = memory_moves(op);
      if (std::ranges::any_of(moves,
                              [&](const auto &move) { return modified.contains(move.index); })) {
        break;
      }
      for (const auto &move : moves) {
        if (move.addressing == MemoryAddressing::postmodified) { modified.insert(move.index); }
      }
      transfers += moves.count;
      ++count;
    }
    if (count < minimum || transfers < 2) {
      ++i;
      continue;
    }
    bound_runs_[i] = count;
    i += count;
  }
}

void Lowering::issue_bound_run(std::size_t first, Values values) {
  const auto count = bound_runs_.at(first);
  auto *fallback = llvm::BasicBlock::Create(module_.getContext(), "cold.run.single", function_);
  auto *proof = llvm::BasicBlock::Create(module_.getContext(), "run.proof", function_);
  // One issue, up to two overlapping pipeline stalls and one possible
  // uncached store cycle. Charge the actual cost at each retirement.
  constexpr unsigned maximum_clocks = 4;
  auto *budget = builder_.CreateAnd(
      builder_.CreateICmpUGE(values[instruction_remaining_value], builder_.getInt64(count)),
      builder_.CreateICmpUGE(values[cycle_remaining_value],
                             builder_.getInt64(maximum_clocks * count)));
  builder_.CreateCondBr(budget, proof, fallback);
  builder_.SetInsertPoint(proof);
  // Resolve pointers only. Loading the words here would break ordered
  // transfers through aliased views. A single miss rejects the whole run.
  std::vector<PacketBindings> bindings(count);
  for (std::size_t offset = 0; offset < count; ++offset) {
    std::size_t cell{};
    for (const auto &move : memory_moves(instructions_[first + offset])) {
      bindings[offset][cell++] = normal_binding(
          instructions_[first + offset], move, transfer_address(values, move), fallback);
    }
  }
  const auto source = builder_.getCurrentDebugLocation();
  for (std::size_t offset = 0; offset < count; ++offset) {
    const auto &op = instructions_[first + offset];
    builder_.SetCurrentDebugLocation(
        llvm::DILocation::get(module_.getContext(), op.address + 1, 0, function_->getSubprogram()));
    issue_partial(values, first + offset, &bindings[offset]);
  }
  jump(partial_[first + count], values);
  builder_.SetCurrentDebugLocation(source);
  builder_.SetInsertPoint(fallback);
}

void Lowering::emit_partial_instruction(std::size_t i) {
  const auto &op = instructions_[i];
  builder_.SetInsertPoint(partial_[i].block);
  auto values = partial_[i].values();
  auto *execute = llvm::BasicBlock::Create(
      module_.getContext(), "cold.execute." + std::to_string(i), function_);
  auto *bound =
      llvm::BasicBlock::Create(module_.getContext(), "cold.stop." + std::to_string(i), function_);
  llvm::Value *may_continue =
      builder_.CreateICmpNE(values[instruction_remaining_value], builder_.getInt64(0));
  if (owner_events_possible()) {
    may_continue = builder_.CreateAnd(may_continue, builder_.CreateNot(owner_stop_pending()));
  }
  auto *available = builder_.CreateAnd(
      may_continue, builder_.CreateICmpNE(values[cycle_remaining_value], builder_.getInt64(0)));
  auto *ordinary = builder_.GetInsertBlock();
  builder_.CreateCondBr(available, execute, bound);
  builder_.SetInsertPoint(bound);
  // The next packet has not issued. A data-only callback leaves the
  // pending branch target, delay slots and loop stack intact. Re-enter the
  // same issue node, retaining its checks for a changed interrupt latch.
  // Real control publications and declared owner boundaries still stop.
  const bool continue_locally = local_cycle_fences_ &&
                                !timed_control_writes_.contains(op.address) &&
                                !std::ranges::contains(variant_.owner_boundaries, op.address);
  const auto [resumed, remaining] = continue_locally
                                        ? emit_local_cycle_fence(values, may_continue, *execute)
                                        : std::pair<llvm::BasicBlock *, llvm::Value *>{};
  exit(values, builder_.getInt32(op.address), NativeExit::bound);
  builder_.SetInsertPoint(execute);
  if (resumed != nullptr) {
    // Both paths have the same guest SSA values. Send only the adjusted
    // cycle counters to issue rather than feeding every register back.
    auto *cycles = builder_.CreatePHI(builder_.getInt64Ty(), 2);
    cycles->addIncoming(values[cycle_remaining_value], ordinary);
    cycles->addIncoming(remaining, resumed);
    values[cycle_remaining_value] = cycles;
    auto *overrun = builder_.CreatePHI(builder_.getInt64Ty(), 2);
    overrun->addIncoming(values[cycle_overrun_value], ordinary);
    overrun->addIncoming(builder_.getInt64(0), resumed);
    values[cycle_overrun_value] = overrun;
  }
  if (bound_runs_.contains(i)) { issue_bound_run(i, values); }
  issue_partial(values, i, nullptr);
}

void Lowering::issue_partial(Values &values, std::size_t i, const PacketBindings *bindings) {
  const auto &op = instructions_[i];
  guard_native_instruction(values, op, true);
  if (branch(op)) { delayed_slot(values, op, true, values[status_value]); }
  check_loop_end(values, op, true);
  auto *lanes = branch_lanes(values, op, true);
  const auto pipeline = begin_pipeline(values, op, lanes, true);
  auto *old_status = values[status_value];
  instruction(values,
              op,
              true,
              pipeline.stall,
              {.bound = bindings != nullptr ? *bindings : PacketBindings{}});
  if (!branch(op)) {
    retire_pipeline(values, pipeline);
    delayed_slot(values, op, true, old_status);
    loop_retirement(values, op, old_status, true);
  }
  if (costs_[i].instructions > 1) {
    credit(values,
           builder_.getInt64(1),
           builder_.CreateAdd(builder_.getInt64(1), values[extra_cycles_value]),
           bindings == nullptr);
    if (bindings == nullptr) { jump(partial_[i + 1], values); }
  } else {
    complete(values, op, true, lanes, {.pipeline = pipeline, .old_status = old_status});
  }
}

std::pair<llvm::BasicBlock *, llvm::Value *> Lowering::emit_local_cycle_fence(
    const Values &values, llvm::Value *may_continue, llvm::BasicBlock &execute) {
  const auto control = [&](ControlSlot slot) {
    return builder_.CreateGEP(
        builder_.getInt64Ty(), function_->getArg(unit_controls), builder_.getInt64(slot));
  };
  const auto integer = [&](ControlSlot slot) {
    return builder_.CreateLoad(builder_.getInt64Ty(), control(slot));
  };
  auto *address = integer(local_cycle_callback);
  auto *budget = integer(cycle_budget);
  auto *limit = integer(local_cycle_limit);
  auto *elapsed = builder_.CreateAdd(budget, values[cycle_overrun_value]);
  auto *possible = builder_.CreateAnd(may_continue, builder_.CreateIsNotNull(address));
  possible = builder_.CreateAnd(possible, builder_.CreateICmpULT(elapsed, limit));
  // A DAG overflow or invalid access can latch an interrupt in native SSA.
  // A preceding unit can also have published its latch before entering a
  // successor that never writes IRPTL. Both must stop at this fence.
  auto *latch = stack_written_ || interrupt_latch_written_ ? values[interrupt_latch_value]
                                                           : load(32, interrupt_latch_slot);
  auto *original = builder_.CreateTrunc(integer(local_cycle_irq_latch), builder_.getInt32Ty());
  possible = builder_.CreateAnd(possible, builder_.CreateICmpEQ(latch, original));
  auto *service = llvm::BasicBlock::Create(module_.getContext(), "cold.fence.service", function_);
  auto *resume = llvm::BasicBlock::Create(module_.getContext(), "cold.fence.resume", function_);
  auto *stop = llvm::BasicBlock::Create(module_.getContext(), "cold.fence.stop", function_);
  builder_.CreateCondBr(possible, service, stop);
  builder_.SetInsertPoint(service);
  auto *native_type =
      llvm::FunctionType::get(builder_.getInt64Ty(),
                              {builder_.getPtrTy(), builder_.getInt64Ty(), builder_.getInt64Ty()},
                              false);
  auto *origin = load(64, progress_cycle_slot);
  auto *settled = builder_.CreateAdd(origin, elapsed);
  auto *next = builder_.CreateCall(
      native_type,
      builder_.CreateIntToPtr(address, builder_.getPtrTy()),
      {builder_.CreateIntToPtr(integer(local_cycle_context), builder_.getPtrTy()),
       builder_.CreateAdd(origin, budget),
       settled});
  next->setDoesNotThrow();
  auto *valid = builder_.CreateAnd(builder_.CreateICmpUGT(next, settled),
                                   builder_.CreateICmpULE(next, builder_.CreateAdd(origin, limit)));
  builder_.CreateCondBr(valid, resume, stop);
  builder_.SetInsertPoint(resume);
  auto *remaining = builder_.CreateSub(next, settled);
  builder_.CreateStore(builder_.CreateSub(next, origin), control(cycle_budget));
  builder_.CreateBr(&execute);
  builder_.SetInsertPoint(stop);
  return {resume, remaining};
}

void Lowering::plan_code_writes() {
  code_storage_known_ = code_storage_declared(variant_);
  if (!code_storage_known_) { return; }
  for (std::size_t i = 0; i < variant_.layout.regions.size(); ++i) {
    const auto &region = variant_.layout.regions[i];
    if (is_instruction_view(region.view) || !native_backing(region, true) || !region.writable ||
        region.count == 0 || host_protected(region)) {
      continue;
    }
    code_alias_buses_[static_cast<std::size_t>(region.space)] |= aliases_code(variant_, i);
  }
}

void Lowering::build_instruction_nodes() {
  for (std::size_t i = 0; i < instructions_.size(); ++i) {
    const auto &op = instructions_[i];
    addresses_.emplace(op.address, i);
    if (writes_flag_bits(op) || writes_flag_value(op) || loads_flags_from_memory(op) ||
        writes_mode(op) || writes_lirptl_bits(op) || writes_lirptl_value(op) ||
        loads_lirptl_from_memory(op) || writes_mode2(op)) {
      timed_control_writes_.insert(op.address);
    }
    if (flush_cache(op) || explicit_loop_stack_operation(op) || pushes_pc(op) ||
        (owner_io_boundaries_ && (interrupt_return(op) || interrupt_clear(op)))) {
      timed_control_writes_.insert(op.address);
    }
    unsigned control{};
    if (writes_interrupt_bits(op)) {
      control = system_bit_register(op);
    } else if (op.type == immediate_move_type || writes_interrupt_move(op) ||
               loads_interrupt_control_from_memory(op)) {
      control = loaded_register(op);
    }
    if (interrupt_control_register(control)) {
      timed_control_writes_.insert(op.address);
      interrupt_latch_written_ |= control == interrupt_latch_ureg;
    }
    admission_.push_back(node("admit." + std::to_string(i)));
    fast_entry_.push_back(node("grant.body." + std::to_string(i)));
    fast_.push_back(node("body." + std::to_string(i)));
    partial_.push_back(node("cold.prefix." + std::to_string(i)));
  }
}

void Lowering::emit() {
  runtime_io_ = std::ranges::any_of(variant_.layout.regions, callback_region);
  plan_code_writes();
  for (const auto &[pc, shape] : reentry_calls_) {
    if (shape.delayed_call) { delayed_short_returns_.insert(delays_.at(pc).resume); }
  }
  has_plain_loop_returns_ =
      !delayed_short_returns_.empty() || std::ranges::any_of(reentry_calls_, [](const auto &site) {
        return (loop_return_payload(site.first, site.second) & return_loop_fetch) != 0;
      });
  has_loop_sample_returns_ =
      has_plain_loop_returns_ || std::ranges::any_of(reentry_calls_, [](const auto &site) {
        return (loop_return_payload(site.first, site.second) & return_loop_condition) != 0;
      });
  has_short_loop_returns_ = std::ranges::any_of(
      reentry_calls_, [](const auto &site) { return site.second.short_body(); });
  has_enclosing_tail_returns_ = std::ranges::any_of(
      reentry_calls_, [](const auto &site) { return site.second.suspends_enclosing_tail; });
  for (const auto &op : instructions_) {
    if (!delayed(op)) { continue; }
    const auto slots = delays_.at(op.address);
    delay_starts_.emplace(slots.first, &op);
    delay_slots_.insert(slots.first);
    delay_slots_.insert(slots.second);
    delay_ends_.emplace(slots.second, &op);
  }
  uses_multiplier_ = std::ranges::any_of(instructions_, [](const auto &op) {
    return fixed_multiplier(op.compute) || fixed_multifunction(op.compute) ||
           op.compute.kind == ComputeKind::mr_transfer;
  });
  uses_fifo_ =
      std::ranges::any_of(instructions_, [](const auto &op) { return shift::fifo(op.compute); });
  auto *entry = llvm::BasicBlock::Create(module_.getContext(), "entry", function_);
  builder_.SetInsertPoint(entry);
  load_indices();
  exit_ = node("cold.exit");
  llvm::IRBuilder<> exit_builder(exit_.block);
  exit_pc_ = exit_builder.CreatePHI(builder_.getInt32Ty(), 2);
  exit_reason_ = exit_builder.CreatePHI(builder_.getInt64Ty(), 2);
  build_instruction_nodes();
  plan_hardware_loops(loop_shapes_);
  plan_hardware_grants(loop_shapes_);
  if (loop_address_writes_) {
    retarget_dispatch_ = node("edited.loop.dispatch");
    llvm::IRBuilder<> dispatch_builder(retarget_dispatch_.block);
    retarget_start_ = dispatch_builder.CreatePHI(builder_.getInt32Ty(), 2);
  }
  stack_written_ = loop_address_writes_ || stack_pointer_effects_ || !short_bodies_.empty() ||
                   !loop_setups_.empty() || !hardware_ends_.empty() || !loop_fetches_.empty() ||
                   !loop_tests_.empty() || !jump_refills_.empty() ||
                   std::ranges::any_of(instructions_, [this](const auto &op) {
                     return op.type == return_branch_type || call_branch_instruction(op) ||
                            pops_pc(op) || pushes_pc(op) ||
                            loop_return_at(op.address, reentry_calls_) != nullptr;
                   });
  costs_ = block_costs();
  plan_bound_runs();
  plan_loops();
  builder_.SetInsertPoint(entry);
  const auto memory = plan_memory();
  plan_outer_counted_loops();
  const auto grants = unit_grants(memory);
  Values initial{};
  for (unsigned reg = 0; reg < 16; ++reg) {
    initial[reg] = reg < pinned_registers
                       ? function_->getArg(unit_data + reg)
                       : pair(load(64, data_slot(0, reg)), load(64, data_slot(1, reg)), 64);
  }
  initial[status_value] = function_->getArg(unit_status);
  initial[sticky_value] = function_->getArg(unit_sticky);
  load_accumulators(initial);
  load_fifo(initial);
  initial_grant_values(initial);
  initial[astat_written_value] = builder_.getFalse();
  auto *pipeline = function_->getArg(unit_pipeline);
  initial[hazard_value] = builder_.CreateTrunc(pipeline, builder_.getIntNTy(hazard_bits));
  initial[dag_history_value] = builder_.CreateLShr(pipeline, builder_.getInt32(hazard_bits));
  initial[pc_stack_depth_value] = builder_.getInt32(0);
  initial[interrupt_latch_value] = builder_.getInt32(0);
  for (unsigned index = 0; index < dag_.size(); ++index) {
    initial[index_value + index] = dag_[index] != nullptr ? dag_[index] : builder_.getInt32(0);
  }
  if (stack_written_) {
    initial[pc_stack_depth_value] =
        builder_.CreateZExt(load(8, stack_depth_slot), builder_.getInt32Ty());
  }
  if (stack_written_ || interrupt_latch_written_) {
    initial[interrupt_latch_value] = load(32, interrupt_latch_slot);
  }
  auto *pc = function_->getArg(unit_pc);
  auto *resume = llvm::BasicBlock::Create(module_.getContext(), "cold.resume", function_);
  auto *unknown = llvm::BasicBlock::Create(module_.getContext(), "cold.entry", function_);
  const auto root = addresses_.at(entry_address_);
  admission_[root].incoming(initial, entry);
  builder_.CreateCondBr(
      builder_.CreateICmpEQ(pc, builder_.getInt32(entry_address_)),
      admission_[root].block,
      resume,
      llvm::MDBuilder(module_.getContext()).createBranchWeights(common_weight, 1));
  builder_.SetInsertPoint(resume);
  auto *dispatch = builder_.CreateSwitch(pc, unknown);
  for (std::size_t i = 0; i < instructions_.size(); ++i) {
    if (i == root) { continue; }
    admission_[i].incoming(initial, resume);
    dispatch->addCase(builder_.getInt32(instructions_[i].address), admission_[i].block);
  }
  builder_.SetInsertPoint(unknown);
  exit(initial, pc, NativeExit::undeclared);
  const auto dead_status = dead_alu_status();
  for (std::size_t i = 0; i < instructions_.size(); ++i) {
    emit_instruction(i, grants[i], dead_status[i]);
  }
  emit_exits();
}

void Lowering::emit_exits() {
  builder_.SetCurrentDebugLocation({});
  if (loop_address_writes_) { emit_retargeted_dispatch(); }
  emit_exit(exit_, exit_pc_, exit_reason_, nullptr);
  // Spill the unpinned writes only after every instruction has been lowered.
  for (const auto &[address, edge] : transfers_) {
    emit_exit(edge.source,
              builder_.getInt32(address),
              builder_.getInt64(static_cast<unsigned>(NativeExit::indirect)),
              edge.target);
  }
}

std::uint32_t register_context(const Instruction &instruction) {
  std::uint32_t mask = simd_mode;
  if (frame_jump(instruction)) { mask |= low_bank_mode; }
  for (const auto reg : {source_register(instruction), loaded_register(instruction)}) {
    if (dag_register(reg)) { mask |= dag_bank_mode(reg & 15); }
    if (data_register(reg)) { mask |= ((reg & 15) < 8 ? low_bank_mode : high_bank_mode); }
  }
  return mask;
}

std::uint32_t single_floating_context(const Compute &compute, ExecutionMode mode) {
  const auto operation = static_cast<FloatingOp>(compute.opcode);
  std::uint32_t mask{};
  if (mode == ExecutionMode::strict && compute.kind != ComputeKind::shifter &&
      operation != FloatingOp::float_fixed && operation != FloatingOp::float_scaled) {
    mask |= rounding32_mode;
  }
  if (operation == FloatingOp::exponent || fixed_conversion(operation)) { mask |= saturation_mode; }
  if ((mode == ExecutionMode::fast_fp32 && operation != FloatingOp::unpack_short) ||
      floating_arithmetic(operation) || operation == FloatingOp::fix ||
      operation == FloatingOp::fix_scaled || operation == FloatingOp::multiply ||
      operation == FloatingOp::round || operation == FloatingOp::float_scaled ||
      operation == FloatingOp::scale) {
    mask |= truncation_mode;
  }
  return mask;
}

std::uint32_t compute_context(const Compute &compute, ExecutionMode mode) {
  if (compute.kind == ComputeKind::none) { return 0; }
  std::uint32_t mask{simd_mode};
  if (floating_compute(compute)) {
    mask |= single_floating_context(compute, mode);
  } else if (floating_dual(compute) || floating_multifunction(compute)) {
    if (mode == ExecutionMode::strict) { mask |= rounding32_mode; }
    mask |= truncation_mode;
    if (floating_multifunction(compute) &&
        floating_multifunction_alu(compute) == FloatingOp::fix_scaled) {
      mask |= saturation_mode;
    }
  } else if (fixed_multiplier(compute) || compute.kind == ComputeKind::mr_transfer) {
    mask |= multiplier_swap_mode;
  } else {
    mask |= saturation_mode;
    if (fixed_multifunction(compute)) { mask |= multiplier_swap_mode; }
  }
  const auto high_register = [](std::uint8_t reg) { return reg >= 8; };
  if (std::ranges::any_of(compute.inputs, high_register) ||
      std::ranges::any_of(compute.outputs, high_register)) {
    mask |= high_bank_mode;
  }
  if ((compute.kind == ComputeKind::alu && compute.opcode == alu::average) ||
      (fixed_multifunction(compute) && multifunction_alu_opcode(compute) == alu::average)) {
    mask |= truncation_mode;
  }
  return mask;
}

std::uint32_t instruction_context(const Instruction &instruction, ExecutionMode mode) {
  std::uint32_t mask = low_bank_mode | compute_context(instruction.compute, mode);
  if (modifies_index(instruction)) {
    const auto modify = index_modify(instruction);
    mask |= dag_bank_mode(modify.source) | dag_bank_mode(modify.destination);
    if ((modify.source & 7) == 7) { mask |= circular_mode; }
    if (instruction.type == register_modify_type) {
      mask |= dag_bank_mode(modify.modifier) | simd_mode | saturation_mode;
    }
  }
  for (const auto &move : memory_moves(instruction)) {
    mask |= simd_mode | broadcast_mode(move);
    if (move.addressing != MemoryAddressing::absolute) { mask |= dag_bank_mode(move.index); }
    if (dag_register(move.reg)) {
      mask |= dag_bank_mode(move.reg & 15);
    } else if (data_register(move.reg) && !move.immediate.has_value()) {
      mask |= (move.reg & 15) < 8 ? low_bank_mode : high_bank_mode;
    }
    if (move.modifier) { mask |= dag_bank_mode(*move.modifier); }
    if (move.addressing == MemoryAddressing::postmodified) {
      mask |= circular_mode | reverse_mode(move.index);
    }
  }
  if (instruction.type == register_move_type || instruction.type == immediate_move_type ||
      instruction.type == system_bit_type || register_count(instruction)) {
    mask |= register_context(instruction);
  }
  if (branch(instruction) || conditional_memory(instruction)) {
    mask |= simd_mode | saturation_mode;
  }
  if (indirect_branch(instruction)) {
    mask |= dag_bank_mode(branch_index(instruction)) | dag_bank_mode(branch_modifier(instruction));
  }
  return mask;
}

std::uint32_t context_mask(const std::vector<Instruction> &instructions,
                           const LoopPlan &plan,
                           ExecutionMode mode) {
  std::uint32_t mask{};
  for (const auto &instruction : instructions) {
    mask |= instruction_context(instruction, mode);
    const auto condition = plan.shapes.find(next_pc(instruction, loop_decode_distance));
    const auto endpoint = plan.shapes.find(instruction.address);
    const bool short_sample = endpoint != plan.shapes.end() && endpoint->second.short_body() &&
                              endpoint->second.arithmetic() &&
                              endpoint->second.condition_pc() == instruction.address;
    if ((condition != plan.shapes.end() && condition->second.arithmetic()) || short_sample ||
        (loop_setup(instruction) && loop_shape(instruction).arithmetic())) {
      mask |= simd_mode | saturation_mode;
    }
    const auto *resumed = loop_return_at(instruction.address, plan.reentry_calls);
    if (resumed == nullptr) { continue; }
    if (resumed->suspends_enclosing_tail) {
      const auto sample = plan.shapes.find(next_pc(instruction, loop_decode_distance - 1));
      if (sample != plan.shapes.end() && sample->second.arithmetic()) {
        mask |= simd_mode | saturation_mode;
      }
    }
    if (!resumed->arithmetic()) { continue; }
    const auto sample = resumed->condition_pc();
    const auto resume = sample == resumed->end ? resumed->start : ((sample + 1) & maximum_pc);
    if (instruction.address == resume) { mask |= simd_mode | saturation_mode; }
  }
  return mask;
}

std::vector<std::uint32_t> native_contexts(std::uint32_t mask, const CompileOptions &options) {
  const auto additional = mode1_contexts(options);
  std::vector selected(additional.begin(), additional.end());
  if (options.mode1_context) { selected.push_back(*options.mode1_context); }
  if (!selected.empty()) {
    for (auto &context : selected) { context &= mask; }
    std::ranges::sort(selected);
    selected.erase(std::ranges::unique(selected).begin(), selected.end());
    return selected;
  }
  std::vector<std::uint32_t> contexts{0};
  for (std::uint32_t bit = 1; bit != 0; bit <<= 1) {
    if ((mask & bit) == 0) { continue; }
    const auto count = contexts.size();
    for (std::size_t i = 0; i < count; ++i) { contexts.push_back(contexts[i] | bit); }
  }
  return contexts;
}

bool complementary_jumps(const Instruction &first, const Instruction &second) {
  constexpr auto complement_bit = 16;
  return delayed(second) && !call_branch_instruction(first) && !call_branch_instruction(second) &&
         first.type != return_branch_type && second.type != return_branch_type &&
         first.compute.kind == ComputeKind::none && second.compute.kind == ComputeKind::none &&
         branch_condition(first) != true_condition && branch_condition(second) != true_condition &&
         (branch_condition(first) ^ branch_condition(second)) == complement_bit;
}

using InstructionMap = std::map<std::uint32_t, const Instruction *>;

DelayPlan plan_delay_slots(const InstructionMap &code, std::string_view identity) {
  DelayPlan delays;
  for (const auto &entry : code) {
    const auto &op = *entry.second;
    if (!delayed(op)) { continue; }
    const auto first = next_pc(op);
    auto pc = first;
    auto second = first;
    for (unsigned i = 1; i <= delay_slot_count; ++i) {
      const auto slot = code.find(pc);
      if (slot == code.end()) {
        reject(
            op, identity, FaultReason::undeclared_entry, "delayed transfer has an undeclared slot");
      }
      const auto &instruction = *slot->second;
      if (instruction.instruction_set != op.instruction_set) {
        reject(instruction,
               identity,
               FaultReason::invalid_encoding,
               "instruction set changes in a delay slot");
      }
      if (loop_setup(instruction)) {
        reject(instruction, identity, FaultReason::unsupported_instruction, "DO in a delay slot");
      }
      if (flush_cache(instruction) || pops_pc(instruction)) {
        reject(instruction,
               identity,
               FaultReason::unsupported_instruction,
               "FLUSH CACHE or POP PCSTK in a delay slot is not lowered");
      }
      if (branch(instruction) && (i != 1 || !complementary_jumps(op, instruction))) {
        reject(instruction, identity, FaultReason::invalid_encoding, "branch in a delay slot");
      }
      second = pc;
      pc = next_pc(instruction);
    }
    delays.emplace(op.address, DelaySlots{.first = first, .second = second, .resume = pc});
  }
  return delays;
}

void validate_loop_call(LoopPlan &plan,
                        LoopShape &shape,
                        const Instruction &op,
                        std::string_view identity) {
  const bool short_site = shape.length >= 2;
  const bool delayed_header = delayed(op) && shape.counted() &&
                              shape.length == loop_fetch_distance && op.address == shape.start;
  if ((shape.short_body() && !short_site) || !call_branch_instruction(op) ||
      (delayed(op) && !delayed_header)) {
    reject(op, identity, FaultReason::unsupported_instruction, "branch near the DO endpoint");
  }
  shape.has_reentry = true;
  auto site_shape = shape;
  site_shape.delayed_call = delayed_header;
  const auto [site, inserted] = plan.reentry_calls.try_emplace(op.address, site_shape);
  if (!inserted && shape.length < site->second.length) { site->second = site_shape; }
}

void plan_enclosing_call_returns(LoopPlan &plan) {
  // The same instruction can be in several tails. Qualify it after choosing
  // the innermost owner, independent of the order of the DO instructions.
  for (auto &[pc, shape] : plan.reentry_calls) {
    if (shape.short_body()) { continue; }
    for (unsigned gap = 1; gap <= loop_fetch_distance; ++gap) {
      const auto parent = plan.shapes.find((shape.end + gap) & maximum_pc);
      if (parent == plan.shapes.end() || !overlapping_tail(shape, parent->second)) { continue; }
      if (((parent->first - pc) & maximum_pc) <= loop_fetch_distance ||
          late_arithmetic_call(shape, pc)) {
        shape.suspends_enclosing_tail = true;
        break;
      }
    }
  }
}

void validate_nested_loop(const InstructionMap &code,
                          LoopPlan &plan,
                          const LoopShape &outer,
                          const Instruction &op,
                          unsigned remaining,
                          std::string_view identity) {
  const auto child = planned_loop_shape(op, plan.shapes);
  if (child.length >= remaining) {
    reject(op, identity, FaultReason::invalid_encoding, "nested DO crosses or shares its endpoint");
  }
  const auto gap = remaining - child.length;
  if (op.instruction_set == InstructionSet::visa && child.short_body() &&
      (!outer.counted() || outer.short_body() || !child.counted() ||
       op.bits != full_instruction_bits || gap <= loop_fetch_distance + 1)) {
    // A short child's final Fetch1 can name the fifth instruction after its
    // endpoint. Keep its refill separate from the enclosing endpoint.
    reject(op, identity, FaultReason::unsupported_instruction, "short nested VISA DO");
  }
  if (outer.arithmetic() && gap < loop_decode_distance) {
    reject(op, identity, FaultReason::invalid_encoding, "arithmetic DO endpoints are too close");
  }
  if (outer.short_body()) { plan.short_nested.emplace(child.end, outer); }
  if (overlapping_refill(child, outer) || overlapping_short_tail(child, outer)) {
    const auto overlap_words = child.short_body() ? child.length : loop_decode_distance;
    for (unsigned distance = 0; distance < overlap_words; ++distance) {
      const auto word = code.find((child.end - distance) & maximum_pc);
      if (word != code.end() && branch(*word->second)) {
        if ((child.short_body() || late_arithmetic_call(child, word->first)) &&
            call_branch_instruction(*word->second) && !delayed(*word->second)) {
          continue;
        }
        reject(*word->second,
               identity,
               FaultReason::unsupported_instruction,
               "branch across overlapping loop refill is unqualified");
      }
    }
  }
}

void validate_loop_counter_sample(const Instruction &op,
                                  const LoopShape &shape,
                                  unsigned remaining,
                                  std::string_view identity) {
  if (shape.counted() && remaining == loop_fetch_distance &&
      loaded_register(op) == curlcntr_register && memory_moves(op).count != 0) {
    reject(op,
           identity,
           FaultReason::unsupported_instruction,
           "memory write to CURLCNTR at a counted DO fetch sample");
  }
}

const Instruction &loop_body_word(const InstructionMap &code,
                                  const Instruction &setup,
                                  std::uint32_t pc,
                                  std::string_view identity) {
  const auto assigned = code.find(pc);
  if (assigned == code.end()) {
    reject(setup, identity, FaultReason::undeclared_entry, "DO body has an undeclared word");
  }
  const auto &body = *assigned->second;
  if (body.instruction_set != setup.instruction_set) {
    reject(body, identity, FaultReason::invalid_encoding, "instruction set changes in a DO body");
  }
  return body;
}

void measure_visa_loop(const InstructionMap &code,
                       const Instruction &setup,
                       LoopShape &shape,
                       std::string_view identity) {
  // The endpoint displacement is in parcels. Fetch1 samples the endpoint
  // while the fifth-to-last instruction executes, even if that word is short.
  std::array<std::uint32_t, loop_fetch_distance + 1> tail{};
  const auto last = (shape.end - shape.start) & maximum_pc;
  shape.length = 0;
  auto pc = shape.start;
  for (;;) {
    const auto &body = loop_body_word(code, setup, pc, identity);
    tail[shape.length % tail.size()] = pc;
    ++shape.length;
    if (pc == shape.end) { break; }
    pc = next_pc(body);
    if (((pc - shape.start) & maximum_pc) > last) {
      reject(
          setup, identity, FaultReason::invalid_encoding, "DO endpoint is inside an instruction");
    }
  }
  if (shape.length >= tail.size()) { shape.fetch_sample = tail[shape.length % tail.size()]; }
  if (shape.short_body()) {
    // The short body uses full-width instructions. The instructions after the
    // endpoint can have any VISA width when the buffered final turn drains.
    auto &addresses = shape.short_visa_tail.emplace();
    auto next = (shape.end + shape.address_units) & maximum_pc;
    for (auto &address : addresses) {
      address = next;
      const auto decoded = code.find(next);
      next = decoded != code.end() && decoded->second->instruction_set == InstructionSet::visa
                 ? next_pc(*decoded->second)
                 : (next + shape.address_units) & maximum_pc;
    }
  }
}

void validate_visa_loop_word(const Instruction &body,
                             const LoopShape &shape,
                             unsigned remaining,
                             std::string_view identity) {
  if (remaining < loop_fetch_distance && body.bits != full_instruction_bits) {
    reject(
        body, identity, FaultReason::invalid_encoding, "compressed instruction in a VISA DO tail");
  }
  if (!branch(body)) { return; }
  const auto slots = delayed(body) ? delay_slot_count : 0U;
  const bool before_fetch = remaining > loop_fetch_distance + slots;
  const bool endpoint_call = !shape.short_body() && remaining == 0 && !delayed(body);
  const bool early_abort = loop_abort(body) && before_fetch && !shape.short_body();
  if (!early_abort && (!call_branch_instruction(body) || (!before_fetch && !endpoint_call))) {
    reject(
        body, identity, FaultReason::unsupported_instruction, "branch near the VISA DO endpoint");
  }
}

void validate_loop_body(const InstructionMap &code,
                        const Instruction &setup,
                        LoopPlan &plan,
                        std::string_view identity) {
  const auto encoded = loop_shape(setup);
  if (encoded.deferred) { return; }
  auto &shape = plan.shapes.at(encoded.end);
  auto pc = shape.start;
  for (unsigned offset = 1; offset <= shape.length; ++offset) {
    const auto &op = loop_body_word(code, setup, pc, identity);
    pc = next_pc(op);
    const auto remaining = shape.length - offset;
    if (setup.instruction_set == InstructionSet::visa) {
      validate_visa_loop_word(op, shape, remaining, identity);
    }
    validate_loop_counter_sample(op, shape, remaining, identity);
    if (!shape.short_body() && jump_instruction(op) &&
        (indirect_branch(op) ||
         ((shape.end - branch_target(op)) & maximum_pc) < loop_fetch_distance)) {
      plan.jump_ends[op.address].push_back(shape.end);
    }
    if (loop_abort(op)) {
      const auto owner = plan.aborts.find(op.address);
      if (owner == plan.aborts.end() || shape.length < owner->second.length) {
        plan.aborts.insert_or_assign(op.address, shape);
      }
    } else if (branch(op) && remaining <= loop_fetch_distance) {
      const bool in_loop_jump = jump_instruction(op) && !indirect_branch(op) &&
                                shape.contains(branch_target(op)) && !shape.short_body() &&
                                remaining > loop_decode_distance;
      if (!in_loop_jump) { validate_loop_call(plan, shape, op, identity); }
    }
    if (loop_setup(op)) { validate_nested_loop(code, plan, shape, op, remaining, identity); }
  }
}

void validate_loop_aborts(const InstructionMap &code, LoopPlan &plan, std::string_view identity) {
  for (const auto &[pc, op] : code) {
    if (!loop_abort(*op)) { continue; }
    const auto site = plan.aborts.find(pc);
    if (site == plan.aborts.end()) {
      reject(*op, identity, FaultReason::unsupported_instruction, "LA has no declared DO body");
    }
    const auto &shape = site->second;
    const auto remaining = (shape.end - pc) & maximum_pc;
    if (shape.short_body() || remaining < loop_decode_distance) {
      reject(*op,
             identity,
             FaultReason::unsupported_instruction,
             "LA at this DO endpoint is unqualified");
    }
    if (!indirect_branch(*op) && shape.contains(branch_target(*op))) {
      reject(*op, identity, FaultReason::invalid_encoding, "LA target is inside its loop");
    }
    if (remaining < loop_fetch_distance) { plan.shapes.at(shape.end).has_tail_abort = true; }
  }
}

bool follows_loop_counter_write(const InstructionMap &code, std::uint32_t pc) {
  const auto next = code.find(pc);
  const auto previous = std::prev(next == code.begin() ? code.end() : next);
  return next_pc(*previous->second) == pc &&
         loaded_register(*previous->second) == curlcntr_register;
}

void validate_not_lce(const InstructionMap &code, LoopPlan &plan, std::string_view identity) {
  for (const auto &[pc, op] : code) {
    if (!observes_not_lce(*op)) { continue; }
    if (follows_loop_counter_write(code, pc)) {
      reject(*op,
             identity,
             FaultReason::unsupported_instruction,
             "IF NOT LCE immediately after a CURLCNTR write");
    }
    const LoopShape *owner = nullptr;
    for (const auto &[end, shape] : plan.shapes) {
      if (shape.contains(pc) && (owner == nullptr || shape.length < owner->length)) {
        owner = &shape;
      }
    }
    if (owner == nullptr || !owner->counted() || !owner->can_read_count(pc)) {
      reject(*op,
             identity,
             FaultReason::unsupported_instruction,
             "NOT LCE outside an admitted counted DO header or tail");
    }
    const auto unqualified_overlap = [&plan](const LoopShape &parent, const LoopShape &child) {
      const auto nested = plan.short_nested.find(child.end);
      return overlapping_tail(child, parent) &&
             ((!child.arithmetic() && !child.counted()) ||
              (parent.short_body() &&
               (nested == plan.short_nested.end() || nested->second.end != parent.end)));
    };
    const bool overlap = std::ranges::any_of(plan.shapes, [&](const auto &entry) {
      return unqualified_overlap(*owner, entry.second) || unqualified_overlap(entry.second, *owner);
    });
    if (overlap) {
      reject(
          *op, identity, FaultReason::unsupported_instruction, "NOT LCE at an overlapping DO tail");
    }
    plan.not_lce.emplace(pc, *owner);
    plan.lce_endpoints.insert(owner->end);
  }
}

void plan_short_counted_tails(LoopPlan &plan) {
  for (const auto &[end, parent] : plan.short_nested) {
    if (plan.lce_endpoints.contains(parent.end)) { plan.short_parent_tails.insert(parent.end); }
  }
  for (const auto end : plan.lce_endpoints) {
    if (!plan.shapes.at(end).short_body()) { continue; }
    const auto slot =
        plan.short_parent_tails.contains(end) ? short_parent_tail_slot : short_counted_tail_slot;
    plan.lce_slots.insert(slot);
  }
}

void plan_counted_tails(LoopPlan &plan) {
  plan_short_counted_tails(plan);
  std::vector<const LoopShape *> ordered;
  for (const auto &[end, shape] : plan.shapes) {
    if (!shape.counted() || shape.short_body()) { continue; }
    if (shape.has_reentry || shape.has_tail_abort || plan.lce_endpoints.contains(end)) {
      ordered.push_back(&shape);
    }
  }
  // A long counted tail can coexist with an ancestor's tail while both drain.
  // Only endpoints within four words can overlap, including across PC wrap.
  std::ranges::sort(ordered, std::ranges::greater{}, &LoopShape::length);
  for (const auto *shape : ordered) {
    std::array<bool, loop_stack_capacity> used{};
    for (unsigned gap = 1; gap <= loop_fetch_distance; ++gap) {
      const auto parent =
          plan.long_tail_indices.find((shape->end + gap * shape->address_units) & maximum_pc);
      if (parent != plan.long_tail_indices.end() &&
          overlapping_tail(*shape, plan.shapes.at(parent->first))) {
        used[parent->second] = true;
      }
    }
    const auto index = static_cast<std::size_t>(std::ranges::find(used, false) - used.begin());
    plan.long_tail_indices.emplace(shape->end, index);
    plan.long_tail_count = std::max(plan.long_tail_count, index + 1);
    if (plan.lce_endpoints.contains(shape->end)) {
      plan.lce_slots.insert(counted_tail_slot + index);
    }
  }
}

LoopPlan validate_loop_bodies(const InstructionMap &code, std::string_view identity) {
  LoopPlan plan;
  for (const auto &[pc, word] : code) {
    if (!loop_setup(*word)) { continue; }
    auto shape = loop_shape(*word);
    if (shape.deferred) {
      plan.deferred = true;
      continue;
    }
    if (word->instruction_set == InstructionSet::visa) {
      measure_visa_loop(code, *word, shape, identity);
    }
    if (!plan.shapes.emplace(shape.end, shape).second) {
      reject(*word,
             identity,
             FaultReason::invalid_encoding,
             "multiple DO instructions share an endpoint");
    }
  }
  for (const auto &entry : code) {
    const auto &op = *entry.second;
    if (!loop_setup(op)) { continue; }
    validate_loop_body(code, op, plan, identity);
  }
  plan_enclosing_call_returns(plan);
  validate_loop_aborts(code, plan, identity);
  validate_not_lce(code, plan, identity);
  plan_counted_tails(plan);
  return plan;
}

void add_deferred_loop(const CodeVariant &variant,
                       const InstructionMap &code,
                       LoopPlan &plan,
                       std::string_view identity) {
  const auto &loop = variant.deferred_loop;
  if (!loop) { return; }
  const auto start = loop->start;
  const auto end = start + 1;
  const auto condition = loop->condition & 15U;
  if (start >= maximum_pc || loop->condition > true_condition || condition == 15 ||
      (condition >= 9 && condition <= 12) ||
      std::ranges::find(variant.entries, start) == variant.entries.end() || !code.contains(start) ||
      !code.contains(end) || !plan.shapes.empty() || plan.deferred) {
    refuse(FaultReason::invalid_image, identity, variant.id, start, "invalid deferred DO body");
  }
  for (const auto address : {start, end}) {
    const auto &op = *code.at(address);
    if (branch(op) || idle(op) || flush_cache(op) || loop_setup(op) || writes_stack_pointer(op)) {
      reject(op, identity, FaultReason::unsupported_instruction, "control in deferred DO body");
    }
  }
  plan.shapes.emplace(end,
                      LoopShape{.start = start,
                                .end = end,
                                .length = 2,
                                .term = loop->condition,
                                .fetch_sample = std::nullopt,
                                .program_store_before_fetch = loop->program_store_before_fetch});
}

bool has_sequential_successor(const Instruction &op) {
  return !branch(op) || branch_condition(op) != true_condition ||
         (call_branch_instruction(op) && !delayed(op));
}

enum class EntryContext : std::uint8_t { ordinary, delay_handoff, loop_handoff };

std::vector<std::uint32_t> connection_roots(const DelayPlan &delays,
                                            const LoopMap &shapes,
                                            std::uint32_t entry,
                                            EntryContext context) {
  std::vector<std::uint32_t> pending{entry};
  if (context == EntryContext::ordinary) { return pending; }
  // A previously issued delayed branch can supply a continuation into its slots.
  for (const auto &[origin, slots] : delays) {
    if (slots.first == entry || slots.second == entry) { pending.push_back(origin); }
  }
  if (context == EntryContext::loop_handoff) {
    // A suspended call can resume its enclosing loop even from outside the body.
    for (const auto &[end, shape] : shapes) {
      pending.push_back((shape.start - shape.address_units) & maximum_pc);
    }
  }
  return pending;
}

std::vector<Instruction> connected_code(const InstructionMap &code,
                                        const CodeVariant &variant,
                                        const Partitions &partitions,
                                        const LoopMap &shapes,
                                        const DelayPlan &delays,
                                        std::uint32_t entry,
                                        EntryContext context) {
  std::set<std::uint32_t> visited;
  auto pending = connection_roots(delays, shapes, entry, context);
  std::set<std::uint32_t> slots;
  while (!pending.empty()) {
    const auto address = pending.back();
    pending.pop_back();
    const auto found = code.find(address);
    if (found == code.end() || !visited.insert(address).second) { continue; }
    const auto &op = *found->second;
    const auto loop = shapes.find(address);
    if (loop != shapes.end()) { pending.push_back(loop->second.start); }
    if (const auto sequence = delays.find(address); sequence != delays.end()) {
      slots.insert(sequence->second.first);
      slots.insert(sequence->second.second);
      if (call_branch_instruction(op)) { pending.push_back(sequence->second.resume); }
    }
    if (transfer_branch(op) && !indirect_branch(op) &&
        (!partitions.calls || !partitioned_call(op, variant, shapes, delays))) {
      pending.push_back(branch_target(op));
    }
    if (has_sequential_successor(op) && !partitions.spans.contains(next_pc(op))) {
      pending.push_back(next_pc(op));
    }
  }
  visited.merge(slots);
  std::vector<Instruction> result;
  result.reserve(visited.size());
  for (const auto address : visited) { result.push_back(*code.at(address)); }
  return result;
}

EntryContext
entry_context(const PreparedImage &image, const CodeVariant &variant, std::uint32_t entry) {
  if (std::ranges::any_of(image.loop_handoffs, [&](const LoopHandoff &edge) {
        return edge.to == variant.id && edge.address == entry;
      })) {
    return EntryContext::loop_handoff;
  }
  const bool transfer =
      std::ranges::any_of(image.code.transitions, [&](const CodeTransition &edge) {
        return edge.address == entry && std::ranges::contains(edge.to_variants, variant.id);
      });
  return transfer ? EntryContext::delay_handoff : EntryContext::ordinary;
}

struct VariantLoopPlan {
  const CodeVariant &variant;
  const InstructionMap &code;
  const LoopPlan &loops;
};

bool changes_call_context(const Instruction &op) {
  if (writes_mode_bits(op)) {
    return (static_cast<std::uint32_t>(op.word) & supported_mode_data_bits) != 0;
  }
  return writes_mode(op) || edits_loop_address(op);
}

// An adjacent span with its own declared entry can take a sequential
// transfer through the native ABI. Leave a branch with its slots and return
// site, a hardware loop with its tail, and a control edit with its successor.
Partitions
plan_partitions(const CodeImage &image, const VariantLoopPlan &plan, const DelayPlan &delays) {
  const auto &[variant, code, loops] = plan;
  if (variant.entries.size() < 2 || std::ranges::any_of(image.transitions, [&](const auto &edge) {
        return edge.from_variant == variant.id;
      })) {
    return {};
  }
  Partitions result;
  result.calls = std::ranges::none_of(
      code, [](const auto &entry) { return changes_call_context(*entry.second); });
  if (variant.deferred_loop || !image.transitions.empty() ||
      std::ranges::any_of(code,
                          [](const auto &entry) { return edits_loop_address(*entry.second); })) {
    return result;
  }
  for (const auto &span : variant.spans) {
    const auto target = span.address;
    if (!std::ranges::contains(variant.entries, target)) { continue; }
    const auto current = code.find(target);
    if (current == code.end() || current == code.begin()) { continue; }
    const auto &previous = *std::prev(current)->second;
    if (next_pc(previous) != target || previous.instruction_set != span.instruction_set ||
        branch(previous) || loop_setup(previous) || writes_mode(previous) ||
        writes_mode2(previous) || idle(previous) || flush_cache(previous)) {
      continue;
    }
    if (std::ranges::any_of(delays, [&](const auto &item) {
          const auto &slots = item.second;
          return slots.first == target || slots.second == target ||
                 slots.second == previous.address;
        })) {
      continue;
    }
    if (std::ranges::any_of(loops.shapes, [&](const auto &item) {
          return item.second.contains(target) || item.second.contains(previous.address);
        })) {
      continue;
    }
    result.spans.insert(target);
  }
  // A cut at each tiny span can spend more time handing over registers
  // than executing the body. Keep the first shared tail and leave a short
  // straight-line prefix with it. Distances count instructions, not parcels.
  constexpr unsigned spacing = 16;
  unsigned keep{};
  std::uint32_t expected{};
  for (const auto &[address, op] : code) {
    if (address != expected) { keep = 0; }
    if (keep != 0) {
      result.spans.erase(address);
      --keep;
    } else if (result.spans.contains(address)) {
      keep = spacing - 1;
    }
    expected = next_pc(*op);
  }
  return result;
}

bool same_loop_jumps(const VariantLoopPlan &source, const VariantLoopPlan &destination) {
  for (const auto &[pc, ends] : source.loops.jump_ends) {
    const auto &op = *source.code.at(pc);
    if (op.word != destination.code.at(pc)->word) { return false; }
    if (!indirect_branch(op)) { continue; }
    for (const auto end : ends) {
      for (unsigned offset = 0; offset < loop_fetch_distance; ++offset) {
        const auto target = (end - offset) & maximum_pc;
        if (declared_entry(source.variant, target) != declared_entry(destination.variant, target)) {
          return false;
        }
      }
    }
  }
  return true;
}

std::vector<LoopHandoff> loop_handoffs(const CodeImage &image,
                                       const std::map<std::uint32_t, InstructionMap> &code,
                                       const std::map<std::uint32_t, LoopPlan> &loops) {
  std::vector<LoopHandoff> result;
  const auto plan = [&](std::uint32_t id) {
    return VariantLoopPlan{.variant = *std::ranges::find(image.variants, id, &CodeVariant::id),
                           .code = code.at(id),
                           .loops = loops.at(id)};
  };
  for (const auto &edge : image.transitions) {
    const auto source = plan(edge.from_variant);
    if (source.loops.shapes.empty()) { continue; }
    for (const auto target : edge.to_variants) {
      const auto destination = plan(target);
      if (source.loops == destination.loops && same_loop_jumps(source, destination)) {
        result.push_back({.from = edge.from_variant, .to = target, .address = edge.address});
      }
    }
  }
  return result;
}

void collect_continuations(std::vector<Continuation> &continuations,
                           const std::vector<Instruction> &connected,
                           const CodeVariant &variant,
                           const LoopMap &reentry_calls,
                           const DelayPlan &delays,
                           std::uint32_t entry) {
  for (const auto next : call_continuations(connected, reentry_calls, delays)) {
    if (std::ranges::find(connected, next, &Instruction::address) != connected.end()) {
      continuations.push_back({.variant = variant.id, .address = next, .root = entry});
    }
  }
}

bool linear_mixed_pipeline_packet(const Instruction &op) {
  if (op.type == nop_type) { return true; }
  if (op.type == immediate_move_type) { return data_register(loaded_register(op)); }
  if (single_memory_transfer(op) || conditional_memory(op)) {
    const auto move = memory_move(op);
    return pipeline_address_store(op, move);
  }
  if (op.type != register_move_type) { return false; }
  const auto move = register_move(op);
  if (move.swap || !data_register(move.destination)) { return false; }
  if (pipeline_address_register(move.source)) { return pipeline_fixed_compute(op.compute); }
  return data_register(move.source) && op.compute.kind == ComputeKind::none;
}

bool declared_visa_decode_successors(const InstructionMap &code, const Instruction &op) {
  const auto first = code.find(next_pc(op));
  if (first == code.end() || first->second->instruction_set != InstructionSet::visa) {
    return false;
  }
  const auto decode = code.find(next_pc(*first->second));
  return decode != code.end() && decode->second->instruction_set == InstructionSet::visa;
}

bool declared_visa_full_fetch(const InstructionMap &code, const Instruction &op) {
  auto address = next_pc(op);
  for (unsigned i = 0; i < loop_fetch_distance; ++i) {
    const auto next = code.find(address);
    if (next == code.end() || next->second->instruction_set != InstructionSet::visa ||
        next->second->bits != full_instruction_bits) {
      return false;
    }
    address = next_pc(*next->second);
  }
  return true;
}

bool compact_visa_reaches_pc_wrap(const InstructionMap &code) {
  if (!code.contains(0)) { return false; }
  auto next = std::uint32_t{};
  for (const auto &[address, packet] : code | std::views::reverse) {
    if (packet->instruction_set != InstructionSet::visa || next_pc(*packet) != next) { break; }
    if (packet->bits != full_instruction_bits) { return true; }
    next = address;
  }
  return false;
}

bool full_width_visa_redirect(const InstructionMap &code, const Instruction &jump) {
  const auto &first = *code.at(next_pc(jump));
  const auto &second = *code.at(next_pc(first));
  const auto &target = *code.at(branch_target(jump));
  return jump.bits == full_instruction_bits && first.bits == full_instruction_bits &&
         second.bits == full_instruction_bits && target.bits == full_instruction_bits;
}

using VisaStream = std::ranges::subrange<InstructionMap::const_iterator>;

bool project_visa_stream(VisaStream stream, VisaPipelineSamples &samples) {
  constexpr std::uint32_t short_sram_start = 0x100000;
  constexpr std::uint32_t short_sram_end = 0x200000;
  constexpr std::uint32_t block_parcels = 0x40000;
  const auto first = stream.begin()->first;
  const auto *const last = std::prev(stream.end())->second;
  const auto block_end = (first / block_parcels + 1) * block_parcels;
  if (first < short_sram_start || last->address >= short_sram_end || next_pc(*last) > block_end) {
    return false;
  }
  auto address = first;
  for (const auto &op : stream | std::views::values) {
    const bool head_fetch_store = op->address == first && compact_fetch_store(*op);
    if (op->address != address || op->instruction_set != InstructionSet::visa ||
        !linear_mixed_pipeline_packet(*op) ||
        ((single_memory_transfer(*op) || conditional_memory(*op)) && !head_fetch_store) ||
        op->compute.kind != ComputeKind::none) {
      return false;
    }
    address = next_pc(*op);
  }
  constexpr auto burst = full_instruction_bits / short_instruction_bits;
  constexpr auto buffer_and_prefetch = 5U + burst;
  // Fetch1 and Fetch2 fill the first two bursts before the first Decode.
  // At the same clock as Decode, Fetch1 can accept another burst once at
  // most one pending burst and the five alignment-buffer parcels remain.
  auto fetch = first + burst;
  auto next_fetch = fetch + burst;
  auto issuing = stream.begin();
  unsigned decoded{};
  for (auto decode = stream.begin(); decode != stream.end(); ++decode, ++decoded) {
    if (next_fetch + burst > block_end) { break; }
    if (next_fetch - decode->first <= buffer_and_prefetch) {
      fetch = next_fetch;
      next_fetch += burst;
    }
    if (decoded < loop_decode_distance) { continue; }
    if (fetch + burst <= address) {
      samples.emplace(issuing->first, VisaPipelineSample{.fetch1 = fetch, .decode = decode->first});
    }
    ++issuing;
  }
  return true;
}

VisaPipelineSamples project_visa_pipeline(const CodeVariant &variant, const InstructionMap &code) {
  if (!variant.interrupt_vectors.empty() || variant.deferred_loop || code.empty()) { return {}; }
  std::set<std::uint32_t> entries(variant.entries.begin(), variant.entries.end());
  VisaPipelineSamples samples;
  for (auto start = code.begin(); start != code.end();) {
    if (entries.erase(start->first) != 1) { return {}; }
    auto end = std::next(start);
    while (end != code.end() && next_pc(*std::prev(end)->second) == end->first) {
      // Execution from a second entry in this stream can reach the same
      // observer with a different Fetch1 address and IAB history.
      if (entries.contains(end->first)) { return {}; }
      ++end;
    }
    if (!project_visa_stream(VisaStream(start, end), samples)) { return {}; }
    start = end;
  }
  if (!entries.empty()) { return {}; }
  return samples;
}

void validate_mixed_visa_reads(const InstructionMap &code,
                               const Instruction &observer,
                               std::string_view identity,
                               const VisaPipelineSamples &pipeline_samples) {
  // A contiguous predecessor can reach parcel zero from the top of PC space.
  std::optional<std::uint32_t> previous_next{0U};
  auto full_width_prefix = !compact_visa_reaches_pc_wrap(code);
  const auto has_redirect = std::ranges::any_of(code, [](const auto &entry) {
    const auto &op = *entry.second;
    return op.instruction_set == InstructionSet::visa && branch(op);
  });
  for (const auto &entry : code) {
    const auto &op = *entry.second;
    if (op.instruction_set != InstructionSet::visa) {
      previous_next.reset();
      continue;
    }
    if (previous_next != op.address) { full_width_prefix = true; }
    full_width_prefix &= op.bits == full_instruction_bits;
    previous_next = next_pc(op);
    const auto reg = data_source_register(op);
    // Table 4-2 applies before a compact packet reaches the alignment buffer.
    if (reg == faddr_register && !pipeline_samples.contains(op.address) &&
        (has_redirect || !full_width_prefix || !declared_visa_full_fetch(code, op))) {
      reject(
          op, identity, FaultReason::unsupported_instruction, "Mixed VISA FADDR needs IAB timing");
    }
    // Table 4-7 places a freshly fetched full-width target in Decode
    // during the second slot. The untaken path uses the declared widths.
    if (branch(op) && full_width_prefix && full_width_visa_redirect(code, op)) { continue; }
    if (!linear_mixed_pipeline_packet(op)) {
      reject(observer,
             identity,
             FaultReason::unsupported_instruction,
             "Mixed VISA pipeline addresses require a qualified linear stream");
    }
    if (reg == daddr_register && !declared_visa_decode_successors(code, op)) {
      reject(op,
             identity,
             FaultReason::unsupported_instruction,
             "Mixed VISA DADDR needs both declared successor instructions");
    }
  }
}

bool qualified_visa_pipeline_jump(const InstructionMap &code, const Instruction &op) {
  if (!direct_pipeline_jump(op) || !declared_visa_decode_successors(code, op)) { return false; }
  const auto target = code.find(branch_target(op));
  return target != code.end() && target->second->instruction_set == InstructionSet::visa &&
         declared_visa_decode_successors(code, *target->second);
}

void validate_visa_pipeline_reads(const InstructionMap &code,
                                  std::string_view identity,
                                  const VisaPipelineSamples &pipeline_samples) {
  const auto observer = std::ranges::find_if(code, [](const auto &entry) {
    const auto &op = *entry.second;
    return op.instruction_set == InstructionSet::visa &&
           pipeline_address_register(data_source_register(op));
  });
  if (observer == code.end()) { return; }
  const bool mixed = std::ranges::any_of(code, [](const auto &entry) {
    return entry.second->instruction_set == InstructionSet::visa &&
           entry.second->bits != full_instruction_bits;
  });
  if (std::ranges::any_of(code, [&](const auto &entry) {
        const auto &op = *entry.second;
        if (op.instruction_set != InstructionSet::visa) { return false; }
        if (branch(op)) { return !qualified_visa_pipeline_jump(code, op); }
        return idle(op) || loop_setup(op) || flush_cache(op) || program_data_access(op);
      })) {
    reject(*observer->second,
           identity,
           FaultReason::unsupported_instruction,
           "VISA pipeline address requires linear code or a qualified full-width delayed JUMP");
  }
  if (mixed) { validate_mixed_visa_reads(code, *observer->second, identity, pipeline_samples); }
}

void plan_native_units(PreparedImage &image,
                       const VariantLoopPlan &plan,
                       const DelayPlan &delays,
                       const Partitions &partitions,
                       std::vector<Continuation> &continuations) {
  const auto &[variant, code, loops] = plan;
  std::set<std::uint32_t> entries(variant.entries.begin(), variant.entries.end());
  for (const auto &request : variant.interrupt_vectors) { entries.insert(request.vector); }
  for (const auto entry : entries) {
    const auto connected = connected_code(code,
                                          variant,
                                          partitions,
                                          loops.shapes,
                                          delays,
                                          entry,
                                          entry_context(image, variant, entry));
    collect_continuations(continuations, connected, variant, loops.reentry_calls, delays, entry);
    // Keep the entry's original context check. In particular, bits used
    // only downstream must still cause redispatch after a MODE1 write.
    const auto mask = partitions.spans.empty()
                          ? context_mask(connected, loops, image.options.mode)
                          : context_mask(connected_code(code,
                                                        variant,
                                                        {.calls = partitions.calls, .spans = {}},
                                                        loops.shapes,
                                                        delays,
                                                        entry,
                                                        entry_context(image, variant, entry)),
                                         loops,
                                         image.options.mode);
    for (const auto value : native_contexts(mask, image.options)) {
      auto symbol = "sharc_" + image.identity + "_v" + std::to_string(variant.id) + "_e" +
                    std::to_string(entry) + "_m" + std::to_string(value);
      image.exports.push_back(symbol);
      image.units.push_back({.variant = variant.id,
                             .entry = entry,
                             .mask = mask,
                             .context = value,
                             .symbol = std::move(symbol)});
    }
  }
}

llvm::SmallVector<char, 0>
encode_module(llvm::Module &module, llvm::DIBuilder &debug, std::string_view identity) {
  finalize_debug(module, debug);
  std::string error;
  llvm::raw_string_ostream diagnostic(error);
  if (llvm::verifyModule(module, &diagnostic)) {
    refuse(
        FaultReason::invalid_image, identity, 0, 0, "generated LLVM module is invalid: " + error);
  }
  llvm::SmallVector<char, 0> bytes;
  llvm::raw_svector_ostream output(bytes);
  llvm::WriteBitcodeToFile(module, output);
  return bytes;
}
} // namespace

VisaPipelineByVariant linear_visa_pipeline_samples(const CodeImage &image,
                                                   std::span<const Instruction> instructions) {
  if (!image.transitions.empty() || std::ranges::none_of(instructions, [](const Instruction &op) {
        return op.instruction_set == InstructionSet::visa &&
               data_source_register(op) == faddr_register;
      })) {
    return {};
  }
  std::map<std::uint32_t, InstructionMap> code;
  for (const auto &op : instructions) { code[op.variant].emplace(op.address, &op); }
  VisaPipelineByVariant samples;
  for (const auto &variant : image.variants) {
    const auto &packets = code[variant.id];
    const auto visa_read = [](const auto &item) {
      const auto &op = *item.second;
      return op.instruction_set == InstructionSet::visa &&
             data_source_register(op) == faddr_register;
    };
    const auto compact = [](const auto &item) {
      const auto &op = *item.second;
      return op.instruction_set == InstructionSet::visa && op.bits != full_instruction_bits;
    };
    if (std::ranges::any_of(packets, visa_read) && std::ranges::any_of(packets, compact)) {
      samples.emplace(variant.id, project_visa_pipeline(variant, packets));
    }
  }
  return samples;
}

unsigned int fixed_point_branch_cycles(const Instruction &op) {
  if (op.type != direct_branch_type || call_branch_instruction(op) || loop_abort(op) ||
      delayed(op) || (op.word & clear_interrupt_branch) != 0 ||
      branch_condition(op) != true_condition || branch_target(op) != op.address) {
    return 0;
  }
  return 1 + branch_penalty;
}

FlagPoll fixed_flag_poll(const Instruction &test, const Instruction &branch) {
  constexpr unsigned not_tf = 29;
  if (test.type != system_bit_type || system_bit_register(test) != flags_ureg ||
      system_bit_operation(test) != SystemBitOperation::test || test.variant != branch.variant ||
      test.instruction_set != branch.instruction_set || next_pc(test) != branch.address ||
      branch.type != direct_branch_type || call_branch_instruction(branch) || loop_abort(branch) ||
      delayed(branch) || interrupt_clear(branch) || branch_condition(branch) != not_tf ||
      branch_target(branch) != test.address) {
    return {};
  }
  const auto mask = static_cast<std::uint32_t>(test.word);
  if (!std::has_single_bit(mask) || (mask & flag_level_mask) == 0) { return {}; }
  // The test and branch issue once each. The branch has the preceding
  // test's Address interlock and the ordinary taken-branch refill.
  return {.mask = mask, .cycles = 3U + branch_penalty};
}

bool foreground_register_op(const Instruction &op) {
  constexpr auto compact_nop = std::uint64_t{1} << 32;
  const bool nop = op.type == nop_type && (op.word == 0 || op.word == compact_nop);
  return nop || inactive_emulator_idle(op) ||
         (op.type == conditional_compute_type && branch_condition(op) == true_condition);
}

std::shared_ptr<const PreparedImage>
lower_image(const CodeImage &image, const CompileOptions &options, const NativeBuilder *builder) {
  auto result = std::make_shared<PreparedImage>();
  result->identity = input_identity(image, options);
  validate_options(image, options, result->identity);
  const auto instructions = decode(image, result->identity);
  std::map<std::uint32_t, InstructionMap> variant_code;
  for (const auto &instruction : instructions) {
    validate(instruction, result->identity);
    variant_code[instruction.variant].emplace(instruction.address, &instruction);
  }
  result->code = image;
  result->options = options;
  auto visa_pipeline = linear_visa_pipeline_samples(image, instructions);
  std::vector<Continuation> continuations;
  std::map<std::uint32_t, LoopPlan> variant_loops;
  std::map<std::uint32_t, DelayPlan> variant_delays;
  std::map<std::uint32_t, Partitions> partitions;
  for (const auto &variant : image.variants) {
    validate_memory_layout(variant, result->identity);
    const auto &code = variant_code[variant.id];
    validate_visa_pipeline_reads(code, result->identity, visa_pipeline[variant.id]);
    variant_delays.emplace(variant.id, plan_delay_slots(code, result->identity));
    auto plan = validate_loop_bodies(code, result->identity);
    add_deferred_loop(variant, code, plan, result->identity);
    variant_loops.emplace(variant.id, std::move(plan));
  }
  result->loop_handoffs = loop_handoffs(image, variant_code, variant_loops);
  for (const auto &variant : image.variants) {
    const VariantLoopPlan plan{.variant = variant,
                               .code = variant_code.at(variant.id),
                               .loops = variant_loops.at(variant.id)};
    const auto &delays = variant_delays.at(variant.id);
    const auto &cuts =
        partitions.emplace(variant.id, plan_partitions(image, plan, delays)).first->second;
    plan_native_units(*result, plan, delays, cuts, continuations);
  }
  const PipelineWrites pipeline_writes{
      .pointer = std::ranges::any_of(instructions, writes_stack_pointer),
      .loop_counter = std::ranges::any_of(
          instructions,
          [](const Instruction &op) { return loaded_register(op) == curlcntr_register; }),
      .loop_address = std::ranges::any_of(instructions, edits_loop_address),
      .mode = std::ranges::any_of(instructions, writes_mode)};
  const auto encode = [&](std::span<const NativeUnit> units,
                          std::optional<NativeAbi::Partition> partition) {
    llvm::LLVMContext context;
    llvm::Module module(result->identity, context);
    module.addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
    llvm::DIBuilder debug(module);
    debug.createCompileUnit(llvm::dwarf::DW_LANG_C_plus_plus,
                            debug.createFile("sharc", ""),
                            "sharc",
                            true,
                            "",
                            0,
                            "",
                            llvm::DICompileUnit::LineTablesOnly);
    const NativeAbi abi(module, result->units, continuations, partition);
    const auto linked_io = declare_io_callbacks(module, *result);
    for (const auto &unit : units) {
      const auto variant = std::ranges::find(image.variants, unit.variant, &CodeVariant::id);
      const auto &plan = variant_loops.at(unit.variant);
      const auto &delays = variant_delays.at(unit.variant);
      Lowering(
          module,
          debug,
          options,
          abi,
          linked_io,
          *variant,
          std::ranges::any_of(image.transitions,
                              [&](const auto &edge) { return edge.from_variant == unit.variant; }),
          partitions.at(unit.variant),
          connected_code(variant_code.at(unit.variant),
                         *variant,
                         partitions.at(unit.variant),
                         plan.shapes,
                         delays,
                         unit.entry,
                         entry_context(*result, *variant, unit.entry)),
          unit,
          plan,
          delays,
          pipeline_writes,
          visa_pipeline.at(unit.variant))
          .emit();
    }
    return encode_module(module, debug, result->identity);
  };
  if (builder == nullptr) {
    const auto bytes = encode(result->units, std::nullopt);
    const auto data = std::as_bytes(std::span(bytes.data(), bytes.size()));
    result->bitcode.assign(data.begin(), data.end());
  } else {
    std::set<std::uint32_t> dispatchers;
    for (const auto &unit : result->units) {
      const NativeAbi::Partition partition{.unit = unit,
                                           .identity = result->identity,
                                           .defines_dispatch =
                                               dispatchers.insert(unit.variant).second};
      if (builder->reuse != nullptr && builder->reuse(builder->owner, unit.symbol)) { continue; }
      const auto bytes = encode(std::span(&unit, 1), partition);
      builder->emit(
          builder->owner, unit.symbol, std::as_bytes(std::span(bytes.data(), bytes.size())));
    }
  }
  return result;
}
} // namespace sharc::detail
