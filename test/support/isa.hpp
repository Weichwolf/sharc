// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "check.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <sharc/core.hpp>
#include <sharc/memory.hpp>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fixture {
enum class Width : std::uint8_t { short_word = 16, wide_word = 32, full_word = 48 };
inline constexpr std::array numeric_modes{sharc::ExecutionMode::strict,
                                          sharc::ExecutionMode::fast_fp32};
inline constexpr std::uint32_t code_address = 0x100;

struct ReturnCompute {
  std::uint64_t compute;
  std::array<std::uint64_t, 3> input;
  std::uint64_t result;
  std::uint64_t predicate{};
  std::uint32_t flag{1};
  std::uint64_t difference{};
};

constexpr ReturnCompute
return_shift(std::uint64_t compute, std::array<std::uint64_t, 3> input, std::uint64_t result) {
  // Type 11a tests SZ (condition 8), the old shifter zero flag at ASTAT bit 12.
  return {.compute = compute,
          .input = input,
          .result = result,
          .predicate = 0x001000000000,
          .flag = 0x1000};
}

constexpr ReturnCompute
return_product(std::uint64_t compute, std::array<std::uint64_t, 3> input, std::uint64_t result) {
  // Type 11a tests MV (condition 5), the old multiplier overflow flag at ASTAT bit 7.
  constexpr auto mv_condition = 0x000a00000000;
  return {.compute = compute,
          .input = input,
          .result = result,
          .predicate = mv_condition,
          .flag = 0x80};
}

// The floating inputs are 1.5 and 2.25. The shifts read R1 and use R2 where required.
inline constexpr std::array return_computations{
    ReturnCompute{.compute = 0x1012, .input = {0x800, 0x300, 0x400}, .result = 0x700},
    ReturnCompute{.compute = 0x81012,
                  .input = {0x4100000000, 0x3fc0000000, 0x4010000000},
                  .result = 0x4070000000},
    return_shift(0x200012, {0x800, 0x300, 0x200}, 0xc00),
    return_shift(0x204012, {0x800, 0x8000000000, 0xfffffffc00}, 0xf800000000),
    return_shift(0x208012, {0x800, 0x8000000100, 0x100}, 0x300),
    return_shift(0x220012, {0x100, 0x300, 0x200}, 0xd00),
    return_shift(0x224012, {0x100, 0x8000000000, 0xfffffffc00}, 0xf800000100),
    return_shift(0x2c0012, {0x1100, 0x200, 0x300}, 0xa00),
    return_shift(0x2c4012, {0x1200, 0xa00, 0x300}, 0x200),
    return_shift(0x2c8012, {0x1300, 0x300, 0x300}, 0xb00),
    // BTST clears SZ when bit 3 is set and leaves R0 unchanged.
    return_shift(0x2cc012, {0x1500, 0x800, 0x300}, 0x1500),
    return_shift(0x288010, {0x800, 0x0100000000, 0}, 0x700),
    return_shift(0x28c010, {0x800, 0xffffffff00, 0}, 0x2000),
    // Extract eight bits from position 4. The other cases use four bits at position 8.
    return_shift(0x240012, {0x800, 0xabcdef1200, 0x20400}, 0xf100),
    return_shift(0x248012, {0x800, 0x80000, 0x10800}, 0xfffffff800),
    return_shift(0x244012, {0x800, 0xab00, 0x10800}, 0xb0000),
    return_shift(0x24c012, {0x800, 0xab00, 0x10800}, 0xfffffb0000),
    return_shift(0x264012, {0x500500, 0xab00, 0x10800}, 0x5b0500),
    return_shift(0x26c012, {0x500500, 0xab00, 0x10800}, 0xfffffb0500),
    return_product(0x170012, {0x800, 0xfffffffe00, 0x300}, 0xfffffffa00),
    return_product(0x179012, {0x800, 0x4000000000, 0x4000000000}, 0x2000000000),
    return_product(0x130012, {0x4100000000, 0x3fc0000000, 0x4010000000}, 0x4058000000),
    // The sum goes to R0 and the difference goes to R3.
    ReturnCompute{
        .compute = 0x73012, .input = {0x800, 0x700, 0x300}, .result = 0xa00, .difference = 0x400},
    ReturnCompute{.compute = 0xf3012,
                  .input = {0x4100000000, 0x3fc0000000, 0x4010000000},
                  .result = 0x4070000000,
                  .difference = 0xbf40000000}};

