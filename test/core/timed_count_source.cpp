// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <optional>
#include <sharc/core.hpp>
#include <sharc/memory.hpp>
#include <span>
#include <stdexcept>
#include <string_view>

namespace {
using fixture::check;
using fixture::completed;

constexpr std::uint32_t isa_entry = fixture::code_address;
constexpr std::uint32_t visa_entry = 0x120c00;
constexpr std::uint32_t body_instructions = 5;
constexpr std::uint32_t visa_units = 3;
constexpr std::uint64_t raw_one = 1U << 8;
constexpr std::uint32_t lcntr = 3;
constexpr std::uint32_t tperiod = 4;
constexpr std::uint32_t tcount = 5;
constexpr std::uint32_t px1 = 6;
constexpr std::uint32_t px2 = 2;

struct Fixture {
  std::optional<unsigned> register_code;
  std::uint32_t count;
};

// Programming Reference 2.4, Type 12a, Type 13a and Table 10-2.
constexpr std::array cases{Fixture{.register_code = std::nullopt, .count = lcntr},
                           Fixture{.register_code = 0x68, .count = lcntr},
                           Fixture{.register_code = 0x6e, .count = tperiod},
                           Fixture{.register_code = 0x6f, .count = tcount},
                           Fixture{.register_code = 0x6c, .count = px1},
                           Fixture{.register_code = 0x6d, .count = px2}};

constexpr auto instructions(Fixture input, std::uint32_t units) {
  constexpr std::uint64_t register_count = 0x0d0000000000;
  constexpr std::uint64_t do_until_lce = 0x0e1e00000000;
  constexpr unsigned source_shift = 32;
  const auto operation =
      input.register_code ? register_count | (std::uint64_t{*input.register_code} << source_shift)
                          : do_until_lce;
  const auto setup = operation | (std::uint64_t{body_instructions} * units);
  return std::array<std::uint64_t, body_instructions + 2>{setup, fixture::add(0, 0, 1)};
}

struct Entry {
  sharc::InstructionSet format;
  std::uint32_t address;
  std::uint32_t units;

