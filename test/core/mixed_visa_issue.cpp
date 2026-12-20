// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <sharc/core.hpp>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

using fixture::check;
using sharc::InstructionSet;

constexpr auto classic_entry = fixture::code_address;
constexpr auto classic_marker = classic_entry + 3;
constexpr std::uint32_t visa_entry = 0x120a00;
constexpr auto visa_immediate = visa_entry + 2;
constexpr auto visa_jump = visa_entry + 4;
constexpr std::uint64_t deadline = 64;
constexpr std::uint64_t negative_raw = 0xffff800100;

struct Step {
  std::uint32_t pc;
  InstructionSet instruction_set;
  std::uint64_t clocks;
};

constexpr std::array trace{
    Step{.pc = classic_entry + 1, .instruction_set = InstructionSet::isa, .clocks = 1},
    Step{.pc = visa_entry, .instruction_set = InstructionSet::visa, .clocks = 4},
    Step{.pc = visa_entry + 1, .instruction_set = InstructionSet::visa, .clocks = 1},
    Step{.pc = visa_immediate, .instruction_set = InstructionSet::visa, .clocks = 1},
    Step{.pc = visa_jump, .instruction_set = InstructionSet::visa, .clocks = 1},
    Step{.pc = classic_marker, .instruction_set = InstructionSet::isa, .clocks = 4},
};

fixture::Program mixed_program() {
  constexpr std::uint64_t nop = 0;
  constexpr std::uint64_t enter_visa = 0x063e00000000 | visa_entry;
  constexpr std::uint16_t compact_nop = 0x0001;
  constexpr std::uint16_t signed_immediate_r1 = 0x0f81;
  constexpr std::uint16_t negative_operand = 0x8001;
  constexpr std::uint16_t direct_jump = 0x063e;
  constexpr std::array parcels{compact_nop,
                               compact_nop,
                               signed_immediate_r1,
                               negative_operand,
                               direct_jump,
                               static_cast<std::uint16_t>(classic_marker >> 16),
                               static_cast<std::uint16_t>(classic_marker)};
  fixture::Program program(std::array{nop, enter_visa, nop, nop});
  fixture::add_visa_code(program, visa_entry, parcels);
  auto &variant = program.code.variants.front();
  variant.entries = {classic_entry, classic_marker, visa_entry};
  variant.owner_boundaries = {classic_marker, visa_entry};
  return program;
}

void check_refusal(const sharc::CodeImage &code,
                   const sharc::CompileOptions &options,
                   sharc::FaultReason reason,
                   std::uint32_t pc) {
  try {
    static_cast<void>(sharc::Core::lower(code, options));
  } catch (const sharc::PreparationError &error) {
    const auto &fault = error.fault();
    check(fault.reason == reason && fault.address == pc &&
              fault.variant == fixture::Program::variant_id,
          "A bad VISA boundary lost its original instruction address or refusal reason");
    return;
  }
  throw std::runtime_error("The mixed-width VISA image accepted a malformed boundary");
}

void check_invalid_boundaries(sharc::CodeImage code, const sharc::CompileOptions &options) {
  auto &variant = code.variants.front();
  for (auto interior : {visa_immediate + 1, visa_jump + 1, visa_jump + 2}) {
    variant.owner_boundaries.push_back(interior);
    check_refusal(code, options, sharc::FaultReason::undeclared_entry, interior);
    variant.owner_boundaries.pop_back();
  }
  variant.spans.back().parcels.pop_back();
  check_refusal(code, options, sharc::FaultReason::truncated_instruction, visa_jump);
}

using ScalarStates = std::array<sharc::State, trace.size()>;

ScalarStates scalar_reference(sharc::Core &core, const sharc::NativeImage &native) {
  core.reset(classic_entry);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  ScalarStates reference{};
  std::uint64_t elapsed = 0;
  for (std::size_t index = 0; index < trace.size(); ++index) {
    const auto [pc, instruction_set, clocks] = trace[index];
    elapsed += clocks;
    check(fixture::completed(core.run(1), 1, clocks), "The scalar step changed its issue clocks");
    const auto &state = core.state();
    check(state.registers.pc == pc && state.instruction_set == instruction_set &&
              state.progress.base_cycles == elapsed,
          "The scalar sequence disagreed with an expected word or parcel boundary");
    reference[index] = state;
  }
  check(reference.back().registers.pe[0].data[0][1] == negative_raw,
        "The VISA wide immediate did not sign-extend the expected raw R1 value");
  return reference;
}

void check_state(const sharc::Core &core, const sharc::State &expected) {
  const auto &actual = core.state();
  check(actual.registers == expected.registers && actual.progress == expected.progress &&
            actual.instruction_set == expected.instruction_set,
        "The grouped and scalar owners arrived with different instruction state or timing");
}