void control_flow();
void computed_control_flow();
void delayed_control_flow();
void hardware_loop_control_flow();
void register_transfers();
void rotations();
void memory_access();
void dag_addressing();

// Independently authored numerical encodings. No production decoder is included.
inline void append(sharc::CodeSpan &span, std::uint64_t word, Width width = Width::full_word) {
  const auto bits = static_cast<unsigned>(width);
  if (width != Width::short_word && width != Width::wide_word && width != Width::full_word) {
    throw std::invalid_argument("fixture instruction width must be 16, 32 or 48");
  }
  for (unsigned consumed = 0; consumed < bits && consumed <= 32; consumed += 16) {
    span.parcels.push_back(static_cast<std::uint16_t>(word >> (32 - consumed)));
  }
}

constexpr std::uint64_t immediate(unsigned reg, std::uint32_t value) {
  constexpr unsigned opcode_shift = 40;
  return (std::uint64_t{0x0f} << opcode_shift) | (std::uint64_t{reg} << 32) | value;
}

constexpr std::uint64_t add(unsigned destination, unsigned x, unsigned y) {
  // Type 2a; unconditional IF TRUE; ALU opcode 0x01, Rn, Rx, Ry.
  constexpr unsigned opcode_shift = 40;
  constexpr unsigned condition_shift = 33;
  constexpr unsigned true_condition = 31;
  return (std::uint64_t{0x01} << opcode_shift) |
         (std::uint64_t{true_condition} << condition_shift) | (std::uint64_t{1} << 12) |
         (std::uint64_t{destination} << 8) | (std::uint64_t{x} << 4) | y;
}

inline sharc::CodeImage image(sharc::InstructionSet set,
                              std::initializer_list<std::uint16_t> parcels,
                              std::uint32_t address = code_address) {
  sharc::CodeVariant variant;
  variant.id = 7;
  variant.spans.push_back({address, set, parcels});
  variant.entries.push_back(address);
  return {.variants = {std::move(variant)}, .transitions = {}};
}

inline sharc::CodeImage
image(sharc::InstructionSet set, std::uint64_t word, Width width = Width::full_word) {
  auto result = image(set, {});
  append(result.variants.front().spans.front(), word, width);
  return result;
}

inline sharc::Fault refusal(const sharc::CodeImage &image, std::string_view message) {
  try {
    (void)sharc::Core::lower(image);
  } catch (const sharc::PreparationError &error) { return error.fault(); }
  throw std::runtime_error(std::string(message));
}

inline void verify_branch_fields(std::uint64_t opcode, std::span<const unsigned> reserved) {
  for (const auto bit : reserved) {
    const auto word = opcode | (std::uint64_t{1} << bit);
    const auto fault =
        refusal(image(sharc::InstructionSet::isa, word), "reserved branch bit was accepted");
    check(fault.reason == sharc::FaultReason::invalid_encoding && fault.instruction == word &&
              fault.address == code_address,
          "reserved branch lost fault reason, instruction or location");
  }
  constexpr auto delayed = 1ULL << 26;
  constexpr auto clear_interrupt = 1ULL << 24;
  constexpr auto call = 1ULL << 39;
  (void)refusal(image(sharc::InstructionSet::isa, opcode | delayed),
                "a delayed transfer without slots was accepted");
  const auto ci_call = opcode | call | clear_interrupt;
  const auto illegal_call =
      refusal(image(sharc::InstructionSet::isa, ci_call), "CALL (CI) was accepted");
  check(illegal_call.reason == sharc::FaultReason::invalid_encoding &&
            illegal_call.instruction == ci_call && illegal_call.address == code_address,
        "CALL (CI) lost fault reason, instruction or location");
  constexpr auto loop_abort = 1ULL << 38;
  const auto word = opcode | loop_abort;
  const auto fault = refusal(image(sharc::InstructionSet::isa, word), "LA outside DO was accepted");
  check(fault.reason == sharc::FaultReason::unsupported_instruction && fault.instruction == word &&
            fault.address == code_address,
        "LA outside DO lost fault reason, instruction or location");
}

