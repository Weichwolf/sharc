// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <ratio>
#include <sharc/core.hpp>
#include <string_view>
#include <vector>

namespace {
using fixture::check;
using fixture::completed;
using Policy = sharc::OwnerIoPolicy;
using Clock = std::chrono::steady_clock;
constexpr auto entry = fixture::code_address;
constexpr unsigned alusat = 1U << 13, peyen = 1U << 21, both = alusat | peyen;
constexpr unsigned irq_enable = 1U << 12;
constexpr std::uint64_t set_bits = 0x140200000000, clear_bits = 0x142200000000;
constexpr std::uint64_t positive = 0x7fffffff00, negative = 0x8000000000;
constexpr std::uint64_t plus_one = 0x100, minus_one = 0xffffffff00, marker = 0x34500;
constexpr std::uint64_t nop = 0;
constexpr std::array body{nop,
                          set_bits | both,
                          nop,
                          fixture::add(2, 0, 1),
                          clear_bits | alusat,
                          nop,
                          fixture::add(3, 0, 1),
                          clear_bits | peyen,
                          nop,
                          fixture::add(4, 0, 1),
                          nop,
                          nop,
                          nop,
                          nop};
// Each mode write holds Decode for an extra CCLK on the following NOP.
constexpr std::array costs{1U, 1U, 2U, 1U, 1U, 2U, 1U, 1U, 2U, 1U, 1U, 1U, 1U, 1U};
static_assert(body.size() == costs.size());
constexpr auto clocks = body.size() + 3;

sharc::CompileOptions options(sharc::ExecutionMode mode) {
  return {.mode = mode,
          .callbacks = {},
          .mode1_contexts = std::vector{0U, peyen, alusat, both},
          .owner_io_boundaries = true,
          .local_cycle_fences = true};
}

void initialize(sharc::Core &core,
                const sharc::NativeImage &image,
                std::uint32_t start,
                sharc::InstructionSet isa = sharc::InstructionSet::isa) {
  core.reset(start, isa);
  auto regs = core.registers();
  auto &x = regs.pe[0].data[0];
  auto &y = regs.pe[1].data[0];
  x[0] = positive;
  x[1] = plus_one;
  y[0] = negative;
  y[1] = minus_one;
  y[4] = marker;
  fixture::install(core, image, regs);
}

void results(const sharc::Core &core) {
  const auto &regs = core.registers();
  const auto &x = regs.pe[0].data[0];
  const auto &y = regs.pe[1].data[0];
  check(regs.mode1 == 0 && x[2] == positive && y[2] == negative && x[3] == negative &&
            y[3] == positive && x[4] == negative && y[4] == marker,
        "Expected two saturated lanes, two wrapped lanes, then one scalar add");
}

struct Publication {
  static constexpr auto before_tail = clocks - 2;
  unsigned calls{};