void replay_visa(sharc::Core &core, const ScalarStates &reference) {
  check(fixture::completed(core.run(1), 1, 1),
        "The ordinary owner did not release the held compact VISA NOP");
  check_state(core, reference[2]);
  const auto grant = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(grant.before_owner_io && fixture::completed(grant, 3, 6) &&
            grant.last_instruction_start == 2,
        "The mixed 16-, 32- and 48-bit VISA group moved the final Classic JUMP clock");
  check_state(core, reference.back());
}

void check_grouped_sequence(sharc::Core &core,
                            const sharc::NativeImage &native,
                            const ScalarStates &reference) {
  core.reset(classic_entry);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  const auto grant = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(grant.before_owner_io && fixture::completed(grant, 2, 5) &&
            grant.last_instruction_start == 1,
        "The Classic prefix disagreed with the known issue clock of its VISA JUMP");
  check_state(core, reference[1]);
  const auto stopped = core.save();
  const auto held = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(held.before_owner_io && fixture::completed(held, 0, 0) && !held.last_instruction_start,
        "A stopped VISA marker retired work or repeated an earlier issue stamp");
  replay_visa(core, reference);
  core.restore(stopped);
  replay_visa(core, reference);
}

void check_mode(sharc::ExecutionMode mode, bool prepare_only) {
  auto program = mixed_program();
  const sharc::CompileOptions options{.mode = mode, .callbacks = {}, .owner_io_boundaries = true};
  const auto native = sharc::Core::compile(program.code, options);
  check_invalid_boundaries(program.code, options);
  if (prepare_only) { return; }
  sharc::Core reference_core(program.memory(), mode);
  const auto reference = scalar_reference(reference_core, native);
  sharc::Core grouped_core(program.memory(), mode);
  check_grouped_sequence(grouped_core, native, reference);
}

constexpr std::uint32_t short_compute_entry = 0x120c00;
constexpr unsigned int simd_enable = 1U << 21;
constexpr std::array<std::uint16_t, 17> short_compute_words{
    0xc012,
    0xc112,
    0xc212,
    0xc312,
    0xc412,
    0xc512,
    0xc612,
    0xc712,
    0xc812,
    0xc912,
    0xca12,
    0xcb12,
    0xcc12,
    0xcd12,
    0xce12,
    0xcf12,
    0x0001 // Compact successor.
};

struct ShortOperands {
  std::uint32_t left;
  std::uint32_t right;
  std::uint32_t result;
};

struct ShortResult {
  ShortOperands x;
  ShortOperands y;
  bool compare{};
};

constexpr std::uint32_t fp32(float value) {
  return std::bit_cast<std::uint32_t>(value);
}

// Programming Reference 2.4, page 12-12. Results use exact integer or binary fractions.
constexpr std::array short_results{
    ShortResult{.x = {.left = 7, .right = 3, .result = 10},
                .y = {.left = 0xfffffffb, .right = 0xfffffffc, .result = 0xfffffff7}},
    ShortResult{.x = {.left = 7, .right = 3, .result = 4},
                .y = {.left = 0xfffffffb, .right = 0xfffffffc, .result = 0xffffffff}},
    ShortResult{.x = {.left = 7, .right = 3, .result = 3},
                .y = {.left = 0xfffffffb, .right = 0xfffffffc, .result = 0xfffffffc}},
    ShortResult{.x = {.left = 7, .right = 3, .result = 7},
                .y = {.left = 0xfffffffb, .right = 0xfffffffc, .result = 0xfffffffb},
                .compare = true},
    ShortResult{.x = {.left = 7, .right = 3, .result = 0xfffffffc},
                .y = {.left = 0xfffffffb, .right = 0xfffffffc, .result = 3}},
    ShortResult{.x = {.left = 7, .right = 3, .result = 4},
                .y = {.left = 0xfffffffb, .right = 0xfffffffc, .result = 0xfffffffd}},
    ShortResult{.x = {.left = 7, .right = 3, .result = 2},
                .y = {.left = 0xfffffffb, .right = 0xfffffffc, .result = 0xfffffffb}},
    ShortResult{.x = {.left = 7, .right = 3, .result = 21},
                .y = {.left = 0xfffffffb, .right = 0xfffffffc, .result = 20}},
    ShortResult{.x = {.left = fp32(3.0F), .right = fp32(1.25F), .result = fp32(4.25F)},
                .y = {.left = fp32(-2.0F), .right = fp32(0.5F), .result = fp32(-1.5F)}},
    ShortResult{.x = {.left = fp32(3.0F), .right = fp32(1.25F), .result = fp32(1.75F)},
                .y = {.left = fp32(-2.0F), .right = fp32(0.5F), .result = fp32(-2.5F)}},
    ShortResult{.x = {.left = 7, .right = 3, .result = fp32(3.0F)},
                .y = {.left = 0xfffffffb, .right = 0xfffffffc, .result = fp32(-4.0F)}},
    ShortResult{.x = {.left = fp32(3.0F), .right = fp32(1.25F), .result = fp32(3.0F)},
                .y = {.left = fp32(-2.0F), .right = fp32(0.5F), .result = fp32(-2.0F)},
                .compare = true},
    ShortResult{.x = {.left = 7, .right = 3, .result = 3},
                .y = {.left = 0xfffffffb, .right = 0xfffffffc, .result = 0xfffffff8}},
    ShortResult{.x = {.left = 7, .right = 3, .result = 7},
                .y = {.left = 0xfffffffb, .right = 0xfffffffc, .result = 0xffffffff}},
    ShortResult{.x = {.left = 7, .right = 3, .result = 4},
                .y = {.left = 0xfffffffb, .right = 0xfffffffc, .result = 7}},
    ShortResult{.x = {.left = fp32(3.0F), .right = fp32(1.25F), .result = fp32(3.75F)},
                .y = {.left = fp32(-2.0F), .right = fp32(0.5F), .result = fp32(-1.0F)}}};