inline sharc::RegionLayout
normal_region(std::uint32_t first, std::uint64_t words, std::uint32_t storage_id) {
  return {.first = first,
          .count = words,
          .storage_id = storage_id,
          .byte_stride = 4,
          .initialized = true};
}

struct Program {
  static constexpr std::uint32_t variant_id = 7, storage_id = 9;
  static constexpr unsigned word_bytes = 6, byte_bits = 8;
  sharc::CodeImage code;
  std::vector<std::byte> bytes;

  explicit Program(std::span<const std::uint64_t> words, std::uint32_t address = code_address) {
    auto &variant = code.variants.emplace_back();
    variant.id = variant_id;
    variant.entries.push_back(address);
    add_span(address, words);
  }

  void add_span(std::uint32_t address, std::span<const std::uint64_t> words) {
    auto &variant = code.variants.front();
    const auto offset = bytes.size();
    auto &span = variant.spans.emplace_back(
        address, sharc::InstructionSet::isa, std::vector<std::uint16_t>{});
    for (const auto word : words) {
      append(span, word);
      for (unsigned byte = 0; byte < word_bytes; ++byte) {
        bytes.push_back(static_cast<std::byte>(word >> (byte * byte_bits)));
      }
    }
    variant.layout.regions.push_back({.space = sharc::MemorySpace::program,
                                      .view = sharc::MemoryView::instruction,
                                      .first = address,
                                      .count = words.size(),
                                      .storage_id = storage_id,
                                      .byte_offset = offset,
                                      .byte_stride = word_bytes,
                                      .readable = true,
                                      .writable = false,
                                      .initialized = true});
  }

  sharc::Memory memory() {
    return {.regions = {{.storage_id = storage_id, .bytes = bytes, .generation = 1}}, .io = {}};
  }

  sharc::Memory memory(std::uint32_t ram_id, std::span<std::byte> ram) {
    auto result = memory();
    result.regions.push_back({.storage_id = ram_id, .bytes = ram, .generation = 1});
    return result;
  }
};

inline void
add_visa_code(Program &program, std::uint32_t address, std::span<const std::uint16_t> words) {
  auto &variant = program.code.variants.front();
  variant.spans.push_back({.address = address,
                           .instruction_set = sharc::InstructionSet::visa,
                           .parcels = {words.begin(), words.end()}});
  variant.layout.regions.push_back({.space = sharc::MemorySpace::program,
                                    .view = sharc::MemoryView::short_instruction,
                                    .first = address,
                                    .count = words.size(),
                                    .storage_id = Program::storage_id,
                                    .byte_offset = program.bytes.size(),
                                    .byte_stride = sizeof(std::uint16_t),
                                    .writable = false,
                                    .initialized = true});
  for (const auto word : words) {
    program.bytes.push_back(static_cast<std::byte>(word));
    program.bytes.push_back(static_cast<std::byte>(word >> Program::byte_bits));
  }
}

inline void fetch_addresses(sharc::Registers &state) {
  state.faddr = state.pc + 4;
  state.daddr = state.pc + 2;
}

struct Boundary {
  std::uint32_t pc;
  std::uint64_t clock;
};

inline void boundary(sharc::Registers &state, Boundary expected) {
  state.pc = expected.pc;
  fetch_addresses(state);
  state.emuclk = expected.clock;
}

inline sharc::NativeImage
compile(const sharc::CodeImage &image,
        sharc::ExecutionMode mode,
        sharc::CompileOptions::MemoryMode memory = sharc::CompileOptions::MemoryMode::exact) {
  return sharc::Core::compile(image, {.mode = mode, .memory_mode = memory, .callbacks = {}});
}

inline void install(sharc::Core &core,
                    const sharc::NativeImage &image,
                    const sharc::Registers &registers,
                    std::uint32_t variant = Program::variant_id) {
  core.set_registers(registers);
  (void)core.install(image, variant);
}

inline bool
completed(const sharc::RunResult &result, std::uint64_t instructions, std::uint64_t cycles) {
  return !result.has_fault &&
         result.progress == sharc::Progress{.instructions = instructions, .base_cycles = cycles};
}
} // namespace fixture
