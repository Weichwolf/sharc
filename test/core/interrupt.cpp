// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <sharc/core.hpp>
#include <sharc/memory.hpp>
#include <span>
#include <stdexcept>

namespace {
using fixture::check;
constexpr auto base = fixture::code_address;
constexpr std::uint32_t irq2_mask = 1U << 8;
constexpr std::uint32_t p6_latch = 1U, p6_enable = 1U << 10, p6_active = 1U << 20;
constexpr std::uint32_t interrupt_enable = 1U << 12, nesting_enable = 1U << 11;
constexpr std::uint32_t simd = 1U << 21;
constexpr std::uint32_t irq_tag = 1U << 25, status_empty = 1U << 24, pc_empty = 1U << 22;
constexpr std::uint64_t rti = 0x0b3e00000000, rti_db = 0x0b3e04000000;
constexpr std::uint64_t idle = 0x008000000000, jump_db = 0x063e04000000;
constexpr sharc::InterruptRequest irq2{.source = 8, .vector = base + 0x10};
constexpr sharc::InterruptRequest p6{.source = 17, .vector = base + 0x20};
constexpr std::uint64_t after_outer_entry = 8;
constexpr std::uint64_t after_inner_entry = 13;
constexpr std::uint64_t after_inner_return = 18;
constexpr std::uint64_t after_outer_return = 22;
constexpr std::uint64_t asleep = 24;

void irq_mode_bit_write(sharc::ExecutionMode mode) {
  constexpr std::uint64_t set = 0x140200000000;
  constexpr std::uint64_t clear = 0x142200000000;
  constexpr std::uint64_t toggle = 0x144200000000;
  const std::array main{std::uint64_t{0},
                        set | interrupt_enable,
                        clear | interrupt_enable,
                        std::uint64_t{0},
                        toggle | nesting_enable,
                        std::uint64_t{0},
                        idle};
  const std::array handler{rti};
  fixture::Program program(main);
  program.add_span(irq2.vector, handler);
  program.code.variants.front().interrupt_vectors = {irq2};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(base);
  auto registers = core.registers();
  registers.imask |= irq2_mask;
  core.set_registers(registers);
  check(fixture::completed(core.run(2), 2, 2) && core.registers().mode1 == interrupt_enable &&
            !core.interrupt_ready(irq2),
        "MODE1 enable affected IRQ admission before its Decode hold");
  check(!core.interrupt_masked(irq2), "A pending MODE1 change was treated as a settled mask");
  const auto pending_enable = core.save();
  check(fixture::completed(core.run_until(3), 1, 2) && core.registers().mode1 == 0 &&
            core.interrupt_ready(irq2),
        "consecutive MODE1 writes lost the hold or delayed interrupt admission");
  const auto pending_clear = core.save();
  check(fixture::completed(core.run(1), 1, 2) && !core.interrupt_ready(irq2),
        "MODE1 clear failed to take effect after its Decode hold");
  check(core.interrupt_masked(irq2), "The settled global interrupt mask was missed");
  const auto settled = core.state();
  check(fixture::completed(core.run(2), 2, 3) && core.registers().mode1 == nesting_enable &&
            !core.interrupt_ready(irq2),
        "MODE1 nesting toggle changed IRPTEN or omitted its Decode hold");
  core.restore(pending_enable);
  check(!core.interrupt_ready(irq2) && fixture::completed(core.run(2), 2, 4) &&
            !core.interrupt_ready(irq2) && core.state() == settled,
        "snapshot lost the pending MODE1 enable or follower hold");
  core.restore(pending_clear);
  core.interrupt(irq2);
  check(fixture::completed(core.run(1), 1, 4) && !core.interrupt_ready(irq2),
        "MODE1 hold survived interrupt entry or dropped the visible IRQ mode");

  core.reset(base);
  registers = core.registers();
  registers.mode1 = interrupt_enable;
  registers.imask |= irq2_mask;
  core.set_registers(registers);
  check(fixture::completed(core.run(3), 3, 4) && core.interrupt_ready(irq2),
        "unchanged MODE1 write skipped its Decode hold");
}

void check_mode_mask_entry(sharc::Core &core, std::uint32_t mask) {
  core.latch_interrupt(irq2.source);
  const auto before = core.registers();
  core.interrupt(irq2);
  const auto handler = core.registers();
  check(handler.mode1 == (before.mode1 & ~mask) && handler.mmask == before.mmask &&
            handler.status_depth == 1 && handler.status_stack.front().mode1 == before.mode1,
        "interrupt entry did not apply the effective MMASK to the saved MODE1");
  const auto result = core.run(1);
  check(!result.has_fault && result.progress.instructions == 1 &&
            core.registers().pc == before.pc && core.registers().mode1 == before.mode1,
        "interrupt return did not restore the interrupted MODE1");
}

void check_mode_mask_write(sharc::Core &core, std::uint32_t visible, std::uint32_t previous) {
  check(fixture::completed(core.run(1), 1, 1) && core.registers().mmask == visible,
        "MMASK write did not publish immediate readback");
  const auto pending = core.save();
  check_mode_mask_entry(core, previous);
  core.restore(pending);
  check(fixture::completed(core.run(1), 1, 1), "MMASK follower did not retire");
  check_mode_mask_entry(core, visible);
}

void irq_mode_mask_write(sharc::ExecutionMode mode) {
  constexpr unsigned mmask = 0x73;
  constexpr unsigned word_shift = 8;
  constexpr auto saturation = 1U << 13;
  constexpr auto masked_modes = simd | saturation;
  constexpr std::uint64_t clear = 0x142300000000;     // BIT CLR MMASK.
  constexpr std::uint64_t move_mask = 0x700139800000; // IF EQ MMASK = R2.
  constexpr std::uint64_t nop = 0;
  const std::array main{
      fixture::immediate(mmask, saturation), nop, clear | saturation, nop, move_mask, nop, idle};
  fixture::Program program(main);
  program.add_span(irq2.vector, std::array{rti});
  program.code.variants.front().interrupt_vectors = {irq2};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  core.reset(base);
  auto registers = core.registers();
  registers.mode1 = interrupt_enable | masked_modes;
  registers.imask |= irq2_mask;
  registers.pe[0].astat = 1;
  registers.pe[0].data[0][2] = masked_modes << word_shift;
  core.set_registers(registers);
  check_mode_mask_write(core, saturation, simd);
  check_mode_mask_write(core, 0, saturation);
  check_mode_mask_write(core, masked_modes, 0);
}

struct ParallelControlMove {
  std::uint64_t opcode;
  std::uint32_t sharc::Registers::*target;
  std::uint32_t source;
};

void check_parallel_control_move(sharc::Core &core,
                                 std::uint32_t entry,
                                 sharc::InstructionSet set,
                                 const ParallelControlMove &packet,
                                 bool select_x) {
  constexpr unsigned raw_shift = 8;
  constexpr std::uint32_t az = 1;
  constexpr std::uint32_t x_sum = 5;
  constexpr std::uint32_t y_sum = 7;
  constexpr std::uint32_t y_source = 9;
  core.reset(entry, set);
  auto initial = core.registers();
  initial.mode1 = interrupt_enable | simd;
  initial.pe[0].astat = select_x ? az : 0;
  initial.pe[1].astat = select_x ? 0 : az;
  initial.pe[0].data[0][1] = 1U << raw_shift;
  initial.pe[0].data[0][2] = 4U << raw_shift;
  initial.pe[0].data[0][6] = packet.source << raw_shift;
  initial.pe[1].data[0][1] = 3U << raw_shift;
  initial.pe[1].data[0][2] = 4U << raw_shift;
  initial.pe[1].data[0][6] = y_source << raw_shift;
  initial.mmask = 0;
  if (packet.target == &sharc::Registers::imask) {
    initial.irptl |= irq2_mask;
  } else {
    initial.imask |= irq2_mask;
  }
  core.set_registers(initial);
  const auto saved = core.save();
  const auto expected = (initial.*packet.target) | (select_x ? packet.source : 0U);
  check(fixture::completed(core.run(1), 1, 1), "parallel interrupt-control write did not retire");
  const auto result = core.registers();
  check(result.*packet.target == expected &&
            result.pe[0].data[0][6] == (select_x ? x_sum : packet.source) << raw_shift &&
            result.pe[1].data[0][6] == (select_x ? y_source : y_sum) << raw_shift &&
            result.pe[0].astat == 0 && result.pe[1].astat == 0,
        "parallel interrupt-control write used new operands or the wrong lane predicate");
  const bool mode_mask = packet.target == &sharc::Registers::mmask;
  const auto interrupt_effect = [&] {
    return packet.target == &sharc::Registers::irptl ? core.interrupt_latched(irq2.source)
                                                     : core.interrupt_ready(irq2);
  };
  if (mode_mask) {
    const auto pending = core.save();
    check_mode_mask_entry(core, initial.mmask);
    core.restore(pending);
  } else {
    check(!interrupt_effect(), "interrupt-control write took effect before the effect clock");
  }
  check(fixture::completed(core.run(1), 1, 1), "interrupt-control effect clock did not retire");
  if (!mode_mask) {
    check(interrupt_effect() == select_x, "interrupt-control effect lost the lane selection");
  }
  const auto final = core.state();
  core.restore(saved);
  check(fixture::completed(core.run(2), 2, 2) && core.state() == final,
        "parallel interrupt-control move changed under grouped snapshot replay");
  if (mode_mask) { check_mode_mask_entry(core, expected); }
}

void irq_parallel_control_move(sharc::ExecutionMode mode) {
  // IF EQ R6 = R1 + R2, <control> = R6.
  constexpr std::array packets{
      ParallelControlMove{
          .opcode = 0x70413d801612, .target = &sharc::Registers::imask, .source = irq2_mask},
      ParallelControlMove{
          .opcode = 0x70413d001612, .target = &sharc::Registers::irptl, .source = irq2_mask},
      ParallelControlMove{
          .opcode = 0x704139801612, .target = &sharc::Registers::mmask, .source = simd}};
  constexpr std::uint32_t visa_entry = 0x120a00;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  for (const auto &packet : packets) {
    fixture::Program program(std::array{packet.opcode, nop, nop});
    program.add_span(irq2.vector, std::array{rti});
    auto &variant = program.code.variants.front();
    variant.entries.push_back(visa_entry);
    variant.interrupt_vectors = {irq2};
    sharc::CodeSpan body;
    fixture::append(body, packet.opcode);
    fixture::append(body, compact_nop, fixture::Width::short_word);
    fixture::append(body, compact_nop, fixture::Width::short_word);
    fixture::add_visa_code(program, visa_entry, body.parcels);
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    for (const bool select_x : {false, true}) {
      check_parallel_control_move(core, base, sharc::InstructionSet::isa, packet, select_x);
      check_parallel_control_move(core, visa_entry, sharc::InstructionSet::visa, packet, select_x);
    }
  }
}

constexpr auto internal_mask_address = 0x92000U;
constexpr auto external_mask_address = 0x200000U;
constexpr auto saturate = 1U << 13;
constexpr std::uint32_t visa_mode_mask_entry = 0x1202a0;

void check_overlapping_mode_mask_loads(sharc::Core &core) {
  check_mode_mask_write(core, saturate, simd);
  check(fixture::completed(core.run(2), 2, 2) && core.registers().mmask == 0,
        "back-to-back external MMASK reads did not retire with immediate readback");
  const auto pending = core.save();
  check_mode_mask_entry(core, saturate);
  core.restore(pending);
  check(fixture::completed(core.run(1), 1, 1), "first external mask follower did not retire");
  check_mode_mask_entry(core, simd);
  core.restore(pending);
  check(fixture::completed(core.run(2), 2, 2), "external mask followers did not retire together");
  check_mode_mask_entry(core, 0);
  core.restore(pending);
  check(fixture::completed(core.run(4), 4, 4) && core.registers().mmask == saturate,
        "external and internal MMASK reads failed under grouped grants");
  const auto simultaneous = core.save();
  check_mode_mask_entry(core, 0);
  core.restore(simultaneous);
  check(fixture::completed(core.run(1), 1, 1), "internal mask follower did not retire");
  check_mode_mask_entry(core, saturate);
}

void check_visa_mode_mask_loads(sharc::Core &core, sharc::Registers registers) {
  core.reset(visa_mode_mask_entry, sharc::InstructionSet::visa);
  registers.pc = visa_mode_mask_entry;
  core.set_registers(registers);
  check_mode_mask_write(core, saturate, simd);
  check(fixture::completed(core.run(1), 1, 1) && core.registers().mmask == 0,
        "compact VISA indexed load did not update MMASK at retirement");
  check(fixture::completed(core.run(1), 1, 1), "first VISA load follower did not retire");
  const auto pending = core.save();
  check_mode_mask_entry(core, saturate);
  core.restore(pending);
  check(fixture::completed(core.run(1), 1, 1), "second VISA load follower did not retire");
  check_mode_mask_entry(core, 0);
}

void irq_mode_mask_load(sharc::ExecutionMode mode) {
  constexpr std::uint64_t load = 0x107300000000;        // MMASK = DM(address).
  constexpr std::uint64_t indexed = 0xa27300000001;     // MMASK = DM(1,I1).
  constexpr std::uint64_t conditional = 0x52c039800000; // IF EQ MMASK = DM(I1,M3).
  constexpr std::uint64_t nop = 0;
  constexpr std::uint32_t conditional_entry = base + 0x20;
  constexpr std::uint32_t ram_id = 47;
  constexpr auto unavailable = external_mask_address + 2;
  constexpr std::array<std::uint16_t, 9> visa_words{
      0x1073,
      0x0009,
      0x2000, // MMASK = DM(0x92000).
      0x0001, // NOP.
      0x9208,
      0x3981, // MMASK = DM(1,I1).
      0x0001,
      0x0001,
      0x0081 // NOP; NOP; IDLE.
  };
  fixture::Program program(std::array{load | internal_mask_address,
                                      nop,
                                      load | external_mask_address,
                                      indexed,
                                      nop,
                                      nop,
                                      load | external_mask_address,
                                      load | internal_mask_address,
                                      nop,
                                      idle});
  program.add_span(irq2.vector, std::array{rti});
  program.add_span(conditional_entry, std::array{conditional, nop, idle});
  fixture::add_visa_code(program, visa_mode_mask_entry, visa_words);
  auto &variant = program.code.variants.front();
  variant.entries.insert(variant.entries.end(), {conditional_entry, visa_mode_mask_entry});
  variant.interrupt_vectors = {irq2};
  variant.layout.regions.push_back(fixture::normal_region(internal_mask_address, 1, ram_id));
  auto external = fixture::normal_region(external_mask_address, 2, ram_id);
  external.byte_offset = sizeof(std::uint32_t);
  variant.layout.regions.push_back(external);
  std::array<std::uint32_t, 3> words{saturate, simd, 0};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(ram_id, std::as_writable_bytes(std::span(words))), mode);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  core.reset(base);
  auto registers = core.registers();
  registers.mode1 = interrupt_enable | simd | saturate;
  registers.imask |= irq2_mask;
  registers.dag[0][1].index = external_mask_address;
  core.set_registers(registers);
  check_overlapping_mode_mask_loads(core);
  check_visa_mode_mask_loads(core, registers);

