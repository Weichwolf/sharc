// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <ratio>
#include <sharc/core.hpp>
#include <sharc/memory.hpp>
#include <span>
#include <string_view>
#include <vector>

namespace {
using fixture::check;
using Clock = std::chrono::steady_clock;
constexpr std::uint32_t base = 0x90000, storage = 32, banks = 16, block = 128;
constexpr std::uint32_t owner_address = 0x1000, pattern = 0x12340000;
constexpr std::uint64_t load = 0xa00000000000, store = 0xa10000000000;
constexpr std::uint64_t add_two = 0x160000000002, sub_two = 0x1600fffffffe;
constexpr std::uint64_t jump = 0x063e00000000 | fixture::code_address;

// Copy words 0 and 2 to words 1 and 3 in every bank. Both halves use
// the same offsets relative to I0. Include the two DAG latency slots.
std::vector<std::uint64_t> program() {
  std::vector<std::uint64_t> code;
  for (const auto modify : {add_two, sub_two}) {
    for (unsigned i = 0; i < banks; ++i) {
      code.push_back(load | (std::uint64_t{i} * block));
      code.push_back(store | ((std::uint64_t{i} * block) + 1));
    }
    code.insert(code.end(), {modify, 0, 0});
  }
  code.push_back(jump);
  return code;
}

// DM stores R4. PM loads R4 from the same storage, after DM. Reversing
// the banks makes a SIMD pair that straddles two banks non-contiguous.
void paired_windows(sharc::ExecutionMode mode) {
  constexpr std::uint64_t parallel = 0x34c89a001401;
  constexpr unsigned simd = 1U << 21;
  constexpr std::uint32_t first = base + 3;
  constexpr unsigned denied = banks / 2;
  constexpr unsigned extension = 0xff;
  fixture::Program input(std::array{parallel});
  auto &layout = input.code.variants.front().layout;
  layout.ordinary_regions = true;
  const auto physical = [](unsigned index) {
    return ((banks - 1 - (index / block)) * block) + (index % block);
  };
  for (unsigned bank = 0; bank < banks; ++bank) {
    auto region = fixture::normal_region(first + (bank * block), block, storage);
    region.byte_offset = std::uint64_t{physical(bank * block)} * sizeof(std::uint32_t);
    layout.regions.push_back(region);
    region.space = sharc::MemorySpace::program;
    region.readable = bank != denied;
    layout.regions.push_back(region);
  }
  const auto native = sharc::Core::compile(
      input.code,
      {.mode = mode, .callbacks = {}, .mode1_context = simd, .owner_io_boundaries = true});
  constexpr std::array<std::uint32_t, 2> payload{11, 12};
  constexpr unsigned last = (banks * block) - 1;
  constexpr unsigned boundary = denied * block;
  // Unaligned first page, interior pair, page boundary, bank boundary,
  // first and last words of an unreadable bank and the end of storage.
  for (const auto offset :
       {0U, 6U, 12U, block - 1, boundary - 1, boundary, boundary + block - 1, last - 1, last}) {
    std::array<std::uint32_t, std::size_t{banks} * block> words{};
    auto expected = words;
    sharc::Core core(input.memory(storage, std::as_writable_bytes(std::span(words))), mode);
    sharc::Registers before;
    before.pc = fixture::code_address;
    before.mode1 = simd;
    for (const unsigned index : {2U, 10U}) {
      before.dag[0][index].index = first + offset;
      before.dag[0][index + 1].modifier = 2;
    }
    for (unsigned lane = 0; lane < 2; ++lane) {
      before.pe[lane].data[0][0] = 2U << 8;
      before.pe[lane].data[0][1] = 3U << 8;
      before.pe[lane].data[0][4] = (std::uint64_t{payload[lane]} << 8) | extension;
    }
    fixture::install(core, native, before);
    const auto result = core.run_until_before_io(1);
    if (offset == last || (offset + 1 >= boundary && offset < boundary + block)) {
      const auto reason = offset == last ? sharc::FaultReason::unsupported_feature
                                         : sharc::FaultReason::access_fault;
      check(result.has_fault && result.fault.reason == reason &&
                result.progress == sharc::Progress{} && core.registers() == before &&
                words == expected,
            "Invalid parallel pair changed state before both buses were resolved");
      continue;
    }
    for (unsigned lane = 0; lane < 2; ++lane) {
      expected[physical(offset + lane)] = payload[lane];
      before.pe[lane].data[0][4] = std::uint64_t{payload[lane]} << 8;
    }
    before.dag[0][2].index += 2;
    before.dag[0][10].index += 2;
    fixture::boundary(before, {.pc = before.pc + 1, .clock = 1});
    check(fixture::completed(result, 1, 1) && core.registers() == before && words == expected,
          "Direct and split SIMD pairs must preserve DM before PM and both address updates");
  }
}

using Ram = std::array<std::uint32_t, std::size_t{banks} * block>;

struct Transfer {
  Ram &words;
  std::uint64_t scheduled;
  bool delivered{};

