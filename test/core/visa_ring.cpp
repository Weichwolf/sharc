// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <ratio>
#include <sharc/core.hpp>
#include <sharc/memory.hpp>
#include <span>
#include <string_view>
#include <vector>

namespace {
using fixture::check;
using Clock = std::chrono::steady_clock;

constexpr unsigned entry = 0x112000, first = 0x4000, storage = 12;
constexpr unsigned length = 6, parcels = 3, count_shift = 24, circular = 1U << 24;
constexpr unsigned simd = 1U << 21;
constexpr unsigned turns = 5, size = 8, total = 1 + (length * turns);
constexpr std::uint32_t sample = 0xb1a27e65;
constexpr auto raw = std::uint64_t{sample} << 8;
constexpr std::uint64_t indexed = 0x44c082000000; // IF EQ DM(M3,I2) = R4.
constexpr unsigned descending = std::numeric_limits<std::uint32_t>::max();

struct Workload {
  unsigned count;
  unsigned capacity;
};

fixture::Program program(Workload work) {
  const auto [count, capacity] = work;
  constexpr std::uint64_t counted = 0x0c0000000000;
  // DM(I2,M2) = R0, R4 = PM(I10,M10). The PM alias sees the DM store.
  constexpr std::uint64_t exchange = 0x348092000000;
  sharc::CodeSpan code;
  fixture::append(
      code, counted | (std::uint64_t{count} << count_shift) | (std::uint64_t{length} * parcels));
  fixture::append(code, exchange);
  fixture::append(code, indexed);
  fixture::append(code, fixture::add(6, 6, 5));
  for (unsigned i = 3; i <= length; ++i) { fixture::append(code, 0); }
  fixture::Program input(std::array<std::uint64_t, 1>{0});
  auto &variant = input.code.variants.front();
  variant.entries = {entry};
  fixture::add_visa_code(input, entry, code.parcels);
  auto &layout = variant.layout;
  layout.ordinary_regions = true;
  for (const auto space : {sharc::MemorySpace::data, sharc::MemorySpace::program}) {
    auto region = fixture::normal_region(first, capacity, storage);
    region.space = space;
    layout.regions.push_back(region);
  }
  layout.regions.push_back(
      {.first = first + capacity, .count = 1, .storage_id = storage + 1, .byte_stride = 4});
  return input;
}

struct Ring {
  unsigned start;
  unsigned step;
  unsigned words;
  bool paired{};
};

void initialize(
    sharc::Core &core, const sharc::NativeImage &image, Ring ring, unsigned offset, bool selected) {
  core.reset(entry, sharc::InstructionSet::visa);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  auto registers = core.registers();
  registers.mode1 = ring.paired ? circular | simd : circular;
  if (ring.paired) {
    registers.pe[1].astat = static_cast<unsigned>(!selected);
    registers.pe[1].data[0][0] = (std::uint64_t{sample} + 1) << 8;
    registers.pe[1].data[0][4] = 0;
    registers.pe[1].data[0][5] = 0;
    registers.pe[1].data[0][6] = selected ? raw : 0;
  }
  registers.pe[0].astat = static_cast<unsigned>(selected);
  registers.pe[0].data[0][0] = raw;
  registers.pe[0].data[0][4] = 0;
  registers.pe[0].data[0][5] = 0;
  registers.pe[0].data[0][6] = selected ? 0 : raw;
  for (const auto reg : {2U, 10U}) {
    registers.dag[0][reg] = {
        .index = first + ring.start, .modifier = ring.step, .length = ring.words, .base = first};
  }
  registers.dag[0][3].modifier = offset;
  core.set_registers(registers);
}

using Bank = std::array<std::uint32_t, std::size_t{2} * size>;

void prefixes(
    sharc::Core &core, const sharc::NativeImage &image, Bank &cells, Ring ring, bool selected) {
  initialize(core, image, ring, size, selected);
  const auto start = core.save();
  const auto now = core.state().progress.base_cycles;
  Bank expected{};
  auto position = ring.start;
  const auto step = ring.step == descending ? ring.words - 1 : ring.step;
  for (unsigned count = 1; count <= total; ++count) {
    // One setup instruction precedes the first exchange and conditional store.
    constexpr unsigned exchange = 2;
    constexpr unsigned store = exchange + 1;
    switch (count % length) {
      case exchange:
        expected.at(position) = sample;
        if (ring.paired) { expected.at(position + 1) = sample + 1; }
        position = (position + step) % ring.words;
        break;
      case store:
        if (selected) { expected.at(position + size) = sample; }
        if (ring.paired && !selected) { expected.at(position + size + 1) = sample + 1; }
        break;
      default: break;
    }
    core.restore(start);
    cells.fill(0);
    const auto result =
        core.run_until_before_io(now + count, sharc::OwnerIoPolicy::local_callbacks);
    check(fixture::completed(result, count, count) && !result.before_owner_io &&
              result.last_instruction_start == count - 1 && cells == expected &&
              core.registers().dag[0][2].index == first + position &&
              core.registers().dag[0][10].index == first + position &&
              core.registers().pe[0].data[0][4] == (count > 1 ? raw : 0),
          "VISA ring prefix changed its issue time, postmodify, alias or selected store");
    const auto grouped = core.state();
    core.restore(start);
    cells.fill(0);
    for (unsigned clock = 1; clock <= count; ++clock) {
      check(fixture::completed(core.run_until(now + clock), 1, 1),
            "Ring step crossed its deadline");
    }
    check(core.state() == grouped && cells == expected, "VISA ring grant differed from stepping");
  }
}

void boundaries(sharc::Core &core, const sharc::NativeImage &image, Bank &cells) {
  constexpr auto target = entry + (2 * parcels);
  constexpr auto prefix = 2 + (2 * length);
  constexpr auto offset = (2 * size) - 3;
  constexpr Ring forward{.start = 0, .step = 1, .words = size};
  // R6 reaches zero on the second add. Only iteration three stores.
  cells.fill(0);
  initialize(core, image, forward, size, false);
  auto regs = core.registers();
  constexpr std::uint64_t one = 1U << 8;
  regs.pe[0].data[0][5] = one;
  constexpr std::uint64_t minus_two = 0xfffffffe;
  regs.pe[0].data[0][6] = minus_two << 8;
  core.set_registers(regs);
  Bank expected{};
  std::fill_n(expected.begin(), turns, sample);
  expected[size + 3] = sample;
  check(
      fixture::completed(core.run_until(core.state().progress.base_cycles + total), total, total) &&
          cells == expected,
      "A grouped predicate did not sample the previous turn's flags");
  cells.fill(0);
  initialize(core, image, forward, offset, true);
  const auto stopped = core.run_until_before_io(core.state().progress.base_cycles + total);
  check(fixture::completed(stopped, prefix, prefix) && stopped.before_owner_io &&
            core.registers().pc == target && cells.back() == sample && cells[2] == sample &&
            cells[3] == 0,
        "A changing indexed store crossed its first owner observation");
  initialize(core, image, forward, 2 * size, true);
  const auto failed = core.run_until(core.state().progress.base_cycles + total);
  check(failed.has_fault && failed.fault.address == target && failed.fault.instruction == indexed &&
            failed.progress.instructions == 2 && failed.progress.base_cycles == 2 &&
            core.registers().dag[0][2].index == first + 1,
        "An unmapped indexed store did not retain the preceding exchange");
  initialize(core, image, forward, 2 * size, false);
  check(fixture::completed(core.run_until(core.state().progress.base_cycles + total), total, total),
        "A suppressed store faulted");
}

void run(sharc::ExecutionMode mode, bool measure) {
  constexpr auto long_size = 32768U;
  const auto count = measure ? long_size - 1 : turns;
  const auto capacity = measure ? long_size : size;
  auto input = program({.count = count, .capacity = 2 * capacity});
  const sharc::CompileOptions options{.mode = mode,
                                      .callbacks = {},
                                      .mode1_context = circular,
                                      .owner_io_boundaries = true,
                                      .local_cycle_fences = true};
  const auto begin = Clock::now();
  const auto native = sharc::Core::compile(input.code, options);
  const auto preparation = std::chrono::duration<double>(Clock::now() - begin);
  Bank cells{};
  std::vector<std::uint32_t> words(measure ? 2 * capacity : 0);
  auto backing = measure ? std::span(words) : std::span<std::uint32_t>(cells);
  auto memory = input.memory(storage, std::as_writable_bytes(backing));
  memory.io.write =
      [](void *, sharc::MemorySpace, sharc::MemoryView, std::uint32_t, std::uint64_t) noexcept {
        return false;
      };
  memory.io.read =
      [](void *, sharc::MemorySpace, sharc::MemoryView, std::uint32_t, std::uint64_t &) noexcept {
        return false;
      };
  sharc::Core core(memory, mode);
  if (!measure) {
    constexpr std::array rings{Ring{.start = 0, .step = 1, .words = size},
                               Ring{.start = size - 1, .step = descending, .words = size},
                               Ring{.start = 2, .step = 1, .words = 4},
                               Ring{.start = 1, .step = descending, .words = 4},
                               Ring{.start = 0, .step = 2, .words = size},
                               Ring{.start = size - 1, .step = 0, .words = size}};
    for (const auto ring : rings) {
      prefixes(core, native, cells, ring, false);
      prefixes(core, native, cells, ring, true);
    }
    boundaries(core, native, cells);
    auto paired = options;
    paired.mode1_context = circular | simd;
    const auto image = sharc::Core::compile(input.code, paired);
    constexpr Ring even{.start = 0, .step = 2, .words = size, .paired = true};
    prefixes(core, image, cells, even, true);
    prefixes(core, image, cells, even, false);
    return;
  }
  std::cout << "preparation_s=" << preparation.count()
            << " native_bytes=" << native.report().native_bytes
            << " bitcode_bytes=" << sharc::Core::lower(input.code, options).bitcode().size()
            << '\n';
  auto expected = words;
  std::ranges::fill(expected, sample);
  expected[capacity - 1] = expected[capacity] = 0;
  const auto instructions = 1 + (count * length);
  constexpr unsigned repetitions = 10;
  constexpr unsigned interval = 61;
  for (unsigned repetition = 0; repetition < repetitions; ++repetition) {
    initialize(core, native, Ring{.start = 0, .step = 1, .words = capacity}, capacity, true);
    std::ranges::fill(words, 0);
    const auto now = core.state().progress.base_cycles;
    const auto start = Clock::now();
    for (unsigned clock = 0; clock < instructions; clock += interval) {
      const auto end = std::min(clock + interval, instructions);
      const auto result =
          core.run_until_before_io(now + end, sharc::OwnerIoPolicy::local_callbacks);
      check(fixture::completed(result, end - clock, end - clock),
            "Ring benchmark crossed an owner grant");
    }
    const auto elapsed = std::chrono::duration<double, std::nano>(Clock::now() - start);
    check(core.registers().pc == entry + ((length + 1) * parcels) &&
              core.registers().loop_address_depth == 0 &&
              core.registers().dag[0][2].index == first + count &&
              core.registers().dag[0][10].index == first + count &&
              core.registers().pe[0].data[0][4] == raw && words == expected,
          "Ring benchmark state or data mismatch");
    if (repetition != 0) {
      std::cout << "guest_instructions=" << instructions
                << " ns_per_gi=" << elapsed.count() / instructions << '\n';
    }
  }
}
}

int main(int argc, char **argv) {
  return fixture::run_test([&] {
    if (argc == 2 && std::string_view{argv[1]} == "--measure") {
      run(sharc::ExecutionMode::strict, true);
      return;
    }
    for (const auto mode : fixture::numeric_modes) { run(mode, false); }
  });
}