  core.reset(conditional_entry);
  registers.pc = conditional_entry;
  registers.pe[1].astat = 1;
  registers.dag[0][1].index = unavailable;
  registers.dag[0][3].modifier = 1;
  core.set_registers(registers);
  check(fixture::completed(core.run(1), 1, 1) && core.registers().mmask == simd &&
            core.registers().dag[0][1].index == unavailable,
        "PEy-only MMASK load accessed memory or modified the shared register or DAG");

  core.reset(conditional_entry);
  registers.pe[0].astat = 1;
  core.set_registers(registers);
  const auto fault = core.run(1);
  check(fault.has_fault && fault.fault.address == conditional_entry &&
            fault.progress.instructions == 0 && core.registers().mmask == simd &&
            core.registers().dag[0][1].index == unavailable,
        "faulting MMASK read modified architectural state");
  core.reset(conditional_entry);
  registers.dag[0][1].index = internal_mask_address;
  core.set_registers(registers);
  check_mode_mask_write(core, saturate, simd);
  check(core.registers().dag[0][1].index == internal_mask_address + 1,
        "selected MMASK read did not postmodify the DAG once");
}

struct PrimaryControlRegister {
  unsigned number;
  std::uint32_t sharc::Registers::*value;
};

void start_primary_control_load(sharc::Core &core,
                                std::uint32_t pc,
                                sharc::InstructionSet set,
                                const PrimaryControlRegister &control,
                                std::uint32_t index,
                                bool pex) {
  core.reset(pc, set);
  auto registers = core.registers();
  registers.mode1 = interrupt_enable | simd;
  const bool mask = control.value == &sharc::Registers::imask;
  registers.imask |= mask ? 0U : irq2_mask;
  registers.irptl = 1U | (mask ? irq2_mask : 0U);
  registers.pe[0].astat = pex ? 1U : 0U;
  registers.pe[1].astat = pex ? 0U : 1U;
  constexpr unsigned raw_shift = 8;
  registers.pe[0].data[0][1] = 1U << raw_shift;
  registers.pe[0].data[0][2] = 4U << raw_shift;
  registers.pe[0].data[0][7] = 9U << raw_shift;
  registers.pe[1].data[0][1] = 3U << raw_shift;
  registers.pe[1].data[0][2] = 4U << raw_shift;
  registers.pe[1].data[0][7] = 9U << raw_shift;
  registers.dag[0][1].index = index;
  registers.dag[0][3].modifier = 1;
  core.set_registers(registers);
}

void check_primary_control_load(sharc::Core &core,
                                const PrimaryControlRegister &control,
                                std::uint32_t expected_index) {
  const auto before = core.registers();
  const auto effective = [&] {
    return control.value == &sharc::Registers::imask ? core.interrupt_ready(irq2)
                                                     : core.interrupt_latched(irq2.source);
  };
  const auto initial = core.save();
  check(fixture::completed(core.run(1), 1, 1) &&
            core.registers().*control.value == ((before.*control.value) | irq2_mask) &&
            core.registers().dag[0][1].index == expected_index && !effective(),
        "interrupt-control load changed reserved bits, DAG or early effect");
  const auto pending = core.save();
  check(fixture::completed(core.run(1), 1, 1) && effective(),
        "interrupt-control load missed its one-clock effect");
  const auto settled = core.state();
  core.restore(pending);
  check(!effective() && fixture::completed(core.run(1), 1, 1) && effective() &&
            core.state() == settled,
        "snapshot lost the pending interrupt-control load effect");
  core.restore(initial);
  check(fixture::completed(core.run(2), 2, 2) && effective() && core.state() == settled,
        "interrupt-control memory load changed under a grouped grant");
}

void check_unselected_and_faulting_load(sharc::Core &core,
                                        std::uint32_t pc,
                                        const PrimaryControlRegister &control) {
  constexpr auto unavailable = external_mask_address + 2;
  for (const bool pex : {false, true}) {
    start_primary_control_load(core, pc, sharc::InstructionSet::isa, control, unavailable, pex);
    const auto before = core.registers();
    const auto result = core.run(1);
    const auto after = core.registers();
    if (pex) {
      check(result.has_fault && result.fault.address == pc && result.progress.instructions == 0 &&
                after.pe[0].data[0][7] == before.pe[0].data[0][7],
            "unmapped selected interrupt-control load retired");
    } else {
      constexpr std::uint64_t y_sum = 7U << 8;
      check(fixture::completed(result, 1, 1) && after.pe[1].data[0][7] == y_sum,
            "PEy-only interrupt-control load accessed memory or suppressed parallel compute");
    }
    check(after.*control.value == before.*control.value && after.dag[0][1].index == unavailable,
          "inactive interrupt-control load modified the register or DAG");
  }
}

void irq_primary_control_load(sharc::ExecutionMode mode) {
  constexpr std::array controls{
      PrimaryControlRegister{.number = 0x7b, .value = &sharc::Registers::imask},
      PrimaryControlRegister{.number = 0x7a, .value = &sharc::Registers::irptl}};
  constexpr std::uint32_t absolute_external = base + 2;
  constexpr std::uint32_t indexed_entry = base + 4;
  constexpr std::uint32_t conditional_entry = base + 0x20;
  constexpr std::uint32_t visa_entry = 0x120c00;
  constexpr std::uint32_t visa_absolute = visa_entry + 4;
  constexpr std::uint32_t ram_id = 47;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  for (const auto &control : controls) {
    const std::uint64_t reg = control.number;
    const auto load = 0x100000000000 | (reg << 32);        // SREG = DM(address).
    const auto conditional = 0x52c000001712 | (reg << 23); // IF EQ R7 = R1 + R2, SREG = DM(I1,M3).
    const auto indexed = 0xa20000000001 | (reg << 32);     // SREG = DM(1,I1).
    const auto compact_indexed = (0x92080001 | (reg << 7)) << 16;
    fixture::Program program(std::array{
        load | internal_mask_address, nop, load | external_mask_address, nop, indexed, nop, idle});
    program.add_span(irq2.vector, std::array{rti});
    program.add_span(conditional_entry, std::array{conditional, nop, idle});
    sharc::CodeSpan body;
    fixture::append(body, compact_indexed, fixture::Width::wide_word);
    fixture::append(body, compact_nop, fixture::Width::short_word);
    fixture::append(body, compact_nop, fixture::Width::short_word);
    fixture::append(body, load | internal_mask_address);
    fixture::append(body, compact_nop, fixture::Width::short_word);
    fixture::append(body, compact_nop, fixture::Width::short_word);
    fixture::add_visa_code(program, visa_entry, body.parcels);
    auto &variant = program.code.variants.front();
    variant.entries.insert(
        variant.entries.end(),
        {absolute_external, indexed_entry, conditional_entry, visa_entry, visa_absolute});
    variant.interrupt_vectors = {irq2};
    variant.layout.regions.push_back(fixture::normal_region(internal_mask_address, 1, ram_id));
    auto external = fixture::normal_region(external_mask_address, 2, ram_id);
    external.byte_offset = sizeof(std::uint32_t);
    variant.layout.regions.push_back(external);
    constexpr std::uint32_t word = irq2_mask | 0x83U;
    std::array words{word, word, word};
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(ram_id, std::as_writable_bytes(std::span(words))), mode);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    for (const auto pc : {base, absolute_external, conditional_entry}) {
      start_primary_control_load(
          core, pc, sharc::InstructionSet::isa, control, internal_mask_address, true);
      const auto index =
          pc == conditional_entry ? internal_mask_address + 1 : internal_mask_address;
      check_primary_control_load(core, control, index);
    }
    constexpr std::uint64_t x_sum = 5U << 8;
    constexpr std::uint64_t old_y = 9U << 8;
    const auto selected = core.registers();
    check(selected.pe[0].data[0][7] == x_sum && selected.pe[1].data[0][7] == old_y,
          "parallel interrupt-control load computed in the wrong lane");
    start_primary_control_load(
        core, visa_entry, sharc::InstructionSet::visa, control, external_mask_address, true);
    check_primary_control_load(core, control, external_mask_address);
    start_primary_control_load(
        core, indexed_entry, sharc::InstructionSet::isa, control, external_mask_address, true);
    check_primary_control_load(core, control, external_mask_address);
    start_primary_control_load(
        core, visa_absolute, sharc::InstructionSet::visa, control, internal_mask_address, true);
    check_primary_control_load(core, control, internal_mask_address);
    check_unselected_and_faulting_load(core, conditional_entry, control);
  }
}

constexpr std::uint64_t push_status = 0x172000000000;
constexpr std::uint64_t pop_status = 0x171000000000;
constexpr std::uint64_t push_status_flush = 0x172200000000;
constexpr std::uint64_t pop_status_flush = 0x171200000000;
constexpr auto status_test_mode = interrupt_enable | saturate | simd;
constexpr auto status_test_mask = saturate | simd;

void check_software_status_stack(sharc::Core &core,
                                 std::uint32_t entry,
                                 sharc::InstructionSet isa,
                                 bool flush = false) {
  core.reset(entry, isa);
  auto initial = core.registers();
  initial.mode1 = status_test_mode;
  initial.mmask = status_test_mask;
  initial.pe[0].astat = 1;
  initial.pe[1].astat = 4;
  core.set_registers(initial);
  const auto before = core.save();
  check(fixture::completed(core.run(1), 1, 1), "PUSH STS did not retire");
  check(core.instruction_cache().invalidation_pending == flush,
        "PUSH STS did not select the expected cache flush effect");
  const auto pushed = core.registers();
  check(pushed.mode1 == interrupt_enable && pushed.mmask == status_test_mask &&
            pushed.status_depth == 1 && (pushed.pe[0].stky & status_empty) == 0 &&
            pushed.status_stack[0] ==
                sharc::StatusFrame{.mode1 = status_test_mode, .astat_x = 1, .astat_y = 4},
        "PUSH STS did not save both status lanes and apply the mode mask");
  check(fixture::completed(core.run(1), 1, 2), "PUSH STS did not hold Decode once");
  check(!core.instruction_cache().invalidation_pending,
        "PUSH STS left the cache flush pending after its effect clock");
  check(fixture::completed(core.run(2), 2, 2) && core.registers().pe[0].astat == 2 &&
            core.registers().pe[1].astat == 8,
        "fixture did not change both status lanes after pushing them");
  check(fixture::completed(core.run(1), 1, 1), "POP STS did not retire");
  check(core.instruction_cache().invalidation_pending == flush,
        "POP STS did not select the expected cache flush effect");
  const auto popped = core.registers();
  check(popped.mode1 == status_test_mode && popped.mmask == status_test_mask &&
            popped.status_depth == 0 && (popped.pe[0].stky & status_empty) != 0 &&
            popped.pe[0].astat == 1 && popped.pe[1].astat == 4,
        "POP STS did not restore the saved mode and both status lanes");
  check(fixture::completed(core.run(1), 1, 2), "POP STS did not hold Decode once");
  const auto final = core.state();
  core.restore(before);
  check(fixture::completed(core.run(6), 6, 8) && core.state() == final,
        "software status stack changed under a grouped execution grant");
}

void check_status_stack_limit(sharc::Core &core, std::uint32_t pc, std::uint64_t word, bool full) {
  core.reset(pc);
  auto initial = core.registers();
  if (full) { initial.status_depth = sharc::Registers::status_stack_capacity; }
  initial.mode1 = status_test_mode;
  core.set_registers(initial);
  const auto stop = core.run(1);
  check(stop.has_fault && stop.progress == sharc::Progress{} && stop.fault.address == pc &&
            stop.fault.instruction == word && core.registers() == initial &&
            !core.instruction_cache().invalidation_pending,
        "software status stack limit did not report a precise instruction fault");
}

void check_pending_status_mask(sharc::Core &core, std::uint32_t entry) {
  core.reset(entry);
  auto initial = core.registers();
  initial.mode1 = status_test_mode;
  initial.mmask = saturate;
  core.set_registers(initial);
  check(fixture::completed(core.run(2), 2, 2) && core.registers().mmask == simd &&
            core.registers().mode1 == (interrupt_enable | simd) &&
            core.registers().status_stack[0].mode1 == status_test_mode,
        "PUSH STS sampled an external mask before its effect clock");
  check(fixture::completed(core.run(1), 1, 2) &&
            core.registers().mode1 == (interrupt_enable | simd),
        "The deferred mask changed MODE1 after the push had already sampled it");
}