  static std::uint64_t advance(void *opaque, std::uint64_t due, std::uint64_t settled) noexcept {
    ++static_cast<Publication *>(opaque)->calls;
    return due == before_tail && settled == due ? clocks : 0;
  }
};

void prefixes(sharc::ExecutionMode mode, sharc::InstructionSet isa) {
  constexpr std::uint32_t visa = 0x120000;
  constexpr auto stop = set_bits | alusat;
  std::array<std::uint64_t, body.size() + 2> words{};
  std::ranges::copy(body, words.begin());
  words.at(body.size()) = stop;
  fixture::Program program(words);
  auto &variant = program.code.variants.front();
  const bool packed = isa == sharc::InstructionSet::visa;
  const auto pc = packed ? visa : entry;
  const auto stride = packed ? 3U : 1U;
  if (packed) {
    sharc::CodeSpan span;
    for (const auto word : words) { fixture::append(span, word); }
    fixture::add_visa_code(program, pc, span.parcels);
    variant.entries = {pc};
  }
  const auto boundary = pc + (stride * static_cast<unsigned>(body.size()));
  variant.owner_boundaries.push_back(boundary);
  const auto image = sharc::Core::compile(program.code, options(mode));
  sharc::Core core(program.memory(), mode);
  initialize(core, image, pc, isa);
  const auto start = core.save();
  for (unsigned cut = 1; cut <= clocks; ++cut) {
    unsigned count{};
    unsigned elapsed{};
    unsigned last{};
    core.restore(start);
    while (elapsed < cut) {
      last = elapsed;
      const auto cost = costs.at(count++);
      check(completed(core.run(1), 1, cost), "Unexpected MODE1 step latency");
      elapsed += cost;
    }
    const auto expected = core.state();
    core.restore(start);
    const auto native = core.run_until_before_io(cut, Policy::local_arithmetic);
    check(completed(native, count, elapsed) && !native.before_owner_io &&
              native.last_instruction_start == last && core.registers().pc == pc + (stride * count),
          "Local arithmetic crossed a deadline or stopped before a mode edit");
    check(core.state() == expected, "Local arithmetic lost pending effects or pipeline state");
  }
  results(core);
  core.restore(start);
  const auto ordinary = core.run_until_before_io(clocks, Policy::local_callbacks);
  check(completed(ordinary, 1, 1) && ordinary.before_owner_io && core.registers().pc == pc + stride,
        "The existing local callback policy must stop before MODE1");
  core.restore(start);
  const auto declared = core.run_until_before_io(clocks + 1, Policy::local_arithmetic);
  check(declared.before_owner_io && completed(declared, body.size(), clocks) &&
            core.registers().pc == boundary,
        "An arithmetic edit crossed a declared boundary");
  core.restore(start);
  Publication event;
  // An unserved fence at a sequencer boundary still belongs to the owner.
  const auto blocked =
      core.run_until_before_io(clocks,
                               Policy::local_arithmetic,
                               {.context = &event, .advance = Publication::advance, .first = 1});
  check(completed(blocked, 1, 1) && event.calls == 0 && core.registers().pc == pc + stride,
        "A pending publication crossed a sequencer boundary");
  core.restore(start);
  const auto next = core.run_until_before_io(
      clocks,
      Policy::local_arithmetic,
      {.context = &event, .advance = Publication::advance, .first = Publication::before_tail});
  check(completed(next, body.size(), clocks) && event.calls == 1,
        "The local publication after MODE1 was not delivered once");
  results(core);
}

void controls(sharc::ExecutionMode mode) {
  constexpr std::uint64_t toggle_flag = 0x144500000001;
  constexpr unsigned truncate = 1U << 15;
  constexpr std::array changes{
      set_bits | (both | irq_enable), clear_bits | irq_enable, set_bits | truncate, toggle_flag};
  for (const auto control : changes) {
    fixture::Program program(std::array{nop, control, nop, nop});
    const auto image = sharc::Core::compile(program.code, options(mode));
    sharc::Core core(program.memory(), mode);
    initialize(core, image, entry);
    const auto result = core.run_until_before_io(4, Policy::local_arithmetic);
    check(completed(result, 1, 1) && result.before_owner_io && core.registers().pc == entry + 1 &&
              core.registers().mode1 == 0,
          "Local arithmetic must stop before IRQ, mixed, delayed or FLAG edits");
  }
}

void measure(Policy policy) {
  constexpr unsigned turns = 4095;
  constexpr unsigned shift = 24;
  constexpr std::uint64_t counted = 0x0c0000000000;
  constexpr auto total = 1 + (body.size() * turns);
  constexpr auto end = 1 + (clocks * turns);
  std::array<std::uint64_t, body.size() + 2> code{};
  code[0] = counted | (std::uint64_t{turns} << shift) | body.size();
  std::ranges::copy(body, code.begin() + 1);
  fixture::Program program(code);
  constexpr auto mode = sharc::ExecutionMode::strict;
  const auto config = options(mode);
  const auto begin = Clock::now();
  const auto image = sharc::Core::compile(program.code, config);
  const auto prep = std::chrono::duration<double>(Clock::now() - begin);
  std::cout << "preparation_s=" << prep.count() << " native_bytes=" << image.report().native_bytes
            << " bitcode_bytes=" << sharc::Core::lower(program.code, config).bitcode().size()
            << '\n';
  constexpr unsigned repetitions = 10;
  for (unsigned trial = 0; trial < repetitions; ++trial) {
    sharc::Core core(program.memory(), mode);
    initialize(core, image, entry);
    unsigned stops{};
    const auto start = Clock::now();
    while (core.state().progress.base_cycles < end) {
      const auto grant = core.run_until_before_io(end, policy);
      check(!grant.has_fault, "Arithmetic owner grant failed");
      if (!grant.before_owner_io) { break; }
      ++stops;
      const auto step = core.run(1);
      check(!step.has_fault && step.progress.instructions == 1, "Control issue failed");
    }
    const auto elapsed = std::chrono::duration<double, std::nano>(Clock::now() - start);
    check(core.state().progress == sharc::Progress{.instructions = total, .base_cycles = end} &&
              core.registers().pc == entry + body.size() + 1 &&
              (policy == Policy::local_arithmetic ? stops == 0 : stops >= 3 * turns),
          "Unexpected loop totals or owner stops");
    results(core);
    if (trial != 0) {
      std::cout << "guest_instructions=" << total << " stops=" << stops
                << " ns_per_gi=" << elapsed.count() / total << '\n';
    }
  }
}
}

int main(int argc, char **argv) {
  return fixture::run_test([&] {
    if (argc == 2 && std::string_view{argv[1]} == "--measure") {
      measure(Policy::local_arithmetic);
      return;
    }
    if (argc == 2 && std::string_view{argv[1]} == "--measure-controls") {
      measure(Policy::local_callbacks);
      return;
    }
    for (const auto mode : fixture::numeric_modes) {
      prefixes(mode, sharc::InstructionSet::isa);
      prefixes(mode, sharc::InstructionSet::visa);
      controls(mode);
    }
  });
}
