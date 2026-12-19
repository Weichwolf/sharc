// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"
#include "../support/word_space.hpp"
#include "filter.hpp"
#include "reference.hpp"
#include "runner.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <sharc/core.hpp>
#include <sharc/memory.hpp>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using fixture::check;
constexpr auto frames = bench::filter_frames;
constexpr auto blocks = bench::filter_blocks;
constexpr auto samples = bench::filter_samples;
constexpr unsigned history = bench::fir_taps - 1;
constexpr unsigned word_bytes = sizeof(std::uint32_t);
constexpr unsigned raw_shift = 8;
constexpr std::uint32_t input_address = 0x90000;
constexpr std::uint32_t output_address = 0x100000;
constexpr std::uint32_t coefficient_address = 0xe0000;
constexpr std::uint32_t dm_id = 11;
constexpr std::uint32_t pm_id = 12;
constexpr unsigned output_split = (samples / 2) + 5;
constexpr std::uint32_t circular_enable = 1U << 24;
constexpr std::uint32_t irq2_enable = 1U << 8;
constexpr std::uint32_t interrupt_enable = 1U << 12;
constexpr sharc::InterruptRequest irq{.source = 8, .vector = fixture::code_address + 0x20};
constexpr std::byte guard{0xa5};

// Q1.31 fixture values from the shared DSP56300 benchmark definition.
constexpr std::array<std::uint32_t, bench::fir_taps> coefficients{
    0xfe200000, 0x00400000, 0xfe800000, 0x00a00000, 0xfee00000, 0x01000000, 0xff400000, 0x01600000,
    0xffa00000, 0x01c00000, 0x00000000, 0xfe400000, 0x00600000, 0xfea00000, 0x00c00000, 0xff000000,
    0x01200000, 0xff600000, 0x01800000, 0xffc00000, 0x01e00000, 0x00200000, 0xfe600000, 0x00800000,
    0xfec00000, 0x00e00000, 0xff200000, 0x01400000, 0xff800000, 0x01a00000, 0xffe00000, 0xfe200000,
    0x00400000, 0xfe800000, 0x00a00000, 0xfee00000, 0x01000000, 0xff400000, 0x01600000, 0xffa00000,
    0x01c00000, 0x00000000, 0xfe400000, 0x00600000, 0xfea00000, 0x00c00000, 0xff000000, 0x01200000,
    0xff600000, 0x01800000, 0xffc00000, 0x01e00000, 0x00200000, 0xfe600000, 0x00800000, 0xfec00000,
    0x00e00000, 0xff200000, 0x01400000, 0xff800000, 0x01a00000, 0xffe00000, 0xfe200000, 0x00400000};

constexpr unsigned foreground_sites = 18;
constexpr unsigned handler_sites = 2;
constexpr unsigned sample_overhead = 11;
constexpr unsigned block_overhead = 3;
constexpr std::uint64_t guest_instructions =
    ((bench::fir_taps + sample_overhead) * samples) + (std::uint64_t{blocks} * block_overhead) + 2;
// Each DO has one empty clock and each taken branch has three redirect clocks.
// Independent work between the DEC and NE avoids an ALU interlock.
constexpr std::uint64_t branch_redirect = 3;
constexpr std::uint64_t guest_cycles =
    guest_instructions + samples + (branch_redirect * (samples - 1));
constexpr std::uint64_t horizon_cycles = 256;
constexpr std::uint64_t irq_period = 4096;
constexpr std::uint64_t irq_service_cycles = 4 + 1 + 4; // Entry, INC, RTI.
// The kth request must precede the final clock after the previous k-1 handlers.
constexpr std::uint64_t expected_irqs =
    (guest_cycles - irq_service_cycles - 1) / (irq_period - irq_service_cycles);

constexpr std::uint64_t outputs_per_bound = 4;
constexpr std::uint64_t bounds_per_irq = 16;
constexpr auto matched_horizons = samples / outputs_per_bound;
constexpr auto matched_irqs = (matched_horizons - 1) / bounds_per_irq;

enum class Schedule : std::uint8_t { continuous, bounded, interrupts, matched };

constexpr std::uint64_t interrupt_count(Schedule schedule) {
  switch (schedule) {
    case Schedule::interrupts: return expected_irqs;
    case Schedule::matched: return matched_irqs;
    default: return 0;
  }
}

constexpr sharc::Progress expected_progress(Schedule schedule) {
  const auto interrupts = interrupt_count(schedule);
  return {.instructions = guest_instructions + (handler_sites * interrupts),
          .base_cycles = guest_cycles + (irq_service_cycles * interrupts)};
}