void software_status_stack(sharc::ExecutionMode mode) {
  constexpr unsigned astat_x = 0x76;
  constexpr unsigned astat_y = 0x77;
  constexpr std::uint32_t visa = 0x120800;
  constexpr std::uint32_t visa_flush = 0x124200;
  constexpr auto pop_entry = base + 4;
  constexpr auto pending_entry = base + 0x30;
  constexpr auto flush_entry = base + 0x40;
  constexpr auto pop_flush_entry = flush_entry + 4;
  constexpr std::uint32_t ram_id = 49;
  constexpr std::uint64_t read_external_mask = 0x107300000000 | external_mask_address;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint16_t push_status_flush_parcel = 0x1722;
  constexpr std::uint16_t pop_status_flush_parcel = 0x1712;
  constexpr std::size_t pop_parcel_index = 10;
  constexpr std::array<std::uint16_t, 16> parcels{0x1720,
                                                  0x0000,
                                                  0x0000,
                                                  0x0001, // PUSH STS; NOP.
                                                  0x0f76,
                                                  0x0000,
                                                  0x0002, // ASTATx = 2.
                                                  0x0f77,
                                                  0x0000,
                                                  0x0008, // ASTATy = 8.
                                                  0x1710,
                                                  0x0000,
                                                  0x0000,
                                                  0x0001, // POP STS; NOP.
                                                  0x0081,
                                                  0x0001}; // IDLE; NOP.
  fixture::Program program(std::array{push_status,
                                      nop,
                                      fixture::immediate(astat_x, 2),
                                      fixture::immediate(astat_y, 8),
                                      pop_status,
                                      nop,
                                      idle});
  program.add_span(pending_entry, std::array{read_external_mask, push_status, nop, idle});
  program.add_span(flush_entry,
                   std::array{push_status_flush,
                              nop,
                              fixture::immediate(astat_x, 2),
                              fixture::immediate(astat_y, 8),
                              pop_status_flush,
                              nop,
                              idle});
  auto &variant = program.code.variants.front();
  variant.entries.insert(
      variant.entries.end(),
      {pop_entry, pending_entry, visa, flush_entry, pop_flush_entry, visa_flush});
  variant.layout.regions.push_back(fixture::normal_region(external_mask_address, 1, ram_id));
  fixture::add_visa_code(program, visa, parcels);
  auto flushing_parcels = parcels;
  flushing_parcels.front() = push_status_flush_parcel;
  flushing_parcels[pop_parcel_index] = pop_status_flush_parcel;
  fixture::add_visa_code(program, visa_flush, flushing_parcels);
  const auto native = fixture::compile(program.code, mode);
  std::array external{simd};
  sharc::Core core(program.memory(ram_id, std::as_writable_bytes(std::span(external))), mode);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  check_software_status_stack(core, base, sharc::InstructionSet::isa);
  check_software_status_stack(core, visa, sharc::InstructionSet::visa);
  check_software_status_stack(core, flush_entry, sharc::InstructionSet::isa, true);
  check_software_status_stack(core, visa_flush, sharc::InstructionSet::visa, true);
  check_pending_status_mask(core, pending_entry);
  check_status_stack_limit(core, base, push_status, true);
  check_status_stack_limit(core, pop_entry, pop_status, false);
  check_status_stack_limit(core, flush_entry, push_status_flush, true);
  check_status_stack_limit(core, pop_flush_entry, pop_status_flush, false);
}

void lirptl_mask_write(sharc::ExecutionMode mode) {
  constexpr std::uint64_t set = 0x140d00000000 | p6_enable;
  constexpr std::uint64_t clear = 0x142d00000000 | p6_enable;
  constexpr std::uint64_t toggle = 0x144d00000000 | p6_enable;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint32_t reserved = 1U << 30;
  fixture::Program program(std::array{set, nop, clear, nop, toggle, nop, idle});
  program.add_span(irq2.vector, std::array{rti});
  program.add_span(p6.vector, std::array{rti});
  program.code.variants.front().interrupt_vectors = {irq2, p6};
  const auto image = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(image, fixture::Program::variant_id);
  const auto reset = [&core] {
    core.reset(base);
    auto registers = core.registers();
    registers.mode1 = interrupt_enable;
    registers.imask |= irq2_mask;
    registers.lirptl = reserved;
    core.set_registers(registers);
  };
  reset();
  check(fixture::completed(core.run(1), 1, 1) && core.registers().lirptl == (reserved | p6_enable),
        "BIT SET did not commit the LIRPTL mask read view");
  core.latch_interrupt(p6.source);
  check(core.interrupt_latched(p6.source) && !core.interrupt_ready(p6) &&
            !core.interrupt_ready(irq2),
        "LIRPTL effect clock permitted service or dropped a newly latched interrupt");
  const auto pending = core.save();
  check(fixture::completed(core.run(1), 1, 1) && core.interrupt_ready(p6),
        "LIRPTL mask did not settle after one processor clock");
  const auto settled = core.state();
  core.restore(pending);
  check(!core.interrupt_ready(p6) && fixture::completed(core.run(1), 1, 1) &&
            core.state() == settled,
        "snapshot failed to retain the pending LIRPTL effect");
  core.interrupt(p6);
  check(fixture::completed(core.run(1), 1, 4) && !core.interrupt_latched(p6.source) &&
            core.registers().lirptl == (reserved | p6_enable),
        "extended IRQ return did not preserve the raw mask");
  check(fixture::completed(core.run(2), 2, 2) && core.registers().lirptl == reserved &&
            !core.interrupt_ready(p6),
        "BIT CLR did not settle the LIRPTL mask without modifying reserved fields");
  check(core.interrupt_masked(p6), "The settled extended source mask was missed");
  check(fixture::completed(core.run(2), 2, 2) && core.interrupt_ready(p6),
        "BIT TGL did not settle the enabled mask");

  for (const auto request : {irq2, p6}) {
    reset();
    core.latch_interrupt(request.source);
    const auto before = core.registers();
    const auto result = core.run(1);
    check(result.has_fault && result.fault.instruction == set &&
              result.progress == sharc::Progress{} && core.registers() == before,
          "LIRPTL mask write during pending service did not refuse atomically");
  }
}

struct LirptlValueEntry {
  std::uint32_t address;
  sharc::InstructionSet set;
  unsigned width;
  std::optional<std::uint32_t> i1 = std::nullopt;
};

void check_lirptl_value(sharc::Core &core,
                        LirptlValueEntry entry,
                        bool from_data,
                        bool simd_memory = false) {
  constexpr auto value = p6_enable | p6_latch;
  constexpr std::uint32_t reserved = 1U << 30;
  constexpr std::uint32_t other_interrupt = (1U << 11) | (1U << 1);
  constexpr unsigned source = 2;
  constexpr unsigned extension_shift = 8;
  constexpr std::uint32_t equal = 1;
  core.reset(entry.address, entry.set);
  auto initial = core.registers();
  initial.lirptl = reserved | other_interrupt;
  if (entry.i1) { initial.dag[0][1].index = *entry.i1; }
  if (from_data || simd_memory) { initial.mode1 = simd; }
  if (from_data) {
    initial.pe[0].astat = equal;
    initial.pe[0].data[0][source] = std::uint64_t{value} << extension_shift;
  }
  core.set_registers(initial);
  check(fixture::completed(core.run(1), 1, 1) &&
            core.registers().pc == entry.address + entry.width &&
            core.registers().lirptl == (reserved | value) && core.interrupt_latched(p6.source) &&
            !core.interrupt_ready(p6),
        "LIRPTL transfer lost the latches, masks or reserved bits");
  check(core.registers().dag == initial.dag, "LIRPTL transfer modified the address registers");
  const auto pending = core.save();
  check(fixture::completed(core.run(2), 2, 2) && !core.interrupt_ready(p6) &&
            fixture::completed(core.run(1), 1, 2) && core.interrupt_ready(p6),
        "LIRPTL transfer changed the admission clock of its latched interrupt");
  const auto ready = core.state();
  core.restore(pending);
  check(fixture::completed(core.run(3), 3, 4) && core.state() == ready,
        "Snapshot replay changed the LIRPTL transfer and MODE1 transition");
  core.interrupt(p6);
  check(fixture::completed(core.run(1), 1, 4) &&
            core.registers().lirptl == (reserved | p6_enable) &&
            core.state().instruction_set == entry.set,
        "RTI changed the new mask or the return format after the LIRPTL transfer");

  for (const bool service : {false, true}) {
    core.reset(entry.address, entry.set);
    auto refused = initial;
    refused.mode1 = service ? 0U : interrupt_enable;
    if (service) { refused.lirptl |= p6_active; }
    core.set_registers(refused);
    const auto before = core.state();
    const auto result = core.run(1);
    check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
              result.fault.address == entry.address && result.progress == sharc::Progress{} &&
              core.registers() == refused && core.state().progress == before.progress,
          "A LIRPTL transfer with live interrupt admission changed state");
  }
}

void check_lirptl_move_predicate(sharc::Core &core, LirptlValueEntry entry) {
  constexpr unsigned source = 2;
  constexpr unsigned extension_shift = 8;
  constexpr std::uint32_t equal = 1;
  constexpr std::uint64_t invalid = std::uint64_t{p6_active | p6_latch} << extension_shift;
  core.reset(entry.address, entry.set);
  auto initial = core.registers();
  initial.mode1 = interrupt_enable | simd;
  initial.lirptl = p6_enable;
  initial.pe[0].data[0][source] = invalid;
  initial.pe[1].data[0][source] = invalid;
  initial.pe[1].astat = equal;
  core.set_registers(initial);
  const auto saved = core.save();
  const auto skip = core.run(1);
  const auto &skipped = core.state().registers;
  check(fixture::completed(skip, 1, 1) && skipped.pc == entry.address + entry.width &&
            skipped.lirptl == initial.lirptl && skipped.mode1 == initial.mode1 &&
            skipped.pe == initial.pe && !core.interrupt_latched(p6.source),
        "PEy alone consumed the LIRPTL move or changed interrupt service state");

  core.restore(saved);
  initial.mode1 = simd;
  initial.pe[0].astat = equal;
  core.set_registers(initial);
  const auto result = core.run(1);
  check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
            result.fault.address == entry.address && result.progress == sharc::Progress{} &&
            core.registers() == initial,
        "An active LIRPTL register move with pointer bits changed architectural state");
}

void lirptl_value_write(sharc::ExecutionMode mode, bool from_data) {
  constexpr unsigned reg = 0x7d;
  constexpr auto value = p6_enable | p6_latch;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint64_t enable = 0x140200000000 | interrupt_enable;
  constexpr std::uint32_t visa_full = 0x120400;
  constexpr std::uint32_t visa_compact = 0x120500;
  constexpr std::uint64_t compact_immediate = 0x0ffd00000000;
  constexpr std::uint64_t conditional_move = 0x70013e800000; // IF EQ LIRPTL = R2.
  constexpr std::uint64_t compact_move = 0x70013ebf0000;
  const std::array words{
      from_data ? conditional_move : fixture::immediate(reg, value), nop, enable, nop, idle};
  fixture::Program program(words);
  program.add_span(p6.vector, std::array{rti});
  for (const auto location : {visa_full, visa_compact}) {
    sharc::CodeSpan parcels;
    if (location == visa_compact) {
      const auto compact =
          from_data ? compact_move : (compact_immediate | (std::uint64_t{value} << 16));
      fixture::append(parcels, compact, fixture::Width::wide_word);
    } else {
      fixture::append(parcels, words.front());
    }
    for (const auto word : std::span(words).subspan(1)) { fixture::append(parcels, word); }
    add_visa_code(program, location, parcels.parcels);
    program.code.variants.front().entries.push_back(location);
  }
  program.code.variants.front().interrupt_vectors = {p6};
  const auto image = fixture::compile(program.code, mode);
  constexpr std::array entries{
      LirptlValueEntry{.address = base, .set = sharc::InstructionSet::isa, .width = 1},
      LirptlValueEntry{.address = visa_full, .set = sharc::InstructionSet::visa, .width = 3},
      LirptlValueEntry{.address = visa_compact, .set = sharc::InstructionSet::visa, .width = 2}};
  for (const auto entry : entries) {
    sharc::Core core(program.memory(), mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    check_lirptl_value(core, entry, from_data);
    if (from_data) { check_lirptl_move_predicate(core, entry); }
  }
}

struct LirptlParallelAlu {
  std::uint64_t word;
  unsigned destination;
  std::array<std::uint32_t, 2> initial;
  std::array<std::uint32_t, 2> computed;
};

void check_lirptl_parallel_alu(sharc::Core &core,
                               LirptlValueEntry entry,
                               const LirptlParallelAlu &packet,
                               std::array<bool, 2> selected) {
  constexpr auto latch_and_mask = p6_latch | p6_enable;
  constexpr unsigned extension_shift = 8;
  constexpr std::uint32_t equal = 1;
  constexpr unsigned latches = 2;
  constexpr unsigned addend = 3;
  constexpr std::uint32_t negative = 1U << 2;
  constexpr std::uint32_t sign = 1U << 31;
  core.reset(entry.address, entry.set);
  auto initial = core.registers();
  initial.mode1 = simd;
  initial.lirptl = p6_enable;
  for (unsigned lane = 0; lane < selected.size(); ++lane) {
    auto &pe = initial.pe.at(lane);
    pe.astat = selected.at(lane) ? equal : 0;
    pe.data[0][latches] = std::uint64_t{latch_and_mask} << extension_shift;
    pe.data[0][addend] = std::uint64_t{lane + 1} << extension_shift;
    pe.data[0][0] = std::uint64_t{packet.initial.at(lane)} << extension_shift;
    pe.data[0][packet.destination] = packet.destination == latches ? pe.data[0][latches] : 0;
  }
  core.set_registers(initial);
  const auto saved = core.save();
  const auto result = core.run(1);
  const auto final = core.state();
  check(fixture::completed(result, 1, 1) && final.registers.pc == entry.address + entry.width &&
            final.registers.lirptl == (selected.front() ? latch_and_mask : p6_enable),
        "The parallel write did not use the old PEx predicate and LIRPTL source");
  for (unsigned lane = 0; lane < selected.size(); ++lane) {
    const auto prior = initial.pe.at(lane).data[0][packet.destination];
    const auto expected = std::uint64_t{packet.computed.at(lane)} << extension_shift;
    const auto status = selected.at(lane) && (packet.computed.at(lane) & sign) != 0 ? negative : 0U;
    check(final.registers.pe.at(lane).data[0][packet.destination] ==
                  (selected.at(lane) ? expected : prior) &&
              (final.registers.pe.at(lane).astat & (equal | negative)) == status,
          "The parallel ALU did not obey its issuing lane's condition or expected flags");
  }
  core.restore(saved);
  check(fixture::completed(core.run(1), 1, 1) && core.state() == final,
        "Parallel LIRPTL and arithmetic diverged after restoring the issue boundary");
}

void refuse_lirptl_parallel_alu(sharc::Core &core, LirptlValueEntry entry) {
  constexpr unsigned extension_shift = 8;
  constexpr unsigned source = 2;
  core.reset(entry.address, entry.set);
  auto initial = core.registers();
  initial.mode1 = simd;
  initial.lirptl = p6_enable;
  constexpr unsigned addend = 3;
  constexpr std::uint32_t equal = 1;
  constexpr std::uint32_t positive_one = 0x3f800000;
  for (auto &pe : initial.pe) {
    pe.astat = equal;
    pe.data[0][source] = std::uint64_t{p6_active | p6_latch} << extension_shift;
    pe.data[0][addend] = std::uint64_t{1} << extension_shift;
    pe.data[0][0] = std::uint64_t{positive_one} << extension_shift;
  }
  core.set_registers(initial);
  const auto result = core.run(1);
  check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
            result.fault.address == entry.address && result.progress == sharc::Progress{} &&
            core.registers() == initial,
        "A refused parallel LIRPTL write retired an arithmetic or interrupt effect");
}

