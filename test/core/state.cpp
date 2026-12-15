// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <sharc/core.hpp>
#include <stdexcept>

namespace {
constexpr std::uint64_t data_seed = 0x8123456701;
constexpr unsigned accumulator_low = 0xdeadbeef;
constexpr unsigned accumulator_high = 0x8123;
constexpr unsigned fifo_occupancy = 63;
constexpr unsigned execute_pc = 0x123456;
constexpr unsigned fetch_pc = 0x12345a;
constexpr unsigned decode_pc = 0x123458;
constexpr unsigned pc_stack_mask = 0x3ffffff;
constexpr unsigned full_pc_stack = 30;
constexpr unsigned instruction_limit = 100;
constexpr std::uint64_t exchange_bits = 0xfedcba9876543210;
constexpr unsigned mode1_bits = 0x01a00400;
constexpr unsigned mask_bits = 0x1234;
constexpr unsigned flag_bits = 0x5678;
constexpr unsigned timer_period = 0xffffffff;
constexpr unsigned timer_count = 123;
constexpr std::uint64_t clock_bits = 0x123456789abcdef0;

void reset_registers_and_fault(sharc::Core &core) {
  constexpr std::uint32_t out_of_range = 0x1000000;
  constexpr auto invalid_instruction_set = std::bit_cast<sharc::InstructionSet>(std::uint8_t{0xff});
  const auto faulted = core.state();
  fixture::throws<std::invalid_argument>([&] { core.reset(out_of_range); },
                                         "reset accepted an address beyond 24 bits");
  fixture::throws<std::invalid_argument>([&] { core.reset(execute_pc, invalid_instruction_set); },
                                         "reset accepted an unknown instruction set");
  fixture::check(core.state() == faulted, "invalid reset changed state");

  auto expected = faulted;
  auto &registers = expected.registers;
  registers.pc = registers.faddr = registers.daddr = execute_pc;
  registers.pc_stack_pointer = registers.loop_address_depth = registers.loop_counter_depth = 0;
  registers.status_depth = 0;
  constexpr std::uint32_t reset_stky = 0x05400000;
  for (auto &pe : registers.pe) {
    pe.astat = 0;
    pe.stky = reset_stky;
  }
  constexpr std::uint32_t reset_mode2 = 0x42000000;
  constexpr std::uint32_t reset_mmask = 0x00200000;
  constexpr std::uint32_t retained_pin_levels = 0x5450;
  registers.mode1 = 0;
  registers.mode2 = reset_mode2;
  registers.mmask = reset_mmask;
  registers.flags = retained_pin_levels;
  registers.irptl = registers.imaskp = registers.lirptl = 0;
  registers.imask = 3;
  registers.ustat = {};
  expected.execution = sharc::ExecutionState::stopped;
  expected.instruction_set = sharc::InstructionSet::visa;
  expected.has_fault = false;
  expected.fault = {};
  core.reset(execute_pc, sharc::InstructionSet::visa);
  fixture::check(core.state() == expected, "reset did not restore the documented control state");

  registers.pc = registers.faddr = registers.daddr = 0;
  expected.instruction_set = sharc::InstructionSet::isa;
  core.reset();
  fixture::check(core.state() == expected,
                 "default ISA reset lost the selected entry or raw state");
}

using fixture::check;
constexpr unsigned left = 1, right = 2;
constexpr auto full_add = fixture::add(0, left, right);
constexpr std::uint64_t expected = 7U << 8;

struct GrantRange {
  std::uint32_t start, stop;
  sharc::InstructionSet set;
};

void compare_foreground_with_steps(fixture::Program &program, GrantRange range) {
  const auto native = sharc::Core::compile(program.code);
  sharc::Core batched(program.memory());
  sharc::Core reference(program.memory());
  check(batched.foreground_prefix() == 0, "Unbound core admitted a register prefix");
  for (auto *core : {&batched, &reference}) {
    core->reset(range.start, range.set);
    auto registers = core->registers();
    registers.pe[0].data[0][left] = 3U << 8;
    registers.pe[0].data[0][right] = 4U << 8;
    fixture::install(*core, native, registers);
  }
  check(batched.foreground_prefix() == 2, "Prefix did not admit both arithmetic instructions");
  check(fixture::completed(batched.run_until(2), 2, 2), "Register grant did not retire two clocks");
  for (unsigned boundary = 0; boundary < 2; ++boundary) {
    check(reference.foreground_prefix() == 2 - boundary, "Incorrect remainder of register prefix");
    check(fixture::completed(reference.run(1), 1, 1), "Single instruction reference failed");
  }
  check(batched.registers().pc == range.stop && batched.foreground_prefix() == 0,
        "Register prefix crossed its authorized instruction range");
  check(batched.registers().pe[0].data[0][0] == expected &&
            batched.registers() == reference.registers(),
        "Register grant changed the arithmetic or pipeline state");
}

void pending_flag_stops_grant() {
  constexpr std::uint64_t flag_write = 0x707f3a800000;
  constexpr std::uint32_t direction = 2;
  constexpr std::uint32_t high = 1;
  const std::array words{flag_write, full_add, full_add, full_add};
  fixture::Program program(words);
  sharc::Core core(program.memory());
  core.reset(fixture::code_address);
  auto registers = core.registers();
  registers.flags = direction;
  registers.pe[0].data[0][6] = (direction | high) << 8;
  fixture::install(core, sharc::Core::compile(program.code), registers);
  check(core.foreground_prefix() == 0, "A FLAGS write was admitted to the prefix");
  check(fixture::completed(core.run(1), 1, 1) && core.flag_outputs() == direction &&
            core.foreground_prefix() == 0,
        "Prefix ignored an output transition in the pipeline");
  check(fixture::completed(core.run(1), 1, 1) && core.flag_outputs() == (direction | high) &&
            core.foreground_prefix() == 2,
        "Settled FLAGS output did not allow the following register prefix");
}

void foreground_grants() {
  constexpr auto base = fixture::code_address;
  constexpr auto next_write = fixture::immediate(0, 1);
  const std::array classic{full_add, full_add, next_write};
  fixture::Program program(classic);
  compare_foreground_with_steps(
      program, {.start = base, .stop = base + 2, .set = sharc::InstructionSet::isa});
  constexpr std::uint32_t short_base = 0x200;
  constexpr std::array<std::uint16_t, 8> parcels{0x013e, 0, 0x1012, 0x0180, 0x1012, 0x0080, 0, 0};
  fixture::Program visa(std::array<std::uint64_t, 1>{0});
  visa.code.variants.front().entries.push_back(short_base);
  fixture::add_visa_code(visa, short_base, parcels);
  compare_foreground_with_steps(
      visa, {.start = short_base, .stop = short_base + 5, .set = sharc::InstructionSet::visa});
  pending_flag_stops_grant();
}

}