  static std::uint64_t commit(void *owner, std::uint64_t deadline, std::uint64_t settled) noexcept {
    auto &self = *static_cast<Transfer *>(owner);
    if (self.delivered || deadline != self.scheduled || settled != deadline) { return 0; }
    self.delivered = true;
    self.words[((banks - 1) * block) + 2] = pattern ^ block;
    return 0;
  }
};

// Single-step a complete turn and compare every prefix with both a direct
// deadline and an owner stop in a larger grant. The last store must see
// the local transfer only when it precedes the corresponding load.
void check_prefixes(sharc::Core &core, Ram &words, std::size_t length) {
  const auto initial = words;
  const auto start = core.save();
  constexpr auto local = sharc::OwnerIoPolicy::local_callbacks;
  const auto finish = length + 3;
  for (std::size_t cut = 1; cut < length; ++cut) {
    check(fixture::completed(core.run(1), 1, 1), "Bank prefix did not single step");
    const auto step = core.save();
    const auto expected = core.state();
    const auto ram = words;
    core.restore(start);
    words = initial;
    const auto capped = core.run_until_before_io(cut, local);
    check(fixture::completed(capped, cut, cut) && capped.last_instruction_start == cut - 1 &&
              core.state() == expected && words == ram,
          "Bounded run changed prefix or issue clock");

    core.restore(start);
    words = initial;
    Transfer owner{.words = words, .scheduled = cut};
    const auto stopped = core.run_until_before_io(
        finish, local, {.context = &owner, .advance = Transfer::commit, .first = cut});
    auto changed = ram;
    changed[((banks - 1) * block) + 2] = pattern ^ block;
    check(owner.delivered && fixture::completed(stopped, cut, cut) &&
              stopped.last_instruction_start == cut - 1 && core.state() == expected &&
              words == changed,
          "Run crossed a local publication");
    const auto resumed = core.run_until_before_io(finish, local);
    constexpr auto source = ((banks - 1) * block) + 2;
    constexpr auto last_load = (4 * banks) + 1;
    check(fixture::completed(resumed, length - cut, finish - cut) &&
              words[source + 1] == (cut <= last_load ? pattern ^ block : initial[source]),
          "Resume missed or repeated the final load");
    core.restore(step);
    words = ram;
  }
  core.restore(start);
  words = initial;
}

void finite_banks(sharc::ExecutionMode mode, bool measure) {
  const auto code = program();
  fixture::Program input(code);
  auto &layout = input.code.variants.front().layout;
  layout.ordinary_regions = true;
  layout.regions.push_back({.first = owner_address, .count = 16, .byte_stride = 4});
  for (unsigned bank = 0; bank < banks; ++bank) {
    auto region = fixture::normal_region(base + (bank * block), block, storage);
    region.byte_offset = std::uint64_t{bank} * block * sizeof(std::uint32_t);
    layout.regions.push_back(region);
  }
  Ram initial{};
  for (unsigned i = 0; i < initial.size(); ++i) { initial[i] = pattern + i; }
  auto expected = initial;
  for (unsigned bank = 0; bank < banks; ++bank) {
    for (const unsigned offset : {0U, 2U}) {
      const auto from = (bank * block) + offset;
      expected[from + 1] = initial[from];
    }
  }
  const sharc::CompileOptions options{.mode = mode,
                                      .callbacks = {},
                                      .mode1_context = 0,
                                      .owner_io_boundaries = true,
                                      .local_cycle_fences = true};
  const auto start = Clock::now();
  const auto native = sharc::Core::compile(input.code, options);
  const auto preparation = std::chrono::duration<double>(Clock::now() - start);
  if (measure) {
    std::cout << "preparation_s=" << preparation.count()
              << " native_bytes=" << native.report().native_bytes
              << " bitcode_bytes=" << sharc::Core::lower(input.code, options).bitcode().size()
              << '\n';
  }
  auto words = initial;
  sharc::Core core(input.memory(storage, std::as_writable_bytes(std::span(words))), mode);
  sharc::Registers before;
  before.pc = fixture::code_address;
  before.dag[0][0].index = base;
  fixture::install(core, native, before);
  if (!measure) { check_prefixes(core, words, code.size()); }
  const auto state = core.save();
  constexpr std::uint64_t measured_turns = 65'536;
  for (unsigned rep = 0; rep < (measure ? 10U : 1U); ++rep) {
    core.restore(state);
    words = initial;
    const auto turns = rep == 0 ? 1U : measured_turns;
    const auto count = turns * code.size();
    const auto begin = Clock::now();
    const auto result = core.run(count);
    const auto elapsed = std::chrono::duration<double, std::nano>(Clock::now() - begin);
    check(fixture::completed(result, count, count + (turns * 3)) &&
              core.registers().pc == before.pc && core.registers().dag[0][0].index == base &&
              core.registers().pe[0].data[0][0] ==
                  (std::uint64_t{expected[((banks - 1) * block) + 2]} << 8) &&
              words == expected,
          "Finite bank copy missed the address update, final register, memory or cycle count");
    if (rep != 0) {
      std::cout << "guest_instructions=" << count
                << " ns_per_gi=" << elapsed.count() / static_cast<double>(count) << '\n';
    }
  }
}
}

int main(int argc, char **argv) {
  return fixture::run_test([&] {
    const bool measure = argc == 2 && std::string_view(argv[1]) == "--measure";
    check(argc == 1 || measure, "Usage: sharc_finite_banks_test [--measure]");
    if (measure) {
      finite_banks(sharc::ExecutionMode::strict, true);
      return;
    }
    for (const auto mode : fixture::numeric_modes) {
      paired_windows(mode);
      finite_banks(mode, false);
    }
  });
}