void lirptl_parallel_alu(sharc::ExecutionMode mode) {
  constexpr std::uint32_t visa = 0x120600;
  constexpr std::uint32_t visa_stride = 0x20;
  constexpr auto latch_and_mask = p6_latch | p6_enable;
  constexpr std::uint64_t fixed_add = 0x70013e801223; // IF EQ R2 = R2 + R3, LIRPTL = R2.
  constexpr std::uint64_t float_add = 0x70013e881600; // IF EQ F6 = F0 + F0, LIRPTL = R2.
  constexpr std::array cases{
      LirptlParallelAlu{.word = fixed_add,
                        .destination = 2,
                        .initial = {},
                        .computed = {latch_and_mask + 1, latch_and_mask + 2}},
      LirptlParallelAlu{.word = float_add,
                        .destination = 6,
                        .initial = {0x3fc00000, 0xbf800000},
                        .computed = {0x40400000, 0xc0000000}}};
  for (unsigned index = 0; index < cases.size(); ++index) {
    const auto &packet = cases.at(index);
    const auto short_pc = visa + (index * visa_stride);
    fixture::Program program(std::array{packet.word, std::uint64_t{0}});
    sharc::CodeSpan parcels;
    fixture::append(parcels, packet.word);
    fixture::append(parcels, 0);
    add_visa_code(program, short_pc, parcels.parcels);
    program.code.variants.front().entries.push_back(short_pc);
    const auto image = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    const std::array entries{
        LirptlValueEntry{.address = base, .set = sharc::InstructionSet::isa, .width = 1},
        LirptlValueEntry{.address = short_pc, .set = sharc::InstructionSet::visa, .width = 3}};
    for (const auto entry : entries) {
      constexpr std::array selection{std::array{false, false},
                                     std::array{false, true},
                                     std::array{true, false},
                                     std::array{true, true}};
      for (const auto lanes : selection) { check_lirptl_parallel_alu(core, entry, packet, lanes); }
      refuse_lirptl_parallel_alu(core, entry);
    }
  }
}

void check_lirptl_refused_dm(sharc::Memory memory,
                             const sharc::NativeImage &image,
                             sharc::ExecutionMode mode,
                             LirptlValueEntry entry) {
  bool called = false;
  memory.io = {.owner = &called,
               .read = [](void *owner,
                          sharc::MemorySpace,
                          sharc::MemoryView,
                          std::uint32_t,
                          std::uint64_t &value) noexcept {
                 *static_cast<bool *>(owner) = true;
                 value = p6_enable | p6_latch;
                 return true;
               }};
  sharc::Core core(memory, mode);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  core.reset(entry.address, entry.set);
  if (entry.i1) {
    auto registers = core.registers();
    registers.dag[0][1].index = *entry.i1;
    core.set_registers(registers);
  }
  const auto before = core.state();
  const auto result = core.run(1);
  check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
            result.fault.address == entry.address && result.progress == sharc::Progress{} &&
            core.registers() == before.registers && core.state().progress == before.progress &&
            !called,
        "Unbacked or external LIRPTL load reached an owner callback or changed registers");
}

void lirptl_memory_load(sharc::ExecutionMode mode, bool indexed) {
  constexpr std::uint32_t address = 0x92000;
  constexpr std::uint32_t external = 0x200000;
  constexpr std::uint32_t backing = 47;
  constexpr std::uint32_t visa = 0x120700;
  constexpr std::uint32_t compact = 0x120720;
  constexpr std::uint32_t displacement = 2;
  constexpr std::uint64_t absolute = 0x107d00000000 | address;
  constexpr std::uint64_t offset = 0xa27dfffffffe; // LIRPTL = DM(-2,I1).
  constexpr std::uint64_t compact_offset = 0x92083efe0000;
  constexpr std::uint64_t enable = 0x140200000000 | interrupt_enable;
  constexpr std::uint64_t nop = 0;
  const std::array words{indexed ? offset : absolute, nop, enable, nop, idle};
  const auto i1 = indexed ? std::optional{address + displacement} : std::nullopt;
  fixture::Program program(words);
  program.add_span(p6.vector, std::array{rti});
  sharc::CodeSpan parcels;
  for (const auto word : words) { fixture::append(parcels, word); }
  add_visa_code(program, visa, parcels.parcels);
  auto &variant = program.code.variants.front();
  variant.entries.push_back(visa);
  variant.interrupt_vectors = {p6};
  variant.layout.regions.push_back(fixture::normal_region(address, 2, backing));
  if (indexed) {
    sharc::CodeSpan short_load;
    fixture::append(short_load, compact_offset, fixture::Width::wide_word);
    for (const auto word : {nop, enable, nop, idle}) { fixture::append(short_load, word); }
    add_visa_code(program, compact, short_load.parcels);
    variant.entries.push_back(compact);
    variant.layout.regions.push_back(fixture::normal_region(external, 1, backing));
  }
  const auto image = fixture::compile(program.code, mode);
  for (auto &region : variant.layout.regions) {
    if (region.storage_id == backing) { region.initialized = false; }
  }
  const auto callback_image = fixture::compile(program.code, mode);
  const std::array entries{
      LirptlValueEntry{.address = base, .set = sharc::InstructionSet::isa, .width = 1, .i1 = i1},
      LirptlValueEntry{.address = visa, .set = sharc::InstructionSet::visa, .width = 3, .i1 = i1},
      LirptlValueEntry{
          .address = compact, .set = sharc::InstructionSet::visa, .width = 2, .i1 = i1}};
  for (auto entry : std::span(entries).first(indexed ? entries.size() : entries.size() - 1)) {
    std::array ram{p6_latch | p6_enable, p6_active};
    const auto backed = program.memory(backing, std::as_writable_bytes(std::span(ram)));
    sharc::Core core(backed, mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    for (const bool simd_mode : {false, true}) {
      check_lirptl_value(core, entry, false, simd_mode);
    }
    check_lirptl_refused_dm(program.memory(), callback_image, mode, entry);
    if (indexed) {
      entry.i1 = external + displacement;
      check_lirptl_refused_dm(backed, image, mode, entry);
    }
  }
}

struct LirptlIndexedTrial {
  bool pex;
  bool pey;
  bool external;
  bool refuses_value{};
};

struct LirptlIndexedCompute {
  static constexpr unsigned left_register = 2;
  static constexpr unsigned right_register = 3;
  static constexpr unsigned destination = 4;
  static constexpr unsigned extension = 8;
  std::uint64_t opcode;
  std::array<std::uint32_t, 2> left;
  std::array<std::uint32_t, 2> right;
  std::array<std::uint32_t, 2> result;
  std::uint32_t status_mask = 0x5;
  std::array<std::uint32_t, 2> status{0, 0x4};
};

struct LirptlIndexedMemory {
  static constexpr std::uint32_t internal = 0x92000;
  static constexpr std::uint32_t external = 0x200000;
  static constexpr unsigned displacement = 2;
  static constexpr unsigned index = 1;
  static constexpr unsigned modifier = 3;
  static constexpr std::uint32_t ram_id = 47;
  static constexpr std::uint32_t device_id = 48;
};

void check_lirptl_indexed_compute(const sharc::Registers &registers,
                                  const LirptlIndexedCompute &compute,
                                  const std::array<bool, 2> &selected) {
  for (unsigned lane = 0; lane < selected.size(); ++lane) {
    const auto active = selected.at(lane);
    const auto word = active ? compute.result.at(lane) : compute.left.at(lane);
    const auto status = active ? compute.status.at(lane) : 0U;
    const auto &pe = registers.pe.at(lane);
    check(pe.data[0][LirptlIndexedCompute::destination] ==
                  (std::uint64_t{word} << LirptlIndexedCompute::extension) &&
              (pe.astat & compute.status_mask) == status,
          "Indexed LIRPTL packet did not use the old lane predicate for its compute operation");
  }
}

void check_lirptl_indexed_trial(sharc::Core &core,
                                LirptlValueEntry entry,
                                bool postmodify,
                                LirptlIndexedTrial trial,
                                const LirptlIndexedCompute *compute) {
  using Memory = LirptlIndexedMemory;
  constexpr std::uint32_t reserved = 1U << 30;
  constexpr std::uint32_t previous = reserved | (1U << 11) | (1U << 1);
  constexpr auto value = p6_enable | p6_latch;
  constexpr std::uint32_t equal = 1;
  core.reset(entry.address, entry.set);
  auto initial = core.registers();
  initial.mode1 = simd;
  initial.lirptl = previous;
  initial.pe[0].astat = trial.pex ? equal : 0U;
  initial.pe[1].astat = trial.pey ? equal : 0U;
  if (compute != nullptr) {
    for (unsigned lane = 0; lane < initial.pe.size(); ++lane) {
      auto &data = initial.pe.at(lane).data[0];
      data[LirptlIndexedCompute::left_register] = std::uint64_t{compute->left.at(lane)}
                                                  << LirptlIndexedCompute::extension;
      data[LirptlIndexedCompute::right_register] = std::uint64_t{compute->right.at(lane)}
                                                   << LirptlIndexedCompute::extension;
      data[LirptlIndexedCompute::destination] = data[LirptlIndexedCompute::left_register];
    }
  }
  const auto address = trial.external ? Memory::external : Memory::internal;
  const auto index = address + (postmodify ? 0U : Memory::displacement);
  initial.dag[0][Memory::index].index = index;
  initial.dag[0][Memory::modifier].modifier = 0U - Memory::displacement;
  core.set_registers(initial);
  const auto checkpoint = core.save();
  const auto before = core.state();
  const auto step = core.run(1);
  if (trial.pex && (trial.external || trial.refuses_value)) {
    check(step.has_fault && step.fault.reason == sharc::FaultReason::unsupported_feature &&
              step.fault.address == entry.address && step.progress == sharc::Progress{} &&
              core.state().progress == before.progress && core.registers() == initial,
          "Refused LIRPTL load changed arithmetic, index or interrupt state");
    return;
  }

  const auto changed = postmodify && (trial.pex || trial.pey);
  const auto after = index - (changed ? Memory::displacement : 0U);
  const auto expected = trial.pex ? reserved | value : previous;
  const auto registers = core.registers();
  check(fixture::completed(step, 1, 1) && registers.pc == entry.address + entry.width &&
            registers.lirptl == expected && registers.dag[0][Memory::index].index == after,
        "Predicated LIRPTL load changed the wrong latch bank, address index, or issue boundary");
  if (compute != nullptr) {
    check_lirptl_indexed_compute(registers, *compute, {trial.pex, trial.pey});
  }
  const auto retired = core.state();
  core.restore(checkpoint);
  check(fixture::completed(core.run_until(retired.progress.base_cycles), 1, 1) &&
            core.state() == retired,
        "Replaying the predicated LIRPTL load changed its latched word or retired cycle");
}

void lirptl_indexed_dm(sharc::ExecutionMode mode,
                       bool postmodify,
                       const LirptlIndexedCompute *compute = nullptr) {
  using Memory = LirptlIndexedMemory;
  constexpr std::uint32_t visa = 0x120700;
  constexpr std::uint32_t compact = 0x120720;
  constexpr std::uint64_t preindexed = 0x42c03e800000;  // IF EQ LIRPTL = DM(M3,I1).
  constexpr std::uint64_t postindexed = 0x52c03e800000; // IF EQ LIRPTL = DM(I1,M3).
  constexpr std::uint64_t compact_no_compute = 0x3f0000;
  constexpr std::uint64_t nop = 0;
  const auto opcode = compute != nullptr ? compute->opcode : 0;
  const std::array words{(postmodify ? postindexed : preindexed) | opcode, nop, idle};
  fixture::Program program(words);
  sharc::CodeSpan parcels;
  for (const auto word : words) { fixture::append(parcels, word); }
  add_visa_code(program, visa, parcels.parcels);
  auto &variant = program.code.variants.front();
  variant.entries.push_back(visa);
  if (compute == nullptr) {
    sharc::CodeSpan wide;
    fixture::append(wide, words.front() | compact_no_compute, fixture::Width::wide_word);
    fixture::append(wide, nop);
    fixture::append(wide, idle);
    add_visa_code(program, compact, wide.parcels);
    variant.entries.push_back(compact);
  }
  variant.layout.regions.push_back(fixture::normal_region(Memory::internal, 1, Memory::ram_id));
  variant.layout.regions.push_back({.first = Memory::external,
                                    .count = 1,
                                    .storage_id = Memory::device_id,
                                    .byte_stride = sizeof(std::uint32_t)});
  const auto image = fixture::compile(program.code, mode);
  std::array ram{p6_latch | p6_enable};
  auto memory = program.memory(Memory::ram_id, std::as_writable_bytes(std::span(ram)));
  bool called = false;
  memory.io = {.owner = &called,
               .read = [](void *owner,
                          sharc::MemorySpace,
                          sharc::MemoryView,
                          std::uint32_t,
                          std::uint64_t &value) noexcept {
                 *static_cast<bool *>(owner) = true;
                 value = p6_latch | p6_enable;
                 return true;
               }};
  sharc::Core core(memory, mode);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  constexpr std::array entries{
      LirptlValueEntry{.address = base, .set = sharc::InstructionSet::isa, .width = 1},
      LirptlValueEntry{.address = visa, .set = sharc::InstructionSet::visa, .width = 3},
      LirptlValueEntry{.address = compact, .set = sharc::InstructionSet::visa, .width = 2}};
  constexpr std::array trials{LirptlIndexedTrial{.pex = true, .pey = false, .external = false},
                              LirptlIndexedTrial{.pex = false, .pey = true, .external = false},
                              LirptlIndexedTrial{.pex = true, .pey = true, .external = false},
                              LirptlIndexedTrial{.pex = false, .pey = false, .external = true},
                              LirptlIndexedTrial{.pex = false, .pey = true, .external = true},
                              LirptlIndexedTrial{.pex = true, .pey = false, .external = true}};
  for (const auto entry : entries) {
    if (compute != nullptr && entry.address == compact) { continue; }
    for (const auto trial : trials) {
      check_lirptl_indexed_trial(core, entry, postmodify, trial, compute);
    }
    if (compute != nullptr) {
      ram.front() = p6_active | p6_latch;
      check_lirptl_indexed_trial(
          core,
          entry,
          postmodify,
          {.pex = true, .pey = true, .external = false, .refuses_value = true},
          compute);
      ram.front() = p6_latch | p6_enable;
    }
  }
  check(!called, "Removed or refused scalar LIRPTL accesses must not invoke the owner");
}

void lirptl_indexed_parallel_compute(sharc::ExecutionMode mode) {
  constexpr LirptlIndexedCompute fixed{.opcode = 0x1423, // R4 = R2 + R3.
                                       .left = {11, 0xfffffff0},
                                       .right = {2, 3},
                                       .result = {13, 0xfffffff3}};
  constexpr LirptlIndexedCompute floating{.opcode = 0x81423,
                                          .left = {0x3fc00000, 0xc0000000},
                                          .right = {0x3f800000, 0xbf800000},
                                          .result = {0x40200000, 0xc0400000}};
  constexpr LirptlIndexedCompute logical_shift{.opcode = 0x200423, // R4 = LSHIFT R2 BY R3.
                                               .left = {0x40000000, 0x80000000},
                                               .right = {2, 0xfffffffe},
                                               .result = {0, 0x20000000},
                                               .status_mask = 0x3801,
                                               .status = {0x1801, 0x1}};
  constexpr LirptlIndexedCompute unsigned_product{.opcode = 0x140423, // R4 = R2 * R3 (UUI).
                                                  .left = {11, 0x80000002},
                                                  .right = {2, 3},
                                                  .result = {22, 0x80000006},
                                                  .status_mask = 0x3c1,
                                                  .status = {0x1, 0x81}};
  constexpr LirptlIndexedCompute floating_product{.opcode = 0x130423, // F4 = F2 * F3.
                                                  .left = {0x3fc00000, 0xc0000000},
                                                  .right = {0x40000000, 0x3f800000},
                                                  .result = {0x40400000, 0xc0000000},
                                                  .status_mask = 0x3c1,
                                                  .status = {0x1, 0x41}};
  for (const bool postmodify : {false, true}) {
    lirptl_indexed_dm(mode, postmodify, &fixed);
    lirptl_indexed_dm(mode, postmodify, &floating);
    lirptl_indexed_dm(mode, postmodify, &logical_shift);
    lirptl_indexed_dm(mode, postmodify, &unsigned_product);
    lirptl_indexed_dm(mode, postmodify, &floating_product);
  }
}

void lirptl_indexed_register_shifts(sharc::ExecutionMode mode) {
  constexpr LirptlIndexedCompute arithmetic{.opcode = 0x204423, // R4 = ASHIFT R2 BY R3.
                                            .left = {0x80000000, 0x40000000},
                                            .right = {0xfffffffe, 2},
                                            .result = {0xe0000000, 0},
                                            .status_mask = 0x3801,
                                            .status = {0x1, 0x1801}};
  constexpr LirptlIndexedCompute rotation{.opcode = 0x208423, // R4 = ROT R2 BY R3.
                                          .left = {0x80000001, 0x80000000},
                                          .right = {1, 0xffffffff},
                                          .result = {3, 0x40000000},
                                          .status_mask = 0x3801,
                                          .status = {0x1, 0x1}};
  constexpr LirptlIndexedCompute logical_or{.opcode = 0x220423, // R4 = R4 OR LSHIFT R2 BY R3.
                                            .left = {0x40000000, 0x80000001},
                                            .right = {2, 0xfffffffe},
                                            .result = {0x40000000, 0xa0000001},
                                            .status_mask = 0x3801,
                                            .status = {0x801, 0x1}};
  constexpr LirptlIndexedCompute arithmetic_or{.opcode = 0x224423,
                                               .left = {0x80000001, 0x40000000},
                                               .right = {0xfffffffe, 2},
                                               .result = {0xe0000001, 0x40000000},
                                               .status_mask = 0x3801,
                                               .status = {0x1, 0x801}};
  for (const bool postmodify : {false, true}) {
    lirptl_indexed_dm(mode, postmodify, &arithmetic);
    lirptl_indexed_dm(mode, postmodify, &rotation);
    lirptl_indexed_dm(mode, postmodify, &logical_or);
    lirptl_indexed_dm(mode, postmodify, &arithmetic_or);
  }
}

void lirptl_latch_write(sharc::ExecutionMode mode) {
  constexpr std::uint64_t set = 0x140d00000000 | p6_enable | p6_latch;
  constexpr std::uint64_t clear = 0x142d00000000 | p6_latch;
  constexpr std::uint64_t toggle = 0x144d00000000 | p6_latch;
  constexpr std::uint64_t enable = 0x140200000000 | interrupt_enable;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint32_t unrelated = (1U << 30) | (1U << 2);
  constexpr auto masked_latch = unrelated | p6_enable | p6_latch;
  fixture::Program program(std::array{set, clear, toggle, enable, nop, idle});
  program.add_span(p6.vector, std::array{rti});
  program.code.variants.front().interrupt_vectors = {p6};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  const auto reset = [&](std::uint32_t mode1, std::uint32_t lirptl) {
    core.reset(base);
    auto registers = core.registers();
    registers.mode1 = mode1;
    registers.lirptl = lirptl;
    core.set_registers(registers);
  };
  reset(0, unrelated);
  check(fixture::completed(core.run(1), 1, 1) && core.registers().lirptl == masked_latch &&
            core.interrupt_latched(p6.source) && !core.interrupt_ready(p6),
        "BIT SET did not latch the programmable interrupt while globally masked");
  const auto pending = core.save();
  check(fixture::completed(core.run(1), 1, 1) &&
            core.registers().lirptl == (unrelated | p6_enable) &&
            !core.interrupt_latched(p6.source),
        "BIT CLR on a programmable latch changed its mask or another source");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().lirptl == masked_latch &&
            core.interrupt_latched(p6.source) && !core.interrupt_ready(p6),
        "BIT TGL did not restore the masked programmable latch");
  check(fixture::completed(core.run(1), 1, 1) && !core.interrupt_ready(p6) &&
            fixture::completed(core.run(1), 1, 2) && core.interrupt_ready(p6),
        "Guest unmask did not admit the pending programmable interrupt after Decode");
  const auto unmasked = core.state();
  core.restore(pending);
  check(fixture::completed(core.run(4), 4, 5) && core.state() == unmasked &&
            core.interrupt_ready(p6),
        "Restoring a masked programmable latch changed its later admission");
  core.interrupt(p6);
  check(fixture::completed(core.run(1), 1, 4) &&
            (core.registers().lirptl == (unrelated | p6_enable)),
        "RTI did not clear only the serviced programmable latch and pointer");
  for (const auto globally_enabled : {true, false}) {
    reset(globally_enabled ? interrupt_enable : 0,
          globally_enabled ? unrelated : unrelated | p6_active);
    const auto before = core.registers();
    const auto result = core.run(1);
    check(result.has_fault && result.fault.instruction == set &&
              result.progress == sharc::Progress{} && core.registers() == before,
          "Unsupported programmable latch mutation changed architectural state");
  }
}

