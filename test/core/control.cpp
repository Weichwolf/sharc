// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"
#include "../support/word_space.hpp"
#include "../support/words.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <sharc/core.hpp>
#include <sharc/memory.hpp>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <utility>
#include <vector>

namespace {
using fixture::check;
constexpr std::uint32_t final_marker = 17;
constexpr std::uint64_t loop_cycles = 23;
constexpr std::uint64_t raw_seed = 0x81234567ef;
constexpr std::uint64_t rts_eq = 0x0a0000000000;
constexpr std::uint64_t direct_call_eq = 0x068000000000;
constexpr std::uint64_t idle = 0x008000000000;
constexpr std::uint32_t stack_empty = 1U << 22;
constexpr std::uint32_t stack_full = 1U << 21;

void declared_owner_boundary(sharc::ExecutionMode mode) {
  constexpr auto entry = fixture::code_address;
  constexpr std::uint64_t add = fixture::add(0, 0, 1);
  constexpr std::uint64_t do_four = 0x0c0004000004;
  constexpr std::array words{do_four, add, add, add, add, std::uint64_t{0}};
  constexpr auto cut = entry + 3;
  constexpr std::uint64_t deadline = 64;
  constexpr unsigned shift = 8;
  fixture::Program program(words);
  program.code.variants.front().owner_boundaries = {cut};
  const auto image = sharc::Core::compile(
      program.code, {.mode = mode, .callbacks = {}, .owner_io_boundaries = true});
  sharc::Core core(program.memory(), mode);
  auto registers = core.registers();
  registers.pc = entry;
  registers.pe[0].data[0][1] = 1U << shift;
  fixture::install(core, image, registers);
  const auto first = core.run_until_before_io(deadline);
  check(first.before_owner_io && !first.has_fault && first.progress.instructions == 3 &&
            core.registers().pc == cut && core.registers().pe[0].data[0][0] == (2U << shift),
        "A native hardware-loop grant crossed its declared owner boundary");
  const auto saved = core.save();
  check(fixture::completed(core.run(1), 1, 1), "A regular grant did not resume the owner PC");
  const auto second = core.run_until_before_io(deadline);
  check(second.before_owner_io && !second.has_fault && second.progress.instructions == 3 &&
            core.registers().pc == cut && core.registers().pe[0].data[0][0] == (6U << shift),
        "The native loop did not stop at the declared owner PC on its next turn");
  const auto repeated = core.state();
  core.restore(saved);
  check(fixture::completed(core.run(4), 4, 4) && core.registers() == repeated.registers,
        "The owner cut was not replayable through the same prepared loop");
  check(fixture::completed(core.run(10), 10, 10) && core.registers().pc == entry + 5 &&
            core.registers().pe[0].data[0][0] == (16U << shift),
        "Ordinary grants did not preserve the complete guest loop");
}

void fixed_flag_poll(sharc::ExecutionMode mode, sharc::InstructionSet set, bool paired) {
  constexpr std::uint32_t visa_entry = 0x120d00;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint64_t test_pin = 0x148500000004; // BIT TST FLAGS, FLAG1 level.
  constexpr std::uint64_t branch = 0x063a00000000;   // IF NOT TF JUMP.
  constexpr std::uint32_t flag = 1U << 2;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint32_t btf = 1U << 18;
  constexpr unsigned period = 6;
  constexpr std::uint64_t repeated = 4;
  const bool visa = set == sharc::InstructionSet::visa;
  const auto base = visa ? visa_entry : fixture::code_address;
  const auto width = visa ? 3U : 1U;
  const auto entry = base + width;
  const std::array words{nop, test_pin, branch | entry, nop};
  fixture::Program program(words);
  if (visa) {
    sharc::CodeSpan parcels;
    for (const auto word : words) { fixture::append(parcels, word); }
    fixture::add_visa_code(program, base, parcels.parcels);
    program.code.variants.front().entries = {base};
  }
  const auto image = sharc::Core::compile(
      program.code, {.mode = mode, .callbacks = {}, .owner_io_boundaries = true});
  sharc::Core core(program.memory(), mode);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  core.reset(base, set);
  auto regs = core.registers();
  if (paired) { regs.mode1 |= simd; }
  core.set_registers(regs);
  check(core.fixed_flag_poll_cycles() == 0 && fixture::completed(core.run(3), 3, 1 + period) &&
            core.registers().pc == entry,
        "The first real FLAG-test branch did not establish its repeatable head and cycle");
  check(core.fixed_flag_poll_cycles() == period && core.fixed_point_branch_cycles() == 0,
        "The stopped low input should certify the pair and only the pair");
  const auto parked = core.save();
  regs = core.registers();
  constexpr auto clocks = repeated * period;
  const auto deadline = core.state().progress.base_cycles + clocks;
  regs.emuclk += clocks;
  const auto fixed = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(fixture::completed(fixed, 2 * repeated, clocks) && !fixed.before_owner_io &&
            core.registers() == regs && core.fixed_flag_poll_cycles() == period,
        std::string("The FLAG poll lost its native continuation: ") +
            " instructions=" + std::to_string(fixed.progress.instructions) +
            " clocks=" + std::to_string(fixed.progress.base_cycles) + " EMUCLK=" +
            std::to_string(core.registers().emuclk) + "/" + std::to_string(regs.emuclk) +
            " PC=" + std::to_string(core.registers().pc) + "/" + std::to_string(regs.pc));
  core.restore(parked);
  auto changed = core.registers();
  changed.flags |= flag;
  core.set_registers(changed);
  check(core.fixed_flag_poll_cycles() == 0 && fixture::completed(core.run(2), 2, 3) &&
            core.registers().pc == entry + (2 * width) && (core.registers().pe[0].astat & btf) != 0,
        "A high input was certified or the original branch did not fall through");
  core.restore(parked);
  changed = core.registers();
  changed.flags |= flag << 1;
  core.set_registers(changed);
  check(core.fixed_flag_poll_cycles() == 0, "An output pin was certified as a parked input");
  core.restore(parked);
  changed = core.registers();
  changed.pe[0].astat |= btf;
  core.set_registers(changed);
  check(core.fixed_flag_poll_cycles() == 0, "A FLAG test that changes BTF was certified unchanged");
  core.restore(parked);
  constexpr auto timer_control = 1U << 5;
  constexpr auto timer_clocks = 100U;
  changed = core.registers();
  changed.mode2 |= timer_control;
  changed.tcount = timer_clocks;
  core.set_registers(changed);
  check(core.timer_expiry_in() == timer_clocks && core.fixed_flag_poll_cycles() == 0,
        "A running timer must retain its own FLAG poll boundary");
}

void fixed_flag_polls() {
  for (const auto mode : fixture::numeric_modes) {
    for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      for (const auto paired : {false, true}) { fixed_flag_poll(mode, set, paired); }
    }
  }
}

void visa_owner_boundary(sharc::ExecutionMode mode) {
  constexpr std::uint32_t entry = 0x120d00;
  constexpr std::uint64_t deadline = 8;
  constexpr std::uint16_t compact_nop = 0x0001;
  constexpr std::uint16_t immediate_r1 = 0x0f81;
  constexpr std::uint16_t marker = 0x0234;
  const std::array parcels{compact_nop, immediate_r1, marker, compact_nop};
  fixture::Program program(std::array{std::uint64_t{0}});
  fixture::add_visa_code(program, entry, parcels);
  auto &variant = program.code.variants.front();
  variant.entries = {entry};
  variant.owner_boundaries = {entry + 1, entry + 3};
  const sharc::CompileOptions options{.mode = mode, .callbacks = {}, .owner_io_boundaries = true};
  const auto image = sharc::Core::compile(program.code, options);
  sharc::Core core(program.memory(), mode);
  core.reset(entry, sharc::InstructionSet::visa);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  check(core.foreground_prefix() == 1, "The foreground grant crossed its next VISA owner cut");
  const auto first = core.run_until_before_io(deadline);
  check(first.before_owner_io && fixture::completed(first, 1, 1) &&
            core.registers().pc == entry + 1 && core.registers().pe[0].data[0][1] == 0,
        "The VISA grant executed the 32-bit instruction it stopped before");
  constexpr unsigned scale = 8;
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == entry + 3 &&
            core.registers().pe[0].data[0][1] == std::uint64_t{marker} << scale,
        "The ordinary continuation lost the two VISA parcels or immediate value");
  const auto second = core.run_until_before_io(deadline);
  check(second.before_owner_io && second.progress == sharc::Progress{} && !second.has_fault &&
            core.registers().pc == entry + 3,
        "The second VISA owner cut retired a compact instruction");
  fixture::throws<sharc::PreparationError>(
      [&] { static_cast<void>(sharc::Core::lower(program.code)); },
      "An image could carry owner cuts while omitting owner grant lowering");
  variant.owner_boundaries = {entry + 2};
  fixture::throws<sharc::PreparationError>(
      [&] { static_cast<void>(sharc::Core::lower(program.code, options)); },
      "A VISA data parcel was accepted as an owner instruction boundary");
}

void branch_boundaries() {
  // R0 accumulates three increments; R1 counts down; NE returns to the ADD.
  constexpr std::uint64_t decrement_r1 = 0x013e0002a110;
  const std::array words{fixture::immediate(0, 0),
                         fixture::immediate(1, 3),
                         fixture::immediate(2, 1),
                         fixture::add(0, 0, 2),
                         decrement_r1,
                         std::uint64_t{0x072000fffffe},
                         fixture::immediate(3, final_marker),
                         std::uint64_t{0}};
  fixture::Program program(words);
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  sharc::Registers registers;
  registers.pc = fixture::code_address;
  fixture::install(core, native, registers);
  const auto initial = core.save();
  const auto complete = core.run(14);
  registers.pe[0].data[0][0] = 3U << 8;
  registers.pe[0].data[0][2] = 1U << 8;
  registers.pe[0].data[0][3] = final_marker << 8;
  registers.pe[0].astat = 9;
  fixture::boundary(
      registers,
      {.pc = registers.pc + static_cast<std::uint32_t>(words.size()), .clock = loop_cycles});
  check(fixture::completed(complete, 14, loop_cycles) && core.registers() == registers,
        "native backward branch lost loop-carried state or cycles");
  core.restore(initial);
  check(core.run(5).progress == sharc::Progress{.instructions = 5, .base_cycles = 5},
        "compute prefix before conditional branch differs");
  const auto pending_hazard = core.save();
  sharc::Core split(program.memory());
  (void)split.install(native, fixture::Program::variant_id);
  split.restore(pending_hazard);
  auto replaced = split.registers();
  replaced.pe[1].data[1][15] = raw_seed;
  split.set_registers(replaced);
  const auto after_compute = split.run(1);
  check(fixture::completed(after_compute, 1, 5) &&
            split.registers().pc == fixture::code_address + 3,
        "snapshot lost the compute-to-conditional-branch stall");
  check(split.registers().pe[1].data[1][15] == raw_seed,
        "stopped-owner register replacement lost an inactive raw value");
  core.restore(initial);
  const auto crossed = core.run_until(8);
  check(fixture::completed(crossed, 6, 10) && core.registers().pc == fixture::code_address + 3,
        "taken branch did not cross a deadline atomically");
  const auto interrupted = core.save();
  const auto before = core.state();
  check(core.run_until(loop_cycles).progress ==
                sharc::Progress{.instructions = 8, .base_cycles = 13} &&
            core.registers() == registers,
        "continued branch loop differs from uninterrupted execution");
  core.restore(interrupted);
  check(core.state() == before, "branch snapshot retained later loop state");
  sharc::Core second(program.memory());
  (void)second.install(native, fixture::Program::variant_id);
  second.restore(interrupted);
  check(second.run_until(11).progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
            second.registers().pc == fixture::code_address + 4,
        "loop snapshot could not continue in another Core");
}

void missing_target() {
  constexpr std::uint32_t missing = 0x123456;
  const std::array words{std::uint64_t{0x063e00123456}};
  fixture::Program program(words);
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  sharc::Registers registers;
  registers.pc = fixture::code_address;
  fixture::install(core, native, registers);
  const auto result = core.run(2);
  check(result.has_fault && result.fault.reason == sharc::FaultReason::undeclared_entry &&
            result.fault.address == missing &&
            result.progress == sharc::Progress{.instructions = 1, .base_cycles = 4},
        "missing branch target did not preserve the completed prefix");
}

struct Handoff {
  static constexpr std::uint32_t target = 0x400;
  static constexpr std::uint32_t destination = 8;
  static constexpr std::uint32_t alternate = 9;
  static constexpr std::uint32_t storage = 10;
  static constexpr unsigned raw_shift = 8;
  static constexpr std::array destination_words{fixture::immediate(1, 7)};

  fixture::Program source;
  fixture::Program destination_code{destination_words, target};

  explicit Handoff(std::span<const std::uint64_t> source_words) : source(source_words) {
    auto code = destination_code.code.variants.front();
    code.id = destination;
    code.layout.regions.front().storage_id = storage;
    source.code.variants.push_back(code);
    code.id = alternate;
    code.spans.front().parcels.back() ^= 1;
    source.code.variants.push_back(code);
    source.code.transitions.push_back({.from_variant = fixture::Program::variant_id,
                                       .address = target,
                                       .to_variants = {destination, alternate}});
  }

  sharc::Memory memory() { return source.memory(storage, destination_code.bytes); }
};

void pending_handoff() {
  constexpr std::uint64_t jump = 0x063e00000000 | Handoff::target;
  const std::array words{fixture::immediate(0, 6), jump};
  Handoff program(words);
  const auto native = sharc::Core::compile(program.source.code);
  auto memory = program.memory();
  sharc::Core core(memory);
  sharc::Registers expected;
  expected.pc = fixture::code_address;
  fixture::install(core, native, expected);
  const auto before = core.save();
  const auto first = core.run(2);
  expected.pe[0].data[0][0] = 6U << Handoff::raw_shift;
  fixture::boundary(expected, {.pc = Handoff::target, .clock = 5});
  constexpr sharc::Progress prefix{.instructions = 2, .base_cycles = 5};
  check(first.execution == sharc::ExecutionState::code_transfer && !first.has_fault &&
            first.progress == prefix && core.registers() == expected,
        "a declared jump did not hand off at its exact budget boundary");
  const auto pending_state = core.state();
  const auto pending = core.save();
  fixture::throws<std::logic_error>([&] { core.set_registers(expected); },
                                    "pending handoff accepted a register replacement");
  fixture::throws<sharc::PreparationError>(
      [&] { (void)core.install(native, fixture::Program::variant_id); },
      "pending handoff accepted its source variant");
  auto other_code = program.source.code;
  other_code.transitions.clear();
  const auto unrelated = sharc::Core::compile(other_code);
  fixture::throws<sharc::PreparationError>(
      [&] { (void)core.install(unrelated, Handoff::destination); },
      "pending handoff accepted an unrelated image");
  fixture::throws<sharc::PreparationError>([&] { (void)core.install(native, Handoff::alternate); },
                                           "handoff accepted bytes for the other variant");
  check(core.state() == pending_state &&
            core.run(10).execution == sharc::ExecutionState::code_transfer &&
            core.state() == pending_state,
        "failed destination installation consumed the pending handoff");

  ++memory.regions.back().generation;
  core.set_memory(memory);
  (void)core.install(native, Handoff::destination);
  check(core.run(0).execution == sharc::ExecutionState::code_transfer &&
            core.state() == pending_state,
        "destination installation or a zero budget consumed the pending handoff");
  check(fixture::completed(core.run_until(6), 1, 1) &&
            core.registers().pe[0].data[0][1] == (7U << Handoff::raw_shift),
        "the installed destination did not continue at the saved target");

  sharc::Core replay(memory);
  replay.restore(pending);
  check(replay.run(1).execution == sharc::ExecutionState::code_transfer &&
            replay.state() == pending_state,
        "an unbound Core lost the pending destination during restore");
  (void)replay.install(native, Handoff::destination);
  check(fixture::completed(replay.run(1), 1, 1) && replay.state() == core.state(),
        "pending handoff replay in a second Core changed the final state");
  core.restore(before);
  (void)core.install(native, fixture::Program::variant_id);
  check(core.run(10).progress == prefix && core.state() == pending_state,
        "restoring the source snapshot left stale handoff state");

  (void)core.install(native, Handoff::destination);
  (void)core.run(1);
  ++memory.regions.back().generation;
  core.set_memory(memory);
  const auto stale = core.run(1);
  check(stale.has_fault && stale.fault.reason == sharc::FaultReason::unprepared &&
            stale.progress == sharc::Progress{},
        "same-address storage with a new generation retained its native binding");
}

void indirect_and_delayed_handoffs() {
  constexpr std::uint64_t indirect_jump_i8_m8 = 0x083e00000000;
  constexpr std::uint64_t delayed_jump = 0x063e04000000 | Handoff::target;
  const std::array words{delayed_jump, fixture::immediate(2, 3), fixture::immediate(3, 4)};
  for (const bool delayed : {false, true}) {
    const std::array computed{indirect_jump_i8_m8};
    Handoff program(delayed ? std::span<const std::uint64_t>(words)
                            : std::span<const std::uint64_t>(computed));
    const auto native = sharc::Core::compile(program.source.code);
    sharc::Core core(program.memory());
    sharc::Registers expected;
    expected.pc = fixture::code_address;
    expected.dag[0][8].index = Handoff::target;
    fixture::install(core, native, expected);
    const auto result = core.run(10);
    if (delayed) {
      expected.pe[0].data[0][2] = 3U << Handoff::raw_shift;
      expected.pe[0].data[0][3] = 4U << Handoff::raw_shift;
    }
    fixture::boundary(expected, {.pc = Handoff::target, .clock = 4});
    check(result.execution == sharc::ExecutionState::code_transfer && !result.has_fault &&
              result.progress.instructions == (delayed ? words.size() : computed.size()) &&
              result.progress.base_cycles == 4 && core.registers() == expected,
          "dynamic or delayed jump lost native handoff state");
  }
}

void observed_alu_status() {
  constexpr std::uint64_t add_with_carry = 0x013e00005211;
  constexpr std::uint64_t compare = 0x013e0000a021;
  constexpr std::uint64_t raw_max = 0xffffffff00ULL;
  constexpr std::uint32_t old_history = 0x20000000;
  constexpr std::uint32_t new_history = 0x90000000;
  constexpr std::uint32_t inactive_astat = 0x95012345;
  constexpr std::uint32_t carry_and_zero = 9;
  const std::array words{fixture::add(0, 0, 1), add_with_carry, compare, fixture::add(3, 1, 1)};
  fixture::Program program(words);
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  (void)core.install(native, fixture::Program::variant_id);

  sharc::Registers initial;
  initial.pc = fixture::code_address;
  initial.pe[0].data[0][0] = raw_max;
  initial.pe[0].data[0][1] = 0x100;
  initial.pe[0].astat = old_history;
  initial.pe[1].astat = inactive_astat;
  core.set_registers(initial);
  const auto before = core.save();

  auto expected = initial;
  fixture::boundary(
      expected,
      {.pc = expected.pc + static_cast<std::uint32_t>(words.size()), .clock = words.size()});
  expected.pe[0].data[0][0] = 0;
  expected.pe[0].data[0][2] = 3U << 8;
  expected.pe[0].data[0][3] = 0x200;
  expected.pe[0].astat = new_history;
  const auto complete = core.run(words.size());
  check(!complete.has_fault && core.registers() == expected,
        "admitted ALU sequence lost carry input or comparison history");

  core.restore(before);
  const auto prefix = core.run_until(1);
  check(fixture::completed(prefix, 1, 1) &&
            core.registers().pe[0].astat == (old_history | carry_and_zero),
        "exact prefix did not publish the resolved ALU flags");
  const auto suffix = core.run(words.size() - 1);
  check(!suffix.has_fault && core.registers() == expected,
        "resumed ALU sequence changed carry input or comparison history");
}

void call_snapshot() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint64_t call = 0x06be00000000;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint64_t rts = 0x0a3e00000000;
  constexpr std::uint32_t call_tag = 1U << 24;
  const std::array words{call | (base + 5),
                         fixture::immediate(2, 9),
                         jump | (base + 7),
                         std::uint64_t{0},
                         std::uint64_t{0},
                         rts,
                         std::uint64_t{0},
                         std::uint64_t{0}};
  fixture::Program program(words);
  program.code.variants[0].entries.push_back(base + 6);
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  sharc::Registers initial;
  initial.pc = base;
  initial.pe[0].stky = stack_empty;
  fixture::install(core, native, initial);
  check(!core.run(1).has_fault, "initial CALL faulted");
  const auto saved = core.save();
  check(!core.run(4).has_fault, "static return did not continue through its caller");
  auto expected = initial;
  expected.pe[0].data[0][2] = 9U << 8;
  expected.pc_stack[0] = (base + 1) | call_tag;
  expected.pc = base + 8;
  fixture::fetch_addresses(expected);
  constexpr unsigned complete_cycles = 14;
  expected.emuclk = complete_cycles;
  check(core.registers() == expected, "static return changed stack cells or complete state");
  sharc::Core second(program.memory());
  (void)second.install(native, fixture::Program::variant_id);
  second.restore(saved);
  check(!second.run(4).has_fault && second.registers() == expected,
        "snapshot inside a callee depends on its original Core");
  second.restore(saved);
  auto redirected = second.registers();
  redirected.pc_stack[0] = (base + 6) | call_tag;
  second.set_registers(redirected);
  const auto result = second.run(2);
  redirected.pc_stack_pointer = 0;
  redirected.pe[0].stky = stack_empty;
  fixture::boundary(redirected, {.pc = base + 7, .clock = 9});
  check(fixture::completed(result, 2, 5) && second.registers() == redirected,
        "guarded return ignored an altered architectural return address");
  const auto redirected_snapshot = second.save();
  check(!second.run(1).has_fault && second.registers().pc == base + 8,
        "native transfer lost the destination unit continuation");
  sharc::Core resumed(program.memory());
  (void)resumed.install(native, fixture::Program::variant_id);
  resumed.restore(redirected_snapshot);
  check(!resumed.run(1).has_fault && resumed.registers() == second.registers(),
        "snapshot after a native unit transfer retained the source root");
  second.restore(saved);
  redirected = second.registers();
  redirected.pc_stack[0] = (base + 4) | call_tag;
  second.set_registers(redirected);
  check(!second.run(1).has_fault && second.registers().pc == base + 4 &&
            second.registers().pc_stack_pointer == 0,
        "return bound did not finish the architectural pop before stopping");
  const auto fault = second.run(1);
  check(fault.has_fault && fault.progress == sharc::Progress{} &&
            fault.fault.reason == sharc::FaultReason::undeclared_entry &&
            fault.fault.address == base + 4,
        "undeclared altered return acquired an implicit execution entry");
}

void refused_stack_prefix() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint64_t call = 0x06be00000000;
  const std::array words{fixture::immediate(0, 2), call | base};
  fixture::Program program(words);
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  sharc::Registers expected;
  expected.pc = base;
  expected.pc_stack_pointer = sharc::Registers::pc_stack_capacity;
  expected.pe[0].stky = stack_full;
  fixture::install(core, native, expected);
  const auto result = core.run(2);
  expected.pe[0].data[0][0] = 2U << 8;
  fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
  check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
            result.fault.address == base + 1 &&
            result.progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
            core.registers() == expected,
        "unimplemented stack overflow lost its completed straight-line prefix");
}

void call_stack_status() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint64_t call = 0x06be00000000;
  constexpr std::uint32_t call_tag = 1U << 24;
  constexpr std::uint32_t initial_sticky_x = 0xa5000240;
  constexpr std::uint32_t initial_sticky_y = 0x12345678;

  struct Expected {
    unsigned depth;
    std::uint32_t sticky, interrupt;
  };

  constexpr std::array cases{Expected{.depth = 28, .sticky = 0xa5000240, .interrupt = 0x108},
                             Expected{.depth = 29, .sticky = 0xa5200240, .interrupt = 0x100}};
  const std::array words{call | (base + 1), std::uint64_t{0}};
  fixture::Program program(words);
  const auto native = sharc::Core::compile(program.code);
  for (const auto &row : cases) {
    sharc::Core core(program.memory());
    sharc::Registers expected;
    expected.pc = base;
    expected.pc_stack_pointer = static_cast<std::uint8_t>(row.depth);
    expected.irptl = 0x100;
    expected.pe[0].stky = initial_sticky_x;
    expected.pe[1].stky = initial_sticky_y;
    fixture::install(core, native, expected);
    const auto result = core.run(1);
    expected.pc_stack[row.depth] = (base + 1) | call_tag;
    ++expected.pc_stack_pointer;
    expected.irptl = row.interrupt;
    expected.pe[0].stky = row.sticky;
    fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 4});
    check(fixture::completed(result, 1, 4) && core.registers() == expected,
          "CALL full/empty status, almost-full interrupt or unrelated bits differ");
  }
}

void unsupported_stack_operands() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t loop_tag = 1U << 25;
  for (const bool returning : {true, false}) {
    const std::array words{returning ? rts_eq : direct_call_eq | (base + 1), std::uint64_t{0}};
    fixture::Program program(words);
    const auto native = sharc::Core::compile(program.code);
    constexpr std::array return_depths{0U, 1U, 31U};
    constexpr std::array call_depths{unsigned{sharc::Registers::pc_stack_capacity}};
    const auto depths = returning ? std::span<const unsigned>(return_depths)
                                  : std::span<const unsigned>(call_depths);
    for (const auto depth : depths) {
      sharc::Core core(program.memory());
      sharc::Registers expected;
      expected.pc = base;
      expected.pc_stack_pointer = static_cast<std::uint8_t>(depth);
      expected.pc_stack[0] = returning ? loop_tag | (base + 1) : 0;
      expected.pe[0].stky = returning ? stack_empty : stack_full;
      fixture::install(core, native, expected);
      const auto skipped = core.run(1);
      fixture::boundary(expected, {.pc = base + 1, .clock = 1});
      check(fixture::completed(skipped, 1, 1) && core.registers() == expected,
            "false CALL or RTS predicate inspected an unsupported stack state");
      if (!returning) { continue; }
      expected.pc = base;
      expected.pe[0].astat = 1;
      core.set_registers(expected);
      const auto saved = core.registers();
      const auto refused = core.run(1);
      check(refused.has_fault && refused.fault.reason == sharc::FaultReason::unsupported_feature &&
                refused.fault.address == base && refused.progress == sharc::Progress{} &&
                core.registers() == saved,
            "unimplemented empty/overflowed/loop-tagged RTS changed architectural state");
    }
  }
}

void stack_interlock() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t call_tag = 1U << 24;
  for (const bool returning : {false, true}) {
    const auto operation = returning ? rts_eq : direct_call_eq | (base + 3);
    const std::array words{fixture::add(0, 0, 0), operation, std::uint64_t{0}, std::uint64_t{0}};
    fixture::Program program(words);
    program.code.variants[0].entries.push_back(base + 3);
    const auto native = sharc::Core::compile(program.code);
    sharc::Core core(program.memory());
    sharc::Registers expected;
    expected.pc = base;
    expected.pc_stack_pointer = returning ? 1 : 0;
    expected.pe[0].stky = returning ? 0 : stack_empty;
    if (returning) { expected.pc_stack[0] = (base + 3) | call_tag; }
    fixture::install(core, native, expected);
    const auto saved = core.save();
    const auto result = core.run(2);
    expected.pe[0].astat = 1;
    expected.pe[0].stky = returning ? stack_empty : 0;
    expected.pc_stack_pointer = returning ? 0 : 1;
    if (!returning) { expected.pc_stack[0] = (base + 2) | call_tag; }
    fixture::boundary(expected, {.pc = base + 3, .clock = 6});
    check(fixture::completed(result, 2, 6) && core.registers() == expected,
          "CALL/RTS used stale flags or omitted its compute interlock");
    core.restore(saved);
    check(!core.run(1).has_fault, "compute prefix before CALL/RTS failed");
    const auto continued = core.run_until(2);
    check(fixture::completed(continued, 1, 5) && core.registers() == expected,
          "CALL/RTS interlock did not survive an exact owner bound");
  }
}

void stalled_stack_refusal() {
  constexpr auto base = fixture::code_address;
  constexpr unsigned b0_code = 0x40;
  constexpr std::uint32_t ram_address = 0x90000;
  constexpr std::uint32_t ram_id = 11;
  constexpr std::uint32_t value = 0x12345678;
  constexpr std::uint64_t load_r1_i0 = 0xa00100000000;
  constexpr std::uint64_t call = 0x06be00000000;
  std::array<std::byte, 4> ram{};
  for (unsigned byte = 0; byte < ram.size(); ++byte) {
    ram[byte] = static_cast<std::byte>(value >> (byte * 8));
  }
  const std::array words{
      fixture::immediate(b0_code, ram_address), load_r1_i0, call | (base + 3), std::uint64_t{0}};
  fixture::Program program(words);
  auto region = fixture::normal_region(ram_address, 1, ram_id);
  region.writable = false;
  program.code.variants[0].layout.regions.push_back(region);
  auto memory = program.memory(ram_id, ram);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    for (const bool split : {false, true}) {
      sharc::Core core(memory, mode);
      sharc::Core resumed(memory, mode);
      sharc::Registers expected;
      expected.pc = base;
      expected.pc_stack_pointer = sharc::Registers::pc_stack_capacity;
      expected.pe[0].stky = stack_full;
      expected.dag[0][0] = {.index = ram_address + 1, .modifier = 0, .length = 0, .base = 1};
      fixture::install(core, native, expected);
      (void)resumed.install(native, fixture::Program::variant_id);
      if (split) { check(!core.run(1).has_fault, "DAG-load refusal prefix failed"); }
      resumed.restore(core.save());
      const auto result = resumed.run(4);
      expected.dag[0][0].base = ram_address;
      expected.dag[0][0].index = ram_address;
      expected.pe[0].data[0][1] = std::uint64_t{value} << 8;
      fixture::boundary(expected, {.pc = expected.pc + 2, .clock = 4});
      check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
                result.fault.address == base + 2 && resumed.registers() == expected &&
                result.progress == sharc::Progress{.instructions = split ? 1U : 2U,
                                                   .base_cycles = split ? 3U : 4U},
            "stack refusal dropped retired DAG stalls or committed part of the failing CALL");
    }
  }
}

void unretired_branch_stalls() {
  constexpr unsigned i8_code = 0x18;
  constexpr std::uint64_t call_eq = 0x088000000000;

  struct Refused {
    std::uint64_t prefix{}, branch{};
    bool returning{}, load{};
  };

  const std::array cases{
      Refused{.prefix = fixture::add(0, 0, 0), .branch = call_eq},
      Refused{.prefix = fixture::add(0, 0, 0), .branch = rts_eq, .returning = true},
      Refused{.prefix = fixture::immediate(i8_code, fixture::code_address + 2),
              .branch = call_eq,
              .load = true}};
  for (const auto &row : cases) {
    const std::array words{row.prefix, row.branch, std::uint64_t{0}};
    fixture::Program program(words);
    for (const auto mode : fixture::numeric_modes) {
      const auto native = fixture::compile(program.code, mode);
      sharc::Core core(program.memory(), mode);
      sharc::Registers expected;
      expected.pc = fixture::code_address;
      expected.pe[0].astat = unsigned{row.load};
      expected.pe[0].stky = row.returning ? stack_empty : stack_full;
      expected.pc_stack_pointer = row.returning ? 0 : sharc::Registers::pc_stack_capacity;
      fixture::install(core, native, expected);
      const auto saved = core.save();
      expected.pe[0].astat = 1;
      if (row.load) { expected.dag[0][8].index = fixture::code_address + 2; }
      fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
      const auto result = core.run(3);
      check(result.has_fault && core.registers() == expected &&
                result.progress == sharc::Progress{.instructions = 1, .base_cycles = 1},
            "refused CALL/RTS charged an unretired instruction's pending stalls");
      core.restore(saved);
      check(!core.run(1).has_fault, "refused branch prefix failed");
      const auto tail = core.run(1);
      check(tail.has_fault && tail.progress == sharc::Progress{} && core.registers() == expected,
            "refused CALL/RTS changed its exact owner-bound prefix");
    }
  }
}

void reset_during_delay_slots() {
  constexpr auto base = fixture::code_address;
  constexpr unsigned length = 9;
  constexpr auto first_slot = base + 2;
  constexpr auto target = base + 6;
  constexpr std::uint64_t counted_twice = 0x0c0002000000;
  constexpr std::uint64_t delayed_jump = 0x063e04000000;
  std::array<std::uint64_t, length + 2> words{};
  words[0] = counted_twice | length;
  words[1] = delayed_jump | target;
  words[2] = fixture::immediate(0, 7);
  words[3] = fixture::immediate(1, 9);
  fixture::Program program(words);
  program.code.variants[0].entries.push_back(first_slot);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    core.reset(base);
    check(fixture::completed(core.run_until(2), 2, 2) && core.registers().pc == first_slot &&
              core.registers().loop_address_depth == 1,
          "reset fixture did not reach a delayed jump in a live loop");
    const auto pending = core.save();
    core.request_yield();
    core.reset(first_slot);
    check(core.state().progress == sharc::Progress{.instructions = 2, .base_cycles = 2} &&
              core.registers().emuclk == 2 && core.registers().pc_stack_pointer == 0 &&
              core.registers().loop_counter_depth == 0 && core.registers().loop_address_depth == 0,
          "reset changed elapsed time or retained the loop frame");
    check(fixture::completed(core.run_until(4), 2, 2) && core.registers().pc == base + 4 &&
              core.registers().pe[0].data[0][0] == 7U << 8 &&
              core.registers().pe[0].data[0][1] == 9U << 8,
          "reset retained the pending jump or revoked the prepared restart entry");
    core.restore(pending);
    check(fixture::completed(core.run_until(5), 2, 3) && core.registers().pc == target &&
              core.registers().loop_address_depth == 1 &&
              core.registers().loop_counter_stack[0] == 1,
          "snapshot lost the pre-reset loop and delayed target");

    // A saved continuation can reach this address, but it is not a restart entry.
    core.reset(target);
    const auto undeclared = core.run(1);
    check(undeclared.has_fault && undeclared.fault.reason == sharc::FaultReason::undeclared_entry &&
              undeclared.fault.address == target && undeclared.progress == sharc::Progress{},
          "reset entered code through the discarded continuation");
  }
}

void idle_boundaries() {
  constexpr auto base = fixture::code_address;
  constexpr auto after_idle = base + 2;
  constexpr std::uint64_t later_deadline = 100;
  const std::array words{fixture::immediate(0, 7), idle, fixture::immediate(1, 9)};
  fixture::Program program(words);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    core.reset(base);
    const auto initial = core.save();
    const auto check_idle = [&](const sharc::RunResult &result, std::uint64_t retired) {
      check(fixture::completed(result, retired, retired) &&
                result.execution == sharc::ExecutionState::sleeping &&
                core.state().progress == sharc::Progress{.instructions = 2, .base_cycles = 2} &&
                core.registers().pc == after_idle && core.registers().daddr == after_idle &&
                core.registers().faddr == after_idle + 2 && core.registers().emuclk == 2 &&
                core.registers().pe[0].data[0][0] == 7U << 8 &&
                core.registers().pe[0].data[0][1] == 0,
            "IDLE did not stop exactly at its retirement boundary");
    };
    check_idle(core.run(10), 2);
    const auto sleeping = core.save();
    const auto state = core.state();
    check_idle(core.run_until(later_deadline), 0);
    check(core.state() == state, "a later bound advanced an idled core");
    try {
      core.resume_from_stop();
      check(false, "IDLE resumed without an interrupt");
    } catch (const sharc::PreparationError &) {
      check(core.state() == state, "invalid IDLE wake changed core state");
    }
    core.restore(initial);
    check(fixture::completed(core.run_until(1), 1, 1), "IDLE bounded prefix failed");
    check_idle(core.run_until(2), 1);
    core.reset(base);
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == base + 1,
          "reset did not leave IDLE");
    core.restore(sleeping);
    check_idle(core.run(10), 0);
    check(core.state() == state, "snapshot failed to restore the frozen IDLE boundary");
  }
}

void idle_in_taken_delay_slots() {
  constexpr auto base = fixture::code_address;
  constexpr auto target = base + 4;
  constexpr std::uint64_t delayed_jump = 0x063e04000000;
  for (const unsigned slot : {1U, 2U}) {
    std::array words{delayed_jump | target,
                     std::uint64_t{0},
                     std::uint64_t{0},
                     std::uint64_t{0},
                     fixture::immediate(1, 9)};
    words[slot] = idle;
    fixture::Program program(words);
    const auto native = sharc::Core::compile(program.code);
    sharc::Core core(program.memory());
    (void)core.install(native, fixture::Program::variant_id);
    core.reset(base);
    const auto result = core.run(10);
    check(fixture::completed(result, slot + 1, slot + 1) &&
              result.execution == sharc::ExecutionState::sleeping &&
              core.registers().pc == base + slot && core.registers().pe[0].data[0][1] == 0,
          "IDLE in a taken delay slot allowed the redirect to complete");
    const auto sleeping = core.state();
    check(fixture::completed(core.run(1), 0, 0) && core.state() == sleeping,
          "taken delayed branch progressed while the core slept");
  }
}

void flag_driver_latency() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t flag0_level = 1U;
  constexpr std::uint32_t flag0_output = 1U << 1;
  constexpr std::uint32_t flag15_level = 1U << 30;
  constexpr std::uint32_t flag15_output = 1U << 31;
  constexpr auto directions = flag0_output | flag15_output;
  constexpr std::uint32_t btf = 1U << 18;
  constexpr std::uint64_t set = 0x140500000000;
  constexpr std::uint64_t clear = 0x142500000000;
  constexpr std::uint64_t toggle = 0x144500000000;
  constexpr std::uint64_t test = 0x148500000000;
  const std::array words{std::uint64_t{0},
                         std::uint64_t{0},
                         set | directions,
                         set | flag0_level,
                         clear | flag15_level,
                         toggle | flag15_output,
                         test | flag15_level,
                         std::uint64_t{0},
                         set | flag15_level};
  fixture::Program program(words);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    core.reset(base);
    auto registers = core.registers();
    registers.flags = flag15_level;
    registers.flag_latches = flag15_level;
    core.set_registers(registers);
    check(core.flag_outputs() == 0 && fixture::completed(core.run(3), 3, 3) &&
              core.flag_outputs() == 0 && core.registers().flags == (directions | flag15_level),
          "batched prefix applied a FLAGS direction write too early");
    const auto pending_direction = core.save();
    check(fixture::completed(core.run_until(4), 1, 1) &&
              core.flag_outputs() == (directions | flag15_level),
          "adjacent FLAGS writes lost their driver order");
    check(fixture::completed(core.run(1), 1, 1) &&
              core.flag_outputs() == (directions | flag15_level | flag0_level),
          "consecutive level writes lost the first latch update");
    check(fixture::completed(core.run(1), 1, 1) &&
              core.flag_outputs() == (directions | flag0_level),
          "direction toggle took effect before the latch clear");
    check(fixture::completed(core.run(1), 1, 1) &&
              core.flag_outputs() == (flag0_output | flag0_level) &&
              (core.registers().pe[0].astat & btf) != 0 &&
              core.registers().flags == (flag0_output | flag15_level),
          "FLAGS test used the output latch instead of the input sample");
    const auto settled = core.state();
    core.restore(pending_direction);
    registers = core.registers();
    registers.flags &= ~flag15_level;
    core.set_registers(registers);
    check(core.flag_outputs() == 0, "input sample update prematurely published pending drivers");
    core.restore(pending_direction);
    check(fixture::completed(core.run(4), 4, 4) && core.state() == settled &&
              core.flag_outputs() == (flag0_output | flag0_level),
          "FLAGS snapshot replay changed the retired or effective state");
    const auto refusal = core.run(2);
    check(refusal.has_fault && refusal.fault.reason == sharc::FaultReason::unsupported_feature &&
              refusal.fault.address == base + 8 && refusal.fault.instruction == words.back() &&
              refusal.progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
              core.registers().flag_latches == flag0_level &&
              core.flag_outputs() == (flag0_output | flag0_level),
          "level write to an input failed to preserve the completed prefix");
  }

  const auto simultaneous =
      fixture::refusal(fixture::image(sharc::InstructionSet::isa, set | flag0_level | flag0_output),
                       "simultaneous FLAGS direction and level write was admitted");
  check(simultaneous.reason == sharc::FaultReason::invalid_encoding,
        "simultaneous FLAGS direction and level write lost its encoding refusal");
}

void delayed_call_in_four_word_do() {
  constexpr auto base = fixture::code_address;
  constexpr auto caller = base + 1;
  constexpr auto endpoint = base + 4;
  constexpr auto subroutine = base + 8;
  constexpr std::uint64_t count_in_r9 = 0x0d0900000004;
  constexpr std::uint64_t call_db = 0x06be04000000;
  constexpr std::uint64_t rts = 0x0a3e00000000;
  constexpr std::uint32_t ordinary_call = 1U << 24;
  constexpr std::uint32_t termination_tag = 1U << 25;
  constexpr std::uint64_t raw_one = 1U << 8;
  const std::array words{count_in_r9,
                         call_db | subroutine,
                         fixture::add(5, 5, 1),
                         fixture::add(6, 6, 1),
                         fixture::add(0, 0, 1),
                         idle,
                         std::uint64_t{0},
                         std::uint64_t{0},
                         fixture::add(3, 3, 1),
                         rts};
  fixture::Program program(words);
  const auto native = sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = 0});
  for (const unsigned count : {1U, 2U}) {
    sharc::Core core(program.memory());
    sharc::Registers initial;
    initial.pc = base;
    initial.pe[0].data[0][1] = raw_one;
    initial.pe[0].data[0][9] = count * raw_one;
    fixture::install(core, native, initial);
    const auto start = core.save();
    check(fixture::completed(core.run(2), 2, 3) && core.registers().pc == caller + 1 &&
              core.registers().pc_stack_pointer == count &&
              core.registers().pc_stack[count - 1] == (ordinary_call | endpoint),
          "delayed CALL failed to retain its return address and initial fetch count");
    const auto first_slot = core.save();
    check(fixture::completed(core.run(4), 4, 8) && core.registers().pc == endpoint,
          "plain RTS failed to resume the fourth DO word after both delay slots");
    const auto resumed = core.state();
    core.restore(first_slot);
    check(fixture::completed(core.run_until(11), 4, 8) && core.state() == resumed,
          "delay-slot snapshot changed the buffered DO suffix");
    check(fixture::completed(core.run(1), 1, 1) &&
              core.registers().pc == (count == 1 ? endpoint + 1 : caller),
          "resumed endpoint consumed the wrong number of iterations");
    if (count == 2) {
      check(fixture::completed(core.run(1), 1, 1) &&
                core.registers().pc_stack[0] == (ordinary_call | termination_tag | endpoint),
            "delayed CALL lost the steady-turn termination tag");
      check(fixture::completed(core.run(5), 5, 9), "final steady CALL or return failed");
    }
    const auto end = core.state();
    const auto &data = end.registers.pe[0].data[0];
    check(end.registers.pc == endpoint + 1 && end.registers.pc_stack_pointer == 0 &&
              end.registers.loop_address_depth == 0 && data[0] == count * raw_one &&
              data[3] == data[0] && data[5] == data[0] && data[6] == data[0],
          "DO lost a callee, delay slot or final body effect");
    core.restore(start);
    check(!core.run(end.progress.instructions).has_fault && core.state() == end,
          "batched delayed CALL differs from bounded steps and replay");
  }
}

void deferred_arithmetic_do_setup() {
  constexpr auto base = fixture::code_address;
  constexpr auto endpoint = base - 8;
  constexpr auto rewritten_start = endpoint - 1;
  constexpr std::uint64_t do_eq = 0x0e0000000000;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr unsigned pcstk = 0x64;
  constexpr auto offset = (endpoint - base) & 0xffffffU;
  constexpr std::uint32_t call_tag = 1U << 24;
  constexpr std::uint32_t payload = 0x95;
  constexpr std::uint64_t raw_payload = std::uint64_t{payload} << 8;
  const auto code = [&](std::uint32_t start) {
    return std::array{do_eq | offset,
                      fixture::immediate(pcstk, start),
                      fixture::immediate(3, payload),
                      jump | rewritten_start};
  };
  const auto words = code(rewritten_start);
  fixture::Program program(words);
  sharc::Core core(program.memory());
  const auto image = sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = 0});
  core.reset(base);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  check(fixture::completed(core.run(1), 1, 1), "backward DO setup failed");
  const auto initial = core.registers();
  check(initial.pc_stack_pointer == 1 && initial.pc_stack[0] == base + 1 &&
            initial.loop_address_depth == 1 && initial.loop_address_stack[0] == endpoint,
        "deferred DO did not retain its sequential start, endpoint and arithmetic type");
  const auto setup = core.save();
  check(fixture::completed(core.run(2), 2, 2), "deferred setup tail refused a register write");
  const auto rewritten = core.state();
  check(rewritten.registers.pc_stack[0] == rewritten_start &&
            rewritten.registers.loop_address_stack[0] == endpoint &&
            rewritten.registers.pe[0].data[0][3] == raw_payload,
        "PCSTK update reclassified the deferred arithmetic frame");
  const auto refused = core.run(1);
  check(refused.has_fault && refused.progress.instructions == 0 &&
            refused.fault.address == base + 3 && core.registers() == rewritten.registers,
        "unqualified transfer consumed a deferred DO instruction or frame");
  core.restore(setup);
  check(fixture::completed(core.run(2), 2, 2) && core.state() == rewritten,
        "snapshot lost the deferred setup or PCSTK rewrite");

  const auto tagged_words = code(rewritten_start | call_tag);
  fixture::Program tagged(tagged_words);
  sharc::Core guarded(tagged.memory());
  const auto tagged_image =
      sharc::Core::compile(tagged.code, {.callbacks = {}, .mode1_context = 0});
  guarded.reset(base);
  static_cast<void>(guarded.install(tagged_image, fixture::Program::variant_id));
  const auto tagged_result = guarded.run(2);
  check(tagged_result.has_fault && tagged_result.progress.instructions == 1 &&
            tagged_result.fault.address == base + 1 && guarded.registers().pc_stack[0] == base + 1,
        "tagged PCSTK immediate changed a deferred DO frame");
}

constexpr std::uint32_t deferred_ram_id = 55;

void resume_deferred_loop(sharc::Core &core, fixture::Program &program, std::uint32_t target) {
  constexpr auto mode = sharc::CompileOptions{.callbacks = {}, .mode1_context = 0};
  constexpr std::uint32_t new_value = 29;
  constexpr unsigned raw_shift = 8;
  auto body = program.code;
  auto &variant = body.variants.front();
  variant.entries = {target};
  variant.interrupt_vectors.clear();
  variant.spans = {variant.spans.back()};
  variant.layout.regions = {variant.layout.regions.back()};
  auto data = fixture::normal_region(0, 1, deferred_ram_id);
  variant.layout.regions.push_back(data);
  data.space = sharc::MemorySpace::program;
  data.byte_offset = sizeof(std::uint32_t);
  variant.layout.regions.push_back(data);
  variant.deferred_loop = {.start = target, .condition = 1, .program_store_before_fetch = true};
  const auto incompatible = sharc::Core::compile(body, mode);
  const auto before = core.state();
  fixture::throws<sharc::PreparationError>([&] { (void)core.install(incompatible, variant.id); },
                                           "wrong LADDR condition accepted");
  check(core.state() == before, "rejected resumed-loop image changed the core");

  variant.deferred_loop->condition = 0;
  const auto first = sharc::Core::compile(body, mode);
  (void)core.install(first, variant.id);
  check(core.state() == before, "binding the restored loop changed architectural state");
  const auto prefix = core.run(2);
  check(!prefix.has_fault && prefix.progress.instructions == 2 && core.registers().pc == target &&
            core.registers().loop_address_depth == 0 && (core.registers().pe[0].astat & 1) != 0,
        "the late fetch failed to sample the arithmetic result of the parallel store");

  const auto replacement = fixture::immediate(1, new_value);
  auto &span = variant.spans.front();
  span.parcels.resize(fixture::Program::word_bytes / sizeof(std::uint16_t));
  fixture::append(span, replacement);
  const auto offset = program.bytes.size() - fixture::Program::word_bytes;
  for (unsigned byte = 0; byte < fixture::Program::word_bytes; ++byte) {
    program.bytes[offset + byte] = static_cast<std::byte>(replacement >> (byte * raw_shift));
  }
  const auto modified = sharc::Core::compile(body, mode);
  const auto pending = core.state();
  (void)core.install(modified, variant.id);
  check(core.state() == pending, "replacing the loop body changed architectural state");
  const auto completed = core.run(2);
  check(!completed.has_fault && completed.progress.instructions == 2 &&
            core.registers().pc == target + 2 && core.registers().loop_address_depth == 0 &&
            core.registers().pc_stack_pointer == 0 &&
            core.registers().pe[0].data[0][1] == (new_value << raw_shift),
        "rewritten word or arithmetic loop drain did not retire");
}

void deferred_delay_wake() {
  constexpr auto base = fixture::code_address;
  constexpr auto end = base - 8;
  constexpr auto target = end - 1;
  constexpr auto displacement = (end - base) & 0xffffffU;
  constexpr std::uint64_t do_eq = 0x0e0000000000;
  constexpr std::uint64_t jump_db = 0x063e04000000;
  constexpr std::uint64_t rti = 0x0b3e00000000;
  constexpr unsigned pcstk = 0x64;
  constexpr unsigned imask = 0x7b;
  constexpr std::uint8_t p1i = 12;
  constexpr std::uint32_t enable = 1U << p1i;
  constexpr std::uint32_t mask_reset = 3;
  constexpr std::uint32_t interrupt_pc_tag = 1U << 25;
  constexpr sharc::InterruptRequest completion{.source = p1i, .vector = base + 0x20};
  constexpr auto parallel_store = 0x302000000000ULL;
  constexpr auto compute_mask = 0x7fffff;
  constexpr std::uint64_t end_word = parallel_store | (fixture::add(1, 0, 0) & compute_mask);
  const std::array words{do_eq | displacement,
                         fixture::immediate(pcstk, target),
                         jump_db | target,
                         idle,
                         fixture::immediate(imask, 0)};
  fixture::Program program(words);
  program.add_span(completion.vector, std::array{rti});
  program.add_span(target, std::array{std::uint64_t{0}, end_word});
  program.code.variants.front().interrupt_vectors = {completion};
  auto prefix = program.code;
  prefix.variants.front().spans.pop_back();
  prefix.variants.front().layout.regions.pop_back();
  const auto native = sharc::Core::compile(prefix, {.callbacks = {}, .mode1_context = 0});
  std::array<std::byte, 2 * sizeof(std::uint32_t)> ram{};
  sharc::Core core(program.memory(deferred_ram_id, ram));
  core.reset(base);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  auto initial = core.registers();
  initial.mode1 = enable;
  initial.imask |= enable;
  core.set_registers(initial);

  const auto blocked = core.run(9);
  check(fixture::completed(blocked, 4, 4) && blocked.execution == sharc::ExecutionState::sleeping &&
            core.registers().pc == base + 3 && core.registers().pc_stack[0] == target,
        "deferred branch lost its frame or retired past first-slot IDLE");
  const auto sleeping = core.save();
  check(!core.wake_delayed_idle(p1i), "IDLE woke without an event");
  core.latch_interrupt(p1i);
  auto masked = core.registers();
  masked.imask = mask_reset;
  core.set_registers(masked);
  check(!core.wake_delayed_idle(p1i) && core.registers() == masked,
        "masked P1I changed the sleeping frame");
  core.restore(sleeping);
  core.latch_interrupt(p1i);
  const auto before = core.state().progress;
  check(core.wake_delayed_idle(p1i) && core.state().progress == before &&
            core.registers().pc == base + 4 && core.registers().imask == (enable | mask_reset) &&
            core.interrupt_latched(p1i) && !core.interrupt_ready(completion),
        "P1I wake consumed the interrupt or skipped the captured final slot");
  const auto awake = core.save();
  check(fixture::completed(core.run(1), 1, 2) && core.registers().pc == target &&
            core.registers().imask == mask_reset && core.registers().loop_address_stack[0] == end &&
            core.registers().pc_stack_pointer == 1 && core.interrupt_latched(p1i),
        "the captured IMASK slot failed to complete the original delayed jump");
  const auto redirected = core.state();
  core.restore(awake);
  check(fixture::completed(core.run(1), 1, 2) && core.state() == redirected,
        "snapshot replay moved the wake or second-slot boundary");

  check(core.interrupt_ready(completion), "the retained branch did not admit P1I at loop entry");
  core.interrupt(completion);
  const auto handler = core.registers();
  check(handler.pc == completion.vector && handler.pc_stack_pointer == 2 &&
            handler.pc_stack[1] == (target | interrupt_pc_tag) &&
            handler.loop_address_stack[0] == end && (handler.imaskp & enable) != 0,
        "P1I entry did not preserve the deferred loop below its interrupt frame");
  const auto returned = core.run(1);
  const auto resumed = core.registers();
  check(fixture::completed(returned, 1, 4) && resumed.pc == target &&
            resumed.pc_stack_pointer == 1 && resumed.pc_stack[0] == target &&
            resumed.loop_address_depth == 1 && resumed.loop_address_stack[0] == end &&
            (resumed.imaskp & enable) == 0 && !core.interrupt_latched(p1i),
        "RTI did not resume the deferred loop after the acknowledged DMA completion");
  resume_deferred_loop(core, program, target);
}

constexpr std::uint32_t cache_pm_word = 0x94000;
constexpr std::uint64_t pm_load = 0x120000000000 | cache_pm_word;
constexpr std::uint64_t cache_flush = 0x170200000000;

fixture::Program cache_program(std::span<const std::uint64_t> words, std::uint32_t base) {
  fixture::Program program(words, base);
  program.code.variants.front().layout.regions.push_back(
      {.space = sharc::MemorySpace::program,
       .first = cache_pm_word,
       .count = 1,
       .storage_id = fixture::Program::storage_id,
       .byte_stride = fixture::Program::word_bytes,
       .writable = false,
       .initialized = true});
  return program;
}

void check_cache_invalidation(sharc::Core &core, bool internal) {
  check(core.instruction_cache().known_empty, "reset did not invalidate the cache");
  check(fixture::completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
        "program-memory access hid possible cache contents");
  check(fixture::completed(core.run(1), 1, 1) &&
            core.instruction_cache() ==
                sharc::InstructionCacheState{.known_empty = false, .invalidation_pending = true},
        "FLUSH CACHE effect appeared before the next processor clock");
  const auto pending = core.save();
  check(fixture::completed(core.run(1), 1, 1) && core.instruction_cache().known_empty == internal &&
            core.instruction_cache().invalidation_pending == !internal,
        "cache invalidation did not distinguish internal and external clocks");
  check(fixture::completed(core.run(1), 1, 1) && core.instruction_cache().known_empty,
        "cache invalidation did not settle after the external effect clock");
  const auto settled = core.state();
  core.restore(pending);
  check(fixture::completed(core.run(2), 2, 2) && core.state() == settled &&
            core.instruction_cache().known_empty,
        "cache deadline changed across snapshot restore or native grant sizes");
  check(fixture::completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
        "program data after FLUSH CACHE did not affect cache knowledge");
}

void cache_invalidation() {
  constexpr std::uint32_t internal = 0x88000;
  constexpr std::uint32_t external = 0x200000;
  constexpr std::uint32_t visa_internal = 0x124000;
  constexpr std::uint32_t visa_external = 0x240000;
  constexpr std::uint64_t nop = 0;
  constexpr std::array words{pm_load, cache_flush, nop, nop, pm_load};
  constexpr std::array<std::uint16_t, 11> parcels{
      0x1200, 0x0009, 0x4000, 0x1702, 0, 0, 1, 1, 0x1200, 0x0009, 0x4000};
  auto program = cache_program(words, internal);
  program.add_span(external, words);
  fixture::add_visa_code(program, visa_internal, parcels);
  fixture::add_visa_code(program, visa_external, parcels);
  auto &entries = program.code.variants.front().entries;
  entries.insert(entries.end(), {external, visa_internal, visa_external});
  const auto native = sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = 0});
  sharc::Core core(program.memory());
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  for (const auto address : {internal, external, visa_internal, visa_external}) {
    const auto set = address == visa_internal || address == visa_external
                         ? sharc::InstructionSet::visa
                         : sharc::InstructionSet::isa;
    core.reset(address, set);
    check_cache_invalidation(core, address == internal || address == visa_internal);
  }
}

void cache_rejects_program_follower() {
  const auto base = fixture::code_address;
  const std::array words{pm_load, cache_flush, pm_load};
  auto program = cache_program(words, base);
  const auto native = sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = 0});
  sharc::Core core(program.memory());
  core.reset(base);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  const auto result = core.run(3);
  check(result.has_fault && result.fault.address == base + 2 &&
            result.progress == sharc::Progress{.instructions = 2, .base_cycles = 2} &&
            core.instruction_cache().invalidation_pending && !core.instruction_cache().known_empty,
        "a PM follower retired or changed the flush before the refused access");
}

constexpr std::uint32_t cadis = 1U << 4;
constexpr std::uint32_t timen = 1U << 5;
constexpr std::uint64_t set_cadis = 0x140400000010;
constexpr std::uint64_t clear_cadis = 0x142400000010;
constexpr std::uint64_t toggle_cadis = 0x144400000010;

void check_cache_mode_changes(sharc::Core &core) {
  constexpr unsigned count = 100;
  auto initial = core.registers();
  const auto original_mode = initial.mode2;
  initial.tcount = count;
  core.set_registers(initial);
  const auto start = core.save();
  check(fixture::completed(core.run(1), 1, 1) &&
            core.registers().mode2 == (original_mode | cadis | timen) &&
            core.registers().tcount == count && core.instruction_cache().known_empty,
        "Immediate MODE2 write did not publish CADIS and TIMEN together");
  check(fixture::completed(core.run(4), 4, 4) && core.registers().tcount == count - 3 &&
            core.instruction_cache().known_empty,
        "Disabled cache filled or the unchanged CADIS write blocked its following PM read");
  check(fixture::completed(core.run(2), 2, 2) && core.registers().mode2 == original_mode &&
            core.registers().tcount == count - 4 && core.instruction_cache().known_empty,
        "Clearing CADIS or TIMEN changed cache contents or the timer stop clock");
  check(fixture::completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
        "The re-enabled cache missed the next possible fill");
  const auto filled = core.save();
  const auto result = core.run(3);
  const auto stopped = core.state();
  check(fixture::completed(result, 3, 3) && core.registers().mode2 == (original_mode | cadis) &&
            !core.instruction_cache().known_empty && !core.instruction_cache().invalidation_pending,
        "Toggling CADIS invalidated the existing cache contents");
  core.restore(filled);
  check(fixture::completed(core.run(1), 1, 1), "Could not save the CADIS follower boundary");
  const auto pending = core.save();
  check(fixture::completed(core.run(2), 2, 2) && core.state() == stopped,
        "The CADIS follower changed across a split run");
  core.restore(pending);
  check(fixture::completed(core.run(2), 2, 2) && core.state() == stopped &&
            !core.instruction_cache().known_empty,
        "Restoring the CADIS follower lost its cache state");
  core.restore(start);
  check(fixture::completed(core.run(11), 11, 11) && core.state() == stopped &&
            !core.instruction_cache().known_empty,
        "A grouped MODE2 run differed from the split cache and timer execution");
}

void check_cache_mode_follower(sharc::Core &core, bool disabling) {
  constexpr unsigned instruction_bits = 48;
  auto initial = core.registers();
  initial.mode2 = disabling ? 0 : cadis;
  initial.pe[0].data[0][2] = 0;
  core.set_registers(initial);
  check(fixture::completed(core.run(1), 1, 1) && core.registers().mode2 == (disabling ? cadis : 0),
        "The cache mode change did not retire before its refused PM follower");
  const auto pending = core.save();
  const auto before = core.registers();
  for (unsigned replay = 0; replay < 2; ++replay) {
    const auto result = core.run(1);
    check(result.has_fault && result.fault.address == before.pc &&
              result.fault.instruction == pm_load &&
              result.fault.instruction_bits == instruction_bits &&
              result.fault.detail.find("CADIS change") != std::string::npos &&
              result.progress == sharc::Progress{} && core.registers() == before &&
              core.instruction_cache().known_empty,
          "A PM follower after enabling or disabling the cache retired or affected state");
    core.restore(pending);
  }
}

void cache_mode_transfers() {
  constexpr std::uint32_t base = fixture::code_address;
  constexpr std::uint32_t visa = 0x124000;
  constexpr std::uint64_t nop = 0;
  constexpr unsigned disable_index = 11;
  constexpr unsigned enable_index = 13;
  constexpr unsigned visa_width = 3;
  constexpr unsigned mode2 = 0x74;
  constexpr std::uint64_t write_mode2 = 0x703f3a000000; // MODE2 = R2.
  constexpr std::array words{fixture::immediate(mode2, cadis | timen),
                             nop,
                             pm_load,
                             set_cadis,
                             pm_load,
                             clear_cadis | timen,
                             nop,
                             pm_load,
                             toggle_cadis,
                             nop,
                             pm_load,
                             set_cadis,
                             pm_load,
                             write_mode2,
                             pm_load};
  auto program = cache_program(words, base);
  sharc::CodeSpan parcels;
  for (auto word : words) { fixture::append(parcels, word); }
  fixture::add_visa_code(program, visa, parcels.parcels);
  auto &entries = program.code.variants.front().entries;
  entries.insert(entries.end(),
                 {base + disable_index,
                  base + enable_index,
                  visa,
                  visa + (disable_index * visa_width),
                  visa + (enable_index * visa_width)});
  for (auto mode : {sharc::ExecutionMode::strict, sharc::ExecutionMode::fast_fp32}) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    for (auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      const auto entry = set == sharc::InstructionSet::isa ? base : visa;
      const auto width = set == sharc::InstructionSet::isa ? 1U : visa_width;
      core.reset(entry, set);
      check_cache_mode_changes(core);
      core.reset(entry + (disable_index * width), set);
      check_cache_mode_follower(core, true);
      core.reset(entry + (enable_index * width), set);
      check_cache_mode_follower(core, false);
    }
  }
}

void verify_cache_freeze_timing(sharc::Core &core, unsigned offset) {
  constexpr auto freeze_bit = 1U << 19;
  check(core.instruction_cache().known_empty, "Cache reset left old validity");
  const auto initial = core.save();
  check(fixture::completed(core.run(1), 1, 1) && (core.registers().mode2 & freeze_bit) != 0,
        "The CAFRZ write did not update MODE2 readback");
  const auto freeze_pending = core.save();
  check(fixture::completed(core.run(2), 2, 2) && core.instruction_cache().known_empty,
        "A PM data access filled the frozen cache after its follower");
  check(fixture::completed(core.run(1), 1, 1) && (core.registers().mode2 & freeze_bit) == 0,
        "The CAFRZ clear did not update MODE2 readback");
  check(fixture::completed(core.run(1), 1, 1) && core.instruction_cache().known_empty,
        "The PM follower of a CAFRZ clear allocated one instruction too soon");
  check(fixture::completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
        "The second PM access after CAFRZ clear did not permit a fill");
  const auto settled = core.state();
  core.restore(freeze_pending);
  check(fixture::completed(core.run(5), 5, 5) && core.state() == settled &&
            !core.instruction_cache().known_empty,
        "A CAFRZ snapshot changed bounded and grouped execution");
  core.restore(initial);
  auto earlier = core.registers();
  earlier.pc += offset;
  core.set_registers(earlier);
  check(fixture::completed(core.run(2), 2, 2) && !core.instruction_cache().known_empty,
        "A CAFRZ set suppressed the immediately following PM fill");
}

void check_combined_cache_freeze(sharc::Core &core) {
  constexpr auto freeze = 1U << 19;
  constexpr unsigned count = 100;
  constexpr unsigned complete = 9;
  auto registers = core.registers();
  const auto original_mode = registers.mode2;
  registers.tcount = count;
  core.set_registers(registers);
  const auto start = core.save();
  check(fixture::completed(core.run(1), 1, 1) &&
            core.registers().mode2 == (original_mode | freeze | timen) &&
            core.registers().tcount == count,
        "The combined CAFRZ and TIMEN write changed the enable clock or MODE2 readback");
  check(fixture::completed(core.run(3), 3, 3) &&
            core.registers().mode2 == (original_mode | cadis | timen) &&
            core.registers().tcount == count - 2 && core.instruction_cache().known_empty,
        "The frozen access or opposite CAFRZ and CADIS changes lost their ordering");
  const auto boundary = core.save();
  check(fixture::completed(core.run(4), 4, 4) && core.instruction_cache().known_empty,
        "The CADIS transition allocated before its qualified PM follower");
  check(fixture::completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty &&
            core.registers().mode2 == (original_mode | timen) &&
            core.registers().tcount == count - 7,
        "The restored allocation or unrelated timer progress changed");
  const auto end = core.state();
  core.restore(boundary);
  check(fixture::completed(core.run(5), 5, 5) && core.state() == end,
        "The combined mode snapshot lost its pending policy");
  core.restore(start);
  check(fixture::completed(core.run(complete), complete, complete) && core.state() == end,
        "Grouped combined MODE2 changes differed from split execution");
}

void cache_freeze_transfers() {
  constexpr std::uint64_t frozen = 1ULL << 19;
  constexpr std::uint64_t set_freeze = 0x140400000000 | frozen;
  constexpr std::uint64_t clear_freeze = 0x142400000000 | frozen;
  constexpr std::uint64_t nop = 0;
  constexpr unsigned second_entry = 6;
  constexpr unsigned paired_entry = 9;
  constexpr unsigned combined_entry = 13;
  constexpr unsigned long_visa_step = 3;
  constexpr auto visa = 0x124000U;
  constexpr auto base = fixture::code_address;
  const std::array words{set_freeze,
                         nop,
                         pm_load,
                         clear_freeze,
                         pm_load,
                         pm_load,
                         set_freeze,
                         pm_load,
                         nop,
                         set_freeze,
                         clear_freeze,
                         pm_load,
                         pm_load,
                         set_freeze | timen,
                         nop,
                         pm_load,
                         toggle_cadis | frozen,
                         nop,
                         pm_load,
                         clear_cadis,
                         nop,
                         pm_load};
  auto program = cache_program(words, base);
  sharc::CodeSpan parcels;
  for (const auto word : words) { fixture::append(parcels, word); }
  fixture::add_visa_code(program, visa, parcels.parcels);
  auto &entries = program.code.variants.front().entries;
  entries.insert(entries.end(),
                 {base + second_entry,
                  base + paired_entry,
                  base + combined_entry,
                  visa,
                  visa + (long_visa_step * second_entry),
                  visa + (long_visa_step * paired_entry),
                  visa + (long_visa_step * combined_entry)});
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    core.reset(base, sharc::InstructionSet::isa);
    verify_cache_freeze_timing(core, second_entry);
    core.reset(visa, sharc::InstructionSet::visa);
    verify_cache_freeze_timing(core, long_visa_step * second_entry);
    core.reset(base + combined_entry, sharc::InstructionSet::isa);
    check_combined_cache_freeze(core);
    core.reset(visa + (long_visa_step * combined_entry), sharc::InstructionSet::visa);
    check_combined_cache_freeze(core);
    for (const auto &entry : std::array{
             std::pair{base + paired_entry, sharc::InstructionSet::isa},
             std::pair{visa + (long_visa_step * paired_entry), sharc::InstructionSet::visa}}) {
      core.reset(entry.first, entry.second);
      check(fixture::completed(core.run(3), 3, 3) && core.instruction_cache().known_empty,
            "Adjacent CAFRZ writes lost the earlier change at the second follower");
      check(fixture::completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
            "The second CAFRZ write did not end its own follower delay");
    }
  }
}

void cache_freeze_ureg_transfers() {
  constexpr auto mode2 = 0x74U;
  constexpr std::uint32_t freeze = 1U << 19;
  constexpr auto clear_from_r2 = std::uint64_t{0x703f3a000000}; // MODE2 = R2.
  constexpr std::uint64_t nop = 0;
  constexpr auto wide_visa = 0x124000U;
  constexpr auto compact_visa = 0x124100U;
  constexpr auto full_repeat = 6U;
  constexpr auto compact_repeat = 14U;
  constexpr auto visa_long_pc_stride = 3U;
  constexpr auto base = fixture::code_address;
  constexpr auto set_from_immediate = fixture::immediate(mode2, freeze);
  constexpr std::array words{set_from_immediate,
                             nop,
                             pm_load,
                             clear_from_r2,
                             pm_load,
                             pm_load,
                             set_from_immediate,
                             pm_load,
                             nop};
  auto program = cache_program(words, base);
  // The SIMD PM follower reads one word per processing element.
  program.code.variants.front().layout.regions.back().count = 2;
  sharc::CodeSpan full_parcels;
  for (const auto word : words) { fixture::append(full_parcels, word); }
  fixture::add_visa_code(program, wide_visa, full_parcels.parcels);
  constexpr std::array<std::uint16_t, 20> compact_parcels{
      0x7001, 0x3a3f,                 // IF EQ MODE2 = R2 (Type 5b).
      0x0001, 0x1200, 0x0009, 0x4000, // R0 = PM(0x94000).
      0x0ff4, 0x0000,                 // MODE2 = 0 (Type 17b).
      0x1200, 0x0009, 0x4000, 0x1200, 0x0009, 0x4000,
      0x7001, 0x3a3f, 0x1200, 0x0009, 0x4000, 0x0001};
  fixture::add_visa_code(program, compact_visa, compact_parcels);
  auto &entries = program.code.variants.front().entries;
  entries.insert(entries.end(),
                 {base + full_repeat,
                  wide_visa,
                  wide_visa + (full_repeat * visa_long_pc_stride),
                  compact_visa,
                  compact_visa + compact_repeat});
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    core.reset(base, sharc::InstructionSet::isa);
    verify_cache_freeze_timing(core, full_repeat);
    core.reset(wide_visa, sharc::InstructionSet::visa);
    verify_cache_freeze_timing(core, full_repeat * visa_long_pc_stride);
    core.reset(compact_visa, sharc::InstructionSet::visa);
    auto initial = core.registers();
    constexpr auto condition_equal = 1U;
    constexpr auto simd = 1U << 21;
    constexpr auto extension_bits = 8U;
    initial.mode1 = simd;
    initial.pe[0].data[0][2] = std::uint64_t{freeze} << extension_bits;
    initial.pe[1].astat = condition_equal;
    core.set_registers(initial);
    const auto lane_packet = core.run(3);
    check(fixture::completed(lane_packet, 3, 3) && core.registers().mode2 == initial.mode2 &&
              !core.instruction_cache().known_empty,
          "Only the selected PEx lane may change the compact cache policy: " +
              lane_packet.fault.detail);
    core.reset(compact_visa, sharc::InstructionSet::visa);
    initial.pe[0].astat = condition_equal;
    initial.pe[1].astat = 0;
    core.set_registers(initial);
    verify_cache_freeze_timing(core, compact_repeat);
  }
}

constexpr std::uint32_t mode2_alignment_monitor = 1U << 21;
constexpr std::uint32_t alignment_first_value = 0x11223344;
constexpr std::uint32_t alignment_second_value = 0x99aabbcc;

struct Mode2AlignmentCase {
  std::uint64_t instruction;
  bool enabled_before;
  bool enabled_after;
};

void verify_mode2_alignment_case(sharc::Core &core, const Mode2AlignmentCase &change) {
  constexpr std::uint32_t alignment_sticky = 1U << 20;
  constexpr std::uint32_t illegal_access = 1U << 2;
  constexpr std::uint32_t reserved = 0x42000000;
  constexpr unsigned raw_word_shift = 8;
  auto registers = core.registers();
  registers.mode2 = reserved | (change.enabled_before ? mode2_alignment_monitor : 0);
  core.set_registers(registers);
  const auto start = core.save();
  const auto expected_mode = reserved | (change.enabled_after ? mode2_alignment_monitor : 0);
  check(fixture::completed(core.run(1), 1, 1) && core.registers().mode2 == expected_mode &&
            core.registers().irptl == 0,
        "Alignment monitor update lost its immediate MODE2 readback");
  check(fixture::completed(core.run(1), 1, 1), "Odd (LW) did not retire on the next clock");
  const auto end = core.state();
  const auto &lane = end.registers.pe[0];
  const auto expected_sticky = change.enabled_after ? alignment_sticky : 0;
  const auto expected_irq = change.enabled_after ? illegal_access : 0;
  check(lane.data[0][0] == (std::uint64_t{alignment_first_value} << raw_word_shift) &&
            lane.data[0][1] == (std::uint64_t{alignment_second_value} << raw_word_shift) &&
            (lane.stky & alignment_sticky) == expected_sticky &&
            end.registers.irptl == expected_irq,
        "Guest MODE2 update lost the immediate odd-word event or data pair");
  core.restore(start);
  check(fixture::completed(core.run(2), 2, 2) && core.state() == end,
        "Bounded and grouped replay disagreed on the alignment monitor effect");
}

void mode2_alignment_controls() {
  constexpr unsigned mode2 = 0x74;
  constexpr std::uint32_t first_word = 0x80120;
  constexpr unsigned storage = 87;
  constexpr std::uint32_t visa = 0x124400;
  constexpr unsigned classic_stride = 2;
  constexpr unsigned visa_stride = 6;
  constexpr std::uint64_t odd_load = 0x108000000000 | (first_word + 1);
  constexpr std::uint64_t load_mode2 = 0x107400000000;
  constexpr std::array changes{
      Mode2AlignmentCase{.instruction = 0x140400000000 | mode2_alignment_monitor,
                         .enabled_before = false,
                         .enabled_after = true}, // BIT SET.
      Mode2AlignmentCase{.instruction = 0x142400000000 | mode2_alignment_monitor,
                         .enabled_before = true,
                         .enabled_after = false}, // BIT CLR.
      Mode2AlignmentCase{.instruction = 0x144400000000 | mode2_alignment_monitor,
                         .enabled_before = false,
                         .enabled_after = true}, // BIT TGL.
      Mode2AlignmentCase{.instruction = fixture::immediate(mode2, mode2_alignment_monitor),
                         .enabled_before = false,
                         .enabled_after = true},
      Mode2AlignmentCase{.instruction = 0x703f3a000000,
                         .enabled_before = true,
                         .enabled_after = false}, // MODE2 = R2.
      Mode2AlignmentCase{.instruction = load_mode2 | (first_word + 3),
                         .enabled_before = false,
                         .enabled_after = true},
      Mode2AlignmentCase{
          .instruction = load_mode2 | first_word, .enabled_before = true, .enabled_after = false},
  };
  std::array<std::uint64_t, (changes.size() * classic_stride) + 1> operations{};
  for (std::size_t index = 0; index < changes.size(); ++index) {
    const auto offset = index * classic_stride;
    operations[offset] = changes[index].instruction;
    operations[offset + 1] = odd_load;
  }
  fixture::Program program(operations);
  sharc::CodeSpan parcels;
  for (const auto word : operations) { fixture::append(parcels, word); }
  fixture::add_visa_code(program, visa, parcels.parcels);
  auto &variant = program.code.variants.front();
  std::array words{
      std::uint32_t{}, alignment_first_value, alignment_second_value, mode2_alignment_monitor};
  variant.layout.regions.push_back(fixture::normal_region(first_word, words.size(), storage));
  for (unsigned index = 0; index < changes.size(); ++index) {
    if (index != 0) { variant.entries.push_back(fixture::code_address + (index * classic_stride)); }
    variant.entries.push_back(visa + (index * visa_stride));
  }
  constexpr std::array entries{
      std::pair{sharc::InstructionSet::isa, fixture::code_address},
      std::pair{sharc::InstructionSet::visa, visa},
  };
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(storage, std::as_writable_bytes(std::span(words))), mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    for (const auto &[set, base] : entries) {
      const auto stride = set == sharc::InstructionSet::isa ? classic_stride : visa_stride;
      for (unsigned index = 0; index < changes.size(); ++index) {
        core.reset(base + (index * stride), set);
        verify_mode2_alignment_case(core, changes[index]);
      }
    }
  }
}

void counted_turn_index_updates() {
  constexpr std::uint64_t counted_do = 0x0c0007000006;
  constexpr std::uint64_t modify_i0 = 0x160000000002;
  constexpr std::uint64_t modify_i9 = 0x1641fffffffd;
  constexpr std::uint64_t increment_r3 = 0x013e00029330;
  constexpr std::array<std::uint64_t, 8> words{
      counted_do, modify_i0, 0, increment_r3, modify_i9, 0, 0, 0};
  constexpr unsigned prefix = 19;
  constexpr unsigned remaining = 25;
  constexpr unsigned raw_shift = 8;
  constexpr std::uint32_t linear_start = 0xffff'fffc;
  constexpr std::uint32_t ring_base = 100;
  constexpr std::uint32_t ring_words = 7;
  constexpr std::uint32_t ring_after_three_turns = 105;
  fixture::Program program(words);
  const auto native = sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = 0});
  sharc::Core core(program.memory());
  sharc::Registers initial;
  initial.pc = fixture::code_address;
  initial.dag[0][0].index = linear_start;
  initial.dag[0][9] = {.index = ring_base, .length = ring_words, .base = ring_base};
  fixture::install(core, native, initial);
  const auto start = core.save();
  check(fixture::completed(core.run(prefix), prefix, prefix),
        "counted MODIFY prefix lost a retirement or processor clock");
  const auto interrupted = core.state();
  check(interrupted.registers.dag[0][0].index == 2 &&
            interrupted.registers.dag[0][9].index == ring_after_three_turns &&
            interrupted.registers.pe[0].data[0][3] == (std::uint64_t{3} << raw_shift),
        "grouped loop lost a wraparound or exposed a future index");
  check(fixture::completed(core.run(remaining), remaining, remaining),
        "counted MODIFY continuation lost a retirement or processor clock");
  const auto final = core.state();
  check(final.registers.dag[0][0].index == 10 && final.registers.dag[0][9].index == ring_base &&
            final.registers.pe[0].data[0][3] == (std::uint64_t{7} << raw_shift) &&
            final.registers.loop_address_depth == 0 && final.registers.loop_counter_depth == 0,
        "counted MODIFY exit lost its last index or loop frame");
  core.restore(start);
  for (unsigned retired = 1; retired <= prefix + remaining; ++retired) {
    check(fixture::completed(core.run(1), 1, 1), "scalar MODIFY fixture missed a retirement");
    if (retired == prefix) {
      check(core.state() == interrupted, "grouped MODIFY lost exact pipeline continuation");
    }
  }
  check(core.state() == final, "grouped MODIFY differs from scalar execution at the exit");
}

struct LinearDagCase {
  std::uint32_t base{};
  std::uint32_t start{};
  std::uint32_t step{};
  std::uint32_t length{};
  std::array<std::uint32_t, 9> indices;
};

void linear_dag_parallel_reads(const LinearDagCase &dm_case, const LinearDagCase &pm_case) {
  constexpr std::uint64_t counted_do = 0x0c0008000001;
  constexpr std::uint64_t parallel_read = 0x248092000000;
  constexpr unsigned circular_mode = 1U << 24;
  constexpr unsigned raw_shift = 8;
  constexpr unsigned dm_id = 11;
  constexpr unsigned pm_id = 12;
  constexpr std::array<std::uint64_t, 3> words{counted_do, parallel_read, 0};
  fixture::Program program(words);
  auto &layout = program.code.variants.front().layout;
  layout.ordinary_regions = true;
  layout.regions.push_back(fixture::normal_region(0, fixture::word_count, dm_id));
  auto pm_region = fixture::normal_region(0, fixture::word_count, pm_id);
  pm_region.space = sharc::MemorySpace::program;
  pm_region.writable = false;
  layout.regions.push_back(pm_region);
  const fixture::Mapping dm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  const fixture::Mapping pm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  constexpr std::uint32_t sample_mask = 0xf0b00000;
  const auto sample = [](std::uint32_t index) { return index ^ sample_mask; };
  for (const std::uint32_t index : dm_case.indices) {
    fixture::put_word(dm.bytes().data() + (std::size_t{index} * 4), sample(index));
  }
  for (const std::uint32_t index : pm_case.indices) {
    fixture::put_word(pm.bytes().data() + (std::size_t{index} * 4), sample(index));
  }
  pm.protect(0, fixture::word_space_bytes, PROT_READ);
  auto memory = program.memory(dm_id, dm.bytes());
  memory.regions.push_back({.storage_id = pm_id, .bytes = pm.bytes(), .generation = 1});
  const auto native =
      sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = circular_mode});
  sharc::Core core(memory);
  sharc::Registers initial;
  initial.pc = fixture::code_address;
  initial.mode1 = circular_mode;
  initial.dag[0][2] = {.index = dm_case.start,
                       .modifier = dm_case.step,
                       .length = dm_case.length,
                       .base = dm_case.base};
  initial.dag[0][10] = {.index = pm_case.start,
                        .modifier = pm_case.step,
                        .length = pm_case.length,
                        .base = pm_case.base};
  fixture::install(core, native, initial);
  const auto check_position = [&](unsigned retired_turns) {
    const auto registers = core.registers();
    check(registers.dag[0][2].index == dm_case.indices.at(retired_turns) &&
              registers.dag[0][10].index == pm_case.indices.at(retired_turns) &&
              registers.pe[0].data[0][0] ==
                  (std::uint64_t{sample(dm_case.indices.at(retired_turns - 1))} << raw_shift) &&
              registers.pe[0].data[0][4] ==
                  (std::uint64_t{sample(pm_case.indices.at(retired_turns - 1))} << raw_shift),
          "admitted or wrapping parallel DAG sequence changed its final addresses or operands");
  };
  const auto before = core.save();
  check(fixture::completed(core.run(5), 5, 6), "linear DAG loop did not reach its exact prefix");
  check_position(4);
  const auto prefix = core.state();
  check(fixture::completed(core.run(5), 5, 5), "linear DAG loop did not reach its exact tail");
  check_position(8);
  const auto end = core.state();
  core.restore(before);
  for (unsigned issue = 0; issue < 10; ++issue) {
    check(fixture::completed(core.run(1), 1, issue == 1 ? 2 : 1), "scalar DAG clock changed");
    if (issue == 4) { check(core.state() == prefix, "DAG prefix differs from scalar execution"); }
  }
  check(core.state() == end, "DAG tail differs from scalar execution");
}

void linear_dag_parallel_loop_grants() {
  constexpr std::uint32_t max = std::numeric_limits<std::uint32_t>::max();
  linear_dag_parallel_reads(
      {.base = 0, .start = 1, .step = 2, .length = 16, .indices = {1, 3, 5, 7, 9, 11, 13, 15, 1}},
      {.base = 0,
       .start = 14,
       .step = max - 1,
       .length = 16,
       .indices = {14, 12, 10, 8, 6, 4, 2, 0, 14}});
  linear_dag_parallel_reads(
      {.base = 0, .start = 5, .step = 1, .length = 6, .indices = {5, 0, 1, 2, 3, 4, 5, 0, 1}},
      {.base = 0, .start = 0, .step = max, .length = 6, .indices = {0, 5, 4, 3, 2, 1, 0, 5, 4}});
  constexpr std::array<std::uint32_t, 9> wraps_word{max - 1, max, 0, 1, 2, 3, 4, 5, 6};
  linear_dag_parallel_reads(
      {.base = 0, .start = max - 1, .step = 1, .length = 0, .indices = wraps_word},
      {.base = max - 3, .start = max - 1, .step = 1, .length = 8, .indices = wraps_word});
}

void cache_observes_grouped_parallel_reads(bool multiply = false) {
  constexpr std::uint64_t counted_do = 0x0c0008000001;
  constexpr std::uint64_t parallel_read = 0x248092000000;
  constexpr std::uint64_t multiply_accumulate = 0x1bc004;
  constexpr unsigned turns = 8;
  constexpr unsigned first_grant = 5;
  constexpr unsigned last_grant = turns + 2 - first_grant;
  constexpr unsigned dm_index = 2;
  constexpr unsigned pm_index = 10;
  constexpr unsigned dm_id = 11;
  constexpr unsigned pm_id = 12;
  constexpr std::uint32_t dm_address = 0x90000;
  constexpr std::uint32_t pm_address = 0xd0000;
  constexpr std::uint32_t dm_word = 0x21330000;
  constexpr std::uint32_t pm_word = 0xf1540000;
  constexpr std::uint32_t cache_disabled = 1U << 4;
  constexpr std::uint32_t cache_frozen = 1U << 19;
  constexpr std::uint32_t minimum_word = 0x80000000;
  constexpr std::uint32_t half_word = 0x40000000;
  constexpr unsigned raw_shift = 8;
  constexpr unsigned sticky_mv = 1U << 6;
  constexpr unsigned multiplier_flags = 0x3c0;
  constexpr unsigned mu = 1U << 8;
  const std::array<std::uint64_t, 3> words{
      counted_do, parallel_read | (multiply ? multiply_accumulate : 0), 0};
  fixture::Program program(words);
  auto &variant = program.code.variants.front();
  variant.layout.ordinary_regions = true;
  variant.layout.regions.push_back(fixture::normal_region(0, fixture::word_count, dm_id));
  auto pm_region = fixture::normal_region(0, fixture::word_count, pm_id);
  pm_region.space = sharc::MemorySpace::program;
  pm_region.writable = false;
  variant.layout.regions.push_back(pm_region);
  const fixture::Mapping dm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  const fixture::Mapping pm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  constexpr std::array<std::uint32_t, turns> multiplied_dm{
      minimum_word, minimum_word, 0, 0, 0, 0, 1, dm_word + turns - 1};
  constexpr std::array<std::uint32_t, turns> multiplied_pm{
      half_word, half_word, 0, 0, 0, 0, 1, pm_word + turns - 1};
  for (std::uint32_t index = 0; index < turns; ++index) {
    const auto dm_input = multiply ? multiplied_dm.at(index) : dm_word + index;
    const auto pm_input = multiply ? multiplied_pm.at(index) : pm_word + index;
    fixture::put_word(dm.bytes().data() + (std::size_t{dm_address + index} * 4), dm_input);
    fixture::put_word(pm.bytes().data() + (std::size_t{pm_address + index} * 4), pm_input);
  }
  pm.protect(0, fixture::word_space_bytes, PROT_READ);
  auto memory = program.memory(dm_id, dm.bytes());
  memory.regions.push_back({.storage_id = pm_id, .bytes = pm.bytes(), .generation = 1});
  const auto native = sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = 0});
  for (const auto mode2 : {0U, cache_disabled, cache_frozen}) {
    sharc::Core core(memory);
    sharc::Registers initial;
    initial.pc = fixture::code_address;
    initial.mode2 = mode2;
    initial.dag[0][dm_index] = {.index = dm_address, .modifier = 1};
    initial.dag[0][pm_index] = {.index = pm_address, .modifier = 1};
    if (multiply) {
      initial.pe[0].data[0][0] = std::uint64_t{minimum_word} << raw_shift;
      initial.pe[0].data[0][4] = std::uint64_t{minimum_word} << raw_shift;
    }
    fixture::install(core, native, initial);
    const auto before = core.save();
    check(core.instruction_cache().known_empty, "new core must start with an empty cache");
    check(fixture::completed(core.run(first_grant), first_grant, first_grant + 1) &&
              core.instruction_cache().known_empty == (mode2 != 0),
          "grouped PM read did not preserve enabled, disabled and frozen cache behavior");
    if (multiply) {
      const auto &mid = core.state().registers.pe[0];
      check(mid.multiplier[0] == sharc::Accumulator{} && (mid.astat & multiplier_flags) == 0 &&
                (mid.stky & sticky_mv) != 0,
            "cancelling products must clear ordinary MV and retain sticky overflow");
    }
    check(fixture::completed(core.run(last_grant), last_grant, last_grant),
          "short counted PM loop lost its exact final clocks");
    const auto state = core.state();
    const auto cache = core.instruction_cache();
    if (multiply) {
      const auto &finished = state.registers.pe[0];
      check(finished.multiplier[0] == sharc::Accumulator{.low = 2} &&
                (finished.astat & multiplier_flags) == mu && (finished.stky & sticky_mv) != 0,
            "last MAC must publish underflow while retaining the earlier sticky overflow");
    }
    check(
        state.registers.dag[0][dm_index].index == dm_address + turns &&
            state.registers.dag[0][pm_index].index == pm_address + turns &&
            state.registers.pe[0].data[0][0] == (std::uint64_t{dm_word + turns - 1} << raw_shift) &&
            state.registers.pe[0].data[0][4] == (std::uint64_t{pm_word + turns - 1} << raw_shift) &&
            state.registers.loop_address_depth == 0,
        "grouped cache publication changed a parallel read or loop exit");
    core.restore(before);
    for (unsigned issued = 0; issued < turns + 2; ++issued) {
      // The first body retires with the startup hold. DO itself costs one clock.
      const std::uint64_t clocks = issued == 1 ? 2U : 1U;
      const auto read = core.run(1);
      check(fixture::completed(read, 1, clocks),
            "scalar PM loop issue " + std::to_string(issued) + " retired " +
                std::to_string(read.progress.instructions) + " instructions in " +
                std::to_string(read.progress.base_cycles) + " clocks at next PC " +
                std::to_string(core.state().registers.pc));
    }
    check(core.state() == state && core.instruction_cache() == cache,
          "grouped and scalar cache observations diverged");
  }
}

constexpr unsigned reduction_turns = 12;
constexpr std::uint32_t reduction_dm_first = 0x90000;
constexpr std::uint32_t reduction_pm_first = 0xd0000;
constexpr std::uint32_t reduction_dm_tail = 0x13579bdf;
constexpr std::uint32_t reduction_pm_tail = 0x2468ace0;
constexpr std::uint32_t reduction_input = 0x10000000;
constexpr std::uint32_t reduction_coefficient = 0x01000000;
constexpr std::uint32_t reduction_minimum = 0x80000000;

enum class ReductionCase : std::uint8_t { narrow, initial_overflow, buffered_overflow };

void fill_fractional_reduction_memory(const fixture::Mapping &dm,
                                      const fixture::Mapping &pm,
                                      ReductionCase scenario) {
  constexpr auto word_bytes = sizeof(std::uint32_t);
  constexpr std::uint32_t half = 0x40000000;
  using Operands = std::pair<std::uint32_t, std::uint32_t>;
  constexpr std::array initially_wide{
      Operands{reduction_minimum, half}, Operands{reduction_minimum, half}, Operands{}, Operands{}};
  constexpr std::array loaded_wide{Operands{},
                                   Operands{reduction_minimum, reduction_minimum},
                                   Operands{reduction_minimum, half},
                                   Operands{reduction_minimum, half}};
  const auto &wide = scenario == ReductionCase::initial_overflow ? initially_wide : loaded_wide;
  for (unsigned turn = 0; turn < reduction_turns; ++turn) {
    const auto alternate = turn % 2 == 0 ? 0U - reduction_input : reduction_input;
    Operands operands{alternate, reduction_coefficient};
    if (scenario != ReductionCase::narrow) {
      operands = turn < wide.size() ? wide[turn] : Operands{};
    }
    const auto [x, y] = operands;
    const bool final_load = turn == reduction_turns - 1;
    const auto dm_word = std::size_t{reduction_dm_first + reduction_turns - 1 - turn};
    const auto pm_word = std::size_t{reduction_pm_first + turn};
    fixture::put_word(dm.bytes().data() + (dm_word * word_bytes),
                      final_load ? reduction_dm_tail : x);
    fixture::put_word(pm.bytes().data() + (pm_word * word_bytes),
                      final_load ? reduction_pm_tail : y);
  }
}

void check_fractional_tail_shadow(sharc::Core &core,
                                  const sharc::Snapshot &setup,
                                  sharc::InterruptRequest irq) {
  constexpr unsigned expiry = 10;
  constexpr unsigned eligible = 13;
  core.restore(setup);
  check(fixture::completed(core.run_until(expiry), expiry - 1, expiry) &&
            core.registers().loop_counter_depth == 0 && !core.interrupt_ready(irq),
        "Fetch1 must pop the counted loop and defer interrupt entry");
  const auto popped = core.save();
  check(fixture::completed(core.run_until(eligible - 1), 2, 2) && !core.interrupt_ready(irq),
        "The buffered packets must honor the expiry shadow");
  check(fixture::completed(core.run_until(eligible), 1, 1) && core.interrupt_ready(irq),
        "IRQ2 did not become eligible at the exact expiry deadline");
  const auto ready = core.state();
  core.restore(popped);
  check(fixture::completed(core.run_until(eligible), 3, 3) && core.state() == ready,
        "Resuming the expiry snapshot changed guest state or interrupt timing");
}

void counted_fractional_reduction(ReductionCase scenario) {
  constexpr unsigned raw_shift = 8;
  constexpr unsigned circular_mode = 1U << 24;
  constexpr unsigned interrupt_enable = 1U << 12;
  constexpr unsigned mode = circular_mode | interrupt_enable;
  constexpr sharc::InterruptRequest irq{.source = 8, .vector = fixture::code_address + 0x20};
  constexpr std::uint64_t rti = 0x0b3e00000000;
  constexpr std::array handler{rti};
  constexpr std::uint64_t counted_do = 0x0c000c000001;
  constexpr std::uint64_t parallel_mac = 0x2480921bc004;
  constexpr std::array<std::uint64_t, 3> words{counted_do, parallel_mac, 0};
  constexpr std::uint32_t sticky_overflow = 1U << 6;
  constexpr unsigned dm_id = 11;
  constexpr unsigned pm_id = 12;
  fixture::Program program(words);
  program.add_span(irq.vector, handler);
  auto &variant = program.code.variants.front();
  variant.interrupt_vectors.push_back(irq);
  auto &layout = variant.layout;
  layout.ordinary_regions = true;
  layout.regions.push_back(fixture::normal_region(0, fixture::word_count, dm_id));
  auto pm_region = fixture::normal_region(0, fixture::word_count, pm_id);
  pm_region.space = sharc::MemorySpace::program;
  pm_region.writable = false;
  layout.regions.push_back(pm_region);
  const fixture::Mapping dm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  const fixture::Mapping pm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  fill_fractional_reduction_memory(dm, pm, scenario);
  pm.protect(0, fixture::word_space_bytes, PROT_READ);
  auto memory = program.memory(dm_id, dm.bytes());
  memory.regions.push_back({.storage_id = pm_id, .bytes = pm.bytes(), .generation = 1});
  const auto image = sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = mode});
  sharc::Core core(memory);
  sharc::Registers initial;
  initial.pc = fixture::code_address;
  initial.mode1 = mode;
  initial.imask = 1U << irq.source;
  initial.dag[0][2] = {.index = reduction_dm_first + reduction_turns - 1,
                       .modifier = std::numeric_limits<std::uint32_t>::max()};
  initial.dag[0][10] = {.index = reduction_pm_first, .modifier = 1};
  const bool narrow = scenario == ReductionCase::narrow;
  constexpr sharc::Accumulator seed{.middle = 0x20000000};
  if (narrow) {
    initial.pe[0].data[0][0] = std::uint64_t{reduction_input} << raw_shift;
    initial.pe[0].data[0][4] = std::uint64_t{reduction_coefficient} << raw_shift;
    initial.pe[0].multiplier[0] = seed;
  } else if (scenario == ReductionCase::initial_overflow) {
    initial.pe[0].data[0][0] = std::uint64_t{reduction_minimum} << raw_shift;
    initial.pe[0].data[0][4] = std::uint64_t{reduction_minimum} << raw_shift;
  }
  constexpr sharc::Accumulator inactive_accumulator{
      .low = 0x10203040, .middle = 0x50607080, .high = 0xabcd};
  constexpr std::uint64_t inactive_operand = 0xfedcba9876;
  initial.pe[1].multiplier[0] = inactive_accumulator;
  initial.pe[1].data[0][4] = inactive_operand;
  fixture::install(core, image, initial);
  const auto before = core.save();
  constexpr unsigned prefix = 7;
  constexpr unsigned total = reduction_turns + 2;
  check(fixture::completed(core.run_until(prefix + 1), prefix, prefix + 1),
        "The reduction or wide fallback missed the startup deadline");
  const auto prefix_state = core.state();
  check(fixture::completed(core.run(total - prefix), total - prefix, total - prefix),
        "The reduction or wide fallback changed the remaining clocks");
  const auto end = core.state();
  const auto &pe = end.registers.pe[0];
  // The narrow products cancel. Two negative half-scale products cancel
  // +2^63 in either wide sequence, leaving multiplier sticky overflow set.
  check(pe.multiplier[0] == (narrow ? seed : sharc::Accumulator{}) &&
            (pe.stky & sticky_overflow) == (narrow ? 0 : sticky_overflow) &&
            pe.data[0][0] == (std::uint64_t{reduction_dm_tail} << raw_shift) &&
            pe.data[0][4] == (std::uint64_t{reduction_pm_tail} << raw_shift) &&
            end.registers.pe[1] == initial.pe[1] &&
            end.registers.dag[0][2].index == reduction_dm_first - 1 &&
            end.registers.dag[0][10].index == reduction_pm_first + reduction_turns,
        "The final MAC, loaded words or inactive processing element differ");
  core.restore(before);
  for (unsigned retired = 1; retired <= total; ++retired) {
    check(fixture::completed(core.run(1), 1, retired == 2 ? 2 : 1), "Scalar MAC clock changed");
    if (retired == prefix) {
      check(core.state() == prefix_state, "MAC deadline differs from scalar issue");
    }
  }
  check(core.state() == end, "MAC reduction differs from the exact scalar exit");
  core.restore(before);
  check(fixture::completed(core.run(total), total, total + 1) && core.state() == end &&
            core.interrupt_ready(irq),
        "A complete MAC grant changed the original startup, final state or IRQ eligibility");
  check_fractional_tail_shadow(core, before, irq);
}

void counted_terminal_fetch_prefix(unsigned length) {
  constexpr unsigned visits = 3;
  constexpr std::uint32_t circular_mode = 1U << 24;
  constexpr unsigned interrupt_enable = 1U << 12;
  constexpr unsigned mode = circular_mode | interrupt_enable;
  constexpr sharc::InterruptRequest irq{.source = 8, .vector = fixture::code_address + 0x20};
  constexpr unsigned body_words = 8;
  constexpr unsigned fetch_offset = 4;
  constexpr unsigned before_fetch = ((visits - 1) * body_words) + fetch_offset;
  constexpr unsigned total = 1 + (visits * body_words) + 1;
  constexpr std::uint64_t counted_do = 0x0c0003000008;
  constexpr std::uint64_t advance = 0x160000000001;
  constexpr std::uint64_t read = 0xa00000000000;
  constexpr std::uint64_t program_read = 0xb40400000000; // R4 = PM(0,I10).
  constexpr std::uint64_t rti = 0x0b3e00000000;
  constexpr std::array<std::uint64_t, body_words + 2> words{
      counted_do, advance, read, program_read, 0, 0, 0, 0, 0, 0};
  constexpr unsigned dm_id = 11;
  constexpr unsigned pm_id = 12;
  constexpr std::uint32_t start = 0x90000;
  constexpr std::uint32_t final_word = 0x13579bdf;
  constexpr unsigned raw_shift = 8;
  constexpr std::uint32_t coefficient = 0x12345678;
  const auto final_index = start + (visits % length);
  fixture::Program program(words);
  program.add_span(irq.vector, std::array{rti});
  auto &variant = program.code.variants.front();
  variant.interrupt_vectors.push_back(irq);
  auto &layout = variant.layout;
  layout.ordinary_regions = true;
  layout.regions.push_back(fixture::normal_region(0, fixture::word_count, dm_id));
  auto pm_region = fixture::normal_region(0, fixture::word_count, pm_id);
  pm_region.space = sharc::MemorySpace::program;
  pm_region.writable = false;
  layout.regions.push_back(pm_region);
  const fixture::Mapping pm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  fixture::put_word(pm.bytes().data(), coefficient);
  pm.protect(0, fixture::word_space_bytes, PROT_READ);
  const fixture::Mapping dm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  constexpr auto word_bytes = sizeof(std::uint32_t);
  fixture::put_word(dm.bytes().data() + (std::size_t{final_index} * word_bytes), final_word);
  const auto image = sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = mode});
  auto memory = program.memory(dm_id, dm.bytes());
  memory.regions.push_back({.storage_id = pm_id, .bytes = pm.bytes(), .generation = 1});
  sharc::Core core(memory);
  sharc::Registers initial;
  initial.pc = fixture::code_address;
  initial.mode1 = mode;
  initial.imask = 1U << irq.source;
  initial.dag[0][0] = {.index = start, .length = length, .base = start};
  fixture::install(core, image, initial);
  const auto begin = core.save();
  check(fixture::completed(core.run_until(before_fetch), before_fetch, before_fetch),
        "Terminal prefix missed the deadline before Fetch1");
  const auto prefix = core.state();
  check(prefix.registers.loop_counter_depth == 1 &&
            prefix.registers.pc == fixture::code_address + fetch_offset &&
            prefix.registers.dag[0][0].index == final_index &&
            prefix.registers.pe[0].data[0][0] == (std::uint64_t{final_word} << raw_shift),
        "The terminal prefix must leave its remaining loop frame and loaded word visible");
  check(fixture::completed(core.run(1), 1, 1), "The Fetch1 sample must issue in one clock");
  const auto after_fetch = core.state();
  check(after_fetch.registers.loop_counter_depth == 0 &&
            after_fetch.registers.pc == fixture::code_address + fetch_offset + 1,
        "The exact Fetch1 sample must pop the final frame");
  constexpr auto tail = total - before_fetch - 1;
  check(fixture::completed(core.run(tail), tail, tail), "The original terminal words must retire");
  const auto end = core.state();
  const auto cache = core.instruction_cache();
  const bool ready = core.interrupt_ready(irq);
  check(!cache.known_empty &&
            end.registers.pe[0].data[0][4] == (std::uint64_t{coefficient} << raw_shift),
        "The final program read must publish its value and possible cache fill");
  core.restore(begin);
  for (unsigned index = 1; index <= total; ++index) {
    check(fixture::completed(core.run(1), 1, 1), "The scalar counted loop must issue at unit cost");
    if (index == before_fetch) { check(core.state() == prefix, "Pre-Fetch1 state differs"); }
    if (index == before_fetch + 1) { check(core.state() == after_fetch, "Fetch1 state differs"); }
  }
  check(core.state() == end, "The terminal prefix leaves a different end state");
  core.restore(begin);
  check(fixture::completed(core.run(total), total, total) && core.state() == end &&
            core.instruction_cache() == cache && core.interrupt_ready(irq) == ready,
        "The complete grant must preserve circular state, cache observation and IRQ eligibility");
}

constexpr unsigned outer_fixture_turns = 3;
constexpr unsigned outer_fixture_dm = 11;
constexpr unsigned outer_fixture_pm = 12;
constexpr sharc::InterruptRequest outer_fixture_irq{.source = 8,
                                                    .vector = fixture::code_address + 0x20};

fixture::Program outer_counted_program() {
  constexpr std::uint64_t counted_do = 0x0c0003000008;
  constexpr std::uint64_t advance = 0x160000000001;
  constexpr std::uint64_t read = 0xa00000000000;
  constexpr std::uint64_t read_pm = 0xb40400000000;
  constexpr std::uint64_t advance_buses = 0x248cdc800000;
  constexpr std::uint64_t write = 0xa30000000000;
  constexpr std::uint64_t decrement = 0x013e0002a880;
  constexpr std::uint64_t advance_output = 0x160100000001;
  constexpr std::uint64_t jump_if_ne = 0x072000fffff4;
  constexpr std::uint64_t idle = 0x008000000000;
  constexpr std::uint64_t rti = 0x0b3e00000000;
  constexpr std::array<std::uint64_t, 15> words{fixture::immediate(8, outer_fixture_turns),
                                                counted_do,
                                                advance,
                                                read,
                                                read_pm,
                                                advance_buses,
                                                0,
                                                0,
                                                0,
                                                0,
                                                write,
                                                decrement,
                                                advance_output,
                                                jump_if_ne,
                                                idle};
  fixture::Program program(words);
  program.add_span(outer_fixture_irq.vector, std::array{rti});
  auto &variant = program.code.variants.front();
  variant.interrupt_vectors.push_back(outer_fixture_irq);
  variant.layout.ordinary_regions = true;
  variant.layout.regions.push_back(
      fixture::normal_region(0, fixture::word_count, outer_fixture_dm));
  auto pm_region = fixture::normal_region(0, fixture::word_count, outer_fixture_pm);
  pm_region.space = sharc::MemorySpace::program;
  pm_region.writable = false;
  variant.layout.regions.push_back(pm_region);
  return program;
}

void outer_counted_ring(bool near_stack_limit) {
  constexpr auto turns = outer_fixture_turns;
  constexpr unsigned instructions_per_turn = 29;
  constexpr unsigned redirect = 3;
  constexpr unsigned first_instructions = instructions_per_turn + 1;
  constexpr unsigned first_clocks = first_instructions + redirect;
  constexpr unsigned instructions = 2 + (turns * instructions_per_turn);
  constexpr unsigned clocks = instructions + ((turns - 1) * redirect);
  constexpr unsigned raw_shift = 8;
  constexpr auto almost_full = sharc::Registers::pc_stack_capacity - 2;
  constexpr auto pc_stack_overflow = 1U << 3;
  constexpr std::uint32_t circular = 1U << 24;
  constexpr std::uint32_t interrupt_enable = 1U << 12;
  constexpr std::uint32_t input = 0x90000;
  constexpr std::uint32_t output = 0xa0000;
  constexpr std::uint32_t coefficient = 0xd0000;
  constexpr std::uint32_t tap = 0x13579bdf;
  constexpr std::uint32_t first_coefficient = 0x2468ace0;
  constexpr std::uint32_t second_coefficient = 17;
  auto program = outer_counted_program();
  const fixture::Mapping dm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  const fixture::Mapping pm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  const auto bytes_at = [](const fixture::Mapping &map, std::uint32_t address) {
    return map.bytes().data() + (std::size_t{address} * sizeof(std::uint32_t));
  };
  fixture::put_word(bytes_at(dm, input), tap);
  fixture::put_word(bytes_at(pm, coefficient), first_coefficient);
  auto memory = program.memory(outer_fixture_dm, dm.bytes());
  memory.regions.push_back({.storage_id = outer_fixture_pm, .bytes = pm.bytes(), .generation = 1});
  const auto image = sharc::Core::compile(
      program.code, {.callbacks = {}, .mode1_context = circular | interrupt_enable});
  sharc::Core core(memory);
  sharc::Registers initial;
  initial.pc = fixture::code_address;
  initial.mode1 = circular | interrupt_enable;
  initial.imask = 1U << outer_fixture_irq.source;
  if (near_stack_limit) { initial.pc_stack_pointer = static_cast<std::uint8_t>(almost_full); }
  initial.dag[0][0] = {.index = input, .length = turns, .base = input};
  initial.dag[0][1].index = output;
  initial.dag[0][2] = {
      .index = input + turns, .modifier = 1, .length = turns, .base = input + turns};
  initial.dag[0][10].index = coefficient;
  initial.dag[0][11] = {
      .index = coefficient + turns, .modifier = 1, .length = turns, .base = coefficient + turns};
  fixture::install(core, image, initial);
  const auto reset = [&] {
    for (unsigned sample = 0; sample < turns; ++sample) {
      fixture::put_word(bytes_at(dm, output + sample), 0);
    }
  };
  const auto output_matches = [&] {
    for (unsigned sample = 0; sample < turns; ++sample) {
      check(fixture::get_word(bytes_at(dm, output + sample)) == tap,
            "Output changed across a wrap");
    }
  };
  const auto before = core.save();
  check(fixture::completed(core.run(instructions), instructions, clocks),
        "Outer count or ordinary branch redirect has wrong progress");
  output_matches();
  check(core.state().execution == sharc::ExecutionState::sleeping &&
            core.registers().dag[0][1].index == output + turns &&
            core.registers().loop_counter_depth == 0 &&
            core.registers().pe[0].data[0][4] == (std::uint64_t{first_coefficient} << raw_shift),
        "Outer grant changed the final frame, PM word or DAG state");
  check((core.registers().irptl & pc_stack_overflow) ==
                (near_stack_limit ? pc_stack_overflow : 0U) &&
            core.registers().pc_stack_pointer == initial.pc_stack_pointer,
        "The grouped DO must retain the overflow latch and restore PC stack depth");
  const auto end = core.state();
  core.restore(before);
  reset();
  for (unsigned issued = 0; issued < instructions; ++issued) {
    const auto step = core.run(1);
    check(!step.has_fault && step.progress.instructions == 1, "Scalar outer-loop step failed");
  }
  output_matches();
  check(core.state() == end, "Outer grant disagrees with one-instruction issue");
  core.restore(before);
  reset();
  check(fixture::completed(core.run_until(first_clocks), first_instructions, first_clocks) &&
            core.registers().pc == fixture::code_address + 1 &&
            core.interrupt_ready(outer_fixture_irq),
        "The first completed outer turn must expose its backedge and IRQ boundary");
  const auto boundary = core.save();
  core.interrupt(outer_fixture_irq);
  check(!core.run(1).has_fault && core.registers().pc == fixture::code_address + 1,
        "RTI did not return to the exact outer turn boundary");
  core.restore(boundary);
  fixture::put_word(bytes_at(pm, coefficient), second_coefficient);
  check(fixture::completed(core.run(instructions - first_instructions),
                           instructions - first_instructions,
                           clocks - first_clocks) &&
            core.registers().pe[0].data[0][4] == (std::uint64_t{second_coefficient} << raw_shift),
        "The next native call must observe the new owner-provided PM word");
  output_matches();
}

constexpr unsigned fractional_outer_mode = 1U << 24;
constexpr unsigned fractional_outer_steps = 2 + (outer_fixture_turns * 29);
constexpr unsigned fractional_outer_clocks =
    fractional_outer_steps + ((outer_fixture_turns - 1) * 3);
constexpr std::uint32_t fractional_output = 0xa0000;
constexpr std::uint32_t fractional_coefficients = 0xd0000;

fixture::Program fractional_outer_program(bool rounded_operand) {
  constexpr std::array<std::uint64_t, 19> words{
      fixture::immediate(8, outer_fixture_turns),
      0x0c000200000c, // DO two complete inner turns
      0xb60400000000, // R4 = PM(0,I11)
      0x248c94800000, // R6 = DM(I2,M2), R9 = PM(I10,M10)
      0xb40500000000, // R5 = PM(0,I10), including after the final wrap
      0x013e00114000, // MRF = 0
      0x013e00411100, // MR1F = R1
      0x013e001bc004, // MRF = MRF + R0 * R4 (SSF)
      0x013e001bc005, // MRF = MRF + R0 * R5 (SSF)
      0x013e00119700, // R7 = RND MRF (SF)
      0x013e00109300, // R3 = SAT MRF (SF)
      0,
      0,
      0,
      0xa30300000000, // DM(0,I1) = R3
      0x013e0002a880, // R8 = R8 - 1
      0x160100000001, // MODIFY(I1,1)
      0x072000fffff0, // IF NE JUMP to DO
      0x008000000000, // IDLE
  };
  constexpr std::array<std::uint64_t, 7> rounded_chain{
      0x013e00119400, // R4 = RND MRF (SF), replacing the first PM operand
      0x013e00116000, // MRB = 0
      0x013e00415200, // MR1B = R2
      0x013e001be004, // MRB = MRB + R0 * R4 (SSF)
      0x013e001be005, // MRB = MRB + R0 * R5 (SSF)
      0x013e0011b700, // R7 = RND MRB (SF)
      0x013e0010b300, // R3 = SAT MRB (SF)
  };
  auto encoded = words;
  constexpr unsigned first_mac = 7;
  if (rounded_operand) { std::ranges::copy(rounded_chain, encoded.begin() + first_mac); }
  fixture::Program program(encoded);
  auto &layout = program.code.variants.front().layout;
  layout.ordinary_regions = true;
  layout.regions.push_back(fixture::normal_region(0, fixture::word_count, outer_fixture_dm));
  auto coefficients = fixture::normal_region(0, fixture::word_count, outer_fixture_pm);
  coefficients.space = sharc::MemorySpace::program;
  coefficients.writable = false;
  layout.regions.push_back(coefficients);
  return program;
}

struct FractionalOuterCase {
  std::uint32_t sample{}, seed{}, tap1{}, tap2{};
  sharc::Accumulator accumulator{};
  std::uint32_t rounded{}, saturated{}, astat{}, stky{};
  bool background{};
};

std::byte *fractional_word(const fixture::Mapping &map, unsigned address) {
  return map.bytes().data() + (std::size_t{address} * sizeof(std::uint32_t));
}

void check_fractional_outer(sharc::Core &core,
                            const FractionalOuterCase &row,
                            const fixture::Mapping &dm) {
  constexpr unsigned raw_shift = 8;
  constexpr unsigned multiplier_status = 0x3c0;
  constexpr unsigned multiplier_sticky = 1U << 6;
  const auto &state = core.state();
  const auto &pe = state.registers.pe[0];
  check(pe.multiplier[unsigned{row.background}] == row.accumulator &&
            pe.data[0][7] == (std::uint64_t{row.rounded} << raw_shift) &&
            (pe.astat & multiplier_status) == row.astat &&
            (pe.stky & multiplier_sticky) == row.stky,
        "Fractional accumulator, rounding or multiplier flags differ");
  for (unsigned sample = 0; sample < outer_fixture_turns; ++sample) {
    check(fixture::get_word(fractional_word(dm, fractional_output + sample)) == row.saturated,
          "Saturated output differs");
  }
}

void run_fractional_outer(const FractionalOuterCase &row,
                          const sharc::Memory &memory,
                          const sharc::NativeImage &image,
                          const fixture::Mapping &dm,
                          const fixture::Mapping &pm) {
  constexpr unsigned raw_shift = 8;
  fixture::put_word(fractional_word(pm, fractional_coefficients), row.tap2);
  fixture::put_word(fractional_word(pm, fractional_coefficients + 1), row.tap2);
  fixture::put_word(fractional_word(pm, fractional_coefficients + 2), row.tap1);
  sharc::Registers initial;
  initial.pc = fixture::code_address;
  initial.mode1 = fractional_outer_mode;
  initial.pe[0].data[0][0] = std::uint64_t{row.sample} << raw_shift;
  initial.pe[0].data[0][1] = std::uint64_t{row.seed} << raw_shift;
  constexpr std::uint32_t maximum_seed = 0x7fffffff;
  initial.pe[0].data[0][2] = std::uint64_t{maximum_seed} << raw_shift;
  initial.dag[0][1].index = fractional_output;
  constexpr auto input = fractional_output - 2;
  initial.dag[0][2] = {.index = input, .modifier = 1, .length = 2, .base = input};
  initial.dag[0][10] = {.index = fractional_coefficients,
                        .modifier = 1,
                        .length = 2,
                        .base = fractional_coefficients};
  initial.dag[0][11].index = fractional_coefficients + 2;
  constexpr sharc::Accumulator inactive{.low = 0x10203040, .middle = 0x50607080, .high = 0xabcd};
  initial.pe[1].multiplier[0] = inactive;
  sharc::Core core(memory);
  fixture::install(core, image, initial);
  const auto before = core.save();
  const auto result = core.run(fractional_outer_steps);
  check(fixture::completed(result, fractional_outer_steps, fractional_outer_clocks),
        "Fractional outer grant changed guest progress: " +
            std::to_string(result.progress.instructions) + " instructions, " +
            std::to_string(result.progress.base_cycles) + " clocks, " + result.fault.detail);
  check_fractional_outer(core, row, dm);
  const auto full = core.state();
  check(full.registers.pe[1] == initial.pe[1], "The scalar grant modified the inactive PE");
  core.restore(before);
  constexpr std::uint32_t guard = 0x92618473;
  for (unsigned sample = 0; sample < outer_fixture_turns; ++sample) {
    fixture::put_word(fractional_word(dm, fractional_output + sample), guard);
  }
  for (unsigned step = 0; step < fractional_outer_steps; ++step) {
    const auto issued = core.run(1);
    check(!issued.has_fault && issued.progress.instructions == 1, "Scalar fractional turn failed");
  }
  check(core.state() == full, "Fractional grant differs from single-instruction issue");
  check_fractional_outer(core, row, dm);
}

void outer_fractional_range() {
  constexpr std::uint32_t max = 0x7fffffff;
  constexpr std::uint32_t min = 0x80000000;
  constexpr std::uint32_t negative_half = 0xc0000000;
  constexpr std::uint32_t half = 0x40000000;
  constexpr std::uint32_t negative = 1U << 6;
  constexpr std::uint32_t underflow = 1U << 8;
  constexpr std::uint32_t overflow_latch = 1U << 6;
  constexpr std::array rows{
      FractionalOuterCase{.sample = min,
                          .seed = max,
                          .tap1 = negative_half,
                          .tap2 = negative_half,
                          .accumulator = {.middle = 0xffffffff},
                          .rounded = 0xffffffff,
                          .saturated = max,
                          .stky = overflow_latch},
      FractionalOuterCase{.sample = min,
                          .seed = min,
                          .tap1 = half,
                          .tap2 = half,
                          .accumulator = {.high = 0xffff},
                          .saturated = min,
                          .astat = negative,
                          .stky = overflow_latch},
      FractionalOuterCase{.sample = min,
                          .seed = max,
                          .tap1 = negative_half - 1,
                          .tap2 = negative_half,
                          .accumulator = {.high = 1},
                          .saturated = max,
                          .stky = overflow_latch},
      FractionalOuterCase{
          .sample = 1, .tap1 = half, .accumulator = {.low = min}, .astat = underflow},
      FractionalOuterCase{.sample = 1,
                          .seed = 1,
                          .tap1 = half,
                          .accumulator = {.low = min, .middle = 1},
                          .rounded = 2,
                          .saturated = 1},
      FractionalOuterCase{.sample = 0xffffffff,
                          .tap1 = 1,
                          .accumulator = {.low = 0xfffffffe, .middle = 0xffffffff, .high = 0xffff},
                          .saturated = 0xffffffff,
                          .astat = negative | underflow},
  };
  const fixture::Mapping dm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  const fixture::Mapping pm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  constexpr FractionalOuterCase rounded_operand{.sample = min,
                                                .seed = min,
                                                .tap2 = 0xffffffff,
                                                .accumulator = {.high = 1},
                                                .saturated = max,
                                                .stky = overflow_latch,
                                                .background = true};
  for (const bool replaced : {false, true}) {
    auto program = fractional_outer_program(replaced);
    auto memory = program.memory(outer_fixture_dm, dm.bytes());
    memory.regions.push_back(
        {.storage_id = outer_fixture_pm, .bytes = pm.bytes(), .generation = 1});
    const auto image = sharc::Core::compile(
        program.code, {.callbacks = {}, .mode1_context = fractional_outer_mode});
    const auto cases = replaced ? std::span(&rounded_operand, std::size_t{1}) : std::span(rows);
    for (const auto &row : cases) { run_fractional_outer(row, memory, image, dm, pm); }
  }
}

constexpr unsigned short_outer_taps = 8;
constexpr unsigned short_outer_turns = 3;
constexpr unsigned short_outer_instructions = 19;
constexpr unsigned short_outer_redirect = 3;
constexpr unsigned short_outer_first = 1 + short_outer_instructions;
constexpr unsigned short_outer_first_clocks = short_outer_first + 1 + short_outer_redirect;
constexpr unsigned short_outer_total = 2 + (short_outer_turns * short_outer_instructions);
constexpr unsigned short_outer_clocks =
    short_outer_total + short_outer_turns + ((short_outer_turns - 1) * short_outer_redirect);
constexpr std::uint32_t short_outer_input = 0x90000;
constexpr std::uint32_t short_outer_output = 0xa0000;
constexpr std::uint32_t short_outer_coefficients = 0xd0000;
constexpr auto short_outer_mode = fractional_outer_mode | (1U << 12);

fixture::Program short_outer_mac_program() {
  constexpr std::array<std::uint64_t, 15> words{
      fixture::immediate(7, short_outer_turns),
      0x713e09000000, // I2 = I0
      0x160000000001, // MODIFY(I0,1)
      0x013e00114000, // MRF = 0
      0x248092000000, // R0 = DM(I2,M2), R4 = PM(I10,M10)
      0x0c0007000001, // DO seven body packets
      0x2480921bc004, // MRF = MRF + R0 * R4 (SSF), with both next operands
      0x013e001bc004, // MRF = MRF + R0 * R4 (SSF)
      0x013e0011d000, // MRF = RND MRF (SF)
      0x013e00109300, // R3 = SAT MRF (SF)
      0xa30300000000, // DM(0,I1) = R3
      0x013e0002a770, // R7 = R7 - 1
      0x160100000001, // MODIFY(I1,1)
      0x072000fffff4, // IF NE JUMP to I2 = I0
      0x008000000000, // IDLE
  };
  fixture::Program program(words);
  constexpr std::uint64_t rti = 0x0b3e00000000;
  program.add_span(outer_fixture_irq.vector, std::array{rti});
  auto &variant = program.code.variants.front();
  variant.interrupt_vectors.push_back(outer_fixture_irq);
  variant.layout.ordinary_regions = true;
  variant.layout.regions.push_back(
      fixture::normal_region(0, fixture::word_count, outer_fixture_dm));
  auto coefficients = fixture::normal_region(0, fixture::word_count, outer_fixture_pm);
  coefficients.space = sharc::MemorySpace::program;
  coefficients.writable = false;
  variant.layout.regions.push_back(coefficients);
  return program;
}

void fill_short_outer_coefficients(const fixture::Mapping &pm, std::uint32_t value) {
  for (unsigned tap = 0; tap < short_outer_taps; ++tap) {
    fixture::put_word(fractional_word(pm, short_outer_coefficients + tap), value);
  }
}

sharc::Registers short_outer_registers() {
  sharc::Registers state;
  state.pc = fixture::code_address;
  state.mode1 = short_outer_mode;
  state.imask = 1U << outer_fixture_irq.source;
  state.dag[0][0].index = short_outer_input + short_outer_taps - 1;
  state.dag[0][1].index = short_outer_output;
  state.dag[0][2].modifier = std::numeric_limits<std::uint32_t>::max();
  state.dag[0][10] = {.index = short_outer_coefficients,
                      .modifier = 1,
                      .length = short_outer_taps,
                      .base = short_outer_coefficients};
  constexpr sharc::Accumulator inactive{.low = 0x10203040, .middle = 0x50607080, .high = 0xabcd};
  state.pe[1].multiplier[0] = inactive;
  return state;
}

void short_outer_mac() {
  constexpr std::uint32_t half = 0x40000000;
  constexpr std::uint32_t coefficient = 0x04000000;
  constexpr std::uint32_t expected = 0x10000000;
  constexpr std::uint32_t maximum = 0x7fffffff;
  constexpr unsigned irq_pc = fixture::code_address + 1;
  constexpr auto remaining = short_outer_total - short_outer_first;
  constexpr auto remaining_clocks = short_outer_clocks - short_outer_first_clocks;
  auto program = short_outer_mac_program();
  const fixture::Mapping dm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  const fixture::Mapping pm(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  for (unsigned word = 0; word < short_outer_taps + short_outer_turns - 1; ++word) {
    fixture::put_word(fractional_word(dm, short_outer_input + word), half);
  }
  fill_short_outer_coefficients(pm, coefficient);
  auto memory = program.memory(outer_fixture_dm, dm.bytes());
  memory.regions.push_back({.storage_id = outer_fixture_pm, .bytes = pm.bytes(), .generation = 1});
  const auto image =
      sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = short_outer_mode});
  sharc::Core core(memory);
  const auto initial = short_outer_registers();
  fixture::install(core, image, initial);
  const auto start = core.save();
  check(fixture::completed(core.run(short_outer_total), short_outer_total, short_outer_clocks),
        "Short outer MAC changed instruction or clock totals");
  const auto end = core.state();
  check(end.registers.pe[1] == initial.pe[1], "The scalar MAC modified the inactive PE");
  for (unsigned sample = 0; sample < short_outer_turns; ++sample) {
    check(fixture::get_word(fractional_word(dm, short_outer_output + sample)) == expected,
          "The short outer MAC produced an incorrect Q31 output");
  }
  core.restore(start);
  for (unsigned step = 0; step < short_outer_total; ++step) {
    const auto result = core.run(1);
    check(!result.has_fault && result.progress.instructions == 1, "Scalar short MAC issue failed");
  }
  check(core.state() == end, "Short outer MAC disagrees with scalar register and clock state");
  core.restore(start);
  check(fixture::completed(core.run_until(short_outer_first_clocks),
                           short_outer_first,
                           short_outer_first_clocks) &&
            core.registers().pc == irq_pc && core.interrupt_ready(outer_fixture_irq),
        "The short outer MAC missed the first IRQ boundary");
  const auto boundary = core.save();
  core.interrupt(outer_fixture_irq);
  check(!core.run(1).has_fault && core.registers().pc == irq_pc,
        "Short outer MAC IRQ did not return to the original PC");
  core.restore(boundary);
  fill_short_outer_coefficients(pm, maximum);
  check(fixture::completed(core.run(remaining), remaining, remaining_clocks),
        "The wide path after the owner coefficient update changed guest progress");
  for (unsigned sample = 0; sample < short_outer_turns; ++sample) {
    const auto output = sample == 0 ? expected : maximum;
    check(fixture::get_word(fractional_word(dm, short_outer_output + sample)) == output,
          "The next native run did not observe the new coefficient words");
  }
}

void additional_sequencer_cases() {
  short_outer_mac();
  outer_counted_ring(false);
  outer_counted_ring(true);
  outer_fractional_range();
  cache_invalidation();
  cache_rejects_program_follower();
  cache_mode_transfers();
  cache_freeze_transfers();
  cache_freeze_ureg_transfers();
  cache_observes_grouped_parallel_reads();
  cache_observes_grouped_parallel_reads(true);
  linear_dag_parallel_loop_grants();
  counted_turn_index_updates();
  counted_fractional_reduction(ReductionCase::narrow);
  counted_fractional_reduction(ReductionCase::initial_overflow);
  counted_fractional_reduction(ReductionCase::buffered_overflow);
  for (const auto length : {2U, 3U, 8U}) { counted_terminal_fetch_prefix(length); }
}

constexpr auto parallel_return_entry = fixture::code_address;
constexpr auto parallel_return_target = parallel_return_entry + 4;
constexpr unsigned parallel_return_simd = 1U << 21;
constexpr std::uint64_t conditional_rts = 0x0a0000000000;
constexpr std::uint64_t rts_else_compute = std::uint64_t{1} << 25;
constexpr std::uint64_t rts_delayed = std::uint64_t{1} << 26;

sharc::Registers parallel_return_registers(unsigned row, const fixture::ReturnCompute &arith) {
  sharc::Registers regs;
  regs.pc = parallel_return_entry;
  regs.pc_stack[0] = parallel_return_target;
  regs.pc_stack_pointer = 1;
  regs.mode1 = (row & 4) != 0 ? parallel_return_simd : 0;
  regs.pe[0].astat = (row & 1) != 0 ? arith.flag : 0;
  regs.pe[1].astat = (row & 2) != 0 ? arith.flag : 0;
  for (auto &pe : regs.pe) { std::ranges::copy(arith.input, pe.data[0].begin()); }
  return regs;
}

void verify_parallel_rts(sharc::Core &core,
                         unsigned row,
                         bool otherwise,
                         bool slots,
                         const fixture::ReturnCompute &arith) {
  const auto start = parallel_return_registers(row, arith);
  const bool dual = start.mode1 == parallel_return_simd;
  const bool x = (row & 1) != 0;
  const bool y = (row & 2) != 0;
  const bool taken = x && (!dual || y);
  core.set_registers(start);
  const auto before = core.save();
  const auto result = core.run(1);
  fixture::check(fixture::completed(result, 1, taken && !slots ? 4 : 1),
                 "RTS retired with an incorrect prefix or cycle count");
  const auto state = core.registers();
  fixture::check(state.pc ==
                         (taken && !slots ? parallel_return_target : parallel_return_entry + 1) &&
                     state.pc_stack_pointer == (taken ? 0U : 1U),
                 "RTS used compute flags or changed the untaken PC stack");
  for (unsigned int lane = 0; lane < (dual ? 2U : 1U); ++lane) {
    const bool predicate = lane == 0 ? x : y;
    const bool selected = otherwise ? !predicate : !dual || predicate;
    const auto expected = selected ? std::array{arith.result, arith.difference}
                                   : std::array{arith.input[0], std::uint64_t{0}};
    const auto &registers = state.pe[lane].data[0];
    fixture::check(std::array{registers[0], registers[3]} == expected,
                   "RTS selected the wrong lane for the compute results");
    fixture::check((state.pe[lane].astat & arith.flag) == (selected || !predicate ? 0 : arith.flag),
                   "RTS computed with the wrong old status flag");
  }
  core.restore(before);
  fixture::check(!core.run(1).has_fault && core.registers() == state,
                 "RTS parallel effects changed on replay");
  if (slots && taken) {
    const auto pending = core.save();
    fixture::check(fixture::completed(core.run(2), 2, 3) &&
                       core.registers().pc == parallel_return_target,
                   "parallel RTS lost its delayed return target");
    const auto returned = core.registers();
    core.restore(pending);
    fixture::check(fixture::completed(core.run(2), 2, 3) && core.registers() == returned,
                   "parallel RTS lost its pending transfer on replay");
  }
}

void parallel_rts(bool otherwise, bool slots, const fixture::ReturnCompute &arith) {
  const auto word = conditional_rts | arith.predicate | arith.compute |
                    (otherwise ? rts_else_compute : 0) | (slots ? rts_delayed : 0);
  const std::array words{
      word, std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0}};
  fixture::Program program(words);
  program.code.variants.front().entries.push_back(parallel_return_target);
  for (const auto mode : fixture::numeric_modes) {
    const auto image = sharc::Core::compile(
        program.code,
        {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, parallel_return_simd}});
    sharc::Core core(program.memory(), mode);
    fixture::install(core, image, parallel_return_registers(0, arith));
    for (unsigned int row = 0; row < 8; ++row) {
      verify_parallel_rts(core, row, otherwise, slots, arith);
    }
    auto invalid = parallel_return_registers(1, arith);
    invalid.pc_stack_pointer = 0;
    core.set_registers(invalid);
    const auto before = core.registers();
    const auto refusal = core.run(1);
    fixture::check(refusal.has_fault && refusal.progress.instructions == 0 &&
                       core.registers().pe[0].data == before.pe[0].data &&
                       core.registers().pc == parallel_return_entry,
                   "empty-stack RTS published parallel compute before faulting");
  }
}

void visa_parallel_rts(bool delayed_return, const fixture::ReturnCompute &arith) {
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint32_t first_slot = visa + 3;
  constexpr std::uint32_t second_slot = first_slot + 1;
  constexpr unsigned int marker_register = 3;
  constexpr unsigned int register_shift = 8;
  constexpr std::uint16_t marker = 0x1234;
  const std::array words{
      jump | visa, std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{0}};
  const std::uint16_t modifier = delayed_return ? 0x0400 : 0;
  const std::array<std::uint16_t, 7> parcels{
      static_cast<std::uint16_t>((conditional_rts | arith.predicate) >> 32),
      static_cast<std::uint16_t>(modifier | (arith.compute >> 16)),
      static_cast<std::uint16_t>(arith.compute),
      0x0001,
      0x0f83,
      marker,
      0x0001};
  fixture::Program program(words);
  program.code.variants.front().entries.push_back(parallel_return_target);
  add_visa_code(program, visa, parcels);
  const auto image = sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = 0});
  sharc::Core core(program.memory());
  fixture::install(core, image, parallel_return_registers(1, arith));
  check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
        "Classic jump missed the full-width VISA return");
  check(fixture::completed(core.run(1), 1, delayed_return ? 1 : 4) &&
            core.registers().pc == (delayed_return ? first_slot : parallel_return_target) &&
            core.registers().pe[0].data[0][0] == arith.result &&
            core.registers().pe[0].data[0][3] == arith.difference &&
            core.registers().pc_stack_pointer == 0,
        "VISA return did not compute and pop at the instruction boundary");
  if (!delayed_return) { return; }
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == second_slot,
        "VISA return did not reach the wide delay slot from the short slot");
  const auto between = core.save();
  check(fixture::completed(core.run(1), 1, 2) && core.registers().pc == parallel_return_target &&
            core.registers().pe[0].data[0][marker_register] ==
                (std::uint64_t{marker} << register_shift),
        "VISA return did not retire its wide slot before entering Classic code");
  const auto returned = core.state();
  core.restore(between);
  check(fixture::completed(core.run(1), 1, 2) && core.state() == returned,
        "VISA return lost its Classic continuation on replay");
}

void cjump_boundaries(bool relative) {
  constexpr std::uint64_t cjump = 0x180400000000;
  constexpr std::uint64_t enter_visa = 0x063e00000000;
  constexpr std::uint64_t read_i7 = 0x717f80000000;
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::uint32_t isa = fixture::code_address;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint32_t old_frame = 0x90340;
  constexpr std::uint32_t old_stack = 0x92080;
  constexpr std::uint64_t other_lane = 0x1234567800;

  const auto entry = relative ? visa : isa;
  const auto width = relative ? 3U : 1U;
  const auto target = entry + (relative ? 8 : 4);
  const std::array<std::uint64_t, 5> words{
      relative ? enter_visa | visa : cjump | target, relative ? 0 : read_i7, 0, 0, 0};
  fixture::Program program(words);
  if (relative) {
    constexpr std::array<std::uint16_t, 9> parcels{0x1844, 0, 8, 0x717f, 0x8000, 0, 1, 1, 1};
    add_visa_code(program, visa, parcels);
  }
  for (const auto numeric : fixture::numeric_modes) {
    const auto image = sharc::Core::compile(
        program.code, {.mode = numeric, .callbacks = {}, .mode1_contexts = std::vector{0U, simd}});
    for (const auto context : {0U, simd}) {
      sharc::Core core(program.memory(), numeric);
      static_cast<void>(core.install(image, fixture::Program::variant_id));
      core.reset(isa);
      auto state = core.registers();
      state.mode1 = context;
      state.dag[0][6].index = old_frame;
      state.dag[0][7].index = old_stack;
      state.pe[1].data[0][2] = other_lane;
      core.set_registers(state);
      if (relative) {
        check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
              "entry from ISA into the relative CJUMP fixture");
      }
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == entry + width &&
                core.registers().dag[0][6].index == old_stack &&
                core.registers().dag[0][7].index == old_stack &&
                core.registers().pe[0].data[0][2] == (std::uint64_t{old_frame} << 8) &&
                core.registers().pe[1].data[0][2] ==
                    (context == simd ? std::uint64_t{old_frame} << 8 : other_lane) &&
                core.registers().pc_stack_pointer == 0,
            "CJUMP must preserve the old frame register and enter the first slot");
      check(fixture::completed(core.run(1), 1, 3) && core.registers().pc == entry + 2 * width &&
                core.registers().pe[0].data[0][0] == (std::uint64_t{old_stack} << 8),
            "CJUMP must interlock a direct I7 source in the first delay slot");
      const auto delayed = core.save();
      check(!core.run(1).has_fault && core.registers().pc == target,
            "CJUMP must enter its originally encoded target after both delay slots");
      const auto expected = core.state();
      core.restore(delayed);
      static_cast<void>(core.run(1));
      check(core.state() == expected, "CJUMP lost its delayed target on snapshot replay");
    }
  }
}

void visa_control_flow() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t visa = 0x120031;
  constexpr std::uint32_t routine = 0x120099;
  constexpr std::uint32_t return_pc = visa + 3;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint32_t call_tag = 1U << 24;
  constexpr std::uint32_t short_counted_frame = 0x4f000000;
  constexpr unsigned body_instructions = 4;
  const std::array words{jump | visa, fixture::immediate(1, final_marker)};
  fixture::Program program(words);
  const auto first_parcel = program.bytes.size();
  constexpr std::array<std::uint16_t, 7> caller{
      0x06be, 0x0012, 0x0099, 0x0001, 0x063e, 0x0000, base + 1};
  constexpr std::array<std::uint16_t, 7> callee{
      0x0c00, 0x0400, 0x0003, 0x0000, 0x0000, 0x0000, 0x0abe};
  add_visa_code(program, visa, caller);
  add_visa_code(program, routine, callee);
  const auto image = fixture::compile(program.code, sharc::ExecutionMode::strict);
  sharc::Core core(program.memory());
  core.reset(base);
  program.bytes[first_parcel] ^= std::byte{1};
  fixture::throws<sharc::PreparationError>(
      [&] { (void)core.install(image, fixture::Program::variant_id); },
      "mismatched VISA instruction parcel accepted");
  program.bytes[first_parcel] ^= std::byte{1};
  (void)core.install(image, fixture::Program::variant_id);
  const auto initial = core.save();
  check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa &&
            core.state().instruction_set == sharc::InstructionSet::visa,
        "classic JUMP did not select the declared VISA entry");
  check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == routine &&
            core.registers().pc_stack[0] == (return_pc | call_tag),
        "VISA CALL did not push its short-word successor");
  check(!core.run(1).has_fault && core.registers().pc == routine + 3 &&
            core.registers().loop_address_stack[0] == (short_counted_frame | (routine + 3)),
        "VISA DO did not use its native-width body and short-word PC");
  check(!core.run(body_instructions).has_fault && core.registers().pc == routine + 6 &&
            core.registers().loop_address_depth == 0 && core.registers().pc_stack_pointer == 1,
        "VISA single-instruction loop did not retire the exact count");
  check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == return_pc &&
            core.registers().pc_stack_pointer == 0,
        "compact VISA RTS did not return to the short-word address");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == return_pc + 1 &&
            fixture::completed(core.run(1), 1, 4) && core.registers().pc == base + 1 &&
            core.state().instruction_set == sharc::InstructionSet::isa,
        "compact NOP or VISA-to-classic jump used the wrong PC units");
  check(fixture::completed(core.run(1), 1, 1) &&
            core.registers().pe[0].data[0][1] == (final_marker << 8),
        "classic successor did not run after the mixed-width calls");
  const auto complete = core.state();
  core.restore(initial);
  constexpr unsigned instructions = 11;
  check(core.run(instructions).progress.instructions == instructions && core.state() == complete,
        "grouped VISA execution changed the mixed-width result");
}

void finish_loop_return_delay(sharc::Core &core,
                              std::uint32_t first_slot,
                              sharc::InstructionSet callee_set) {
  constexpr std::uint64_t raw_one = 1U << 8;
  check(core.registers().pc == first_slot && core.state().instruction_set == callee_set &&
            core.registers().pe[0].data[0][6] == 0 && fixture::completed(core.run(1), 1, 1) &&
            core.registers().pc == first_slot + 1,
        "RTS (DB, LR) did not reach its second delay slot before resuming the loop");
  const auto between = core.save();
  check(fixture::completed(core.run(1), 1, 2) && core.registers().pe[0].data[0][6] == raw_one,
        "RTS (DB, LR) did not retire the second slot before the loop reentry");
  const auto resumed = core.state();
  core.restore(between);
  check(fixture::completed(core.run(1), 1, 2) && core.state() == resumed,
        "RTS (DB, LR) lost the delay and loop state on replay");
}

struct LoopReturnArithmetic {
  std::uint64_t compute;
  std::uint64_t operand;
  std::uint64_t first_result;
  std::uint64_t final_result;
};

void loop_reentry_return(sharc::InstructionSet callee_set,
                         const LoopReturnArithmetic &arithmetic,
                         bool delayed_return,
                         sharc::ExecutionMode mode) {
  constexpr auto base = fixture::code_address;
  const bool visa = callee_set == sharc::InstructionSet::visa;
  const std::uint32_t routine = visa ? 0x120820 : base + 16;
  constexpr auto continuation = base + 3;
  constexpr auto endpoint = base + 5;
  constexpr std::uint32_t call_tag = 1U << 24;
  constexpr std::uint32_t sequencer_tag = 1U << 25;
  constexpr std::uint64_t do_twice = 0x0c0002000005;
  constexpr std::uint64_t call = 0x06be00000000;
  constexpr std::uint64_t compact_rts_lr = 0x0abf00000000;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t full_rts_lr = 0x0a3e01000000;
  const auto computed_rts_lr =
      full_rts_lr | arithmetic.compute | (delayed_return ? rts_delayed : 0);
  const auto slot_marker = fixture::add(6, 6, 1);
  constexpr std::uint64_t raw_one = 1U << 8;
  fixture::Program program(std::array{do_twice,
                                      fixture::add(4, 4, 1),
                                      call | routine,
                                      std::uint64_t{},
                                      std::uint64_t{},
                                      fixture::add(0, 0, 1),
                                      idle});
  const auto increment = fixture::add(3, 3, 1);
  if (visa) {
    sharc::CodeSpan callee;
    fixture::append(callee, increment);
    const bool compact = arithmetic.compute == 0;
    fixture::append(callee,
                    compact ? compact_rts_lr : computed_rts_lr,
                    compact ? fixture::Width::short_word : fixture::Width::full_word);
    if (delayed_return) {
      fixture::append(callee, compact_nop, fixture::Width::short_word);
      fixture::append(callee, slot_marker);
    }
    add_visa_code(program, routine, callee.parcels);
  } else if (delayed_return) {
    program.add_span(routine, std::array{increment, computed_rts_lr, std::uint64_t{}, slot_marker});
  } else {
    program.add_span(routine, std::array{increment, computed_rts_lr});
  }
  const auto image =
      sharc::Core::compile(program.code, {.mode = mode, .callbacks = {}, .mode1_context = 0});
  sharc::Core core(program.memory(), mode);
  sharc::Registers initial;
  initial.pc = base;
  initial.pe[0].data[0][1] = raw_one;
  initial.pe[0].data[0][2] = arithmetic.operand;
  fixture::install(core, image, initial);
  constexpr unsigned first_call = 3;
  check(core.run(first_call).progress.instructions == first_call &&
            core.state().instruction_set == callee_set && core.registers().pc == routine &&
            core.registers().pc_stack[1] == (call_tag | continuation),
        "classic DO did not enter its declared loop callee");
  const auto pending = core.save();
  check(core.run(2).progress.instructions == 2 &&
            core.registers().pe[0].data[0][5] == arithmetic.first_result,
        "RTS (LR) did not publish the parallel arithmetic with the return");
  if (delayed_return) { finish_loop_return_delay(core, routine + (visa ? 6 : 2), callee_set); }
  check(core.registers().pc == continuation &&
            core.state().instruction_set == sharc::InstructionSet::isa &&
            core.registers().loop_counter_stack[0] == 1,
        "RTS (LR) lost the previously sampled classic loop count");
  check(core.run(5).progress.instructions == 5 && core.registers().pc == routine &&
            core.registers().pc_stack[0] == (sequencer_tag | call_tag | continuation),
        "steady classic DO did not pass its termination tag to the return");
  const unsigned return_and_tail = delayed_return ? 7 : 5;
  check(core.run(return_and_tail).progress.instructions == return_and_tail &&
            core.registers().pc == endpoint + 1 && core.registers().pc_stack_pointer == 0 &&
            core.registers().loop_address_depth == 0 && core.registers().loop_counter_depth == 0 &&
            core.registers().pe[0].data[0][0] == 2 * raw_one &&
            core.registers().pe[0].data[0][3] == 2 * raw_one &&
            core.registers().pe[0].data[0][4] == 2 * raw_one &&
            core.registers().pe[0].data[0][5] == arithmetic.final_result &&
            core.registers().pe[0].data[0][6] == (delayed_return ? 2 * raw_one : 0),
        "RTS (LR) repeated or skipped a classic iteration or its callee");
  const auto completed = core.state();
  core.restore(pending);
  const unsigned replay_instructions = delayed_return ? 16 : 12;
  check(core.run(replay_instructions).progress.instructions == replay_instructions &&
            core.state() == completed,
        "RTS (LR) replay lost classic loop continuation state");
}

void loop_reentry_returns() {
  constexpr LoopReturnArithmetic compact{};
  constexpr LoopReturnArithmetic fixed{
      .compute = 0x1551, .operand = 0, .first_result = 0x100, .final_result = 0x200};
  // F5 = F5 + F2 with 2.25 plus one 40-bit unit in the last place.
  constexpr LoopReturnArithmetic floating{.compute = 0x81552,
                                          .operand = 0x4010000001,
                                          .first_result = 0x4010000001,
                                          .final_result = 0x4090000001};
  // R5 = LSHIFT R1 BY R2 with R1=1 and R2=2 on both loop passes.
  constexpr LoopReturnArithmetic shift{
      .compute = 0x200512, .operand = 0x200, .first_result = 0x400, .final_result = 0x400};
  // R5 = R1 * R2 (SSI) multiplies 1 by -3 on both loop passes.
  constexpr LoopReturnArithmetic product{.compute = 0x170512,
                                         .operand = 0xfffffffd00,
                                         .first_result = 0xfffffffd00,
                                         .final_result = 0xfffffffd00};
  // R5 = LEFTZ R1 counts the 31 zeros before R1's lowest bit.
  constexpr LoopReturnArithmetic leading{
      .compute = 0x288510, .operand = 0, .first_result = 0x1f00, .final_result = 0x1f00};
  // R5 = FDEP R1 BY R2 deposits the low four bits of R1 at bit 8.
  constexpr LoopReturnArithmetic deposit{
      .compute = 0x244512, .operand = 0x10800, .first_result = 0x10000, .final_result = 0x10000};
  constexpr LoopReturnArithmetic fast{.compute = floating.compute,
                                      .operand = floating.operand,
                                      .first_result = 0x4010000000,
                                      .final_result = 0x4090000000};
  loop_reentry_return(sharc::InstructionSet::visa, compact, false, sharc::ExecutionMode::strict);
  for (const auto mode : fixture::numeric_modes) {
    const auto &float_sum = mode == sharc::ExecutionMode::strict ? floating : fast;
    for (const bool delayed : {false, true}) {
      for (const auto &pattern : {fixed, float_sum, shift, product, leading, deposit}) {
        loop_reentry_return(sharc::InstructionSet::visa, pattern, delayed, mode);
        loop_reentry_return(sharc::InstructionSet::isa, pattern, delayed, mode);
      }
    }
  }
}

void visa_delayed_indirect_call(bool pin_predicated) {
  constexpr std::uint32_t caller = 0x120140;
  constexpr std::uint32_t target = 0x120211;
  constexpr auto first_slot = caller + 2;
  constexpr auto second_slot = caller + 4;
  constexpr auto continuation = caller + 7;
  constexpr std::uint32_t target_modifier = 3;
  constexpr std::uint32_t call_tag = 1U << 24;
  constexpr std::uint32_t az = 1;
  constexpr std::uint32_t flag0 = 1U;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr unsigned index = 10;
  constexpr unsigned modifier = 9;
  constexpr unsigned register_shift = 8;
  constexpr unsigned slot_index = 5;
  constexpr unsigned refill_cycles = 2;
  constexpr unsigned target_fetch_width = 3;
  constexpr unsigned return_cycles = 4;
  constexpr unsigned continuation_register = 3;
  constexpr unsigned target_register = 4;
  constexpr std::uint16_t first_value = 0x0123;
  constexpr std::uint16_t caller_value = 0x789a;
  constexpr std::uint16_t callee_value = 0x2345;
  constexpr std::uint32_t index_seed = 25;
  constexpr std::uint32_t index_result = 18;
  // IF EQ or IF FLAG0_IN CALL (M9,I10) (DB), then R1 = 0x123 and MODIFY(I5,-7).
  const std::uint16_t call = pin_predicated ? 0x0892 : 0x0880;
  const std::array<std::uint16_t, 9> caller_code{
      call, 0x8c3f, 0x0f81, first_value, 0x1605, 0xffff, 0xfff9, 0x0f83, caller_value};
  constexpr std::array<std::uint16_t, 3> target_code{0x0f84, callee_value, 0x0abe};
  fixture::Program program(std::array{std::uint64_t{0}});
  program.code.variants.front().entries = {caller, target};
  add_visa_code(program, caller, caller_code);
  add_visa_code(program, target, target_code);
  const auto image = sharc::Core::compile(
      program.code, {.callbacks = {}, .mode1_contexts = std::vector{0U, simd}});
  sharc::Core core(program.memory());
  (void)core.install(image, fixture::Program::variant_id);

  for (const auto mode1 : {0U, simd}) {
    core.reset(caller, sharc::InstructionSet::visa);
    sharc::Registers initial;
    initial.pc = caller;
    initial.mode1 = mode1;
    initial.pe[0].astat = pin_predicated ? 0U : az;
    initial.pe[1].astat = initial.pe[0].astat;
    initial.flags = pin_predicated ? flag0 : 0U;
    initial.dag[0][slot_index].index = index_seed;
    initial.dag[0][index].index = target + target_modifier;
    initial.dag[0][modifier].modifier = 0U - target_modifier;
    core.set_registers(initial);
    const auto before = core.save();
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == first_slot &&
              core.registers().daddr == continuation &&
              core.registers().faddr == target + target_fetch_width &&
              core.registers().pc_stack[0] == (continuation | call_tag),
          "delayed indirect VISA call did not latch its target and mixed-width return");
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == second_slot &&
              core.registers().daddr == target &&
              core.registers().faddr == target + 2 * target_fetch_width &&
              core.registers().pe[0].data[0][1] == (std::uint64_t{first_value} << register_shift) &&
              core.registers().dag[0][slot_index].index == index_seed,
          "the first VISA delay slot did not reach the second instruction boundary");
    const auto pending = core.save();
    check(fixture::completed(core.run(1), 1, refill_cycles) && core.registers().pc == target &&
              core.registers().dag[0][slot_index].index == index_result &&
              core.registers().dag[0][index] == initial.dag[0][index] &&
              core.registers().dag[0][modifier] == initial.dag[0][modifier],
          "the second VISA delay slot did not retire before the unmodified DAG target");
    const auto taken = core.state();
    core.restore(pending);
    check(fixture::completed(core.run(1), 1, refill_cycles) && core.state() == taken,
          "a VISA delayed transfer lost its second slot on snapshot replay");
    check(fixture::completed(core.run(1), 1, 1) &&
              core.registers().pe[0].data[0][target_register] ==
                  (std::uint64_t{callee_value} << register_shift) &&
              fixture::completed(core.run(1), 1, return_cycles) &&
              core.registers().pc == continuation && core.registers().pc_stack_pointer == 0 &&
              fixture::completed(core.run(1), 1, 1) &&
              core.registers().pe[0].data[0][continuation_register] ==
                  (std::uint64_t{caller_value} << register_shift),
          "RTS did not resume the mixed-width VISA call continuation");
    const auto complete = core.state();
    core.restore(before);
    constexpr unsigned instructions = 6;
    constexpr unsigned cycles = 10;
    check(fixture::completed(core.run(instructions), instructions, cycles) &&
              core.state() == complete,
          "grouped execution changed the mixed-width VISA call");

    // A low pin or an EQ predicate true only in X must leave the branch untaken.
    initial.pe[0].astat = pin_predicated || mode1 == simd ? az : 0U;
    initial.pe[1].astat = pin_predicated ? az : 0U;
    initial.flags = 0;
    core.set_registers(initial);
    constexpr unsigned prefix = 3;
    check(fixture::completed(core.run(prefix), prefix, prefix) &&
              core.registers().pc == continuation && core.registers().pc_stack_pointer == 0 &&
              core.registers().pe[0].data[0][1] == (std::uint64_t{first_value} << register_shift) &&
              core.registers().dag[0][slot_index].index == index_result,
          "a false Type 9b predicate suppressed a sequential slot or issued the call");
  }
}

void visa_relative_jump() {
  constexpr std::uint32_t target = 0x1203a0;
  constexpr std::uint32_t branch = target + 5;
  constexpr unsigned branch_cycles = 4;
  constexpr unsigned register_shift = 8;
  constexpr std::uint16_t marker = 0x2222;
  // The signed six-bit displacement for JUMP (PC,-5) is 0x3b.
  constexpr std::array<std::uint16_t, 7> code{0x0f81, marker, 0x0f80, 0, 0x0001, 0x093f, 0xd83f};
  fixture::Program program(std::array{std::uint64_t{0}});
  program.code.variants.front().entries = {branch};
  add_visa_code(program, target, code);
  const auto image = fixture::compile(program.code, sharc::ExecutionMode::strict);
  sharc::Core core(program.memory());
  core.reset(branch, sharc::InstructionSet::visa);
  (void)core.install(image, fixture::Program::variant_id);
  check(fixture::completed(core.run(1), 1, branch_cycles) && core.registers().pc == target &&
            fixture::completed(core.run(1), 1, 1) &&
            core.registers().pe[0].data[0][1] == (std::uint64_t{marker} << register_shift),
        "compact PC-relative branch did not sign-extend its short-word displacement");
}

enum class VisaDelayedDirect : std::uint8_t { equal_call, pin_call, pin_jump };

constexpr std::uint32_t delayed_visa_caller = 0x120d00;
constexpr std::uint32_t delayed_visa_callee = 0x120d40;
constexpr std::uint32_t delayed_visa_return = delayed_visa_caller + 6;
constexpr std::uint16_t delayed_visa_first_value = 0x0234;
constexpr std::uint16_t delayed_visa_slot_value = 0x0345;

void check_visa_delayed_direct_transfer(sharc::Core &core,
                                        const sharc::NativeImage &image,
                                        VisaDelayedDirect transfer,
                                        bool taken) {
  constexpr std::uint32_t call_tag = 1U << 24;
  constexpr std::uint32_t equal = 1;
  constexpr std::uint32_t pin = 1U << 4;
  constexpr auto output = pin << 1;
  constexpr std::uint64_t unit = 1U << 8;
  const bool calls = transfer != VisaDelayedDirect::pin_jump;
  const bool uses_pin = transfer != VisaDelayedDirect::equal_call;
  core.reset(delayed_visa_caller, sharc::InstructionSet::visa);
  auto initial = core.registers();
  initial.pe[0].astat = taken && !uses_pin ? equal : 0;
  if (uses_pin) {
    initial.flags = output | (taken ? pin : 0U);
    initial.flag_latches = taken ? 0U : pin;
  }
  fixture::install(core, image, initial);
  const bool saves_return = calls && taken;
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == delayed_visa_caller + 3 &&
            core.registers().pc_stack_pointer == static_cast<unsigned>(saves_return) &&
            (!saves_return || core.registers().pc_stack[0] == (call_tag | delayed_visa_return)),
        "Delayed VISA branch lost its predicate, first slot or tagged continuation");
  if (uses_pin) {
    auto feedback = core.registers();
    feedback.flags ^= pin;
    core.set_registers(feedback);
  }
  const auto first_slot = core.save();
  const auto slot_cycles = taken ? 3U : 2U;
  check(fixture::completed(core.run(2), 2, slot_cycles) &&
            core.registers().pc == (taken ? delayed_visa_callee : delayed_visa_return) &&
            core.registers().pe[0].data[0][1] == delayed_visa_first_value * unit,
        "Delayed VISA branch lost its old pin decision or caller slot order");
  const auto continued = core.state();
  core.restore(first_slot);
  check(fixture::completed(core.run(2), 2, slot_cycles) && core.state() == continued,
        "Delayed VISA branch changed its caller slots on snapshot replay");
  if (!saves_return) { return; }
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == delayed_visa_callee + 1 &&
            core.registers().pc_stack_pointer == 0 && core.registers().pe[0].data[0][2] == 0,
        "compact delayed RTS did not select its first slot");
  const auto pending = core.save();
  check(fixture::completed(core.run(2), 2, 3) && core.registers().pc == delayed_visa_return &&
            core.registers().pe[0].data[0][2] == delayed_visa_slot_value * unit,
        "compact delayed RTS lost the second slot or its return PC");
  const auto returned = core.state();
  core.restore(pending);
  check(fixture::completed(core.run(2), 2, 3) && core.state() == returned,
        "compact delayed RTS changed after restoring the issued return");
}

void visa_delayed_direct_call_and_return(VisaDelayedDirect transfer) {
  constexpr std::uint64_t branch = 0x060004000000 | delayed_visa_callee; // IF EQ JUMP (DB).
  constexpr std::uint64_t call = 1ULL << 39;
  constexpr std::uint64_t flag2_in = 0x001600000000;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t caller_first = 0x0f8102340000;
  constexpr std::uint64_t caller_marker = 0x0f8503450000;
  constexpr std::array<std::uint16_t, 4> target{0x0afe, 0x0001, 0x0f82, delayed_visa_slot_value};
  sharc::CodeSpan code;
  const bool calls = transfer != VisaDelayedDirect::pin_jump;
  const bool uses_pin = transfer != VisaDelayedDirect::equal_call;
  fixture::append(code, branch | (calls ? call : 0U) | (uses_pin ? flag2_in : 0U));
  fixture::append(code, caller_first, fixture::Width::wide_word);
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::append(code, caller_marker, fixture::Width::wide_word);
  fixture::Program program(std::array{std::uint64_t{0}});
  program.code.variants.front().entries = {delayed_visa_caller, delayed_visa_callee};
  add_visa_code(program, delayed_visa_caller, code.parcels);
  add_visa_code(program, delayed_visa_callee, target);
  const auto image = sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = 0});
  for (const bool taken : {false, true}) {
    sharc::Core core(program.memory());
    check_visa_delayed_direct_transfer(core, image, transfer, taken);
  }
}

struct VisaDelayedBranch {
  std::uint64_t word;
  bool saves_address{};
};

constexpr std::uint32_t visa_branch_target = 0x120d20;
constexpr std::uint32_t visa_branch_start = 0x120d40;
constexpr std::uint32_t visa_branch_after = visa_branch_start + 6;

fixture::Program visa_delayed_branch_program(std::uint64_t instruction) {
  constexpr std::uint64_t wide_and = 0x018400120000;  // R0 = R1 AND R2.
  constexpr std::uint64_t short_and = 0xcc1200000000; // R1 = R1 AND R2.
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint16_t compact_rts = 0x0abe;
  sharc::CodeSpan caller;
  fixture::append(caller, instruction);
  fixture::append(caller, wide_and, fixture::Width::wide_word);
  fixture::append(caller, short_and, fixture::Width::short_word);
  fixture::append(caller, compact_nop, fixture::Width::short_word);
  fixture::Program program(std::array{std::uint64_t{0}});
  program.code.variants.front().entries = {visa_branch_start, visa_branch_target};
  add_visa_code(program, visa_branch_start, caller.parcels);
  add_visa_code(program, visa_branch_target, std::array{compact_rts});
  return program;
}

struct VisaBranchConditions {
  bool x_equal, y_equal;
};

constexpr std::uint32_t visa_branch_simd = 1U << 21;

void check_visa_delayed_branch(fixture::Program &program,
                               const sharc::NativeImage &image,
                               sharc::ExecutionMode mode,
                               std::uint32_t context,
                               VisaBranchConditions condition,
                               bool call) {
  constexpr std::uint32_t equal = 1U;
  constexpr std::uint64_t unit = 1U << 8;
  constexpr std::uint32_t tag = 1U << 24;
  constexpr unsigned index = 8;
  constexpr std::uint32_t offset = 3;
  sharc::Core core(program.memory(), mode);
  core.reset(visa_branch_start, sharc::InstructionSet::visa);
  auto registers = core.registers();
  registers.mode1 = context;
  const auto x_result = condition.x_equal ? unit : 0;
  const auto y_result = condition.y_equal ? unit : 0;
  registers.pe[0].astat = condition.x_equal ? equal : 0;
  registers.pe[1].astat = condition.y_equal ? equal : 0;
  registers.pe[0].data[0][1] = 3 * unit;
  registers.pe[1].data[0][1] = 3 * unit;
  registers.dag[0][index].index = visa_branch_target + offset;
  registers.dag[0][index].modifier = 0U - offset;
  registers.pe[0].data[0][2] = x_result;
  registers.pe[1].data[0][2] = y_result;
  fixture::install(core, image, registers);
  const auto taken = condition.x_equal && (context == 0 || condition.y_equal);
  const auto saves_return = call && taken;
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa_branch_start + 3 &&
            core.registers().pc_stack_pointer == static_cast<unsigned>(saves_return) &&
            (!saves_return || core.registers().pc_stack[0] == (tag | visa_branch_after)),
        "Delayed VISA branch did not retain the issued predicate or continuation");
  const auto issued = core.save();
  const auto first = core.run(1);
  const auto first_state = core.registers();
  check(fixture::completed(first, 1, 1) && first_state.pc == visa_branch_start + 5 &&
            first_state.pe[0].data[0][0] == x_result &&
            (first_state.pe[0].astat & equal) == (condition.x_equal ? 0U : equal) &&
            first_state.pe[1].data[0][0] == (context == visa_branch_simd ? y_result : 0),
        "Two-parcel VISA delay slot did not update the selected lanes or flags");
  const auto second = core.run(1);
  const auto after = core.registers();
  check(fixture::completed(second, 1, taken ? 2 : 1) &&
            after.pc == (taken ? visa_branch_target : visa_branch_after) &&
            after.dag[0][index] == registers.dag[0][index] && after.pe[0].data[0][1] == x_result &&
            after.pe[1].data[0][1] == (context == visa_branch_simd ? y_result : 3 * unit),
        "Delayed VISA branch changed its issued destination after both slots");
  const auto continued = core.state();
  core.restore(issued);
  check(fixture::completed(core.run(2), 2, taken ? 3 : 2) && core.state() == continued,
        "Delayed VISA branch changed its slot effects after snapshot restore");
  if (saves_return) {
    check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa_branch_after &&
              core.registers().pc_stack_pointer == 0,
          "Compact RTS did not resume the full-width VISA call continuation");
  }
}

void visa_delayed_branches() {
  visa_delayed_direct_call_and_return(VisaDelayedDirect::equal_call);
  visa_delayed_direct_call_and_return(VisaDelayedDirect::pin_call);
  visa_delayed_direct_call_and_return(VisaDelayedDirect::pin_jump);
  constexpr std::array cases{
      VisaDelayedBranch{.word = 0x060004120d20}, // IF EQ JUMP 0x120d20 (DB).
      VisaDelayedBranch{.word = 0x070004ffffe0}, // IF EQ JUMP (PC,-32) (DB), Type 8a.
      VisaDelayedBranch{.word = 0x080004000000}, // IF EQ JUMP (M8,I8) (DB).
      VisaDelayedBranch{.word = 0x090104000000}, // IF EQ JUMP (PC,-32) (DB), Type 9a.
      VisaDelayedBranch{.word = 0x088004000000, .saves_address = true},
      VisaDelayedBranch{.word = 0x098104000000, .saves_address = true},
  };
  constexpr std::array conditions{
      VisaBranchConditions{.x_equal = false, .y_equal = false},
      VisaBranchConditions{.x_equal = false, .y_equal = true},
      VisaBranchConditions{.x_equal = true, .y_equal = false},
      VisaBranchConditions{.x_equal = true, .y_equal = true},
  };
  for (const auto &test : cases) {
    auto program = visa_delayed_branch_program(test.word);
    for (const auto mode : fixture::numeric_modes) {
      const auto image = sharc::Core::compile(
          program.code,
          {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, visa_branch_simd}});
      for (const auto context : {0U, visa_branch_simd}) {
        for (const auto condition : conditions) {
          check_visa_delayed_branch(program, image, mode, context, condition, test.saves_address);
        }
      }
    }
  }
}

struct UstatLoop {
  static constexpr unsigned body_words = 5;
  static constexpr auto isa_entry = fixture::code_address;
  static constexpr std::uint32_t visa_entry = 0x120600;
  static constexpr unsigned simd = 1U << 21;
  static constexpr std::uint64_t raw_unit = 1U << 8;

  static std::array<std::uint64_t, body_words + 2> code(unsigned reg, unsigned units) {
    // Programming Reference 2.4, Type 12a. UREG occupies bits 38:32.
    constexpr std::uint64_t opcode = 0x0d0000000000;
    constexpr unsigned source_shift = 32;
    return {opcode | (std::uint64_t{reg} << source_shift) | (std::uint64_t{body_words} * units),
            fixture::add(0, 0, 1),
            0,
            0,
            0,
            0,
            0};
  }
};

void verify_ustat_loop(fixture::Program &program,
                       unsigned source,
                       bool visa,
                       sharc::ExecutionMode mode,
                       unsigned context) {
  const auto image =
      sharc::Core::compile(program.code, {.mode = mode, .callbacks = {}, .mode1_context = context});
  sharc::Core core(program.memory(), mode);
  sharc::Registers initial;
  initial.pc = UstatLoop::isa_entry;
  initial.mode1 = context;
  initial.ustat = {2, 5, 3, 4};
  initial.pe[0].data[0][1] = UstatLoop::raw_unit;
  initial.pe[1].data[0][1] = 2 * UstatLoop::raw_unit;
  fixture::install(core, image, initial);
  const auto entry = visa ? UstatLoop::visa_entry : UstatLoop::isa_entry;
  const auto units = visa ? 3U : 1U;
  if (visa) {
    check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == entry,
          "USTAT loop did not reach its full-width VISA setup");
  }
  const auto count = initial.ustat[source];
  const auto head = entry + units;
  const auto end = entry + (UstatLoop::body_words * units);
  check(fixture::completed(core.run(1), 1, 1), "USTAT loop setup did not retire");
  const auto started = core.registers();
  constexpr std::uint32_t counted_frame = 0xef000000;
  check(started.ustat == initial.ustat && started.lcntr == count && started.pc == head &&
            started.loop_address_stack[0] == (counted_frame | end) &&
            started.loop_counter_stack[0] == count && started.pc_stack[0] == head,
        "Type 12a did not load LCNTR and CURLCNTR from the named USTAT");
  const auto pending = core.save();
  const auto turns = UstatLoop::body_words * count;
  const auto deadline = core.state().progress.base_cycles + turns;
  check(fixture::completed(core.run_until(deadline), turns, turns),
        "USTAT loop reached the wrong exact retirement deadline");
  const auto &finished = core.state();
  const auto final = finished.registers;
  check(final.pc == end + units && final.ustat == initial.ustat && final.lcntr == count &&
            final.loop_address_depth == 0 && final.loop_counter_depth == 0 &&
            final.pc_stack_pointer == 0 && final.pe[0].data[0][0] == count * UstatLoop::raw_unit &&
            final.pe[1].data[0][0] ==
                (context == 0 ? 0U : std::uint64_t{2} * count * UstatLoop::raw_unit),
        "USTAT loop executed the wrong turn count or processor lanes");
  sharc::Core replay(program.memory(), mode);
  (void)replay.install(image, fixture::Program::variant_id);
  replay.restore(pending);
  check(fixture::completed(replay.run(turns), turns, turns) && replay.state() == finished,
        "USTAT loop snapshot did not retain the exact setup");
}

void ustat_counted_loops() {
  constexpr std::array registers{0x70U, 0x71U, 0x7eU, 0x7fU};
  for (unsigned source = 0; source < registers.size(); ++source) {
    const auto words = UstatLoop::code(registers[source], 1);
    fixture::Program isa(words);
    constexpr std::uint64_t jump = 0x063e00000000ULL | UstatLoop::visa_entry;
    fixture::Program visa(std::array{jump});
    sharc::CodeSpan body;
    for (const auto word : UstatLoop::code(registers[source], 3)) { fixture::append(body, word); }
    fixture::add_visa_code(visa, UstatLoop::visa_entry, body.parcels);
    for (const auto mode : fixture::numeric_modes) {
      for (const auto context : {0U, UstatLoop::simd}) {
        verify_ustat_loop(isa, source, false, mode, context);
        verify_ustat_loop(visa, source, true, mode, context);
      }
    }
  }
}

struct VisaAbortRange {
  static constexpr std::uint32_t entry = 0x1206c0;
  static constexpr std::uint32_t head = entry + 3;
  static constexpr unsigned tail_words = 6, count = 3;
  std::uint32_t branch, end, outside;
};

void verify_visa_loop_abort(fixture::Program &program,
                            const VisaAbortRange &range,
                            sharc::ExecutionMode mode,
                            bool taken) {
  const auto image = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  sharc::Registers initial;
  initial.pc = fixture::code_address;
  initial.pe[0].astat = taken ? 1 : 0;
  fixture::install(core, image, initial);
  check(fixture::completed(core.run(2), 2, 5) && core.registers().pc == VisaAbortRange::head &&
            core.registers().pc_stack[0] == VisaAbortRange::head &&
            core.registers().loop_counter_stack[0] == VisaAbortRange::count,
        "VISA LA test did not enter the counted loop");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == range.branch,
        "VISA LA did not follow its full-width or compact predecessor");
  const auto before = core.save();
  const auto after_branch = taken ? range.outside : range.branch + 3;
  const auto live_depth = taken ? 0U : 1U;
  check(fixture::completed(core.run(1), 1, taken ? 4 : 1) && core.registers().pc == after_branch &&
            core.registers().pc_stack_pointer == live_depth &&
            core.registers().loop_address_depth == live_depth &&
            core.registers().loop_counter_depth == live_depth,
        "VISA LA did not apply the conditional pop and target in parcel units");
  const auto branched = core.state();
  core.restore(before);
  check(fixture::completed(core.run(1), 1, taken ? 4 : 1) && branched == core.state(),
        "VISA LA snapshot changed the branch result");
  if (!taken) {
    constexpr unsigned remaining = ((2 + VisaAbortRange::tail_words) * VisaAbortRange::count) - 2;
    check(fixture::completed(core.run(remaining), remaining, remaining) &&
              core.registers().pc == range.outside && core.registers().pc_stack_pointer == 0 &&
              core.registers().loop_address_depth == 0 && core.registers().loop_counter_depth == 0,
          "Untaken VISA LA disturbed the subsequent counted turns");
  }
  core.reset(range.branch, sharc::InstructionSet::visa);
  auto unframed = core.registers();
  unframed.pe[0].astat = 1;
  core.set_registers(unframed);
  const auto invalid = core.run(1);
  check(invalid.has_fault && invalid.fault.reason == sharc::FaultReason::unsupported_feature &&
            invalid.fault.address == range.branch && invalid.progress == sharc::Progress{} &&
            core.registers() == unframed,
        "Unframed VISA LA was not refused before state changed");
}

void visa_loop_abort() {
  constexpr std::uint64_t jump = 0x063e00000000 | VisaAbortRange::entry;
  constexpr std::uint64_t do_three = 0x0c0003000000;
  constexpr std::uint64_t jump_eq_la = 0x064000000000;
  constexpr std::uint64_t nop = 0;
  for (const bool compact : {false, true}) {
    const auto branch = VisaAbortRange::head + (compact ? 1U : 3U);
    const auto end = branch + (3 * VisaAbortRange::tail_words);
    const VisaAbortRange range{.branch = branch, .end = end, .outside = end + 3};
    sharc::CodeSpan body;
    fixture::append(body, do_three | (range.end - VisaAbortRange::entry));
    fixture::append(body,
                    compact ? 0x000100000000 : nop,
                    compact ? fixture::Width::short_word : fixture::Width::full_word);
    fixture::append(body, jump_eq_la | range.outside);
    for (unsigned i = 0; i <= VisaAbortRange::tail_words; ++i) { fixture::append(body, nop); }
    fixture::Program program(std::array{jump});
    program.code.variants.front().entries.push_back(range.branch);
    fixture::add_visa_code(program, VisaAbortRange::entry, body.parcels);
    for (const auto mode : fixture::numeric_modes) {
      for (const bool taken : {false, true}) {
        verify_visa_loop_abort(program, range, mode, taken);
      }
    }
  }
}

void visa_nested_counted_loops() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t visa = 0x120600;
  constexpr unsigned parcels = 3;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint64_t do_outer = 0x0c000300001b; // Three turns, nine words.
  constexpr std::uint64_t do_inner = 0x0d0900000012; // Count from R9, six words.
  constexpr auto add_inner = fixture::add(2, 2, 3);
  constexpr auto add_outer = fixture::add(4, 4, 3);
  constexpr std::uint64_t raw_unit = 1U << 8;
  constexpr std::uint32_t counted_frame = 0xef000000;
  constexpr auto outer_head = visa + parcels;
  constexpr auto outer_end = visa + (9 * parcels);
  constexpr auto inner_head = outer_head + parcels;
  constexpr auto inner_end = visa + (7 * parcels);
  sharc::CodeSpan body;
  for (const auto word : std::array{do_outer,
                                    do_inner,
                                    add_inner,
                                    add_inner,
                                    add_inner,
                                    add_inner,
                                    add_inner,
                                    add_inner,
                                    add_outer,
                                    add_outer,
                                    std::uint64_t{0}}) {
    fixture::append(body, word);
  }
  fixture::Program program(std::array{jump | visa});
  add_visa_code(program, visa, body.parcels);
  for (const auto mode : fixture::numeric_modes) {
    const auto native =
        sharc::Core::compile(program.code, {.mode = mode, .callbacks = {}, .mode1_context = 0});
    sharc::Core core(program.memory(), mode);
    sharc::Registers initial;
    initial.pc = base;
    initial.pe[0].data[0][3] = raw_unit;
    initial.pe[0].data[0][9] = 2 * raw_unit;
    fixture::install(core, native, initial);
    const auto start = core.save();
    check(fixture::completed(core.run(3), 3, 6) && core.registers().pc == inner_head &&
              core.registers().pc_stack[0] == outer_head &&
              core.registers().pc_stack[1] == inner_head &&
              core.registers().loop_address_stack[0] == (counted_frame | outer_end) &&
              core.registers().loop_address_stack[1] == (counted_frame | inner_end) &&
              core.registers().loop_counter_stack[0] == 3 &&
              core.registers().loop_counter_stack[1] == 2,
          "VISA nested DO lost its PC units, immediate count or register count");
    check(fixture::completed(core.run_until(8), 2, 2) &&
              core.registers().pc == inner_head + 2 * parcels &&
              core.registers().faddr == inner_head &&
              core.registers().daddr == inner_head + 4 * parcels &&
              core.registers().loop_counter_stack[1] == 1,
          "VISA inner DO did not sample at the fifth-to-last instruction");
    const auto pending_inner = core.save();
    check(
        fixture::completed(core.run(6), 6, 6) && core.registers().pc == inner_head + 2 * parcels &&
            core.registers().loop_address_depth == 1 && core.registers().loop_counter_stack[0] == 3,
        "VISA inner DO changed its parent's counter before the final tail");
    check(fixture::completed(core.run(2), 2, 2) && core.registers().pc == inner_end - parcels &&
              core.registers().faddr == outer_head && core.registers().loop_counter_stack[0] == 2,
          "VISA outer DO did not sample while its final child tail drained");
    constexpr unsigned final_instructions = 47;
    constexpr unsigned final_cycles = 50;
    constexpr unsigned remaining = 34;
    constexpr unsigned inner_additions = 36;
    check(fixture::completed(core.run(remaining), remaining, remaining) &&
              core.state().progress == sharc::Progress{.instructions = final_instructions,
                                                       .base_cycles = final_cycles} &&
              core.registers().pc == outer_end + parcels &&
              core.registers().loop_address_depth == 0 && core.registers().pc_stack_pointer == 0 &&
              core.registers().pe[0].data[0][2] == inner_additions * raw_unit &&
              core.registers().pe[0].data[0][4] == 6 * raw_unit,
          "VISA nested DO did not run the expected number of inner and outer turns");
    const auto completed = core.state();
    core.restore(pending_inner);
    check(!core.run_until(final_cycles).has_fault && core.state() == completed,
          "VISA snapshot lost a sampled nested backedge");
    core.restore(start);
    check(fixture::completed(core.run(final_instructions), final_instructions, final_cycles) &&
              core.state() == completed,
          "VISA nested DO changed across grants");
  }
}

constexpr std::uint32_t visa_short_do = 0x120940;
constexpr unsigned visa_full_parcels = 3;
constexpr auto visa_short_head = visa_short_do + visa_full_parcels;
constexpr auto visa_short_end = visa_short_head + visa_full_parcels;
constexpr auto visa_short_after = visa_short_end + visa_full_parcels;
constexpr auto visa_short_after2 = visa_short_after + 1;
constexpr auto visa_short_after3 = visa_short_after2 + 2;
constexpr auto visa_short_after4 = visa_short_after3 + 1;
constexpr auto visa_short_after5 = visa_short_after4 + visa_full_parcels;

struct ShortVisaBoundary {
  std::uint32_t pc, fetch, decode;
  unsigned cycles{1}, counter{1}, depth{};
};

void visa_two_instruction_counted_loop(unsigned count, std::span<const ShortVisaBoundary> steps) {
  constexpr std::uint64_t do_immediate = 0x0c0000000006;
  constexpr unsigned count_shift = 24;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t compact_immediate = 0x0f88002a0000;
  constexpr std::uint64_t raw_unit = 1U << 8;
  sharc::CodeSpan code;
  fixture::append(code, do_immediate | (std::uint64_t{count} << count_shift));
  fixture::append(code, fixture::add(2, 2, 1));
  fixture::append(code, fixture::add(3, 3, 2));
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::append(code, compact_immediate, fixture::Width::wide_word);
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::append(code, fixture::add(4, 4, 3));
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::Program program(std::array{std::uint64_t{0}});
  add_visa_code(program, visa_short_do, code.parcels);
  program.code.variants.front().entries.push_back(visa_short_do);
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    core.reset(visa_short_do, sharc::InstructionSet::visa);
    auto initial = core.registers();
    initial.pe[0].data[0][1] = raw_unit;
    fixture::install(core, image, initial);
    const auto start = core.save();
    auto previous = visa_short_do;
    std::uint64_t first{};
    std::uint64_t second{};
    for (const auto &step : steps) {
      if (previous == visa_short_head) { first += raw_unit; }
      if (previous == visa_short_end) { second += first; }
      const auto report = core.run(1);
      const auto &observed = core.registers();
      check(fixture::completed(report, 1, step.cycles) && observed.pc == step.pc &&
                observed.faddr == step.fetch && observed.daddr == step.decode &&
                observed.loop_address_depth == step.depth &&
                observed.loop_counter_depth == step.depth &&
                observed.pc_stack_pointer == step.depth &&
                observed.loop_counter_stack[0] == step.counter &&
                observed.pe[0].data[0][2] == first && observed.pe[0].data[0][3] == second,
            "VISA two-instruction DO differed from the published pipeline");
      previous = step.pc;
    }
    const auto complete = core.state();
    core.restore(start);
    check(fixture::completed(core.run(steps.size()), steps.size(), steps.size() + 1) &&
              core.state() == complete,
          "VISA two-instruction DO changed under grouped grants");
  }
}

struct VisaShortCount {
  unsigned body_words;
  unsigned count;
  bool use_register{};
};

fixture::Program visa_short_count_program(VisaShortCount input) {
  constexpr std::uint64_t do_immediate = 0x0c0000000000;
  constexpr std::uint64_t do_r0 = 0x0d0000000000;
  constexpr unsigned count_shift = 24;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t compact_immediate = 0x0f88002a0000;
  const auto setup =
      input.use_register ? do_r0 : do_immediate | (std::uint64_t{input.count} << count_shift);
  sharc::CodeSpan code;
  fixture::append(code, setup | (std::uint64_t{input.body_words} * visa_full_parcels));
  fixture::append(code, fixture::add(2, 2, 1));
  if (input.body_words == 2) { fixture::append(code, fixture::add(3, 3, 1)); }
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::append(code, compact_immediate, fixture::Width::wide_word);
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::append(code, fixture::add(4, 4, 1));
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::Program program(std::array{std::uint64_t{0}});
  add_visa_code(program, visa_short_do, code.parcels);
  program.code.variants.front().entries.push_back(visa_short_do);
  return program;
}

void check_visa_short_count(VisaShortCount input, sharc::ExecutionMode mode) {
  constexpr unsigned extension_bits = 8;
  constexpr auto count_extension = 0x9b;
  auto program = visa_short_count_program(input);
  const auto image = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  core.reset(visa_short_do, sharc::InstructionSet::visa);
  auto registers = core.registers();
  registers.pe[0].data[0][0] = (std::uint64_t{input.count} << extension_bits) | count_extension;
  registers.pe[0].data[0][1] = 1U << extension_bits;
  fixture::install(core, image, registers);
  const auto initial = core.save();
  const auto end = visa_short_do + (input.body_words * visa_full_parcels);
  const auto successor = end + visa_full_parcels;
  const auto setup = core.run(1);
  check(fixture::completed(setup, 1, 1) && core.registers().lcntr == input.count &&
            core.registers().loop_counter_stack[0] == input.count &&
            core.registers().faddr == end && core.registers().daddr == end,
        "VISA DO count or initial Fetch1 and Decode address differs");
  if (input.count == 0) {
    constexpr auto one_word_counter = 0xfffffffeU;
    constexpr auto two_word_counter = 0xffffffffU;
    const auto first = core.run(1);
    const auto current = input.body_words == 1 ? one_word_counter : two_word_counter;
    check(fixture::completed(first, 1, 2) && core.registers().loop_counter_depth == 1 &&
              core.registers().loop_counter_stack[0] == current,
          "Zero count did not wrap through the architectural counter");
  } else {
    // Tables 4-21 and 4-24 show the stalls for a count of one.
    if (input.body_words == 2) {
      const auto first = core.run(1);
      check(fixture::completed(first, 1, 2) && core.registers().pc == end &&
                core.registers().daddr == end && core.registers().faddr == successor + 1,
            "The first VISA DO stall did not hold Decode at the endpoint");
    }
    const auto remaining =
        input.body_words == 1 ? input.count : (input.body_words * input.count) - 1;
    const auto single_iteration_clocks = input.body_words == 1 ? 5U : 3U;
    const auto clocks = input.count == 1 ? single_iteration_clocks : remaining;
    const auto body = core.run(remaining);
    const auto second = input.body_words == 2 ? input.count : 0;
    check(fixture::completed(body, remaining, clocks) && core.registers().pc == successor &&
              core.registers().loop_counter_depth == 0 && core.registers().pc_stack_pointer == 0 &&
              core.registers().faddr == successor + 7 && core.registers().daddr == successor + 3 &&
              core.registers().pe[0].data[0][2] == (input.count << extension_bits) &&
              core.registers().pe[0].data[0][3] == (second << extension_bits),
          "VISA DO arithmetic, stack expiry or mixed-width tail differs");
  }
  const auto finished = core.state();
  core.restore(initial);
  check(fixture::completed(core.run(finished.progress.instructions),
                           finished.progress.instructions,
                           finished.progress.base_cycles) &&
            core.state() == finished,
        "Stepped and grouped VISA loop retirement differ");
}

void visa_short_count_inputs() {
  constexpr std::array cases{
      VisaShortCount{.body_words = 1, .count = 0},
      VisaShortCount{.body_words = 1, .count = 1},
      VisaShortCount{.body_words = 2, .count = 0},
      VisaShortCount{.body_words = 2, .count = 1},
      VisaShortCount{.body_words = 1, .count = 0, .use_register = true},
      VisaShortCount{.body_words = 1, .count = 1, .use_register = true},
      VisaShortCount{.body_words = 2, .count = 0, .use_register = true},
      VisaShortCount{.body_words = 2, .count = 1, .use_register = true},
      VisaShortCount{.body_words = 2, .count = 2, .use_register = true},
  };
  for (const auto mode : fixture::numeric_modes) {
    for (const auto input : cases) { check_visa_short_count(input, mode); }
  }
}

constexpr std::uint32_t visa_pipeline_start = 0x120b00;
constexpr auto visa_loop_body_1 = visa_pipeline_start + 3;
constexpr auto visa_loop_body_2 = visa_pipeline_start + 6;
constexpr auto visa_loop_body_3 = visa_pipeline_start + 9;
constexpr auto visa_three_after_1 = visa_pipeline_start + 12;
constexpr auto visa_three_after_2 = visa_three_after_1 + 1;
constexpr auto visa_three_after_3 = visa_three_after_2 + 2;
constexpr auto visa_three_after_4 = visa_three_after_3 + 1;
constexpr auto visa_three_after_5 = visa_three_after_4 + 3;
constexpr std::uint64_t visa_pipeline_unit = 1U << 8;

struct VisaLoopBoundary {
  std::uint32_t pc, fetch, decode;
  unsigned depth;
  unsigned counter{};
  unsigned cycles{1};
};

// Table 4-25. The post-loop instructions occupy 1, 2, 1, 3 and 1 parcels.
constexpr std::array visa_three_steps{
    VisaLoopBoundary{.pc = visa_loop_body_1,
                     .fetch = visa_loop_body_2,
                     .decode = visa_loop_body_3,
                     .depth = 1,
                     .counter = 2},
    VisaLoopBoundary{
        .pc = visa_loop_body_2, .fetch = visa_loop_body_3, .decode = visa_loop_body_1, .depth = 0},
    VisaLoopBoundary{.pc = visa_loop_body_3,
                     .fetch = visa_three_after_1,
                     .decode = visa_loop_body_2,
                     .depth = 0},
    VisaLoopBoundary{.pc = visa_loop_body_1,
                     .fetch = visa_three_after_2,
                     .decode = visa_loop_body_3,
                     .depth = 0},
    VisaLoopBoundary{.pc = visa_loop_body_2,
                     .fetch = visa_three_after_3,
                     .decode = visa_three_after_1,
                     .depth = 0},
    VisaLoopBoundary{.pc = visa_loop_body_3,
                     .fetch = visa_three_after_4,
                     .decode = visa_three_after_2,
                     .depth = 0},
    VisaLoopBoundary{.pc = visa_three_after_1,
                     .fetch = visa_three_after_5,
                     .decode = visa_three_after_3,
                     .depth = 0},
};

// Table 4-26. During the suppressed Decode slot the previous address stays
// visible. The three bubbles after the final body word drain in the same grant.
constexpr std::array visa_three_single_turn{
    VisaLoopBoundary{.pc = visa_loop_body_1,
                     .fetch = visa_loop_body_2,
                     .decode = visa_loop_body_3,
                     .depth = 1,
                     .counter = 1},
    VisaLoopBoundary{.pc = visa_loop_body_2,
                     .fetch = visa_loop_body_3,
                     .decode = visa_loop_body_3,
                     .depth = 1,
                     .counter = 1},
    VisaLoopBoundary{.pc = visa_loop_body_3,
                     .fetch = visa_three_after_1,
                     .decode = visa_loop_body_3,
                     .depth = 0},
    VisaLoopBoundary{.pc = visa_three_after_1,
                     .fetch = visa_three_after_5,
                     .decode = visa_three_after_3,
                     .depth = 0,
                     .cycles = 4},
};

// Zero counts wrap through the 32-bit counter and continue the rolling fetch.
constexpr std::array visa_three_wrap_prefix{
    VisaLoopBoundary{
        .pc = visa_loop_body_1, .fetch = visa_loop_body_2, .decode = visa_loop_body_3, .depth = 1},
    VisaLoopBoundary{.pc = visa_loop_body_2,
                     .fetch = visa_loop_body_3,
                     .decode = visa_loop_body_1,
                     .depth = 1,
                     .counter = 0xffffffffU},
    VisaLoopBoundary{.pc = visa_loop_body_3,
                     .fetch = visa_loop_body_1,
                     .decode = visa_loop_body_2,
                     .depth = 1,
                     .counter = 0xfffffffeU},
    VisaLoopBoundary{.pc = visa_loop_body_1,
                     .fetch = visa_loop_body_2,
                     .decode = visa_loop_body_3,
                     .depth = 1,
                     .counter = 0xfffffffeU},
};

constexpr auto visa_four_body_4 = visa_pipeline_start + 12;
constexpr auto visa_four_after_1 = visa_four_body_4 + 3;
constexpr auto visa_four_after_2 = visa_four_after_1 + 1;
constexpr auto visa_four_after_3 = visa_four_after_2 + 2;
constexpr auto visa_four_after_4 = visa_four_after_3 + 1;
constexpr auto visa_four_after_5 = visa_four_after_4 + 3;

// Table 4-27. The single startup stall holds the first endpoint fetch.
constexpr std::array visa_four_single_turn{
    VisaLoopBoundary{.pc = visa_loop_body_1,
                     .fetch = visa_four_body_4,
                     .decode = visa_loop_body_2,
                     .depth = 1,
                     .counter = 1},
    VisaLoopBoundary{.pc = visa_loop_body_2,
                     .fetch = visa_four_after_2,
                     .decode = visa_loop_body_3,
                     .depth = 0,
                     .cycles = 2},
    VisaLoopBoundary{
        .pc = visa_loop_body_3, .fetch = visa_four_after_3, .decode = visa_four_body_4, .depth = 0},
    VisaLoopBoundary{.pc = visa_four_body_4,
                     .fetch = visa_four_after_4,
                     .decode = visa_four_after_1,
                     .depth = 0},
    VisaLoopBoundary{.pc = visa_four_after_1,
                     .fetch = visa_four_after_5,
                     .decode = visa_four_after_2,
                     .depth = 0},
};

fixture::Program visa_pipeline_program(VisaShortCount input) {
  constexpr std::uint64_t do_immediate = 0x0c0000000000;
  constexpr std::uint64_t do_r0 = 0x0d0000000000;
  constexpr unsigned count_shift = 24;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t compact_immediate = 0x0f88002a0000;
  sharc::CodeSpan code;
  const auto opcode =
      input.use_register ? do_r0 : do_immediate | (std::uint64_t{input.count} << count_shift);
  fixture::append(code, opcode | (std::uint64_t{input.body_words} * visa_full_parcels));
  fixture::append(code, fixture::add(2, 2, 1));
  fixture::append(code, fixture::add(3, 3, 2));
  fixture::append(code, fixture::add(4, 4, 3));
  if (input.body_words == 4) { fixture::append(code, fixture::add(5, 5, 4)); }
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::append(code, compact_immediate, fixture::Width::wide_word);
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::append(code, fixture::add(6, 6, 4));
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::Program program(std::array{std::uint64_t{0}});
  program.code.variants.front().entries = {visa_pipeline_start};
  fixture::add_visa_code(program, visa_pipeline_start, code.parcels);
  return program;
}

struct VisaPipelineCount {
  unsigned body_words, count;
  std::span<const VisaLoopBoundary> steps;
  std::array<unsigned, 4> sums;
  unsigned clocks;
};

void check_visa_pipeline_loop(const VisaPipelineCount &input,
                              bool use_register,
                              sharc::ExecutionMode mode) {
  auto program = visa_pipeline_program(
      {.body_words = input.body_words, .count = input.count, .use_register = use_register});
  const auto image = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  core.reset(visa_pipeline_start, sharc::InstructionSet::visa);
  auto regs = core.registers();
  constexpr auto count_extension = 0x9b;
  regs.pe[0].data[0][0] = (input.count * visa_pipeline_unit) | count_extension;
  regs.pe[0].data[0][1] = visa_pipeline_unit;
  fixture::install(core, image, regs);
  const auto initial = core.save();
  unsigned step = 0;
  for (const auto &expected : input.steps) {
    ++step;
    const auto progress = core.run(1);
    const auto &actual = core.registers();
    fixture::check(fixture::completed(progress, 1, expected.cycles) && actual.pc == expected.pc &&
                       actual.faddr == expected.fetch && actual.daddr == expected.decode &&
                       actual.loop_address_depth == expected.depth &&
                       actual.loop_counter_depth == expected.depth &&
                       (expected.depth == 0 || actual.loop_counter_stack[0] == expected.counter) &&
                       actual.pc_stack_pointer == expected.depth,
                   "VISA DO PC, Fetch1, Decode or counter differs at step " + std::to_string(step));
  }
  const auto final = core.state();
  for (unsigned index = 0; index < input.sums.size(); ++index) {
    fixture::check(final.registers.pe[0].data[0][index + 2] ==
                       input.sums[index] * visa_pipeline_unit,
                   "VISA DO arithmetic differs after the observed turns");
  }
  core.restore(initial);
  fixture::check(
      fixture::completed(core.run(input.steps.size()), input.steps.size(), input.clocks) &&
          core.state() == final,
      "VISA DO changed after a grouped grant");
}

void visa_three_and_four_instruction_loops() {
  constexpr std::array cases{
      VisaPipelineCount{.body_words = 3,
                        .count = 0,
                        .steps = visa_three_wrap_prefix,
                        .sums = {1, 1, 1},
                        .clocks = 4},
      VisaPipelineCount{.body_words = 3,
                        .count = 1,
                        .steps = visa_three_single_turn,
                        .sums = {1, 1, 1},
                        .clocks = 7},
      VisaPipelineCount{
          .body_words = 3, .count = 2, .steps = visa_three_steps, .sums = {2, 3, 4}, .clocks = 7},
      VisaPipelineCount{.body_words = 4,
                        .count = 1,
                        .steps = visa_four_single_turn,
                        .sums = {1, 1, 1, 1},
                        .clocks = 6},
  };
  for (const auto mode : fixture::numeric_modes) {
    for (const auto &input : cases) {
      check_visa_pipeline_loop(input, false, mode);
      check_visa_pipeline_loop(input, true, mode);
    }
  }
}

void visa_short_counted_loops() {
  // ADSP-214xx Programming Reference Tables 4-22 and 4-23. After the two full
  // body words, the published fetch sequence advances by 1/2/1/3 parcels.
  constexpr std::array two{
      ShortVisaBoundary{.pc = visa_short_head,
                        .fetch = visa_short_end,
                        .decode = visa_short_end,
                        .counter = 2,
                        .depth = 1},
      ShortVisaBoundary{
          .pc = visa_short_end, .fetch = visa_short_after2, .decode = visa_short_end, .cycles = 2},
      ShortVisaBoundary{
          .pc = visa_short_head, .fetch = visa_short_after3, .decode = visa_short_after},
      ShortVisaBoundary{
          .pc = visa_short_end, .fetch = visa_short_after4, .decode = visa_short_after2},
      ShortVisaBoundary{
          .pc = visa_short_after, .fetch = visa_short_after5, .decode = visa_short_after3}};
  constexpr std::array three{
      ShortVisaBoundary{.pc = visa_short_head,
                        .fetch = visa_short_end,
                        .decode = visa_short_end,
                        .counter = 3,
                        .depth = 1},
      ShortVisaBoundary{.pc = visa_short_end,
                        .fetch = visa_short_end,
                        .decode = visa_short_end,
                        .cycles = 2,
                        .counter = 2,
                        .depth = 1},
      ShortVisaBoundary{
          .pc = visa_short_head, .fetch = visa_short_after, .decode = visa_short_head},
      ShortVisaBoundary{.pc = visa_short_end, .fetch = visa_short_after2, .decode = visa_short_end},
      two[2],
      two[3],
      two[4]};
  visa_two_instruction_counted_loop(2, two);
  visa_two_instruction_counted_loop(3, three);
  visa_short_count_inputs();
  visa_three_and_four_instruction_loops();
}

fixture::Program
visa_short_arithmetic_program(std::span<const std::uint64_t> body,
                              std::optional<sharc::InterruptRequest> request = std::nullopt,
                              unsigned condition = 0) {
  constexpr std::uint64_t arithmetic_do = 0x0e0000000000;
  constexpr unsigned condition_shift = 33;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t compact_immediate = 0x0f88002a0000;
  constexpr std::uint64_t rti = 0x0b3e00000000;
  sharc::CodeSpan code;
  fixture::append(code,
                  arithmetic_do | (std::uint64_t{condition} << condition_shift) |
                      (body.size() * visa_full_parcels));
  for (const auto word : body) { fixture::append(code, word); }
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::append(code, compact_immediate, fixture::Width::wide_word);
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::append(code, fixture::add(6, 6, 4));
  fixture::append(code, compact_nop, fixture::Width::short_word);

  fixture::Program program(std::array{std::uint64_t{0}});
  auto &variant = program.code.variants.front();
  variant.entries = {visa_pipeline_start};
  if (request) {
    program.add_span(request->vector, std::array{rti});
    variant.interrupt_vectors = {*request};
  }
  fixture::add_visa_code(program, visa_pipeline_start, code.parcels);
  return program;
}

namespace visa_short_arithmetic {
struct Boundary {
  unsigned pc, fetch, decode, depth, cycles = 1;
};

struct Case {
  std::span<const std::uint64_t> body;
  std::span<const Boundary> expected;
  std::uint32_t seed, modifier, final_r0, final_r2;
  unsigned condition{};
  std::uint32_t initial_flags{}, operand{};
};

std::array<std::uint32_t, 9> addresses(std::size_t length) {
  // Abstract instruction indices are converted to parcel addresses.
  std::array<std::uint32_t, 9> result{};
  for (std::size_t i = 0; i <= length; ++i) {
    result[i] = visa_pipeline_start + visa_full_parcels * static_cast<std::uint32_t>(i);
  }
  constexpr std::array tail{3U, 4U, 6U, 7U, 10U};
  for (std::size_t i = 0; i < tail.size(); ++i) {
    result[length + 1 + i] = result[length] + tail[i];
  }
  return result;
}

void check_case(const Case &sample) {
  auto program = visa_short_arithmetic_program(sample.body, std::nullopt, sample.condition);
  const auto addr = addresses(sample.body.size());
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    core.reset(visa_pipeline_start, sharc::InstructionSet::visa);
    auto initial = core.registers();
    initial.pe[0].data[0][0] = visa_pipeline_unit * sample.seed;
    initial.pe[0].data[0][1] = visa_pipeline_unit * sample.modifier;
    initial.pe[0].data[0][3] = visa_pipeline_unit * sample.operand;
    initial.pe[0].astat = sample.initial_flags;
    fixture::install(core, image, initial);
    const auto checkpoint = core.save();
    std::uint64_t gate{};
    for (std::size_t i = 0; i < sample.expected.size(); ++i) {
      const auto &expected = sample.expected[i];
      const auto result = core.run(1);
      const auto &registers = core.registers();
      gate += expected.cycles;
      fixture::check(
          fixture::completed(result, 1, expected.cycles) && registers.pc == addr[expected.pc] &&
              registers.faddr == addr[expected.fetch] && registers.daddr == addr[expected.decode] &&
              registers.loop_address_depth == expected.depth,
          "Arithmetic VISA loop boundary " + std::to_string(i) + " differs");
    }
    const auto final = core.state();
    fixture::check(final.registers.pe[0].data[0][0] == visa_pipeline_unit * sample.final_r0 &&
                       final.registers.pe[0].data[0][2] == visa_pipeline_unit * sample.final_r2,
                   "Arithmetic VISA loop changed the committed buffered turns");
    core.restore(checkpoint);
    fixture::check(fixture::completed(core.run_until(gate), sample.expected.size(), gate) &&
                       core.state() == final,
                   "The grouped native grant changed arithmetic VISA loop retirement");
  }
}

void cases() {
  // Programming Reference 2.4 page 4-58 and Classic single/two-word
  // independent expectations. Successor indices use actual VISA widths.
  constexpr auto minus_one = std::numeric_limits<std::uint32_t>::max();
  constexpr std::array one_body{fixture::add(0, 0, 1)};
  constexpr std::array one_one{Boundary{.pc = 1, .fetch = 1, .decode = 1, .depth = 1},
                               Boundary{.pc = 1, .fetch = 1, .decode = 1, .depth = 0, .cycles = 2},
                               Boundary{.pc = 1, .fetch = 2, .decode = 1, .depth = 0},
                               Boundary{.pc = 1, .fetch = 3, .decode = 1, .depth = 0},
                               Boundary{.pc = 2, .fetch = 6, .decode = 4, .depth = 0, .cycles = 3}};
  constexpr std::array one_two{Boundary{.pc = 1, .fetch = 1, .decode = 1, .depth = 1},
                               Boundary{.pc = 1, .fetch = 1, .decode = 1, .depth = 1, .cycles = 2},
                               Boundary{.pc = 1, .fetch = 1, .decode = 1, .depth = 1},
                               Boundary{.pc = 1, .fetch = 1, .decode = 1, .depth = 0},
                               Boundary{.pc = 1, .fetch = 2, .decode = 1, .depth = 0},
                               Boundary{.pc = 1, .fetch = 3, .decode = 1, .depth = 0},
                               Boundary{.pc = 2, .fetch = 6, .decode = 4, .depth = 0, .cycles = 3}};
  check_case({.body = one_body,
              .expected = one_one,
              .seed = 1,
              .modifier = minus_one,
              .final_r0 = minus_one - 2,
              .final_r2 = 0});
  check_case({.body = one_body,
              .expected = one_two,
              .seed = 2,
              .modifier = minus_one,
              .final_r0 = minus_one - 3,
              .final_r2 = 0});

  constexpr unsigned az = 1;
  constexpr unsigned an = 4;
  constexpr unsigned complement = 16;
  const auto one_word = [&](unsigned term,
                            std::int32_t start,
                            std::int32_t increment,
                            std::int32_t final,
                            unsigned before_flags) {
    check_case({.body = one_body,
                .expected = one_two,
                .seed = static_cast<std::uint32_t>(start),
                .modifier = static_cast<std::uint32_t>(increment),
                .final_r0 = static_cast<std::uint32_t>(final),
                .final_r2 = 0,
                .condition = term,
                .initial_flags = before_flags});
  };
  // In each case the producer makes the predicate true on the second turn.
  one_word(1, 1, -1, -5, az);
  one_word(2, 2, -1, -4, 0);
  one_word(complement, -1, 1, 5, az);
  one_word(complement + 1, -2, 1, 4, an);
  one_word(complement + 2, -1, 1, 5, an);

  constexpr auto set_zero = fixture::add(0, 3, 3);
  constexpr auto set_nonzero = fixture::add(2, 1, 1);
  constexpr std::array first_body{set_zero, set_nonzero};
  constexpr std::array last_body{std::uint64_t{0}, set_zero};
  constexpr std::array first{Boundary{.pc = 1, .fetch = 2, .decode = 2, .depth = 1},
                             Boundary{.pc = 2, .fetch = 2, .decode = 2, .depth = 1, .cycles = 2},
                             Boundary{.pc = 1, .fetch = 3, .decode = 1, .depth = 0},
                             Boundary{.pc = 2, .fetch = 4, .decode = 2, .depth = 0},
                             Boundary{.pc = 3, .fetch = 7, .decode = 5, .depth = 0, .cycles = 3}};
  constexpr std::array last{Boundary{.pc = 1, .fetch = 2, .decode = 2, .depth = 1},
                            Boundary{.pc = 2, .fetch = 2, .decode = 2, .depth = 1, .cycles = 2},
                            Boundary{.pc = 1, .fetch = 1, .decode = 1, .depth = 1},
                            Boundary{.pc = 2, .fetch = 2, .decode = 2, .depth = 1},
                            Boundary{.pc = 1, .fetch = 3, .decode = 1, .depth = 0},
                            Boundary{.pc = 2, .fetch = 4, .decode = 2, .depth = 0},
                            Boundary{.pc = 3, .fetch = 7, .decode = 5, .depth = 0, .cycles = 3}};
  check_case({.body = first_body,
              .expected = first,
              .seed = 1,
              .modifier = 1,
              .final_r0 = 0,
              .final_r2 = 2});
  check_case({.body = last_body,
              .expected = last,
              .seed = 1,
              .modifier = 1,
              .final_r0 = 0,
              .final_r2 = 0});
  check_case({.body = first_body,
              .expected = first,
              .seed = 1,
              .modifier = 1,
              .final_r0 = minus_one - 1,
              .final_r2 = 2,
              .condition = 1,
              .operand = minus_one});
  check_case({.body = last_body,
              .expected = last,
              .seed = 1,
              .modifier = 1,
              .final_r0 = 0,
              .final_r2 = 0,
              .condition = complement + 1,
              .initial_flags = an});
}
}

enum class VisaArithmeticCondition : std::uint8_t { equal, less_than };

void visa_three_word_arithmetic(VisaArithmeticCondition condition, std::uint32_t input) {
  // Programming Reference §4, Short Arithmetic Based Loops. The second turn
  // samples its condition at entry. The last turn redirects Fetch1 ahead of Decode,
  // then two flush clocks refill both stages with the actual parcel widths.
  constexpr VisaLoopBoundary entry{
      .pc = visa_loop_body_1, .fetch = visa_loop_body_2, .decode = visa_loop_body_3, .depth = 1};
  constexpr VisaLoopBoundary first{
      .pc = visa_loop_body_2, .fetch = visa_loop_body_3, .decode = visa_loop_body_1, .depth = 1};
  constexpr VisaLoopBoundary second{
      .pc = visa_loop_body_3, .fetch = visa_loop_body_1, .decode = visa_loop_body_2, .depth = 1};
  constexpr std::array steps{
      entry,
      first,
      second,
      entry,
      VisaLoopBoundary{.pc = first.pc, .fetch = first.fetch, .decode = first.decode, .depth = 0},
      VisaLoopBoundary{.pc = second.pc, .fetch = second.fetch, .decode = second.decode, .depth = 0},
      VisaLoopBoundary{.pc = entry.pc, .fetch = entry.fetch, .decode = entry.decode, .depth = 0},
      VisaLoopBoundary{
          .pc = first.pc, .fetch = visa_three_after_1, .decode = first.decode, .depth = 0},
      VisaLoopBoundary{
          .pc = second.pc, .fetch = visa_three_after_2, .decode = second.decode, .depth = 0},
      VisaLoopBoundary{.pc = visa_three_after_1,
                       .fetch = visa_three_after_5,
                       .decode = visa_three_after_3,
                       .depth = 0,
                       .cycles = 3}};
  constexpr sharc::InterruptRequest request{.source = 8, .vector = fixture::code_address + 0x10};
  constexpr auto interrupt_enable = 1U << 12;
  constexpr unsigned passes = 3;
  constexpr unsigned clocks = 12;
  constexpr std::array body{fixture::add(2, 2, 1), fixture::add(3, 3, 1), fixture::add(4, 0, 0)};
  auto program = visa_short_arithmetic_program(body, request, static_cast<unsigned>(condition));
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    core.reset(visa_pipeline_start, sharc::InstructionSet::visa);
    auto registers = core.registers();
    registers.mode1 = interrupt_enable;
    registers.imask |= 1U << request.source;
    registers.pe[0].data[0][0] = visa_pipeline_unit * input;
    registers.pe[0].data[0][1] = visa_pipeline_unit;
    fixture::install(core, image, registers);
    const auto start = core.save();
    for (std::size_t step = 0; step < steps.size(); ++step) {
      const auto &expected = steps[step];
      const auto progress = core.run(1);
      const auto &actual = core.registers();
      check(fixture::completed(progress, 1, expected.cycles) && actual.pc == expected.pc &&
                actual.faddr == expected.fetch && actual.daddr == expected.decode &&
                actual.loop_address_depth == expected.depth &&
                core.interrupt_ready(request) == (step + 1 == steps.size()),
            "Three-word arithmetic VISA DO boundary differs at step " + std::to_string(step));
    }
    const auto final = core.state();
    const auto &result = final.registers.pe[0].data[0];
    check(result[2] == passes * visa_pipeline_unit && result[3] == passes * visa_pipeline_unit,
          "The arithmetic VISA loop did not finish the sampled turn and one additional turn");
    core.restore(start);
    check(fixture::completed(core.run_until(clocks), steps.size(), clocks) &&
              core.state() == final && core.interrupt_ready(request),
          "Grouped native retirement changed the arithmetic VISA loop or IRQ eligibility");

    constexpr auto flush = steps.back().cycles;
    constexpr auto before_flush = clocks - flush;
    core.restore(start);
    check(fixture::completed(core.run_until(before_flush), steps.size() - 1, before_flush) &&
              core.registers().pc == visa_loop_body_3 && !core.interrupt_ready(request),
          "The deadline before the two flush bubbles skipped the last loop word");
    check(fixture::completed(core.run_until(before_flush + 1), 1, flush) && core.state() == final &&
              core.interrupt_ready(request),
          "A deadline within the exit bubbles changed the next complete instruction boundary");
  }
}

void visa_short_arithmetic_loops() {
  visa_short_arithmetic::cases();
  visa_three_word_arithmetic(VisaArithmeticCondition::equal, 0);
  visa_three_word_arithmetic(VisaArithmeticCondition::less_than,
                             std::numeric_limits<std::uint32_t>::max());
}

namespace visa_forward_arithmetic {
constexpr std::uint32_t entry = 0x120940;
constexpr std::uint64_t unit = 1U << 8;
constexpr std::uint32_t zero = 1;
constexpr std::uint32_t overflow = 2;
constexpr std::uint32_t negative = 4;
constexpr std::uint32_t carry = 8;
constexpr std::uint32_t alu_flags = zero | overflow | negative | carry;
constexpr std::uint32_t complement_condition = 16;
constexpr std::uint32_t carry_condition = 3;
constexpr std::uint32_t overflow_condition = 4;

struct Comparison {
  std::uint32_t encoding;
  std::int32_t initial;
  std::int32_t increment;
  std::int32_t competing;
};

constexpr std::array comparisons{
    Comparison{.encoding = 0, .initial = 2, .increment = -1, .competing = 0},
    Comparison{.encoding = 1, .initial = 1, .increment = -1, .competing = 0},
    Comparison{.encoding = 2, .initial = 2, .increment = -1, .competing = 0},
    Comparison{.encoding = complement_condition, .initial = -1, .increment = 1, .competing = -2},
    Comparison{
        .encoding = complement_condition + 1, .initial = -2, .increment = 1, .competing = -3},
    Comparison{
        .encoding = complement_condition + 2, .initial = -1, .increment = 1, .competing = -2},
};

// Table 10-4. Unsigned wrap changes AC on the second pass, while the
// following ADD writes the opposite carry before the loop returns to its body.
constexpr std::array carry_tests{
    Comparison{.encoding = carry_condition, .initial = -2, .increment = 1, .competing = 0},
    Comparison{.encoding = complement_condition + carry_condition,
               .initial = -1,
               .increment = 1,
               .competing = -2},
};

// Table 10-4. The signed boundary makes the two ADDs produce opposing AV
// results on the same turn, even though neither addition carries out.
constexpr auto largest_signed_word = std::numeric_limits<std::int32_t>::max();
constexpr std::array overflow_tests{
    Comparison{.encoding = overflow_condition,
               .initial = largest_signed_word - 1,
               .increment = 1,
               .competing = largest_signed_word},
    Comparison{.encoding = complement_condition + overflow_condition,
               .initial = largest_signed_word,
               .increment = 1,
               .competing = largest_signed_word - 1},
};

constexpr std::uint64_t raw(std::int32_t value) {
  return std::uint64_t{static_cast<std::uint32_t>(value)} << 8U;
}

constexpr std::int32_t add(std::int32_t value, std::int32_t addend) {
  return static_cast<std::int32_t>(std::int64_t{value} + addend);
}

constexpr std::uint32_t flags(std::int32_t value, std::int32_t addend) {
  constexpr std::uint64_t maximum_word = std::numeric_limits<std::uint32_t>::max();
  const auto sum =
      std::uint64_t{static_cast<std::uint32_t>(value)} + static_cast<std::uint32_t>(addend);
  const auto result = add(value, addend);
  const bool signed_overflow = std::int64_t{result} != std::int64_t{value} + addend;
  return (sum > maximum_word ? carry : 0U) | (signed_overflow ? overflow : 0U) |
         (result == 0 ? zero : 0U) | (result < 0 ? negative : 0U);
}

fixture::Program make_program(Comparison test, bool short_second) {
  constexpr std::uint64_t loop = 0x0e000000000f;
  constexpr unsigned int condition_shift = 33;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t compact_immediate = 0x0f88002a0000;
  sharc::CodeSpan span;
  const auto setup = (loop - static_cast<unsigned int>(short_second)) |
                     (std::uint64_t{test.encoding} << condition_shift);
  fixture::append(span, setup);
  fixture::append(span, compact_nop, fixture::Width::short_word);
  if (short_second) {
    fixture::append(span, compact_nop, fixture::Width::short_word);
  } else {
    fixture::append(span, compact_immediate, fixture::Width::wide_word);
  }
  fixture::append(span, fixture::add(5, 5, 3));
  fixture::append(span, fixture::add(2, 2, 1));
  fixture::append(span, 0);
  fixture::append(span, 0);
  fixture::append(span, compact_nop, fixture::Width::short_word);
  fixture::append(span, compact_immediate, fixture::Width::wide_word);
  fixture::append(span, 0);
  fixture::append(span, 0);
  fixture::Program program(std::array{std::uint64_t{0}});
  fixture::add_visa_code(program, entry, span.parcels);
  program.code.variants.front().entries.push_back(entry);
  return program;
}

void verify(sharc::ExecutionMode mode, Comparison test, bool short_second) {
  constexpr std::uint32_t continuation_offset = 18;
  const auto shift = static_cast<std::uint32_t>(short_second);
  const auto continuation = entry + continuation_offset - shift;
  auto program = make_program(test, short_second);
  const auto image =
      sharc::Core::compile(program.code, {.mode = mode, .callbacks = {}, .mode1_context = 0});
  sharc::Core core(program.memory(), mode);
  core.reset(entry, sharc::InstructionSet::visa);
  auto initial = core.registers();
  initial.pe[0].data[0][1] = unit;
  initial.pe[0].data[0][2] = raw(test.competing);
  initial.pe[0].data[0][3] = raw(test.increment);
  initial.pe[0].data[0][5] = raw(test.initial);
  fixture::install(core, image, initial);
  const auto start = core.save();
  const auto first = add(test.initial, test.increment);
  const auto second = add(first, test.increment);
  const auto competing_first = add(test.competing, 1);
  const auto competing_second = add(competing_first, 1);
  // Table 4-15: Fetch1 redirects at the fifth-to-last packet and samples
  // the old condition at the third-to-last packet. The last four use ISA width.
  check(fixture::completed(core.run(3), 3, 3) && core.registers().pc == entry + 6 - shift &&
            core.registers().faddr == entry + 3 && core.registers().loop_address_depth == 1,
        "VISA comparison loop did not fetch the mixed-width backedge at the second instruction");
  check(fixture::completed(core.run(5), 5, 5) && core.registers().pc == entry + 4 &&
            core.registers().pe[0].data[0][5] == raw(first) &&
            core.registers().pe[0].data[0][2] == raw(competing_first) &&
            core.registers().loop_address_depth == 1,
        "VISA comparison loop did not execute one full turn and the short word on the second turn");
  check(fixture::completed(core.run(2), 2, 2) && core.registers().pc == entry + 9 - shift &&
            (core.registers().pe[0].astat & alu_flags) == flags(first, test.increment) &&
            core.registers().loop_address_depth == 1,
        "VISA comparison loop did not preserve the preceding comparison flags until the "
        "terminating sample");
  const auto sampled = core.save();
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == entry + 12 - shift &&
            core.registers().faddr == continuation &&
            (core.registers().pe[0].astat & alu_flags) == flags(competing_first, 1) &&
            core.registers().loop_address_depth == 0,
        "VISA comparison loop ignored the preceding comparison flags or did not redirect to the "
        "short continuation");
  check(fixture::completed(core.run(2), 2, 4) && core.registers().pc == continuation &&
            core.registers().pc_stack_pointer == 0 &&
            core.registers().pe[0].data[0][2] == raw(competing_second) &&
            core.registers().pe[0].data[0][5] == raw(second),
        "VISA comparison loop did not complete exactly two turns and retire the refill");
  const auto finished = core.state();
  core.restore(sampled);
  check(fixture::completed(core.run_until(15), 3, 5) && core.state() == finished,
        "VISA comparison loop snapshot changed the final mixed-width pipeline state");
  core.restore(start);
  check(fixture::completed(core.run_until(15), 13, 15) && core.state() == finished,
        "Grouped retirement changed the mixed-width VISA comparison loop");
}

void four_instruction_body(sharc::ExecutionMode mode, Comparison test) {
  constexpr std::uint32_t start = entry + 0x30;
  constexpr std::uint64_t loop = 0x0e000000000c;
  constexpr unsigned int condition_shift = 33;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  sharc::CodeSpan span;
  fixture::append(span, loop | (std::uint64_t{test.encoding} << condition_shift));
  fixture::append(span, fixture::add(5, 5, 3));
  fixture::append(span, fixture::add(2, 2, 1));
  fixture::append(span, 0);
  fixture::append(span, 0);
  fixture::append(span, compact_nop, fixture::Width::short_word);
  fixture::append(span, 0);
  fixture::append(span, 0);
  fixture::append(span, 0);
  fixture::Program program(std::array{std::uint64_t{0}});
  fixture::add_visa_code(program, start, span.parcels);
  program.code.variants.front().entries.push_back(start);
  const auto image = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  core.reset(start, sharc::InstructionSet::visa);
  auto initial = core.registers();
  initial.pe[0].data[0][1] = unit;
  initial.pe[0].data[0][2] = raw(test.competing);
  initial.pe[0].data[0][3] = raw(test.increment);
  initial.pe[0].data[0][5] = raw(test.initial);
  fixture::install(core, image, initial);
  check(fixture::completed(core.run(5), 5, 5) && core.registers().pc == start + 3 &&
            core.registers().loop_address_depth == 1 &&
            core.registers().pe[0].data[0][2] == raw(add(test.competing, 1)),
        "Four-word VISA comparison did not retain its loop after the first turn");
  const auto repeated = core.save();
  check(fixture::completed(core.run(4), 4, 6) && core.registers().pc == start + 15 &&
            core.registers().loop_address_depth == 0 && core.registers().pc_stack_pointer == 0 &&
            core.registers().pe[0].data[0][5] == raw(add(test.initial, 2 * test.increment)) &&
            core.registers().pe[0].data[0][2] == raw(add(test.competing, 2)),
        "Four-word VISA comparison did not retire its second turn and refill");
  const auto finished = core.state();
  core.restore(repeated);
  check(fixture::completed(core.run_until(11), 4, 6) && core.state() == finished,
        "Four-word VISA comparison changed on snapshot replay");
}

} // namespace visa_forward_arithmetic

void visa_arithmetic_loops() {
  visa_short_arithmetic_loops();
  for (const auto mode : fixture::numeric_modes) {
    for (const auto test : visa_forward_arithmetic::comparisons) {
      visa_forward_arithmetic::verify(mode, test, false);
      visa_forward_arithmetic::verify(mode, test, true);
      visa_forward_arithmetic::four_instruction_body(mode, test);
    }
  }
}

void visa_carry_loops() {
  for (const auto mode : fixture::numeric_modes) {
    for (const auto test : visa_forward_arithmetic::carry_tests) {
      visa_forward_arithmetic::verify(mode, test, false);
      visa_forward_arithmetic::verify(mode, test, true);
      visa_forward_arithmetic::four_instruction_body(mode, test);
    }
  }
}

void visa_overflow_loops() {
  for (const auto mode : fixture::numeric_modes) {
    for (const auto test : visa_forward_arithmetic::overflow_tests) {
      visa_forward_arithmetic::verify(mode, test, false);
      visa_forward_arithmetic::verify(mode, test, true);
      visa_forward_arithmetic::four_instruction_body(mode, test);
    }
  }
}

struct VisaShifterSample {
  std::uint64_t condition;
  std::uint32_t astat_mask;
  std::uint64_t sampled;
  std::uint64_t competing;
  std::array<std::int32_t, 2> results;
};

constexpr VisaShifterSample zero_sample{
    .condition = 8,
    .astat_mask = 0x1000,
    .sampled = 0x013e00200536,   // R5 = LSHIFT R3 BY R6.
    .competing = 0x013e00200726, // R7 = LSHIFT R2 BY R6.
    .results = {0, 1},
};

// PRM 2.4 p. 11-82. LEFTZ yields 32 and sets SV on zero, and yields
// 31 with SV clear when the low bit is set.
constexpr VisaShifterSample overflow_sample{
    .condition = 7,
    .astat_mask = 0x800,
    .sampled = 0x013e00288530,   // R5 = LEFTZ R3.
    .competing = 0x013e00288720, // R7 = LEFTZ R2.
    .results = {32, 31},
};

void visa_shifter_loop(sharc::ExecutionMode mode,
                       VisaShifterSample sample,
                       bool complement,
                       bool mixed_width) {
  constexpr std::uint32_t entry = 0x120940;
  constexpr std::uint64_t loop = 0x0e000000000c;
  constexpr unsigned int condition_shift = 33;
  constexpr std::uint64_t complement_bit = 16;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t compact_immediate = 0x0f88002a0000;
  const auto prefix_parcels = mixed_width ? 3U : 0U;
  const auto prefix_instructions = mixed_width ? 2U : 0U;
  const auto condition = sample.condition | (complement ? complement_bit : 0U);
  sharc::CodeSpan span;
  fixture::append(span, (loop + prefix_parcels) | (condition << condition_shift));
  if (mixed_width) {
    fixture::append(span, compact_nop, fixture::Width::short_word);
    fixture::append(span, compact_immediate, fixture::Width::wide_word);
  }
  fixture::append(span, sample.sampled);
  fixture::append(span, sample.competing);
  fixture::append(span, fixture::add(3, 3, 4));
  fixture::append(span, 0);
  fixture::append(span, compact_nop, fixture::Width::short_word);
  fixture::append(span, compact_immediate, fixture::Width::wide_word);
  fixture::append(span, 0);
  fixture::append(span, 0);
  fixture::Program program(std::array{std::uint64_t{0}});
  fixture::add_visa_code(program, entry, span.parcels);
  program.code.variants.front().entries.push_back(entry);
  const auto image = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  core.reset(entry, sharc::InstructionSet::visa);
  auto initial = core.registers();
  const auto raw = visa_forward_arithmetic::raw;
  const auto initial_source = complement ? 0 : 1;
  const auto competing = raw(sample.results.at(static_cast<std::size_t>(initial_source)));
  initial.pe[0].data[0][2] = raw(initial_source);
  initial.pe[0].data[0][3] = raw(initial_source);
  initial.pe[0].data[0][4] = raw(complement ? 1 : -1);
  fixture::install(core, image, initial);

  const auto start = core.save();
  const auto first_turn = 5 + prefix_instructions;
  check(fixture::completed(core.run(first_turn), first_turn, first_turn) &&
            core.registers().pc == entry + 3 && core.registers().loop_address_depth == 1 &&
            core.registers().pe[0].data[0][5] == competing,
        "VISA shifter loop did not repeat after the first status sample");
  const auto before_sample = 1 + prefix_instructions;
  const auto continuation = entry + 15 + prefix_parcels;
  const auto result = raw(sample.results.at(static_cast<std::size_t>(1 - initial_source)));
  check(fixture::completed(core.run(before_sample), before_sample, before_sample) &&
            core.registers().pc == entry + 6 + prefix_parcels &&
            core.registers().loop_address_depth == 1 &&
            core.registers().pe[0].data[0][5] == result &&
            (core.registers().pe[0].astat & sample.astat_mask) ==
                (complement ? 0 : sample.astat_mask),
        "VISA shifter loop did not retain the second result before sampling");
  const auto sampled = core.save();
  // PRM 2.4 Table 4-15 samples on the third-to-last instruction. The
  // preceding operation supplies the flag while this one writes its opposite.
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == entry + 9 + prefix_parcels,
        "VISA shifter loop did not issue the competing shift in one clock");
  check(core.registers().loop_address_depth == 0,
        "VISA shifter loop did not terminate using the preceding status sample");
  check(core.registers().faddr == continuation,
        "VISA shifter loop did not redirect Fetch1 to the compact continuation");
  check(core.registers().pe[0].data[0][7] == competing &&
            (core.registers().pe[0].astat & sample.astat_mask) ==
                (complement ? sample.astat_mask : 0),
        "The competing instruction did not write the opposite flag after the sample");
  check(fixture::completed(core.run(2), 2, 4) && core.registers().pc == continuation &&
            core.registers().pc_stack_pointer == 0 &&
            core.registers().pe[0].data[0][3] == raw(complement ? 2 : -1),
        "VISA shifter loop did not retire its final instruction and refill");
  const auto finished = core.state();
  const auto instructions = first_turn + before_sample + 3;
  const auto clocks = instructions + 2;
  core.restore(sampled);
  check(fixture::completed(core.run_until(clocks), 3, 5) && core.state() == finished,
        "VISA shifter loop changed on snapshot replay");
  core.restore(start);
  check(fixture::completed(core.run_until(clocks), instructions, clocks) &&
            core.state() == finished,
        "Grouped retirement changed the VISA shifter loop");
}

void visa_shifter_loops(VisaShifterSample sample) {
  for (const auto mode : fixture::numeric_modes) {
    for (const bool complement : {false, true}) {
      visa_shifter_loop(mode, sample, complement, false);
      visa_shifter_loop(mode, sample, complement, true);
    }
  }
}

void visa_mixed_width_loop_fetch() {
  constexpr std::uint32_t visa = 0x120940;
  constexpr std::uint64_t setup = 0x0c000200000f;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t compact_immediate = 0x0f88002a0000;
  constexpr std::uint64_t unit = 1U << 8;
  constexpr unsigned immediate_value = 42;
  constexpr unsigned full_tail_words = 4;
  constexpr unsigned instructions = 13;
  constexpr unsigned exit_offset = 18;
  sharc::CodeSpan code;
  fixture::append(code, setup);
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::append(code, compact_immediate, fixture::Width::wide_word);
  for (unsigned offset = 0; offset < full_tail_words; ++offset) {
    fixture::append(code, fixture::add(2, 2, 1));
  }
  fixture::Program program(std::array{std::uint64_t{0}});
  add_visa_code(program, visa, code.parcels);
  program.code.variants.front().entries.push_back(visa);
  for (const auto mode : fixture::numeric_modes) {
    const auto image =
        sharc::Core::compile(program.code, {.mode = mode, .callbacks = {}, .mode1_context = 0});
    sharc::Core core(program.memory(), mode);
    core.reset(visa, sharc::InstructionSet::visa);
    auto initial = core.registers();
    initial.pe[0].data[0][1] = unit;
    fixture::install(core, image, initial);
    const auto start = core.save();
    check(fixture::completed(core.run(2), 2, 2) && core.registers().pc == visa + 4 &&
              core.registers().loop_counter_stack[0] == 2,
          "mixed VISA DO sampled before the actual fifth-to-last instruction");
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 6 &&
              core.registers().faddr == visa + 3 && core.registers().loop_counter_stack[0] == 1,
          "mixed VISA DO missed the two-parcel fetch sample");
    const auto sampled = core.save();
    check(fixture::completed(core.run(2), 2, 2) && core.registers().pc == visa + 12 &&
              core.registers().faddr == visa + 6 && core.registers().daddr == visa + 3,
          "mixed VISA loop refill did not follow the first two packet widths");
    check(fixture::completed(core.run(8), 8, 8) && core.registers().pc == visa + exit_offset &&
              core.registers().loop_address_depth == 0 && core.registers().pc_stack_pointer == 0 &&
              core.registers().pe[0].data[0][2] == 8 * unit &&
              core.registers().pe[0].data[0][8] == immediate_value * unit,
          "mixed VISA loop did not complete both turns and pop its stacks");
    const auto end = core.state();
    core.restore(sampled);
    check(fixture::completed(core.run_until(instructions), 10, 10) && core.state() == end,
          "mixed VISA DO lost the buffered backedge on restore");
    core.restore(start);
    check(fixture::completed(core.run(instructions), instructions, instructions) &&
              core.state() == end,
          "mixed VISA DO changed under a combined grant");
  }
}

void visa_mixed_width_loop_calls(bool delayed_return) {
  constexpr std::uint32_t visa = 0x120970;
  constexpr std::uint32_t header_callee = 0x1209a0;
  constexpr std::uint32_t endpoint_callee = 0x1209c0;
  constexpr std::uint64_t setup = 0x0d0700000012;    // LCNTR = R7.
  constexpr std::uint64_t header = 0x08be983f0000;   // CALL (M11, I10).
  constexpr std::uint64_t endpoint = 0x08a060000000; // IF NE CALL (M12, I9).
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint32_t call_tag = 1U << 24;
  constexpr std::uint64_t unit = 1U << 8;
  constexpr unsigned header_index = 10;
  constexpr unsigned endpoint_index = 9;
  constexpr unsigned exit_offset = 21;
  constexpr std::array<std::uint16_t, 4> header_body{0x013e, 0, 0x1551, 0x0abe};
  constexpr std::array<std::uint16_t, 4> endpoint_body{0x013e, 0, 0x1661, 0x0abf};
  constexpr std::uint16_t marker = 0x2345;
  constexpr std::array<std::uint16_t, 7> delayed_body{
      0x013e, 0, 0x1661, 0x0aff, 0x0f88, marker, 0x0001};
  sharc::CodeSpan code;
  fixture::append(code, setup);
  fixture::append(code, header, fixture::Width::wide_word);
  fixture::append(code, compact_nop, fixture::Width::short_word);
  fixture::append(code, fixture::add(2, 0, 0));
  for (unsigned index = 0; index < 3; ++index) { fixture::append(code, 0); }
  fixture::append(code, endpoint);
  fixture::Program program(std::array{std::uint64_t{0}});
  add_visa_code(program, visa, code.parcels);
  add_visa_code(program, header_callee, header_body);
  const auto return_code = delayed_return ? std::span<const std::uint16_t>(delayed_body)
                                          : std::span<const std::uint16_t>(endpoint_body);
  add_visa_code(program, endpoint_callee, return_code);
  auto &entries = program.code.variants.front().entries;
  entries.insert(entries.end(), {visa, header_callee, endpoint_callee});
  const auto image = sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = 0});
  constexpr unsigned immediate_remainder = 13;
  const auto remainder_taken = immediate_remainder + (delayed_return ? 4U : 0U);
  const auto slot_marker = delayed_return ? marker * unit : 0;
  for (const bool taken : {false, true}) {
    sharc::Core core(program.memory());
    core.reset(visa, sharc::InstructionSet::visa);
    auto initial = core.registers();
    initial.dag[0][header_index].index = header_callee;
    initial.dag[0][endpoint_index].index = endpoint_callee;
    initial.pe[0].data[0][0] = taken ? unit : 0;
    initial.pe[0].data[0][1] = unit;
    initial.pe[0].data[0][7] = 2 * unit;
    fixture::install(core, image, initial);
    check(fixture::completed(core.run(2), 2, 5) && core.registers().pc == header_callee &&
              core.registers().pc_stack[1] == (call_tag | (visa + 5)) &&
              core.registers().loop_counter_stack[0] == 2,
          "mixed VISA DO lost its two-parcel CALL continuation or sampled early");
    const auto pending = core.save();
    check(fixture::completed(core.run(4), 4, 7) && core.registers().pc == visa + 9 &&
              core.registers().loop_counter_stack[0] == 1,
          "mixed VISA DO missed the first fetch sample after returning");
    check(fixture::completed(core.run(4), 4, taken ? 7 : 4) &&
              core.registers().pc == (taken ? endpoint_callee : visa + 3) &&
              (!taken || core.registers().pc_stack[1] == (call_tag | (visa + 3))),
          "VISA endpoint CALL did not select the live backedge");
    constexpr unsigned remainder_false = 9;
    constexpr unsigned cycles_taken = 28;
    constexpr unsigned cycles_false = 15;
    const auto remaining = taken ? remainder_taken : remainder_false;
    const auto cycles = taken ? cycles_taken : cycles_false;
    check(fixture::completed(core.run(remaining), remaining, cycles) &&
              core.registers().pc == visa + exit_offset && core.registers().pc_stack_pointer == 0 &&
              core.registers().loop_address_depth == 0 &&
              core.registers().pe[0].data[0][5] == 2 * unit &&
              core.registers().pe[0].data[0][6] == (taken ? 2 * unit : 0) &&
              core.registers().pe[0].data[0][8] == (taken ? slot_marker : 0),
          "mixed VISA DO lost an iteration, callee, continuation or stack frame");
    const auto end = core.state();
    core.restore(pending);
    check(core.run(8 + remaining).progress.instructions == 8 + remaining && core.state() == end,
          "mixed VISA DO calls changed after restoring their pending continuation");
  }
}

void visa_compact_register_moves() {
  constexpr std::uint32_t visa = 0x120200;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::array<std::uint16_t, 12> moves{
      0x0f82,
      0x8000, // R2 = -32768.
      0x0f84,
      0x7fff, // R4 = 32767.
      0x703f,
      0x01bf, // R3 = R2.
      0x7001,
      0x023f, // IF EQ R4 = R2.
      0x703f,
      0x13bf, // M7 = R2.
      0x0f80,
      0xffff // R0 = -1.
  };
  fixture::Program program(std::array{jump | visa});
  add_visa_code(program, visa, moves);
  const auto image = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  core.reset(fixture::code_address);
  (void)core.install(image, fixture::Program::variant_id);
  check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
        "failed to enter compact register moves");
  for (unsigned i = 1; i <= 6; ++i) {
    const auto result = core.run(1);
    check(!result.has_fault && result.progress.instructions == 1 &&
              core.registers().pc == visa + 2 * i,
          "compact register move did not advance two parcels");
  }
  const auto registers = core.registers();
  const auto &r = registers.pe[0].data[0];
  constexpr std::uint64_t minus_one = 0xffffffff00;
  constexpr std::uint64_t signed_minimum = 0xffff800000;
  constexpr std::uint64_t signed_maximum = 0x00007fff00;
  constexpr std::uint32_t modifier = 0xffff8000;
  check(r[0] == minus_one && r[2] == signed_minimum && r[3] == signed_minimum &&
            r[4] == signed_maximum && registers.dag[0][7].modifier == modifier,
        "compact register moves changed sign extension, the condition, or the DAG modifier");
}

void visa_register_compute() {
  constexpr std::uint32_t visa = 0x120540;
  constexpr std::uint64_t move = 0x703e81801432;     // R4 = R3 + R2, R3 = R1.
  constexpr std::uint64_t exchange = 0x79be02801552; // R5 = R5 + R2, R5 <-> S6.
  constexpr std::uint64_t unit = 0x100;
  constexpr std::uint64_t x1 = 0x0000000d31;
  constexpr std::uint64_t y1 = 0x00000011c6;
  constexpr std::uint64_t x5 = 0x000001237a;
  constexpr std::uint64_t y6 = 0x000004b891;
  constexpr std::uint64_t sum_y5 = 18 * unit;
  constexpr std::uint32_t simd = 1U << 21;
  fixture::Program program(std::array{std::uint64_t{0}});
  sharc::CodeSpan code;
  fixture::append(code, move);
  fixture::append(code, exchange);
  add_visa_code(program, visa, code.parcels);
  program.code.variants.front().entries.push_back(visa);
  for (const auto mode : fixture::numeric_modes) {
    const auto image = sharc::Core::compile(
        program.code, {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{simd}});
    sharc::Core core(program.memory(), mode);
    core.reset(visa, sharc::InstructionSet::visa);
    auto expected = core.registers();
    expected.mode1 = simd;
    auto &x = expected.pe[0].data[0];
    auto &y = expected.pe[1].data[0];
    x[1] = x1;
    y[1] = y1;
    x[2] = 3 * unit;
    y[2] = 7 * unit;
    x[3] = 2 * unit;
    y[3] = 5 * unit;
    x[5] = x5;
    y[5] = 11 * unit;
    y[6] = y6;
    fixture::install(core, image, expected);
    const auto start = core.save();
    const auto advance = [&](std::uint32_t pc, std::uint64_t clock) {
      constexpr unsigned parcels = 3;
      expected.pc = pc;
      expected.emuclk = clock;
      expected.faddr = pc + 4 * parcels;
      expected.daddr = pc + 2 * parcels;
    };

    x[4] = 5 * unit;
    y[4] = 12 * unit;
    x[3] = x[1];
    y[3] = y[1];
    advance(visa + 3, 1);
    check(fixture::completed(core.run(1), 1, 1) && core.registers() == expected,
          "VISA register move and compute did not sample the old raw operands");

    x[5] = y6;
    y[5] = sum_y5;
    y[6] = x5;
    advance(visa + 6, 2);
    check(fixture::completed(core.run(1), 1, 1) && core.registers() == expected,
          "VISA register exchange lost raw40 bits or compute writeback priority");
    const auto end = core.state();
    core.restore(start);
    check(fixture::completed(core.run(2), 2, 2) && core.state() == end,
          "VISA register moves changed under a combined grant");
  }
}

void visa_register_modify() {
  constexpr std::uint32_t visa = 0x120560;
  constexpr std::uint64_t with_compute =
      0x0441f2001412;                               // IF EQ R4 = R1 + R2, I13 = MODIFY(I15,M14).
  constexpr std::uint64_t compact = 0x043e433f0000; // I2 = MODIFY(I1,M0).
  constexpr std::uint64_t unit = 0x100;
  constexpr std::uint64_t inactive_result = 0x71;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint32_t dm = 0x90000;
  constexpr std::uint32_t pm = 0x94000;
  fixture::Program program(std::array{std::uint64_t{0}});
  sharc::CodeSpan code;
  fixture::append(code, with_compute);
  fixture::append(code, compact, fixture::Width::wide_word);
  add_visa_code(program, visa, code.parcels);
  program.code.variants.front().entries.push_back(visa);
  for (const auto mode : fixture::numeric_modes) {
    const auto image = sharc::Core::compile(
        program.code, {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{simd}});
    sharc::Core core(program.memory(), mode);
    core.reset(visa, sharc::InstructionSet::visa);
    auto initial = core.registers();
    initial.mode1 = simd;
    initial.pe[0].data[0][4] = inactive_result;
    initial.pe[1].astat = 1;
    initial.pe[1].data[0][1] = 5 * unit;
    initial.pe[1].data[0][2] = 7 * unit;
    initial.dag[0][15] = {.index = pm + 5, .length = 8, .base = pm};
    initial.dag[0][14].modifier = 4;
    initial.dag[0][1].index = dm;
    initial.dag[0][0].modifier = static_cast<std::uint32_t>(-1);
    fixture::install(core, image, initial);
    const auto start = core.save();

    const auto computed = core.run(1);
    const auto after = core.registers();
    check(fixture::completed(computed, 1, 1) && after.pc == visa + 3 &&
              after.pe[0].data[0][4] == inactive_result && after.pe[1].data[0][4] == 12 * unit &&
              after.dag[0][13].index == pm + 1 && after.dag[0][15] == initial.dag[0][15],
          "VISA register MODIFY lost the PEy predicate or the shared circular address");
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 5 &&
              core.registers().dag[0][2].index == dm - 1 &&
              core.registers().dag[0][1] == initial.dag[0][1],
          "compact VISA register MODIFY lost its signed modifier or advanced the wrong PC width");
    const auto end = core.state();
    core.restore(start);
    check(fixture::completed(core.run(2), 2, 2) && core.state() == end,
          "VISA register MODIFY changed under a combined grant");
  }
}

void flag_register_moves() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t visa = 0x120260;
  constexpr std::uint64_t classic_write = 0x707f3a800000; // FLAGS = R6.
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::array<std::uint16_t, 6> moves{
      0x707e,
      0xbabf, // FLAGS = R5.
      0x7041,
      0xbabf, // IF EQ FLAGS = R7.
      0x707f,
      0xbabf // FLAGS = R7.
  };
  constexpr std::uint32_t flag0_level = 1U;
  constexpr std::uint32_t flag0_output = 1U << 1;
  constexpr std::uint32_t flag1_level = 1U << 2;
  constexpr std::uint32_t flag2_sample = 1U << 4;
  constexpr std::uint32_t flag2_output = 1U << 5;
  constexpr std::uint32_t flag3_output = 1U << 7;
  constexpr auto new_directions = flag0_output | flag3_output;
  fixture::Program program(std::array{classic_write, jump | visa});
  add_visa_code(program, visa, moves);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    sharc::Registers initial;
    initial.pc = base;
    initial.flags = flag0_output | flag2_sample;
    auto &r = initial.pe[0].data[0];
    r[5] = std::uint64_t{new_directions} << 8;
    r[6] = std::uint64_t{flag0_output | flag0_level | flag1_level} << 8;
    r[7] = std::uint64_t{new_directions | flag2_output} << 8;
    fixture::install(core, native, initial);
    const auto start = core.save();
    check(fixture::completed(core.run(1), 1, 1) && core.flag_outputs() == flag0_output &&
              core.registers().flag_latches == flag0_level &&
              core.registers().flags == initial.flags,
          "ISA FLAGS move changed input samples or drove its output too early");
    check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa &&
              core.flag_outputs() == (flag0_output | flag0_level),
          "ISA FLAGS move failed to drive the selected pin");
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 2 &&
              core.flag_outputs() == (flag0_output | flag0_level) &&
              core.registers().flag_latches == 0 &&
              core.registers().flags == (new_directions | flag2_sample),
          "VISA FLAGS move did not retire its direction and level updates independently");
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 4 &&
              core.flag_outputs() == new_directions &&
              core.registers().flags == (new_directions | flag2_sample),
          "false VISA FLAGS move altered the preceding write or checked its inactive operand");
    const auto settled = core.state();
    core.restore(start);
    check(!core.run(4).has_fault && core.state() == settled &&
              core.flag_outputs() == new_directions,
          "batched FLAGS moves changed the retired or effective state");
    const auto refusal = core.run(1);
    check(refusal.has_fault && refusal.fault.reason == sharc::FaultReason::unsupported_feature &&
              refusal.fault.address == visa + 4 && refusal.fault.instruction_bits == 32 &&
              refusal.progress.instructions == 0 && core.flag_outputs() == new_directions &&
              core.registers() == settled.registers,
          "FLAGS move changed the same pin's direction and level");
  }
}

void flag_immediate_moves() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t visa = 0x120280;
  constexpr std::uint32_t level = 1;
  constexpr std::uint32_t output = 1U << 1;
  constexpr std::uint32_t input_sample = 1U << 2;
  constexpr std::uint32_t high_output = 1U << 31;
  constexpr auto directions = output | high_output;
  constexpr std::uint64_t classic_write = 0x0f7580000003; // FLAGS = 0x80000003.
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::array<std::uint16_t, 8> words{
      0x0f75,
      0x8000,
      0x0002, // FLAGS = 0x80000002.
      0x0ff5,
      0x0003, // FLAGS = 3.
      0x0001, // NOP.
      0x0ff5,
      0x0000 // FLAGS = 0. Changes FLAG0 direction and level.
  };
  fixture::Program program(std::array{classic_write, jump | visa});
  add_visa_code(program, visa, words);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    sharc::Registers initial;
    initial.pc = base;
    initial.flags = directions | input_sample;
    fixture::install(core, native, initial);
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == base + 1 &&
              core.registers().flag_latches == level && core.flag_outputs() == directions,
          "Classic FLAGS immediate lost the pending driver effect");
    check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa &&
              core.flag_outputs() == (directions | level),
          "Classic FLAGS immediate lost the upper direction bit");
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 3 &&
              core.registers().flag_latches == 0 && core.flag_outputs() == (directions | level),
          "full-width VISA FLAGS immediate applied too early or advanced the wrong width");
    const auto pending = core.save();
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 5 &&
              core.registers().flags == (output | input_sample) &&
              core.registers().flag_latches == level && core.flag_outputs() == directions,
          "compact VISA FLAGS immediate lost the older drive or the owner's input sample");
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 6 &&
              core.flag_outputs() == (output | level),
          "compact VISA FLAGS immediate did not settle after the next processor clock");
    const auto settled = core.state();
    core.restore(pending);
    check(fixture::completed(core.run(2), 2, 2) && core.state() == settled &&
              core.flag_outputs() == (output | level),
          "FLAGS immediate snapshot lost its pending driver order");
    const auto refusal = core.run(1);
    check(refusal.has_fault && refusal.fault.reason == sharc::FaultReason::unsupported_feature &&
              refusal.fault.address == visa + 6 && refusal.fault.instruction_bits == 32 &&
              refusal.progress.instructions == 0 && core.registers() == settled.registers &&
              core.flag_outputs() == (output | level),
          "FLAGS immediate changed the same pin's direction and level");
  }
}

constexpr sharc::InterruptRequest register_move_irq{.source = 8, .vector = 0x110};

void check_interrupt_register_moves(sharc::Core &core,
                                    std::uint32_t entry,
                                    sharc::InstructionSet set) {
  constexpr auto irq_mask = 1U << register_move_irq.source;
  constexpr unsigned other = 1U << 9;
  constexpr unsigned reserved = 1U << 7;
  constexpr unsigned mask_reset = 3;
  constexpr unsigned latch_reset = 1;
  constexpr unsigned register_shift = 8;
  constexpr unsigned interrupt_enable = 1U << 12;
  constexpr unsigned simd = 1U << 21;
  core.reset(entry, set);
  auto initial = core.registers();
  initial.mode1 = interrupt_enable | simd;
  initial.irptl = irq_mask | other | latch_reset;
  initial.pe[0].astat = 1; // EQ holds in PEx and NE holds in PEy.
  initial.pe[0].data[0][0] = (irq_mask | reserved) << register_shift;
  initial.pe[0].data[0][2] = (other | reserved) << register_shift;
  core.set_registers(initial);
  const auto width = set == sharc::InstructionSet::visa ? 2U : 1U;
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == entry + width &&
            core.registers().imask == (irq_mask | mask_reset) &&
            !core.interrupt_ready(register_move_irq),
        "conditional IMASK transfer omitted its readback or applied its effect early");

  const auto pending = core.save();
  check(fixture::completed(core.run(1), 1, 1) &&
            core.registers().imask == (irq_mask | mask_reset) &&
            core.interrupt_ready(register_move_irq),
        "PEy-only transfer changed IMASK or interfered with the older pending effect");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().irptl == (other | latch_reset) &&
            core.interrupt_latched(register_move_irq.source),
        "conditional IRPTL transfer changed preserved bits or cleared the IRQ early");
  check(fixture::completed(core.run(1), 1, 1) && !core.interrupt_latched(register_move_irq.source),
        "IRPTL transfer lost the deferred clear");
  const auto settled = core.state();
  core.restore(pending);
  check(fixture::completed(core.run(3), 3, 3) && core.state() == settled,
        "interrupt register transfer changed under grouped grants or snapshot replay");
}

void interrupt_register_moves() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t visa = 0x120300;
  constexpr std::uint64_t imask_set = 0x70003d800000;   // IF EQ IMASK = R0.
  constexpr std::uint64_t imask_clear = 0x7020bd800000; // IF NE IMASK = R1.
  constexpr std::uint64_t irptl_write = 0x70013d000000; // IF EQ IRPTL = R2.
  constexpr std::uint64_t rti = 0x0b3e00000000;
  constexpr std::array<std::uint16_t, 8> parcels{
      0x7000, 0x3dbf, 0x7020, 0xbdbf, 0x7001, 0x3d3f, 0x0001, 0x0081};
  fixture::Program program(std::array{imask_set, imask_clear, irptl_write, std::uint64_t{0}, idle});
  program.code.variants.front().entries.push_back(visa);
  program.code.variants.front().interrupt_vectors = {register_move_irq};
  program.add_span(register_move_irq.vector, std::array{rti});
  add_visa_code(program, visa, parcels);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    check_interrupt_register_moves(core, base, sharc::InstructionSet::isa);
    check_interrupt_register_moves(core, visa, sharc::InstructionSet::visa);
  }
}

void flag_absolute_memory_loads() {
  constexpr auto base = fixture::code_address;
  constexpr unsigned full_width = 48;
  constexpr std::uint32_t visa = 0x1202a0;
  constexpr std::uint32_t dm = 0x80420;
  constexpr std::uint32_t pm = 0x90500;
  constexpr std::uint32_t ram_id = 88;
  constexpr std::uint32_t level = 1;
  constexpr std::uint32_t output = 1U << 1;
  constexpr std::uint32_t input_sample = 1U << 2;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint64_t classic_load = 0x107500000000; // FLAGS = DM(address).
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::array<std::uint16_t, 7> words{
      0x12f5,
      0x0009,
      0x0500, // FLAGS = PM(0x90500) (LW).
      0x0001, // NOP.
      0x1075,
      0x0008,
      0x0421 // FLAGS = DM(0x80421). Changes FLAG0 direction and level.
  };
  fixture::Program program(std::array{classic_load | dm, jump | visa});
  add_visa_code(program, visa, words);
  auto &regions = program.code.variants.front().layout.regions;
  regions.push_back(fixture::normal_region(dm, 2, ram_id));
  regions.push_back({.space = sharc::MemorySpace::program,
                     .view = sharc::MemoryView::long_word,
                     .first = pm,
                     .count = 1,
                     .storage_id = ram_id,
                     .byte_offset = 8,
                     .byte_stride = 8,
                     .initialized = true});
  constexpr std::byte ignored_long_word_byte{0xff};
  std::array<std::byte, 16> storage{std::byte{3},
                                    {},
                                    {},
                                    {},
                                    std::byte{1},
                                    {},
                                    {},
                                    {},
                                    ignored_long_word_byte,
                                    ignored_long_word_byte,
                                    ignored_long_word_byte,
                                    ignored_long_word_byte,
                                    std::byte{2},
                                    {},
                                    {},
                                    {}};
  for (const auto mode : fixture::numeric_modes) {
    const auto native =
        sharc::Core::compile(program.code, {.mode = mode, .callbacks = {}, .mode1_context = simd});
    sharc::Core core(program.memory(ram_id, storage), mode);
    sharc::Registers initial;
    initial.pc = base;
    initial.mode1 = simd;
    initial.flags = output | input_sample;
    fixture::install(core, native, initial);
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == base + 1 &&
              core.registers().flags == initial.flags && core.registers().flag_latches == level &&
              core.flag_outputs() == output,
          "Classic FLAGS load lost its DM word or applied the driver too early");
    check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa &&
              core.flag_outputs() == (output | level),
          "Classic FLAGS load lost its pending output after the VISA transfer");
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 3 &&
              core.registers().flags == initial.flags && core.registers().flag_latches == 0 &&
              core.flag_outputs() == (output | level),
          "VISA FLAGS load did not select the high PM word or advance three parcels");
    const auto pending = core.save();
    check(fixture::completed(core.run(1), 1, 1) && core.flag_outputs() == output,
          "VISA FLAGS load did not apply after the following clock");
    const auto settled = core.state();
    core.restore(pending);
    check(fixture::completed(core.run(1), 1, 1) && core.state() == settled &&
              core.flag_outputs() == output,
          "VISA FLAGS load changed its pending effect under snapshot replay");
    const auto refusal = core.run(1);
    check(refusal.has_fault && refusal.fault.reason == sharc::FaultReason::unsupported_feature &&
              refusal.fault.address == visa + 4 && refusal.fault.instruction_bits == full_width &&
              refusal.progress.instructions == 0 && core.registers() == settled.registers &&
              core.flag_outputs() == output,
          "FLAGS memory load changed the same pin's direction and level");
  }
}

void flag_indexed_memory_loads() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t visa = 0x1202d0;
  constexpr std::uint32_t dm = 0x80420;
  constexpr std::uint32_t pm = 0x90500;
  constexpr std::uint32_t ram_id = 89;
  constexpr std::uint32_t output = 1U << 1;
  constexpr std::uint32_t level = 1;
  constexpr std::uint32_t input_sample = 1U << 2;
  constexpr std::uint32_t circular = 1U << 24;
  constexpr std::uint32_t modifier = 2;
  constexpr std::uint32_t length = 4;
  constexpr std::uint32_t wrapped = dm + modifier - length;
  constexpr std::uint32_t compact_displacement = 64;
  constexpr unsigned int pm_index = 9;
  constexpr unsigned int pm_modifier = 11;
  constexpr std::uint64_t classic_load = 0x52fe3a800000; // FLAGS = DM(I1,M3).
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::array<std::uint16_t, 8> words{
      0x42ff,
      0x3a80,
      0x0000, // FLAGS = PM(M11,I9).
      0x9208,
      0x3ac0, // FLAGS = DM(-64,I1).
      0x0001, // NOP.
      0x9208,
      0x3ac1 // FLAGS = DM(-63,I1). Changes direction and level.
  };
  fixture::Program program(std::array{classic_load, jump | visa});
  add_visa_code(program, visa, words);
  auto &regions = program.code.variants.front().layout.regions;
  regions.push_back(fixture::normal_region(wrapped - compact_displacement, 2, ram_id));
  auto classic = fixture::normal_region(dm, 1, ram_id);
  constexpr std::uint32_t classic_offset = 8;
  classic.byte_offset = classic_offset;
  regions.push_back(classic);
  constexpr std::uint32_t pm_offset = 16;
  regions.push_back({.space = sharc::MemorySpace::program,
                     .view = sharc::MemoryView::long_word,
                     .first = pm,
                     .count = 1,
                     .storage_id = ram_id,
                     .byte_offset = pm_offset,
                     .byte_stride = 8,
                     .initialized = true});
  constexpr auto upper_word_byte = std::byte{0xff};
  std::array<std::byte, pm_offset + sizeof(std::uint64_t)> storage{};
  storage.front() = std::byte{output | level};
  storage[classic_offset] = storage.front();
  storage[pm_offset] = std::byte{output};
  storage[pm_offset + sizeof(std::uint32_t)] = upper_word_byte;
  for (const auto mode : fixture::numeric_modes) {
    const auto native = sharc::Core::compile(
        program.code, {.mode = mode, .callbacks = {}, .mode1_context = circular});
    sharc::Core core(program.memory(ram_id, storage), mode);
    sharc::Registers initial;
    initial.pc = base;
    initial.mode1 = circular;
    initial.flags = output | input_sample;
    initial.dag[0][1].index = dm;
    initial.dag[0][1].base = dm - (length - 1);
    initial.dag[0][1].length = length;
    initial.dag[0][3].modifier = modifier;
    initial.dag[0][pm_index].index = pm - modifier;
    initial.dag[0][pm_modifier].modifier = modifier;
    fixture::install(core, native, initial);
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == base + 1 &&
              core.registers().dag[0][1].index == wrapped &&
              core.registers().flag_latches == level && core.flag_outputs() == output,
          "Classic indexed FLAGS load lost circular DAG writeback or published its driver early");
    check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa &&
              core.flag_outputs() == (output | level),
          "Classic indexed FLAGS load lost its pending driver at VISA entry");
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 3 &&
              core.registers().dag[0][pm_index].index == pm - modifier &&
              core.registers().flag_latches == 0 && core.registers().mode2 == initial.mode2 &&
              core.flag_outputs() == (output | level),
          "VISA full FLAGS load lost the low PM word, its address or its deadline");
    const auto pending = core.save();
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 5 &&
              core.registers().flags == initial.flags && core.registers().flag_latches == level &&
              core.registers().dag[0][1].index == wrapped && core.flag_outputs() == output,
          "VISA compact FLAGS load lost the signed offset, parcel width or prior driver");
    check(fixture::completed(core.run(1), 1, 1) && core.flag_outputs() == (output | level),
          "VISA compact FLAGS load failed to publish its driver after one clock");
    const auto settled = core.state();
    core.restore(pending);
    check(fixture::completed(core.run(2), 2, 2) && core.state() == settled &&
              core.flag_outputs() == (output | level),
          "VISA indexed FLAGS load changed driver or DAG state under replay");
    const auto fault = core.run(1);
    check(fault.has_fault && fault.fault.reason == sharc::FaultReason::unsupported_feature &&
              fault.fault.address == visa + 6 && fault.progress.instructions == 0 &&
              core.registers() == settled.registers,
          "VISA indexed FLAGS load accepted a conflicting direction and level change");
  }
}

void conditional_flag_memory_loads() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t visa = 0x1202e0;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint32_t az = 1;
  constexpr std::uint32_t output = 2;
  constexpr std::uint32_t high = 1;
  constexpr std::uint32_t pin_sample = 4;
  constexpr std::uint32_t dm = 0x80620;
  constexpr std::uint32_t pm = 0x90600;
  constexpr std::uint32_t unmapped = 0x9f000;
  constexpr std::uint32_t modifier = 2;
  constexpr unsigned int pm_index = 9;
  constexpr unsigned int pm_modifier = 11;
  constexpr auto ram_id = 91U;
  constexpr std::uint64_t classic = 0x52c03a800000; // IF EQ FLAGS = DM(I1,M3).
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::array<std::uint16_t, 4> words{
      0x42c1,
      0x3a80,
      0x0000, // IF EQ FLAGS = PM(M11,I9).
      0x0001  // NOP.
  };
  fixture::Program program(std::array{classic, jump | visa});
  add_visa_code(program, visa, words);
  auto &regions = program.code.variants.front().layout.regions;
  regions.push_back(fixture::normal_region(dm, 1, ram_id));
  constexpr std::uint32_t pm_offset = 8;
  regions.push_back({.space = sharc::MemorySpace::program,
                     .view = sharc::MemoryView::long_word,
                     .first = pm,
                     .count = 1,
                     .storage_id = ram_id,
                     .byte_offset = pm_offset,
                     .byte_stride = 8,
                     .initialized = true});
  std::array<std::byte, pm_offset + sizeof(std::uint64_t)> storage{};
  storage.front() = std::byte{output | high};
  storage[pm_offset] = std::byte{output};

  struct PredicateCase {
    std::uint32_t astat_x{};
    std::uint32_t astat_y{};
    std::uint32_t dm_source;
    std::uint32_t pm_source;
    std::uint32_t updated_index;
    std::uint32_t level{};
  };

  constexpr std::array cases{
      PredicateCase{.dm_source = unmapped, .pm_source = unmapped, .updated_index = unmapped},
      PredicateCase{.astat_y = az,
                    .dm_source = unmapped,
                    .pm_source = unmapped,
                    .updated_index = unmapped + modifier},
      PredicateCase{.astat_x = az,
                    .dm_source = dm,
                    .pm_source = pm,
                    .updated_index = dm + modifier,
                    .level = high},
      PredicateCase{.astat_x = az,
                    .astat_y = az,
                    .dm_source = dm,
                    .pm_source = pm,
                    .updated_index = dm + modifier,
                    .level = high},
  };
  for (const auto mode : fixture::numeric_modes) {
    const auto native =
        sharc::Core::compile(program.code, {.mode = mode, .callbacks = {}, .mode1_context = simd});
    for (const auto &item : cases) {
      sharc::Core core(program.memory(ram_id, storage), mode);
      sharc::Registers initial;
      initial.pc = base;
      initial.mode1 = simd;
      initial.flags = output | pin_sample;
      initial.pe[0].astat = item.astat_x;
      initial.pe[1].astat = item.astat_y;
      initial.dag[0][1].index = item.dm_source;
      initial.dag[0][3].modifier = modifier;
      initial.dag[0][pm_index].index = item.pm_source - modifier;
      initial.dag[0][pm_modifier].modifier = modifier;
      fixture::install(core, native, initial);
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == base + 1 &&
                core.registers().dag[0][1].index == item.updated_index &&
                core.registers().flags == initial.flags &&
                core.registers().flag_latches == item.level && core.flag_outputs() == output,
            "Conditional DM FLAGS load did not separate PEx transfer from either-lane DAG update");
      const auto driven = output | item.level;
      check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa &&
                core.flag_outputs() == driven,
            "Pending conditional FLAGS drive changed during Classic to VISA entry");
      const auto saved = core.save();
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 3 &&
                core.registers().dag[0][pm_index].index == item.pm_source - modifier &&
                core.registers().flags == initial.flags && core.registers().flag_latches == 0 &&
                core.flag_outputs() == driven,
            "Conditional VISA PM FLAGS load lost its predicate, index or effect delay");
      check(fixture::completed(core.run(1), 1, 1) && core.flag_outputs() == output,
            "Taken conditional VISA PM FLAGS load did not publish the new drive");
      const auto final = core.state();
      core.restore(saved);
      check(fixture::completed(core.run(2), 2, 2) && core.state() == final &&
                core.flag_outputs() == output,
            "Conditional VISA PM FLAGS load changed architectural state under replay");
    }
  }
}

namespace parallel_flags {

constexpr auto base = fixture::code_address;
constexpr std::uint32_t visa = 0x1202e0;
constexpr std::uint32_t simd = 1U << 21;
constexpr std::uint32_t output = 2;
constexpr std::uint32_t high = 1;
constexpr std::uint32_t dm = 0x80620;
enum class Source : std::uint8_t { indexed, forced_long, reg };

void check_lanes(sharc::Core &core,
                 const sharc::NativeImage &native,
                 bool use_visa,
                 bool select_x,
                 Source source) {
  constexpr std::uint32_t az = 1;
  constexpr std::uint32_t unmapped = 0x9f000;
  constexpr std::uint32_t modifier = 2;
  constexpr unsigned int word_shift = 8;
  const bool from_memory = source != Source::reg;
  sharc::Registers initial;
  initial.pc = base;
  initial.mode1 = simd;
  initial.flags = output;
  initial.pe[0].astat = select_x ? az : 0;
  initial.pe[1].astat = select_x ? 0 : az;
  initial.pe[0].data[0][1] = 1U << word_shift;
  initial.pe[0].data[0][2] = 4U << word_shift;
  if (!from_memory) { initial.pe[0].data[0][6] = (output | high) << word_shift; }
  initial.pe[1].data[0][1] = 3U << word_shift;
  initial.pe[1].data[0][2] = 4U << word_shift;
  initial.dag[0][1].index = select_x ? dm : unmapped;
  initial.dag[0][3].modifier = modifier;
  fixture::install(core, native, initial);
  if (use_visa) {
    check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
          "The entry jump did not preserve the predicates into VISA");
  }
  const auto saved = core.save();
  const auto next = use_visa ? visa + 3 : base + 1;
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == next,
        "Parallel FLAGS transfer did not retire");
  const auto &result = core.registers();
  const auto expected_x = select_x ? 5ULL << word_shift : initial.pe[0].data[0][6];
  const auto expected_y = select_x ? 0U : 7U << word_shift;
  check(result.pe[0].data[0][6] == expected_x && result.pe[1].data[0][6] == expected_y &&
            result.pe[0].astat == 0 && result.pe[1].astat == 0,
        "Parallel FLAGS load lost either compute lane or used new predicates");
  const auto expected_level = select_x ? high : 0;
  const auto advance = from_memory ? modifier : 0U;
  check(result.dag[0][1].index == initial.dag[0][1].index + advance &&
            result.flags == initial.flags && result.flag_latches == expected_level &&
            core.flag_outputs() == output,
        "FLAGS transfer used new predicates or published its driver before retirement");
  check(fixture::completed(core.run(1), 1, 1) && core.flag_outputs() == (output | expected_level),
        "Parallel FLAGS transfer lost its delayed pin state");
  const auto final = core.state();
  core.restore(saved);
  check(fixture::completed(core.run(2), 2, 2) && core.state() == final,
        "Parallel FLAGS transfer changed the instruction sequence under replay");
}

void transfer_with_compute(Source source) {
  constexpr auto ram_id = 91U;
  // IF EQ R6 = R1 + R2, FLAGS = DM(I1,M3).
  constexpr std::uint64_t natural_load = 0x52c03a801612;
  constexpr std::uint64_t register_move = 0x70413a801612; // IF EQ R6 = R1 + R2, FLAGS = R6.
  constexpr std::uint64_t force_bit = std::uint64_t{1} << 30;
  const bool force_long = source == Source::forced_long;
  const auto packet =
      source == Source::reg ? register_move : natural_load | (force_long ? force_bit : 0);
  constexpr std::uint64_t jump_to_visa = 0x063e00000000 | visa;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  const auto cells = force_long ? 2U : 1U;
  std::array<std::byte, sizeof(std::uint64_t)> storage{std::byte{output | high}};

  for (const bool use_visa : {false, true}) {
    fixture::Program program(std::array{use_visa ? jump_to_visa : packet, std::uint64_t{0}});
    if (use_visa) {
      sharc::CodeSpan body;
      fixture::append(body, packet);
      fixture::append(body, compact_nop, fixture::Width::short_word);
      add_visa_code(program, visa, body.parcels);
    }
    if (source != Source::reg) {
      program.code.variants.front().layout.regions.push_back(
          fixture::normal_region(dm, cells, ram_id));
    }
    for (const auto mode : fixture::numeric_modes) {
      const auto native = sharc::Core::compile(
          program.code, {.mode = mode, .callbacks = {}, .mode1_context = simd});
      for (const bool select_x : {false, true}) {
        const auto memory =
            source == Source::reg ? program.memory() : program.memory(ram_id, storage);
        sharc::Core core(memory, mode);
        check_lanes(core, native, use_visa, select_x, source);
      }
    }
  }
}

}

void flag_toggle_feedback() {
  constexpr std::uint32_t visa = 0x130680;
  constexpr std::uint32_t low_pin = 1U;
  constexpr std::uint32_t high_pin = 1U << 30;
  constexpr std::uint32_t retained_pin = 1U << 10;
  constexpr std::uint32_t input_sample = 1U << 4;
  constexpr auto directions = (low_pin | high_pin | retained_pin) << 1;
  constexpr std::uint64_t toggle = 0x144500000000 | low_pin | high_pin;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::array words{toggle, nop, nop, nop, nop, toggle, nop};
  fixture::Program program(words);
  sharc::CodeSpan body;
  for (const auto word : words) {
    if (word == nop) {
      fixture::append(body, compact_nop, fixture::Width::short_word);
    } else {
      fixture::append(body, word);
    }
  }
  add_visa_code(program, visa, body.parcels);
  program.code.variants.front().entries.push_back(visa);
  for (const auto arithmetic : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, arithmetic);
    for (const auto isa : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      sharc::Core core(program.memory(), arithmetic);
      (void)core.install(native, fixture::Program::variant_id);
      const auto entry = isa == sharc::InstructionSet::visa ? visa : fixture::code_address;
      core.reset(entry, isa);
      auto initial = core.registers();
      initial.flags = directions | high_pin | input_sample;
      initial.flag_latches = retained_pin;
      core.set_registers(initial);
      check(fixture::completed(core.run(1), 1, 1) && core.registers().flags == initial.flags &&
                core.registers().flag_latches == (retained_pin | low_pin) &&
                core.flag_outputs() == (directions | retained_pin),
            "FLAGS toggle used the latch instead of the sampled pin or changed its driver early");
      const auto pending = core.save();
      const auto apply_feedback = [&] {
        check(fixture::completed(core.run(4), 4, 4) &&
                  core.flag_outputs() == (directions | retained_pin | low_pin),
              "Toggled FLAGS drive missed its effective boundary");
        auto feedback = core.registers();
        feedback.flags = directions | low_pin | input_sample;
        core.set_registers(feedback);
      };
      apply_feedback();
      check(fixture::completed(core.run(1), 1, 1) &&
                core.registers().flag_latches == (retained_pin | high_pin) &&
                core.flag_outputs() == (directions | retained_pin | low_pin),
            "Second FLAGS toggle lost owner feedback or changed its driver early");
      check(fixture::completed(core.run(1), 1, 1) &&
                core.flag_outputs() == (directions | retained_pin | high_pin),
            "Second FLAGS toggle failed to publish the new latch");
      const auto final = core.state();
      core.restore(pending);
      apply_feedback();
      check(fixture::completed(core.run(2), 2, 2) && core.state() == final,
            "FLAGS toggle changed the sampled or effective state on replay");
      core.reset(entry, isa);
      initial.flags &= ~(low_pin << 1);
      core.set_registers(initial);
      const auto stopped = core.run(1);
      check(stopped.has_fault && stopped.fault.reason == sharc::FaultReason::unsupported_feature &&
                stopped.fault.address == entry && stopped.progress.instructions == 0 &&
                core.registers().flag_latches == retained_pin,
            "FLAGS toggle changed outputs when one selected pin was an input");
    }
  }
}

constexpr std::uint32_t flag_compute_visa = 0x130680;
constexpr std::uint32_t flag_compute_directions = 0x22;
constexpr std::uint32_t flag_compute_levels = 0x55;
constexpr unsigned flag_compute_simd = 1U << 21;
constexpr unsigned flag_compute_count = 8;

void check_flag_compute(sharc::Core &core, unsigned first, unsigned end, std::uint32_t samples) {
  constexpr std::array<std::uint64_t, 2> sums{42U << 8, 13U << 8};
  const bool simd = core.registers().mode1 == flag_compute_simd;
  for (auto index = first; index < end; ++index) {
    const auto old = core.registers();
    check(fixture::completed(core.run(1), 1, 1), "FLAG predicate changed compute timing");
    const auto next = core.registers();
    const auto pin = index / 2;
    const bool high = (samples & (1U << (2 * pin))) != 0;
    const bool selected = high != (index % 2 != 0);
    for (unsigned lane = 0; lane < sums.size(); ++lane) {
      const bool active = selected && (lane == 0 || simd);
      const auto expected = active ? sums[lane] : raw_seed;
      check(next.pe[lane].data[0][index] == expected &&
                (active || next.pe[lane].astat == old.pe[lane].astat),
            "FLAG compute used a latch, wrong pin, complement or lane");
    }
  }
}

void exercise_flag_compute(sharc::Core &core,
                           bool simd,
                           sharc::InstructionSet isa,
                           std::uint32_t first_samples) {
  const auto entry = isa == sharc::InstructionSet::visa ? flag_compute_visa : fixture::code_address;
  core.reset(entry, isa);
  auto initial = core.registers();
  initial.mode1 = simd ? flag_compute_simd : 0;
  initial.flags = flag_compute_directions | first_samples;
  initial.flag_latches = flag_compute_levels;
  constexpr std::array<std::uint64_t, 2> inputs_left{17U << 8, 10U << 8};
  constexpr std::array<std::uint64_t, 2> inputs_right{25U << 8, 3U << 8};
  for (unsigned lane = 0; lane < inputs_left.size(); ++lane) {
    auto &data = initial.pe[lane].data[0];
    std::fill_n(data.begin(), flag_compute_count, raw_seed);
    data[8] = inputs_left[lane];
    data[9] = inputs_right[lane];
  }
  core.set_registers(initial);
  constexpr unsigned split = flag_compute_count / 2;
  check_flag_compute(core, 0, split, first_samples);
  const auto boundary = core.save();
  const auto second_samples = first_samples ^ flag_compute_levels;
  const auto resume = [&] {
    auto owner = core.registers();
    owner.flags = flag_compute_directions | second_samples;
    core.set_registers(owner);
    check_flag_compute(core, split, flag_compute_count, second_samples);
  };
  resume();
  const auto final = core.state();
  core.restore(boundary);
  resume();
  check(core.state() == final, "FLAG compute lost owner-sample replay");
}

void flag_predicated_compute() {
  constexpr unsigned condition_shift = 33;
  constexpr auto condition_mask = std::uint64_t{31} << condition_shift;
  std::array<std::uint64_t, flag_compute_count> words{};
  sharc::CodeSpan full_visa;
  for (unsigned index = 0; index < words.size(); ++index) {
    const auto code = 9U + (index / 2) + (16U * (index % 2));
    words[index] =
        (fixture::add(index, 8, 9) & ~condition_mask) | (std::uint64_t{code} << condition_shift);
    fixture::append(full_visa, words[index]);
  }
  fixture::Program program(words);
  add_visa_code(program, flag_compute_visa, full_visa.parcels);
  program.code.variants.front().entries.push_back(flag_compute_visa);
  for (const auto arithmetic : fixture::numeric_modes) {
    const auto native =
        sharc::Core::compile(program.code,
                             {.mode = arithmetic,
                              .callbacks = {},
                              .mode1_contexts = std::vector{0U, flag_compute_simd}});
    for (const auto isa : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      sharc::Core core(program.memory(), arithmetic);
      (void)core.install(native, fixture::Program::variant_id);
      for (const bool simd : {false, true}) {
        for (const auto first_samples : {0x11U, 0x44U}) {
          exercise_flag_compute(core, simd, isa, first_samples);
        }
      }
    }
  }
}

enum class FlagRegisterMove : std::uint8_t { parallel, compact };
constexpr std::uint32_t flag_move_visa = 0x130720;

void check_flag_register_move(sharc::Core &core, FlagRegisterMove form, bool selected) {
  const auto before = core.registers();
  check(fixture::completed(core.run(1), 1, 1), "FLAG register move changed instruction timing");
  const auto after = core.registers();
  const bool parallel = form == FlagRegisterMove::parallel;
  const unsigned source = parallel ? 1U : 2U;
  constexpr std::array<std::uint64_t, 2> sums{5U << 8, 12U << 8};
  for (unsigned lane = 0; lane < sums.size(); ++lane) {
    const bool active = selected && (lane == 0 || before.mode1 == flag_compute_simd);
    const auto &old_data = before.pe[lane].data[0];
    const auto &data = after.pe[lane].data[0];
    const auto move = active ? old_data[source] : old_data[3];
    const bool computes = active && parallel;
    const auto compute = computes ? sums[lane] : old_data[4];
    check(data[3] == move && data[4] == compute &&
              (computes || after.pe[lane].astat == before.pe[lane].astat),
          "FLAG register move lost its pin predicate, lane or parallel operand");
  }
}

void exercise_flag_register_moves(sharc::Core &core,
                                  bool simd,
                                  sharc::InstructionSet isa,
                                  bool high) {
  constexpr std::uint32_t pin = 1U << 4;
  constexpr std::uint64_t source_x = 0x0000000d31;
  constexpr std::uint64_t source_y = 0x00000011c6;
  core.reset(isa == sharc::InstructionSet::visa ? flag_move_visa : fixture::code_address, isa);
  auto state = core.registers();
  state.mode1 = simd ? flag_compute_simd : 0;
  state.flags = (pin << 1) | (high ? pin : 0);
  state.flag_latches = high ? 0 : pin;
  state.pe[0].astat = 1;
  auto &x = state.pe[0].data[0];
  auto &y = state.pe[1].data[0];
  x[1] = source_x;
  y[1] = source_y;
  x[2] = 3U << 8;
  y[2] = 7U << 8;
  x[3] = 2U << 8;
  y[3] = 5U << 8;
  x[4] = raw_seed;
  y[4] = raw_seed;
  core.set_registers(state);
  check_flag_register_move(core, FlagRegisterMove::parallel, high);
  check_flag_register_move(core, FlagRegisterMove::parallel, !high);
  if (isa == sharc::InstructionSet::visa) {
    check_flag_register_move(core, FlagRegisterMove::compact, high);
    check_flag_register_move(core, FlagRegisterMove::compact, !high);
    check(core.registers().pc == flag_move_visa + 10,
          "FLAG register moves lost the VISA parcel boundary");
  }
}

void flag_predicated_register_moves() {
  constexpr std::uint64_t positive = 0x701681801432; // IF FLAG2_IN R4 = R3 + R2, R3 = R1.
  constexpr std::uint64_t negative = 0x703681801432; // IF NOT FLAG2_IN with the same operations.
  fixture::Program program(std::array{positive, negative});
  sharc::CodeSpan body;
  fixture::append(body, positive);
  fixture::append(body, negative);
  // Type 5b IF FLAG2_IN / IF NOT FLAG2_IN R3 = R2.
  constexpr std::array<std::uint16_t, 4> compact{0x7017, 0x01bf, 0x7037, 0x01bf};
  body.parcels.insert(body.parcels.end(), compact.begin(), compact.end());
  add_visa_code(program, flag_move_visa, body.parcels);
  program.code.variants.front().entries.push_back(flag_move_visa);
  for (const auto numeric : fixture::numeric_modes) {
    const auto image = sharc::Core::compile(
        program.code,
        {.mode = numeric, .callbacks = {}, .mode1_contexts = std::vector{0U, flag_compute_simd}});
    sharc::Core core(program.memory(), numeric);
    (void)core.install(image, fixture::Program::variant_id);
    for (const auto isa : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      for (const bool simd : {false, true}) {
        exercise_flag_register_moves(core, simd, isa, false);
        exercise_flag_register_moves(core, simd, isa, true);
      }
    }
  }
}

constexpr auto flag_jump_visa = 0x1307e0U;
constexpr auto flag_jump_width = 3U;
constexpr auto flag_jump_visa_target = flag_jump_visa + (3U * flag_jump_width) + 1U;
constexpr auto flag_jump_isa_target = fixture::code_address + 4U;

void check_direct_flag_transfer(sharc::Core &core,
                                sharc::InstructionSet set,
                                bool pin_high,
                                bool taken,
                                bool writes_flags,
                                bool calls) {
  constexpr auto flag0_output = 2U;
  constexpr auto flag0_level = 1U;
  constexpr auto call_tag = 1U << 24;
  const bool visa = set == sharc::InstructionSet::visa;
  core.reset(visa ? flag_jump_visa : fixture::code_address, set);
  auto before = core.registers();
  before.mode1 = flag_compute_simd;
  before.flags = flag0_output | (pin_high ? flag0_level : 0U);
  before.flag_latches = pin_high ? 0U : flag0_level;
  core.set_registers(before);
  const auto begin = core.save();
  check(fixture::completed(core.run(2), 2, 2), "The pin branch prefix did not retire");
  const auto pending = core.save();
  const auto pc = visa ? flag_jump_visa_target : flag_jump_isa_target;
  const auto expected_pc = taken ? pc : pc - 1U;
  const bool saves_return = taken && calls;
  const auto cycles = (taken ? 4U : 1U) + static_cast<unsigned>(writes_flags);
  check(fixture::completed(core.run(1), 1, cycles) && core.registers().pc == expected_pc &&
            core.registers().pc_stack_pointer == static_cast<unsigned>(saves_return) &&
            (!saves_return || core.registers().pc_stack[0] == (call_tag | (pc - 1U))),
        "Direct FLAG transfer lost its pin decision, interlock or continuation");
  const auto expected = core.state();
  core.restore(pending);
  check(fixture::completed(core.run(1), 1, cycles) && core.state() == expected,
        "Direct FLAG transfer lost the preceding write on snapshot replay");
  core.restore(begin);
  check(fixture::completed(core.run(3), 3, 2U + cycles) && core.state() == expected,
        "Direct FLAG transfer changed across instruction grants");
}

void direct_flag_transfers(bool calls) {
  constexpr std::uint64_t set_flag0 = 0x140500000001; // BIT SET FLAGS 1.
  constexpr std::uint64_t add = 0x023e00001412;       // R4 = R1 + R2.
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t jump = 0x060000000000;
  constexpr std::uint64_t call = 1ULL << 39;
  constexpr std::uint64_t flag0_in = 0x001200000000;
  constexpr std::uint64_t invert = 0x002000000000;
  for (const bool inverted : {false, true}) {
    const auto branch = jump | flag0_in | (inverted ? invert : 0) | (calls ? call : 0);
    for (const bool writes_flags : {false, true}) {
      const auto first = writes_flags ? set_flag0 : add;
      fixture::Program program(std::array{
          first, add, branch | flag_jump_isa_target, std::uint64_t{0}, std::uint64_t{0}});
      sharc::CodeSpan body;
      fixture::append(body, first);
      fixture::append(body, add);
      fixture::append(body, branch | flag_jump_visa_target);
      fixture::append(body, compact_nop, fixture::Width::short_word);
      fixture::append(body, compact_nop, fixture::Width::short_word);
      add_visa_code(program, flag_jump_visa, body.parcels);
      program.code.variants.front().entries.push_back(flag_jump_visa);

      for (const auto mode : fixture::numeric_modes) {
        const auto image = sharc::Core::compile(
            program.code, {.mode = mode, .callbacks = {}, .mode1_context = flag_compute_simd});
        sharc::Core core(program.memory(), mode);
        static_cast<void>(core.install(image, fixture::Program::variant_id));
        for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
          for (const bool pin_high : {false, true}) {
            check_direct_flag_transfer(
                core, set, pin_high, pin_high != inverted, writes_flags, calls);
          }
        }
      }
    }
  }
}

void classic_delayed_flag_transfer(bool calls) {
  constexpr auto base = fixture::code_address;
  constexpr auto continuation = base + 3;
  constexpr auto target = base + 5;
  constexpr auto pin = 1U;
  constexpr auto call_tag = 1U << 24;
  constexpr std::uint64_t jump = 0x061204000000; // IF FLAG0_IN JUMP (DB).
  constexpr std::uint64_t call = 1ULL << 39;
  constexpr std::uint64_t rts = 0x0a3e00000000;
  constexpr std::uint64_t one = 1U << 8;
  fixture::Program program(std::array{jump | (calls ? call : 0U) | target,
                                      fixture::add(5, 5, 1),
                                      fixture::add(6, 6, 1),
                                      idle,
                                      std::uint64_t{0},
                                      rts});
  const auto image = sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = 0});
  for (const bool taken : {false, true}) {
    sharc::Core core(program.memory());
    sharc::Registers initial;
    initial.pc = base;
    initial.flags = taken ? pin : 0U;
    initial.pe[0].data[0][1] = one;
    fixture::install(core, image, initial);
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == base + 1,
          "Classic FLAG transfer lost its first delay slot");
    auto feedback = core.registers();
    feedback.flags ^= pin;
    core.set_registers(feedback);
    check(fixture::completed(core.run(2), 2, taken ? 3U : 2U) &&
              core.registers().pc == (taken ? target : continuation) &&
              core.registers().pe[0].data[0][5] == one && core.registers().pe[0].data[0][6] == one,
          "Classic FLAG transfer changed its issued decision or skipped a delay slot");
    const bool returns = calls && taken;
    check(core.registers().pc_stack_pointer == static_cast<unsigned>(returns) &&
              (!returns || core.registers().pc_stack[0] == (call_tag | continuation)),
          "Classic FLAG CALL lost its tagged return frame");
    if (returns) {
      check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == continuation &&
                core.registers().pc_stack_pointer == 0,
            "Classic FLAG CALL did not return beyond both delay slots");
    }
  }
}

void classic_indirect_flag_jump() {
  constexpr auto entry = fixture::code_address;
  constexpr auto target = entry + 4;
  constexpr unsigned offset = 3U;
  constexpr unsigned flag1 = 1U << 2;
  constexpr unsigned reg = 4U;
  constexpr std::uint64_t marker = 0x2aU;
  constexpr unsigned register_shift = 8;
  constexpr std::uint64_t jump = 0x083400000000; // IF NOT FLAG1_IN JUMP (M8,I8).
  fixture::Program program(std::array{
      jump, fixture::immediate(reg, 0), idle, std::uint64_t{0}, fixture::immediate(reg, marker)});
  program.code.variants.front().entries.push_back(target);
  const auto image = sharc::Core::compile(program.code, {.callbacks = {}, .mode1_context = 0});
  for (const bool taken : {false, true}) {
    sharc::Core core(program.memory());
    sharc::Registers initial;
    initial.pc = entry;
    initial.flags = taken ? 0U : flag1;
    initial.dag[0][8].index = target + offset;
    initial.dag[0][8].modifier = 0U - offset;
    fixture::install(core, image, initial);
    check(fixture::completed(core.run(1), 1, taken ? 4U : 1U) &&
              core.registers().pc == (taken ? target : entry + 1) &&
              core.registers().dag[0][8] == initial.dag[0][8] &&
              core.registers().pc_stack_pointer == 0,
          "Classic indirect FLAG JUMP selected the wrong successor or changed its DAG");
    check(fixture::completed(core.run(1), 1, 1) &&
              core.registers().pe[0].data[0][reg] == (taken ? marker << register_shift : 0U),
          "Classic indirect FLAG JUMP did not execute the selected successor");
  }
}

struct FlagReturn {
  sharc::InstructionSet set;
  std::uint32_t entry, target, tag;
};

void check_flag_return(sharc::Core &core,
                       const sharc::NativeImage &image,
                       FlagReturn locations,
                       std::uint32_t mode,
                       bool taken) {
  constexpr unsigned flag0 = 1U;
  constexpr unsigned zero = 1U;
  core.reset(locations.entry, locations.set);
  sharc::Registers initial;
  initial.pc = locations.entry;
  initial.mode1 = mode;
  initial.flags = taken ? flag0 : 0U;
  initial.pe[0].astat = taken ? 0U : zero;
  initial.pe[1].astat = initial.pe[0].astat;
  initial.pc_stack_pointer = 1;
  initial.pc_stack[0] = locations.target | locations.tag;
  fixture::install(core, image, initial);
  const auto before = core.save();
  const auto cycles = taken ? 4U : 1U;
  check(fixture::completed(core.run(1), 1, cycles) &&
            core.registers().pc == (taken ? locations.target : locations.entry + 1) &&
            core.registers().pc_stack_pointer == (taken ? 0U : 1U) &&
            (taken || core.registers().pc_stack[0] == initial.pc_stack[0]),
        "FLAG RTS chose the wrong instruction boundary or changed an untaken stack");
  const auto returned = core.state();
  core.restore(before);
  check(fixture::completed(core.run(1), 1, cycles) && core.state() == returned,
        "FLAG RTS changed its decision after snapshot restore");
}

void set_loop_pin(sharc::Core &core, std::uint32_t pin, bool high) {
  auto registers = core.registers();
  registers.flags = (registers.flags & ~pin) | (high ? pin : 0U);
  core.set_registers(registers);
}

void check_flag_loop(sharc::Core &core, std::uint32_t entry, unsigned width, bool inverted) {
  constexpr std::uint32_t pin = 1U << 2;
  constexpr unsigned raw_shift = 8;
  auto registers = core.registers();
  registers.mode1 = flag_compute_simd;
  registers.flags = inverted ? pin : 0U;
  registers.flag_latches = inverted ? 0U : pin;
  registers.pe[0].data[0][0] = 0;
  registers.pe[1].data[0][0] = 0;
  registers.pe[0].data[0][1] = 1U << raw_shift;
  registers.pe[1].data[0][1] = 2U << raw_shift;
  core.set_registers(registers);
  const auto head = entry + width;
  const auto sample = entry + (4 * width);
  const auto after = entry + (7 * width);
  check(fixture::completed(core.run(4), 4, 4) && core.registers().pc == sample &&
            core.registers().loop_address_depth == 1,
        "DO UNTIL FLAG set up its saved loop and reached the E-2 sample");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().loop_address_depth == 1,
        "DO UNTIL FLAG sampled the opposite latch instead of the pin");
  set_loop_pin(core, pin, !inverted);
  check(fixture::completed(core.run(2), 2, 2) && core.registers().pc == head,
        "pin change after E-2 changed the selected loop backedge");
  check(fixture::completed(core.run(3), 3, 3) && core.registers().pc == sample,
        "repeated DO body did not reach the next pin sample");
  const auto before_sample = core.save();
  const auto complete = [&] {
    check(fixture::completed(core.run(1), 1, 1) && core.registers().loop_address_depth == 0 &&
              core.registers().pc_stack_pointer == 0,
          "DO UNTIL FLAG did not pop the frame at the qualifying E-2 sample");
    set_loop_pin(core, pin, inverted);
    check(fixture::completed(core.run(2), 2, 4) && core.registers().pc == after &&
              core.registers().pe[0].data[0][0] == (4U << raw_shift) &&
              core.registers().pe[1].data[0][0] == (8U << raw_shift),
          "DO UNTIL FLAG misrouted its buffered tail or skipped either SIMD lane");
  };
  complete();
  const auto final = core.state();
  core.restore(before_sample);
  complete();
  check(core.state() == final, "DO UNTIL FLAG changed its sequencer state on replay");
}

void flag_terminated_loop() {
  constexpr std::uint64_t setup = 0x0e1400000000; // DO UNTIL FLAG1_IN.
  constexpr std::uint64_t negate = 1ULL << 37;
  constexpr std::uint32_t visa_entry = 0x130800;
  constexpr unsigned classic_width = 1;
  constexpr unsigned visa_width = 3;
  constexpr unsigned body_words = 6;
  constexpr auto nop = std::uint64_t{0};
  const auto add = fixture::add(0, 0, 1);
  for (const bool inverted : {false, true}) {
    const auto opcode = setup | (inverted ? negate : 0);
    const std::array words{opcode | body_words, add, nop, nop, nop, nop, add, nop};
    fixture::Program program(words);
    sharc::CodeSpan visa;
    const auto endpoint = static_cast<std::uint64_t>(body_words) * visa_width;
    fixture::append(visa, opcode | endpoint, fixture::Width::full_word);
    for (const auto word : std::span(words).subspan(1)) {
      fixture::append(visa, word, fixture::Width::full_word);
    }
    add_visa_code(program, visa_entry, visa.parcels);
    program.code.variants.front().entries.push_back(visa_entry);
    for (const auto mode : fixture::numeric_modes) {
      const auto native = sharc::Core::compile(
          program.code,
          {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, flag_compute_simd}});
      sharc::Core core(program.memory(), mode);
      (void)core.install(native, fixture::Program::variant_id);
      core.reset(fixture::code_address);
      check_flag_loop(core, fixture::code_address, classic_width, inverted);
      core.reset(visa_entry, sharc::InstructionSet::visa);
      check_flag_loop(core, visa_entry, visa_width, inverted);
    }
  }
}

void flag_return() {
  constexpr auto classic_entry = fixture::code_address;
  constexpr auto classic_target = classic_entry + 2;
  constexpr std::uint32_t visa_entry = 0x1202a0;
  constexpr auto visa_target = visa_entry + 2;
  constexpr unsigned simd = 1U << 21;
  constexpr unsigned call_tag = 1U << 24;
  constexpr std::uint64_t classic_rts = 0x0a1200000000; // IF FLAG0_IN RTS.
  constexpr std::array<std::uint16_t, 3> visa{0x0a92, 0x0001, 0x0001};
  fixture::Program program(std::array{classic_rts, std::uint64_t{0}, idle});
  program.code.variants.front().entries = {classic_entry, classic_target, visa_entry, visa_target};
  add_visa_code(program, visa_entry, visa);
  const auto image = sharc::Core::compile(
      program.code, {.callbacks = {}, .mode1_contexts = std::vector{0U, simd}});
  constexpr std::array locations{FlagReturn{.set = sharc::InstructionSet::isa,
                                            .entry = classic_entry,
                                            .target = classic_target,
                                            .tag = 0U},
                                 FlagReturn{.set = sharc::InstructionSet::visa,
                                            .entry = visa_entry,
                                            .target = visa_target,
                                            .tag = call_tag}};
  for (const auto location : locations) {
    for (const auto mode : {0U, simd}) {
      for (const bool taken : {true, false}) {
        sharc::Core core(program.memory());
        check_flag_return(core, image, location, mode, taken);
      }
    }
  }
}

void visa_compact_compute() {
  constexpr std::uint32_t visa = 0x120220;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::array<std::uint16_t, 5> words{
      0x0184,
      0x0012, // R0 = R1 AND R2 (TYPE 2b).
      0xcc12, // R1 = R1 AND R2.
      0xcd13, // R1 = R1 OR R3.
      0xc411  // R1 = NOT R1.
  };
  fixture::Program program(std::array{jump | visa});
  add_visa_code(program, visa, words);
  const auto image = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  (void)core.install(image, fixture::Program::variant_id);
  constexpr std::array<std::uint64_t, 4> x{0, 0xffffaaaa00, 0x1234567800, 0x8000000100};
  constexpr std::array<std::uint64_t, 4> y{0, 0xff0000ff00, 0x1000f0f000, 0x0000000200};
  constexpr std::uint64_t and_x = 0x1234022800;
  constexpr std::uint64_t and_y = 0x100000f000;
  constexpr std::uint64_t final_x = 0x6dcbfdd600;
  constexpr std::uint64_t final_y = 0xefffff0d00;
  for (const auto mode : {0U, simd}) {
    core.reset(fixture::code_address);
    auto registers = core.registers();
    registers.mode1 = mode;
    std::ranges::copy(x, registers.pe[0].data[0].begin());
    std::ranges::copy(y, registers.pe[1].data[0].begin());
    core.set_registers(registers);
    check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
          "failed to enter compact compute");
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 2 &&
              core.registers().pe[0].data[0][0] == and_x,
          "Type 2b treated packed compute bits as a predicate");
    constexpr unsigned count = 3;
    check(fixture::completed(core.run(count), count, count) &&
              core.registers().pc == visa + words.size(),
          "Type 2c compute did not advance one parcel per instruction");
    const auto after = core.registers();
    check(after.pe[0].data[0][1] == final_x &&
              after.pe[1].data[0][0] == (mode == simd ? and_y : y[0]) &&
              after.pe[1].data[0][1] == (mode == simd ? final_y : y[1]),
          "compact compute lost unconditional execution or lane selection");
  }
}

void visa_immediate_shift() {
  constexpr std::uint32_t visa = 0x120300;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::array<std::uint16_t, 7> words{
      0x023e,
      0,
      0x0532, // R3 = LSHIFT R2 BY 5.
      0x0001, // Compact NOP.
      0x023e,
      1,
      0xfc42 // R4 = ASHIFT R2 BY -4.
  };
  fixture::Program program(std::array{jump | visa});
  add_visa_code(program, visa, words);
  const auto image = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  (void)core.install(image, fixture::Program::variant_id);
  core.reset(fixture::code_address);
  auto registers = core.registers();
  constexpr std::uint64_t input = 0x8123456700;
  registers.pe[0].data[0][2] = input;
  core.set_registers(registers);
  check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
        "failed to enter the uncompressed VISA shifts");
  constexpr std::uint64_t shifted_left = 0x2468ace000;
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 3 &&
            core.registers().pe[0].data[0][3] == shifted_left,
        "VISA Type 6a LSHIFT did not retire three parcels or lost the shifted bits");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 4,
        "compact successor did not retire immediately after the uncompressed shift");
  constexpr std::uint64_t shifted_right = 0xf812345600;
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + words.size() &&
            core.registers().pe[0].data[0][2] == input &&
            core.registers().pe[0].data[0][4] == shifted_right,
        "VISA Type 6a ASHIFT lost the negative immediate, sign, or source");
}

void visa_immediate_shift_memory() {
  constexpr std::uint32_t visa = 0x120500;
  constexpr std::uint32_t dm = 0x90300;
  constexpr std::uint32_t storage = 11;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint64_t bit_set_opcode = 0x30;
  constexpr auto packet = (std::uint64_t{8} << 44) | (std::uint64_t{3} << 41) |
                          (std::uint64_t{2} << 38) | (std::uint64_t{1} << 31) |
                          (std::uint64_t{6} << 23) | (bit_set_opcode << 16) |
                          (std::uint64_t{7} << 8) | (std::uint64_t{6} << 4) | 5;
  constexpr std::array<std::uint16_t, 4> words{static_cast<std::uint16_t>(packet >> 32),
                                               static_cast<std::uint16_t>(packet >> 16),
                                               static_cast<std::uint16_t>(packet),
                                               0x0001};
  // IF EQ R6 = BSET R5 BY 7, DM(I3,M2) = R6, followed by a compact NOP.
  constexpr std::uint64_t x_source = 0x1020304000;
  constexpr std::uint64_t y_source = 0x0102030400;
  constexpr std::uint64_t x_old = 0x7733221100;
  constexpr std::uint64_t y_old = 0x8765432100;
  constexpr std::uint64_t x_result = 0x102030c000;
  constexpr std::uint64_t y_result = 0x0102038400;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::array stored{std::byte{0x11},
                              std::byte{0x22},
                              std::byte{0x33},
                              std::byte{0x77},
                              std::byte{0x21},
                              std::byte{0x43},
                              std::byte{0x65},
                              std::byte{0x87}};
  fixture::Program program(std::array{jump | visa});
  add_visa_code(program, visa, words);
  program.code.variants.front().layout.regions.push_back(fixture::normal_region(dm, 2, storage));
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    for (const bool selected : {false, true}) {
      std::array<std::byte, stored.size()> ram{};
      sharc::Core core(program.memory(storage, ram), mode);
      static_cast<void>(core.install(image, fixture::Program::variant_id));
      core.reset(fixture::code_address);
      auto registers = core.registers();
      registers.mode1 = simd;
      const auto start = selected ? dm : dm + 2;
      registers.dag[0][3].index = start;
      registers.dag[0][2].modifier = 5;
      registers.pe[0].astat = static_cast<std::uint32_t>(selected);
      registers.pe[1].astat = static_cast<std::uint32_t>(selected);
      registers.pe[0].data[0][5] = x_source;
      registers.pe[1].data[0][5] = y_source;
      registers.pe[0].data[0][6] = x_old;
      registers.pe[1].data[0][6] = y_old;
      core.set_registers(registers);
      check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
            "failed to enter VISA Type 6a compound fixture");
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 3,
            "VISA Type 6a compound packet did not retire three parcels");
      const auto after = core.registers();
      check(after.pe[0].data[0][6] == (selected ? x_result : x_old) &&
                after.pe[1].data[0][6] == (selected ? y_result : y_old) &&
                after.dag[0][3].index == start + (selected ? 5U : 0U) &&
                ram == (selected ? stored : decltype(ram){}),
            "VISA Type 6a lost the old store operands, predicate, or postmodify");
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 4,
            "VISA Type 6a did not continue at the compact successor");
    }
  }
}

enum class RegisterMemoryPredicate : std::uint8_t { equal, flag_set, flag_clear };

void set_memory_predicate(sharc::Registers &registers,
                          RegisterMemoryPredicate predicate,
                          bool selected) {
  const bool uses_astat = predicate == RegisterMemoryPredicate::equal;
  registers.pe[0].astat = static_cast<std::uint32_t>(uses_astat ? selected : !selected);
  if (uses_astat) { return; }
  constexpr std::uint32_t flag1 = 1U << 2;
  const bool high = (predicate == RegisterMemoryPredicate::flag_set) == selected;
  registers.flags = (flag1 << 1) | (high ? flag1 : 0);
  registers.flag_latches = high ? 0 : flag1;
}

constexpr std::uint32_t flag_fixture_simd = 1U << 21;

void verify_flag_shift_and_modify(sharc::Core &core,
                                  const sharc::NativeImage &image,
                                  sharc::InstructionSet instruction_set,
                                  bool selected) {
  constexpr std::uint64_t input = 0x8123456700;
  constexpr std::uint64_t shifted = 0x2468ace000;
  constexpr std::uint64_t left = 0x0000000900;
  constexpr std::uint64_t sum = 0x8123457000;
  constexpr std::uint32_t dm = 0x90000;
  constexpr std::uint32_t pm = 0x94000;
  auto initial = core.registers();
  initial.mode1 = flag_fixture_simd;
  set_memory_predicate(initial, RegisterMemoryPredicate::flag_set, selected);
  initial.pe[1].astat = initial.pe[0].astat;
  for (auto &pe : initial.pe) {
    pe.data[0][1] = left;
    pe.data[0][2] = input;
  }
  initial.dag[0][15] = {.index = pm + 5, .length = 8, .base = pm};
  initial.dag[0][14].modifier = 4;
  initial.dag[0][1].index = dm;
  initial.dag[0][0].modifier = static_cast<std::uint32_t>(-1);
  fixture::install(core, image, initial);

  const bool mixed = instruction_set == sharc::InstructionSet::visa;
  const auto successor = initial.pc + (mixed ? 6U : 2U);
  const auto first = core.run(1);
  const auto second = core.run(1);
  const auto after = core.registers();
  check(fixture::completed(first, 1, 1) && fixture::completed(second, 1, 1) &&
            after.pc == successor && after.dag[0][13].index == (selected ? pm + 1 : 0) &&
            after.dag[0][15] == initial.dag[0][15],
        "FLAG1_IN did not select the full-width shift and circular MODIFY");
  for (const auto &pe : after.pe) {
    check(pe.data[0][3] == (selected ? shifted : 0) && pe.data[0][4] == (selected ? sum : 0),
          "FLAG1_IN did not select both lanes of shift and parallel ADD");
  }
  if (mixed) {
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == successor + 2 &&
              core.registers().dag[0][2].index == (selected ? 0 : dm - 1),
          "NOT FLAG1_IN did not select the compact register MODIFY");
  }
}

void flag_shift_and_modify(sharc::InstructionSet instruction_set) {
  constexpr std::uint32_t visa = 0x120540;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint64_t shift = 0x021400000532; // IF FLAG1_IN R3 = LSHIFT R2 BY 5.
  constexpr std::uint64_t modify =
      0x0455f2001412; // IF FLAG1_IN R4 = R1 + R2, I13 = MODIFY(I15,M14).
  constexpr std::uint64_t compact = 0x0434433f0000; // IF NOT FLAG1_IN I2 = MODIFY(I1,M0).
  const bool mixed = instruction_set == sharc::InstructionSet::visa;
  fixture::Program program(mixed ? std::array{nop, nop} : std::array{shift, modify});
  if (mixed) {
    sharc::CodeSpan code;
    fixture::append(code, shift);
    fixture::append(code, modify);
    fixture::append(code, compact, fixture::Width::wide_word);
    add_visa_code(program, visa, code.parcels);
    program.code.variants.front().entries.push_back(visa);
  }
  const auto entry = mixed ? visa : fixture::code_address;
  for (const auto mode : fixture::numeric_modes) {
    const auto image = sharc::Core::compile(
        program.code,
        {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{flag_fixture_simd}});
    for (const bool selected : {false, true}) {
      sharc::Core core(program.memory(), mode);
      core.reset(entry, instruction_set);
      verify_flag_shift_and_modify(core, image, instruction_set, selected);
    }
  }
}

void visa_immediate_offset_memory(
    RegisterMemoryPredicate predicate = RegisterMemoryPredicate::equal) {
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::uint32_t dm = 0x90100;
  constexpr std::uint32_t pm = 0x90200;
  constexpr std::uint32_t storage = 11;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint64_t loaded_dm = 0x4433221100;
  constexpr std::uint64_t pm_source = 0x7856341200;
  constexpr std::array<std::byte, 8> initial_ram{
      std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44}};
  constexpr std::array<std::uint16_t, 4> equal_words{
      0x6401,
      0xf23f, // IF EQ R4 = DM(-2,I2).
      0x63fe,
      0x1abf // PM(I9,3) = R5.
  };
  constexpr std::uint16_t flag_load = 0x6435; // IF NOT FLAG1_IN R4 = DM(-2,I2).
  auto words = equal_words;
  if (predicate == RegisterMemoryPredicate::flag_clear) { words.front() = flag_load; }
  fixture::Program program(std::array{jump | visa});
  add_visa_code(program, visa, words);
  auto &regions = program.code.variants.front().layout.regions;
  regions.push_back(fixture::normal_region(dm, 1, storage));
  auto program_data = fixture::normal_region(pm, 1, storage);
  program_data.space = sharc::MemorySpace::program;
  program_data.byte_offset = 4;
  regions.push_back(program_data);
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    for (const bool selected : {false, true}) {
      auto ram = initial_ram;
      sharc::Core core(program.memory(storage, ram), mode);
      static_cast<void>(core.install(image, fixture::Program::variant_id));
      core.reset(fixture::code_address);
      auto registers = core.registers();
      const auto index = dm + (selected ? 2U : 3U);
      registers.dag[0][2].index = index;
      registers.dag[0][9].index = pm;
      set_memory_predicate(registers, predicate, selected);
      registers.pe[0].data[0][5] = pm_source;
      core.set_registers(registers);
      check(fixture::completed(core.run(1), 1, 4), "failed to enter VISA Type 4b fixture");
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 2 &&
                core.registers().pe[0].data[0][4] == (selected ? loaded_dm : 0) &&
                core.registers().dag[0][2].index == index,
            "Type 4b load lost its signed offset, predicate, or unchanged index");
      const auto store = core.run(1);
      const std::array expected{std::byte{0x12}, std::byte{0x34}, std::byte{0x56}, std::byte{0x78}};
      check(!store.has_fault && store.progress.instructions == 1 &&
                core.registers().pc == visa + 4 && core.registers().dag[0][9].index == pm + 3 &&
                std::ranges::equal(std::span(ram).last(expected.size()), expected),
            "Type 4b store lost its program-space word or postmodify");
    }
  }
}

enum class FrameEncoding : std::uint8_t { classic, visa_full, visa_short };

void rframe_boundaries(FrameEncoding form) {
  constexpr std::uint32_t old_frame = 0x90100;
  constexpr std::uint32_t restored_frame = 0x90200;
  constexpr std::uint32_t old_stack = 0x90300;
  constexpr std::uint32_t storage = 11;
  constexpr std::uint64_t rframe = 0x190000000000;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::uint64_t read_i7 = 0x717f80000000; // R0 = I7.
  constexpr std::uint16_t visa_full_rframe = 0x1900;
  constexpr std::uint16_t visa_short_rframe = 0x1901;
  const bool visa_form = form != FrameEncoding::classic;
  const std::uint32_t extent = form == FrameEncoding::visa_full ? 3U : 1U;
  const std::array<std::uint64_t, 3> words{
      visa_form ? jump | visa : rframe, visa_form ? 0 : read_i7, 0};
  fixture::Program program(words);
  if (visa_form) {
    if (form == FrameEncoding::visa_short) {
      add_visa_code(program, visa, std::array<std::uint16_t, 2>{visa_short_rframe, 0x0001});
    } else {
      add_visa_code(program, visa, std::array<std::uint16_t, 4>{visa_full_rframe, 0, 0, 0x0001});
    }
  }
  program.code.variants.front().layout.regions.push_back(
      fixture::normal_region(old_frame, 1, storage));
  for (const auto mode : fixture::numeric_modes) {
    std::array<std::byte, 4> ram{std::byte{0}, std::byte{2}, std::byte{9}, std::byte{0}};
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(storage, ram), mode);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    core.reset(fixture::code_address);
    auto regs = core.registers();
    regs.dag[0][6].index = old_frame;
    regs.dag[0][7].index = old_stack;
    core.set_registers(regs);
    if (visa_form) {
      check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
            "enter VISA RFRAME fixture");
    }
    const auto address = core.registers().pc;
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == address + extent &&
              core.registers().dag[0][6].index == restored_frame &&
              core.registers().dag[0][7].index == old_frame,
          "RFRAME changes both pointers atomically at its architectural width");
    const auto resumed = core.save();
    const auto next = core.run(1);
    if (visa_form) {
      check(fixture::completed(next, 1, 1) && core.registers().pc == visa + extent + 1,
            "VISA RFRAME continued at the next instruction");
    } else {
      check(fixture::completed(next, 1, 3) &&
                core.registers().pe[0].data[0][0] == (std::uint64_t{old_frame} << 8),
            "reading I7 immediately after RFRAME has the two-cycle interlock");
    }
    const auto expected = core.state();
    core.restore(resumed);
    (void)core.run(1);
    check(core.state() == expected, "RFRAME interlock lost snapshot continuation");

    constexpr std::uint32_t unmapped_frame = old_frame + 1;
    core.reset(fixture::code_address);
    regs = core.registers();
    regs.dag[0][6].index = unmapped_frame;
    regs.dag[0][7].index = old_stack;
    core.set_registers(regs);
    if (visa_form) { (void)core.run(1); }
    const auto denied = core.run(1);
    check(denied.has_fault && denied.progress.instructions == 0 && core.registers().pc == address &&
              core.registers().dag[0][6].index == unmapped_frame &&
              core.registers().dag[0][7].index == old_stack,
          "Denied RFRAME load must preserve both pointers and the instruction boundary");
  }
}

struct EmulatorIdleForm {
  sharc::InstructionSet set;
  fixture::Width width;
  std::uint32_t next_offset;
};

fixture::Program emulator_idle_program(EmulatorIdleForm form, bool breakpoint) {
  constexpr std::uint64_t full = 0x004000000000;
  constexpr auto short_marker = std::uint64_t{1} << 32;
  auto word = breakpoint ? full : std::uint64_t{};
  if (form.width == fixture::Width::short_word) { word |= short_marker; }
  const std::array words{fixture::immediate(0, 41U), word, fixture::add(0, 0, 1), std::uint64_t{}};
  if (form.set == sharc::InstructionSet::isa) { return fixture::Program(words); }

  constexpr std::uint32_t visa = 0x120400;
  fixture::Program result(std::array{std::uint64_t{0}});
  result.code.variants.front().entries = {visa};
  sharc::CodeSpan instructions;
  fixture::append(instructions, words[0]);
  fixture::append(instructions, words[1], form.width);
  fixture::append(instructions, words[2]);
  fixture::append(instructions, words[3]);
  fixture::add_visa_code(result, visa, instructions.parcels);
  return result;
}

sharc::State
observe_emulator_idle(EmulatorIdleForm form, bool breakpoint, sharc::ExecutionMode mode) {
  const auto start = form.set == sharc::InstructionSet::isa ? fixture::code_address : 0x120400;
  auto code = emulator_idle_program(form, breakpoint);
  const auto image = fixture::compile(code.code, mode);

  sharc::Core core(code.memory(), mode);
  core.reset(start, form.set);
  auto initial_registers = core.registers();
  initial_registers.pe[0].data[0][1] = std::uint64_t{1} << 8;
  fixture::install(core, image, initial_registers);
  const auto initial = core.save();
  const auto first = core.run(1);
  fixture::check(fixture::completed(first, 1, 1), "The literal predecessor did not retire");

  const auto ready = core.run(1);
  const auto next = start + form.next_offset;
  fixture::check(fixture::completed(ready, 1, 1) && core.registers().pc == next &&
                     core.state().execution != sharc::ExecutionState::sleeping,
                 "EMUIDLE did not retire as an ordinary live instruction");
  const auto tail = core.run(1);
  constexpr std::uint64_t result_after_emulator_idle = 42;
  fixture::check(fixture::completed(tail, 1, 1) &&
                     core.registers().pe[0].data[0][0] == (result_after_emulator_idle << 8),
                 "The post-breakpoint instruction did not execute");
  const auto final = core.state();
  core.restore(initial);
  fixture::check(fixture::completed(core.run_until(3), 3, 3) && core.state() == final,
                 "Grouped EMUIDLE changed the user-space state");
  return final;
}

void emulator_idle_boundaries() {
  constexpr std::array forms{
      EmulatorIdleForm{
          .set = sharc::InstructionSet::isa, .width = fixture::Width::full_word, .next_offset = 2},
      EmulatorIdleForm{
          .set = sharc::InstructionSet::visa, .width = fixture::Width::full_word, .next_offset = 6},
      EmulatorIdleForm{.set = sharc::InstructionSet::visa,
                       .width = fixture::Width::short_word,
                       .next_offset = 4}};
  for (const auto form : forms) {
    for (const auto mode : fixture::numeric_modes) {
      const auto expected = observe_emulator_idle(form, false, mode);
      const auto actual = observe_emulator_idle(form, true, mode);
      fixture::check(expected == actual, "Debug-disabled EMUIDLE diverged from NOP");
    }
  }
}

void visa_idle_boundaries() {
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::uint32_t return_from_irq = fixture::code_address + 0x10;
  constexpr sharc::InterruptRequest irq{.source = 8, .vector = return_from_irq};
  constexpr auto irq_enable = 1U << 12;
  constexpr auto irq_mask = 1U << irq.source;
  constexpr std::uint32_t irq_tag = 1U << 25;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint64_t rti = 0x0b3e00000000;
  constexpr unsigned visa_parcels = 5;
  constexpr std::uint64_t sleeping_cycles = 100;
  constexpr std::array<std::uint16_t, visa_parcels> words{0x0081, 0x0080, 0, 0, 0x0001};
  fixture::Program program(std::array{jump | visa});
  program.add_span(return_from_irq, std::array{rti});
  program.code.variants.front().interrupt_vectors = {irq};
  add_visa_code(program, visa, words);
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    core.reset(fixture::code_address);
    auto registers = core.registers();
    registers.mode1 = irq_enable;
    registers.imask |= irq_mask;
    core.set_registers(registers);
    check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
          "did not enter mixed-width VISA IDLE fixture");
    for (auto after_idle : {visa + 1, visa + 4}) {
      const auto slept = core.run(10);
      check(fixture::completed(slept, 1, 1) && slept.execution == sharc::ExecutionState::sleeping &&
                core.registers().pc == after_idle && core.interrupt_ready(irq),
            "VISA IDLE did not retire exactly its own parcel width");
      const auto saved = core.save();
      const auto slept_state = core.state();
      check(fixture::completed(
                core.run_until(slept_state.progress.base_cycles + sleeping_cycles), 0, 0) &&
                core.state() == slept_state,
            "a later deadline advanced a VISA IDLE");
      core.interrupt(irq);
      check(core.registers().pc_stack[0] == (irq_tag | after_idle) &&
                fixture::completed(core.run(1), 1, 4) && core.registers().pc == after_idle,
            "interrupt did not resume at the VISA parcel after IDLE");
      const auto woken = core.state();
      core.restore(saved);
      core.interrupt(irq);
      check(fixture::completed(core.run(1), 1, 4) && core.state() == woken,
            "VISA IDLE snapshot changed interrupt resumption");
    }
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + visa_parcels,
          "VISA instruction after IDLE did not execute");
  }
}

void visa_immediate_stores() {
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::uint32_t dm = 0x90100;
  constexpr std::uint32_t pm = 0x90200;
  constexpr std::uint32_t storage = 11;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint32_t dm_words = 4;
  constexpr std::uint32_t pm_words = 2;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint32_t dm_stride = 2;
  constexpr std::uint32_t pm_stride = 3;
  constexpr std::uint32_t pm_modifier = 9;
  constexpr std::uint32_t pm_index = 8;
  constexpr std::array<std::uint16_t, 8> words{0x92c4,
                                               0x8000, // DM(I1,M3) = -32768.
                                               0x9064,
                                               0x7fff, // PM(I8,M9) = 32767.
                                               0x92c0,
                                               0x7654,
                                               0x32ab, // DM(I1,M3) = 0x765432ab.
                                               0x0001};
  constexpr std::array expected{std::byte{0},    std::byte{0x80}, std::byte{0xff}, std::byte{0xff},
                                std::byte{0},    std::byte{0x80}, std::byte{0xff}, std::byte{0xff},
                                std::byte{0xab}, std::byte{0x32}, std::byte{0x54}, std::byte{0x76},
                                std::byte{0xab}, std::byte{0x32}, std::byte{0x54}, std::byte{0x76},
                                std::byte{0xff}, std::byte{0x7f}, std::byte{0},    std::byte{0},
                                std::byte{0xff}, std::byte{0x7f}, std::byte{0},    std::byte{0}};
  fixture::Program program(std::array{jump | visa});
  add_visa_code(program, visa, words);
  auto &regions = program.code.variants.front().layout.regions;
  regions.push_back(fixture::normal_region(dm, dm_words, storage));
  auto program_data = fixture::normal_region(pm, pm_words, storage);
  program_data.space = sharc::MemorySpace::program;
  program_data.byte_offset = dm_words * sizeof(std::uint32_t);
  regions.push_back(program_data);
  constexpr std::array parcel_offsets{2U, 4U, 7U, 8U};
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    std::array<std::byte, expected.size()> ram{};
    sharc::Core core(program.memory(storage, ram), mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    core.reset(fixture::code_address);
    auto registers = core.registers();
    registers.mode1 = simd;
    registers.dag[0][1].index = dm;
    registers.dag[0][3].modifier = dm_stride;
    registers.dag[0][pm_index].index = pm;
    registers.dag[0][pm_modifier].modifier = pm_stride;
    core.set_registers(registers);
    check(fixture::completed(core.run(1), 1, 4), "failed to enter VISA Type 16 fixture");
    for (auto offset : parcel_offsets) {
      const auto result = core.run(1);
      check(!result.has_fault && result.progress.instructions == 1 &&
                core.registers().pc == visa + offset,
            "VISA Type 16 did not retire its full packet");
    }
    const auto after = core.registers();
    check(ram == expected && after.dag[0][1].index == dm + 2 * dm_stride &&
              after.dag[0][pm_index].index == pm + pm_stride,
          "VISA Type 16 lost immediate data, SIMD order or DAG update");
  }
}

void visa_register_offset_memory(
    RegisterMemoryPredicate predicate = RegisterMemoryPredicate::equal) {
  constexpr std::uint32_t visa = 0x120420;
  constexpr std::uint32_t dm = 0x90300;
  constexpr std::uint32_t storage = 11;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint64_t source = 0x7856341200;
  constexpr std::uint64_t addend = 0x102030400;
  constexpr std::uint32_t modifier_minus_one = 0xffffffff;
  constexpr std::array<std::uint16_t, 3> equal_words{
      0x54c0, 0x8100, 0x1223 // IF EQ R2 = R2 + R3, DM(I2,M3) = R2.
  };
  constexpr std::uint16_t flag_store = 0x54d4; // The same operations with IF FLAG1_IN.
  auto words = equal_words;
  if (predicate == RegisterMemoryPredicate::flag_set) { words.front() = flag_store; }
  constexpr std::array<std::byte, 4> stored{
      std::byte{0x12}, std::byte{0x34}, std::byte{0x56}, std::byte{0x78}};
  fixture::Program program(std::array{jump | visa});
  add_visa_code(program, visa, words);
  program.code.variants.front().layout.regions.push_back(fixture::normal_region(dm, 1, storage));
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    for (const bool selected : {false, true}) {
      std::array<std::byte, 4> ram{};
      sharc::Core core(program.memory(storage, ram), mode);
      static_cast<void>(core.install(image, fixture::Program::variant_id));
      core.reset(fixture::code_address);
      auto registers = core.registers();
      registers.dag[0][2].index = dm + (selected ? 0U : 1U);
      registers.dag[0][3].modifier = modifier_minus_one;
      set_memory_predicate(registers, predicate, selected);
      registers.pe[0].data[0][2] = source;
      registers.pe[0].data[0][3] = addend;
      core.set_registers(registers);
      check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
            "failed to enter VISA Type 3a fixture");
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 3 &&
                core.registers().pe[0].data[0][2] == (selected ? source + addend : source) &&
                core.registers().dag[0][2].index == (selected ? dm - 1 : dm + 1) &&
                ram == (selected ? stored : std::array<std::byte, 4>{}),
            "Type 3a lost its old store operand, parallel compute, modifier or predicate");
    }
  }
}

void visa_parallel_memory_packets() {
  constexpr std::uint32_t visa = 0x120470;
  constexpr std::uint32_t dm = 0x90400;
  constexpr std::uint32_t pm = 0x90600;
  constexpr unsigned storage = 11;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint64_t raw_loaded = 0x1234567800;
  constexpr std::uint64_t raw_previous = 8U << 8;
  constexpr std::uint64_t raw_addend = 5U << 8;
  constexpr std::array<std::uint16_t, 6> parcels{
      0x286d,
      0x5300,
      0x1663, // R6 = R6 + R3, R6 = DM(I4,M1), PM(I13,M10) = R6.
      0x68ff,
      0xf300,
      0x1563 // R5 = R6 + R3, DM(I4,-2) = R6.
  };
  constexpr auto bytes_per_word = sizeof(std::uint32_t);
  constexpr std::array<std::byte, bytes_per_word> loaded{
      std::byte{0x78}, std::byte{0x56}, std::byte{0x34}, std::byte{0x12}};
  fixture::Program program(std::array{jump | visa});
  add_visa_code(program, visa, parcels);
  auto &regions = program.code.variants.front().layout.regions;
  regions.push_back(fixture::normal_region(dm, 2, storage));
  auto program_data = fixture::normal_region(pm, 1, storage);
  program_data.space = sharc::MemorySpace::program;
  program_data.byte_offset = 2 * bytes_per_word;
  regions.push_back(program_data);
  for (const auto mode : fixture::numeric_modes) {
    std::array<std::byte, 3 * bytes_per_word> ram{};
    std::ranges::copy(loaded, ram.begin());
    const auto native =
        sharc::Core::compile(program.code, {.mode = mode, .callbacks = {}, .mode1_context = 0});
    sharc::Core core(program.memory(storage, ram), mode);
    sharc::Registers initial;
    initial.pc = fixture::code_address;
    initial.dag[0][4].index = dm;
    initial.dag[0][1].modifier = 1;
    initial.dag[0][13].index = pm;
    initial.dag[0][10].modifier = 2;
    initial.pe[0].data[0][6] = raw_previous;
    initial.pe[0].data[0][3] = raw_addend;
    fixture::install(core, native, initial);
    check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
          "failed to enter the full-width VISA memory fixture");
    constexpr std::array<std::byte, bytes_per_word> stored_old{std::byte{8}};
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 3 &&
              std::ranges::equal(std::span(ram).last(bytes_per_word), stored_old) &&
              core.registers().pe[0].data[0][6] == raw_loaded &&
              core.registers().dag[0][4].index == dm + 1 &&
              core.registers().dag[0][13].index == pm + 2,
          "VISA Type 1a lost a bus, the old store operand or the load's writeback priority");
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 6 &&
              std::ranges::equal(std::span(ram).subspan(bytes_per_word, bytes_per_word), loaded) &&
              core.registers().pe[0].data[0][5] == raw_loaded + raw_addend &&
              core.registers().dag[0][4].index == dm - 1,
          "VISA Type 4a lost parallel compute, a memory operand or its signed postmodify");
  }
}

void visa_indexed_memory() {
  constexpr std::uint32_t visa = 0x1204b0;
  constexpr std::uint32_t dm = 0x90900;
  constexpr std::uint32_t pm = 0x90a00;
  constexpr unsigned storage = 11;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr unsigned raw_shift = 8;
  constexpr unsigned positive_limit = 63;
  constexpr unsigned negative_magnitude = 64;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::array<std::uint16_t, 7> parcels{
      0x9a08,
      0x0140, // R2 = DM(-64,I5).
      0x97c8,
      0x033f, // PM(63,I11) = R6 (LW).
      0xa80a,
      0x0000,
      0x0041 // R10 = DM(65,I4).
  };
  constexpr auto word_bytes = sizeof(std::uint32_t);
  constexpr auto dm_bytes = 4 * word_bytes;
  constexpr auto pm_bytes = 2 * word_bytes;
  constexpr unsigned compact_x = 0x12;
  constexpr unsigned compact_y = 0x34;
  constexpr unsigned full_x = 0x9a;
  constexpr unsigned full_y = 0xbc;
  constexpr unsigned store_low = 0x56;
  constexpr unsigned store_high = 0x78;
  constexpr std::array<std::byte, pm_bytes> expected_pm{
      std::byte{store_low}, {}, {}, {}, std::byte{store_high}};
  fixture::Program program(std::array{jump | visa});
  add_visa_code(program, visa, parcels);
  auto &regions = program.code.variants.front().layout.regions;
  regions.push_back(fixture::normal_region(dm, 4, storage));
  auto program_data = fixture::normal_region(pm, 2, storage);
  program_data.space = sharc::MemorySpace::program;
  program_data.byte_offset = dm_bytes;
  regions.push_back(program_data);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = sharc::Core::compile(
        program.code, {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, simd}});
    for (const auto mode1 : {0U, simd}) {
      std::array<std::byte, dm_bytes + pm_bytes> ram{};
      ram[0] = std::byte{compact_x};
      ram[word_bytes] = std::byte{compact_y};
      ram[2 * word_bytes] = std::byte{full_x};
      ram[3 * word_bytes] = std::byte{full_y};
      sharc::Core core(program.memory(storage, ram), mode);
      sharc::Registers initial;
      initial.pc = fixture::code_address;
      initial.mode1 = mode1;
      initial.dag[0][5].index = dm + negative_magnitude;
      initial.dag[0][11].index = pm - positive_limit;
      initial.dag[0][4].index = dm - positive_limit;
      initial.pe[0].data[0][6] = store_low << raw_shift;
      initial.pe[0].data[0][7] = store_high << raw_shift;
      fixture::install(core, native, initial);
      check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
            "failed to enter the VISA indexed memory fixture");
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 2 &&
                core.registers().pe[0].data[0][2] == (compact_x << raw_shift) &&
                core.registers().pe[1].data[0][2] == (mode1 == 0 ? 0 : compact_y << raw_shift),
            "Type 15b lost the negative offset or implicit SIMD lane");
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 4 &&
                std::ranges::equal(std::span(ram).last(pm_bytes), expected_pm),
            "Type 15b lost the positive offset, program bus or forced register pair");
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 7 &&
                core.registers().pe[0].data[0][10] == (full_x << raw_shift) &&
                core.registers().pe[1].data[0][10] == (mode1 == 0 ? 0 : full_y << raw_shift) &&
                core.registers().dag == initial.dag,
            "Type 15a lost the full offset or an indexed transfer modified its DAG");
    }
  }
}

void immediate_offset_same_dag_loads() {
  constexpr std::uint32_t visa = 0x1204c0;
  constexpr std::uint32_t data = 0x90900;
  constexpr unsigned storage = 11;
  constexpr auto simd = 1U << 21;
  constexpr auto old_modifier = 0x777;
  constexpr auto expected_modifier = 0x33;
  constexpr auto untouched_neighbor = 0x199;
  constexpr std::array<std::uint32_t, 4> initial_memory{0x11, 0x22, expected_modifier, 0x44};
  constexpr std::uint64_t isa_modifier = 0xa22400000002; // M4 = DM(2,I1).
  constexpr std::uint64_t isa_base = 0xa24400000002;     // B4 = DM(2,I1).
  constexpr std::array<std::uint16_t, 6> visa_load{0xa224,
                                                   0xffff,
                                                   0xfffe, // M4 = DM(-2,I1).
                                                   0xa244,
                                                   0xffff,
                                                   0xfffe}; // B4 = DM(-2,I1).
  fixture::Program program(std::array{isa_modifier, isa_base});
  program.code.variants.front().entries.push_back(visa);
  add_visa_code(program, visa, visa_load);
  auto ram = initial_memory;
  program.code.variants.front().layout.regions.push_back(
      fixture::normal_region(data, ram.size(), storage));
  for (const auto mode : fixture::numeric_modes) {
    const auto native = sharc::Core::compile(
        program.code, {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, simd}});
    for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      for (const auto mode1 : {0U, simd}) {
        sharc::Core core(program.memory(storage, std::as_writable_bytes(std::span(ram))), mode);
        const bool classic = set == sharc::InstructionSet::isa;
        const auto entry = classic ? fixture::code_address : visa;
        core.reset(entry, set);
        auto registers = core.registers();
        registers.mode1 = mode1;
        registers.dag[0][1].index = classic ? data : data + 4;
        registers.dag[0][4].modifier = old_modifier;
        registers.dag[0][5].modifier = untouched_neighbor;
        registers.dag[0][4].base = data;
        registers.dag[0][4].index = data + 1;
        fixture::install(core, native, registers);
        registers.dag[0][4].modifier = expected_modifier;
        check(fixture::completed(core.run(1), 1, 1) &&
                  core.registers().pc == entry + (classic ? 1U : 3U) &&
                  core.registers().dag == registers.dag,
              "Type 15a same-DAG modifier load lost the explicit word or changed the index");
        registers.dag[0][4].base = expected_modifier;
        registers.dag[0][4].index = expected_modifier;
        check(fixture::completed(core.run(1), 1, 1) &&
                  core.registers().pc == entry + (classic ? 2U : 6U) &&
                  core.registers().dag == registers.dag,
              "Type 15a same-DAG base load changed the address index or lost the paired update");
      }
    }
  }
}

void visa_compact_register_memory(
    RegisterMemoryPredicate predicate = RegisterMemoryPredicate::equal) {
  constexpr std::uint32_t visa = 0x120510;
  constexpr std::uint32_t dm = 0x90b00;
  constexpr std::uint32_t pm = 0x90c00;
  constexpr unsigned storage = 11;
  constexpr unsigned raw_shift = 8;
  constexpr std::uint32_t minus_one = 0xffffffff;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::array<std::uint16_t, 4> equal_parcels{
      0x2468,
      0xcb3f, // R4 = DM(I2,M1), PM(I11,M9) = R6.
      0x49c0,
      0x03bf // IF EQ R7 = DM(M7,I4).
  };
  constexpr std::uint16_t flag_load = 0x49f4; // IF NOT FLAG1_IN R7 = DM(M7,I4).
  auto parcels = equal_parcels;
  if (predicate == RegisterMemoryPredicate::flag_clear) { parcels[2] = flag_load; }
  constexpr auto word_bytes = sizeof(std::uint32_t);
  constexpr unsigned first_data = 0x26;
  constexpr unsigned second_data = 0x91;
  constexpr unsigned stored_data = 0x37;
  constexpr std::array<std::byte, word_bytes> expected_pm{std::byte{stored_data}};
  fixture::Program program(std::array{jump | visa});
  add_visa_code(program, visa, parcels);
  auto &regions = program.code.variants.front().layout.regions;
  regions.push_back(fixture::normal_region(dm, 2, storage));
  auto program_data = fixture::normal_region(pm, 1, storage);
  program_data.space = sharc::MemorySpace::program;
  program_data.byte_offset = 2 * word_bytes;
  regions.push_back(program_data);
  for (const auto mode : fixture::numeric_modes) {
    const auto native =
        sharc::Core::compile(program.code, {.mode = mode, .callbacks = {}, .mode1_context = 0});
    for (const bool selected : {false, true}) {
      std::array<std::byte, 3 * word_bytes> ram{};
      ram[0] = std::byte{first_data};
      ram[word_bytes] = std::byte{second_data};
      sharc::Core core(program.memory(storage, ram), mode);
      sharc::Registers initial;
      initial.pc = fixture::code_address;
      initial.dag[0][2].index = dm;
      initial.dag[0][4].index = selected ? dm + 2 : pm;
      initial.dag[0][11].index = pm;
      initial.dag[0][1].modifier = 1;
      initial.dag[0][7].modifier = minus_one;
      initial.dag[0][9].modifier = 2;
      set_memory_predicate(initial, predicate, selected);
      initial.pe[0].data[0][6] = stored_data << raw_shift;
      fixture::install(core, native, initial);
      check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
            "failed to enter the compact register memory fixture");
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 2 &&
                core.registers().pe[0].data[0][4] == (first_data << raw_shift) &&
                core.registers().pe[0].astat == initial.pe[0].astat &&
                core.registers().dag[0][2].index == dm + 1 &&
                core.registers().dag[0][11].index == pm + 2 &&
                std::ranges::equal(std::span(ram).last(word_bytes), expected_pm),
            "Type 1b lost a bus, an index update or the unchanged predicate");
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 4 &&
                core.registers().pe[0].data[0][7] == (selected ? second_data << raw_shift : 0U) &&
                core.registers().dag[0][4].index == initial.dag[0][4].index,
            "Type 3b lost its predicate, premodification or unchanged index");
    }
  }
}

void visa_short_dm_transfer() {
  constexpr std::uint32_t visa = 0x120530;
  constexpr std::uint32_t dm = 0x90d00;
  constexpr std::uint32_t unmapped = dm + 6;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint32_t minus_two = 0xfffffffe;
  constexpr unsigned storage = 11;
  constexpr unsigned raw_shift = 8;
  constexpr unsigned parcel_shift = 32;
  constexpr unsigned short_bits = 16;
  constexpr std::uint16_t load = 0x9755;  // R5 = DM(I3,M5).
  constexpr std::uint16_t store = 0x96b5; // DM(I3,M2) = R5.
  constexpr auto word_bytes = sizeof(std::uint32_t);
  constexpr std::byte dst_x{0x21};
  constexpr std::byte dst_y{0x42};
  constexpr std::byte src_x{0x63};
  constexpr std::byte src_y{0x84};
  fixture::Program program(std::array{std::uint64_t{0}});
  add_visa_code(program, visa, std::array{load, store});
  auto &variant = program.code.variants.front();
  variant.entries = {visa, visa + 1};
  variant.layout.regions.push_back(fixture::normal_region(dm, 4, storage));
  for (const auto mode : fixture::numeric_modes) {
    const auto image = sharc::Core::compile(
        program.code, {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, simd}});
    for (const auto mode1 : {0U, simd}) {
      std::array<std::byte, 4 * word_bytes> ram{};
      ram[0] = dst_x;
      ram[word_bytes] = dst_y;
      ram[2 * word_bytes] = src_x;
      ram[3 * word_bytes] = src_y;
      sharc::Core core(program.memory(storage, ram), mode);
      core.reset(visa, sharc::InstructionSet::visa);
      sharc::Registers initial;
      initial.pc = visa;
      initial.mode1 = mode1;
      initial.pe[1].astat = 1;
      initial.dag[0][3].index = dm + 2;
      initial.dag[0][5].modifier = minus_two;
      initial.dag[0][2].modifier = 2;
      fixture::install(core, image, initial);
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 1 &&
                core.registers().dag[0][3].index == dm &&
                core.registers().pe[0].data[0][5] ==
                    (std::to_integer<std::uint64_t>(src_x) << raw_shift) &&
                core.registers().pe[1].data[0][5] ==
                    (mode1 == simd ? std::to_integer<std::uint64_t>(src_y) << raw_shift : 0U),
            "Type 3c load lost a lane, the one-parcel PC, or the negative postmodify");
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa + 2 &&
                core.registers().dag[0][3].index == dm + 2 && ram[0] == src_x &&
                ram[word_bytes] == (mode1 == simd ? src_y : dst_y) &&
                core.registers().pe[0].astat == initial.pe[0].astat &&
                core.registers().pe[1].astat == initial.pe[1].astat,
            "Type 3c store lost a lane, the positive postmodify, or unchanged ASTAT");

      initial.dag[0][3].index = unmapped;
      for (const bool write : {false, true}) {
        initial.pc = visa + static_cast<unsigned>(write);
        core.reset(initial.pc, sharc::InstructionSet::visa);
        core.set_registers(initial);
        const auto before = core.registers();
        const auto memory = ram;
        const auto denied = core.run(1);
        check(
            denied.has_fault && denied.progress == sharc::Progress{} &&
                denied.fault.address == initial.pc && denied.fault.instruction_bits == short_bits &&
                denied.fault.instruction == (std::uint64_t{write ? store : load} << parcel_shift) &&
                denied.fault.detail.contains("address " + std::to_string(unmapped)) &&
                denied.fault.detail.contains(write ? ", write" : ", read") &&
                core.registers() == before && ram == memory,
            "unmapped Type 3c transfer lost its operation or changed guest state");
      }
    }
  }
}

void mode_data_write() {
  constexpr std::uint32_t circular = 1U << 24;
  constexpr std::uint32_t rounding = 1U << 16;
  constexpr std::uint64_t set_circular = 0x140200000000 | circular;
  constexpr std::uint64_t clear_rounding = 0x142200000000 | rounding;
  constexpr std::uint64_t modify_i7 = 0x160700000001;
  constexpr std::uint32_t base = fixture::code_address;
  constexpr std::uint32_t dag_base = 0x80001;
  fixture::Program program(std::array{clear_rounding, set_circular, std::uint64_t{}, modify_i7});
  const auto image = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  (void)core.install(image, fixture::Program::variant_id);
  core.reset(base);
  auto registers = core.registers();
  registers.mode1 = rounding;
  registers.dag[0][7].base = dag_base;
  registers.dag[0][7].index = dag_base;
  core.set_registers(registers);
  const auto initial = core.save();
  constexpr std::uint32_t dag_latch = 1U << 20;
  const auto check_result = [&core] {
    const auto result = core.registers();
    return result.mode1 == circular && result.dag[0][7].index == dag_base + 1 &&
           (result.irptl & dag_latch) != 0 && result.pc == base + 4;
  };
  check(fixture::completed(core.run(4), 4, 6) && check_result(),
        "MODE1 control writes lost a timing stall or used the earlier circular context");
  const auto final = core.state();
  core.restore(initial);
  check(fixture::completed(core.run(2), 2, 3) && core.registers().mode1 == circular &&
            core.registers().pc == base + 2 && (core.registers().irptl & dag_latch) == 0,
        "MODE1 write did not leave the exact prefix before its held successor");
  const auto held = core.save();
  check(fixture::completed(core.run(2), 2, 3) && core.state() == final,
        "bounded MODE1 execution lost the redispatched continuation");
  core.restore(held);
  check(fixture::completed(core.run(2), 2, 3) && core.state() == final,
        "restored MODE1 write lost its pending stall");

  fixture::Program unsafe(std::array{set_circular, modify_i7});
  const auto unsafe_image = sharc::Core::compile(unsafe.code);
  sharc::Core guarded(unsafe.memory());
  (void)guarded.install(unsafe_image, fixture::Program::variant_id);
  guarded.reset(base);
  const auto before = guarded.registers();
  const auto refused = guarded.run(2);
  check(refused.has_fault && refused.fault.instruction == set_circular &&
            refused.progress.instructions == 0 && guarded.registers() == before,
        "MODE1 write with a mode-dependent decoded successor did not refuse atomically");
}

void mode_lane_and_load_writes() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint32_t broadcast_pm = 1U << 22;
  constexpr std::uint32_t broadcast_dm = 1U << 23;
  constexpr std::uint32_t short_sign = 1U << 14;
  constexpr auto lane_modes = simd | broadcast_pm | broadcast_dm;
  constexpr auto enabled_modes = lane_modes | short_sign;
  constexpr std::uint64_t set_mode = 0x140200000000;
  constexpr std::uint64_t clear_mode = 0x142200000000;
  constexpr std::uint64_t dm_broadcast = 0x52fe02000000; // R4 = DM(I1,M3).
  constexpr std::uint64_t pm_broadcast = 0x52ff03000000; // R6 = PM(I9,M11).
  constexpr std::uint64_t nop = 0;
  constexpr std::uint32_t dm = 0x90500;
  constexpr std::uint32_t pm = 0x90700;
  constexpr std::uint32_t short_address = 0x100020;
  constexpr unsigned storage = 37;
  constexpr unsigned raw_shift = 8;
  constexpr std::uint64_t dm_raw = 0x135700;
  constexpr std::uint64_t pm_raw = 0x246800;
  constexpr std::uint64_t signed_x = 0xffff912300;
  constexpr std::uint64_t signed_y = 0xffff800500;
  constexpr std::uint64_t unsigned_x = 0x912300;
  constexpr std::uint64_t unsigned_y = 0x800500;
  constexpr std::uint64_t short_r8 = 0x100800000000 | short_address;
  constexpr std::uint64_t short_r10 = 0x100a00000000 | short_address;
  constexpr auto word_bytes = sizeof(std::uint32_t);
  constexpr auto cell_bytes = sizeof(std::uint16_t);
  constexpr unsigned short_cells = 3;
  constexpr auto short_offset = 2 * word_bytes;
  constexpr auto byte_count = short_offset + (short_cells * cell_bytes);
  constexpr std::array<std::byte, byte_count> seed{std::byte{0x57},
                                                   std::byte{0x13},
                                                   {},
                                                   {},
                                                   std::byte{0x68},
                                                   std::byte{0x24},
                                                   {},
                                                   {},
                                                   std::byte{0x23},
                                                   std::byte{0x91},
                                                   {},
                                                   {},
                                                   std::byte{0x05},
                                                   std::byte{0x80}};
  const auto add = fixture::add(0, 0, 2);
  fixture::Program program(std::array{set_mode | enabled_modes,
                                      nop,
                                      add,
                                      dm_broadcast,
                                      pm_broadcast,
                                      short_r8,
                                      clear_mode | short_sign,
                                      nop,
                                      short_r10,
                                      clear_mode | lane_modes,
                                      nop,
                                      add});
  auto &regions = program.code.variants.front().layout.regions;
  regions.push_back(fixture::normal_region(dm, 1, storage));
  auto program_data = fixture::normal_region(pm, 1, storage);
  program_data.space = sharc::MemorySpace::program;
  program_data.byte_offset = word_bytes;
  regions.push_back(program_data);
  regions.push_back({.view = sharc::MemoryView::short_word,
                     .first = short_address,
                     .count = short_cells,
                     .storage_id = storage,
                     .byte_offset = short_offset,
                     .byte_stride = cell_bytes,
                     .initialized = true});
  for (const auto mode : fixture::numeric_modes) {
    auto ram = seed;
    const auto native = sharc::Core::compile(
        program.code,
        {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, lane_modes}});
    sharc::Core core(program.memory(storage, ram), mode);
    sharc::Registers initial;
    initial.pc = base;
    initial.dag[0][1].index = dm;
    initial.dag[0][9].index = pm;
    initial.pe[0].data[0][2] = 1U << raw_shift;
    initial.pe[1].data[0][2] = 3U << raw_shift;
    fixture::install(core, native, initial);
    const auto start = core.save();
    check(fixture::completed(core.run(1), 1, 1) && core.registers().mode1 == enabled_modes,
          "MODE1 did not expose the new bits at retirement");
    const auto pending = core.save();
    check(fixture::completed(core.run_until(3), 1, 2),
          "MODE1 lane and load enable missed the decode hold");
    check(fixture::completed(core.run(4), 4, 4), "enabled lane or memory access failed");
    const auto &x = core.state().registers.pe[0].data[0];
    const auto &y = core.state().registers.pe[1].data[0];
    check(x[0] == (1U << raw_shift) && y[0] == (3U << raw_shift) && x[4] == dm_raw &&
              y[4] == dm_raw && x[6] == pm_raw && y[6] == pm_raw && x[8] == signed_x &&
              y[8] == signed_y,
          "MODE1 lane, broadcast or sign effect did not reach the selected unit");
    check(fixture::completed(core.run(3), 3, 4) && core.registers().mode1 == lane_modes &&
              x[10] == unsigned_x && y[10] == unsigned_y,
          "a short-sign-only write was invisible inside the same native context");
    check(fixture::completed(core.run(3), 3, 4) && core.registers().mode1 == 0 &&
              x[0] == (2U << raw_shift) && y[0] == (3U << raw_shift),
          "cleared MODE1 lane bits left PEy active");
    const auto final = core.state();
    constexpr unsigned final_cycles = 15;
    core.restore(pending);
    check(!core.run_until(final_cycles).has_fault && core.state() == final,
          "snapshot lost a pending MODE1 lane change");
    core.restore(start);
    constexpr unsigned instructions = 12;
    check(fixture::completed(core.run(instructions), instructions, final_cycles) &&
              core.state() == final,
          "grouped MODE1 lane and load writes changed the result");
  }
}

void mode_alu_saturation_absolute_successor() {
  constexpr std::uint32_t alusat = 1U << 13;
  constexpr std::uint32_t dm = 0x90300;
  constexpr std::uint32_t storage = 11;
  constexpr std::uint32_t visa = 0x120700;
  constexpr std::uint64_t positive_limit = 0x7fffffff00;
  constexpr std::uint64_t negative_limit = 0x8000000000;
  constexpr std::uint64_t set_saturation = 0x140200000000 | alusat;
  constexpr std::uint64_t clear_saturation = 0x142200000000 | alusat;
  constexpr std::uint64_t store_r0 = 0x110000000000 | (dm + 1);
  constexpr std::uint64_t load_i5 = 0x101500000000 | dm;
  constexpr std::array instructions{set_saturation,
                                    store_r0,
                                    fixture::add(4, 0, 1),
                                    clear_saturation,
                                    load_i5,
                                    fixture::add(5, 0, 1)};
  constexpr std::uint32_t loaded_index = 0x123456;
  constexpr std::array<std::byte, 8> initial{
      std::byte{0x56}, std::byte{0x34}, std::byte{0x12}, std::byte{0}};
  constexpr std::array stored{std::byte{0x56},
                              std::byte{0x34},
                              std::byte{0x12},
                              std::byte{0},
                              std::byte{0xff},
                              std::byte{0xff},
                              std::byte{0xff},
                              std::byte{0x7f}};
  fixture::Program program(instructions);
  sharc::CodeSpan packed;
  for (const auto word : instructions) { fixture::append(packed, word); }
  add_visa_code(program, visa, packed.parcels);
  program.code.variants.front().entries.push_back(visa);
  program.code.variants.front().layout.regions.push_back(fixture::normal_region(dm, 2, storage));
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      const bool short_words = set == sharc::InstructionSet::visa;
      const auto entry = short_words ? visa : fixture::code_address;
      const unsigned stride = short_words ? 3 : 1;
      auto memory = initial;
      sharc::Core core(program.memory(storage, memory), mode);
      core.reset(entry, set);
      auto registers = core.registers();
      registers.pe[0].data[0][0] = positive_limit;
      registers.pe[0].data[0][1] = 0x100;
      fixture::install(core, image, registers);
      check(fixture::completed(core.run(3), 3, 4) && core.registers().pc == entry + (3 * stride) &&
                core.registers().mode1 == alusat &&
                core.registers().pe[0].data[0][4] == positive_limit && memory == stored,
            "ALUSAT change before an absolute store lost the hold, transfer, or saturation");
      check(fixture::completed(core.run(3), 3, 4) && core.registers().pc == entry + (6 * stride) &&
                core.registers().mode1 == 0 &&
                core.registers().pe[0].data[0][5] == negative_limit &&
                core.registers().dag[0][5].index == loaded_index && memory == stored,
            "ALUSAT change before an absolute load lost the hold, transfer, or wrapping");
    }
  }
}

void mode_simd_absolute_dag_loop() {
  constexpr std::uint32_t alusat = 1U << 13;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr auto data_mode = simd | alusat;
  constexpr std::uint32_t dm = 0x90300;
  constexpr std::uint32_t storage = 11;
  constexpr std::uint32_t visa = 0x120900;
  constexpr std::uint32_t loaded_index = 0x345678;
  constexpr std::array dag_word{std::byte{0x78}, std::byte{0x56}, std::byte{0x34}, std::byte{0}};
  constexpr std::uint32_t adjacent_index = 0x456780;
  constexpr std::uint64_t positive_limit = 0x7fffffff00;
  constexpr std::uint64_t negative_limit = 0x8000000000;
  constexpr std::uint64_t negative_one = 0xffffffff00;
  constexpr std::uint64_t y_sentinel = 0x32100;
  constexpr std::uint64_t unit = 0x100;
  constexpr std::uint64_t clear_mode = 0x142200000000 | data_mode;
  constexpr std::uint64_t set_mode = 0x140200000000 | data_mode;
  constexpr std::uint64_t load_i5 = 0x101500000000 | dm;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr unsigned body_size = 12;
  constexpr unsigned turns = 3;
  constexpr unsigned parcels = 3;
  constexpr unsigned compact_saving = 2;
  constexpr std::uint64_t do_counted = 0x0c0003000000;
  constexpr std::array body{fixture::add(6, 0, 1),
                            clear_mode,
                            load_i5,
                            fixture::add(4, 0, 1),
                            fixture::add(8, 8, 2),
                            set_mode,
                            nop,
                            fixture::add(7, 0, 1),
                            fixture::add(9, 9, 2),
                            nop,
                            nop,
                            nop};
  static_assert(body.size() == body_size);
  std::array<std::uint64_t, body_size + 2> classic{};
  classic[0] = do_counted | body_size;
  std::ranges::copy(body, classic.begin() + 1);
  fixture::Program program(classic);
  sharc::CodeSpan packed;
  fixture::append(packed, do_counted | (body_size * parcels - compact_saving));
  constexpr std::size_t enable_successor = 6;
  for (std::size_t index = 0; index < body.size(); ++index) {
    if (index == enable_successor) {
      fixture::append(packed, compact_nop, fixture::Width::short_word);
    } else {
      fixture::append(packed, body[index]);
    }
  }
  fixture::append(packed, compact_nop, fixture::Width::short_word);
  add_visa_code(program, visa, packed.parcels);
  program.code.variants.front().entries.push_back(visa);
  program.code.variants.front().layout.regions.push_back(fixture::normal_region(dm, 1, storage));
  for (const auto mode : fixture::numeric_modes) {
    const auto image = sharc::Core::compile(
        program.code,
        {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, data_mode}});
    for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      const bool compact = set == sharc::InstructionSet::visa;
      const auto entry = compact ? visa : fixture::code_address;
      const unsigned stride = compact ? parcels : 1;
      const auto after_loop = entry + (stride * (body_size + 1)) - (compact ? compact_saving : 0);
      auto memory = dag_word;
      sharc::Core core(program.memory(storage, memory), mode);
      core.reset(entry, set);
      auto registers = core.registers();
      registers.mode1 = data_mode;
      registers.dag[0][4].index = adjacent_index;
      registers.pe[0].data[0][0] = positive_limit;
      registers.pe[0].data[0][1] = unit;
      registers.pe[0].data[0][2] = unit;
      registers.pe[1].data[0][0] = negative_limit;
      registers.pe[1].data[0][1] = negative_one;
      registers.pe[1].data[0][2] = 2 * unit;
      registers.pe[1].data[0][4] = y_sentinel;
      registers.pe[1].data[0][8] = y_sentinel;
      fixture::install(core, image, registers);
      const auto begin = core.save();
      check(fixture::completed(core.run(3), 3, 3) && core.registers().mode1 == 0 &&
                core.registers().loop_address_depth == 1 &&
                core.registers().loop_counter_stack[0] == turns,
            "SIMD and ALUSAT clear did not preserve the live counted loop");
      const auto held = core.save();
      check(fixture::completed(core.run(1), 1, 2) &&
                core.registers().dag[0][5].index == loaded_index &&
                core.registers().dag[0][4].index == adjacent_index,
            "absolute DAG load lost its word, adjacent register, or Decode hold");
      check(fixture::completed(core.run(3), 3, 3) && core.registers().mode1 == data_mode &&
                core.registers().pe[0].data[0][4] == negative_limit &&
                core.registers().pe[1].data[0][4] == y_sentinel,
            "the scalar interval wrote PEy or kept the earlier saturation mode");
      constexpr unsigned total_words = 1 + (body_size * turns);
      constexpr unsigned total_clocks = total_words + (2 * turns);
      check(fixture::completed(core.run(total_words - 7), total_words - 7, total_clocks - 8) &&
                core.registers().pc == after_loop && core.registers().loop_address_depth == 0 &&
                core.registers().pe[0].data[0][7] == positive_limit &&
                core.registers().pe[1].data[0][7] == negative_limit &&
                core.registers().pe[0].data[0][8] == turns * unit &&
                core.registers().pe[1].data[0][8] == y_sentinel &&
                core.registers().pe[0].data[0][9] == turns * unit &&
                core.registers().pe[1].data[0][9] == turns * (2 * unit),
            "the restored SIMD loop lost lane state, saturation, or counted turns");
      const auto complete = core.state();
      core.restore(held);
      check(fixture::completed(core.run(total_words - 3), total_words - 3, total_clocks - 3) &&
                core.state() == complete,
            "pending loop mode did not survive snapshot replay");
      core.restore(begin);
      check(fixture::completed(core.run(total_words), total_words, total_clocks) &&
                core.state() == complete,
            "grouped grant changed the SIMD loop transition");
    }
  }
}

void mode_alu_saturation_counted_loop() {
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint32_t alusat = 1U << 13;
  constexpr std::uint64_t positive_limit = 0x7fffffff00;
  constexpr std::uint64_t negative_limit = 0x8000000000;
  constexpr std::uint64_t negative_one = 0xffffffff00;
  constexpr auto set_saturation = std::uint64_t{0x140200000000} | alusat;
  constexpr auto clear_saturation = std::uint64_t{0x142200000000} | alusat;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint32_t marker = 0x5391;
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t visa = 0x120500;
  constexpr unsigned body_size = 12;
  constexpr unsigned turns = 3;
  constexpr unsigned parcels = 3;
  constexpr unsigned compact_saving = 2;
  constexpr std::uint64_t do_counted = 0x0c0003000000;
  constexpr std::array body{fixture::add(6, 0, 1),
                            set_saturation,
                            fixture::immediate(3, marker),
                            fixture::add(4, 0, 1),
                            nop,
                            clear_saturation,
                            nop,
                            fixture::add(5, 0, 1),
                            fixture::add(8, 8, 2),
                            nop,
                            nop,
                            nop};
  static_assert(body.size() == body_size);
  std::array<std::uint64_t, body_size + 2> classic{};
  classic[0] = do_counted | body_size;
  std::ranges::copy(body, classic.begin() + 1);
  fixture::Program program(classic);
  sharc::CodeSpan mixed;
  fixture::append(mixed, do_counted | (body_size * parcels - compact_saving));
  constexpr std::size_t clear_successor = 6;
  for (std::size_t index = 0; index < body.size(); ++index) {
    if (index == clear_successor) {
      fixture::append(mixed, compact_nop, fixture::Width::short_word);
    } else {
      fixture::append(mixed, body[index]);
    }
  }
  fixture::append(mixed, compact_nop, fixture::Width::short_word);
  add_visa_code(program, visa, mixed.parcels);
  program.code.variants.front().entries.push_back(visa);
  for (const auto mode : fixture::numeric_modes) {
    const auto image = sharc::Core::compile(
        program.code,
        {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{simd, simd | alusat}});
    for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      const bool mixed_width = set == sharc::InstructionSet::visa;
      const auto start = mixed_width ? visa : base;
      const unsigned stride = mixed_width ? parcels : 1;
      const auto after_loop =
          start + (stride * (body_size + 1)) - (mixed_width ? compact_saving : 0);
      sharc::Core core(program.memory(), mode);
      core.reset(start, set);
      auto registers = core.registers();
      registers.mode1 = simd;
      registers.pe[0].data[0][0] = positive_limit;
      registers.pe[0].data[0][1] = 0x100;
      registers.pe[0].data[0][2] = 0x100;
      registers.pe[1].data[0][0] = negative_limit;
      registers.pe[1].data[0][1] = negative_one;
      registers.pe[1].data[0][2] = 0x200;
      fixture::install(core, image, registers);
      const auto begin = core.save();
      check(fixture::completed(core.run(3), 3, 3) && core.registers().pc == start + (3 * stride) &&
                core.registers().mode1 == (simd | alusat) &&
                core.registers().loop_address_depth == 1 &&
                core.registers().loop_counter_stack[0] == turns &&
                core.registers().pe[0].data[0][6] == negative_limit,
            "ALUSAT write did not preserve the early counted-loop frame");
      const auto held = core.save();
      check(fixture::completed(core.run(1), 1, 2) &&
                core.registers().pe[0].data[0][3] == (marker << 8) &&
                core.registers().pe[1].data[0][3] == (marker << 8),
            "mode-independent successor lost the literal write or Decode hold");
      constexpr unsigned total_words = 1 + (body_size * turns);
      constexpr unsigned total_clocks = total_words + (2 * turns);
      check(fixture::completed(core.run(total_words - 4), total_words - 4, total_clocks - 5) &&
                core.registers().pc == after_loop && core.registers().mode1 == simd &&
                core.registers().loop_address_depth == 0 &&
                core.registers().loop_counter_depth == 0 &&
                core.registers().pc_stack_pointer == 0 &&
                core.registers().pe[0].data[0][4] == positive_limit &&
                core.registers().pe[1].data[0][4] == negative_limit &&
                core.registers().pe[0].data[0][5] == negative_limit &&
                core.registers().pe[1].data[0][5] == positive_limit &&
                core.registers().pe[0].data[0][8] == turns * std::uint64_t{0x100} &&
                core.registers().pe[1].data[0][8] == turns * std::uint64_t{0x200},
            "saturating and wrapping loop turns lost their result, cycles or backedge");
      const auto complete = core.state();
      core.restore(held);
      check(fixture::completed(core.run(total_words - 3), total_words - 3, total_clocks - 3) &&
                core.state() == complete,
            "snapshot lost an in-loop pending MODE1 effect");
      core.restore(begin);
      check(fixture::completed(core.run(total_words), total_words, total_clocks) &&
                core.state() == complete,
            "grouped grant changed the long-loop MODE1 effects");
    }
  }
}

void mode_alu_saturation_write() {
  constexpr std::uint32_t alusat = 1U << 13;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint64_t set_saturation = 0x140200000000 | alusat;
  constexpr std::uint64_t clear_saturation = 0x142200000000 | alusat;
  constexpr std::uint64_t positive_limit = 0x7fffffff00;
  constexpr std::uint64_t negative_limit = 0x8000000000;
  constexpr std::uint64_t one = 0x100;
  constexpr std::uint64_t minus_one = 0xffffffff00;
  constexpr std::uint32_t short_base = 0x120500;
  constexpr std::uint32_t marker = 0x5391;
  const std::array instructions{set_saturation,
                                fixture::immediate(3, marker),
                                fixture::add(4, 0, 1),
                                clear_saturation,
                                std::uint64_t{},
                                fixture::add(5, 0, 1)};
  fixture::Program program(instructions);
  sharc::CodeSpan short_code;
  for (const auto word : instructions) { fixture::append(short_code, word); }
  add_visa_code(program, short_base, short_code.parcels);
  program.code.variants.front().entries.push_back(short_base);

  for (const auto mode : fixture::numeric_modes) {
    const auto image = sharc::Core::compile(
        program.code,
        {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{simd, simd | alusat}});
    for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      const bool visa = set == sharc::InstructionSet::visa;
      const auto start = visa ? short_base : fixture::code_address;
      const unsigned stride = visa ? 3 : 1;
      sharc::Core core(program.memory(), mode);
      core.reset(start, set);
      auto registers = core.registers();
      registers.mode1 = simd;
      registers.pe[0].data[0][0] = positive_limit;
      registers.pe[0].data[0][1] = one;
      registers.pe[1].data[0][0] = negative_limit;
      registers.pe[1].data[0][1] = minus_one;
      fixture::install(core, image, registers);
      check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == start + stride &&
                core.registers().mode1 == (simd | alusat),
            "ALUSAT bit write did not retire before its literal-register successor");
      const auto pending = core.save();
      check(fixture::completed(core.run(2), 2, 3) &&
                core.registers().pe[0].data[0][3] == (marker << 8) &&
                core.registers().pe[0].data[0][4] == positive_limit &&
                core.registers().pe[1].data[0][4] == negative_limit,
            "ALUSAT did not saturate the next positive and negative ALU overflows");
      check(fixture::completed(core.run(3), 3, 4) && core.registers().mode1 == simd &&
                core.registers().pc == start + stride * instructions.size() &&
                core.registers().pe[0].data[0][5] == negative_limit &&
                core.registers().pe[1].data[0][5] == positive_limit,
            "cleared ALUSAT did not restore integer wrapping on both lanes");
      const auto complete = core.state();
      core.restore(pending);
      check(fixture::completed(core.run(5), 5, 7) && core.state() == complete,
            "ALUSAT write changed its pending timing or arithmetic after restore");
    }
  }
}

struct FixSuccessor {
  std::uint64_t instruction;
  std::array<std::uint64_t, 2> input;
  std::array<std::uint64_t, 2> scale;
};

void mode_truncation_fix_successor(const FixSuccessor &form) {
  constexpr std::uint32_t trunc = 1U << 15;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint64_t set_trunc = 0x140200000000 | trunc;
  constexpr std::uint64_t clear_trunc = 0x142200000000 | trunc;
  constexpr std::array<std::uint64_t, 2> nearest{0xffffffff00, 0x200};
  constexpr std::array<std::uint64_t, 2> floor{0xfffffffe00, 0x100};
  const auto fix = form.instruction;
  const std::array words{set_trunc, fix, fix, clear_trunc, fix, fix};
  constexpr std::uint32_t short_base = 0x120500;
  fixture::Program program(words);
  sharc::CodeSpan short_code;
  for (const auto word : words) { fixture::append(short_code, word); }
  add_visa_code(program, short_base, short_code.parcels);
  program.code.variants.front().entries.push_back(short_base);
  for (const auto mode : fixture::numeric_modes) {
    const auto image = sharc::Core::compile(
        program.code,
        {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{simd, simd | trunc}});
    for (const bool visa : {false, true}) {
      sharc::Core core(program.memory(), mode);
      const auto start = visa ? short_base : fixture::code_address;
      const unsigned stride = visa ? 3 : 1;
      core.reset(start, visa ? sharc::InstructionSet::visa : sharc::InstructionSet::isa);
      auto registers = core.registers();
      registers.mode1 = simd;
      for (unsigned lane = 0; lane < form.input.size(); ++lane) {
        registers.pe[lane].data[0][2] = form.input[lane];
        registers.pe[lane].data[0][3] = form.scale[lane];
      }
      fixture::install(core, image, registers);
      const auto begin = core.save();
      const auto expect_fix =
          [&](unsigned index, unsigned clocks, const std::array<std::uint64_t, 2> &expected) {
            check(fixture::completed(core.run(1), 1, clocks) &&
                      core.registers().pc == start + stride * index &&
                      core.registers().pe[0].data[0][1] == expected[0] &&
                      core.registers().pe[1].data[0][1] == expected[1],
                  "FIX selected the wrong MODE1 context or issue clock");
          };
      check(fixture::completed(core.run(1), 1, 1) && core.registers().mode1 == (simd | trunc),
            "MODE1 TRUNC set did not retire");
      const auto pending = core.save();
      expect_fix(2, 2, nearest);
      expect_fix(3, 1, floor);
      check(fixture::completed(core.run(1), 1, 1) && core.registers().mode1 == simd,
            "MODE1 TRUNC clear did not retire");
      expect_fix(5, 2, floor);
      expect_fix(6, 1, nearest);
      const auto complete = core.state();
      core.restore(pending);
      check(fixture::completed(core.run(5), 5, 7) && core.state() == complete,
            "The pending MODE1 hold changed grouped FIX replay");
      core.restore(begin);
      check(fixture::completed(core.run(6), 6, 8) && core.state() == complete,
            "A complete grant changed MODE1/FIX retirement");
    }
  }
}

void mode_truncation_fix_successors() {
  // Both forms present -1.25 and +1.75 to the conversion. The scaled form
  // uses opposite exponent adjustments in the two physical lanes.
  constexpr FixSuccessor unscaled{.instruction = 0x013e000c9120, // R1 = FIX F2.
                                  .input = {0xbfa0000000, 0x3fe0000000},
                                  .scale = {0, 0}};
  constexpr FixSuccessor scaled{.instruction = 0x013e000d9123, // R1 = FIX F2 BY R3.
                                .input = {0xbf20000000, 0x4060000000},
                                .scale = {0x100, 0xffffffff00}};
  mode_truncation_fix_successor(unscaled);
  mode_truncation_fix_successor(scaled);
}

void mode_simd_successor_guard() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint64_t set_simd = 0x140200000000 | (1U << 21);
  constexpr std::uint64_t write_ustat = 0x140000000001;
  constexpr std::uint64_t mode_and_add = 0x707e39001412;
  for (const auto successor : {write_ustat, mode_and_add}) {
    fixture::Program program(std::array{set_simd, successor});
    const auto native = sharc::Core::compile(program.code);
    sharc::Core core(program.memory());
    sharc::Registers initial;
    initial.pc = base;
    fixture::install(core, native, initial);
    const auto before = core.registers();
    const auto refused = core.run(2);
    check(refused.has_fault && refused.fault.address == base &&
              refused.fault.instruction == set_simd && refused.progress == sharc::Progress{} &&
              core.registers() == before,
          "SIMD MODE1 write admitted a lane-dependent decoded successor");
  }
}

void mode_register_moves() {
  constexpr std::uint32_t base = fixture::code_address;
  constexpr std::uint32_t mode1 = 0x72;
  constexpr std::uint32_t bank = 1U << 10;
  constexpr std::uint32_t reserved = 1U << 29;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint64_t from_ustat1 = 0x773e39000000;
  constexpr std::uint32_t first_value = 0x1122;
  constexpr std::uint32_t second_value = 0x3344;
  fixture::Program program(std::array{fixture::immediate(mode1, bank),
                                      nop,
                                      fixture::immediate(2, first_value),
                                      from_ustat1,
                                      nop,
                                      fixture::immediate(2, second_value)});
  const auto image = sharc::Core::compile(
      program.code, {.callbacks = {}, .mode1_contexts = std::vector{0U, bank}});
  sharc::Core core(program.memory());
  (void)core.install(image, fixture::Program::variant_id);
  core.reset(base);
  auto registers = core.registers();
  registers.mode1 = reserved;
  core.set_registers(registers);
  check(fixture::completed(core.run(3), 3, 4) && core.registers().mode1 == (bank | reserved) &&
            core.registers().pe[0].data[1][2] == (first_value << 8) &&
            core.registers().pe[0].data[0][2] == 0,
        "MODE1 immediate write used the old bank or changed reserved bits");
  check(fixture::completed(core.run(3), 3, 4) && core.registers().mode1 == reserved &&
            core.registers().pe[0].data[0][2] == (second_value << 8) &&
            core.registers().pe[0].data[1][2] == (first_value << 8),
        "MODE1 restore from USTAT1 failed to select the primary bank");
}

void mode_memory_loads() {
  constexpr std::uint32_t ram_address = 0x80420;
  constexpr std::uint32_t ram_storage = 88;
  constexpr std::uint32_t compact_entry = 0x120142;
  constexpr std::uint64_t absolute_mode_load = 0x107200000000;
  constexpr std::uint16_t compact_mode_load = 0x1072;
  constexpr std::uint16_t compact_r2_immediate = 0x0f82;
  constexpr unsigned int parcel_bits = 16;
  constexpr std::uint32_t alternate_low_bank = 1U << 10;
  constexpr std::uint32_t preserved = 1U << 29;
  constexpr std::uint32_t result_word = 0x1327;
  fixture::Program program(std::array{
      absolute_mode_load | ram_address, std::uint64_t{0}, fixture::immediate(2, result_word)});
  const std::array<std::uint16_t, 6> compact_words{
      compact_mode_load,
      static_cast<std::uint16_t>(ram_address >> parcel_bits),
      static_cast<std::uint16_t>(ram_address),
      1,
      compact_r2_immediate,
      result_word};
  add_visa_code(program, compact_entry, compact_words);
  program.code.variants.front().entries.push_back(compact_entry);
  program.code.variants.front().layout.regions.push_back({.first = ram_address,
                                                          .count = 1,
                                                          .storage_id = ram_storage,
                                                          .byte_stride = 4,
                                                          .initialized = true});
  std::array storage{std::byte{0}, std::byte{4}, std::byte{0}, std::byte{0x10}};
  const auto image = sharc::Core::compile(program.code);
  sharc::Core core(program.memory(ram_storage, storage));
  (void)core.install(image, fixture::Program::variant_id);
  for (const auto isa : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
    const bool compact = isa == sharc::InstructionSet::visa;
    const auto entry = compact ? compact_entry : fixture::code_address;
    core.reset(entry, isa);
    auto registers = core.registers();
    registers.mode1 = preserved;
    core.set_registers(registers);
    check(fixture::completed(core.run(1), 1, 1) &&
              core.registers().pc == entry + (compact ? 3U : 1U) &&
              core.registers().mode1 == (preserved | alternate_low_bank),
          "absolute MODE1 load lost its word, PC width or reserved bits");
    const auto pending = core.save();
    check(fixture::completed(core.run(2), 2, 3) &&
              core.registers().pe[0].data[1][2] == (result_word << 8) &&
              core.registers().pe[0].data[0][2] == 0,
          "memory-loaded MODE1 lost the hold or selected the wrong register bank");
    const auto finished = core.state();
    core.restore(pending);
    check(fixture::completed(core.run(2), 2, 3) && core.state() == finished,
          "restoring an absolute MODE1 load lost its pending effect");
  }
}

void mode_load_from_data_register() {
  constexpr std::uint32_t visa = 0x130630;
  constexpr std::uint32_t alternate = 1U << 10;
  constexpr std::uint32_t preserved = 1U << 29;
  constexpr std::uint32_t marker = 0x5631;
  constexpr std::uint64_t read_r4 = 0x707e39000000; // MODE1 = R4.
  constexpr std::array visa_words{std::uint16_t{0x757e},
                                  std::uint16_t{0x393f}, // MODE1 = S4.
                                  std::uint16_t{1},      // Compact NOP.
                                  std::uint16_t{0x0f02},
                                  std::uint16_t{0},
                                  std::uint16_t{marker},
                                  std::uint16_t{1}};
  fixture::Program program(
      std::array{read_r4, std::uint64_t{}, fixture::immediate(2, marker), std::uint64_t{}});
  add_visa_code(program, visa, visa_words);
  program.code.variants.front().entries.push_back(visa);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = sharc::Core::compile(
        program.code,
        {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, alternate}});
    for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      const bool compact = set == sharc::InstructionSet::visa;
      const auto entry = compact ? visa : fixture::code_address;
      sharc::Core core(program.memory(), mode);
      core.reset(entry, set);
      auto initial = core.registers();
      initial.mode1 = preserved | alternate;
      constexpr auto wrong_bank = std::uint64_t{alternate} << 8;
      for (auto &lane : initial.pe) {
        lane.data[0][4] = wrong_bank;
        lane.data[1][4] = wrong_bank;
      }
      initial.pe[compact ? 1 : 0].data[1][4] = 0;
      fixture::install(core, native, initial);
      check(fixture::completed(core.run(1), 1, 1) && core.registers().mode1 == preserved &&
                core.registers().pc == entry + (compact ? 2U : 1U),
            "Data register MODE1 transfer used the wrong old data bank, lane or instruction size");
      const auto pending = core.save();
      check(fixture::completed(core.run(2), 2, 3) &&
                core.registers().pe[0].data[0][2] == (std::uint64_t{marker} << 8) &&
                core.registers().pe[0].data[1][2] == 0,
            "Data register MODE1 transfer lost its Decode hold or following bank");
      const auto finished = core.state();
      core.restore(pending);
      check(fixture::completed(core.run(2), 2, 3) && core.state() == finished,
            "Data register MODE1 transfer changed on replay");
    }
  }
}

constexpr std::uint32_t predicate_mode_simd = 1U << 21;
constexpr std::uint32_t predicate_mode_bank = 1U << 10;
constexpr std::uint32_t predicate_mode_literal = 0x4527;
constexpr unsigned predicate_mode_word_shift = 8;

struct ModeMoveCase {
  sharc::InstructionSet set;
  unsigned width;
  bool parallel;
};

void check_parallel_mode_compute(const sharc::Registers &before,
                                 const sharc::Registers &after,
                                 bool pex_selected) {
  constexpr std::array<std::uint64_t, 2> sums{13, 24};
  for (std::size_t lane = 0; lane < sums.size(); ++lane) {
    const bool computed = (lane == 0) == pex_selected;
    const auto expected =
        computed ? sums[lane] << predicate_mode_word_shift : before.pe[lane].data[1][4];
    check(after.pe[lane].data[1][4] == expected &&
              after.pe[lane].data[0][4] == before.pe[lane].data[0][4] && after.pe[lane].astat == 0,
          "Parallel MODE1 transfer lost the old ALU operands, destination bank or predicate");
  }
}

void verify_predicated_mode_move(sharc::Core &core,
                                 const sharc::NativeImage &image,
                                 ModeMoveCase shape,
                                 bool selected) {
  constexpr std::uint32_t reserved = 1U << 29;
  constexpr auto mode_without_bank = predicate_mode_simd | reserved;
  constexpr auto old_source = std::uint64_t{predicate_mode_simd} << predicate_mode_word_shift;
  constexpr auto primary_source = std::uint64_t{predicate_mode_simd | predicate_mode_bank}
                                  << predicate_mode_word_shift;
  constexpr auto result = std::uint64_t{predicate_mode_literal} << predicate_mode_word_shift;
  constexpr std::array<std::uint64_t, 2> left{9, 17};
  constexpr std::array<std::uint64_t, 2> right{4, 7};
  const bool use_s4 = shape.set == sharc::InstructionSet::visa;
  auto initial = core.registers();
  initial.mode1 = mode_without_bank | predicate_mode_bank;
  initial.pe[0].astat = static_cast<std::uint32_t>(selected);
  initial.pe[1].astat = static_cast<std::uint32_t>(!selected);
  for (std::size_t index = 0; index < initial.pe.size(); ++index) {
    auto &lane = initial.pe[index];
    lane.data[0][4] = primary_source;
    lane.data[1][4] = primary_source;
    lane.data[1][1] = left[index] << predicate_mode_word_shift;
    lane.data[1][2] = right[index] << predicate_mode_word_shift;
  }
  initial.pe[use_s4 ? 1 : 0].data[1][4] = old_source;
  fixture::install(core, image, initial);

  const auto first = core.run(1);
  const auto after = core.registers();
  check(fixture::completed(first, 1, 1) && after.pc == initial.pc + shape.width &&
            after.mode1 == (selected ? mode_without_bank : initial.mode1),
        "A predicated MODE1 move lost its PEx predicate, old source bank or reserved bits");
  if (shape.parallel) {
    check_parallel_mode_compute(initial, after, selected);
  } else {
    check(after.pe[0].astat == initial.pe[0].astat && after.pe[1].astat == initial.pe[1].astat,
          "A standalone MODE1 move changed the ALU status");
  }
  const auto pending = core.save();
  const auto clocks = selected ? 3U : 2U;
  check(fixture::completed(core.run(2), 2, clocks),
        "A predicated MODE1 move applied the wrong Decode hold");
  const auto successor = core.registers();
  for (std::size_t index = 0; index < successor.pe.size(); ++index) {
    const auto &data = successor.pe[index].data;
    const auto expected_alternate = selected ? initial.pe[index].data[1][2] : result;
    check(data[0][2] == (selected ? result : 0) && data[1][2] == expected_alternate,
          "A predicated MODE1 move selected the wrong bank for the successor");
  }
  const auto finished = core.state();
  core.restore(pending);
  check(fixture::completed(core.run(2), 2, clocks) && core.state() == finished,
        "A predicated MODE1 move changed its hold or result on replay");
}

void predicated_mode_register_moves(bool parallel) {
  constexpr std::uint32_t visa = 0x130650;
  constexpr std::uint64_t classic = 0x704039000000; // IF EQ MODE1 = R4.
  constexpr std::uint16_t add = 0x1412;             // R4 = R1 + R2.
  constexpr std::uint64_t nop = 0;
  constexpr std::array<std::uint16_t, 7> compact_parcels{0x7540,
                                                         0x393f, // IF EQ MODE1 = S4.
                                                         1,      // Compact NOP.
                                                         0x0f02,
                                                         0,
                                                         predicate_mode_literal,
                                                         1};
  constexpr std::array<std::uint16_t, 8> full_parcels{0x7540,
                                                      0x3900,
                                                      add, // IF EQ R4 = R1 + R2, MODE1 = S4.
                                                      1,   // Compact NOP.
                                                      0x0f02,
                                                      0,
                                                      predicate_mode_literal,
                                                      1};
  const auto classic_word = classic | (parallel ? std::uint64_t{add} : 0);
  fixture::Program program(
      std::array{classic_word, nop, fixture::immediate(2, predicate_mode_literal), nop});
  if (parallel) {
    add_visa_code(program, visa, full_parcels);
  } else {
    add_visa_code(program, visa, compact_parcels);
  }
  program.code.variants.front().entries.push_back(visa);
  const std::array shapes{
      ModeMoveCase{.set = sharc::InstructionSet::isa, .width = 1, .parallel = parallel},
      ModeMoveCase{
          .set = sharc::InstructionSet::visa, .width = parallel ? 3U : 2U, .parallel = parallel}};
  for (const auto mode : fixture::numeric_modes) {
    const auto image =
        sharc::Core::compile(program.code,
                             {.mode = mode,
                              .callbacks = {},
                              .mode1_contexts = std::vector{
                                  predicate_mode_simd, predicate_mode_simd | predicate_mode_bank}});
    for (const auto shape : shapes) {
      const auto entry = shape.set == sharc::InstructionSet::visa ? visa : fixture::code_address;
      for (const bool selected : {false, true}) {
        sharc::Core core(program.memory(), mode);
        core.reset(entry, shape.set);
        verify_predicated_mode_move(core, image, shape, selected);
      }
    }
  }
}

enum class FloatingControlTarget : std::uint8_t { mode1, flags };

void verify_floating_control_move(sharc::Core &core,
                                  const sharc::NativeImage &image,
                                  FloatingControlTarget target,
                                  std::uint64_t x_sum,
                                  bool select_x) {
  constexpr auto simd = 1U << 21;
  constexpr auto rnd32 = 1U << 16;
  constexpr auto output = 2U;
  constexpr auto level = 1U;
  constexpr auto floating_status = 1U << 10;
  constexpr auto two_and_quarter_plus_ulp = 0x4010000001ULL;
  constexpr auto one = 0x3f80000000ULL;
  constexpr auto half = 0x3f00000000ULL;
  constexpr auto quarter = 0x3e80000000ULL;
  constexpr auto three_quarters = 0x3f40000000ULL;
  const bool writes_mode = target == FloatingControlTarget::mode1;
  const auto parcels = core.state().instruction_set == sharc::InstructionSet::visa ? 3U : 1U;
  auto initial = core.registers();
  initial.mode1 = simd;
  initial.flags = output;
  initial.pe[0].astat = select_x ? 1 : 0;
  initial.pe[1].astat = select_x ? 0 : 1;
  initial.pe[0].data[0][1] = two_and_quarter_plus_ulp;
  initial.pe[0].data[0][2] = one;
  initial.pe[1].data[0][1] = half;
  initial.pe[1].data[0][2] = quarter;
  const std::uint32_t source = writes_mode ? simd | rnd32 : output | level;
  initial.pe[0].data[0][6] = std::uint64_t{source} << 8;
  fixture::install(core, image, initial);
  const auto saved = core.save();

  const auto first = core.run(1);
  const auto after = core.registers();
  check(fixture::completed(first, 1, 1) && after.pc == initial.pc + parcels &&
            after.pe[0].data[0][6] == (select_x ? x_sum : initial.pe[0].data[0][6]) &&
            after.pe[1].data[0][6] == (select_x ? 0 : three_quarters) &&
            after.pe[0].astat == (select_x ? floating_status : 0) &&
            after.pe[1].astat == (select_x ? 0 : floating_status),
        "Parallel control move lost the old float context, operands or SIMD predicates");
  const auto expected_mode = writes_mode && select_x ? simd | rnd32 : simd;
  const auto expected_level = !writes_mode && select_x ? level : 0;
  check(after.mode1 == expected_mode && after.flags == output &&
            after.flag_latches == expected_level && core.flag_outputs() == output,
        "Parallel floating ALU changed the old aliased control value or early pin drive");
  const auto follower_cycles = writes_mode && select_x ? 2U : 1U;
  check(fixture::completed(core.run(1), 1, follower_cycles) &&
            core.flag_outputs() == (output | expected_level),
        "Parallel floating control move advanced the wrong number of clocks");
  const auto finished = core.state();
  core.restore(saved);
  check(fixture::completed(core.run(2), 2, 1U + follower_cycles) && core.state() == finished,
        "Parallel floating control move changed under snapshot replay");
}

void floating_control_moves() {
  constexpr auto visa = 0x1306a0U;
  constexpr auto simd = 1U << 21;
  constexpr auto rnd32 = 1U << 16;
  constexpr std::uint64_t mode_move = 0x704139081612; // IF EQ F6 = F1 + F2, MODE1 = R6.
  constexpr std::uint64_t flag_move = 0x70413a881612; // IF EQ F6 = F1 + F2, FLAGS = R6.
  constexpr auto compact_nop = 0x000100000000ULL;
  for (const auto target : {FloatingControlTarget::mode1, FloatingControlTarget::flags}) {
    const auto packet = target == FloatingControlTarget::mode1 ? mode_move : flag_move;
    fixture::Program program(std::array{packet, std::uint64_t{0}});
    sharc::CodeSpan body;
    fixture::append(body, packet);
    fixture::append(body, compact_nop, fixture::Width::short_word);
    add_visa_code(program, visa, body.parcels);
    program.code.variants.front().entries.push_back(visa);
    for (const auto mode : fixture::numeric_modes) {
      const auto image = sharc::Core::compile(
          program.code,
          {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{simd, simd | rnd32}});
      const auto x_sum = mode == sharc::ExecutionMode::strict ? 0x4050000001ULL : 0x4050000000ULL;
      for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
        for (const bool select_x : {false, true}) {
          sharc::Core core(program.memory(), mode);
          core.reset(set == sharc::InstructionSet::visa ? visa : fixture::code_address, set);
          verify_floating_control_move(core, image, target, x_sum, select_x);
        }
      }
    }
  }
}

void disabled_core_timer_registers() {
  constexpr unsigned period_ureg = 0x6e;
  constexpr std::uint32_t period = 0x74638192;
  constexpr std::uint32_t initial_count = 0xfedcba98;
  constexpr std::uint32_t new_count = 0x81234567;
  constexpr std::uint32_t memory_address = 0x80520;
  constexpr std::uint32_t storage = 89;
  constexpr std::uint64_t read_period = 0x76ff01000000; // R2 = TPERIOD
  constexpr std::uint64_t read_count = 0x76ff81800000;  // R3 = TCOUNT
  constexpr std::uint64_t skip_count = 0x7041b7800000;  // IF EQ TCOUNT = R7
  constexpr std::uint64_t store_count = 0x116f00000000 | memory_address;
  constexpr std::uint64_t load_count = 0x106f00000000 | (memory_address + 1);
  constexpr std::array code{fixture::immediate(period_ureg, period),
                            read_period,
                            skip_count,
                            store_count,
                            load_count,
                            read_count,
                            std::uint64_t{0}};
  constexpr std::array input{std::byte{},
                             std::byte{},
                             std::byte{},
                             std::byte{},
                             std::byte{0x67},
                             std::byte{0x45},
                             std::byte{0x23},
                             std::byte{0x81}};
  constexpr std::array output{std::byte{0x98},
                              std::byte{0xba},
                              std::byte{0xdc},
                              std::byte{0xfe},
                              std::byte{0x67},
                              std::byte{0x45},
                              std::byte{0x23},
                              std::byte{0x81}};
  fixture::Program program(code);
  program.code.variants.front().layout.regions.push_back(
      fixture::normal_region(memory_address, 2, storage));
  sharc::Registers initial;
  initial.pc = fixture::code_address;
  initial.tcount = initial_count;
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    auto memory = input;
    sharc::Core core(program.memory(storage, memory), mode);
    fixture::install(core, native, initial);
    check(fixture::completed(core.run(3), 3, 3) && core.registers().tperiod == period &&
              core.registers().tcount == initial_count &&
              core.registers().pe[0].data[0][2] == (std::uint64_t{period} << 8),
          "Disabled timer register transfer changed the count or immediate readback");
    check(fixture::completed(core.run(1), 1, 1) && memory == output,
          "Disabled timer count lost its full normal-word store");
    const auto before_load = core.save();
    check(fixture::completed(core.run(2), 2, 2) && core.registers().tperiod == period &&
              core.registers().tcount == new_count &&
              core.registers().pe[0].data[0][3] == (std::uint64_t{new_count} << 8) &&
              core.registers().irptl == 0,
          "Disabled timer load changed the period, register readback, or interrupt latch");
    const auto after_load = core.state();
    core.restore(before_load);
    check(fixture::completed(core.run(2), 2, 2) && core.state() == after_load,
          "Disabled timer register state changed between replays");
  }
}

void visa_interrupt_return() {
  constexpr std::uint32_t foreground = 0x120114;
  constexpr std::uint32_t handler = 0x120241;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr sharc::InterruptRequest irq{.source = 17, .vector = fixture::code_address + 0x20};
  constexpr std::uint32_t interrupt_enable = 1U << 12;
  constexpr std::uint32_t p6_enable = 1U << 10;
  constexpr std::uint32_t p6_active = 1U << 20;
  constexpr std::uint32_t irq_tag = 1U << 25;
  constexpr unsigned int short_bits = 16;
  constexpr std::uint64_t compact_rti = 0x0bbe00000000;
  constexpr std::array<std::uint16_t, 3> foreground_words{0x0001, 0x0f81, 0x1234};
  constexpr std::array<std::uint16_t, 2> handler_words{0x0b80, 0x0bbe};

  fixture::Program program(std::array{jump | foreground});
  program.add_span(irq.vector, std::array{jump | handler});
  add_visa_code(program, foreground, foreground_words);
  add_visa_code(program, handler, handler_words);
  auto &variant = program.code.variants.front();
  variant.entries.push_back(handler + 1);
  variant.interrupt_vectors.push_back(irq);

  const auto image = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  (void)core.install(image, fixture::Program::variant_id);
  core.reset(fixture::code_address);
  auto registers = core.registers();
  registers.mode1 = interrupt_enable;
  registers.lirptl = p6_enable;
  core.set_registers(registers);
  check(fixture::completed(core.run(2), 2, 5) && core.registers().pc == foreground + 1 &&
            core.state().instruction_set == sharc::InstructionSet::visa,
        "startup did not reach the interrupted short-word instruction");
  core.latch_interrupt(irq.source);
  check(core.interrupt_ready(irq), "a declared native vector refused a short-word continuation");
  core.interrupt(irq);
  check(core.registers().pc == irq.vector && core.registers().pc_stack_pointer == 1 &&
            core.registers().pc_stack[0] == ((foreground + 1) | irq_tag) &&
            core.registers().lirptl == (p6_enable | p6_active) &&
            core.state().instruction_set == sharc::InstructionSet::isa,
        "P6 did not preserve the interrupted short-word PC on native vector entry");
  check(fixture::completed(core.run(2), 2, 5) && core.registers().pc == handler + 1 &&
            core.registers().pc_stack_pointer == 1 &&
            core.state().instruction_set == sharc::InstructionSet::visa,
        "false compact RTI did not fall through one parcel with the service frame intact");
  const auto paused = core.save();
  check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == foreground + 1 &&
            core.registers().pc_stack_pointer == 0 && core.registers().lirptl == p6_enable &&
            core.state().instruction_set == sharc::InstructionSet::visa,
        "taken compact RTI did not restore the original VISA address and finish P6");
  const auto returned = core.state();
  core.restore(paused);
  check(fixture::completed(core.run(1), 1, 4) && core.state() == returned,
        "replayed compact RTI changed the restored continuation");
  constexpr std::uint64_t resumed_result = 0x123400;
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == foreground + 3 &&
            core.registers().pe[0].data[0][1] == resumed_result,
        "the resumed compact immediate did not retire at its saved address");
  core.reset(handler + 1, sharc::InstructionSet::visa);
  const auto fault = core.run(1);
  check(fault.has_fault && fault.progress.instructions == 0 && fault.fault.address == handler + 1 &&
            fault.fault.instruction == compact_rti && fault.fault.instruction_bits == short_bits &&
            core.registers().pc_stack_pointer == 0,
        "unframed compact RTI lost its fault encoding or consumed a stack cell");
}

void visa_parallel_rti(const fixture::ReturnCompute &arith) {
  constexpr std::uint32_t handler = 0x120400;
  constexpr std::uint64_t jump_to_visa = 0x063e00000000;
  constexpr std::uint32_t interrupt_enable = 1U << 12;
  constexpr std::uint32_t p6_enable = 1U << 10;
  constexpr sharc::InterruptRequest request{.source = 17, .vector = fixture::code_address + 0x20};
  const std::array return_parcels{std::uint16_t{0x0b3e},
                                  static_cast<std::uint16_t>(arith.compute >> 16),
                                  static_cast<std::uint16_t>(arith.compute)};
  fixture::Program program(std::array{std::uint64_t{0}});
  program.add_span(request.vector, std::array{jump_to_visa | handler});
  add_visa_code(program, handler, return_parcels);
  program.code.variants.front().interrupt_vectors = {request};
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  sharc::Registers initial;
  initial.pc = fixture::code_address;
  initial.mode1 = interrupt_enable;
  initial.lirptl = p6_enable;
  std::ranges::copy(arith.input, initial.pe[0].data[0].begin());
  fixture::install(core, native, initial);
  core.latch_interrupt(request.source);
  core.interrupt(request);
  check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == handler &&
            core.state().instruction_set == sharc::InstructionSet::visa,
        "Classic interrupt vector missed full-width VISA RTI");
  check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == fixture::code_address &&
            core.state().instruction_set == sharc::InstructionSet::isa &&
            core.registers().pe[0].data[0][0] == arith.result &&
            core.registers().pe[0].data[0][3] == arith.difference &&
            core.registers().pc_stack_pointer == 0 && core.registers().lirptl == p6_enable,
        "VISA arithmetic RTI did not restore the Classic continuation and acknowledge P6");
}

enum class IndexedModeForm : std::uint8_t { isa, visa_full, visa_compact };
enum class IndexedModeAddress : std::uint8_t { register_offset, postmodify, immediate_offset };

std::uint64_t indexed_mode_instruction(IndexedModeAddress address,
                                       bool program,
                                       bool compact,
                                       std::uint32_t displacement) {
  constexpr std::uint64_t register_offset_i1_m3 = 0x42c000000000;
  constexpr std::uint64_t immediate_i1_to_mode1 = 0xa27200000000;
  constexpr std::uint64_t compact_immediate_i1 = 0x920800000000;
  constexpr std::uint64_t unconditional = 0x003e00000000;
  constexpr std::uint64_t mode_register = std::uint64_t{0x72} << 23;
  constexpr std::uint64_t register_pm = std::uint64_t{1} << 32;
  constexpr std::uint64_t modify_index = std::uint64_t{1} << 44;
  constexpr std::uint64_t immediate_pm = std::uint64_t{1} << 44;
  constexpr std::uint64_t compact_immediate_pm = std::uint64_t{1} << 38;
  constexpr unsigned compact_immediate_shift = 16;
  constexpr std::uint32_t compact_immediate_mask = 0x7f;
  constexpr std::uint64_t no_compute = 0x003f0000;
  // I1/M3 on DM becomes I9/M11 with the PM select bit.
  if (address != IndexedModeAddress::immediate_offset) {
    const auto update = address == IndexedModeAddress::postmodify ? modify_index : 0;
    return register_offset_i1_m3 | unconditional | mode_register | update |
           (program ? register_pm : 0) | (compact ? no_compute : 0);
  }
  const auto negative = std::uint32_t{0} - displacement;
  if (compact) {
    return compact_immediate_i1 | mode_register | (program ? compact_immediate_pm : 0) |
           (std::uint64_t{negative & compact_immediate_mask} << compact_immediate_shift);
  }
  return immediate_i1_to_mode1 | (program ? immediate_pm : 0) | negative;
}

void indexed_mode_load(IndexedModeAddress address, sharc::MemorySpace bus, IndexedModeForm form) {
  constexpr auto classic = fixture::code_address;
  constexpr std::uint32_t visa = 0x130500;
  constexpr std::uint64_t jump_to_visa = 0x063e00000000 | visa;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint32_t mode_cell = 0x80740;
  constexpr std::uint32_t storage = 79;
  constexpr std::uint32_t alternate_bank = 1U << 10;
  constexpr std::uint32_t alternate_dag1 = 1U << 4;
  constexpr std::uint32_t alternate_dag2 = 1U << 6;
  constexpr std::uint32_t circular_buffer = 1U << 24;
  constexpr std::uint32_t modifier = 2;
  constexpr std::uint32_t full_displacement = 129;
  constexpr std::uint32_t packed_displacement = 64;
  constexpr std::uint32_t buffer_length = 4;
  constexpr std::uint32_t result = 0x5631;
  const bool program = bus == sharc::MemorySpace::program;
  const bool postmodified = address == IndexedModeAddress::postmodify;
  const bool immediate = address == IndexedModeAddress::immediate_offset;
  const bool compact = form == IndexedModeForm::visa_compact;
  const auto displacement = compact ? packed_displacement : full_displacement;
  const auto dag = program ? 8U : 0U;
  const auto loaded_mode = alternate_bank | (program ? alternate_dag2 : alternate_dag1);
  const auto mode_load = indexed_mode_instruction(address, program, compact, displacement);
  const bool use_visa = form != IndexedModeForm::isa;
  const auto width = compact ? fixture::Width::wide_word : fixture::Width::full_word;
  const auto base = use_visa ? visa : classic;
  const auto parcel_count = compact ? 2U : 3U;
  const auto following = base + (use_visa ? parcel_count : 1U);
  const auto marker = fixture::immediate(2, result);
  const std::array words{use_visa ? jump_to_visa : mode_load, std::uint64_t{}, marker, idle};
  fixture::Program fixture_program(words);
  if (use_visa) {
    sharc::CodeSpan body;
    fixture::append(body, mode_load, width);
    fixture::append(body, compact_nop, fixture::Width::short_word);
    fixture::append(body, marker);
    fixture::append(body, compact_nop, fixture::Width::short_word);
    add_visa_code(fixture_program, visa, body.parcels);
  }
  auto region = fixture::normal_region(mode_cell, 1, storage);
  region.space = bus;
  fixture_program.code.variants.front().layout.regions.push_back(region);
  std::array saved_mode{
      program ? std::byte{0x40} : std::byte{0x10}, std::byte{4}, std::byte{0}, std::byte{0}};
  sharc::Registers initial;
  initial.pc = classic;
  initial.mode1 = postmodified ? circular_buffer : 0;
  initial.dag[0][dag + 1].index = postmodified ? mode_cell : mode_cell - modifier;
  if (immediate) { initial.dag[0][dag + 1].index = mode_cell + displacement; }
  initial.dag[0][dag + 1].base = mode_cell - (buffer_length - 1);
  initial.dag[0][dag + 1].length = buffer_length;
  initial.dag[0][dag + 3].modifier = modifier;
  initial.dag[1][dag + 1].index = mode_cell + buffer_length;
  auto expected_dag = initial.dag;
  if (postmodified) { expected_dag[0][dag + 1].index = mode_cell + modifier - buffer_length; }
  for (const auto mode : fixture::numeric_modes) {
    const auto image = sharc::Core::compile(
        fixture_program.code,
        {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{initial.mode1, loaded_mode}});
    sharc::Core core(fixture_program.memory(storage, saved_mode), mode);
    fixture::install(core, image, initial);
    if (use_visa) {
      check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == base &&
                core.state().instruction_set == sharc::InstructionSet::visa,
            "Classic entry did not reach the declared VISA MODE1 load");
    }
    const auto before = core.save();
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == following &&
              core.registers().mode1 == loaded_mode && core.registers().dag == expected_dag,
          "Indexed MODE1 load lost the old address, bank or circular index update");
    const auto after = core.state();
    core.restore(before);
    check(fixture::completed(core.run_until(initial.emuclk + (use_visa ? 5 : 1)), 1, 1) &&
              core.state() == after,
          "Indexed MODE1 load changed at a one-clock deadline or during replay");
    check(fixture::completed(core.run(2), 2, 3) && core.registers().pe[0].data[0][2] == 0 &&
              core.registers().pe[0].data[1][2] == (result << 8),
          "Indexed MODE1 load lost the Decode hold or selected the wrong register bank");
  }
}

namespace predicated_mode {

constexpr auto classic = fixture::code_address;
constexpr std::uint32_t visa = 0x130540;
constexpr std::uint64_t jump_to_visa = 0x063e00000000 | visa;
constexpr std::uint64_t conditional_dm = 0x52c039000000; // IF EQ MODE1 = DM(I1,M3).
constexpr std::uint64_t add_r6_r4_r5 = 0x1645;
constexpr auto program_bus = std::uint64_t{1} << 32;
constexpr auto force_long = std::uint64_t{1} << 30;
constexpr std::uint64_t compact_nop = 0x000100000000;
constexpr std::uint32_t mode_cell = 0x80740;
constexpr std::uint32_t unknown_cell = 0x9f000;
constexpr std::uint32_t storage = 79;
constexpr std::uint32_t simd = 1U << 21;
constexpr std::uint32_t alternate_bank = 1U << 10;
constexpr std::uint32_t loaded_mode = simd | alternate_bank;
constexpr std::uint32_t equal = 1;
constexpr std::uint32_t monitor_alignment = 1U << 21;
constexpr std::uint32_t unaligned_sticky = 1U << 20;
constexpr std::uint32_t illegal_input = 1U << 2;
constexpr std::uint32_t modifier = 2;
constexpr std::uint32_t result = 0x5631;
constexpr unsigned int word_shift = 8;

struct Packet {
  bool visa{};
  bool add{};
  bool long_word{};
};

struct Expected {
  bool x;
  bool y;
  std::uint32_t index;
};

void check_arithmetic(const sharc::Registers &registers, const Expected &item, bool add) {
  const auto expected_x = add && item.x ? 3U << word_shift : 0;
  const auto expected_y = add && item.y ? 7U << word_shift : 0;
  check(registers.pe[0].data[0][6] == expected_x && registers.pe[0].data[1][6] == 0 &&
            registers.pe[1].data[0][6] == expected_y && registers.pe[1].data[1][6] == 0,
        "Parallel MODE1 load redirected the compute or used the wrong condition");
}

void check_case(sharc::Core &core,
                const sharc::NativeImage &image,
                const Expected &item,
                unsigned int dag,
                Packet packet) {
  const auto following = packet.visa ? visa + 3 : classic + 1;
  sharc::Registers initial;
  initial.pc = classic;
  initial.mode1 = simd;
  initial.mode2 = monitor_alignment;
  initial.pe[0].astat = item.x ? equal : 0;
  initial.pe[1].astat = item.y ? equal : 0;
  initial.pe[0].data[0][4] = 1U << word_shift;
  initial.pe[0].data[0][5] = 2U << word_shift;
  initial.pe[1].data[0][4] = 3U << word_shift;
  initial.pe[1].data[0][5] = 4U << word_shift;
  const auto source = mode_cell + static_cast<unsigned>(packet.long_word);
  initial.dag[0][dag + 1].index = item.x ? source : unknown_cell;
  initial.dag[0][dag + 3].modifier = modifier;
  fixture::install(core, image, initial);
  if (packet.visa) {
    check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == visa,
          "Classic entry did not reach the predicated VISA MODE1 load");
  }
  const auto saved = core.save();
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == following &&
            core.registers().mode1 == (item.x ? loaded_mode : simd) &&
            core.registers().dag[0][dag + 1].index == item.index,
        "Predicated MODE1 transfer or DAG update used the wrong lane");
  const bool unaligned = packet.long_word && item.x;
  check(core.registers().irptl == (unaligned ? illegal_input : 0) &&
            core.registers().pe[0].stky == (unaligned ? unaligned_sticky : 0),
        "Predicated MODE1 load lost the forced-long alignment effect");
  check_arithmetic(core.registers(), item, packet.add);
  const auto clocks = item.x ? 3U : 2U;
  const auto bank = item.x ? 1U : 0U;
  check(fixture::completed(core.run(2), 2, clocks) &&
            core.registers().pe[0].data[bank][2] == (result << 8) &&
            core.registers().pe[0].data[1 - bank][2] == 0,
        "Predicated MODE1 load applied an incorrect Decode hold or data bank");
  const auto final = core.state();
  core.restore(saved);
  check(fixture::completed(core.run(3), 3, clocks + 1) && core.state() == final,
        "Predicated MODE1 load changed under snapshot replay");
}

void indexed_load(Packet packet, sharc::MemorySpace bus) {
  const bool program_space = bus == sharc::MemorySpace::program;
  const auto conditional_load = conditional_dm | (program_space ? program_bus : 0) |
                                (packet.add ? add_r6_r4_r5 : 0) |
                                (packet.long_word ? force_long : 0);
  const auto dag = program_space ? 8U : 0U;
  const auto marker = fixture::immediate(2, result);
  fixture::Program program(
      std::array{packet.visa ? jump_to_visa : conditional_load, std::uint64_t{}, marker, idle});
  if (packet.visa) {
    sharc::CodeSpan body;
    fixture::append(body, conditional_load);
    fixture::append(body, compact_nop, fixture::Width::short_word);
    fixture::append(body, marker);
    fixture::append(body, compact_nop, fixture::Width::short_word);
    add_visa_code(program, visa, body.parcels);
  }
  const auto source = mode_cell + static_cast<unsigned>(packet.long_word);
  const auto cells = packet.long_word ? 2U : 1U;
  auto region = fixture::normal_region(source, cells, storage);
  region.space = bus;
  program.code.variants.front().layout.regions.push_back(region);
  std::array<std::byte, sizeof(std::uint64_t)> mode_word{
      std::byte{0}, std::byte{4}, std::byte{0x20}};

  const std::array cases{Expected{.x = false, .y = false, .index = unknown_cell},
                         Expected{.x = false, .y = true, .index = unknown_cell + modifier},
                         Expected{.x = true, .y = false, .index = source + modifier},
                         Expected{.x = true, .y = true, .index = source + modifier}};
  for (const auto arithmetic : fixture::numeric_modes) {
    const auto image = sharc::Core::compile(
        program.code,
        {.mode = arithmetic, .callbacks = {}, .mode1_contexts = std::vector{simd, loaded_mode}});
    for (const auto item : cases) {
      sharc::Core core(program.memory(storage, mode_word), arithmetic);
      check_case(core, image, item, dag, packet);
    }
  }
}

}

void mode_load_before_interrupt_return() {
  constexpr std::uint32_t foreground = 0x130162;
  constexpr std::uint32_t short_handler = 0x130321;
  constexpr std::uint32_t saved_mode_address = 0x80740;
  constexpr std::uint32_t ram_storage = 79;
  constexpr std::uint32_t interrupt_enable = 1U << 12;
  constexpr std::uint32_t alternate_bank = 1U << 10;
  constexpr std::uint32_t service_mode = interrupt_enable | alternate_bank;
  constexpr std::uint32_t first_slot_marker = 0x347f;
  constexpr std::uint64_t entry_marker = 0x715c00;
  constexpr unsigned int mode1 = 0x72;
  constexpr std::uint64_t jump_to_visa = 0x063e00000000;
  constexpr std::uint64_t delayed_jump = 1ULL << 26;
  constexpr std::uint64_t classic_mode_load = 0x107200000000 | saved_mode_address;
  constexpr std::uint64_t rti = 0x0b3e00000000;
  constexpr std::uint16_t short_rti = 0x0bbe;
  constexpr unsigned int parcel_bits = 16;
  constexpr std::uint64_t resumed_word = 0x246800;
  constexpr std::array<std::uint16_t, 2> foreground_words{0x0f83, 0x2468};
  constexpr sharc::InterruptRequest programmed{.source = 13,
                                               .vector = fixture::code_address + 0x30};
  constexpr sharc::InterruptRequest automatic{.source = 8, .vector = fixture::code_address + 0x48};
  constexpr std::array<std::uint16_t, 6> short_body{
      0x0f84,
      0x715c,
      static_cast<std::uint16_t>(classic_mode_load >> (2 * parcel_bits)),
      static_cast<std::uint16_t>(saved_mode_address >> parcel_bits),
      static_cast<std::uint16_t>(saved_mode_address),
      short_rti};
  fixture::Program program(std::array{jump_to_visa | foreground});
  program.add_span(programmed.vector,
                   std::array{jump_to_visa | delayed_jump | short_handler,
                              fixture::immediate(2, first_slot_marker),
                              fixture::immediate(mode1, service_mode)});
  program.add_span(automatic.vector, std::array{classic_mode_load, rti});
  add_visa_code(program, foreground, foreground_words);
  add_visa_code(program, short_handler, short_body);
  auto &variant = program.code.variants.front();
  variant.interrupt_vectors = {programmed, automatic};
  variant.layout.regions.push_back({.first = saved_mode_address,
                                    .count = 1,
                                    .storage_id = ram_storage,
                                    .byte_stride = 4,
                                    .initialized = true});
  std::array saved_mode{std::byte{0}, std::byte{0x10}, std::byte{0}, std::byte{0}};
  const auto image = sharc::Core::compile(
      program.code,
      {.callbacks = {}, .mode1_contexts = std::vector{interrupt_enable, service_mode}});
  sharc::Core core(program.memory(ram_storage, saved_mode));
  (void)core.install(image, fixture::Program::variant_id);

  for (const auto request : {programmed, automatic}) {
    const bool pushes_status = request.source == automatic.source;
    const auto imask = 1U << request.source;
    core.reset(fixture::code_address);
    auto registers = core.registers();
    registers.mode1 = pushes_status ? service_mode : interrupt_enable;
    registers.mmask = 0;
    registers.imask |= imask;
    registers.pe[0].data = {};
    core.set_registers(registers);
    check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == foreground,
          "the fixture did not enter its short-word background");
    core.latch_interrupt(request.source);
    check(core.interrupt_ready(request), "the fixture interrupt was not eligible");
    core.interrupt(request);
    if (!pushes_status) {
      check(fixture::completed(core.run(2), 2, 2) && core.registers().pc == programmed.vector + 2 &&
                core.registers().mode1 == interrupt_enable &&
                core.registers().pe[0].data[0][2] == (first_slot_marker << 8),
            "the first slot failed to use the interrupted register bank");
      const auto last_slot = core.save();
      check(fixture::completed(core.run(2), 2, 3) && core.registers().pc == short_handler + 2 &&
                core.registers().mode1 == service_mode &&
                core.registers().pe[0].data[1][4] == entry_marker &&
                core.registers().pe[0].data[0][4] == 0,
            "the final slot lost the mode change at the short-word destination");
      const auto entered = core.state();
      core.restore(last_slot);
      check(fixture::completed(core.run(2), 2, 3) && core.state() == entered,
            "the saved final slot lost its redirect or the new register bank");
    }
    const auto return_pc = pushes_status ? request.vector + 1 : short_handler + 5;
    check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == return_pc &&
              core.registers().mode1 == interrupt_enable &&
              core.registers().status_depth == (pushes_status ? 1 : 0) &&
              core.registers().pc_stack_pointer == 1 && core.registers().imaskp == imask,
          "the MODE1 load did not retire before RTI with the service frame intact");
    const auto pending = core.save();
    check(fixture::completed(core.run(1), 1, 5) && core.registers().pc == foreground &&
              core.registers().mode1 == (pushes_status ? service_mode : interrupt_enable) &&
              core.registers().imaskp == 0 && core.registers().status_depth == 0 &&
              core.registers().pc_stack_pointer == 0 &&
              core.state().instruction_set == sharc::InstructionSet::visa,
          "RTI lost the Decode hold, saved mode or short-word continuation");
    const auto returned = core.state();
    core.restore(pending);
    check(fixture::completed(core.run(1), 1, 5) && core.state() == returned,
          "the snapshot lost the pending mode effect during interrupt return");
    const auto bank = pushes_status ? 1U : 0U;
    check(fixture::completed(core.run(1), 1, 1) &&
              core.registers().pe[0].data[bank][3] == resumed_word &&
              core.registers().pe[0].data[bank ^ 1U][3] == 0,
          "the interrupted program resumed with the wrong register bank");
  }
}

void visa_code_alias() {
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t visa = 0x120180;
  constexpr std::uint64_t dm_store = 0x110000000000;
  constexpr unsigned register_shift = 8;
  fixture::Program program(std::array{dm_store | visa});
  const auto first_parcel = program.bytes.size();
  add_visa_code(program, visa, std::array<std::uint16_t, 3>{});
  program.code.variants.front().layout.regions.push_back(
      {.view = sharc::MemoryView::short_word,
       .first = visa,
       .count = 1,
       .storage_id = fixture::Program::storage_id,
       .byte_offset = first_parcel,
       .byte_stride = sizeof(std::uint16_t),
       .initialized = true});
  const auto image = fixture::compile(program.code, sharc::ExecutionMode::strict);
  sharc::Core core(program.memory());
  core.reset(base);
  (void)core.install(image, fixture::Program::variant_id);
  check(fixture::completed(core.run(1), 1, 1), "equal VISA alias store revoked the binding");
  core.reset(base);
  auto registers = core.registers();
  registers.pe[0].data[0][0] = 1U << register_shift;
  core.set_registers(registers);
  const auto changed = core.run(1);
  check(changed.has_fault && changed.progress == sharc::Progress{} &&
            changed.fault.detail.contains("store may alias prepared instruction storage") &&
            program.bytes[first_parcel] == std::byte{0} && core.registers().pc == base,
        "a changed VISA parcel was written without a prepared transition");
}

constexpr std::uint64_t explicit_loop_pop = 0x174000000000;

void verify_explicit_loop_stack(sharc::Core &core, sharc::InstructionSet set, std::uint32_t entry) {
  const auto step = set == sharc::InstructionSet::visa ? 3U : 1U;
  constexpr auto loop_empty = 1U << 26;
  constexpr auto saved_end = 0x30123456U;
  constexpr auto saved_count = 0x87654321U;
  constexpr auto saved_return = 0x1234U;
  constexpr auto raw_shift = 8U;
  constexpr auto empty_raw = std::uint64_t{0xffffffff} << raw_shift;
  core.reset(entry, set);
  auto initial = core.registers();
  initial.loop_address_stack[0] = saved_end;
  initial.loop_counter_stack[0] = saved_count;
  initial.pc_stack_pointer = 1;
  initial.pc_stack[0] = saved_return;
  core.set_registers(initial);
  const auto start = core.save();
  check(fixture::completed(core.run(1), 1, 1) && core.registers().loop_address_depth == 1 &&
            core.registers().loop_counter_depth == 1 &&
            (core.registers().pe[0].stky & loop_empty) == 0,
        "PUSH LOOP did not expose one synchronized loop stack cell");
  check(fixture::completed(core.run(2), 2, 2) &&
            core.registers().pe[0].data[0][0] == (std::uint64_t{saved_end} << raw_shift) &&
            core.registers().pe[0].data[0][1] == (std::uint64_t{saved_count} << raw_shift),
        "PUSH LOOP did not preserve the stored address or counter");
  check(fixture::completed(core.run(3), 3, 3), "POP LOOP and readbacks did not retire");
  const auto end = core.state();
  check(end.registers.loop_address_depth == 0 && end.registers.loop_counter_depth == 0 &&
            end.registers.loop_address_stack == initial.loop_address_stack &&
            end.registers.loop_counter_stack == initial.loop_counter_stack &&
            end.registers.pc_stack == initial.pc_stack &&
            end.registers.pc_stack_pointer == initial.pc_stack_pointer &&
            (end.registers.pe[0].stky & loop_empty) != 0 &&
            end.registers.pe[0].data[0][2] == empty_raw &&
            end.registers.pe[0].data[0][3] == empty_raw,
        "POP LOOP lost a retained cell, changed PCSTK or exposed the wrong empty readback");
  core.restore(start);
  check(fixture::completed(core.run(6), 6, 6) && core.state() == end,
        "Grouped loop stack effects differed after restoring the original snapshot");

  constexpr unsigned pop_index = 3;
  core.reset(entry + (step * pop_index), set);
  const auto before = core.registers();
  const auto fault = core.run(1);
  check(fault.has_fault && fault.progress == sharc::Progress{} &&
            fault.fault.instruction == explicit_loop_pop && core.registers() == before,
        "An empty explicit pop changed a loop or PC stack cell");
}

void explicit_loop_stack_forms() {
  constexpr std::array<std::uint64_t, 7> words{
      0x178000000000,    // PUSH LOOP.
      0x767f00000000,    // R0 = LADDR.
      0x767f80800000,    // R1 = CURLCNTR.
      explicit_loop_pop, // POP LOOP.
      0x767f01000000,    // R2 = LADDR.
      0x767f81800000,    // R3 = CURLCNTR.
      0,
  };
  constexpr auto classic = fixture::code_address;
  constexpr auto visa = 0x125100U;
  constexpr auto long_visa_step = 3U;
  constexpr auto pop_index = 3U;
  fixture::Program program(words);
  sharc::CodeSpan parcels;
  for (const auto word : words) { fixture::append(parcels, word); }
  fixture::add_visa_code(program, visa, parcels.parcels);
  program.code.variants.front().entries = {
      classic, classic + pop_index, visa, visa + (pop_index * long_visa_step)};
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    verify_explicit_loop_stack(core, sharc::InstructionSet::isa, classic);
    verify_explicit_loop_stack(core, sharc::InstructionSet::visa, visa);
  }
}

constexpr std::uint64_t push_loop_status = 0x17a000000000;
constexpr std::uint64_t pop_loop_status_pc_flush = 0x175600000000;

void verify_combined_loop_stack(sharc::Core &core, sharc::InstructionSet set, std::uint32_t entry) {
  constexpr auto addr_cell = 0x30123456U;
  constexpr auto count_cell = 9U;
  constexpr auto return_cell = 0x1234U;
  constexpr auto astat_x = 1U;
  constexpr auto astat_y = 2U;
  const auto width = set == sharc::InstructionSet::visa ? 3U : 1U;
  core.reset(entry, set);
  auto registers = core.registers();
  registers.loop_address_stack[0] = addr_cell;
  registers.loop_counter_stack[0] = count_cell;
  registers.pc_stack_pointer = 1;
  registers.pc_stack[0] = return_cell;
  registers.pe[0].astat = astat_x;
  registers.pe[1].astat = astat_y;
  core.set_registers(registers);
  check(fixture::completed(core.run(1), 1, 1) && core.registers().loop_address_depth == 1 &&
            core.registers().loop_counter_depth == 1 && core.registers().status_depth == 1 &&
            core.registers().pc_stack_pointer == 1 &&
            core.registers().status_stack[0].astat_x == astat_x &&
            core.registers().status_stack[0].astat_y == astat_y,
        "PUSH LOOP and PUSH STS did not publish both sets of stack state together");
  auto changed = core.registers();
  changed.pe[0].astat = 0;
  changed.pe[1].astat = 0;
  core.set_registers(changed);
  const auto before_pop = core.save();
  const auto pop = core.run(1);
  check(fixture::completed(pop, 1, 2),
        "The combined pop missed the preceding PUSH STS Decode hold");
  check(core.instruction_cache().invalidation_pending,
        "The combined pop did not retire together with FLUSH CACHE");
  const auto popped = core.state();
  check(popped.registers.loop_address_depth == 0 && popped.registers.loop_counter_depth == 0 &&
            popped.registers.status_depth == 0 && popped.registers.pc_stack_pointer == 0 &&
            popped.registers.loop_address_stack[0] == addr_cell &&
            popped.registers.loop_counter_stack[0] == count_cell &&
            popped.registers.pc_stack[0] == return_cell &&
            popped.registers.pe[0].astat == astat_x && popped.registers.pe[1].astat == astat_y,
        "The combined pop lost a raw frame or did not restore both status lanes");
  check(fixture::completed(core.run(2), 2, 3) && core.instruction_cache().known_empty &&
            !core.instruction_cache().invalidation_pending,
        "The combined pop did not settle its cache and control effects");
  const auto settled = core.state();
  core.restore(before_pop);
  check(fixture::completed(core.run(3), 3, 5) && core.state() == settled,
        "Grouped and separately bounded combined stack control diverged");

  core.reset(entry + width, set);
  auto empty_status = core.registers();
  empty_status.loop_address_depth = 1;
  empty_status.loop_counter_depth = 1;
  empty_status.pc_stack_pointer = 1;
  core.set_registers(empty_status);
  const auto refused = core.run(1);
  check(refused.has_fault && refused.progress == sharc::Progress{} &&
            core.registers() == empty_status && !core.instruction_cache().invalidation_pending,
        "An empty status frame let the pop retire a loop, PC or cache effect");
}

void combined_loop_stack_forms() {
  constexpr std::array words{push_loop_status,
                             pop_loop_status_pc_flush,
                             std::uint64_t{0},
                             std::uint64_t{0},
                             std::uint64_t{0}};
  constexpr auto classic = fixture::code_address;
  constexpr auto visa = 0x125180U;
  constexpr auto visa_long = 3U;
  fixture::Program program(words);
  sharc::CodeSpan parcels;
  for (const auto word : words) { fixture::append(parcels, word); }
  fixture::add_visa_code(program, visa, parcels.parcels);
  program.code.variants.front().entries = {classic, classic + 1, visa, visa + visa_long};
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    verify_combined_loop_stack(core, sharc::InstructionSet::isa, classic);
    verify_combined_loop_stack(core, sharc::InstructionSet::visa, visa);
  }
}

void visa_counted_loop_forms() {
  visa_loop_abort();
  ustat_counted_loops();
  visa_nested_counted_loops();
  visa_short_counted_loops();
}

void owner_boundary_forms() {
  for (const auto mode : fixture::numeric_modes) {
    declared_owner_boundary(mode);
    visa_owner_boundary(mode);
  }
}

void active_loop_stack_pop(sharc::ExecutionMode mode, bool near_fetch) {
  constexpr auto base = fixture::code_address;
  constexpr unsigned end_offset = 16;
  constexpr unsigned early = 2;
  constexpr unsigned fetch_offset = 12;
  constexpr std::uint64_t counted_do_three = 0x0c0003000000;
  constexpr std::uint32_t frame = 0xef000000;
  constexpr std::uint32_t loop_empty = 1U << 26;
  constexpr std::uint32_t pc_empty = 1U << 22;
  constexpr std::uint64_t pop_pc = 0x170400000000;
  constexpr std::uint32_t marker = 0x345;
  const auto slot = near_fetch ? fetch_offset : early;
  std::array<std::uint64_t, end_offset + 3> words{};
  words[0] = counted_do_three | end_offset;
  words[slot] = explicit_loop_pop;
  words[slot + 1] = pop_pc;
  words[end_offset + 1] = fixture::immediate(2, marker);
  fixture::Program program(words);
  const auto image = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  core.reset(base);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  check(fixture::completed(core.run(slot), slot, slot) && core.registers().pc == base + slot &&
            core.registers().loop_address_depth == 1 && core.registers().loop_counter_depth == 1 &&
            core.registers().pc_stack_pointer == 1 && core.registers().pc_stack[0] == base + 1 &&
            core.registers().loop_address_stack[0] == (frame | (base + end_offset)),
        "The declared long loop did not reach its explicit pop with an owned frame");
  const auto pending = core.save();
  const auto initial = core.registers();
  const auto progress = core.state().progress;
  const auto loop_pop = core.run(1);
  if (near_fetch) {
    check(loop_pop.has_fault && loop_pop.fault.address == base + slot &&
              loop_pop.fault.instruction == explicit_loop_pop &&
              loop_pop.progress == sharc::Progress{} && core.registers() == initial &&
              core.state().progress == progress,
          "A POP LOOP at the Fetch1 sample moved the active stacks");
    return;
  }
  check(fixture::completed(loop_pop, 1, 1) && core.registers().pc == base + early + 1 &&
            core.registers().loop_address_depth == 0 && core.registers().loop_counter_depth == 0 &&
            core.registers().pc_stack_pointer == 1 &&
            core.registers().pc_stack == initial.pc_stack &&
            core.registers().loop_address_stack == initial.loop_address_stack &&
            core.registers().loop_counter_stack == initial.loop_counter_stack &&
            core.registers().lcntr == 3 && (core.registers().pe[0].stky & loop_empty) != 0,
        "Early POP LOOP changed the pending PC cell, raw loop cells or preload");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc_stack_pointer == 0 &&
            core.registers().pc_stack == initial.pc_stack &&
            (core.registers().pe[0].stky & pc_empty) != 0,
        "The separate POP PCSTK did not retire the former loop entry");
  const auto final = core.state();
  core.restore(pending);
  check(fixture::completed(core.run_until(progress.base_cycles + 2), 2, 2) && core.state() == final,
        "Grouping the two active loop stack operations changed architectural retirement");
  constexpr auto remainder = end_offset - early;
  check(fixture::completed(core.run(remainder), remainder, remainder) &&
            core.registers().pc == base + end_offset + 2 &&
            core.registers().pe[0].data[0][2] == (std::uint64_t{marker} << 8) &&
            core.registers().loop_address_stack == initial.loop_address_stack &&
            core.registers().loop_counter_stack == initial.loop_counter_stack &&
            core.registers().pc_stack == initial.pc_stack,
        "The popped loop redirected execution or rewrote the stored cells at its former endpoint");
}

enum class ActiveLoopBody : std::uint8_t { classic, full_visa, mixed_visa };

struct ActiveLoopPopCase {
  ActiveLoopBody body;
  bool at_fetch{}, pops_status{}, empty_status{}, flush{};
};

constexpr unsigned active_pop_compact_offset = 1;

fixture::Program
active_pop_program(std::span<const std::uint64_t> words, ActiveLoopBody body, std::uint32_t base) {
  if (body == ActiveLoopBody::classic) { return fixture::Program(words); }
  fixture::Program program(std::array{std::uint64_t{0}});
  sharc::CodeSpan span;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  for (unsigned index = 0; index < words.size(); ++index) {
    if (body == ActiveLoopBody::mixed_visa && index == active_pop_compact_offset) {
      fixture::append(span, compact_nop, fixture::Width::short_word);
    } else {
      fixture::append(span, words[index]);
    }
  }
  add_visa_code(program, base, span.parcels);
  program.code.variants.front().entries.push_back(base);
  return program;
}

void paired_active_loop_stack_pop(sharc::ExecutionMode mode, ActiveLoopPopCase input) {
  const bool visa = input.body != ActiveLoopBody::classic;
  const bool mixed = input.body == ActiveLoopBody::mixed_visa;
  const auto instruction_set = visa ? sharc::InstructionSet::visa : sharc::InstructionSet::isa;
  constexpr std::uint32_t visa_entry = 0x120600;
  const auto base = visa ? visa_entry : fixture::code_address;
  const unsigned width = visa ? 3U : 1U;
  constexpr unsigned end_offset = 16;
  constexpr unsigned compact_savings = 2;
  const auto packet_offset = [=](unsigned slot) {
    return (slot * width) - (mixed && slot > active_pop_compact_offset ? compact_savings : 0U);
  };
  constexpr unsigned early_offset = 2;
  constexpr unsigned fetch_offset = 12;
  constexpr std::uint64_t counted_do_three = 0x0c0003000000;
  constexpr std::uint64_t pop_loop_and_pc = 0x174400000000;
  constexpr std::uint64_t pop_all_frames = 0x175400000000;
  constexpr auto flush_cache = std::uint64_t{1} << 33;
  const auto stack_effects = input.pops_status ? pop_all_frames : pop_loop_and_pc;
  const auto pop = stack_effects | (input.flush ? flush_cache : 0U);
  constexpr std::uint32_t both_empty = (1U << 26) | (1U << 22);
  constexpr std::uint32_t marker = 0x456;
  const auto slot = input.at_fetch ? fetch_offset : early_offset;
  std::array<std::uint64_t, end_offset + 3> words{};
  words[0] = counted_do_three | std::uint64_t{packet_offset(end_offset)};
  words[slot] = pop;
  words[end_offset + 1] = fixture::immediate(2, marker);
  auto program = active_pop_program(words, input.body, base);
  const auto image = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  core.reset(base, instruction_set);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  constexpr std::uint32_t restored_mode = 1U << 12; // MODE1.IRPTEN with no enabled sources.
  constexpr std::uint32_t astat_x = 1U;
  constexpr std::uint32_t astat_y = 8U;
  if (input.pops_status && !input.empty_status) {
    auto initial = core.registers();
    initial.status_depth = 1;
    initial.status_stack[0] = {.mode1 = restored_mode, .astat_x = astat_x, .astat_y = astat_y};
    core.set_registers(initial);
  }
  check(fixture::completed(core.run(slot), slot, slot) &&
            core.registers().loop_address_depth == 1 && core.registers().loop_counter_depth == 1 &&
            core.registers().pc_stack_pointer == 1 && core.registers().pc_stack[0] == base + width,
        "The long counted loop did not own its frame at the paired pop");
  const auto saved = core.save();
  const auto before = core.state();
  const auto result = core.run(1);
  if (input.at_fetch || input.empty_status) {
    check(result.has_fault && result.fault.address == base + packet_offset(slot) &&
              result.fault.instruction == pop && result.progress == sharc::Progress{} &&
              core.registers() == before.registers && core.state().progress == before.progress &&
              !core.instruction_cache().invalidation_pending,
          "An unavailable active frame pop changed a stack, the cache or the clock");
    return;
  }
  const auto &after = core.registers();
  check(fixture::completed(result, 1, 1) && after.pc == base + packet_offset(slot + 1) &&
            after.loop_address_depth == 0 && after.loop_counter_depth == 0 &&
            after.pc_stack_pointer == 0 && (after.pe[0].stky & both_empty) == both_empty &&
            after.loop_address_stack == before.registers.loop_address_stack &&
            after.loop_counter_stack == before.registers.loop_counter_stack &&
            after.pc_stack == before.registers.pc_stack && after.lcntr == 3,
        "The paired pop did not retire both pointers together or changed their saved cells");
  constexpr auto status_empty = 1U << 24;
  if (input.pops_status) {
    check(after.status_depth == 0 && after.status_stack == before.registers.status_stack &&
              after.mode1 == restored_mode && after.pe[0].astat == astat_x &&
              after.pe[1].astat == astat_y && (after.pe[0].stky & status_empty) != 0,
          "The third pop lost the saved MODE1, ASTAT lanes or status cell");
  }
  constexpr auto remainder = end_offset - early_offset + 1;
  const auto extra_clock = static_cast<unsigned>(input.pops_status);
  check(core.instruction_cache().invalidation_pending == input.flush,
        "The active paired pop did not publish its qualified cache effect");
  if (input.flush) {
    const auto after_pop = core.save();
    const auto next_clocks = 1U + extra_clock;
    // The Classic fixture issues below internal SRAM. Both VISA fixtures
    // issue inside internal SRAM and use its one-CCLK cache deadline.
    const auto cache_clocks = visa ? 1U : 2U;
    check(fixture::completed(core.run(1), 1, next_clocks) &&
              core.instruction_cache().invalidation_pending == (next_clocks < cache_clocks),
          "The cache effect changed the deadline of the active frame pop");
    core.restore(after_pop);
  }
  check(fixture::completed(core.run(remainder), remainder, remainder + extra_clock) &&
            core.registers().pc == base + packet_offset(end_offset + 2) &&
            core.registers().pe[0].data[0][2] == (std::uint64_t{marker} << 8),
        "The former loop still redirected the sequencer after the paired pop");
  const auto through_marker = core.state();
  core.restore(saved);
  check(fixture::completed(core.run_until(through_marker.progress.base_cycles),
                           remainder + 1,
                           remainder + 1 + extra_clock) &&
            core.state() == through_marker,
        "Grouped replay changed the paired pop or its continuation");
}

void paired_active_loop_data_mode(sharc::ExecutionMode mode, ActiveLoopBody body) {
  constexpr auto alusat = 1U << 13;
  constexpr auto simd = 1U << 21;
  constexpr auto restored_mode = alusat | simd;
  constexpr std::uint64_t positive_limit = 0x7fffffff00;
  constexpr std::uint64_t negative_limit = 0x8000000000;
  constexpr std::uint64_t one = 0x100;
  constexpr std::uint64_t minus_one = 0xffffffff00;
  const auto visa = body == ActiveLoopBody::mixed_visa;
  const auto set = visa ? sharc::InstructionSet::visa : sharc::InstructionSet::isa;
  constexpr std::uint32_t visa_base = 0x120600;
  const auto base = visa ? visa_base : fixture::code_address;
  constexpr unsigned end = 16;
  const auto loop_span = visa ? (end * 3) - 2 : end;
  constexpr std::uint64_t counted_do_three = 0x0c0003000000;
  constexpr std::uint64_t pop_all_frames = 0x175400000000;
  std::array<std::uint64_t, end + 2> words{};
  words[0] = counted_do_three | std::uint64_t{loop_span};
  words[2] = pop_all_frames;
  words[4] = fixture::add(2, 0, 1);
  auto program = active_pop_program(words, body, base);
  const auto image = sharc::Core::compile(program.code,
                                          {.mode = mode,
                                           .callbacks = {},
                                           .mode1_context = 0,
                                           .mode1_contexts = std::vector{restored_mode}});
  sharc::Core core(program.memory(), mode);
  core.reset(base, set);
  auto registers = core.registers();
  registers.status_depth = 1;
  registers.status_stack[0].mode1 = restored_mode;
  registers.pe[0].data[0][0] = positive_limit;
  registers.pe[0].data[0][1] = one;
  registers.pe[1].data[0][0] = negative_limit;
  registers.pe[1].data[0][1] = minus_one;
  fixture::install(core, image, registers);
  check(fixture::completed(core.run(2), 2, 2) && core.registers().loop_address_depth == 1 &&
            core.registers().mode1 == 0,
        "The counted body did not reach POP STS with its original data mode");
  const auto before = core.save();
  check(fixture::completed(core.run(1), 1, 1) && core.registers().mode1 == restored_mode &&
            core.registers().pc_stack_pointer == 0 && core.registers().status_depth == 0 &&
            core.registers().loop_address_depth == 0,
        "The simultaneous PC and loop pop did not restore SIMD and ALUSAT");
  check(fixture::completed(core.run(2), 2, 3) &&
            core.registers().pe[0].data[0][2] == positive_limit &&
            core.registers().pe[1].data[0][2] == negative_limit,
        "The addition after the Decode hold did not saturate both restored SIMD lanes");
  const auto after = core.state();
  core.restore(before);
  check(fixture::completed(core.run_until(after.progress.base_cycles), 3, 4) &&
            core.state() == after,
        "The grouped data-mode restore changed the paired pop or its successor timing");
}

enum class LoopPopEncoding : std::uint8_t { separate, combined };

void nested_active_loop_stack_pop(sharc::ExecutionMode mode, LoopPopEncoding encoding) {
  constexpr auto base = fixture::code_address;
  constexpr unsigned outer_end = 28;
  constexpr unsigned inner_end = 14;
  constexpr unsigned inner_setup = 1;
  constexpr unsigned pop_inner = 3;
  constexpr unsigned pop_outer = 5;
  constexpr unsigned pop_count = 4;
  constexpr unsigned data_shift = 8;
  constexpr std::uint64_t counted_do_two = 0x0c0002000000;
  constexpr std::uint64_t counted_do_three = 0x0c0003000000;
  constexpr std::uint64_t pop_pc = 0x170400000000;
  constexpr std::uint32_t long_counted = 0xef000000;
  constexpr std::uint32_t loop_empty = 1U << 26;
  constexpr std::uint32_t pc_empty = 1U << 22;
  constexpr unsigned marker = 0x123U;
  std::array<std::uint64_t, outer_end + 3> words{};
  words[0] = counted_do_two | outer_end;
  words[inner_setup] = counted_do_three | (inner_end - inner_setup);
  const bool combined = encoding == LoopPopEncoding::combined;
  const auto loop_effect = combined ? explicit_loop_pop | pop_pc : explicit_loop_pop;
  const auto following = combined ? 0U : pop_pc;
  words[pop_inner] = loop_effect;
  words[pop_inner + 1] = following;
  words[pop_outer] = loop_effect;
  words[pop_outer + 1] = following;
  words[outer_end + 1] = fixture::immediate(0, marker);
  fixture::Program program(words);
  const auto image = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  core.reset(base);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  check(fixture::completed(core.run(pop_inner), pop_inner, pop_inner),
        "The two long counted DO instructions did not reach the first POP LOOP");
  const auto pending = core.save();
  const auto initial = core.registers();
  check(initial.loop_address_depth == 2 && initial.loop_counter_depth == 2 &&
            initial.pc_stack_pointer == 2 && initial.pc_stack[0] == base + 1 &&
            initial.pc_stack[1] == base + inner_setup + 1 &&
            initial.loop_address_stack[0] == (long_counted | (base + outer_end)) &&
            initial.loop_address_stack[1] == (long_counted | (base + inner_end)) &&
            initial.loop_counter_stack[0] == 2 && initial.loop_counter_stack[1] == 3,
        "The nested DO instructions did not publish the expected two frames");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().loop_address_depth == 1 &&
            core.registers().loop_counter_depth == 1 &&
            core.registers().pc_stack_pointer == (combined ? 1U : 2U) &&
            (core.registers().pe[0].stky & loop_empty) == 0,
        "The inner stack pop changed the parent frame or retired the wrong PC cells");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc_stack_pointer == 1 &&
            core.registers().pc == base + pop_outer,
        "The inner POP PCSTK did not leave the parent's PC cell on top");
  check(fixture::completed(core.run(2), 2, 2) && core.registers().loop_address_depth == 0 &&
            core.registers().loop_counter_depth == 0 && core.registers().pc_stack_pointer == 0 &&
            core.registers().loop_address_stack == initial.loop_address_stack &&
            core.registers().loop_counter_stack == initial.loop_counter_stack &&
            core.registers().pc_stack == initial.pc_stack &&
            (core.registers().pe[0].stky & (loop_empty | pc_empty)) == (loop_empty | pc_empty),
        "Popping the remaining frame changed retained cells or failed to set the empty flags");
  const auto popped = core.state();
  core.restore(pending);
  check(fixture::completed(core.run_until(pop_inner + pop_count), pop_count, pop_count) &&
            core.state() == popped,
        "Grouped nested stack retirement changed the architectural state");
  constexpr auto remainder = outer_end - pop_outer;
  check(fixture::completed(core.run(remainder), remainder, remainder) &&
            core.registers().pc == base + outer_end + 2 &&
            core.registers().pe[0].data[0][0] == (std::uint64_t{marker} << data_shift),
        "A popped nested frame redirected at an old loop endpoint");

  core.reset(base);
  auto with_older_pc = core.registers();
  with_older_pc.pc_stack_pointer = 1;
  with_older_pc.pc_stack[0] = base + outer_end + 1;
  core.set_registers(with_older_pc);
  check(fixture::completed(core.run(pop_inner), pop_inner, pop_inner),
        "A pre-existing PC entry changed the two DO instructions");
  const auto before = core.state();
  const auto refused = core.run(1);
  check(refused.has_fault && refused.fault.address == base + pop_inner &&
            refused.fault.instruction == loop_effect && refused.progress == sharc::Progress{} &&
            core.registers() == before.registers,
        "The unqualified third PC entry let the nested loop pop change state");
}

void loop_stack_forms() {
  explicit_loop_stack_forms();
  combined_loop_stack_forms();
  for (const auto mode : fixture::numeric_modes) {
    active_loop_stack_pop(mode, false);
    active_loop_stack_pop(mode, true);
    for (const auto body :
         {ActiveLoopBody::classic, ActiveLoopBody::full_visa, ActiveLoopBody::mixed_visa}) {
      paired_active_loop_stack_pop(mode, {.body = body});
      paired_active_loop_stack_pop(mode, {.body = body, .at_fetch = true});
      paired_active_loop_stack_pop(mode, {.body = body, .pops_status = true});
      paired_active_loop_stack_pop(mode, {.body = body, .at_fetch = true, .pops_status = true});
      paired_active_loop_stack_pop(mode, {.body = body, .pops_status = true, .empty_status = true});
      paired_active_loop_stack_pop(mode, {.body = body, .flush = true});
      paired_active_loop_stack_pop(mode, {.body = body, .at_fetch = true, .flush = true});
      paired_active_loop_stack_pop(mode, {.body = body, .pops_status = true, .flush = true});
      paired_active_loop_stack_pop(
          mode, {.body = body, .pops_status = true, .empty_status = true, .flush = true});
    }
    paired_active_loop_data_mode(mode, ActiveLoopBody::classic);
    paired_active_loop_data_mode(mode, ActiveLoopBody::mixed_visa);
    nested_active_loop_stack_pop(mode, LoopPopEncoding::separate);
    nested_active_loop_stack_pop(mode, LoopPopEncoding::combined);
  }
}

void mode1_writes() {
  mode_data_write();
  mode_lane_and_load_writes();
  mode_alu_saturation_write();
  mode_truncation_fix_successors();
  mode_alu_saturation_counted_loop();
  mode_alu_saturation_absolute_successor();
  mode_simd_absolute_dag_loop();
  mode_simd_successor_guard();
  mode_register_moves();
  mode_memory_loads();
  mode_load_from_data_register();
  predicated_mode_register_moves(false);
  predicated_mode_register_moves(true);
}

int run_control_suite() {
  return fixture::run_test([] {
    owner_boundary_forms();
    branch_boundaries();
    missing_target();
    pending_handoff();
    indirect_and_delayed_handoffs();
    observed_alu_status();
    call_snapshot();
    refused_stack_prefix();
    call_stack_status();
    loop_stack_forms();
    unsupported_stack_operands();
    stack_interlock();
    stalled_stack_refusal();
    unretired_branch_stalls();
    reset_during_delay_slots();
    idle_boundaries();
    idle_in_taken_delay_slots();
    flag_driver_latency();
    flag_toggle_feedback();
    flag_predicated_compute();
    flag_predicated_register_moves();
    delayed_call_in_four_word_do();
    deferred_arithmetic_do_setup();
    deferred_delay_wake();
    additional_sequencer_cases();
    for (const auto &arith : fixture::return_computations) {
      for (const bool slots : {false, true}) {
        visa_parallel_rts(slots, arith);
        for (const bool otherwise : {false, true}) { parallel_rts(otherwise, slots, arith); }
      }
    }
    visa_control_flow();
    loop_reentry_returns();
    visa_delayed_indirect_call(false);
    visa_delayed_indirect_call(true);
    visa_relative_jump();
    visa_delayed_branches();
    visa_counted_loop_forms();
    visa_arithmetic_loops();
    visa_mixed_width_loop_fetch();
    for (const bool delayed : {false, true}) { visa_mixed_width_loop_calls(delayed); }
    visa_compact_register_moves();
    visa_register_compute();
    visa_register_modify();
    flag_register_moves();
    interrupt_register_moves();
    flag_immediate_moves();
    flag_absolute_memory_loads();
    flag_indexed_memory_loads();
    conditional_flag_memory_loads();
    direct_flag_transfers(false);
    direct_flag_transfers(true);
    classic_delayed_flag_transfer(false);
    classic_delayed_flag_transfer(true);
    classic_indirect_flag_jump();
    flag_return();
    flag_terminated_loop();
    parallel_flags::transfer_with_compute(parallel_flags::Source::indexed);
    parallel_flags::transfer_with_compute(parallel_flags::Source::forced_long);
    parallel_flags::transfer_with_compute(parallel_flags::Source::reg);
    visa_compact_compute();
    visa_immediate_shift();
    visa_immediate_shift_memory();
    flag_shift_and_modify(sharc::InstructionSet::isa);
    flag_shift_and_modify(sharc::InstructionSet::visa);
    visa_immediate_offset_memory();
    visa_immediate_offset_memory(RegisterMemoryPredicate::flag_clear);
    emulator_idle_boundaries();
    visa_idle_boundaries();
    cjump_boundaries(false);
    cjump_boundaries(true);
    rframe_boundaries(FrameEncoding::classic);
    rframe_boundaries(FrameEncoding::visa_full);
    rframe_boundaries(FrameEncoding::visa_short);
    visa_immediate_stores();
    visa_register_offset_memory();
    visa_register_offset_memory(RegisterMemoryPredicate::flag_set);
    visa_parallel_memory_packets();
    visa_indexed_memory();
    immediate_offset_same_dag_loads();
    visa_compact_register_memory();
    visa_compact_register_memory(RegisterMemoryPredicate::flag_clear);
    visa_short_dm_transfer();
    mode1_writes();
    floating_control_moves();
    disabled_core_timer_registers();
    visa_interrupt_return();
    for (const auto &arith : fixture::return_computations) { visa_parallel_rti(arith); }
    for (const auto bus : {sharc::MemorySpace::data, sharc::MemorySpace::program}) {
      for (const auto form :
           {IndexedModeForm::isa, IndexedModeForm::visa_full, IndexedModeForm::visa_compact}) {
        for (const auto address : {IndexedModeAddress::register_offset,
                                   IndexedModeAddress::postmodify,
                                   IndexedModeAddress::immediate_offset}) {
          indexed_mode_load(address, bus, form);
        }
      }
      for (const bool add : {false, true}) {
        predicated_mode::indexed_load({.add = add}, bus);
        predicated_mode::indexed_load({.visa = true, .add = add}, bus);
      }
      predicated_mode::indexed_load({.add = true, .long_word = true}, bus);
      predicated_mode::indexed_load({.visa = true, .add = true, .long_word = true}, bus);
    }
    mode_load_before_interrupt_return();
    visa_code_alias();
  });
}

} // namespace

int main(int argc, char **argv) {
  if (argc == 1) {
    const auto loop_conditions = fixture::run_test([] {
      fixed_flag_polls();
      visa_carry_loops();
      visa_overflow_loops();
      visa_shifter_loops(zero_sample);
      visa_shifter_loops(overflow_sample);
    });
    return loop_conditions == 0 ? run_control_suite() : loop_conditions;
  }
  return fixture::run_test([&] {
    check(argc == 2, "Expected one loop fixture option or no arguments");
    const std::string_view option(argv[1]);
    if (option == "--explicit-loop-stack") {
      loop_stack_forms();
    } else if (option == "--fixed-flag-polls") {
      fixed_flag_polls();
    } else if (option == "--mode-truncation-fix") {
      mode_truncation_fix_successors();
    } else if (option == "--counted-index-updates") {
      counted_turn_index_updates();
    } else if (option == "--counted-terminal-prefix") {
      for (const auto length : {2U, 3U, 8U}) { counted_terminal_fetch_prefix(length); }
    } else if (option == "--outer-counted-ring") {
      outer_counted_ring(false);
      outer_counted_ring(true);
    } else if (option == "--short-outer-mac") {
      short_outer_mac();
    } else if (option == "--outer-fractional-range") {
      outer_fractional_range();
    } else if (option == "--mac-reduction") {
      counted_fractional_reduction(ReductionCase::narrow);
      counted_fractional_reduction(ReductionCase::initial_overflow);
      counted_fractional_reduction(ReductionCase::buffered_overflow);
    } else if (option == "--program-cache-grant") {
      cache_observes_grouped_parallel_reads();
      cache_observes_grouped_parallel_reads(true);
      cache_rejects_program_follower();
      cache_mode_transfers();
      cache_freeze_transfers();
      cache_freeze_ureg_transfers();
      mode2_alignment_controls();
      linear_dag_parallel_loop_grants();
    } else if (option == "--visa-carry-loops") {
      visa_carry_loops();
    } else if (option == "--visa-overflow-loops") {
      visa_overflow_loops();
    } else if (option == "--visa-shifter-overflow-loops") {
      visa_shifter_loops(overflow_sample);
    } else {
      check(option == "--visa-shifter-loops", "Unknown loop fixture option");
      visa_shifter_loops(zero_sample);
    }
  });
}
