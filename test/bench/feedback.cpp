// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"
#include "../support/word_space.hpp"
#include "reference.hpp"
#include "runner.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <sharc/core.hpp>
#include <sharc/memory.hpp>
#include <span>
#include <vector>

namespace {
using fixture::check;
constexpr std::uint32_t turns = 1'310'720;
constexpr std::uint32_t address = 0x90000, storage_id = 11;
constexpr std::uint32_t simd = 1U << 21, round32 = 1U << 16;
constexpr std::uint32_t word_count = 2 * turns, body = 8, sites = body + 2;
constexpr std::uint64_t instructions = (body * turns) + 2;
constexpr std::byte guard{0xa5};
using Words = std::vector<std::uint32_t>;

fixture::Program kernel() {
  const std::array<std::uint64_t, sites> words{0x0d0f00000008, // LCNTR = R15, DO store UNTIL LCE
                                               fixture::add(0, 0, 1), // R0 = R0 + R1
                                               0x013e000ca200,        // F2 = FLOAT R0
                                               0x013e00130324,        // F3 = F2 * F4
                                               0x013e00130567,        // F5 = F6 * F7
                                               0x013e00081635,        // F6 = F3 + F5
                                               0x013e00082863,        // F8 = F6 - F3
                                               0x013e000c9980,        // R9 = FIX F8
                                               0x503e84800000,        // store: DM(I0,M0) = R9
                                               0};                    // NOP
  fixture::Program program(words);
  auto &layout = program.code.variants[0].layout;
  layout.ordinary_regions = true;
  layout.regions.push_back(fixture::normal_region(0, fixture::word_count, storage_id));
  return program;
}

sharc::Registers initial(bool narrow) {
  constexpr std::uint64_t ramp = 0x00fffffc00;
  constexpr std::uint64_t negative_ramp = 0xff00000400;
  constexpr std::uint64_t positive_step = 0x500;
  constexpr std::uint64_t negative_step = 0xfffffff900;
  constexpr std::uint64_t five_eighths = 0x3f20000000;
  constexpr std::uint64_t three_eighths = 0x3ec0000000;
  constexpr std::uint64_t first = 0x4b80000180;
  constexpr std::uint64_t second = 0xcb80000080;
  sharc::Registers state;
  state.pc = fixture::code_address;
  state.mode1 = simd | (narrow ? round32 : 0U);
  state.dag[0][0] = {.index = address, .modifier = 2};
  state.pe[0].data[0] = {ramp, positive_step, 0, 0, five_eighths, 0, first, three_eighths};
  state.pe[1].data[0] = {
      negative_ramp, negative_step, 0, 0, five_eighths, 0, second, three_eighths};
  state.pe[0].data[0][15] = std::uint64_t{turns} << 8;
  return state;
}

sharc::Registers expected(sharc::Registers state, const bench::Feedback &answer) {
  constexpr auto counted = 0xef000000U;
  constexpr auto empty = (1U << 22) | (1U << 26);
  constexpr auto positive = 0x400U;
  constexpr auto negative = 0x444U;
  state.pc_stack[0] = state.pc + 1;
  state.loop_address_stack[0] = counted | (state.pc + body);
  state.lcntr = turns;
  state.dag[0][0].index += word_count;
  state.pe[0].stky = empty;
  for (unsigned i = 0; i < 2; ++i) {
    std::ranges::copy(answer[i], state.pe[i].data[0].begin());
    state.pe[i].astat = i == 0 ? positive : negative;
  }
  fixture::boundary(state, {.pc = state.pc + sites, .clock = instructions});
  return state;
}

void run(sharc::ExecutionMode mode,
         bench::Options options,
         const sharc::NativeImage &native,
         fixture::Program &program,
         bool narrow,
         bool preflight) {
  const bench::WordSpace output;
  const auto range = output.at(address - 1, (word_count + 2) * sizeof(std::uint32_t));
  std::ranges::fill(range, guard);
  auto memory = program.memory(storage_id, output.all());
  sharc::Core core(memory, mode);
  const auto start = initial(narrow);
  fixture::install(core, native, start);
  const auto saved = core.save();
  const auto strict = narrow ? bench::Precision::round32 : bench::Precision::extended;
  const auto precision = mode == sharc::ExecutionMode::strict ? strict : bench::Precision::fast;
  Words words(word_count);
  const auto answer = bench::feedback(words, precision);
  // First inputs are 2^24+1 and -(2^24+3). The initial feedback magnitudes
  // put the other half-way case in each lane, separating all three answers.
  constexpr std::array<std::array<std::uint32_t, 2>, 3> first{
      {{0x00600001, 0xffa00000}, {0x00600000, 0xffa00001}, {0x00600002, 0xffa00000}}};
  check(std::ranges::equal(first[static_cast<unsigned>(precision)], std::span(words).first<2>()),
        "feedback first-pair anchor differs");
  const auto finish = expected(start, answer);
  auto verify = [&](const sharc::RunResult &result) {
    check(fixture::completed(result, instructions, instructions) &&
              result.execution == sharc::ExecutionState::stopped &&
              core.state().progress == result.progress,
          "feedback did not finish on the expected boundary");
    check(core.registers() == finish, "feedback state, status or loop differs");
    output.check_words(address, words, "feedback output differs");
    output.check_guards(address - 1, address + word_count, guard, "feedback guard differs");
  };
  if (preflight) {
    verify(core.run(instructions));
    return;
  }
  Words other(word_count);
  bench::sample(
      {.name = narrow ? "Feedback32" : "Feedback40",
       .mode = mode,
       .memory_mode = options.memory_mode,
       .progress = {.instructions = instructions, .base_cycles = instructions},
       .prepared_instructions = sites},
      native,
      core,
      options.measure,
      [&] {
        core.restore(saved);
        std::ranges::fill(range, guard);
      },
      verify,
      [&] {
        const auto begin = bench::Clock::now();
        const auto result = bench::feedback(other, precision);
        const auto end = bench::Clock::now();
        check(result == answer && other == words, "feedback reference changed");
        return bench::nanoseconds(begin, end);
      });
}
} // namespace

int main(int argc, char **argv) {
  return fixture::run_test([&] {
    const auto options = bench::start(argc, argv);
    auto program = kernel();
    constexpr auto modes = fixture::numeric_modes;
    auto prepare = [&](sharc::ExecutionMode mode) {
      return sharc::Core::compile(program.code,
                                  {.mode = mode,
                                   .memory_mode = options.memory_mode,
                                   .callbacks = {},
                                   .mode1_contexts = std::vector{simd, simd | round32}});
    };
    const std::array images{prepare(modes[0]), prepare(modes[1])};
    for (const bool preflight : {true, false}) {
      if (preflight && !options.measure) { continue; }
      for (unsigned i = 0; i < modes.size(); ++i) {
        for (const bool narrow : {false, true}) {
          run(modes[i], options, images[i], program, narrow, preflight);
        }
      }
    }
  });
}