void irq_mask_write(sharc::ExecutionMode mode) {
  constexpr unsigned imask = 0x7b;
  constexpr std::uint32_t reserved = 1U << 7;
  constexpr std::uint32_t reset_mask = 3;
  const std::array main{std::uint64_t{0},
                        fixture::immediate(imask, irq2_mask | reserved),
                        fixture::immediate(imask, 0),
                        std::uint64_t{0},
                        idle};
  const std::array handler{rti};
  fixture::Program program(main);
  program.add_span(irq2.vector, handler);
  program.code.variants.front().interrupt_vectors = {irq2};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(base);
  auto registers = core.registers();
  registers.mode1 = interrupt_enable;
  core.set_registers(registers);

  check(fixture::completed(core.run(2), 2, 2) &&
            core.registers().imask == (irq2_mask | reset_mask) && !core.interrupt_ready(irq2),
        "immediate IMASK changed interrupt eligibility before its effect clock");
  const auto enabled = core.save();
  check(fixture::completed(core.run_until(3), 1, 1) && core.registers().imask == reset_mask &&
            core.interrupt_ready(irq2),
        "consecutive IMASK writes failed to apply in order");
  const auto disabled = core.save();
  check(fixture::completed(core.run(1), 1, 1) && !core.interrupt_ready(irq2),
        "clearing IMASK failed to take effect after one processor clock");
  check(core.interrupt_masked(irq2), "The settled primary source mask was missed");
  const auto settled = core.state();

  sharc::Core replay(program.memory(), mode);
  (void)replay.install(native, fixture::Program::variant_id);
  replay.restore(enabled);
  check(!replay.interrupt_ready(irq2) && fixture::completed(replay.run(2), 2, 2) &&
            !replay.interrupt_ready(irq2) && replay.state() == settled,
        "snapshot lost the pending IMASK set");
  replay.restore(disabled);
  check(replay.interrupt_ready(irq2) && fixture::completed(replay.run(1), 1, 1) &&
            !replay.interrupt_ready(irq2) && replay.state() == settled,
        "snapshot lost the pending IMASK clear");
}

void irq_control_bits(sharc::ExecutionMode mode) {
  constexpr std::uint64_t set_mask = 0x140b00000000;
  constexpr std::uint64_t clear_latch = 0x142a00000000;
  constexpr std::uint64_t toggle_mask = 0x144b00000000;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint32_t reset_bits = 3;
  constexpr std::uint32_t reserved_bit = 1U << 7;
  constexpr std::uint32_t other_source = 1U << 9;
  const std::array main{set_mask | irq2_mask | reserved_bit,
                        nop,
                        clear_latch | irq2_mask | reset_bits,
                        nop,
                        toggle_mask | irq2_mask,
                        nop,
                        idle};
  const std::array handler{rti};
  fixture::Program program(main);
  program.add_span(irq2.vector, handler);
  program.code.variants.front().interrupt_vectors = {irq2};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(base);
  auto registers = core.registers();
  registers.mode1 = interrupt_enable;
  registers.imask |= other_source;
  registers.irptl = irq2_mask | other_source | 1U;
  core.set_registers(registers);

  const auto preserved_mask = reset_bits | other_source;
  check(fixture::completed(core.run(1), 1, 1) &&
            core.registers().imask == (preserved_mask | irq2_mask) && !core.interrupt_ready(irq2),
        "IMASK BIT SET changed unrelated bits or admitted an interrupt too early");
  check(fixture::completed(core.run(1), 1, 1) && core.interrupt_ready(irq2),
        "IMASK BIT SET failed to take effect after one clock");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().irptl == (other_source | 1U) &&
            core.interrupt_ready(irq2),
        "IRPTL BIT CLR changed preserved bits or suppressed the pending request too early");
  const auto pending = core.save();
  check(fixture::completed(core.run(3), 3, 3) && core.registers().imask == preserved_mask &&
            !core.interrupt_latched(irq2.source),
        "interrupt bit changes did not settle while retaining the unrelated request");
  const auto settled = core.state();
  core.restore(pending);
  check(fixture::completed(core.run_until(settled.progress.base_cycles), 3, 3) &&
            core.state() == settled,
        "deferred IRPTL bit effect differed after snapshot replay");
}