constexpr std::uint64_t raw(std::uint32_t value) {
  constexpr unsigned int extension_bits = 8;
  return std::uint64_t{value} << extension_bits;
}

void check_short_result(sharc::Core &core, std::uint32_t pc, const ShortResult &result, bool simd) {
  constexpr std::uint32_t history_mask = 0xff000000;
  constexpr std::uint32_t seeded_history = 0x8c000000;
  constexpr std::array comparison_history{0xc6000000U, 0x46000000U};
  core.reset(pc, InstructionSet::visa);
  auto initial = core.registers();
  initial.mode1 = simd ? simd_enable : 0;
  const std::array operands{result.x, result.y};
  for (std::size_t lane = 0; lane < operands.size(); ++lane) {
    initial.pe[lane].data[0][1] = raw(operands[lane].left);
    initial.pe[lane].data[0][2] = raw(operands[lane].right);
    initial.pe[lane].astat = seeded_history;
  }
  core.set_registers(initial);
  const auto before = core.save();
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == pc + 1 &&
            core.state().instruction_set == InstructionSet::visa,
        "Type 2c changed its one-parcel retirement boundary");
  const auto &after = core.registers();
  for (std::size_t lane = 0; lane < operands.size(); ++lane) {
    const auto &pe = after.pe[lane];
    const auto &input = operands[lane];
    const bool active = lane == 0 || simd;
    check(pe.data[0][1] == raw(active ? input.result : input.left) &&
              pe.data[0][2] == raw(input.right),
          "Type 2c changed an independently expected result or source operand");
    if (result.compare) {
      const auto history = active ? comparison_history[lane] : seeded_history;
      check((pe.astat & history_mask) == history, "Type 2c COMP lost its lane comparison history");
    }
  }
  const auto completed = core.state();
  core.restore(before);
  check(fixture::completed(core.run(1), 1, 1) && core.state() == completed,
        "Type 2c changed after restoring the issue boundary");
}

void verify_short_compute(sharc::ExecutionMode mode, bool prepare_only) {
  static_assert(short_results.size() + 1 == short_compute_words.size());
  fixture::Program program(std::array<std::uint64_t, 1>{0});
  fixture::add_visa_code(program, short_compute_entry, short_compute_words);
  auto &entries = program.code.variants.front().entries;
  for (std::uint32_t offset = 0; offset < short_results.size(); ++offset) {
    entries.push_back(short_compute_entry + offset);
  }
  const auto native = sharc::Core::compile(
      program.code,
      {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, simd_enable}});
  if (prepare_only) { return; }
  sharc::Core core(program.memory(), mode);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  for (std::uint32_t offset = 0; offset < short_results.size(); ++offset) {
    for (const bool simd : {false, true}) {
      check_short_result(core, short_compute_entry + offset, short_results[offset], simd);
    }
  }
}

} // namespace

int main(int argc, char **argv) {
  return fixture::run_test([&] {
    const bool prepare_only = argc == 2 && std::string_view(argv[1]) == "--prepare-only";
    check(prepare_only || argc == 1, "Expected --prepare-only or no arguments");
    for (const auto mode : fixture::numeric_modes) {
      check_mode(mode, prepare_only);
      verify_short_compute(mode, prepare_only);
    }
  });
}
