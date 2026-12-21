// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <sharc/core.hpp>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sharc::detail {
inline constexpr std::uint8_t full_instruction_bits = 48;
inline constexpr std::uint8_t wide_instruction_bits = 32;
inline constexpr std::uint8_t short_instruction_bits = 16;

[[nodiscard]] constexpr unsigned fetch_address_units(InstructionSet set) {
  return set == InstructionSet::visa ? full_instruction_bits / short_instruction_bits : 1U;
}

inline constexpr std::uint32_t maximum_pc = 0xffffff;
inline constexpr unsigned interrupt_source_count = 42;
inline constexpr unsigned parallel_memory_type = 1;
inline constexpr unsigned register_offset_memory_type = 3;
inline constexpr unsigned immediate_offset_memory_type = 4;
inline constexpr unsigned immediate_shift_type = 6;
inline constexpr unsigned branch_memory_type = 10;
inline constexpr unsigned absolute_memory_type = 14;
inline constexpr unsigned memory_move_type = 15;
inline constexpr unsigned immediate_memory_store_type = 16;

[[nodiscard]] inline std::size_t code_extent(const CodeSpan &span) {
  constexpr auto parcels_per_word = full_instruction_bits / short_instruction_bits;
  return span.instruction_set == InstructionSet::visa ? span.parcels.size()
                                                      : span.parcels.size() / parcels_per_word;
}

enum class ComputeKind : std::uint8_t {
  none,
  alu,
  multiplier,
  shifter,
  shift_immediate,
  dual_alu,
  multiply_alu,
  multiply_dual_alu,
  mr_transfer
};

struct Compute {
  ComputeKind kind{ComputeKind::none};
  std::uint8_t opcode{};
  std::array<std::uint8_t, 3> outputs{};
  std::array<std::uint8_t, 4> inputs{};
  std::uint32_t raw{};
  std::uint16_t immediate{};
};

struct Instruction {
  std::uint32_t variant{}, address{};
  std::uint64_t word{};
  std::uint8_t type{}, bits{};
  Compute compute;
  InstructionSet instruction_set{InstructionSet::isa};
};

constexpr unsigned frame_instruction_type = 25;
constexpr unsigned frame_pointer_index = 6;
constexpr unsigned stack_pointer_index = 7;
constexpr unsigned frame_pointer_ureg = 0x16;
constexpr unsigned stack_pointer_ureg = 0x17;

constexpr bool frame_restore(const Instruction &instruction) {
  constexpr std::uint64_t full_rframe = 0x190000000000;
  constexpr std::uint64_t short_rframe = 0x190100000000;
  return instruction.type == frame_instruction_type &&
         ((instruction.bits == full_instruction_bits && instruction.word == full_rframe) ||
          (instruction.instruction_set == InstructionSet::visa &&
           instruction.bits == short_instruction_bits && instruction.word == short_rframe));
}

constexpr bool frame_jump(const Instruction &instruction) {
  constexpr std::uint64_t prefix_mask = 0xffffff000000;
  constexpr std::uint64_t direct = 0x180400000000;
  constexpr std::uint64_t relative = 0x184400000000;
  const auto prefix = instruction.word & prefix_mask;
  return instruction.type == frame_instruction_type && instruction.bits == full_instruction_bits &&
         (prefix == direct || prefix == relative);
}

constexpr bool single_memory_transfer(const Instruction &instruction) {
  return (instruction.type >= absolute_memory_type &&
          instruction.type <= immediate_memory_store_type) ||
         frame_restore(instruction);
}

constexpr bool compact_dm_transfer(const Instruction &instruction) {
  return instruction.type == register_offset_memory_type &&
         instruction.bits == short_instruction_bits;
}

constexpr bool conditional_memory(const Instruction &instruction) {
  constexpr unsigned prefix_shift = 44;
  return instruction.type == register_offset_memory_type ||
         instruction.type == immediate_offset_memory_type ||
         instruction.type == branch_memory_type ||
         (instruction.type == immediate_shift_type && (instruction.word >> prefix_shift) == 8);
}

enum class MemoryAddressing : std::uint8_t { indexed_offset, absolute, postmodified };

struct MemoryMove {
  unsigned index{}, reg{};
  std::optional<unsigned> modifier = std::nullopt;
  MemorySpace space{};
  bool write{}, force_long{};
  MemoryAddressing addressing{};
  std::uint32_t address_operand{};
  std::optional<std::uint32_t> immediate = std::nullopt;
};

struct MemoryMoves {
  std::array<MemoryMove, 2> transfers{};
  std::size_t count{};

  [[nodiscard]] auto begin() const { return transfers.begin(); }

  [[nodiscard]] auto end() const { return transfers.begin() + static_cast<std::ptrdiff_t>(count); }
};

[[nodiscard]] MemoryMove memory_move(const Instruction &instruction);
[[nodiscard]] MemoryMoves memory_moves(const Instruction &instruction);

inline constexpr std::string_view io_read_role = "read";
inline constexpr std::string_view io_write_role = "write";

[[nodiscard]] inline std::span<const std::uint32_t> mode1_contexts(const CompileOptions &options) {
  if (options.mode1_contexts) { return *options.mode1_contexts; }
  return {};
}

void validate_options(const CodeImage &image,
                      const CompileOptions &options,
                      std::string_view identity);

[[nodiscard]] unsigned int fixed_point_branch_cycles(const Instruction &op);

struct FlagPoll {
  std::uint32_t mask{};
  unsigned cycles{};
};

[[nodiscard]] FlagPoll fixed_flag_poll(const Instruction &test, const Instruction &branch);
[[nodiscard]] bool foreground_register_op(const Instruction &op);
[[nodiscard]] Compute decode_compute(const Instruction &instruction, std::string_view identity);
[[nodiscard]] std::vector<Instruction> decode(const CodeImage &image, std::string_view identity);
[[nodiscard]] std::string input_identity(const CodeImage &image, const CompileOptions &options);
[[noreturn]] void refuse(FaultReason reason,
                         std::string_view identity,
                         std::uint32_t variant,
                         std::uint32_t address,
                         std::string message,
                         std::uint64_t word = 0,
                         std::uint8_t bits = 0);
} // namespace sharc::detail