void irq_latch_write(sharc::ExecutionMode mode) {
  constexpr unsigned irptl = 0x7a;
  constexpr std::uint32_t initial_latch = 1;
  constexpr std::uint32_t ignored_bits = (1U << 7) | 2U;
  const std::array main{fixture::immediate(irptl, irq2_mask | ignored_bits),
                        fixture::immediate(irptl, 0),
                        std::uint64_t{0},
                        idle};
  const std::array handler{fixture::immediate(irptl, irq2_mask), rti};
  fixture::Program program(main);
  program.add_span(irq2.vector, handler);
  program.code.variants.front().interrupt_vectors = {irq2};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(base);
  auto registers = core.registers();
  registers.mode1 = interrupt_enable;
  registers.imask |= irq2_mask;
  registers.irptl = initial_latch;
  core.set_registers(registers);

  check(fixture::completed(core.run(1), 1, 1) &&
            core.registers().irptl == (initial_latch | irq2_mask) &&
            !core.interrupt_latched(irq2.source),
        "IRPTL readback or deferred software latch is wrong");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().irptl == initial_latch &&
            core.interrupt_latched(irq2.source) && core.interrupt_ready(irq2),
        "back-to-back IRPTL writes did not expose the earlier request");
  const auto pending_clear = core.save();
  check(fixture::completed(core.run(1), 1, 1) && !core.interrupt_latched(irq2.source),
        "IRPTL clear failed to age through the next clock");
  core.restore(pending_clear);
  core.latch_interrupt(irq2.source);
  core.latch_interrupt(p6.source);
  check(core.registers().irptl == (initial_latch | irq2_mask) &&
            core.interrupt_latched(p6.source) && !core.interrupt_ready(p6) &&
            fixture::completed(core.run(1), 1, 1) && core.interrupt_latched(irq2.source),
        "new owner event was masked or lost when the older software clear matured");
  core.restore(pending_clear);
  check(core.interrupt_latched(irq2.source), "snapshot lost the effective software request");
  core.interrupt(irq2);
  core.latch_interrupt(irq2.source);
  check(core.registers().irptl == initial_latch,
        "owner event re-latched a source already in service");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().irptl == initial_latch &&
            !core.interrupt_latched(irq2.source),
        "IRPTL re-latched a source already in service");
}

void irq_during_pc_stack_write() {
  constexpr unsigned pcstkp = 0x65;
  constexpr auto full = sharc::Registers::pc_stack_capacity;
  const std::array<std::uint64_t, 2> main{fixture::immediate(pcstkp, 1), 0};
  const std::array handler{rti};
  fixture::Program program(main);
  program.add_span(irq2.vector, handler);
  program.code.variants.front().interrupt_vectors = {irq2};
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  sharc::Registers initial;
  initial.pc = base;
  initial.pc_stack_pointer = full;
  initial.mode1 = interrupt_enable;
  initial.imask = irq2_mask;
  fixture::install(core, native, initial);
  check(!core.interrupt_ready(irq2) && fixture::completed(core.run(1), 1, 1) &&
            core.registers().pc_stack_pointer == full && core.interrupt_ready(irq2),
        "IRQ admission during PCSTKP latency used the old full stack");
  const auto pending = core.save();
  core.interrupt(irq2);
  const auto entered = core.state();
  check(entered.registers.pc_stack_pointer == 2 &&
            entered.registers.pc_stack[1] == (irq_tag | (base + 1)),
        "an interrupt during PCSTKP latency pushed on the wrong stack cell");
  core.restore(pending);
  core.interrupt(irq2);
  check(core.state() == entered && fixture::completed(core.run(1), 1, 4) &&
            core.registers().pc == base + 1 && core.registers().pc_stack_pointer == 1,
        "IRQ entry or RTI lost the pending pointer change after snapshot replay");
}

void nested_service(sharc::Core &core,
                    const sharc::NativeImage &native,
                    fixture::Program &program,
                    sharc::ExecutionMode mode) {
  check(fixture::completed(core.run_until(after_outer_entry + 1), 1, 1) &&
            core.interrupt_ready(irq2) && !core.interrupt_ready(p6),
        "higher priority IRQ did not become eligible after the first vector instruction");
  check(core.interrupt_masked(p6) && !core.interrupt_masked(irq2),
        "Interrupt priority masked the wrong source during nested service");
  auto registers = core.registers();
  const auto interrupted_mode = registers.mode1;
  registers.mode1 &= ~nesting_enable;
  core.set_registers(registers);
  check(!core.interrupt_ready(irq2) && core.interrupt_masked(irq2),
        "Disabled nesting did not mask the higher priority IRQ");
  registers.mode1 = interrupted_mode;
  core.set_registers(registers);
  const auto before_irq2 = core.save();
  core.interrupt(irq2);
  const auto entry = core.state();
  const auto &entered = entry.registers;
  check(entry.progress == sharc::Progress{.instructions = 4, .base_cycles = after_inner_entry} &&
            entered.emuclk == after_inner_entry && entered.pc == irq2.vector &&
            entered.pc_stack_pointer == 2 && entered.pc_stack[1] == (irq_tag | (p6.vector + 1)) &&
            entered.status_depth == 1 &&
            entered.status_stack[0] == sharc::StatusFrame{.mode1 = registers.mode1,
                                                          .astat_x = registers.pe[0].astat,
                                                          .astat_y = registers.pe[1].astat} &&
            entered.mode1 == (registers.mode1 & ~simd) && entered.imaskp == irq2_mask &&
            entered.lirptl == (p6_enable | p6_active) && (entered.irptl & irq2_mask) == 0,
        "nested IRQ2 did not capture its interrupt and status stacks");
  core.restore(before_irq2);
  core.interrupt(irq2);
  check(core.state() == entry, "interrupt entry differed across replay");
  const auto accepted = core.save();
  auto relatched = core.registers();
  relatched.irptl |= irq2_mask;
  relatched.lirptl |= p6_latch;
  core.set_registers(relatched);
  check(fixture::completed(core.run_until(after_inner_entry + 1), 1, 1) &&
            (core.registers().irptl & irq2_mask) == 0 && (core.registers().lirptl & p6_latch) == 0,
        "active nested interrupt sources were relatched during service");
  auto invalid = core.registers();
  const auto before_rti = core.save();
  invalid.status_depth = 0;
  core.set_registers(invalid);
  const auto failure = core.run(1);
  check(failure.has_fault && failure.fault.instruction == rti &&
            failure.progress == sharc::Progress{} && core.registers() == invalid,
        "RTI without its status frame consumed the return address or progress");
  core.restore(before_rti);
  check(fixture::completed(core.run_until(after_inner_return - 3), 1, 4), "IRQ2 RTI failed");
  auto returned = core.registers();
  check(returned.pc == p6.vector + 1 && returned.pc_stack_pointer == 1 &&
            returned.status_depth == 0 && (returned.pe[0].stky & status_empty) != 0 &&
            returned.mode1 == registers.mode1 && returned.pe[0].astat == registers.pe[0].astat &&
            returned.pe[1].astat == registers.pe[1].astat && returned.imaskp == 0 &&
            returned.lirptl == (p6_enable | p6_active) && returned.pe[0].data[0][6] == 7U << 8 &&
            returned.pe[1].data[0][6] == 0,
        "IRQ2 RTI failed to restore the outer service boundary or its numerical mode");
  sharc::Core replay(program.memory(), mode);
  (void)replay.install(native, fixture::Program::variant_id);
  replay.restore(accepted);
  check(fixture::completed(replay.run_until(after_inner_return), 2, 5) &&
            replay.state() == core.state(),
        "cross-Core replay lost the nested return continuation");
}

void irq_deadlines(sharc::ExecutionMode mode) {
  constexpr std::uint32_t pex_astat = 0x20000001U;
  constexpr std::uint32_t pey_astat = 0x40000001U;
  const std::array main{jump_db | (base + 4),
                        fixture::immediate(1, 3),
                        fixture::immediate(2, 4),
                        fixture::immediate(0, 99),
                        fixture::add(3, 1, 2),
                        idle,
                        fixture::immediate(4, 11)};
  const std::array high{fixture::add(6, 1, 2), rti};
  const std::array low{
      std::uint64_t{0}, rti_db, fixture::immediate(5, 5), fixture::immediate(7, 7)};
  fixture::Program program(main);
  program.add_span(irq2.vector, high);
  program.add_span(p6.vector, low);
  program.code.variants.front().interrupt_vectors = {irq2, p6};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(base);
  auto registers = core.registers();
  registers.imask |= irq2_mask;
  registers.irptl = irq2_mask;
  registers.lirptl = p6_enable | p6_latch;
  registers.pe[0].astat = pex_astat;
  registers.pe[1].astat = pey_astat;
  core.set_registers(registers);
  check(!core.interrupt_ready(irq2), "IRQ ignored its global mask");
  registers.mode1 = interrupt_enable | nesting_enable | simd;
  core.set_registers(registers);
  const sharc::InterruptRequest wrong{.source = irq2.source, .vector = p6.vector};
  check(!core.interrupt_ready(wrong), "IRQ with the wrong declared vector was eligible");
  fixture::throws<sharc::PreparationError>([&] { core.interrupt(wrong); },
                                           "undeclared IRQ route was accepted");
  for (const auto deadline : {1U, 2U}) {
    check(fixture::completed(core.run_until(deadline), 1, 1) && !core.interrupt_ready(p6),
          "IRQ became eligible inside a taken delayed jump");
    check(!core.interrupt_masked(p6), "A delayed jump was classified as a settled mask");
    fixture::throws<std::invalid_argument>([&] { core.interrupt(p6); },
                                           "delayed jump accepted an ineligible IRQ");
  }
  check(fixture::completed(core.run_until(3), 1, 2) && core.interrupt_ready(p6),
        "second delay slot did not complete before IRQ entry");
  core.interrupt(p6);
  check(core.registers().pc == p6.vector && core.registers().status_depth == 0 &&
            core.registers().pc_stack[0] == (irq_tag | (base + 4)) && !core.interrupt_ready(irq2) &&
            fixture::completed(core.run_until(after_outer_entry), 0, 0),
        "P6 vector entry charged the wrong time or allowed immediate nesting");
  nested_service(core, native, program, mode);

  check(fixture::completed(core.run_until(after_inner_return + 1), 1, 1) &&
            core.registers().pc_stack_pointer == 0 && core.registers().lirptl == p6_enable &&
            !core.interrupt_ready(irq2),
        "RTI (DB) did not clear the active source before the protected delay slots");
  registers = core.registers();
  registers.lirptl |= p6_latch;
  core.set_registers(registers);
  const auto delayed_return = core.save();
  check(fixture::completed(core.run_until(after_outer_return), 2, 3) &&
            core.registers().pc == base + 4 && core.registers().lirptl == (p6_enable | p6_latch),
        "RTI (DB) did not reach the interrupted continuation after its slots");
  const auto resumed = core.state();
  core.restore(delayed_return);
  check(fixture::completed(core.run_until(after_outer_return), 2, 3) && core.state() == resumed,
        "snapshot lost a pending delayed interrupt return");
  const auto sleeping = core.run_until(asleep + 1);
  registers = core.registers();
  check(fixture::completed(sleeping, 2, 2) &&
            sleeping.execution == sharc::ExecutionState::sleeping && registers.pc == base + 6 &&
            registers.pe[0].data[0][0] == 0 && registers.pe[0].data[0][3] == 7U << 8 &&
            registers.pe[0].data[0][5] == 5U << 8 && registers.pe[0].data[0][7] == 7U << 8 &&
            core.interrupt_ready(irq2),
        "ISR slots or resumed main program failed to reach a wakeable IDLE");
  core.interrupt(irq2);
  check(fixture::completed(core.run_until(asleep + 9), 2, 5) && core.registers().pc == base + 6 &&
            fixture::completed(core.run(1), 1, 1) &&
            core.registers().pe[0].data[0][4] == 11U << 8 &&
            (core.registers().pe[0].stky & pc_empty) != 0,
        "interrupt wake did not resume the main word following IDLE");
}

void irq_in_counted_loop(sharc::ExecutionMode mode) {
  constexpr unsigned length = 8;
  constexpr unsigned turns = 2;
  constexpr std::uint64_t counted_twice = 0x0c0002000000;
  constexpr std::uint64_t before_irq = 7;
  constexpr std::uint64_t event_cost = 9;
  constexpr std::uint64_t main_cycles = 1 + (length * turns) + 1;
  std::array<std::uint64_t, length + 2> main{};
  main[0] = counted_twice | length;
  main[length] = fixture::add(0, 0, 1);
  main.back() = idle;
  const std::array handler{fixture::immediate(2, 3), rti};
  fixture::Program program(main);
  program.add_span(irq2.vector, handler);
  program.code.variants.front().interrupt_vectors = {irq2};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(base);
  auto registers = core.registers();
  registers.mode1 = interrupt_enable;
  registers.imask |= irq2_mask;
  registers.pe[0].data[0][1] = 1U << 8;
  core.set_registers(registers);
  check(fixture::completed(core.run_until(before_irq), before_irq, before_irq) &&
            core.registers().pc == base + before_irq && core.registers().faddr == base + 3 &&
            core.registers().loop_counter_stack[0] == 1 && core.interrupt_ready(irq2),
        "IRQ fixture did not reach the already-sampled loop suffix");
  const auto interrupted = core.save();
  const auto before_entry = core.registers();
  core.interrupt(irq2);
  check(core.registers().pc_stack_pointer == 2 && core.registers().loop_counter_depth == 1 &&
            fixture::completed(core.run_until(before_irq + event_cost), 2, 5),
        "IRQ in a loop lost the underlying frames or ISR accounting");
  const auto returned = core.registers();
  check(returned.pc == before_entry.pc && returned.faddr == before_entry.faddr &&
            returned.daddr == before_entry.daddr && returned.pc_stack_pointer == 1 &&
            returned.loop_counter_stack == before_entry.loop_counter_stack &&
            returned.loop_address_stack == before_entry.loop_address_stack,
        "RTI changed the loop sample, PC, or prefetch continuation");
  const auto result = core.run_until(main_cycles + event_cost);
  const auto with_irq = core.registers();
  check(fixture::completed(result, main_cycles - before_irq, main_cycles - before_irq) &&
            result.execution == sharc::ExecutionState::sleeping &&
            with_irq.pe[0].data[0][0] == turns << 8 && with_irq.pe[0].data[0][2] == 3U << 8 &&
            with_irq.loop_counter_depth == 0 && with_irq.pc_stack_pointer == 0,
        "interrupted loop did not finish both iterations");
  core.restore(interrupted);
  check(fixture::completed(
            core.run_until(main_cycles), main_cycles - before_irq, main_cycles - before_irq) &&
            core.registers().pe[0].data[0][0] == with_irq.pe[0].data[0][0] &&
            core.registers().loop_counter_stack == with_irq.loop_counter_stack,
        "interrupt changed the loop outcome relative to plain continuation");
}

