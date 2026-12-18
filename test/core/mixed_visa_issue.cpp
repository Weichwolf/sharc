// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <sharc/core.hpp>
#include <stdexcept>
#include <string_view>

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

} // namespace

int main(int argc, char **argv) {
  return fixture::run_test([&] {
    const bool prepare_only = argc == 2 && std::string_view(argv[1]) == "--prepare-only";
    check(prepare_only || argc == 1, "Expected --prepare-only or no arguments");
    for (const auto mode : fixture::numeric_modes) { check_mode(mode, prepare_only); }
  });
}