int main() {
  return fixture::run_test([] {
    using fixture::check;
    sharc::Core core;
    sharc::Registers registers;
    std::uint64_t pattern = data_seed;
    for (auto &pe : registers.pe) {
      for (auto &bank : pe.data) {
        for (auto &value : bank) { value = pattern++; }
      }
      for (auto &accumulator : pe.multiplier) {
        accumulator = {.low = accumulator_low,
                       .middle = static_cast<std::uint32_t>(pattern++),
                       .high = accumulator_high};
      }
      pe.bit_fifo = pattern++ << 16;
      pe.bit_fifo_write_pointer = fifo_occupancy;
      pe.astat = static_cast<std::uint32_t>(pattern++);
      pe.stky = static_cast<std::uint32_t>(pattern++);
    }
    for (auto &bank : registers.dag) {
      for (auto &dag : bank) {
        dag.index = static_cast<std::uint32_t>(pattern++);
        dag.modifier = static_cast<std::uint32_t>(pattern++);
        dag.length = static_cast<std::uint32_t>(pattern++);
        dag.base = static_cast<std::uint32_t>(pattern++);
      }
    }
    registers.pc = execute_pc;
    registers.faddr = fetch_pc;
    registers.daddr = decode_pc;
    for (auto &pc : registers.pc_stack) {
      pc = static_cast<std::uint32_t>(pattern++) & pc_stack_mask;
    }
    registers.pc_stack_pointer = full_pc_stack;
    registers.loop_address_stack = {1, 2, 3, 4, 5, 6};
    registers.loop_counter_stack = {7, 8, 9, 10, 11, 12};
    registers.loop_address_depth = 6;
    registers.loop_counter_depth = 5;
    for (auto &frame : registers.status_stack) {
      frame = {.mode1 = static_cast<std::uint32_t>(pattern++),
               .astat_x = static_cast<std::uint32_t>(pattern++),
               .astat_y = static_cast<std::uint32_t>(pattern++)};
    }
    registers.status_depth = 15;
    registers.lcntr = instruction_limit;
    registers.px = exchange_bits;
    registers.mode1 = mode1_bits;
    registers.mode2 = 0x00000020;
    registers.mmask = mask_bits;
    registers.flags = flag_bits;
    registers.irptl = 0x100;
    registers.imask = 0x200;
    registers.imaskp = 0x400;
    registers.lirptl = 0x800;
    registers.ustat = {0x1000, 0x2000, 0x4000, 0x8000};
    registers.tperiod = timer_period;
    registers.tcount = timer_count;
    registers.emuclk = clock_bits;
    core.set_registers(registers);
    check(core.registers() == registers, "register inspection lost architectural bits or banks");
    const auto saved_state = core.state();
    const auto snapshot = core.save();
    constexpr unsigned maximum_fifo_pointer = 0x7f;
    auto fifo_state = registers;
    fifo_state.pe[1].bit_fifo_write_pointer = maximum_fifo_pointer;
    core.set_registers(fifo_state);
    check(core.registers() == fifo_state, "raw seven-bit FIFO pointer was truncated or rejected");
    constexpr unsigned excess_fifo_pointer = 0x80;
    fifo_state.pe[1].bit_fifo_write_pointer = excess_fifo_pointer;
    fixture::throws<std::invalid_argument>([&] { core.set_registers(fifo_state); },
                                           "FIFO pointer accepted an eighth bit");
    core.restore(snapshot);
    core.set_registers({});
    check(core.registers() == sharc::Registers{}, "set_registers retained prior bank state");
    const auto result = core.run(instruction_limit);
    check(result.has_fault && result.fault.reason == sharc::FaultReason::unprepared &&
              result.progress == sharc::Progress{} && core.state().progress == sharc::Progress{},
          "unprepared execution fabricated progress");
    core.restore(snapshot);
    check(core.state() == saved_state, "restore retained the later fault or register writes");
    core.restore(snapshot);
    check(core.state() == saved_state, "snapshot was consumed or mutated by restore");
    sharc::Core second;
    second.restore(snapshot);
    check(second.state() == saved_state, "snapshot depends on its originating Core address");
    sharc::Core fast({}, sharc::ExecutionMode::fast_fp32);
    fixture::throws<std::invalid_argument>([&] { fast.restore(snapshot); },
                                           "cross-mode restore accepted");
    fixture::throws<std::invalid_argument>([&] { core.restore({}); }, "empty snapshot accepted");
    registers.pe[1].data[1][15] = 0x10000000000;
    fixture::throws<std::invalid_argument>([&] { core.set_registers(registers); },
                                           "oversized raw register accepted");
    check(core.state() == saved_state, "failed register replacement partially changed state");
    const auto declined = core.run_until(1000);
    check(declined.has_fault && declined.progress == sharc::Progress{},
          "unprepared deadline retired code");
    const auto faulted = core.state();
    core.set_memory({});
    check(core.state() == faulted, "storage rebinding changed guest state");
    fixture::throws<sharc::PreparationError>([&] { (void)core.install({}, 7); },
                                             "empty install accepted");
    fixture::throws<sharc::PreparationError>([] { (void)sharc::SemanticImage{}.artifact(); },
                                             "empty semantic image serialized");
    fixture::throws<sharc::PreparationError>([] { (void)sharc::NativeImage{}.report(); },
                                             "empty native image reports success");
    check(core.state() == faulted, "failed installation changed guest state");
    reset_registers_and_fault(core);
    foreground_grants();
  });
}