void irq_stack_limits() {
  const std::array main{std::uint64_t{0}};
  const std::array handler{rti};
  fixture::Program program(main);
  program.add_span(irq2.vector, handler);
  program.code.variants.front().interrupt_vectors = {irq2};
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(base);
  auto registers = core.registers();
  registers.mode1 = interrupt_enable;
  registers.imask |= irq2_mask;
  const auto full_status = static_cast<std::uint8_t>(registers.status_stack.size());
  const auto full_pc = static_cast<std::uint8_t>(sharc::Registers::pc_stack_capacity);
  for (const auto &full : {sharc::Registers{.pc_stack_pointer = full_pc},
                           sharc::Registers{.status_depth = full_status}}) {
    registers.pc_stack_pointer = full.pc_stack_pointer;
    registers.status_depth = full.status_depth;
    core.set_registers(registers);
    const auto before = core.state();
    check(!core.interrupt_ready(irq2), "IRQ accepted a full architectural stack");
    fixture::throws<std::invalid_argument>([&] { core.interrupt(irq2); },
                                           "IRQ wrote a full architectural stack");
    check(core.state() == before, "refused vector partially changed core state");
  }
  constexpr std::uint32_t stack_overflow_latch = 1U << 3;
  registers.pc_stack_pointer = full_pc - 2;
  registers.status_depth = full_status - 1;
  core.set_registers(registers);
  core.interrupt(irq2);
  auto entered = core.registers();
  check(entered.status_depth == full_status && entered.pc_stack_pointer == full_pc - 1 &&
            (entered.irptl & stack_overflow_latch) != 0,
        "valid vector lost the nearly-full PC stack latch");
  const auto saved = core.save();
  entered.pc_stack[entered.pc_stack_pointer - 1] &= ~irq_tag;
  core.set_registers(entered);
  const auto invalid = core.run(1);
  check(invalid.has_fault && invalid.fault.instruction == rti &&
            invalid.progress == sharc::Progress{} && core.registers() == entered,
        "untagged RTI popped a frame or changed progress");
  core.restore(saved);
  check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == base &&
            core.registers().pc_stack_pointer == registers.pc_stack_pointer &&
            core.registers().status_depth == registers.status_depth,
        "RTI near the stack limits failed to restore the prior depths");
}

void irq_conditional_return() {
  constexpr std::uint64_t rti_eq = 0x0b0000000000;
  constexpr std::uint64_t entry_clock = 4;
  const std::array main{std::uint64_t{0}};
  const std::array handler{rti_eq, fixture::add(0, 0, 0), rti_eq};
  fixture::Program program(main);
  program.add_span(irq2.vector, handler);
  program.code.variants.front().interrupt_vectors = {irq2};
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(base);
  auto registers = core.registers();
  registers.mode1 = interrupt_enable;
  registers.imask |= irq2_mask;
  core.set_registers(registers);
  core.interrupt(irq2);
  check(fixture::completed(core.run_until(entry_clock + 1), 1, 1) &&
            core.registers().pc == irq2.vector + 1 && core.registers().status_depth == 1 &&
            core.registers().pc_stack_pointer == 1 && core.registers().imaskp == irq2_mask,
        "false RTI consumed the interrupt frame");
  check(fixture::completed(core.run_until(entry_clock + 3), 2, 6) && core.registers().pc == base &&
            core.registers().status_depth == 0 && core.registers().pc_stack_pointer == 0 &&
            core.registers().imaskp == 0,
        "taken RTI failed to restore the frame after the compute interlock");
}

constexpr std::uint32_t visa_flag_handler = 0x120513;

void check_flag_return(sharc::Core &core,
                       sharc::InterruptRequest request,
                       std::uint32_t mode1,
                       bool pin_high) {
  constexpr std::uint32_t flag0_direction = 2;
  constexpr std::uint32_t flag0_level = 1;
  core.reset(base);
  auto initial = core.registers();
  initial.mode1 = mode1 | interrupt_enable;
  initial.imask = irq2_mask;
  initial.lirptl = p6_enable;
  initial.flags = flag0_direction | (pin_high ? flag0_level : 0U);
  initial.flag_latches = pin_high ? 0U : flag0_level;
  core.set_registers(initial);
  core.latch_interrupt(request.source);
  core.interrupt(request);
  const bool saves_status = request.source == irq2.source;
  const auto return_site = saves_status ? request.vector : visa_flag_handler;
  const auto fallthrough_width = saves_status ? 1U : 3U;
  if (!saves_status) {
    check(fixture::completed(core.run(1), 1, 4), "Interrupt handler did not enter VISA");
  }
  const auto before = core.save();
  check(core.registers().pc == return_site, "Interrupt did not reach the first FLAG RTI");
  if (!pin_high) {
    check(fixture::completed(core.run(1), 1, 1) &&
              core.registers().pc == return_site + fallthrough_width &&
              core.registers().pc_stack_pointer == 1 &&
              core.registers().status_depth == static_cast<unsigned>(saves_status) &&
              (saves_status ? core.registers().imaskp == irq2_mask
                            : core.registers().lirptl == (p6_enable | p6_active)),
          "Untaken FLAG RTI lost its width, saved stack, or in-service source");
  }
  const auto taken = core.save();
  check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == base &&
            core.state().instruction_set == sharc::InstructionSet::isa &&
            core.registers().pc_stack_pointer == 0 && core.registers().status_depth == 0 &&
            core.registers().mode1 == initial.mode1 && core.registers().imaskp == 0 &&
            core.registers().lirptl == p6_enable && core.registers().flags == initial.flags,
        "Taken FLAG RTI did not restore the interrupted context and finish the source");
  const auto returned = core.state();
  core.restore(taken);
  check(fixture::completed(core.run(1), 1, 4) && core.state() == returned,
        "Taken FLAG RTI changed across snapshot restore");
  core.restore(before);
  const auto instructions = pin_high ? 1U : 2U;
  check(fixture::completed(core.run(instructions), instructions, pin_high ? 4U : 5U) &&
            core.state() == returned,
        "FLAG RTI changed across grouped and stepped instructions");
}

void irq_flag_return(sharc::ExecutionMode mode) {
  constexpr std::uint64_t rti_flag0 = 0x0b1200000000;
  constexpr std::uint64_t rti_not_flag0 = 0x0b3200000000;
  constexpr std::uint64_t jump_to_visa = 0x063e00000000 | visa_flag_handler;
  constexpr std::array<std::uint16_t, 4> visa_returns{0x0b12, 0, 0, 0x0bb2};
  fixture::Program program(std::array{std::uint64_t{0}});
  program.add_span(irq2.vector, std::array{rti_flag0, rti_not_flag0});
  program.add_span(p6.vector, std::array{jump_to_visa});
  fixture::add_visa_code(program, visa_flag_handler, visa_returns);
  program.code.variants.front().interrupt_vectors = {irq2, p6};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  for (const auto mode1 : {0U, simd}) {
    for (const bool pin_high : {false, true}) {
      check_flag_return(core, irq2, mode1, pin_high);
      check_flag_return(core, p6, mode1, pin_high);
    }
  }
}

enum class DelayedIrqEncoding : std::uint8_t { classic, visa_full, visa_compact };

constexpr std::uint32_t visa_interrupted_pc = 0x120100;
constexpr std::uint16_t delay_slot_marker = 0x1234;

struct DelayedIrqFixture {
  sharc::InstructionSet foreground_set{};
  std::uint32_t foreground_pc{}, handler_pc{}, first_slot{}, second_slot{}, fallthrough{};
  bool visa{};
};

void enter_delayed_flag_irq(sharc::Core &core,
                            const DelayedIrqFixture &layout,
                            sharc::InterruptRequest request,
                            bool pin_high) {
  constexpr std::uint32_t direction = 2;
  constexpr std::uint32_t level = 1;
  core.reset(layout.foreground_pc, layout.foreground_set);
  auto initial = core.registers();
  initial.mode1 = interrupt_enable | simd;
  initial.imask = irq2_mask;
  initial.lirptl = p6_enable;
  initial.flags = direction | (pin_high ? level : 0U);
  initial.flag_latches = pin_high ? 0U : level;
  initial.pe[0].data[0][3] = 0;
  core.set_registers(initial);
  core.latch_interrupt(request.source);
  core.interrupt(request);
  if (layout.visa) {
    check(fixture::completed(core.run(1), 1, 4), "IRQ vector did not enter the VISA handler");
  }
}

void check_delayed_flag_irq(sharc::Core &core,
                            const DelayedIrqFixture &layout,
                            std::uint64_t encoded_return) {
  constexpr std::uint64_t marker_raw = std::uint64_t{delay_slot_marker} << 8;
  enter_delayed_flag_irq(core, layout, p6, false);
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == layout.first_slot &&
            core.registers().pc_stack_pointer == 1 &&
            core.registers().lirptl == (p6_enable | p6_active),
        "False delayed RTI changed the active interrupt frame");
  check(fixture::completed(core.run(2), 2, 2) && core.registers().pc == layout.fallthrough &&
            core.registers().pe[0].data[0][3] == marker_raw,
        "Untaken RTI did not execute its following instructions sequentially");
  check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == layout.foreground_pc,
        "Immediate fallback did not return after the untaken delayed instruction");

  enter_delayed_flag_irq(core, layout, p6, true);
  const auto issued = core.save();
  check(core.registers().pc == layout.handler_pc && fixture::completed(core.run(1), 1, 1) &&
            core.registers().pc == layout.first_slot && core.registers().pc_stack_pointer == 0 &&
            core.registers().lirptl == p6_enable && core.registers().pe[0].data[0][3] == 0,
        "Taken delayed RTI did not commit only its own return effects");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == layout.second_slot &&
            core.registers().pe[0].data[0][3] == 0,
        "Delayed RTI did not advance from the first to the second slot");
  const auto slot = core.save();
  check(fixture::completed(core.run(1), 1, 2) && core.registers().pc == layout.foreground_pc &&
            core.state().instruction_set == layout.foreground_set &&
            core.registers().pe[0].data[0][3] == marker_raw,
        "Delayed RTI missed a slot effect or the saved instruction set");
  const auto returned = core.state();
  core.restore(slot);
  check(fixture::completed(core.run(1), 1, 2) && core.state() == returned,
        "Delayed RTI changed across a second-slot snapshot");
  core.restore(issued);
  check(fixture::completed(core.run(3), 3, 4) && core.state() == returned,
        "Delayed RTI changed across grouped and stepped execution");

  enter_delayed_flag_irq(core, layout, irq2, true);
  const auto prohibited = core.registers();
  const auto fault = core.run(1);
  check(prohibited.status_depth == 1 && fault.has_fault &&
            fault.fault.instruction == encoded_return && fault.progress == sharc::Progress{} &&
            core.registers() == prohibited,
        "Delayed RTI from an automatic status frame published a partial return");
}

void irq_delayed_flag_return(sharc::ExecutionMode mode, DelayedIrqEncoding encoding) {
  constexpr std::uint64_t classic_return = 0x0b1204000000;
  constexpr std::uint64_t compact_return = 0x0bd200000000;
  constexpr std::uint16_t compact_nop = 0x0001;
  constexpr std::uint16_t compact_rti = 0x0bbe;
  constexpr std::uint16_t compact_slot_immediate = 0x0f83;
  constexpr std::uint64_t jump_to_visa = 0x063e00000000 | visa_flag_handler;
  fixture::Program program(std::array{std::uint64_t{0}});
  const bool visa = encoding != DelayedIrqEncoding::classic;
  const bool compact = encoding == DelayedIrqEncoding::visa_compact;
  const auto handler_pc = visa ? visa_flag_handler : p6.vector;
  const auto first_slot = handler_pc + (encoding == DelayedIrqEncoding::visa_full ? 3U : 1U);
  if (visa) {
    program.add_span(p6.vector, std::array{jump_to_visa});
    program.add_span(irq2.vector, std::array{jump_to_visa});
    sharc::CodeSpan body;
    fixture::append(body,
                    compact ? compact_return : classic_return,
                    compact ? fixture::Width::short_word : fixture::Width::full_word);
    body.parcels.insert(body.parcels.end(),
                        {compact_nop, compact_slot_immediate, delay_slot_marker, compact_rti});
    fixture::add_visa_code(program, handler_pc, body.parcels);
  } else {
    const std::array words{
        classic_return, std::uint64_t{0}, fixture::immediate(3, delay_slot_marker), rti};
    program.add_span(p6.vector, words);
    program.add_span(irq2.vector, words);
    fixture::add_visa_code(program, visa_interrupted_pc, std::array{compact_nop});
    program.code.variants.front().entries.push_back(visa_interrupted_pc);
  }
  program.code.variants.front().interrupt_vectors = {p6, irq2};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  check_delayed_flag_irq(
      core,
      {.foreground_set = visa ? sharc::InstructionSet::isa : sharc::InstructionSet::visa,
       .foreground_pc = visa ? base : visa_interrupted_pc,
       .handler_pc = handler_pc,
       .first_slot = first_slot,
       .second_slot = first_slot + 1,
       .fallthrough = first_slot + (visa ? 3U : 2U),
       .visa = visa},
      compact ? compact_return : classic_return);
}