fixture::Program kernel() {
  constexpr std::array<std::uint64_t, foreground_sites> words{
      fixture::immediate(7, frames), // R7 = 1024
      0x713e09000000,                // I2 = I0
      0x160000000001,                // MODIFY(I0,1)
      0x013e00114000,                // MRF = 0
      0x248092000000,                // R0 = DM(I2,M2), R4 = PM(I10,M10)
      0x0c003f000001,                // LCNTR = 63, DO _tap UNTIL LCE
      0x2480921bc004,                // MRF = MRF + R0 * R4 (SSF), DM/PM loads
      0x013e001bc004,                // MRF = MRF + R0 * R4 (SSF)
      0x013e0011d000,                // MRF = RND MRF (SF)
      0x013e00109300,                // R3 = SAT MRF (SF)
      0xa30300000000,                // DM(0,I1) = R3
      0x013e0002a770,                // R7 = R7 - 1
      0x160100000001,                // MODIFY(I1,1)
      0x072000fffff4,                // IF NE JUMP _sample
      0x013e0002a550,                // R5 = R5 - 1
      fixture::immediate(7, frames), // R7 = 1024
      0x072000fffff1,                // IF NE JUMP _sample
      0x008000000000};               // IDLE
  constexpr std::array<std::uint64_t, handler_sites> handler{0x013e00029660, 0x0b3e00000000};
  fixture::Program program(words);
  program.add_span(irq.vector, handler);
  auto &variant = program.code.variants[0];
  variant.interrupt_vectors.push_back(irq);
  variant.layout.ordinary_regions = true;
  variant.layout.regions.push_back(fixture::normal_region(0, fixture::word_count, dm_id));
  auto pm = fixture::normal_region(0, fixture::word_count, pm_id);
  pm.space = sharc::MemorySpace::program;
  pm.writable = false;
  variant.layout.regions.push_back(pm);
  return program;
}

sharc::Registers initial_registers() {
  sharc::Registers registers;
  registers.pc = fixture::code_address;
  registers.mode1 = circular_enable | interrupt_enable;
  registers.imask = irq2_enable;
  registers.dag[0][0].index = input_address + history;
  registers.dag[0][1].index = output_address;
  registers.dag[0][2].modifier = std::numeric_limits<std::uint32_t>::max();
  registers.dag[0][10] = {.index = coefficient_address,
                          .modifier = 1,
                          .length = bench::fir_taps,
                          .base = coefficient_address};
  registers.pe[0].data[0][5] = std::uint64_t{blocks} << raw_shift;
  return registers;
}

bool ended(const sharc::RunResult &result) {
  return result.has_fault || result.execution == sharc::ExecutionState::sleeping;
}

sharc::RunResult step_to_ready(sharc::Core &core, bench::OwnerStats &stats) {
  while (!core.interrupt_ready(irq)) {
    auto result = core.run(1);
    ++stats.calls;
    if (ended(result)) { return result; }
    check(result.progress.instructions == 1, "Pending FIR IRQ makes no progress");
  }
  return {};
}

bench::SampleRun execute_matched(sharc::Core &core, bool observe) {
  bench::OwnerStats stats;
  sharc::RunResult result;
  for (std::uint64_t horizon = 1; horizon <= matched_horizons; ++horizon) {
    const auto output = horizon * outputs_per_bound;
    const auto prefix =
        1 + ((bench::fir_taps + sample_overhead) * output) + (block_overhead * (output / frames));
    const auto target = prefix + (handler_sites * stats.accepted) + (output == samples ? 1 : 0);
    const auto retired = core.state().progress.instructions;
    check(retired < target, "Matched IRQ entry escaped the next output boundary");
    result = core.run(target - retired);
    ++stats.calls;
    ++stats.horizons;
    check(!result.has_fault && core.state().progress.instructions == target,
          "Matched FIR run missed an exact retirement horizon");
    if (observe) {
      check(core.registers().dag[0][1].index == output_address + output,
            "Matched FIR horizon reached the wrong output sample");
    }
    if (horizon == matched_horizons || horizon % bounds_per_irq != 0) { continue; }
    ++stats.requested;
    const auto request_clock = core.state().progress.base_cycles;
    const auto ready = step_to_ready(core, stats);
    check(!ended(ready), "Matched FIR IRQ eligibility failed");
    if (observe) {
      check(core.registers().dag[0][1].index == output_address + output,
            "Matched FIR interrupt crossed the next output sample");
    }
    const auto delay = core.state().progress.base_cycles - request_clock;
    stats.max_delay = std::max(stats.max_delay, delay);
    stats.total_delay += delay;
    core.interrupt(irq);
    ++stats.accepted;
  }
  result.progress = core.state().progress;
  return {.result = std::move(result), .owner = stats};
}