  [[nodiscard]] std::uint32_t end() const { return address + (body_instructions * units); }
};

constexpr std::array entries{
    Entry{.format = sharc::InstructionSet::isa, .address = isa_entry, .units = 1},
    Entry{.format = sharc::InstructionSet::visa, .address = visa_entry, .units = visa_units}};

void seed(sharc::Core &core, const sharc::NativeImage &image, Entry entry, bool running_timer) {
  (void)core.install(image, fixture::Program::variant_id);
  core.reset(entry.address, entry.format);
  auto registers = core.registers();
  registers.lcntr = lcntr;
  registers.tperiod = tperiod;
  registers.tcount = tcount;
  constexpr unsigned px_high_shift = 32;
  registers.px = (std::uint64_t{px2} << px_high_shift) | px1;
  registers.pe[0].data[0][1] = raw_one;
  constexpr std::uint32_t timer_enable = 1U << 5;
  if (running_timer) { registers.mode2 |= timer_enable; }
  core.set_registers(registers);
}

void check_setup(const sharc::Registers &registers, Entry entry, std::uint32_t count) {
  constexpr std::uint32_t counted_loop = 0xef000000;
  const auto head = entry.address + entry.units;
  check(registers.pc == head && registers.lcntr == count && registers.loop_address_depth == 1 &&
            registers.loop_counter_depth == 1 && registers.pc_stack_pointer == 1 &&
            registers.loop_address_stack[0] == (counted_loop | entry.end()) &&
            registers.loop_counter_stack[0] == count && registers.pc_stack[0] == head,
        "The counted setup did not capture the source value in both loop counters");
}

void idle_timer_case(fixture::Program &program,
                     const sharc::NativeImage &image,
                     sharc::ExecutionMode mode,
                     Entry entry,
                     std::uint32_t count) {
  sharc::Core core(program.memory(), mode);
  seed(core, image, entry, false);
  const auto initial_px = core.registers().px;
  check(completed(core.run(1), 1, 1), "The counted setup did not retire in one clock");
  check_setup(core.registers(), entry, count);
  const auto saved = core.save();
  const auto body = body_instructions * count;
  const auto result = core.run_until(1 + body);
  check(completed(result, body, body), "The counted body reached the wrong cycle boundary");
  const auto final = core.registers();
  check(final.pc == entry.end() + entry.units && final.lcntr == count && final.tperiod == tperiod &&
            final.tcount == tcount && final.px == initial_px && final.pc_stack_pointer == 0 &&
            final.loop_address_depth == 0 && final.loop_counter_depth == 0 &&
            final.pe[0].data[0][0] == count * raw_one,
        "The source changed, the loop frames leaked or the iteration count differed");
  sharc::Core replay(program.memory(), mode);
  (void)replay.install(image, fixture::Program::variant_id);
  replay.restore(saved);
  check(completed(replay.run(body), body, body) && replay.state() == core.state(),
        "Restoring the sampled loop counters changed the counted execution");
}

void active_timer_case(fixture::Program &program,
                       const sharc::NativeImage &image,
                       sharc::ExecutionMode mode,
                       Entry entry) {
  sharc::Core core(program.memory(), mode);
  seed(core, image, entry, true);
  constexpr unsigned quiet_edges = 2;
  core.clock_core_timer(quiet_edges);
  const auto before = tcount - quiet_edges;
  check(core.registers().tcount == before, "Owner timer clocks did not advance before the setup");
  check(completed(core.run(1), 1, 1), "The active timer prevented the setup from retiring");
  check_setup(core.registers(), entry, before);
  check(core.registers().tcount == before - 1,
        "The count setup did not sample TCOUNT before its own retiring edge");
}

void wide_period_case(fixture::Program &program,
                      const sharc::NativeImage &image,
                      sharc::ExecutionMode mode,
                      Entry entry) {
  constexpr unsigned wide_count = 0x12340026;
  sharc::Core core(program.memory(), mode);
  seed(core, image, entry, false);
  auto registers = core.registers();
  registers.tperiod = wide_count;
  core.set_registers(registers);
  check(completed(core.run_until(1), 1, 1),
        "The wide counter source did not reach its setup boundary");
  check_setup(core.registers(), entry, wide_count);
}

fixture::Program count_program(Fixture input) {
  fixture::Program program(instructions(input, 1));
  sharc::CodeSpan visa;
  for (auto word : instructions(input, visa_units)) { fixture::append(visa, word); }
  fixture::add_visa_code(program, visa_entry, visa.parcels);
  program.code.variants.front().entries.push_back(visa_entry);
  return program;
}

void run(Fixture input, sharc::ExecutionMode mode, bool prepare_only) {
  auto program = count_program(input);
  const auto image = fixture::compile(program.code, mode);
  if (prepare_only) { return; }
  for (auto entry : entries) {
    idle_timer_case(program, image, mode, entry, input.count);
    constexpr unsigned timer_period_register = 0x6e;
    constexpr unsigned timer_count_register = 0x6f;
    if (input.register_code == timer_period_register) {
      wide_period_case(program, image, mode, entry);
    }
    if (input.register_code == timer_count_register) {
      active_timer_case(program, image, mode, entry);
    }
  }
}

constexpr std::uint32_t mode1_count = 1U << 15; // TRUNC.
constexpr std::uint32_t mode2_count = 1U << 2;  // IRQ2E.
constexpr std::uint32_t mode_mask_count = 1U << 21;

void verify_mode_count(fixture::Program &program,
                       const sharc::NativeImage &image,
                       sharc::ExecutionMode mode,
                       Entry entry,
                       std::uint32_t count) {
  sharc::Core core(program.memory(), mode);
  seed(core, image, entry, false);
  auto registers = core.registers();
  registers.mode1 = mode1_count;
  registers.mode2 = mode2_count;
  registers.mmask = mode_mask_count;
  core.set_registers(registers);
  check(completed(core.run_until(1), 1, 1), "The mode-sourced DO did not retire at its deadline");
  check_setup(core.registers(), entry, count);
  const auto entered = core.save();
  check(completed(core.run(1), 1, 1), "The first DO body instruction did not retire");
  const auto after = core.state();
  check(after.registers.pe[0].data[0][0] == raw_one && after.registers.mode1 == mode1_count &&
            after.registers.mode2 == mode2_count && after.registers.mmask == mode_mask_count,
        "The control registers or first counted body result changed");
  // With five body instructions, the endpoint reaches Fetch1 on the first issue.
  check(after.registers.loop_counter_stack[0] == count - 1 && after.registers.lcntr == count,
        "The control-count loop lost its first Fetch1 decrement");
  core.restore(entered);
  check(completed(core.run_until(2), 1, 1) && core.state() == after,
        "Restoring the mode-sourced DO lost its already sampled count");
}

void mode_count_sources(sharc::ExecutionMode mode, bool prepare_only) {
  // Programming Reference 2.4, Type 12a and Table 10-2.
  constexpr std::array controls{Fixture{.register_code = 0x72, .count = mode1_count},
                                Fixture{.register_code = 0x73, .count = mode_mask_count},
                                Fixture{.register_code = 0x74, .count = mode2_count}};
  for (const auto input : controls) {
    auto program = count_program(input);
    const auto image = fixture::compile(program.code, mode);
    if (prepare_only) { continue; }
    for (auto entry : entries) { verify_mode_count(program, image, mode, entry, input.count); }
  }
}

void verify_clock_count(fixture::Program &program,
                        const sharc::NativeImage &image,
                        sharc::ExecutionMode mode,
                        Entry entry,
                        std::uint32_t count) {
  constexpr std::uint64_t rollover = 0x0000000800000000ULL;
  sharc::Core core(program.memory(), mode);
  seed(core, image, entry, false);
  auto registers = core.registers();
  registers.emuclk = rollover - 1;
  core.set_registers(registers);
  const auto initial = core.save();
  check(completed(core.run_until(1), 1, 1), "The clock-sourced DO lost its issue boundary");
  check_setup(core.registers(), entry, count);
  check(core.registers().emuclk == rollover, "The DO retiring clock lost the EMUCLK2 carry");
  const auto entered = core.save();
  check(completed(core.run(1), 1, 1), "The first body instruction missed the clock after rollover");
  const auto after = core.state();
  check(after.registers.emuclk == rollover + 1 && after.registers.lcntr == count &&
            after.registers.loop_counter_stack[0] == count - 1 &&
            after.registers.pe[0].data[0][0] == raw_one,
        "The body resampled the clock count instead of decrementing the saved loop counter");
  core.restore(entered);
  check(completed(core.run_until(2), 1, 1) && core.state() == after,
        "Restoring across EMUCLK rollover changed the sampled loop count");
  core.restore(initial);
  check(completed(core.run_until(2), 2, 2) && core.state() == after,
        "Grouping the DO and its first body instruction changed the clock sample");
}

void clock_count_sources(sharc::ExecutionMode mode, bool prepare_only) {
  // Programming Reference 2.4, Type 12a, Table 10-2 and Emulation Counter Registers.
  constexpr std::array clocks{Fixture{.register_code = 0x69, .count = 0xffffffffU},
                              Fixture{.register_code = 0x6a, .count = 7}};
  for (const auto clock : clocks) {
    auto program = count_program(clock);
    const auto image = fixture::compile(program.code, mode);
    if (prepare_only) { continue; }
    for (auto entry : entries) { verify_clock_count(program, image, mode, entry, clock.count); }
  }
}

constexpr std::uint32_t nested_setup = 0x120d00;

fixture::Program nested_visa_program(bool overlapping) {
  constexpr std::uint64_t do_two = 0x0c0002000000;
  constexpr std::uint64_t do_tcount = 0x0d6f00000006;
  constexpr unsigned separated_end = 31;
  constexpr unsigned overlapping_end = 24;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t compact_immediate = 0x0f88002a0000;
  constexpr unsigned post_loop_words = 7;
  sharc::CodeSpan visa;
  fixture::append(visa, do_two | (overlapping ? overlapping_end : separated_end));
  fixture::append(visa, do_tcount);
  fixture::append(visa, fixture::add(0, 0, 1));
  fixture::append(visa, fixture::add(2, 2, 0));
  if (overlapping) {
    for (unsigned i = 0; i < visa_units; ++i) { fixture::append(visa, std::uint64_t{}); }
  } else {
    fixture::append(visa, compact_nop, fixture::Width::short_word);
    fixture::append(visa, compact_immediate, fixture::Width::wide_word);
    fixture::append(visa, compact_nop, fixture::Width::short_word);
  }
  fixture::append(visa, fixture::add(3, 3, 1));
  for (unsigned i = 0; i < post_loop_words; ++i) { fixture::append(visa, std::uint64_t{}); }
  fixture::Program program(std::array{std::uint64_t{}});
  fixture::add_visa_code(program, nested_setup, visa.parcels);
  program.code.variants.front().entries = {nested_setup};
  return program;
}

void refuse_overlapping_visa_loops(sharc::ExecutionMode mode) {
  const auto program = nested_visa_program(true);
  try {
    static_cast<void>(sharc::Core::lower(program.code, {.mode = mode, .callbacks = {}}));
  } catch (const sharc::PreparationError &error) {
    const auto &fault = error.fault();
    check(fault.reason == sharc::FaultReason::unsupported_instruction &&
              fault.address == nested_setup + visa_units &&
              fault.detail.contains("short nested VISA DO"),
          "Overlapping VISA loop tails lost their precise preparation fault");
    return;
  }
  throw std::runtime_error("Overlapping VISA loop tails were accepted");
}

void check_nested_visa(sharc::Core &core, unsigned child_count) {
  constexpr auto child_setup = nested_setup + 3;
  constexpr auto child_head = nested_setup + 6;
  constexpr auto child_end = nested_setup + 9;
  constexpr auto child_successor = nested_setup + 12;
  constexpr unsigned fetch_delta = 19;
  constexpr auto successor_fetch = nested_setup + fetch_delta;
  constexpr auto successor_decode = nested_setup + 15;
  constexpr unsigned after_sample_delta = 22;
  constexpr unsigned after_parent_delta = 34;
  constexpr auto after_parent_sample = nested_setup + after_sample_delta;
  constexpr auto after_parent = nested_setup + after_parent_delta;
  constexpr unsigned parent_turns = 2;
  constexpr unsigned child_words = 2;
  constexpr unsigned parent_tail_words = 9;
  const auto child_body_issues = child_words * child_count;
  constexpr unsigned parent_sample_issues = 5;
  // Table 4-23 charges one startup bubble on a two-turn child. Table 4-24
  // charges three bubbles for the single-turn child, reaching the same clock.
  constexpr unsigned child_finish_clock = 7;
  constexpr unsigned parent_sample_clock = child_finish_clock + parent_sample_issues;
  const auto issues_at_parent_sample = 2 + child_body_issues + parent_sample_issues;
  const auto issues_per_turn = 1 + child_body_issues + parent_tail_words;
  const auto total_issues = 1 + (issues_per_turn * parent_turns);
  constexpr unsigned total_clocks = 31;
  const auto additions = child_count * parent_turns;
  const auto child_sum = additions * (additions + 1) / 2;
  constexpr std::uint32_t child_frame = 0x8f000000 | child_end;

  const auto start = core.save();
  check(completed(core.run_until(2), 2, 2) && core.registers().pc == child_head &&
            core.registers().loop_address_depth == 2 && core.registers().loop_counter_depth == 2 &&
            core.registers().loop_counter_stack[0] == parent_turns &&
            core.registers().loop_counter_stack[1] == child_count &&
            core.registers().loop_address_stack[1] == child_frame &&
            core.registers().pc_stack[0] == child_setup &&
            core.registers().pc_stack[1] == child_head && core.registers().faddr == child_end &&
            core.registers().daddr == child_end,
        "The short VISA child did not preserve its enclosing frame");
  const auto inside = core.save();
  check(completed(core.run_until(child_finish_clock), child_body_issues, child_finish_clock - 2) &&
            core.registers().pc == child_successor && core.registers().loop_address_depth == 1 &&
            core.registers().loop_counter_depth == 1 &&
            core.registers().loop_counter_stack[0] == parent_turns &&
            core.registers().faddr == successor_fetch && core.registers().daddr == successor_decode,
        "The short child disturbed the parent counter or its mixed-width successors");
  check(
      completed(core.run_until(parent_sample_clock), parent_sample_issues, parent_sample_issues) &&
          core.registers().pc == after_parent_sample &&
          core.registers().loop_counter_stack[0] == 1 && core.registers().faddr == child_setup,
      "The parent did not sample its endpoint after the short buffer drained");
  check(completed(core.run_until(total_clocks),
                  total_issues - issues_at_parent_sample,
                  total_clocks - parent_sample_clock) &&
            core.registers().pc == after_parent && core.registers().loop_address_depth == 0 &&
            core.registers().loop_counter_depth == 0 && core.registers().pc_stack_pointer == 0 &&
            core.registers().pe[0].data[0][0] == additions * raw_one &&
            core.registers().pe[0].data[0][2] == child_sum * raw_one &&
            core.registers().pe[0].data[0][3] == parent_turns * raw_one,
        "Nested VISA loop order, total timing or output differed");
  const auto complete = core.state();
  core.restore(inside);
  check(completed(core.run_until(total_clocks), total_issues - 2, total_clocks - 2) &&
            core.state() == complete,
        "The nested short VISA loop was not restored inside its buffered child");
  core.restore(start);
  check(completed(core.run(total_issues), total_issues, total_clocks) && core.state() == complete,
        "The nested short VISA loop changed under a grouped instruction grant");
}

void nested_visa(sharc::ExecutionMode mode, bool prepare_only) {
  auto program = nested_visa_program(false);
  const auto image = fixture::compile(program.code, mode);
  refuse_overlapping_visa_loops(mode);
  if (prepare_only) { return; }
  for (const unsigned count : {1U, 2U}) {
    sharc::Core core(program.memory(), mode);
    core.reset(nested_setup, sharc::InstructionSet::visa);
    (void)core.install(image, fixture::Program::variant_id);
    auto registers = core.registers();
    registers.tcount = count;
    registers.pe[0].data[0][1] = raw_one;
    core.set_registers(registers);
    check_nested_visa(core, count);
  }
}

void bounded_visa_turns(sharc::ExecutionMode mode, bool prepare_only) {
  constexpr unsigned length = 6;
  constexpr unsigned turns = 5;
  constexpr unsigned capacity = 8;
  constexpr unsigned bank = 11;
  constexpr unsigned first = 0x3000;
  constexpr unsigned head = visa_entry + visa_units;
  constexpr unsigned count_shift = 24;
  constexpr unsigned circular = 1U << 24;
  constexpr unsigned raw_shift = 8;
  constexpr std::uint64_t counted = 0x0c0000000000;
  // DM(I2,M2) = R0 and R4 = PM(I10,M10) share one physical word.
  constexpr std::uint64_t exchange = 0x348092000000;
  constexpr unsigned total = 1 + (length * turns);
  constexpr std::uint32_t sample = 0x12345678;
  fixture::Program program(std::array<std::uint64_t, 1>{0});
  auto &variant = program.code.variants.front();
  variant.entries = {visa_entry};
  sharc::CodeSpan visa;
  fixture::append(
      visa, counted | (std::uint64_t{turns} << count_shift) | (std::uint64_t{length} * visa_units));
  fixture::append(visa, exchange);
  for (unsigned i = 1; i < length; ++i) { fixture::append(visa, 0); }
  fixture::append(visa, 0);
  fixture::add_visa_code(program, visa_entry, visa.parcels);
  auto &layout = variant.layout;
  layout.ordinary_regions = true;
  for (const auto space : {sharc::MemorySpace::data, sharc::MemorySpace::program}) {
    auto region = fixture::normal_region(first, capacity, bank);
    region.space = space;
    layout.regions.push_back(region);
    layout.regions.push_back({.space = space,
                              .first = first + capacity,
                              .count = 1,
                              .storage_id = bank + 1,
                              .byte_stride = sizeof(std::uint32_t)});
  }
  const auto native = sharc::Core::compile(
      program.code,
      {.mode = mode, .callbacks = {}, .mode1_context = circular, .owner_io_boundaries = true});
  if (prepare_only) { return; }
  std::array<std::uint32_t, capacity> cells{};
  auto memory = program.memory(bank, std::as_writable_bytes(std::span(cells)));
  memory.io.read =
      [](void *, sharc::MemorySpace, sharc::MemoryView, std::uint32_t, std::uint64_t &) noexcept {
        return false;
      };
  memory.io.write =
      [](void *, sharc::MemorySpace, sharc::MemoryView, std::uint32_t, std::uint64_t) noexcept {
        return false;
      };
  sharc::Core core(memory, mode);
  const auto setup = [&](unsigned start, unsigned step, unsigned size) {
    cells.fill(0);
    core.reset(visa_entry, sharc::InstructionSet::visa);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    auto registers = core.registers();
    registers.mode1 = circular;
    registers.pe[0].data[0][0] = std::uint64_t{sample} << raw_shift;
    for (auto i : {2U, 10U}) {
      registers.dag[0][i] = {
          .index = first + start, .modifier = step, .length = size, .base = first};
    }
    core.set_registers(registers);
  };
  constexpr auto prefix = 1 + (3 * length);
  for (const auto size : {0U, 2U}) {
    setup(0, 1, size);
    const auto initial = core.save();
    const auto now = core.state().progress.base_cycles;
    const auto partial =
        core.run_until_before_io(now + prefix, sharc::OwnerIoPolicy::local_callbacks);
    check(completed(partial, prefix, prefix) && partial.last_instruction_start == prefix - 1 &&
              core.registers().pc == head && core.registers().loop_counter_stack[0] == turns - 3,
          "VISA bank grant lost a turn or its issue timestamp");
    const auto position = size == 0 ? 3U : 1U;
    check(core.registers().dag[0][2].index == first + position &&
              core.registers().dag[0][10].index == first + position &&
              core.registers().pe[0].data[0][4] == (std::uint64_t{sample} << raw_shift) &&
              cells[0] == sample && cells[1] == sample && cells[2] == (size == 0 ? sample : 0U) &&
              cells[3] == 0,
          "Aliased PM did not observe the DM store in issue order");
    check(completed(core.run_until(now + total), total - prefix, total - prefix) &&
              core.registers().loop_address_depth == 0,
          "The final VISA turn did not release its loop frame");
    const auto final = core.state();
    const auto output = cells;
    core.restore(initial);
    cells.fill(0);
    for (unsigned i = 1; i <= total; ++i) {
      check(completed(core.run_until(now + i), 1, 1), "Short VISA grant crossed an issue");
    }
    check(core.state() == final && cells == output,
          "Grouped VISA turns changed state or bank contents");
  }
  setup(capacity - 1, std::numeric_limits<std::uint32_t>::max(), 0);
  const auto backward = core.run_until_before_io(core.state().progress.base_cycles + total);
  check(completed(backward, total, total) &&
            core.registers().dag[0][2].index == first + capacity - turns - 1 &&
            cells[capacity - turns - 1] == 0 && cells[capacity - turns] == sample &&
            cells.back() == sample,
        "Descending VISA transfers crossed the lower bank bound");
  setup(capacity - 2, 1, 0);
  constexpr unsigned cutoff = 1 + (2 * length);
  const auto stop = core.run_until_before_io(core.state().progress.base_cycles + total);
  check(stop.before_owner_io && completed(stop, cutoff, cutoff) && core.registers().pc == head &&
            cells[capacity - 2] == sample && cells.back() == sample,
        "VISA grant crossed the first callback");
}

void interrupt_linear_visa_loop(sharc::ExecutionMode mode, bool prepare_only) {
  constexpr unsigned length = 10;
  constexpr unsigned turns = 3;
  constexpr unsigned before_irq = 2;
  constexpr auto head = visa_entry + visa_units;
  constexpr auto endpoint = visa_entry + (std::uint64_t{length} * visa_units);
  constexpr auto interrupted_pc = head + (before_irq * visa_units);
  constexpr auto successor = endpoint + visa_units;
  constexpr std::uint64_t do_counted = 0x0c0000000000;
  constexpr unsigned count_shift = 24;
  constexpr auto rti = std::uint64_t{0x0b3e00000000};
  constexpr auto irq_enable = 1U << 12;
  constexpr auto irq_frame = 1U << 25;
  constexpr auto negative_one = std::uint64_t{0xffffffff00};
  constexpr auto negative_two = std::uint64_t{0xfffffffe00};
  constexpr unsigned vector_clocks = 4;
  constexpr unsigned handler_clocks = 5;
  constexpr sharc::InterruptRequest irq{.source = 8, .vector = isa_entry};
  fixture::Program program(std::array{fixture::add(5, 4, 4), rti});
  auto &variant = program.code.variants.front();
  variant.interrupt_vectors = {irq};
  variant.entries = {visa_entry};
  sharc::CodeSpan visa;
  fixture::append(visa,
                  do_counted | (std::uint64_t{turns} << count_shift) |
                      (std::uint64_t{length} * visa_units));
  for (unsigned index = 0; index < length; ++index) {
    fixture::append(visa, fixture::add(0, 0, 1));
  }
  fixture::append(visa, 0);
  fixture::add_visa_code(program, visa_entry, visa.parcels);
  const auto image = fixture::compile(program.code, mode);
  if (prepare_only) { return; }

  sharc::Core core(program.memory(), mode);
  core.reset(visa_entry, sharc::InstructionSet::visa);
  (void)core.install(image, fixture::Program::variant_id);
  auto registers = core.registers();
  registers.mode1 = irq_enable;
  registers.imask |= 1U << irq.source;
  registers.pe[0].data[0][1] = raw_one;
  registers.pe[0].data[0][4] = negative_one;
  core.set_registers(registers);
  const auto initial = core.save();
  constexpr auto elapsed = before_irq + 1;
  check(completed(core.run(elapsed), elapsed, elapsed) && core.registers().pc == interrupted_pc,
        "The VISA loop missed the early interrupt boundary");
  const auto unbroken = core.registers();
  core.latch_interrupt(irq.source);
  check(core.interrupt_latched(irq.source) && core.interrupt_ready(irq),
        "The linear counted VISA loop refused an early interrupt");
  core.interrupt(irq);
  check(core.state().progress.base_cycles == elapsed + vector_clocks,
        "The boundary-owned IRQ lost its four vector-refill clocks");
  check(core.state().instruction_set == sharc::InstructionSet::isa &&
            core.registers().pc == irq.vector && core.registers().pc_stack_pointer == 2 &&
            core.registers().pc_stack[1] == (interrupted_pc | irq_frame),
        "The IRQ did not enter its Classic vector with the VISA continuation");
  const auto handler = core.save();
  constexpr unsigned remaining = (length * turns) - before_irq;
  constexpr auto expected_sum = std::uint64_t{length} * turns * raw_one;
  const auto finish = [&] {
    check(completed(core.run(2), 2, handler_clocks), "The Classic handler or RTI lost its clocks");
    const auto &resumed = core.registers();
    check(core.state().instruction_set == sharc::InstructionSet::visa &&
              resumed.pc == interrupted_pc && resumed.faddr == interrupted_pc + (4 * visa_units) &&
              resumed.daddr == interrupted_pc + (2 * visa_units) &&
              resumed.loop_address_stack == unbroken.loop_address_stack &&
              resumed.loop_counter_stack == unbroken.loop_counter_stack &&
              resumed.pc_stack_pointer == 1 && resumed.status_depth == 0 &&
              resumed.pe[0].data[0][5] == negative_two &&
              resumed.pe[0].astat == unbroken.pe[0].astat,
          "RTI failed to restore the early VISA loop and its saved condition state");
    check(completed(core.run(remaining), remaining, remaining) &&
              core.registers().pc == successor && core.registers().pc_stack_pointer == 0 &&
              core.registers().loop_address_depth == 0 &&
              core.registers().loop_counter_depth == 0 &&
              core.registers().pe[0].data[0][0] == expected_sum,
          "The resumed VISA loop executed a different number of body packets");
  };
  finish();
  const auto complete = core.state();
  core.restore(handler);
  finish();
  check(core.state() == complete, "Restoring inside the Classic handler changed the VISA loop");

  core.restore(initial);
  check(completed(core.run(length), length, length) && core.registers().pc == endpoint,
        "The VISA loop missed its final packet on the first turn");
  core.latch_interrupt(irq.source);
  check(core.interrupt_latched(irq.source) && !core.interrupt_ready(irq),
        "The near-endpoint VISA loop admitted an unqualified interrupt boundary");
}

}

int main(int argc, char **argv) try {
  const bool prepare_only = argc == 2 && std::string_view{argv[1]} == "--prepare-only";
  const bool banks_only = argc == 2 && std::string_view{argv[1]} == "--banks-only";
  const bool interrupt_only = argc == 2 && std::string_view{argv[1]} == "--interrupt-only";
  for (auto mode : fixture::numeric_modes) {
    if (!interrupt_only) {
      bounded_visa_turns(mode, prepare_only);
      if (banks_only) { continue; }
      for (const auto &one : cases) { run(one, mode, prepare_only); }
      mode_count_sources(mode, prepare_only);
      clock_count_sources(mode, prepare_only);
      nested_visa(mode, prepare_only);
    }
    interrupt_linear_visa_loop(mode, prepare_only);
  }
  std::cout << "Type 12a and 13a count sources and separated VISA loops "
            << (prepare_only ? "prepared" : "verified") << '\n';
} catch (const std::exception &error) {

  std::cerr << error.what() << '\n';
  return 1;
} catch (...) { return 1; }