void irq_parallel_return(sharc::InterruptRequest request,
                         bool slots,
                         const fixture::ReturnCompute &arith) {
  constexpr std::uint64_t conditional_rti = 0x0b0000000000;
  constexpr std::uint64_t delay_modifier = std::uint64_t{1} << 26;
  const std::array main{std::uint64_t{0}};
  const std::array handler{conditional_rti | arith.predicate | arith.compute |
                               (slots ? delay_modifier : 0),
                           std::uint64_t{0},
                           std::uint64_t{0}};
  fixture::Program program(main);
  program.add_span(request.vector, handler);
  program.code.variants.front().interrupt_vectors = {request};
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  sharc::Registers initial;
  initial.pc = base;
  initial.mode1 = interrupt_enable;
  initial.imask = irq2_mask;
  initial.irptl = irq2_mask;
  initial.lirptl = p6_enable | p6_latch;
  initial.pe[0].astat = arith.flag;
  std::ranges::copy(arith.input, initial.pe[0].data[0].begin());
  fixture::install(core, native, initial);
  core.interrupt(request);
  const auto entered = core.save();
  auto untagged = core.registers();
  untagged.pc_stack[untagged.pc_stack_pointer - 1] &= ~irq_tag;
  core.set_registers(untagged);
  const auto refusal = core.run(1);
  check(refusal.has_fault && refusal.progress == sharc::Progress{} && core.registers() == untagged,
        "an invalid interrupt frame published parallel arithmetic");
  core.restore(entered);
  check(fixture::completed(core.run(1), 1, slots ? 1 : 4) &&
            core.registers().pe[0].data[0][0] == arith.result &&
            core.registers().pe[0].data[0][3] == arith.difference &&
            core.registers().pc_stack_pointer == 0,
        "RTI did not commit its parallel arithmetic and stack pop together");
  const auto returned = core.state();
  core.restore(entered);
  check(fixture::completed(core.run(1), 1, slots ? 1 : 4) && core.state() == returned,
        "parallel RTI did not reproduce its arithmetic and interrupt state");
  if (slots) {
    check(core.registers().pc == request.vector + 1 && fixture::completed(core.run(2), 2, 3),
          "parallel RTI did not retire both delay slots");
  }
  const auto expected_flags = request.source == irq2.source ? arith.flag : 0;
  const auto restored = core.registers();
  check(restored.pc == base && restored.status_depth == 0 &&
            (restored.pe[0].astat & arith.flag) == expected_flags &&
            !core.interrupt_latched(request.source),
        "parallel RTI corrupted the original continuation, ASTAT or source latch");
}

void irq_shadow_after_do() {
  constexpr std::uint64_t counted_seven_times = 0x0c0007000000;
  const std::array handler{rti};
  for (const unsigned length : {1U, 2U, 3U, 4U}) {
    std::array<std::uint64_t, 6> main{};
    main[0] = counted_seven_times | length;
    fixture::Program program(main);
    program.add_span(irq2.vector, handler);
    program.code.variants.front().interrupt_vectors = {irq2};
    const auto native = sharc::Core::compile(program.code);
    sharc::Core core(program.memory());
    (void)core.install(native, fixture::Program::variant_id);
    core.reset(base);
    auto registers = core.registers();
    registers.mode1 = interrupt_enable;
    registers.imask |= irq2_mask;
    core.set_registers(registers);
    check(core.interrupt_ready(irq2) && fixture::completed(core.run_until(1), 1, 1) &&
              core.interrupt_ready(irq2) == (length == 3),
          "counted DO startup applied the wrong interrupt shadow");
    const auto setup = core.save();
    check(!core.run(1).has_fault && core.interrupt_ready(irq2),
          "counted DO startup shadow outlived the first body boundary");
    core.restore(setup);
    check(core.interrupt_ready(irq2) == (length == 3),
          "snapshot lost its short loop startup shadow");
  }
}

void irq_shadow_after_short_count_expires() {
  struct Loop {
    unsigned length, count;
    std::uint64_t first_sample_boundary, eligible;
  };

  // Programming Reference Tables 4-17, 4-23 and 4-25. DO retires at cycle one.
  constexpr std::array rows{
      Loop{.length = 1, .count = 5, .first_sample_boundary = 3, .eligible = 6},
      Loop{.length = 2, .count = 2, .first_sample_boundary = 3, .eligible = 5},
      Loop{.length = 3, .count = 2, .first_sample_boundary = 2, .eligible = 5}};
  constexpr std::uint64_t do_immediate = 0x0c0000000000;
  constexpr unsigned count_shift = 24;
  const std::array handler{rti};
  for (const auto &row : rows) {
    std::array<std::uint64_t, 8> main{};
    main[0] = do_immediate | (std::uint64_t{row.count} << count_shift) | row.length;
    fixture::Program program(main);
    program.add_span(irq2.vector, handler);
    program.code.variants.front().interrupt_vectors = {irq2};
    const auto native = sharc::Core::compile(program.code);
    sharc::Core core(program.memory());
    (void)core.install(native, fixture::Program::variant_id);
    core.reset(base);
    auto registers = core.registers();
    registers.mode1 = interrupt_enable;
    registers.imask |= irq2_mask;
    core.set_registers(registers);
    check(!core.run_until(row.first_sample_boundary).has_fault &&
              core.state().progress.base_cycles == row.first_sample_boundary &&
              !core.interrupt_ready(irq2),
          "short counted loop did not defer vector entry when its counter expired");
    const auto expires = core.save();
    check(!core.run_until(row.eligible - 1).has_fault && !core.interrupt_ready(irq2) &&
              !core.run_until(row.eligible).has_fault && core.interrupt_ready(irq2),
          "counter expiry shadow did not cover its documented three following clocks");
    const auto eligible = core.state();
    core.restore(expires);
    check(!core.interrupt_ready(irq2) && !core.run_until(row.eligible).has_fault &&
              core.interrupt_ready(irq2) && core.state() == eligible,
          "snapshot or different run grants changed the counter expiry shadow");
  }
}

void irq_shadow_after_arithmetic_abort(sharc::ExecutionMode mode) {
  struct Loop {
    unsigned length;
    std::uint64_t before_sample, sampled, last_deferred, next_boundary;
    bool starts_zero;
  };

  // Short-loop sampling (4-58) and the six-word loop in Table 4-15.
  // A deadline inside the final refill returns at the next retirement boundary.
  constexpr std::array rows{Loop{.length = 1,
                                 .before_sample = 1,
                                 .sampled = 3,
                                 .last_deferred = 4,
                                 .next_boundary = 5,
                                 .starts_zero = true},
                            Loop{.length = 1,
                                 .before_sample = 1,
                                 .sampled = 3,
                                 .last_deferred = 5,
                                 .next_boundary = 8,
                                 .starts_zero = false},
                            Loop{.length = 2,
                                 .before_sample = 3,
                                 .sampled = 4,
                                 .last_deferred = 5,
                                 .next_boundary = 8,
                                 .starts_zero = true},
                            Loop{.length = 3,
                                 .before_sample = 4,
                                 .sampled = 5,
                                 .last_deferred = 7,
                                 .next_boundary = 8,
                                 .starts_zero = false},
                            Loop{.length = 6,
                                 .before_sample = 4,
                                 .sampled = 5,
                                 .last_deferred = 6,
                                 .next_boundary = 9,
                                 .starts_zero = true}};
  constexpr std::uint64_t do_eq = 0x0e0000000000;
  const std::array handler{rti};
  for (const auto &row : rows) {
    std::array<std::uint64_t, 9> main{};
    main[0] = do_eq | row.length;
    if (!row.starts_zero) { main[row.length] = fixture::add(0, 2, 2); }
    fixture::Program program(main);
    program.add_span(irq2.vector, handler);
    program.code.variants.front().interrupt_vectors = {irq2};
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    core.reset(base);
    auto registers = core.registers();
    registers.mode1 = interrupt_enable;
    registers.imask |= irq2_mask;
    if (row.starts_zero) { registers.pe[0].astat = 1; }
    core.set_registers(registers);
    check(!core.run_until(row.before_sample).has_fault && core.interrupt_ready(irq2),
          "arithmetic loop deferred an IRQ before its termination sample");
    const auto before = core.save();
    check(!core.run_until(row.sampled).has_fault &&
              core.state().progress.base_cycles == row.sampled && !core.interrupt_ready(irq2),
          "arithmetic abort failed to inhibit interrupt service");
    const auto abort = core.save();
    check(!core.run_until(row.last_deferred).has_fault && !core.interrupt_ready(irq2),
          "arithmetic abort released interrupt service early");
    const auto deferred = core.state();
    core.restore(before);
    check(!core.run_until(row.last_deferred).has_fault && !core.interrupt_ready(irq2) &&
              core.state() == deferred,
          "whole-turn admission moved the arithmetic interrupt boundary");
    core.restore(abort);
    check(!core.run_until(row.next_boundary).has_fault &&
              core.state().progress.base_cycles == row.next_boundary && core.interrupt_ready(irq2),
          "arithmetic abort kept interrupts masked past the retirement boundary");
  }
}

void irq_shadow_after_nested_refill() {
  constexpr std::uint64_t do_eq = 0x0e0000000000;
  constexpr std::uint64_t child_entered = 3;
  constexpr std::uint64_t child_sampled = 6;
  constexpr std::uint64_t shared_refill = 10;
  constexpr std::uint64_t parent_refilled = 14;
  std::array<std::uint64_t, 11> main{};
  main[0] = do_eq | 9;
  main[2] = do_eq | 5;
  main[3] = fixture::add(0, 0, 0);
  main[6] = fixture::add(2, 1, 1);
  main[7] = fixture::add(3, 4, 4);
  const std::array handler{rti};
  fixture::Program program(main);
  program.add_span(irq2.vector, handler);
  program.code.variants.front().interrupt_vectors = {irq2};
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(base);
  auto registers = core.registers();
  registers.mode1 = interrupt_enable;
  registers.imask |= irq2_mask;
  registers.pe[0].data[0][1] = 1U << 8;
  core.set_registers(registers);
  check(fixture::completed(core.run_until(child_entered), 3, 3) && core.interrupt_ready(irq2),
        "nested arithmetic loops blocked an IRQ before the first sample");
  const auto before = core.save();
  check(fixture::completed(core.run_until(child_sampled), 3, 3) && !core.interrupt_ready(irq2) &&
            fixture::completed(core.run_until(shared_refill), 2, 4) &&
            !core.interrupt_ready(irq2) && core.registers().loop_address_depth == 0,
        "parent sample did not renew the child's shadow on the final refill clock");
  const auto both_popped = core.state();
  core.restore(before);
  check(fixture::completed(core.run_until(shared_refill), 5, 7) && core.state() == both_popped &&
            !core.interrupt_ready(irq2),
        "whole-turn refill lost the parent's interrupt shadow");
  check(fixture::completed(core.run_until(shared_refill + 1), 1, 1) &&
            !core.interrupt_ready(irq2) &&
            fixture::completed(core.run_until(parent_refilled), 1, 3) && core.interrupt_ready(irq2),
        "parent's interrupt shadow did not expire after its tail");
}

void irq_shadow_after_call_refill() {
  constexpr std::uint64_t do_eq = 0x0e0000000000;
  constexpr std::uint64_t call = 0x06be00000000;
  constexpr std::uint64_t rts_lr = 0x0a3e01000000;
  constexpr auto subroutine = base + 0x20;
  constexpr std::uint64_t before_return = 9;
  constexpr std::uint64_t returned = 13;
  constexpr std::uint64_t refilled = 17;
  std::array<std::uint64_t, 8> main{};
  main[0] = do_eq | 6;
  main[4] = call | subroutine;
  const std::array helper{fixture::add(0, 0, 0), rts_lr};
  const std::array handler{rti};
  fixture::Program program(main);
  program.add_span(subroutine, helper);
  program.add_span(irq2.vector, handler);
  program.code.variants.front().interrupt_vectors = {irq2};
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(base);
  auto registers = core.registers();
  registers.mode1 = interrupt_enable;
  registers.imask |= irq2_mask;
  core.set_registers(registers);
  check(fixture::completed(core.run_until(before_return), 6, 9) &&
            core.registers().pc == subroutine + 1 && core.interrupt_ready(irq2),
        "condition-word CALL sampled before returning to the loop");
  const auto in_callee = core.save();
  check(fixture::completed(core.run_until(returned), 1, 4) && core.registers().pc == base + 5 &&
            core.registers().loop_address_depth == 0 && !core.interrupt_ready(irq2),
        "CALL return fill did not start the arithmetic interrupt shadow");
  check(fixture::completed(core.run_until(returned + 1), 1, 1) && !core.interrupt_ready(irq2) &&
            fixture::completed(core.run_until(refilled), 1, 3) && core.interrupt_ready(irq2),
        "CALL return shadow released outside the final refill boundary");
  const auto end = core.state();
  core.restore(in_callee);
  check(fixture::completed(core.run_until(refilled), 3, 8) && core.state() == end &&
            core.interrupt_ready(irq2),
        "CALL return interrupt shadow differed after snapshot replay");
}
} // namespace

int main() {
  return fixture::run_test([] {
    for (const auto mode : fixture::numeric_modes) {
      irq_mode_bit_write(mode);
      irq_mode_mask_write(mode);
      irq_parallel_control_move(mode);
      irq_mode_mask_load(mode);
      irq_primary_control_load(mode);
      software_status_stack(mode);
      irq_control_bits(mode);
      irq_mask_write(mode);
      lirptl_mask_write(mode);
      lirptl_value_write(mode, false);
      lirptl_value_write(mode, true);
      lirptl_parallel_alu(mode);
      lirptl_memory_load(mode, false);
      lirptl_memory_load(mode, true);
      lirptl_indexed_dm(mode, false);
      lirptl_indexed_dm(mode, true);
      lirptl_indexed_parallel_compute(mode);
      lirptl_indexed_register_shifts(mode);
      lirptl_latch_write(mode);
      irq_latch_write(mode);
      irq_deadlines(mode);
      irq_in_counted_loop(mode);
      irq_flag_return(mode);
      for (const auto encoding : {DelayedIrqEncoding::classic,
                                  DelayedIrqEncoding::visa_full,
                                  DelayedIrqEncoding::visa_compact}) {
        irq_delayed_flag_return(mode, encoding);
      }
      irq_shadow_after_arithmetic_abort(mode);
    }
    irq_stack_limits();
    irq_during_pc_stack_write();
    irq_conditional_return();
    for (const auto &arith : fixture::return_computations) {
      irq_parallel_return(irq2, false, arith);
      irq_parallel_return(p6, false, arith);
      irq_parallel_return(p6, true, arith);
    }
    irq_shadow_after_do();
    irq_shadow_after_short_count_expires();
    irq_shadow_after_nested_refill();
    irq_shadow_after_call_refill();
  });
}