bench::SampleRun execute(sharc::Core &core, Schedule schedule) {
  if (schedule == Schedule::matched) { return execute_matched(core, false); }
  if (schedule == Schedule::continuous) {
    return {.result = core.run(guest_instructions), .owner = bench::OwnerStats{.calls = 1}};
  }
  bench::OwnerStats stats;
  auto deadline = horizon_cycles;
  auto next_irq = irq_period;
  sharc::RunResult result;
  for (;;) {
    result = core.run_until(deadline);
    ++stats.calls;
    ++stats.horizons;
    if (ended(result)) { break; }
    const auto now = core.state().progress.base_cycles;
    check(now >= deadline, "FIR returned before its absolute horizon");
    if (schedule == Schedule::interrupts && now >= next_irq) {
      ++stats.requested;
      result = step_to_ready(core, stats);
      if (ended(result)) { break; }
      const auto delay = core.state().progress.base_cycles - next_irq;
      stats.max_delay = std::max(stats.max_delay, delay);
      stats.total_delay += delay;
      core.interrupt(irq);
      ++stats.accepted;
      next_irq += irq_period;
    }
    deadline += horizon_cycles;
  }
  result.progress = core.state().progress;
  return {.result = std::move(result), .owner = stats};
}

void validate_progress(const sharc::Core &core, const bench::SampleRun &run, Schedule schedule) {
  const auto registers = core.registers();
  const auto &result = run.result;
  const auto &owner = run.owner;
  const auto progress = expected_progress(schedule);
  const auto interrupts = interrupt_count(schedule);
  auto horizons = std::uint64_t{0};
  if (schedule == Schedule::matched) {
    horizons = matched_horizons;
    check(owner.max_delay == 0 && owner.total_delay == 0, "Matched FIR IRQ crossed its boundary");
  } else if (schedule != Schedule::continuous) {
    horizons = (progress.base_cycles + horizon_cycles - 1) / horizon_cycles;
  }
  check(!result.has_fault, result.fault.detail);
  check(owner.requested == interrupts && owner.accepted == interrupts &&
            owner.horizons == horizons && owner.calls >= owner.horizons &&
            owner.max_delay < horizon_cycles &&
            registers.pe[0].data[0][6] == (interrupts << raw_shift),
        "FIR owner schedule or guest IRQ handler count changed");
  check(fixture::completed(result, progress.instructions, progress.base_cycles) &&
            result.execution == sharc::ExecutionState::sleeping &&
            core.state().progress == progress && registers.emuclk == progress.base_cycles &&
            registers.pc == fixture::code_address + foreground_sites &&
            registers.dag[0][0].index == input_address + history + samples &&
            registers.dag[0][1].index == output_address + samples &&
            registers.dag[0][10].index == coefficient_address && registers.pe[0].data[0][5] == 0 &&
            registers.pe[0].data[0][7] == (std::uint64_t{frames} << raw_shift) &&
            registers.pc_stack_pointer == 0 && registers.loop_address_depth == 0 &&
            registers.loop_counter_depth == 0 && registers.status_depth == 0,
        "FIR final state or progress differs from the authored instruction count: " +
            std::to_string(result.progress.instructions) + "/" +
            std::to_string(result.progress.base_cycles));
}

sharc::Memory finite_sram(fixture::Program &program,
                          const bench::WordSpace &dm,
                          const bench::WordSpace &pm,
                          const bench::WordSpace &tail) {
  constexpr std::uint32_t output_id = 13;
  constexpr std::uint32_t next_output_id = 14;
  constexpr std::uint32_t io_id = 15;
  constexpr std::uint32_t io_port = 0x2100;
  auto &regions = program.code.variants[0].layout.regions;
  std::erase_if(regions,
                [](const auto &region) { return region.view != sharc::MemoryView::instruction; });
  auto memory = program.memory();
  const auto bank = [&](std::uint32_t first,
                        unsigned words,
                        unsigned storage,
                        const bench::WordSpace &space,
                        bool writable) {
    auto region = fixture::normal_region(first, words, storage);
    region.writable = writable;
    regions.push_back(region);
    region.space = sharc::MemorySpace::program;
    regions.push_back(region);
    memory.regions.push_back({.storage_id = storage,
                              .bytes = space.at(first, std::size_t{words} * word_bytes),
                              .generation = 1});
  };
  bank(input_address, samples + history, dm_id, dm, true);
  bank(output_address, output_split, output_id, dm, true);
  bank(output_address + output_split, samples - output_split, next_output_id, tail, true);
  bank(coefficient_address, bench::fir_taps, pm_id, pm, false);
  // Leave an IOP aperture present throughout the run.
  regions.push_back({.first = io_port, .count = 8, .storage_id = io_id, .byte_stride = word_bytes});
  return memory;
}

void run(sharc::ExecutionMode mode, bench::Options options, bool matched, bool finite) {
  const auto input = bench::filter_signal(history);
  std::vector<std::uint32_t> expected(samples);
  bench::fir(input, coefficients, expected);
  check(bench::word_digest(expected) ==
            "e0dd28045a3afa7150f68203e73f97539933139b0823efd64705cc1c63ea7462",
        "K1 independent C++ output does not match the common Q1.31 hash");
  const bench::WordSpace dm;
  const bench::WordSpace pm;
  dm.write_words(input_address, input);
  pm.write_words(coefficient_address, coefficients);
  pm.protect_read_only();
  auto program = kernel();
  std::optional<bench::WordSpace> tail;
  if (finite) { tail.emplace(); }
  auto memory = tail ? finite_sram(program, dm, pm, *tail) : program.memory(dm_id, dm.all());
  if (!finite) {
    memory.regions.push_back({.storage_id = pm_id, .bytes = pm.all(), .generation = 1});
  }
  const auto registers = initial_registers();
  const auto native = matched ? sharc::Core::compile(program.code,
                                                     {.mode = mode,
                                                      .memory_mode = options.memory_mode,
                                                      .callbacks = {},
                                                      .mode1_context = registers.mode1})
                              : fixture::compile(program.code, mode, options.memory_mode);
  sharc::Core core(memory, mode);
  fixture::install(core, native, registers);
  const auto initial = core.save();
  const auto clear_output = [&] {
    const auto first_count = tail ? output_split : samples;
    std::ranges::fill(dm.at(output_address - 1, std::size_t{first_count + 2} * word_bytes), guard);
    if (tail) {
      std::ranges::fill(tail->at(output_address + output_split - 1,
                                 std::size_t{samples - output_split + 2} * word_bytes),
                        guard);
    }
  };
  const auto reset = [&] {
    core.restore(initial);
    clear_output();
  };
  std::vector<std::uint32_t> portable(samples);
  const auto reference = [&] {
    const auto start = bench::Clock::now();
    bench::fir(input, coefficients, portable);
    const auto end = bench::Clock::now();
    check(portable == expected, "FIR timed C++ output differs");
    return bench::nanoseconds(start, end);
  };
  if (matched) {
    reset();
    validate_progress(core, execute_matched(core, true), Schedule::matched);
  }
  constexpr std::array nominal{Schedule::continuous, Schedule::bounded, Schedule::interrupts};
  constexpr std::array matched_only{Schedule::matched};
  constexpr std::array<std::string_view, 4> schedule_names{
      "continuous", "bounded", "interrupts", "matched"};
  const auto schedules =
      matched ? std::span<const Schedule>(matched_only) : std::span<const Schedule>(nominal);
  for (const auto schedule : schedules) {
    reset();
    bench::sample_execution(
        {.name = interrupt_count(schedule) != 0 ? "K6" : "K1",
         .mode = mode,
         .memory_mode = options.memory_mode,
         .progress = expected_progress(schedule),
         .prepared_instructions = foreground_sites + handler_sites},
        native,
        options.measure,
        reset,
        [&](const bench::SampleRun &result) {
          validate_progress(core, result, schedule);
          const auto first_count = tail ? output_split : samples;
          const std::span<const std::uint32_t> output(expected);
          dm.check_words(output_address, output.first(first_count), "Guest FIR output differs");
          if (tail) {
            tail->check_words(output_address + output_split,
                              output.subspan(output_split),
                              "Guest FIR output differs after the bank boundary");
            tail->check_guards(output_address + output_split - 1,
                               output_address + samples,
                               guard,
                               "Guest FIR changed a guard in the second output bank");
          }
          dm.check_words(input_address, input, "Guest FIR changed input history or samples");
          dm.check_guards(output_address - 1,
                          output_address + first_count,
                          guard,
                          "Guest FIR changed an output guard");
          pm.check_words(coefficient_address, coefficients, "Guest FIR changed its coefficients");
        },
        reference,
        [&] { return execute(core, schedule); },
        schedule_names[static_cast<unsigned>(schedule)]);
  }
}
} // namespace

int main(int argc, char **argv) {
  const auto last = argc > 1 ? std::string_view(argv[argc - 1]) : std::string_view{};
  const bool matched = last == "--matched-k6";
  const bool finite = last == "--finite-sram";
  return bench::run_modes(argc - static_cast<int>(matched || finite),
                          argv,
                          [matched, finite](sharc::ExecutionMode mode, bench::Options options) {
                            run(mode, options, matched, finite);
                          });
}
