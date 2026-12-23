// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <algorithm>
#include <array>
#include <bit>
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
#include <utility>
#include <vector>

namespace {

using fixture::check;
constexpr auto start = fixture::code_address;
constexpr std::uint32_t visa_linear_entry = 0x1203d0;
constexpr std::uint64_t read_fetch = 0x763e00000000;  // R0 = FADDR.
constexpr std::uint64_t read_decode = 0x760080800000; // IF EQ R1 = DADDR.
constexpr std::uint64_t write_fetch = 0x703e30000000; // FADDR = R0.
constexpr std::uint64_t nop = 0;
constexpr std::uint32_t simd = 1U << 21;
constexpr std::uint32_t zero = 1U;
constexpr std::uint64_t initial = 0x52;
constexpr std::uint64_t expected_fetch = 0x10400;
constexpr std::uint64_t expected_decode = 0x10300;
constexpr std::uint64_t delayed_jump = 0x063e04000105;
constexpr std::uint64_t delayed_jump_eq = 0x060004000105;
constexpr std::uint64_t count_twice = 0x0c0002000005;
constexpr unsigned full_instruction_bits = 48;
constexpr std::array linear{read_fetch, read_decode, nop, nop, nop};
constexpr std::array delay{delayed_jump, read_decode, nop, nop, nop, nop};
constexpr std::array loop{count_twice, read_fetch, nop, nop, nop, nop, nop};
constexpr std::uint32_t dm_base = 0x90000, dm_id = 11;
constexpr unsigned dm_cells = 6;
constexpr std::uint32_t untouched_word = 0xa5a5a5a5;
constexpr std::uint64_t store_fetch = 0x116000090000;        // DM(0x90000) = FADDR.
constexpr std::uint64_t absolute_decode = 0x116100090000;    // DM(0x90000) = DADDR.
constexpr std::uint64_t store_decode = 0x52c0b0800000;       // IF EQ DM(I1,M3) = DADDR.
constexpr std::uint64_t premodified_decode = 0x42c0b0800000; // IF EQ DM(M3,I1) = DADDR.
constexpr std::uint64_t indexed_fetch = 0xa160fffffffc;      // DM(-4,I0) = FADDR.
constexpr std::uint64_t indexed_decode = 0xa36100000002;     // DM(2,I1) = DADDR.
constexpr std::uint64_t program_store = 0x136000090000;
constexpr std::uint64_t load_fetch = 0x106000090000;
constexpr std::uint64_t long_store = 0x52c0f0800000;

void check_read_only(const sharc::CompileOptions &options) {
  const fixture::Program program(std::array{write_fetch});
  try {
    static_cast<void>(sharc::Core::lower(program.code, options));
  } catch (const sharc::PreparationError &error) {
    const auto &fault = error.fault();
    check(fault.address == start && fault.instruction == write_fetch &&
              fault.instruction_bits == full_instruction_bits,
          "A read-only FADDR write lost its raw instruction or PC");
    return;
  }
  throw std::runtime_error("Accepted a write to FADDR");
}

struct LinearCase {
  std::uint32_t mode{};
  unsigned predicates{};
};

void verify_linear(sharc::Core &core, LinearCase input) {
  const auto [mode, predicates] = input;
  core.reset(start);
  auto registers = core.registers();
  registers.mode1 = mode;
  for (unsigned lane = 0; lane < 2; ++lane) {
    auto &peer = registers.pe[lane];
    peer.astat = (predicates & (1U << lane)) != 0 ? zero : 0;
    peer.data[0][0] = peer.data[0][1] = initial;
  }
  core.set_registers(registers);
  const auto snapshot = core.save();
  for (const bool grouped : {false, true}) {
    core.restore(snapshot);
    if (grouped) {
      check(fixture::completed(core.run(2), 2, 2), "A native pair changed pipeline read timing");
    } else {
      check(fixture::completed(core.run(1), 1, 1) && fixture::completed(core.run(1), 1, 1),
            "A scalar bound changed pipeline read timing");
    }
    const auto &result = core.registers();
    for (unsigned lane = 0; lane < 2; ++lane) {
      const auto &peer = result.pe[lane];
      const bool active = lane == 0 || mode == simd;
      const bool decode = active && (predicates & (1U << lane)) != 0;
      check(peer.data[0][0] == (active ? expected_fetch : initial) &&
                peer.data[0][1] == (decode ? expected_decode : initial) &&
                peer.astat == registers.pe[lane].astat,
            "Classic FADDR or DADDR lost the sampled address, predicate or raw lane");
    }
    check(result.pc == start + 2, "Pipeline address read moved the continuation");
  }
}

void verify_held(sharc::Core &core, std::uint64_t instruction, bool delayed) {
  core.reset(start);
  auto registers = core.registers();
  registers.pe[0].astat = zero;
  registers.pe[0].data[0][0] = registers.pe[0].data[0][1] = initial;
  core.set_registers(registers);
  const auto result = core.run(32);
  const auto &fault = result.fault;
  const auto data = core.registers().pe[0].data[0];
  if (!result.has_fault || result.progress.instructions != 1 ||
      fault.reason != sharc::FaultReason::unsupported_feature || fault.address != start + 1 ||
      fault.instruction != instruction || fault.instruction_bits != full_instruction_bits ||
      data[0] != initial || data[1] != initial) {
    const std::string_view context = delayed ? "Delayed JUMP" : "Counted DO";
    throw std::runtime_error(std::string(context) +
                             ": expected the second instruction to refuse; " + "retired " +
                             std::to_string(result.progress.instructions) + ", PC " +
                             std::to_string(core.registers().pc) + ", " + fault.detail);
  }
  if (delayed) {
    core.reset(start);
    auto skipped = core.registers();
    skipped.pe[0].astat = 0;
    core.set_registers(skipped);
    check(fixture::completed(core.run(2), 2, 2) && core.registers().pc == start + 2,
          "A skipped predicate should leave the pending delayed JUMP executable");
  }
}

static_assert(std::endian::native == std::endian::little);
using DmWords = std::array<std::uint32_t, dm_cells>;

void verify_dm_linear(sharc::Core &core, DmWords &ram, LinearCase input, bool premodified) {
  constexpr std::uint32_t negative_modifier = 0xfffffffe;
  const auto [mode, predicates] = input;
  core.reset(start);
  auto before = core.registers();
  before.mode1 = mode;
  before.dag[0][1].index = dm_base + (premodified ? 4U : 2U);
  before.dag[0][3].modifier = premodified ? negative_modifier : 2U;
  before.pe[0].astat = predicates & 1U;
  before.pe[1].astat = predicates >> 1U;
  core.set_registers(before);
  ram.fill(untouched_word);
  const auto seed = ram;
  const auto beginning = core.save();
  auto expected = seed;
  const bool both_lanes = mode == simd;
  const auto selected = predicates & (both_lanes ? 3U : 1U);
  auto expected_dag = before.dag;
  if (!premodified && selected != 0) { expected_dag[0][1].index += 2; }
  expected[0] = start + 4;
  if (both_lanes) { expected[1] = start + 4; }
  for (unsigned lane = 0; lane < 2; ++lane) {
    if ((selected & (1U << lane)) != 0) { expected[2 + lane] = start + 3; }
  }
  for (const bool grouped : {false, true}) {
    core.restore(beginning);
    ram = seed;
    if (grouped) {
      check(fixture::completed(core.run(2), 2, 2), "A grouped DM sample changed retirement");
    } else {
      check(fixture::completed(core.run(1), 1, 1) && fixture::completed(core.run(1), 1, 1),
            "A bounded DM sample changed retirement");
    }
    const auto &after = core.registers();
    check(ram == expected && after.pc == start + 2 && after.dag == expected_dag &&
              after.pe[0].astat == before.pe[0].astat && after.pe[1].astat == before.pe[1].astat,
          "A DM pipeline sample changed its address, selected memory lane or postmodify");
  }
}

void verify_dm_held(sharc::Core &core, DmWords &ram, bool delayed) {
  core.reset(start);
  auto state = core.registers();
  state.pe[0].astat = zero;
  state.dag[0][1].index = dm_base;
  state.dag[0][3].modifier = 2;
  core.set_registers(state);
  ram.fill(untouched_word);
  const auto seed = ram;
  const auto exit = core.run(32);
  check(exit.has_fault && exit.fault.reason == sharc::FaultReason::unsupported_feature &&
            exit.fault.address == start + 1 &&
            exit.fault.instruction == (delayed ? store_decode : store_fetch) &&
            exit.fault.instruction_bits == full_instruction_bits &&
            exit.progress.instructions == 1 && ram == seed &&
            core.registers().dag[0][1].index == dm_base,
        "A DM pipeline sample with a pending redirect reached memory");
  if (delayed) {
    core.reset(start);
    state.pe[0].astat = 0;
    core.set_registers(state);
    check(fixture::completed(core.run(2), 2, 2) && ram == seed &&
              core.registers().dag[0][1].index == dm_base,
          "A false delayed store predicate wrote a DM word or modified its index");
  }
}

void verify_register_delay_slots(sharc::Core &core, bool fetch_in_second_slot, std::uint32_t mode) {
  constexpr unsigned extension_bits = 8;
  constexpr auto target = start + 5;
  core.reset(start);
  auto before = core.registers();
  before.mode1 = mode;
  before.pe[0].astat = zero;
  before.pe[1].astat = mode == simd ? zero : 0;
  for (auto &peer : before.pe) { peer.data[0][0] = peer.data[0][1] = initial; }
  core.set_registers(before);
  const auto clock = core.state().progress.base_cycles;
  const auto start_state = core.save();
  const auto fetch = std::uint64_t{target + (fetch_in_second_slot ? 2U : 1U)} << extension_bits;
  const auto decode = fetch_in_second_slot ? initial : std::uint64_t{target} << extension_bits;
  check(fixture::completed(core.run(3), 3, 4) && core.registers().pc == target &&
            core.registers().pe[0].data[0][0] == fetch &&
            core.registers().pe[0].data[0][1] == decode &&
            core.registers().pe[1].data[0][0] == (mode == simd ? fetch : initial) &&
            core.registers().pe[1].data[0][1] == (mode == simd ? decode : initial) &&
            core.registers().pe[0].astat == before.pe[0].astat &&
            core.registers().pe[1].astat == before.pe[1].astat,
        "A Classic register move changed a redirected sample, its SIMD predicate or status");
  const auto completed = core.state();
  core.restore(start_state);
  check(fixture::completed(core.run_until(clock + 2), 2, 2) && core.registers().pc == start + 2 &&
            core.registers().pe[0].data[0][0] == (fetch_in_second_slot ? initial : fetch) &&
            core.registers().pe[0].data[0][1] == initial,
        "The two delay slots sampled the pipeline out of order");
  const auto second_slot = core.save();
  for (unsigned replay = 0; replay < 2; ++replay) {
    core.restore(second_slot);
    check(fixture::completed(core.run_until(clock + 4), 1, 2) && core.state() == completed,
          "The second-slot register sample changed when its redirect was restored");
  }

  core.reset(start);
  // The branch requires both SIMD predicates. The register move still
  // samples each lane's own predicate after the rejected branch.
  before.pe[0].astat = mode == simd ? zero : 0;
  before.pe[1].astat = 0;
  core.set_registers(before);
  const auto linear = std::uint64_t{start + (fetch_in_second_slot ? 6U : 5U)} << extension_bits;
  const auto linear_decode =
      mode == simd && !fetch_in_second_slot ? std::uint64_t{start + 4U} << extension_bits : initial;
  check(fixture::completed(core.run(3), 3, 3) && core.registers().pc == start + 3 &&
            core.registers().pe[0].data[0][0] == linear &&
            core.registers().pe[1].data[0][0] == (mode == simd ? linear : initial) &&
            core.registers().pe[0].data[0][1] == linear_decode &&
            core.registers().pe[1].data[0][1] == initial,
        "An untaken JUMP redirected the next register sample");
}

void verify_register_delay_programs(const sharc::CompileOptions &options,
                                    bool prepare_only,
                                    bool install_only) {
  for (const bool fetch_in_second_slot : {false, true}) {
    fixture::Program program(std::array{delayed_jump_eq,
                                        fetch_in_second_slot ? nop : read_fetch,
                                        fetch_in_second_slot ? read_fetch : read_decode,
                                        nop,
                                        nop,
                                        nop});
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto native = sharc::Core::compile(program.code, options);
    sharc::Core core(program.memory(), options.mode);
    core.reset(start);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    if (install_only) { continue; }
    for (const auto mode : {0U, simd}) {
      verify_register_delay_slots(core, fetch_in_second_slot, mode);
    }
  }
}

void verify_dm_delayed(sharc::Core &core,
                       DmWords &ram,
                       bool fetch_in_second_slot,
                       std::uint32_t mode) {
  constexpr auto target = start + 5;
  constexpr auto index = dm_base + 2;
  core.reset(start);
  auto before = core.registers();
  before.mode1 = mode;
  before.dag[0][1].index = index;
  before.dag[0][3].modifier = 2;
  before.pe[0].astat = before.pe[1].astat = zero;
  core.set_registers(before);
  ram.fill(untouched_word);
  const auto seed = ram;
  const auto beginning = core.save();
  auto expected = seed;
  const auto fetch = target + (fetch_in_second_slot ? 2U : 1U);
  expected[0] = fetch;
  if (mode == simd) { expected[1] = fetch; }
  if (!fetch_in_second_slot) {
    expected[2] = target;
    if (mode == simd) { expected[3] = target; }
  }

  check(fixture::completed(core.run(3), 3, 4) && ram == expected && core.registers().pc == target &&
            core.registers().dag[0][1].index == index + (fetch_in_second_slot ? 0U : 2U),
        "A grouped DM delay-slot sample lost the redirected address or retirement");
  core.restore(beginning);
  ram = seed;
  check(fixture::completed(core.run(1), 1, 1) && ram == seed && core.registers().pc == start + 1,
        "The delayed JUMP touched DM before its first slot");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == start + 2,
        "The first DM delay slot lost the following slot");
  const auto next = core.save();
  const auto prefix = ram;
  const auto first_fetch = fetch_in_second_slot ? untouched_word : fetch;
  check(prefix[0] == first_fetch && prefix[1] == (mode == simd ? first_fetch : untouched_word) &&
            prefix[2] == untouched_word && prefix[3] == untouched_word,
        "The first slot used the second slot's address or issued its store early");
  for (int replay = 0; replay < 2; ++replay) {
    core.restore(next);
    ram = prefix;
    check(fixture::completed(core.run(1), 1, 2) && ram == expected && core.registers().pc == target,
          "Replaying the second DM store changed the sample or delayed refill");
  }
  core.reset(start);
  before.pe[0].astat = before.pe[1].astat = 0;
  core.set_registers(before);
  ram = seed;
  auto expected_linear = seed;
  const auto linear_fetch = start + (fetch_in_second_slot ? 6U : 5U);
  expected_linear[0] = linear_fetch;
  if (mode == simd) { expected_linear[1] = linear_fetch; }
  check(fixture::completed(core.run(3), 3, 3) && ram == expected_linear &&
            core.registers().pc == start + 3 && core.registers().dag[0][1].index == index,
        "An untaken delayed jump redirected a DM sample or changed the predicate");
}

void verify_dm_delayed_programs(const sharc::CompileOptions &options,
                                bool prepare_only,
                                bool install_only) {
  for (const bool fetch_in_second_slot : {false, true}) {
    const std::array words{delayed_jump_eq,
                           fetch_in_second_slot ? nop : store_fetch,
                           fetch_in_second_slot ? store_fetch : store_decode,
                           nop,
                           nop,
                           nop};
    fixture::Program program(words);
    program.code.variants.front().layout.regions.push_back(
        fixture::normal_region(dm_base, dm_cells, dm_id));
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto native = sharc::Core::compile(program.code, options);
    DmWords ram{};
    sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
    core.reset(start);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    if (install_only) { continue; }
    for (const auto mode : {0U, simd}) { verify_dm_delayed(core, ram, fetch_in_second_slot, mode); }
  }
}

struct IndexedSample {
  bool taken;
  std::uint32_t fetch, decode, continuation;
  unsigned clocks;
};

constexpr std::array indexed_samples{IndexedSample{.taken = false,
                                                   .fetch = start + 5,
                                                   .decode = start + 4,
                                                   .continuation = start + 3,
                                                   .clocks = 3},
                                     IndexedSample{.taken = true,
                                                   .fetch = start + 6,
                                                   .decode = start + 5,
                                                   .continuation = start + 5,
                                                   .clocks = 4}};

void verify_indexed_samples(sharc::Core &core,
                            DmWords &ram,
                            std::uint32_t mode,
                            IndexedSample sample) {
  core.reset(start);
  auto initial_state = core.registers();
  initial_state.mode1 = mode;
  initial_state.dag[0][0].index = dm_base + 4;
  initial_state.dag[0][1].index = dm_base;
  initial_state.pe[0].astat = initial_state.pe[1].astat = sample.taken ? zero : 0U;
  core.set_registers(initial_state);
  ram.fill(untouched_word);
  const auto beginning = core.save();
  const auto deadline = core.state().progress.base_cycles + sample.clocks;
  auto expected = ram;
  expected[0] = sample.fetch;
  expected[2] = sample.decode;
  if (mode == simd) {
    expected[1] = sample.fetch;
    expected[3] = sample.decode;
  }
  check(fixture::completed(core.run(3), 3, sample.clocks) && ram == expected &&
            core.registers().pc == sample.continuation && core.registers().dag == initial_state.dag,
        "An indexed DM store lost its pipeline address, lane or unmodified DAG");
  const auto completed = core.state();
  core.restore(beginning);
  ram.fill(untouched_word);
  check(fixture::completed(core.run_until(deadline), 3, sample.clocks) && ram == expected &&
            core.state() == completed,
        "The exact clock bound changed the indexed DM slots or final clock");
  core.restore(beginning);
  ram.fill(untouched_word);
  check(fixture::completed(core.run(1), 1, 1) && ram[0] == untouched_word &&
            core.registers().pc == start + 1,
        "The delayed jump wrote an indexed DM word before its first slot");
  check(fixture::completed(core.run(1), 1, 1) && ram[0] == sample.fetch &&
            ram[2] == untouched_word && core.registers().pc == start + 2,
        "The first indexed DM slot did not commit before the second");
  const auto second_slot = core.save();
  const auto prefix = ram;
  check(fixture::completed(core.run(1), 1, sample.clocks - 2) && ram == expected &&
            core.state() == completed,
        "Stepping changed the second indexed DM slot or delayed refill");
  core.restore(second_slot);
  ram = prefix;
  check(fixture::completed(core.run(1), 1, sample.clocks - 2) && ram == expected &&
            core.state() == completed,
        "A snapshot in the second indexed DM slot changed the final result");
}

void verify_dm_indexed(const sharc::CompileOptions &options, bool prepare_only, bool install_only) {
  const std::array words{delayed_jump_eq, indexed_fetch, indexed_decode, nop, nop, nop, nop};
  fixture::Program program(words);
  program.code.variants.front().layout.regions.push_back(
      fixture::normal_region(dm_base, dm_cells, dm_id));
  if (prepare_only) {
    static_cast<void>(sharc::Core::lower(program.code, options));
    return;
  }
  const auto native = sharc::Core::compile(program.code, options);
  DmWords ram{};
  sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
  core.reset(start);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  if (install_only) { return; }
  for (const auto mode : {0U, simd}) {
    for (const auto sample : indexed_samples) { verify_indexed_samples(core, ram, mode, sample); }
  }
}

void verify_dm_programs(const sharc::CompileOptions &options,
                        bool prepare_only,
                        bool install_only) {
  verify_dm_indexed(options, prepare_only, install_only);
  for (const auto word : {program_store, load_fetch, long_store}) {
    const fixture::Program program(std::array{word});
    const auto fault = fixture::refusal(program.code, "Accepted an unqualified pipeline transfer");
    check(fault.address == start && fault.instruction == word &&
              fault.instruction_bits == full_instruction_bits,
          "A rejected pipeline transfer lost its raw instruction or issuing PC");
  }
  constexpr std::array prefixes{std::array{store_fetch, store_decode},
                                std::array{store_fetch, premodified_decode},
                                std::array{delayed_jump, store_decode},
                                std::array{count_twice, store_fetch}};
  for (const auto &[first, second] : prefixes) {
    const std::array words{first, second, nop, nop, nop, nop, nop};
    fixture::Program program(words);
    program.code.variants.front().layout.regions.push_back(
        fixture::normal_region(dm_base, dm_cells, dm_id));
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto native = sharc::Core::compile(program.code, options);
    DmWords ram{};
    sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
    core.reset(start);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    if (install_only) { continue; }
    if (first != store_fetch) {
      verify_dm_held(core, ram, first == delayed_jump);
      continue;
    }
    for (const auto mode : {0U, simd}) {
      for (unsigned predicates = 0; predicates < 4; ++predicates) {
        verify_dm_linear(
            core, ram, {.mode = mode, .predicates = predicates}, second == premodified_decode);
      }
    }
  }
}

constexpr unsigned raw_bits = 8;
constexpr std::uint64_t one = std::uint64_t{1} << raw_bits;
constexpr std::uint64_t compute_field = 0x7fffff;
constexpr std::uint64_t always = std::uint64_t{31} << 33;
constexpr auto fetch_add = read_fetch | (fixture::add(2, 0, 3) & compute_field);
constexpr auto decode_add = read_decode | (fixture::add(1, 1, 3) & compute_field);
constexpr auto decode_slot_add = decode_add | always;
// R2 = LSHIFT R0 BY R3 (FADDR destination is also the shifter input).
constexpr auto fetch_shift = read_fetch | 0x200203;
// IF EQ R1 = LSHIFT R1 BY R3 (DADDR and the shifter both write R1).
constexpr auto decode_shift = read_decode | 0x200113;

void seed_parallel(sharc::Core &core,
                   LinearCase input,
                   std::uint32_t entry = start,
                   sharc::InstructionSet set = sharc::InstructionSet::isa) {
  core.reset(entry, set);
  auto state = core.registers();
  state.mode1 = input.mode;
  for (unsigned lane = 0; lane < 2; ++lane) {
    auto &peer = state.pe[lane];
    peer.astat = (input.predicates & (1U << lane)) != 0 ? zero : 0U;
    peer.data[0][0] = (1U + lane) * one;
    peer.data[0][1] = (4U + lane) * one;
    peer.data[0][2] = initial;
    peer.data[0][3] = 2 * one;
  }
  core.set_registers(state);
}

struct LinearPipelineStream {
  sharc::InstructionSet instruction_set;
  std::uint32_t entry, continuation, sampled_address;
  bool fetch{}, compact_successor{};

  [[nodiscard]] std::uint32_t successor() const {
    return entry + (instruction_set == sharc::InstructionSet::visa ? 3U : 1U);
  }
};

LinearPipelineStream full_width_stream(sharc::InstructionSet set, bool fetch) {
  if (set == sharc::InstructionSet::visa) {
    return {.instruction_set = set,
            .entry = visa_linear_entry,
            .continuation = visa_linear_entry + 6,
            .sampled_address = visa_linear_entry + (fetch ? 12U : 6U),
            .fetch = fetch};
  }
  return {.instruction_set = set,
          .entry = start,
          .continuation = start + 2,
          .sampled_address = start + (fetch ? 4U : 2U),
          .fetch = fetch};
}

void verify_pipeline_compute(sharc::Core &core,
                             LinearCase input,
                             const LinearPipelineStream &stream) {
  seed_parallel(core, input, stream.entry, stream.instruction_set);
  const auto fetch = stream.fetch;
  const auto before = core.registers();
  const auto saved = core.save();
  check(fixture::completed(core.run(1), 1, 1), "Parallel pipeline read changed its issue clock");
  const auto output = core.registers();
  const auto destination = fetch ? 0U : 1U;
  const auto address = std::uint64_t{stream.sampled_address} << raw_bits;
  for (unsigned lane = 0; lane < 2; ++lane) {
    const auto &initial_lane = before.pe[lane];
    const auto &actual = output.pe[lane];
    const bool active = lane == 0 || input.mode == simd;
    const bool selected = active && (fetch || (input.predicates & (1U << lane)) != 0);
    check(actual.data[0][destination] == (selected ? address : initial_lane.data[0][destination]) &&
              actual.data[0][2] == (fetch && selected ? (3U + lane) * one : initial) &&
              actual.astat == (selected ? 0U : initial_lane.astat) &&
              actual.stky == initial_lane.stky && actual.data[0][3] == 2 * one,
          "Pipeline read or parallel ADD changed its predicate, old operand or transfer priority");
  }
  check(output.pc == stream.successor() && fixture::completed(core.run(1), 1, 1) &&
            core.registers().pc == stream.continuation,
        "The continuation after a parallel pipeline read changed");
  const auto exact = core.state();
  core.restore(saved);
  check(fixture::completed(core.run(2), 2, 2) && core.state() == exact,
        "A grouped parallel pipeline sample changed the result or progress");
}

void verify_pipeline_compute_slots(sharc::Core &core, std::uint32_t mode) {
  seed_parallel(core, {.mode = mode, .predicates = 3U});
  constexpr auto target = start + 5;
  constexpr auto first = std::uint64_t{target + 1} << raw_bits;
  constexpr auto second = std::uint64_t{target} << raw_bits;
  check(fixture::completed(core.run(2), 2, 2) && core.registers().pc == start + 2,
        "The first parallel delay slot changed the native bound");
  const auto slot = core.save();
  const auto checked_first_slot = core.registers();
  const auto finish = [&] {
    check(fixture::completed(core.run(1), 1, 2) && core.registers().pc == target,
          "The second parallel delay slot changed the redirect clocks");
    const auto result = core.registers();
    for (unsigned lane = 0; lane < 2; ++lane) {
      const bool selected = lane == 0 || mode == simd;
      const auto &data = result.pe[lane].data[0];
      check(checked_first_slot.pe[lane].data[0][0] == (selected ? first : (1U + lane) * one) &&
                data[0] == checked_first_slot.pe[lane].data[0][0] &&
                data[1] == (selected ? second : (4U + lane) * one) &&
                data[2] == (selected ? (3U + lane) * one : initial) &&
                result.pe[lane].astat == (selected ? 0U : zero),
            "Parallel delayed reads changed the fetched address, old operand or move result");
    }
  };
  finish();
  const auto exact = core.state();
  core.restore(slot);
  finish();
  check(core.state() == exact, "Parallel delayed pipeline snapshots lost the pending redirect");
}

void verify_pipeline_compute_programs(const sharc::CompileOptions &options,
                                      bool prepare_only,
                                      bool install_only) {
  for (const auto word : {fetch_add, decode_add, delayed_jump}) {
    const bool delayed = word == delayed_jump;
    const std::array words{
        word, delayed ? fetch_add : nop, delayed ? decode_slot_add : nop, nop, nop, nop};
    fixture::Program program(words);
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto image = sharc::Core::compile(program.code, options);
    sharc::Core core(program.memory(), options.mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    if (install_only) { continue; }
    for (const auto mode : {0U, simd}) {
      if (delayed) {
        verify_pipeline_compute_slots(core, mode);
        continue;
      }
      for (unsigned mask = 0; mask < 4; ++mask) {
        const bool fetch = word == fetch_add;
        verify_pipeline_compute(core,
                                {.mode = mode, .predicates = mask},
                                {.instruction_set = sharc::InstructionSet::isa,
                                 .entry = start,
                                 .continuation = start + 2,
                                 .sampled_address = start + (fetch ? 4U : 2U),
                                 .fetch = fetch});
      }
    }
  }
}

void verify_dm_parallel(sharc::Core &core,
                        DmWords &ram,
                        LinearCase input,
                        bool premodified,
                        const LinearPipelineStream &stream) {
  core.reset(stream.entry, stream.instruction_set);
  auto before = core.registers();
  before.mode1 = input.mode;
  constexpr std::uint32_t negative_modifier = 0xfffffffe;
  before.dag[0][1].index = dm_base + (premodified ? 4U : 2U);
  before.dag[0][3].modifier = premodified ? negative_modifier : 2U;
  auto expected = before;
  DmWords expected_words{};
  expected_words.fill(untouched_word);
  ram = expected_words;
  const auto selected = input.predicates & (input.mode == simd ? 3U : 1U);
  if (selected != 0 && !premodified) { expected.dag[0][1].index += 2; }
  for (unsigned lane = 0; lane < 2; ++lane) {
    auto &seed = before.pe[lane];
    seed.astat = (input.predicates & (1U << lane)) != 0 ? zero : 0;
    seed.data[0][1] = (3U + lane) * one;
    seed.data[0][2] = (4U + lane) * one;
    seed.data[0][6] = initial;
    expected.pe[lane] = seed;
    if ((selected & (1U << lane)) != 0) {
      expected_words[2 + lane] = stream.sampled_address;
      expected.pe[lane].data[0][6] = (7U + 2 * lane) * one;
      expected.pe[lane].astat = 0;
    }
  }
  core.set_registers(before);
  const auto checkpoint = core.save();
  check(fixture::completed(core.run(2), 2, 2), "A fixed ADD and pipeline store changed retirement");
  const auto final = core.state();
  check(ram == expected_words && final.registers.pe == expected.pe &&
            final.registers.dag == expected.dag && final.registers.pc == stream.continuation,
        "A fixed ADD and pipeline store changed operands, predicates, flags or postmodify");
  core.restore(checkpoint);
  ram.fill(untouched_word);
  check(fixture::completed(core.run(1), 1, 1) && fixture::completed(core.run(1), 1, 1) &&
            core.state() == final && ram == expected_words,
        "A bounded fixed ADD and pipeline store changed the final state");
}

fixture::Program parallel_pipeline_program(std::uint64_t word, const LinearPipelineStream &stream) {
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t compact_immediate = 0x0f88002a0000; // R8 = 42.
  if (stream.instruction_set == sharc::InstructionSet::isa) {
    return fixture::Program(std::array{word, nop, nop, nop});
  }
  sharc::CodeSpan span;
  fixture::append(span, word);
  if (stream.compact_successor) {
    fixture::append(span, compact_nop, fixture::Width::short_word);
    fixture::append(span, compact_immediate, fixture::Width::wide_word);
  } else {
    for (unsigned next = 0; next < 4; ++next) { fixture::append(span, nop); }
  }
  fixture::Program program(std::array{nop});
  fixture::add_visa_code(program, stream.entry, span.parcels);
  program.code.variants.front().entries.push_back(stream.entry);
  return program;
}

void verify_dm_parallel_programs(const sharc::CompileOptions &options,
                                 bool prepare_only,
                                 bool install_only) {
  constexpr auto add = fixture::add(6, 1, 2) & compute_field;
  constexpr std::uint64_t decode_register_low_bit = 1ULL << 23;
  constexpr auto visa = sharc::InstructionSet::visa;
  constexpr std::array streams{LinearPipelineStream{.instruction_set = sharc::InstructionSet::isa,
                                                    .entry = start,
                                                    .continuation = start + 2,
                                                    .sampled_address = start + 2},
                               LinearPipelineStream{.instruction_set = visa,
                                                    .entry = visa_linear_entry,
                                                    .continuation = visa_linear_entry + 6,
                                                    .sampled_address = visa_linear_entry + 6},
                               LinearPipelineStream{.instruction_set = visa,
                                                    .entry = visa_linear_entry,
                                                    .continuation = visa_linear_entry + 6,
                                                    .sampled_address = visa_linear_entry + 12,
                                                    .fetch = true},
                               LinearPipelineStream{.instruction_set = visa,
                                                    .entry = visa_linear_entry,
                                                    .continuation = visa_linear_entry + 4,
                                                    .sampled_address = visa_linear_entry + 4,
                                                    .compact_successor = true}};
  for (const auto &stream : streams) {
    for (const bool premodified : {false, true}) {
      auto store = add | (premodified ? premodified_decode : store_decode);
      if (stream.fetch) { store &= ~decode_register_low_bit; }
      auto program = parallel_pipeline_program(store, stream);
      program.code.variants.front().layout.regions.push_back(
          fixture::normal_region(dm_base, dm_cells, dm_id));
      if (prepare_only) {
        static_cast<void>(sharc::Core::lower(program.code, options));
        continue;
      }
      const auto native = sharc::Core::compile(program.code, options);
      DmWords ram{};
      sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
      core.reset(stream.entry, stream.instruction_set);
      static_cast<void>(core.install(native, fixture::Program::variant_id));
      if (install_only) { continue; }
      for (const auto mode : {0U, simd}) {
        for (unsigned predicates = 0; predicates < 4; ++predicates) {
          verify_dm_parallel(
              core, ram, {.mode = mode, .predicates = predicates}, premodified, stream);
        }
      }
    }
  }
}

void verify_visa_pipeline_compute(const sharc::CompileOptions &options,
                                  bool prepare_only,
                                  bool install_only) {
  constexpr auto visa = sharc::InstructionSet::visa;
  constexpr std::array streams{LinearPipelineStream{.instruction_set = visa,
                                                    .entry = visa_linear_entry,
                                                    .continuation = visa_linear_entry + 6,
                                                    .sampled_address = visa_linear_entry + 12,
                                                    .fetch = true},
                               LinearPipelineStream{.instruction_set = visa,
                                                    .entry = visa_linear_entry,
                                                    .continuation = visa_linear_entry + 6,
                                                    .sampled_address = visa_linear_entry + 6},
                               LinearPipelineStream{.instruction_set = visa,
                                                    .entry = visa_linear_entry,
                                                    .continuation = visa_linear_entry + 4,
                                                    .sampled_address = visa_linear_entry + 4,
                                                    .compact_successor = true}};
  for (const auto &stream : streams) {
    auto program = parallel_pipeline_program(stream.fetch ? fetch_add : decode_add, stream);
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto image = sharc::Core::compile(program.code, options);
    sharc::Core core(program.memory(), options.mode);
    core.reset(stream.entry, visa);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    if (install_only) { continue; }
    for (const auto mode : {0U, simd}) {
      for (unsigned mask = 0; mask < 4; ++mask) {
        verify_pipeline_compute(core, {.mode = mode, .predicates = mask}, stream);
      }
    }
  }
}

struct PipelineShift {
  std::uint64_t opcode;
  std::array<std::uint32_t, 2> answers;
  std::uint32_t left_flags;
};

// PRM 2.4 pp. 11-59 through 11-63. The right shift can sign-extend,
// the left rotation wraps into bit zero, and OR consumes the old destination.
constexpr auto shift_overflow = 0x800U;
constexpr auto shift_zero_overflow = 0x1800U;
constexpr std::uint32_t old_destination = 0x00550055;
constexpr std::array pipeline_shifts{
    PipelineShift{.opcode = 0x0000, .answers = {0, 0x20000000}, .left_flags = shift_zero_overflow},
    PipelineShift{.opcode = 0x4000, .answers = {0, 0xe0000000}, .left_flags = shift_zero_overflow},
    PipelineShift{.opcode = 0x8000, .answers = {1, 0x20000000}, .left_flags = 0},
    PipelineShift{
        .opcode = 0x20000, .answers = {0x00550055, 0x20550055}, .left_flags = shift_overflow},
    PipelineShift{
        .opcode = 0x24000, .answers = {0x00550055, 0xe0550055}, .left_flags = shift_overflow},
};

void verify_pipeline_shift(sharc::Core &core,
                           PipelineShift shift,
                           LinearCase input,
                           const LinearPipelineStream &stream) {
  seed_parallel(core, input, stream.entry, stream.instruction_set);
  const auto fetch = stream.fetch;
  constexpr std::array<std::uint32_t, 2> operands{0x40000000, 0x80000000};
  constexpr std::array<std::uint32_t, 2> counts{2, 0xfffffffe};
  constexpr auto old_shift_sign = 0x2000U;
  auto before = core.registers();
  for (unsigned lane = 0; lane < before.pe.size(); ++lane) {
    before.pe[lane].astat |= old_shift_sign;
    before.pe[lane].data[0][0] = before.pe[lane].data[0][1] = operands[lane] * one;
    before.pe[lane].data[0][2] = (old_destination * one) | initial;
    before.pe[lane].data[0][3] = counts[lane] * one;
  }
  core.set_registers(before);
  const auto saved = core.save();
  check(fixture::completed(core.run(1), 1, 1), "Parallel pipeline shift changed retirement");
  const auto after = core.registers();
  for (unsigned lane = 0; lane < after.pe.size(); ++lane) {
    const bool active = lane == 0 || input.mode == simd;
    const bool selected = active && (fetch || (input.predicates & (1U << lane)) != 0);
    const auto &prior = before.pe[lane];
    const auto &actual = after.pe[lane];
    auto expected = prior.data;
    if (selected) {
      if (fetch) { expected[0][2] = shift.answers[lane] * one; }
      expected[0][fetch ? 0 : 1] = stream.sampled_address * one;
    }
    const auto status = selected
                            ? (prior.astat & ~old_shift_sign) | (lane == 0 ? shift.left_flags : 0U)
                            : prior.astat;
    check(actual.data == expected && actual.astat == status && actual.stky == prior.stky,
          "Parallel pipeline shift lost old input, raw data priority or selected flags");
  }
  check(after.pc == stream.successor() && fixture::completed(core.run(1), 1, 1) &&
            core.registers().pc == stream.continuation,
        "Parallel pipeline shift changed its continuation");
  const auto exact = core.state();
  core.restore(saved);
  check(fixture::completed(core.run(2), 2, 2) && core.state() == exact,
        "Parallel pipeline shift changed grouped replay");
}

void verify_pipeline_shift_programs(const sharc::CompileOptions &options,
                                    sharc::InstructionSet set,
                                    bool prepare_only,
                                    bool install_only) {
  for (const auto shift : pipeline_shifts) {
    for (const auto move : {fetch_shift, decode_shift}) {
      const auto stream = full_width_stream(set, move == fetch_shift);
      auto program = parallel_pipeline_program(move | shift.opcode, stream);
      if (prepare_only) {
        static_cast<void>(sharc::Core::lower(program.code, options));
        continue;
      }
      const auto image = sharc::Core::compile(program.code, options);
      sharc::Core core(program.memory(), options.mode);
      core.reset(stream.entry, stream.instruction_set);
      static_cast<void>(core.install(image, fixture::Program::variant_id));
      if (install_only) { continue; }
      for (const auto mode : {0U, simd}) {
        for (unsigned mask = 0; mask < 4; ++mask) {
          verify_pipeline_shift(core, shift, {.mode = mode, .predicates = mask}, stream);
        }
      }
    }
  }
}

void verify_dm_pipeline_shift(sharc::Core &core,
                              DmWords &ram,
                              PipelineShift shift,
                              LinearCase input,
                              const LinearPipelineStream &stream,
                              bool premodified) {
  constexpr std::array<std::uint32_t, 2> operands{0x40000000, 0x80000000};
  constexpr std::array<std::uint32_t, 2> counts{2, 0xfffffffe};
  constexpr auto old_shift_sign = 0x2000U;
  constexpr std::uint32_t negative_modifier = 0xfffffffe;
  core.reset(stream.entry, stream.instruction_set);
  auto before = core.registers();
  before.mode1 = input.mode;
  before.dag[0][1].index = dm_base + (premodified ? 4U : 2U);
  before.dag[0][3].modifier = premodified ? negative_modifier : 2U;
  const auto selected = input.predicates & (input.mode == simd ? 3U : 1U);
  DmWords expected_words{};
  expected_words.fill(untouched_word);
  ram = expected_words;
  for (unsigned lane = 0; lane < before.pe.size(); ++lane) {
    auto &pe = before.pe[lane];
    pe.astat = old_shift_sign | ((input.predicates & (1U << lane)) != 0 ? zero : 0U);
    pe.data[0][1] = operands[lane] * one;
    pe.data[0][2] = (old_destination * one) | initial;
    pe.data[0][3] = counts[lane] * one;
  }
  auto expected = before;
  if (selected != 0 && !premodified) { expected.dag[0][1].index += 2; }
  for (unsigned lane = 0; lane < before.pe.size(); ++lane) {
    if ((selected & (1U << lane)) == 0) { continue; }
    auto &pe = expected.pe[lane];
    pe.data[0][2] = shift.answers[lane] * one;
    pe.astat = (pe.astat & ~old_shift_sign) | (lane == 0 ? shift.left_flags : 0U);
    expected_words[2 + lane] = stream.sampled_address;
  }
  core.set_registers(before);
  const auto initial_state = core.save();
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == stream.successor() &&
            core.registers().pe == expected.pe && core.registers().dag == expected.dag &&
            ram == expected_words,
        "Parallel shift and DM pipeline store changed the operands, stages or DAG");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == stream.continuation,
        "Parallel shift and DM pipeline store changed the next instruction");
  const auto final = core.state();
  core.restore(initial_state);
  ram.fill(untouched_word);
  check(fixture::completed(core.run(2), 2, 2) && core.state() == final && ram == expected_words,
        "Grouped and bounded shift and DM pipeline store differed");
}

void verify_dm_pipeline_shift_image(const sharc::CompileOptions &options,
                                    PipelineShift shift,
                                    const LinearPipelineStream &stream,
                                    bool premodified) {
  constexpr auto decode_low_bit = std::uint64_t{1} << 23;
  constexpr std::uint64_t shift_registers = 0x200213; // R2 = SHIFT R1 BY R3.
  const auto data_store = premodified ? premodified_decode : store_decode;
  const auto store = stream.fetch ? data_store & ~decode_low_bit : data_store;
  auto program = parallel_pipeline_program(store | shift_registers | shift.opcode, stream);
  program.code.variants.front().layout.regions.push_back(
      fixture::normal_region(dm_base, dm_cells, dm_id));
  const auto image = sharc::Core::compile(program.code, options);
  DmWords ram{};
  sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  for (const auto mode : {0U, simd}) {
    for (unsigned mask = 0; mask < 4; ++mask) {
      verify_dm_pipeline_shift(
          core, ram, shift, {.mode = mode, .predicates = mask}, stream, premodified);
    }
  }
}

void verify_dm_pipeline_shifts(sharc::ExecutionMode mode) {
  constexpr auto isa = sharc::InstructionSet::isa;
  constexpr auto visa = sharc::InstructionSet::visa;
  constexpr LinearPipelineStream compact_decode{.instruction_set = visa,
                                                .entry = visa_linear_entry,
                                                .continuation = visa_linear_entry + 4,
                                                .sampled_address = visa_linear_entry + 4,
                                                .compact_successor = true};
  const std::array streams{full_width_stream(isa, false),
                           full_width_stream(isa, true),
                           full_width_stream(visa, false),
                           full_width_stream(visa, true),
                           compact_decode};
  const sharc::CompileOptions options{
      .mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, simd}};
  for (const auto &stream : streams) {
    for (const bool premodified : {false, true}) {
      for (const auto shift : pipeline_shifts) {
        verify_dm_pipeline_shift_image(options, shift, stream, premodified);
      }
    }
  }
}

constexpr std::uint64_t fetch_float_add = read_fetch | 0x81203;   // F2 = F0 + F3.
constexpr std::uint64_t decode_float_sub = read_decode | 0x82113; // IF EQ F1 = F1 - F3.
constexpr std::uint64_t fetch_float_average = read_fetch | 0x89203;
constexpr std::uint64_t fetch_absolute_sum = read_fetch | 0x91203;
constexpr std::uint64_t decode_absolute_difference = read_decode | 0x92213;
constexpr std::uint64_t fetch_float_minimum = read_fetch | 0xe1203;
constexpr std::uint64_t decode_float_maximum = read_decode | 0xe2213;
constexpr std::uint64_t fetch_float_clip = read_fetch | 0xe3203;
constexpr std::uint64_t fetch_float_pass = read_fetch | 0xa1200;     // F2 = PASS F0.
constexpr std::uint64_t decode_float_negate = read_decode | 0xa2210; // IF EQ F2 = -F1.
constexpr std::uint64_t fetch_float_absolute = read_fetch | 0xb0200;
constexpr std::uint64_t decode_float_copy_sign = read_decode | 0xe0230; // F2 = F3 COPYSIGN F0.
constexpr std::uint32_t float_alu = 1U << 10;
constexpr std::uint32_t negative = 1U << 2;
constexpr std::uint32_t input_sign = 1U << 4;
constexpr std::uint32_t multiplier_negative = 1U << 6;
constexpr std::uint64_t fetch_float_product = read_fetch | 0x130203;   // F2 = F0 * F3.
constexpr std::uint64_t decode_float_product = read_decode | 0x130213; // IF EQ F2 = F1 * F3.

struct FloatingParallel {
  std::uint64_t word;
  bool fetch;
  std::array<std::uint64_t, 2> destination2;
  unsigned int negative_lanes{};
  unsigned int input_sign_lanes{};
  bool multiply{};
};

constexpr std::array floating_cases{
    FloatingParallel{.word = fetch_float_add,
                     .fetch = true,
                     .destination2 = {0x4070000000, 0xc000000000}, // 3.75, -2.
                     .negative_lanes = 2},
    FloatingParallel{.word = decode_float_sub,
                     .fetch = false,
                     .destination2 = {initial, initial}, // DADDR wins the aliased destination.
                     .negative_lanes = 1},
    FloatingParallel{.word = fetch_float_average,
                     .fetch = true,
                     .destination2 = {0x3ff0000000, 0xbf80000000}, // 1.875, -1.
                     .negative_lanes = 2},
    FloatingParallel{.word = fetch_absolute_sum,
                     .fetch = true,
                     .destination2 = {0x4070000000, 0x4000000000}}, // 3.75, 2.
    FloatingParallel{.word = decode_absolute_difference,
                     .fetch = false,
                     .destination2 = {0x3f40000000, 0x4000000000}}, // 0.75, 2.
    FloatingParallel{.word = fetch_float_minimum,
                     .fetch = true,
                     .destination2 = {0x3fc0000000, 0xc088000000}, // 1.5, -4.25.
                     .negative_lanes = 2},
    FloatingParallel{.word = decode_float_maximum,
                     .fetch = false,
                     .destination2 = {0x4010000000, 0x4088000000}}, // 2.25, 4.25.
    FloatingParallel{.word = fetch_float_clip,
                     .fetch = true,
                     .destination2 = {0x3fc0000000, 0xc010000000}, // 1.5, -2.25.
                     .negative_lanes = 2},
    FloatingParallel{.word = fetch_float_pass,
                     .fetch = true,
                     .destination2 = {0x3fc0000000, 0xc088000000}, // 1.5, -4.25.
                     .negative_lanes = 2},
    FloatingParallel{.word = decode_float_negate,
                     .fetch = false,
                     .destination2 = {0xbfc0000000, 0xc088000000}, // -1.5, -4.25.
                     .negative_lanes = 3},
    FloatingParallel{.word = fetch_float_absolute,
                     .fetch = true,
                     .destination2 = {0x3fc0000000, 0x4088000000}, // 1.5, 4.25.
                     .input_sign_lanes = 2},
    FloatingParallel{.word = decode_float_copy_sign,
                     .fetch = false,
                     .destination2 = {0x4010000000, 0xc010000000}, // 2.25, -2.25.
                     .negative_lanes = 2},
    FloatingParallel{.word = fetch_float_product,
                     .fetch = true,
                     .destination2 = {0x4058000000, 0xc119000000}, // 3.375, -9.5625.
                     .negative_lanes = 2,
                     .multiply = true},
    FloatingParallel{.word = decode_float_product,
                     .fetch = false,
                     .destination2 = {0x4058000000, 0x4119000000}, // 3.375, 9.5625.
                     .multiply = true}};

std::uint32_t expected_pipeline_float_status(const FloatingParallel &form,
                                             unsigned int lane_mask,
                                             const sharc::ProcessingElement &before) {
  const bool negative_result = (form.negative_lanes & lane_mask) != 0;
  if (form.multiply) { return before.astat | (negative_result ? multiplier_negative : 0U); }
  return float_alu | (negative_result ? negative : 0U) |
         ((form.input_sign_lanes & lane_mask) != 0 ? input_sign : 0U);
}

constexpr std::array<std::uint64_t, 2> float_left_add{0x3fc0000000, 0xc088000000}; // 1.5, -4.25.
constexpr std::array<std::uint64_t, 2> float_left_sub{0x3fc0000000, 0x4088000000}; // 1.5, 4.25.
constexpr std::uint64_t float_right = 0x4010000000;                                // 2.25.

void verify_pipeline_float(sharc::Core &core,
                           FloatingParallel form,
                           LinearCase input,
                           const LinearPipelineStream &stream) {
  core.reset(stream.entry, stream.instruction_set);
  auto before = core.registers();
  before.mode1 = input.mode;
  for (unsigned lane = 0; lane < 2; ++lane) {
    auto &pe = before.pe[lane];
    pe.astat = (input.predicates & (1U << lane)) != 0 ? zero : 0U;
    pe.data[0][0] = float_left_add.at(lane);
    pe.data[0][1] = float_left_sub.at(lane);
    pe.data[0][2] = initial;
    pe.data[0][3] = float_right;
  }
  core.set_registers(before);
  const auto snapshot = core.save();
  check(fixture::completed(core.run(1), 1, 1), "Pipeline floating compute changed the issue clock");
  const auto &after = core.registers();
  const auto address = std::uint64_t{stream.sampled_address} << raw_bits;
  const auto destination = form.fetch ? 0U : 1U;
  for (unsigned lane = 0; lane < 2; ++lane) {
    const auto &wanted = before.pe[lane];
    const auto &actual = after.pe[lane];
    const bool active = lane == 0 || input.mode == simd;
    const auto lane_mask = 1U << lane;
    const bool selected = active && (form.fetch || (input.predicates & lane_mask) != 0);
    const auto flags = expected_pipeline_float_status(form, lane_mask, wanted);
    check(actual.data[0][destination] == (selected ? address : wanted.data[0][destination]) &&
              actual.data[0][2] == (selected ? form.destination2.at(lane) : initial) &&
              actual.data[0][3] == float_right &&
              actual.astat == (selected ? flags : wanted.astat) && actual.stky == wanted.stky,
          "Pipeline floating compute lost old operands, flags or aliased transfer priority");
  }
  check(after.pc == stream.successor() && fixture::completed(core.run(1), 1, 1) &&
            core.registers().pc == stream.continuation,
        "The continuation after the floating packet changed");
  const auto exact = core.state();
  core.restore(snapshot);
  check(fixture::completed(core.run(2), 2, 2) && core.state() == exact,
        "Pipeline floating compute changed grouped replay");
}

void verify_pipeline_float_programs(const sharc::CompileOptions &options,
                                    sharc::InstructionSet set,
                                    bool prepare_only,
                                    bool install_only) {
  for (const auto form : floating_cases) {
    const auto stream = full_width_stream(set, form.fetch);
    auto program = parallel_pipeline_program(form.word, stream);
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto image = sharc::Core::compile(program.code, options);
    sharc::Core core(program.memory(), options.mode);
    core.reset(stream.entry, stream.instruction_set);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    if (install_only) { continue; }
    for (const auto mode : {0U, simd}) {
      for (unsigned mask = 0; mask < 4; ++mask) {
        verify_pipeline_float(core, form, {.mode = mode, .predicates = mask}, stream);
      }
    }
  }
}

struct PipelineProduct {
  std::uint64_t opcode;
  std::array<std::uint64_t, 2> result;
  std::array<std::uint32_t, 2> status;
  std::array<std::uint32_t, 2> sticky;
  std::array<std::uint64_t, 2> left{0xf000000100 | initial, 0x0000000300 | initial};
  std::array<std::uint64_t, 2> right{0x8000000100 | initial, 0x4000000000 | initial};
};

constexpr std::array fixed_products{
    PipelineProduct{.opcode = 0x40,
                    .result = {0x7000000100, 0xc000000000},
                    .status = {0x080, 0x000},
                    .sticky = {0x40, 0x00}}, // UUI
    PipelineProduct{.opcode = 0x60,
                    .result = {0x7000000100, 0xc000000000},
                    .status = {0x0c0, 0x080},
                    .sticky = {0x40, 0x40}}, // USI
    PipelineProduct{.opcode = 0x50,
                    .result = {0x7000000100, 0xc000000000},
                    .status = {0x0c0, 0x080},
                    .sticky = {0x40, 0x40}}, // SUI
    PipelineProduct{.opcode = 0x70,
                    .result = {0x7000000100, 0xc000000000},
                    .status = {0x080, 0x080},
                    .sticky = {0x40, 0x40}}, // SSI
    PipelineProduct{.opcode = 0x48,
                    .result = {0x7800000100, 0x0000000000},
                    .status = {0x000, 0x100},
                    .sticky = {0x00, 0x00}}, // UUF
    PipelineProduct{.opcode = 0x68,
                    .result = {0x8800000000, 0x0000000000},
                    .status = {0x040, 0x100},
                    .sticky = {0x00, 0x00}}, // USF
    PipelineProduct{.opcode = 0x58,
                    .result = {0xf800000000, 0x0000000000},
                    .status = {0x040, 0x100},
                    .sticky = {0x00, 0x00}}, // SUF
    PipelineProduct{.opcode = 0x78,
                    .result = {0x0ffffffe00, 0x0000000100},
                    .status = {0x000, 0x000},
                    .sticky = {0x00, 0x00}}, // SSF
    PipelineProduct{.opcode = 0x49,
                    .result = {0x7800000100, 0x0000000100},
                    .status = {0x000, 0x000},
                    .sticky = {0x00, 0x00}}, // UUFR
    PipelineProduct{.opcode = 0x69,
                    .result = {0x8800000000, 0x0000000100},
                    .status = {0x040, 0x000},
                    .sticky = {0x00, 0x00}}, // USFR
    PipelineProduct{.opcode = 0x59,
                    .result = {0xf800000000, 0x0000000100},
                    .status = {0x040, 0x000},
                    .sticky = {0x00, 0x00}}, // SUFR
    PipelineProduct{.opcode = 0x79,
                    .result = {0x0fffffff00, 0x0000000200},
                    .status = {0x000, 0x000},
                    .sticky = {0x00, 0x00}}, // SSFR
};

constexpr PipelineProduct floating_product{
    .opcode = 0x30,                         // F2 = F1 * F3.
    .result = {0x4058000000, 0xc119000000}, // 3.375, -9.5625.
    .status = {0, multiplier_negative},
    .sticky = {0, 0},
    .left = {0x3fc0000000, 0xc088000000},   // 1.5, -4.25.
    .right = {0x4010000000, 0x4010000000}}; // 2.25 in both lanes.

void verify_dm_pipeline_product(sharc::Core &core,
                                DmWords &ram,
                                const PipelineProduct &form,
                                LinearCase input,
                                const LinearPipelineStream &stream,
                                bool premodified) {
  core.reset(stream.entry, stream.instruction_set);
  auto initial_state = core.registers();
  initial_state.mode1 = input.mode;
  constexpr std::uint32_t negative_modifier = 0xfffffffe;
  initial_state.dag[0][1].index = dm_base + (premodified ? 4U : 2U);
  initial_state.dag[0][3].modifier = premodified ? negative_modifier : 2U;
  constexpr std::uint32_t preserved_sticky = 1U;
  const auto selected = input.predicates & (input.mode == simd ? 3U : 1U);
  DmWords expected_words{};
  expected_words.fill(untouched_word);
  ram = expected_words;
  for (unsigned lane = 0; lane < 2; ++lane) {
    auto &pe = initial_state.pe[lane];
    pe.astat = ((input.predicates & (1U << lane)) != 0 ? zero : 0U) | multiplier_negative;
    pe.stky = preserved_sticky;
    pe.data[0][1] = form.left.at(lane);
    pe.data[0][2] = initial;
    pe.data[0][3] = form.right.at(lane);
    if ((selected & (1U << lane)) != 0) { expected_words[2 + lane] = stream.sampled_address; }
  }
  auto expected = initial_state;
  if (selected != 0 && !premodified) { expected.dag[0][1].index += 2; }
  for (unsigned lane = 0; lane < 2; ++lane) {
    if ((selected & (1U << lane)) == 0) { continue; }
    auto &pe = expected.pe[lane];
    pe.data[0][2] = form.result.at(lane);
    pe.astat = (pe.astat & zero) | form.status.at(lane);
    pe.stky |= form.sticky.at(lane);
  }
  core.set_registers(initial_state);
  const auto checkpoint = core.save();
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == stream.successor() &&
            core.registers().pe == expected.pe && core.registers().dag == expected.dag &&
            ram == expected_words,
        "A product and DM pipeline store changed old operands, lanes, clocks or writeback");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == stream.continuation,
        "The instruction after a product and DM pipeline store changed");
  const auto final = core.state();
  core.restore(checkpoint);
  ram.fill(untouched_word);
  check(fixture::completed(core.run(2), 2, 2) && core.state() == final && ram == expected_words,
        "A grouped product and DM pipeline store changed replay");
}

void verify_dm_pipeline_product_image(const sharc::CompileOptions &options,
                                      bool prepare_only,
                                      bool install_only,
                                      const PipelineProduct &form,
                                      const LinearPipelineStream &stream,
                                      bool premodified) {
  constexpr auto multiplier = std::uint64_t{1} << 20;
  constexpr auto decode_register_low_bit = std::uint64_t{1} << 23;
  constexpr unsigned opcode_shift = 12;
  constexpr unsigned product_registers = 0x213; // R2 = R1 * R3.
  const auto data_store = premodified ? premodified_decode : store_decode;
  const auto store = stream.fetch ? data_store & ~decode_register_low_bit : data_store;
  const auto word = store | multiplier | (form.opcode << opcode_shift) | product_registers;
  auto program = parallel_pipeline_program(word, stream);
  program.code.variants.front().layout.regions.push_back(
      fixture::normal_region(dm_base, dm_cells, dm_id));
  if (prepare_only) {
    static_cast<void>(sharc::Core::lower(program.code, options));
    return;
  }
  const auto native = sharc::Core::compile(program.code, options);
  DmWords ram{};
  sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  if (install_only) { return; }
  for (const auto mode : {0U, simd}) {
    for (unsigned mask = 0; mask < 4; ++mask) {
      verify_dm_pipeline_product(
          core, ram, form, {.mode = mode, .predicates = mask}, stream, premodified);
    }
  }
}

void verify_dm_pipeline_products(const sharc::CompileOptions &options,
                                 bool prepare_only,
                                 bool install_only) {
  constexpr auto isa = sharc::InstructionSet::isa;
  constexpr auto visa = sharc::InstructionSet::visa;
  constexpr LinearPipelineStream compact_decode{.instruction_set = visa,
                                                .entry = visa_linear_entry,
                                                .continuation = visa_linear_entry + 4,
                                                .sampled_address = visa_linear_entry + 4,
                                                .compact_successor = true};
  const std::array streams{full_width_stream(isa, false),
                           full_width_stream(isa, true),
                           full_width_stream(visa, false),
                           full_width_stream(visa, true),
                           compact_decode};
  for (const auto &stream : streams) {
    constexpr std::array modifiers{false, true};
    for (const bool premodified : modifiers) {
      for (const auto &form : fixed_products) {
        verify_dm_pipeline_product_image(
            options, prepare_only, install_only, form, stream, premodified);
      }
      verify_dm_pipeline_product_image(
          options, prepare_only, install_only, floating_product, stream, premodified);
    }
  }
}

void verify_pipeline_product(sharc::Core &core,
                             const PipelineProduct &form,
                             LinearCase input,
                             const LinearPipelineStream &stream) {
  core.reset(stream.entry, stream.instruction_set);
  const auto fetch = stream.fetch;
  auto before = core.registers();
  before.mode1 = input.mode;
  constexpr std::uint32_t preserved_sticky = 1U;
  const unsigned destination = fetch ? 0U : 1U;
  for (unsigned lane = 0; lane < 2; ++lane) {
    auto &pe = before.pe[lane];
    pe.astat = ((input.predicates & (1U << lane)) != 0 ? zero : 0U) | multiplier_negative;
    pe.stky = preserved_sticky;
    pe.data[0][destination] = form.left.at(lane);
    pe.data[0][2] = initial;
    pe.data[0][3] = form.right.at(lane);
  }
  core.set_registers(before);
  const auto snapshot = core.save();
  check(fixture::completed(core.run(1), 1, 1), "Parallel fixed product changed the issue clock");
  const auto after = core.registers();
  const auto address = std::uint64_t{stream.sampled_address} << raw_bits;
  for (unsigned lane = 0; lane < 2; ++lane) {
    auto wanted = before.pe[lane];
    const bool active = lane == 0 || input.mode == simd;
    const bool selected = active && (fetch || (input.predicates & (1U << lane)) != 0);
    if (selected) {
      wanted.data[0][destination] = address;
      wanted.data[0][2] = form.result.at(lane);
      wanted.astat = (wanted.astat & zero) | form.status.at(lane);
      wanted.stky |= form.sticky.at(lane);
    }
    check(after.pe[lane] == wanted,
          "Parallel fixed product changed old operands, flags, lane mask or transfer");
  }
  check(after.pc == stream.successor() && fixture::completed(core.run(1), 1, 1) &&
            core.registers().pc == stream.continuation,
        "The continuation after the fixed product changed");
  const auto exact = core.state();
  core.restore(snapshot);
  check(fixture::completed(core.run(2), 2, 2) && core.state() == exact,
        "Parallel fixed product changed grouped replay");
}

void verify_pipeline_product_programs(const sharc::CompileOptions &options,
                                      sharc::InstructionSet set,
                                      bool prepare_only,
                                      bool install_only) {
  constexpr auto multiplier = std::uint64_t{1} << 20;
  constexpr unsigned opcode_shift = 12;
  for (const bool fetch : {true, false}) {
    const auto read = fetch ? read_fetch : read_decode;
    const auto registers = fetch ? 0x203U : 0x213U;
    const auto stream = full_width_stream(set, fetch);
    for (const auto &form : fixed_products) {
      const auto word = read | multiplier | (form.opcode << opcode_shift) | registers;
      auto program = parallel_pipeline_program(word, stream);
      if (prepare_only) {
        static_cast<void>(sharc::Core::lower(program.code, options));
        continue;
      }
      const auto image = sharc::Core::compile(program.code, options);
      sharc::Core core(program.memory(), options.mode);
      core.reset(stream.entry, stream.instruction_set);
      static_cast<void>(core.install(image, fixture::Program::variant_id));
      if (install_only) { continue; }
      for (const auto mode : {0U, simd}) {
        for (unsigned mask = 0; mask < 4; ++mask) {
          verify_pipeline_product(core, form, {.mode = mode, .predicates = mask}, stream);
        }
      }
    }
  }
}

fixture::Program visa_pipeline_program(bool mixed) {
  constexpr std::uint64_t compact_nop = 0x000100000000;
  sharc::CodeSpan span;
  fixture::append(span, read_fetch);
  if (mixed) { fixture::append(span, compact_nop, fixture::Width::short_word); }
  fixture::append(span, read_decode);
  for (unsigned stage = 0; stage < 4; ++stage) { fixture::append(span, nop); }
  fixture::Program program(std::array{nop});
  fixture::add_visa_code(program, visa_linear_entry, span.parcels);
  program.code.variants.front().entries.push_back(visa_linear_entry);
  return program;
}

void verify_visa_linear(sharc::Core &core, std::uint32_t mode) {
  constexpr std::uint64_t fetch = std::uint64_t{visa_linear_entry + 12} << raw_bits;
  constexpr std::uint64_t decode = std::uint64_t{visa_linear_entry + 9} << raw_bits;
  core.reset(visa_linear_entry, sharc::InstructionSet::visa);
  auto registers = core.registers();
  registers.mode1 = mode;
  registers.pe[0].astat = zero;
  for (auto &lane : registers.pe) { lane.data[0][0] = lane.data[0][1] = initial; }
  core.set_registers(registers);
  const auto beginning = core.save();
  const auto deadline = core.state().progress.base_cycles + 2;
  check(fixture::completed(core.run(2), 2, 2), "The full-width VISA address reads did not retire");
  const auto final = core.state();
  const auto &first = final.registers.pe[0].data[0];
  const auto &second = final.registers.pe[1].data[0];
  check(final.registers.pc == visa_linear_entry + 6 && first[0] == fetch && first[1] == decode &&
            second[0] == (mode == simd ? fetch : initial) && second[1] == initial,
        "The full-width VISA pipeline samples lost their parcel addresses or predicate");
  core.restore(beginning);
  check(fixture::completed(core.run_until(deadline), 2, 2) && core.state() == final,
        "An absolute clock bound changed the full-width VISA pipeline samples");
}

void verify_visa_pipeline(const sharc::CompileOptions &options,
                          bool prepare_only,
                          bool install_only) {
  const auto mixed = visa_pipeline_program(true);
  const auto fault = fixture::refusal(mixed.code, "Accepted a mixed-width VISA pipeline sample");
  check(fault.address == visa_linear_entry && fault.instruction == read_fetch,
        "The mixed-width refusal lost its issuing parcel or instruction");
  auto program = visa_pipeline_program(false);
  if (prepare_only) {
    static_cast<void>(sharc::Core::lower(program.code, options));
    return;
  }
  const auto native = sharc::Core::compile(program.code, options);
  sharc::Core core(program.memory(), options.mode);
  core.reset(visa_linear_entry, sharc::InstructionSet::visa);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  if (install_only) { return; }
  for (const auto mode : {0U, simd}) { verify_visa_linear(core, mode); }
}

constexpr std::uint64_t compact_decode_move = 0x760080bf0000;     // IF EQ R1 = DADDR.
constexpr std::uint64_t compact_fetch_move = 0x763e003f0000;      // R0 = FADDR.
constexpr std::uint64_t compact_decode_follower = 0x0f88002a0000; // R8 = 42.
constexpr std::uint64_t compact_decode_nop = 0x000100000000;
constexpr unsigned compact_decode_marker = 42;

fixture::Program compact_pipeline_move_program(std::uint64_t word, bool complete) {
  sharc::CodeSpan span;
  fixture::append(span, word, fixture::Width::wide_word);
  fixture::append(span, compact_decode_nop, fixture::Width::short_word);
  if (complete) {
    fixture::append(span, compact_decode_follower, fixture::Width::wide_word);
    fixture::append(span, nop);
  }
  fixture::Program program(std::array{nop});
  fixture::add_visa_code(program, visa_linear_entry, span.parcels);
  program.code.variants.front().entries.push_back(visa_linear_entry);
  return program;
}

constexpr std::uint64_t compact_dm_post = 0x52c0b0bf0000;  // IF EQ DM(I1,M3) = DADDR.
constexpr std::uint64_t compact_dm_pre = 0x42c0b0bf0000;   // IF EQ DM(M3,I1) = DADDR.
constexpr std::uint64_t compact_dm_fetch = 0x52c0b03f0000; // IF EQ DM(I1,M3) = FADDR.
constexpr std::uint64_t compact_dm_long = 0x52c0f0bf0000;
constexpr std::uint64_t compact_pm_decode = 0x52c1b0bf0000;

void check_compact_pipeline_store(sharc::Core &core,
                                  DmWords &ram,
                                  LinearCase input,
                                  bool premodified,
                                  unsigned sampled_offset = 3) {
  seed_parallel(core, input, visa_linear_entry, sharc::InstructionSet::visa);
  auto before = core.registers();
  constexpr std::uint32_t negative_two = 0xfffffffe;
  before.dag[0][1].index = dm_base + (premodified ? 4U : 2U);
  before.dag[0][3].modifier = premodified ? negative_two : 2U;
  core.set_registers(before);
  const auto saved = core.save();
  const auto deadline = core.state().progress.base_cycles + 2;
  const auto selected = input.predicates & (input.mode == simd ? 3U : 1U);
  ram.fill(untouched_word);
  auto expected = ram;
  constexpr auto decode = visa_linear_entry + 3;
  for (unsigned lane = 0; lane < 2; ++lane) {
    if ((selected & (1U << lane)) != 0) { expected[2 + lane] = visa_linear_entry + sampled_offset; }
  }
  auto dag = before.dag;
  if (!premodified && selected != 0) { dag[0][1].index += 2; }
  check(fixture::completed(core.run(1), 1, 1) && ram == expected &&
            core.registers().pe == before.pe && core.registers().dag == dag &&
            core.registers().pc == visa_linear_entry + 2,
        "The compact pipeline store changed an unselected word, sample, predicate or DAG");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == decode,
        "The successor of the compact pipeline store did not retire at its parcel boundary");
  const auto after = core.state();
  core.restore(saved);
  ram.fill(untouched_word);
  check(fixture::completed(core.run_until(deadline), 2, 2) && core.state() == after &&
            ram == expected,
        "An absolute grant changed the compact pipeline store or scheduler clocks");
}

constexpr std::uint64_t compact_preindexed_fetch = 0x42c0b03f0000; // IF EQ DM(M3,I1) = FADDR.

fixture::Program compact_fetch_store_program(std::uint64_t word) {
  sharc::CodeSpan span;
  fixture::append(span, word, fixture::Width::wide_word);
  fixture::append(span, compact_decode_nop, fixture::Width::short_word);
  fixture::append(span, compact_decode_follower, fixture::Width::wide_word);
  constexpr unsigned padding = 5;
  for (unsigned packet = 0; packet < padding; ++packet) { fixture::append(span, nop); }
  fixture::Program program(std::array{nop});
  auto &variant = program.code.variants.front();
  variant.spans.clear();
  variant.entries = {visa_linear_entry};
  variant.layout.regions.push_back(fixture::normal_region(dm_base, dm_cells, dm_id));
  fixture::add_visa_code(program, visa_linear_entry, span.parcels);
  return program;
}

void check_external_compact_fetch(sharc::Core &core, DmWords &ram, std::uint64_t word) {
  constexpr std::uint32_t external = 0x200000;
  seed_parallel(core, {.mode = 0, .predicates = 1}, visa_linear_entry, sharc::InstructionSet::visa);
  auto initial_state = core.registers();
  initial_state.dag[0][1].index = external;
  core.set_registers(initial_state);
  ram.fill(untouched_word);
  const auto state = core.state();
  const auto denied = core.run(1);
  check(denied.has_fault && denied.fault.reason == sharc::FaultReason::unsupported_feature &&
            denied.fault.address == visa_linear_entry && denied.fault.instruction == word &&
            core.state().progress == state.progress && core.registers() == state.registers &&
            std::ranges::all_of(ram, [](auto word) { return word == untouched_word; }),
        "An external compact Fetch1 store published an effect before refusal");
}

void verify_compact_fetch_store(const sharc::CompileOptions &options,
                                bool prepare_only,
                                bool install_only) {
  for (const bool premodified : {false, true}) {
    const auto word = premodified ? compact_preindexed_fetch : compact_dm_fetch;
    auto program = compact_fetch_store_program(word);
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto native = sharc::Core::compile(program.code, options);
    DmWords ram{};
    sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
    core.reset(visa_linear_entry, sharc::InstructionSet::visa);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    if (install_only) { continue; }
    // At the third Decode the IAB cannot accept the burst at +12. Fetch1
    // still holds +9 while the initial two-parcel store is executing.
    constexpr unsigned fetch = 9;
    for (const auto mode : {0U, simd}) {
      for (unsigned predicates = 0; predicates < 4; ++predicates) {
        check_compact_pipeline_store(
            core, ram, {.mode = mode, .predicates = predicates}, premodified, fetch);
      }
    }
    check_external_compact_fetch(core, ram, word);
    constexpr unsigned second_packet = 2;
    program.code.variants.front().entries.push_back(visa_linear_entry + second_packet);
    const auto fault = fixture::refusal(program.code, "Accepted an ambiguous compact Fetch1 store");
    check(fault.address == visa_linear_entry && fault.instruction == word,
          "The ambiguous compact Fetch1 refusal lost its issuing parcel");
  }
}

void verify_compact_pipeline_stores(const sharc::CompileOptions &options,
                                    bool prepare_only,
                                    bool install_only) {
  const std::array refused{std::pair{compact_dm_fetch, true},
                           std::pair{compact_dm_long, true},
                           std::pair{compact_pm_decode, true},
                           std::pair{compact_dm_post, false}};
  for (const auto &[word, complete] : refused) {
    const auto program = compact_pipeline_move_program(word, complete);
    const auto error =
        fixture::refusal(program.code, "Accepted an unqualified compact pipeline store");
    check(error.address == visa_linear_entry && error.instruction == word &&
              error.instruction_bits == 32,
          "Compact pipeline store refusal lost the raw encoding or PC");
  }
  for (const bool premodified : {false, true}) {
    const auto word = premodified ? compact_dm_pre : compact_dm_post;
    auto program = compact_pipeline_move_program(word, true);
    program.code.variants.front().layout.regions.push_back(
        fixture::normal_region(dm_base, dm_cells, dm_id));
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto native = sharc::Core::compile(program.code, options);
    DmWords ram{};
    sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
    core.reset(visa_linear_entry, sharc::InstructionSet::visa);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    if (install_only) { continue; }
    for (const auto mode : {0U, simd}) {
      for (unsigned predicates = 0; predicates < 4; ++predicates) {
        check_compact_pipeline_store(
            core, ram, {.mode = mode, .predicates = predicates}, premodified);
      }
    }
  }
}

void check_compact_pipeline_move(sharc::Core &core, LinearCase input) {
  seed_parallel(core, input, visa_linear_entry, sharc::InstructionSet::visa);
  auto expected = core.registers().pe;
  constexpr auto decode_address = std::uint64_t{visa_linear_entry + 3} << raw_bits;
  for (unsigned lane = 0; lane < 2; ++lane) {
    const bool active = lane == 0 || input.mode == simd;
    const bool selected = (input.predicates & (1U << lane)) != 0;
    if (active && selected) { expected[lane].data[0][1] = decode_address; }
  }
  const auto checkpoint = core.save();
  const auto deadline = core.state().progress.base_cycles + 3;
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pe == expected &&
            core.registers().pc == visa_linear_entry + 2,
        "Compact DADDR changed the decoded parcel address, predicate or issue clock");
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa_linear_entry + 3 &&
            fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa_linear_entry + 5,
        "The compact DADDR successors did not retain their respective widths and clocks");
  expected[0].data[0][8] = compact_decode_marker * one;
  if (input.mode == simd) { expected[1].data[0][8] = compact_decode_marker * one; }
  const auto done = core.state();
  check(done.registers.pe == expected, "The instruction after the Decode sample changed operands");
  core.restore(checkpoint);
  check(fixture::completed(core.run_until(deadline), 3, 3) && core.state() == done,
        "An absolute grant changed the compact pipeline read or saved continuation");
}

void verify_compact_pipeline_moves(const sharc::CompileOptions &options,
                                   bool prepare_only,
                                   bool install_only) {
  for (const auto &[word, complete] :
       std::array{std::pair{compact_fetch_move, true}, std::pair{compact_decode_move, false}}) {
    const auto refused = compact_pipeline_move_program(word, complete);
    const auto error =
        fixture::refusal(refused.code, "Accepted an unqualified compact pipeline read");
    check(error.address == visa_linear_entry && error.instruction == word &&
              error.instruction_bits == 32,
          "Compact pipeline refusal lost the issuing instruction or width");
  }
  auto program = compact_pipeline_move_program(compact_decode_move, true);
  if (prepare_only) {
    static_cast<void>(sharc::Core::lower(program.code, options));
    return;
  }
  const auto native = sharc::Core::compile(program.code, options);
  sharc::Core core(program.memory(), options.mode);
  core.reset(visa_linear_entry, sharc::InstructionSet::visa);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  if (install_only) { return; }
  for (const auto mode : {0U, simd}) {
    for (unsigned predicates = 0; predicates < 4; ++predicates) {
      check_compact_pipeline_move(core, {.mode = mode, .predicates = predicates});
    }
  }
}

enum class VisaDmStream : std::uint8_t { full, mixed_decode, mixed_fetch, missing_successor };

fixture::Program visa_dm_pipeline_program(VisaDmStream stream) {
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t compact_immediate = 0x0f88002a0000; // R8 = 42.
  const bool fetch = stream == VisaDmStream::full || stream == VisaDmStream::mixed_fetch;
  sharc::CodeSpan span;
  fixture::append(span, fetch ? store_fetch : absolute_decode);
  if (stream != VisaDmStream::full) {
    fixture::append(span, compact_nop, fixture::Width::short_word);
  }
  if (stream != VisaDmStream::missing_successor) {
    fixture::append(span, store_decode);
    if (stream != VisaDmStream::full) {
      fixture::append(span, compact_immediate, fixture::Width::wide_word);
    }
    for (unsigned slot = 0; slot < 4; ++slot) { fixture::append(span, nop); }
  }
  fixture::Program program(std::array{nop});
  fixture::add_visa_code(program, visa_linear_entry, span.parcels);
  auto &variant = program.code.variants.front();
  variant.entries.push_back(visa_linear_entry);
  variant.layout.regions.push_back(fixture::normal_region(dm_base, dm_cells, dm_id));
  return program;
}

void check_visa_dm_pipeline(sharc::Core &core, DmWords &ram, LinearCase input, bool mixed) {
  const auto first_address = visa_linear_entry + (mixed ? 4 : 12);
  constexpr auto decode_address = visa_linear_entry + 9;
  const auto continuation = visa_linear_entry + (mixed ? 7 : 6);
  const auto instructions = mixed ? 3U : 2U;
  core.reset(visa_linear_entry, sharc::InstructionSet::visa);
  auto before = core.registers();
  before.mode1 = input.mode;
  before.dag[0][1].index = dm_base + 2;
  before.dag[0][3].modifier = 2;
  const auto selected = input.predicates & (input.mode == simd ? 3U : 1U);
  for (unsigned lane = 0; lane < 2; ++lane) {
    before.pe[lane].astat = (input.predicates & (1U << lane)) != 0 ? zero : 0;
  }
  core.set_registers(before);
  ram.fill(untouched_word);
  const auto checkpoint = core.save();
  auto expected = ram;
  expected[0] = first_address;
  if (input.mode == simd) { expected[1] = first_address; }
  for (unsigned lane = 0; lane < 2; ++lane) {
    if ((selected & (1U << lane)) != 0) { expected[2 + lane] = decode_address; }
  }
  if (selected != 0) { before.dag[0][1].index += 2; }
  check(fixture::completed(core.run(instructions), instructions, instructions) && ram == expected &&
            core.registers().dag == before.dag && core.registers().pe == before.pe &&
            core.registers().pc == continuation,
        "VISA DM pipeline stores changed their address, predicate or DAG update");
  const auto final = core.state();
  core.restore(checkpoint);
  ram.fill(untouched_word);
  const auto remaining = instructions - 1;
  check(fixture::completed(core.run(1), 1, 1) &&
            fixture::completed(core.run(remaining), remaining, remaining) &&
            core.state() == final && ram == expected,
        "VISA DM pipeline stores changed on bounded replay");
}

void verify_visa_dm_pipeline(const sharc::CompileOptions &options,
                             bool prepare_only,
                             bool install_only) {
  const auto mixed_fetch = visa_dm_pipeline_program(VisaDmStream::mixed_fetch);
  const auto fetch_fault = fixture::refusal(mixed_fetch.code, "Accepted a mixed VISA FADDR store");
  check(fetch_fault.address == visa_linear_entry && fetch_fault.instruction == store_fetch,
        "The mixed pipeline-store refusal lost the first instruction");
  const auto incomplete = visa_dm_pipeline_program(VisaDmStream::missing_successor);
  const auto decode_fault =
      fixture::refusal(incomplete.code, "Accepted DADDR without its successor");
  check(decode_fault.address == visa_linear_entry && decode_fault.instruction == absolute_decode,
        "The mixed DADDR refusal lost the issuing store");
  for (const bool mixed : {false, true}) {
    const auto stream = mixed ? VisaDmStream::mixed_decode : VisaDmStream::full;
    auto program = visa_dm_pipeline_program(stream);
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto native = sharc::Core::compile(program.code, options);
    DmWords ram{};
    sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
    core.reset(visa_linear_entry, sharc::InstructionSet::visa);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    if (install_only) { continue; }
    for (const auto mode : {0U, simd}) {
      for (unsigned predicates = 0; predicates < 4; ++predicates) {
        check_visa_dm_pipeline(core, ram, {.mode = mode, .predicates = predicates}, mixed);
      }
    }
  }
}

constexpr auto visa_delay_target = visa_linear_entry + 18;

fixture::Program visa_delayed_pipeline_program(std::uint64_t first, std::uint64_t second) {
  constexpr std::uint64_t branch = 0x060004000000 | visa_delay_target; // IF EQ JUMP (DB).
  const std::array words{branch, first, second, nop, nop, nop, nop, nop, nop};
  sharc::CodeSpan span;
  for (const auto word : words) { fixture::append(span, word); }
  fixture::Program program(std::array{nop});
  fixture::add_visa_code(program, visa_linear_entry, span.parcels);
  program.code.variants.front().entries.push_back(visa_linear_entry);
  return program;
}

void verify_visa_delay(sharc::Core &core, bool second_fetch, bool taken, bool parallel) {
  // Programming Reference 2.4, Tables 4-1 and 4-7. The destination advances by
  // one fetch burst in each slot, and reaches Decode in the second slot.
  constexpr auto parcel_word = 3U;
  constexpr auto first_slot = visa_linear_entry + parcel_word;
  constexpr auto second_slot = first_slot + parcel_word;

  struct DelayTiming {
    std::uint32_t first_fetch, next_fetch, decode, next_pc;
    unsigned cycles;
  };

  constexpr DelayTiming fallthrough{.first_fetch = first_slot + 12,
                                    .next_fetch = second_slot + 12,
                                    .decode = second_slot + 6,
                                    .next_pc = second_slot + parcel_word,
                                    .cycles = 3};
  constexpr DelayTiming redirect{.first_fetch = visa_delay_target + 3,
                                 .next_fetch = visa_delay_target + 6,
                                 .decode = visa_delay_target,
                                 .next_pc = visa_delay_target,
                                 .cycles = 4};
  const auto [first_fetch, next_fetch, decode, next_pc, cycles] = taken ? redirect : fallthrough;

  core.reset(visa_linear_entry, sharc::InstructionSet::visa);
  auto registers = core.registers();
  registers.mode1 = simd;
  registers.pe[0].astat = zero;
  registers.pe[1].astat = taken ? zero : 0;
  for (unsigned lane = 0; lane < 2; ++lane) {
    auto &data = registers.pe[lane].data[0];
    data[0] = (lane + 1U) * one;
    data[1] = initial;
    data[2] = initial;
    data[3] = 2U * one;
  }
  core.set_registers(registers);
  const auto beginning = core.save();
  const auto clock = core.state().progress.base_cycles;
  check(fixture::completed(core.run_until(clock + 2), 2, 2) && core.registers().pc == second_slot,
        "A full-width VISA JUMP missed the bounded second slot");
  const auto first = core.registers();
  for (unsigned lane = 0; lane < 2; ++lane) {
    const auto &data = first.pe[lane].data[0];
    check(data[0] == std::uint64_t{first_fetch} << raw_bits && data[1] == initial &&
              data[2] == (parallel ? (lane + 3U) * one : initial),
          "The first full-width VISA slot changed the fetch burst or old arithmetic operand");
  }
  const auto second = core.save();
  check(fixture::completed(core.run_until(clock + cycles), 1, cycles - 2),
        "A full-width VISA second slot missed its exact retirement bound");
  const auto final = core.state();
  check(final.registers.pc == next_pc, "A full-width VISA delay moved the continuation");
  for (unsigned lane = 0; lane < 2; ++lane) {
    const auto &peer = final.registers.pe[lane];
    const auto fetch = std::uint64_t{second_fetch ? next_fetch : first_fetch} << raw_bits;
    const auto decoded = !second_fetch && (parallel || lane == 0 || taken)
                             ? std::uint64_t{decode} << raw_bits
                             : initial;
    const auto result =
        parallel && second_fetch ? (first_fetch + 2) * one : first.pe[lane].data[0][2];
    check(peer.data[0][0] == fetch && peer.data[0][1] == decoded && peer.data[0][2] == result &&
              peer.data[0][3] == 2U * one &&
              peer.astat == (parallel ? 0U : registers.pe[lane].astat),
          "The second full-width VISA slot changed an address, predicate or arithmetic flag");
  }
  core.restore(second);
  check(fixture::completed(core.run_until(clock + cycles), 1, cycles - 2) && core.state() == final,
        "A snapshot changed the full-width VISA delayed address samples");
  core.restore(beginning);
  check(fixture::completed(core.run_until(clock + cycles), 3, cycles) && core.state() == final,
        "Grouping a full-width VISA delayed branch changed its samples");
}

void check_visa_first_decode(const sharc::CompileOptions &options,
                             bool prepare_only,
                             bool install_only) {
  for (const auto word : {read_decode, decode_add, store_decode}) {
    auto program = visa_delayed_pipeline_program(word, nop);
    program.code.variants.front().layout.regions.push_back(
        fixture::normal_region(dm_base, dm_cells, dm_id));
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto native = sharc::Core::compile(program.code, options);
    DmWords ram{};
    ram.fill(untouched_word);
    const auto expected = ram;
    sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
    core.reset(visa_linear_entry, sharc::InstructionSet::visa);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    if (install_only) { continue; }
    auto registers = core.registers();
    registers.pe[0].astat = zero;
    registers.pe[0].data[0][1] = initial;
    registers.dag[0][1].index = dm_base;
    registers.dag[0][3].modifier = 2;
    core.set_registers(registers);
    const auto stopped = core.run(3);
    check(stopped.has_fault && stopped.fault.reason == sharc::FaultReason::unsupported_feature &&
              stopped.fault.address == visa_linear_entry + 3 && stopped.fault.instruction == word &&
              stopped.progress.instructions == 1 && core.registers().pe[0].data[0][1] == initial &&
              core.registers().pe[0].astat == registers.pe[0].astat &&
              core.registers().dag == registers.dag && ram == expected,
          "A taken full-width VISA JUMP exposed a first-slot DADDR effect");
  }
}

void verify_visa_delayed_pipeline(const sharc::CompileOptions &options,
                                  bool prepare_only,
                                  bool install_only) {
  check_visa_first_decode(options, prepare_only, install_only);
  for (const bool parallel : {false, true}) {
    const auto fetch = parallel ? fetch_add : read_fetch;
    const auto decode = parallel ? decode_slot_add : read_decode;
    for (const bool second_fetch : {false, true}) {
      auto program = visa_delayed_pipeline_program(fetch, second_fetch ? fetch : decode);
      if (prepare_only) {
        static_cast<void>(sharc::Core::lower(program.code, options));
        continue;
      }
      const auto native = sharc::Core::compile(program.code, options);
      sharc::Core core(program.memory(), options.mode);
      core.reset(visa_linear_entry, sharc::InstructionSet::visa);
      static_cast<void>(core.install(native, fixture::Program::variant_id));
      if (install_only) { continue; }
      for (const bool taken : {false, true}) {
        verify_visa_delay(core, second_fetch, taken, parallel);
      }
    }
  }
}

void check_visa_dm_delay(sharc::Core &core, DmWords &ram, bool taken, bool second_fetch) {
  constexpr auto first_slot = visa_linear_entry + 3;
  constexpr auto second_slot = visa_linear_entry + 6;
  const auto first_sample = taken ? visa_delay_target + 3 : first_slot + 12;
  const auto second_fetch_sample = taken ? visa_delay_target + 6 : second_slot + 12;
  const auto second_decode_sample = taken ? visa_delay_target : second_slot + 6;
  const auto second_sample = second_fetch ? second_fetch_sample : second_decode_sample;
  const auto continuation = taken ? visa_delay_target : second_slot + 3;
  const auto cycles = taken ? 4U : 3U;
  core.reset(visa_linear_entry, sharc::InstructionSet::visa);
  auto registers = core.registers();
  registers.mode1 = simd;
  registers.pe[0].astat = zero;
  registers.pe[1].astat = taken ? zero : 0;
  registers.dag[0][0].index = dm_base + 6;
  registers.dag[0][1].index = dm_base + 2;
  registers.dag[0][3].modifier = 2;
  core.set_registers(registers);
  ram.fill(untouched_word);
  const auto beginning = core.save();
  const auto clock = core.state().progress.base_cycles;
  auto expected = ram;
  expected[0] = expected[1] = first_sample;
  check(fixture::completed(core.run_until(clock + 2), 2, 2) && core.registers().pc == second_slot &&
            ram == expected,
        "The first VISA delay slot stored the wrong fetch burst");
  expected[2] = second_sample;
  if (taken || second_fetch) { expected[3] = second_sample; }
  if (!second_fetch) { registers.dag[0][1].index += 2; }
  check(fixture::completed(core.run_until(clock + cycles), 1, cycles - 2) &&
            core.registers().pc == continuation && core.registers().dag == registers.dag &&
            core.registers().pe == registers.pe && ram == expected,
        "The second VISA delay slot changed the stage sample, lane or DAG state");
  const auto final = core.state();
  core.restore(beginning);
  ram.fill(untouched_word);
  check(fixture::completed(core.run_until(clock + cycles), 3, cycles) && core.state() == final &&
            ram == expected,
        "VISA delayed DM stores changed on grouped snapshot replay");
}

void verify_visa_delayed_dm_pipeline(const sharc::CompileOptions &options,
                                     bool prepare_only,
                                     bool install_only) {
  for (const bool second_fetch : {false, true}) {
    auto program =
        visa_delayed_pipeline_program(store_fetch, second_fetch ? indexed_fetch : store_decode);
    program.code.variants.front().layout.regions.push_back(
        fixture::normal_region(dm_base, dm_cells, dm_id));
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto native = sharc::Core::compile(program.code, options);
    DmWords ram{};
    sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
    core.reset(visa_linear_entry, sharc::InstructionSet::visa);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    if (install_only) { continue; }
    for (const bool taken : {false, true}) { check_visa_dm_delay(core, ram, taken, second_fetch); }
  }
}

fixture::Program visa_mixed_decode_program(bool truncated) {
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t compact_immediate = 0x0f88002a0000; // R8 = 42.
  sharc::CodeSpan span;
  fixture::append(span, read_decode);
  fixture::append(span, compact_nop, fixture::Width::short_word);
  if (!truncated) {
    fixture::append(span, compact_immediate, fixture::Width::wide_word);
    fixture::append(span, read_decode);
    fixture::append(span, compact_immediate, fixture::Width::wide_word);
    fixture::append(span, compact_nop, fixture::Width::short_word);
  }
  fixture::Program program(std::array{nop});
  fixture::add_visa_code(program, visa_linear_entry, span.parcels);
  program.code.variants.front().entries.push_back(visa_linear_entry);
  return program;
}

void verify_mixed_decode(sharc::Core &core, std::uint32_t mode) {
  constexpr auto first = std::uint64_t{visa_linear_entry + 4} << raw_bits;
  constexpr auto second = std::uint64_t{visa_linear_entry + 11} << raw_bits;
  constexpr auto marker = std::uint64_t{42} << raw_bits;
  core.reset(visa_linear_entry, sharc::InstructionSet::visa);
  auto registers = core.registers();
  registers.mode1 = mode;
  registers.pe[0].astat = zero;
  for (auto &lane : registers.pe) { lane.data[0][1] = initial; }
  core.set_registers(registers);
  const auto deadline = core.state().progress.base_cycles + 4;
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa_linear_entry + 3 &&
            core.registers().pe[0].data[0][1] == first &&
            core.registers().pe[1].data[0][1] == initial,
        "DADDR did not sample the instruction following a single parcel");
  const auto checkpoint = core.save();
  check(fixture::completed(core.run(3), 3, 3) && core.registers().pc == visa_linear_entry + 9 &&
            core.registers().pe[0].data[0][8] == marker &&
            core.registers().pe[0].data[0][1] == second &&
            core.registers().pe[1].data[0][1] == initial,
        "DADDR did not sample the instruction following two parcels");
  const auto final = core.state();
  core.restore(checkpoint);
  check(fixture::completed(core.run_until(deadline), 3, 3) && core.state() == final,
        "Exact bounded replay changed the mixed-width DADDR sample");
}

void verify_visa_mixed_pipeline(const sharc::CompileOptions &options,
                                bool prepare_only,
                                bool install_only) {
  const auto truncated = visa_mixed_decode_program(true);
  const auto fault = fixture::refusal(truncated.code, "Accepted DADDR without both successors");
  check(fault.address == visa_linear_entry && fault.instruction == read_decode,
        "The missing decode successor changed the issuing instruction");
  auto program = visa_mixed_decode_program(false);
  if (prepare_only) {
    static_cast<void>(sharc::Core::lower(program.code, options));
    return;
  }
  const auto native = sharc::Core::compile(program.code, options);
  sharc::Core core(program.memory(), options.mode);
  core.reset(visa_linear_entry, sharc::InstructionSet::visa);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  if (install_only) { return; }
  for (const auto mode : {0U, simd}) { verify_mixed_decode(core, mode); }
}

constexpr unsigned mixed_delay_fallthrough = visa_linear_entry + 9;
constexpr unsigned mixed_delay_target = visa_linear_entry + 15;
constexpr std::uint64_t mixed_delay_decode = read_decode | always;
constexpr std::uint32_t mixed_delay_fallthrough_marker = 11;
constexpr std::uint32_t mixed_delay_target_marker = 77;

struct MixedDelayCase {
  unsigned parcels;
  std::uint64_t observer{mixed_delay_decode};
  bool compact_slot{};
};

fixture::Program mixed_delay_program(MixedDelayCase input) {
  const auto [parcels, observer, compact_slot] = input;
  constexpr std::uint64_t compact_nop = 0x000100000000;
  constexpr std::uint64_t compact_immediate = 0x0f88002a0000; // R8 = 42.
  constexpr std::uint64_t jump = 0x060004000000;              // IF EQ JUMP (DB).
  const auto target = mixed_delay_target + parcels - (compact_slot ? 2U : 0U);
  sharc::CodeSpan span;
  fixture::append(span, jump | target);
  fixture::append(span,
                  compact_slot ? compact_nop : nop,
                  compact_slot ? fixture::Width::short_word : fixture::Width::full_word);
  fixture::append(span, observer);
  const bool short_follower = parcels == 1;
  fixture::append(span,
                  short_follower ? compact_nop : compact_immediate,
                  short_follower ? fixture::Width::short_word : fixture::Width::wide_word);
  fixture::append(span, fixture::immediate(8, mixed_delay_fallthrough_marker));
  fixture::append(span, nop);
  fixture::append(span, fixture::immediate(8, mixed_delay_target_marker));
  fixture::append(span, nop);
  fixture::append(span, nop);
  fixture::Program program(std::array{nop});
  fixture::add_visa_code(program, visa_linear_entry, span.parcels);
  program.code.variants.front().entries.push_back(visa_linear_entry);
  return program;
}

struct MixedDelaySample {
  unsigned parcels;
  bool taken;
  bool store;
};

void check_mixed_delay_decode(sharc::Core &core, DmWords &ram, MixedDelaySample input) {
  const auto [parcels, taken, store] = input;
  core.reset(visa_linear_entry, sharc::InstructionSet::visa);
  auto registers = core.registers();
  registers.mode1 = simd;
  registers.pe[0].astat = taken ? zero : 0U;
  registers.pe[1].astat = registers.pe[0].astat;
  for (auto &lane : registers.pe) { lane.data[0][1] = initial; }
  core.set_registers(registers);
  ram.fill(untouched_word);
  const auto before = core.save();
  const auto clock = core.state().progress.base_cycles;
  const auto target = mixed_delay_target + parcels;
  const auto sampled = taken ? target : mixed_delay_fallthrough + parcels;
  const auto resume = taken ? target : mixed_delay_fallthrough;
  const auto clocks = taken ? 4U : 3U;
  check(fixture::completed(core.run_until(clock + 2), 2, 2) &&
            core.registers().pc == visa_linear_entry + 6 &&
            core.registers().pe[0].data[0][1] == initial && ram[0] == untouched_word,
        "A mixed-width JUMP did not hold the second delay slot");
  check(fixture::completed(core.run_until(clock + clocks), 1, clocks - 2) &&
            core.registers().pc == resume,
        "Second-slot retirement did not reach its mixed-width continuation");
  const auto data = store ? initial : (std::uint64_t{sampled} << raw_bits);
  const auto word = store ? sampled : untouched_word;
  check(core.registers().pe[0].data[0][1] == data && core.registers().pe[1].data[0][1] == data &&
            ram[0] == word && ram[1] == word && ram[2] == untouched_word,
        "Second-slot DADDR did not sample the redirected or compact sequential Decode address");
  const auto after = core.state();
  const auto written = ram;
  core.restore(before);
  ram.fill(untouched_word);
  check(fixture::completed(core.run_until(clock + clocks), 3, clocks) && core.state() == after &&
            ram == written,
        "Bounded replay changed the mixed-width delayed DADDR sample");
  const auto tail = taken ? 1U : 2U;
  const auto marker = taken ? mixed_delay_target_marker : mixed_delay_fallthrough_marker;
  check(fixture::completed(core.run(tail), tail, tail) &&
            core.registers().pe[0].data[0][8] == (std::uint64_t{marker} << raw_bits),
        "The mixed-width continuation did not reach its authored instruction");
}

void verify_mixed_delay_decode(const sharc::CompileOptions &options,
                               bool prepare_only,
                               bool install_only) {
  for (const auto parcels : {1U, 2U}) {
    for (const auto observer : {mixed_delay_decode, absolute_decode}) {
      auto program = mixed_delay_program({.parcels = parcels, .observer = observer});
      program.code.variants.front().layout.regions.push_back(
          fixture::normal_region(dm_base, dm_cells, dm_id));
      if (prepare_only) {
        static_cast<void>(sharc::Core::lower(program.code, options));
        continue;
      }
      const auto image = sharc::Core::compile(program.code, options);
      DmWords ram{};
      sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
      static_cast<void>(core.install(image, fixture::Program::variant_id));
      if (install_only) { continue; }
      for (const bool taken : {false, true}) {
        check_mixed_delay_decode(
            core, ram, {.parcels = parcels, .taken = taken, .store = observer == absolute_decode});
      }
    }
  }
  const auto fetch = mixed_delay_program({.parcels = 1, .observer = read_fetch});
  const auto fetch_fault = fixture::refusal(fetch.code, "Accepted mixed-width delayed FADDR");
  check(fetch_fault.address == visa_linear_entry + 6 && fetch_fault.instruction == read_fetch,
        "Mixed-width delayed FADDR refusal lost the observer");
  const auto short_slot = mixed_delay_program({.parcels = 1, .compact_slot = true});
  const auto slot_fault = fixture::refusal(short_slot.code, "Accepted a compact first delay slot");
  check(slot_fault.address == visa_linear_entry + 4 && slot_fault.instruction == mixed_delay_decode,
        "Compact delay-slot refusal lost the observer");
}

fixture::Program visa_fetch_prefix_program(bool compact_precedes,
                                           bool store,
                                           std::uint32_t entry = visa_linear_entry) {
  constexpr std::uint64_t short_nop = 0x000100000000;
  constexpr unsigned fetch_reserve = 4;
  sharc::CodeSpan span;
  if (compact_precedes) { fixture::append(span, short_nop, fixture::Width::short_word); }
  fixture::append(span, store ? store_fetch : read_fetch);
  for (unsigned i = 0; i < fetch_reserve; ++i) { fixture::append(span, nop); }
  fixture::append(span, short_nop, fixture::Width::short_word);
  fixture::append(span, nop);
  fixture::Program program(std::array{nop});
  fixture::add_visa_code(program, entry, span.parcels);
  auto &variant = program.code.variants.front();
  variant.entries.push_back(entry);
  variant.layout.regions.push_back(fixture::normal_region(dm_base, dm_cells, dm_id));
  return program;
}

void verify_visa_fetch_prefix_state(sharc::Core &core, DmWords &ram, bool store, unsigned mode) {
  constexpr unsigned width = 3;
  constexpr unsigned width_through_fetch = 4 * width;
  constexpr unsigned total = 6;
  constexpr unsigned width_through_short = (5 * width) + 1;
  constexpr auto address = visa_linear_entry + width_through_fetch;
  core.reset(visa_linear_entry, sharc::InstructionSet::visa);
  auto registers = core.registers();
  registers.mode1 = mode;
  for (auto &lane : registers.pe) { lane.data[0][0] = initial; }
  core.set_registers(registers);
  const auto deadline = core.state().progress.base_cycles + total;
  const auto before = core.save();
  ram.fill(untouched_word);
  check(fixture::completed(core.run(1), 1, 1) && core.registers().pc == visa_linear_entry + width,
        "The full-width VISA prefix changed the first retirement");
  if (store) {
    check(ram[0] == address && ram[1] == (mode == simd ? address : untouched_word),
          "A following compact packet advanced the earlier FADDR store");
  } else {
    const auto &lanes = core.registers().pe;
    const auto fetch = std::uint64_t{address} << raw_bits;
    check(lanes[0].data[0][0] == fetch && lanes[1].data[0][0] == (mode == simd ? fetch : initial),
          "A following compact packet advanced the earlier FADDR register sample");
  }
  constexpr auto remaining = total - 1;
  check(fixture::completed(core.run(remaining), remaining, remaining) &&
            core.registers().pc == visa_linear_entry + width_through_short,
        "The full-width prefix did not continue into the compact instruction");
  const auto final = core.state();
  const auto final_ram = ram;
  core.restore(before);
  ram.fill(untouched_word);
  check(fixture::completed(core.run_until(deadline), total, total) && core.state() == final &&
            ram == final_ram,
        "Bounded replay changed the full-width FADDR sample");
}

void verify_visa_fetch_prefix(const sharc::CompileOptions &options,
                              bool prepare_only,
                              bool install_only) {
  constexpr std::array forms{false, true};
  for (const auto store : forms) {
    const auto late = visa_fetch_prefix_program(true, store);
    const auto denied = fixture::refusal(late.code, "Accepted FADDR after a compact packet");
    check(denied.address == visa_linear_entry + 1 &&
              denied.instruction == (store ? store_fetch : read_fetch),
          "Mixed-predecessor FADDR refusal lost the issuing instruction");
    auto wrapping = visa_fetch_prefix_program(false, store, 0);
    auto &variant = wrapping.code.variants.front();
    constexpr std::uint32_t last_pc = 0xffffff;
    constexpr std::array compact{std::uint16_t{1}};
    fixture::add_visa_code(wrapping, last_pc, compact);
    variant.entries.push_back(last_pc);
    const auto wrapped = fixture::refusal(wrapping.code, "Accepted FADDR after VISA PC wrap");
    check(wrapped.address == 0 && wrapped.instruction == (store ? store_fetch : read_fetch),
          "A compact predecessor across PC wrap lost the issuing instruction");
    auto program = visa_fetch_prefix_program(false, store);
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto image = sharc::Core::compile(program.code, options);
    DmWords ram{};
    sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    if (!install_only) {
      for (const auto mode : {0U, simd}) { verify_visa_fetch_prefix_state(core, ram, store, mode); }
    }
  }
}

void check_uncached_pm_store(sharc::Core &core, DmWords &ram, unsigned mode, unsigned offset) {
  constexpr std::uint32_t entry = 0x88000;
  constexpr std::uint32_t disable_cache = 1U << 4;
  constexpr std::uint64_t initial_clock = 9;
  constexpr unsigned raw_shift = 8;
  core.reset(entry);
  auto registers = core.registers();
  registers.mode1 = mode;
  registers.mode2 = disable_cache;
  registers.emuclk = initial_clock;
  core.set_registers(registers);
  ram.fill(untouched_word);
  const auto before = core.save();
  const auto deadline = core.state().progress.base_cycles + 4;
  check(fixture::completed(core.run(1), 1, 1) &&
            core.registers().pe[0].data[0][0] == (initial_clock << raw_shift),
        "The PM conflict changed the preceding clock sample");
  check(fixture::completed(core.run(1), 1, 2) && core.registers().pc == entry + 2 &&
            ram[0] == entry + offset &&
            ram[1] == (mode == simd ? entry + offset : untouched_word) &&
            core.instruction_cache().known_empty,
        "The cache-disabled PM store did not sample or retire its reported miss");
  check(fixture::completed(core.run(1), 1, 1) &&
            core.registers().pe[0].data[0][1] == ((initial_clock + 3) << raw_shift),
        "The PM conflict did not stretch the next execute interval");
  const auto after = core.state();
  const auto written = ram;
  core.restore(before);
  ram.fill(untouched_word);
  check(fixture::completed(core.run_until(deadline), 3, 4) && core.state() == after &&
            ram == written,
        "The uncached PM address sample changed across exact bounded replay");

  core.restore(before);
  registers.mode2 = 0;
  core.set_registers(registers);
  ram.fill(untouched_word);
  check(fixture::completed(core.run(1), 1, 1), "The cached refusal fixture missed its PM store");
  const auto prior = core.state();
  const auto refused = core.run(1);
  check(refused.has_fault && refused.fault.address == entry + 1 &&
            refused.progress == sharc::Progress{} && core.registers() == prior.registers &&
            core.state().progress == prior.progress && ram[0] == untouched_word &&
            core.instruction_cache().known_empty,
        "An unqualified enabled-cache PM address store produced an effect");
}

void verify_uncached_pm_stores(const sharc::CompileOptions &options,
                               bool prepare_only,
                               bool install_only) {
  constexpr std::uint32_t entry = 0x88000;
  constexpr std::uint64_t read_clock = 0x76be80000000;      // R0 = EMUCLK.
  constexpr std::uint64_t read_next_clock = 0x76be80800000; // R1 = EMUCLK.
  constexpr std::uint64_t store_pm_decode = 0x136100090000; // PM(0x90000) = DADDR.
  const std::array forms{std::pair{program_store, 4U}, std::pair{store_pm_decode, 2U}};
  for (const auto &[store, offset] : forms) {
    fixture::Program program(std::array{read_clock, store, read_next_clock, nop, nop, nop}, entry);
    auto region = fixture::normal_region(dm_base, dm_cells, dm_id);
    region.space = sharc::MemorySpace::program;
    program.code.variants.front().layout.regions.push_back(region);
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto image = sharc::Core::compile(program.code, options);
    DmWords ram{};
    sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    if (!install_only) {
      for (const auto mode : {0U, simd}) { check_uncached_pm_store(core, ram, mode, offset); }
    }
  }
}

struct VisaIabStart {
  std::uint32_t address;
  std::uint32_t mode;
};

void check_linear_visa_iab(sharc::Core &core, VisaIabStart start) {
  const auto [entry, mode] = start;
  constexpr unsigned initial_instructions = 6;
  constexpr unsigned instruction_count = 8;
  constexpr unsigned end_offset = 14;
  constexpr unsigned mid_fetch = 21;
  constexpr unsigned mid_decode = 14;
  constexpr unsigned end_fetch = 27;
  constexpr unsigned end_decode = 20;
  // Table 4-3 permits one three-parcel request after opening space in the
  // five-parcel buffer. At the second observation Fetch1 holds its last address.
  constexpr std::array fetch_offsets{15U, 18U, 24U};
  core.reset(entry, sharc::InstructionSet::visa);
  auto registers = core.registers();
  // Restart resets the pipeline and control state while retaining the data banks.
  const auto retained_y = registers.pe[1].data[0];
  registers.mode1 = mode;
  core.set_registers(registers);
  const auto beginning = core.save();
  const auto deadline = core.state().progress.base_cycles + instruction_count;
  check(fixture::completed(
            core.run(initial_instructions), initial_instructions, initial_instructions),
        "Mixed VISA did not reach the held Fetch1 sample");
  check(core.registers().faddr == entry + mid_fetch && core.registers().daddr == entry + mid_decode,
        "Paused VISA state missed the projected Fetch1 or Decode address");
  const auto midpoint = core.save();
  constexpr auto remainder = instruction_count - initial_instructions;
  check(fixture::completed(core.run(remainder), remainder, remainder),
        "Mixed VISA did not resume to the full-width Fetch1 sample");
  const auto final = core.state();
  check(final.registers.faddr == entry + end_fetch && final.registers.daddr == entry + end_decode,
        "The resumed VISA state lost its original fetch phase");
  for (unsigned reg = 0; reg < fetch_offsets.size(); ++reg) {
    const auto expected = std::uint64_t{entry + fetch_offsets[reg]} << raw_bits;
    check(final.registers.pe[0].data[0][reg] == expected &&
              final.registers.pe[1].data[0][reg] == (mode == simd ? expected : retained_y[reg]),
          "Mixed VISA reported the wrong Fetch1 address or SIMD lane");
  }
  core.restore(midpoint);
  check(fixture::completed(core.run(remainder), remainder, remainder) && core.state() == final,
        "The paused VISA snapshot lost its original fetch phase");
  core.restore(beginning);
  check(final.registers.pc == entry + end_offset &&
            fixture::completed(core.run_until(deadline), instruction_count, instruction_count) &&
            core.state() == final,
        "An absolute cycle bound changed the mixed VISA Fetch1 projection");
}

constexpr std::uint32_t visa_restart_variant = 8;

void check_visa_variant_sample(sharc::Core &core, std::uint32_t first, unsigned skipped) {
  constexpr unsigned before_last_reads = 6;
  const auto reset_address = first + skipped;
  core.reset(reset_address, sharc::InstructionSet::visa);
  auto registers = core.registers();
  registers.mode1 = simd;
  core.set_registers(registers);
  const auto prefix = before_last_reads - skipped;
  check(fixture::completed(core.run(prefix), prefix, prefix),
        "The selected VISA variant missed its common observer address");
  constexpr unsigned middle_pc = 10;
  constexpr unsigned middle_fetch = 21;
  constexpr unsigned middle_decode = 14;
  check(core.registers().pc == first + middle_pc &&
            core.registers().faddr == first + middle_fetch + skipped &&
            core.registers().daddr == first + middle_decode,
        "The stopped VISA pipeline used the other variant's fetch history");
  const auto snapshot = core.save();
  constexpr unsigned remainder = 2;
  check(fixture::completed(core.run(remainder), remainder, remainder),
        "The selected VISA variant missed its final read");
  const auto final = core.state();
  // Each Fetch1 request spans three parcels from the entry. Skipping one
  // short NOP shifts the accepted request addresses by one parcel.
  constexpr std::array fetch_offsets{15U, 18U, 24U};
  for (unsigned lane = 0; lane < 2; ++lane) {
    for (unsigned reg = 0; reg < fetch_offsets.size(); ++reg) {
      check(final.registers.pe[lane].data[0][reg] ==
                (std::uint64_t{first + fetch_offsets[reg] + skipped} << raw_bits),
            "Native VISA FADDR used the other variant's initial refill");
    }
  }
  core.restore(snapshot);
  check(fixture::completed(core.run(remainder), remainder, remainder) && core.state() == final,
        "A VISA variant lost its sampled addresses after snapshot restore");
}

void verify_visa_iab_variants(fixture::Program program,
                              const sharc::CompileOptions &options,
                              std::uint32_t first,
                              bool install_only) {
  auto alternate = program.code.variants.front();
  alternate.id = visa_restart_variant;
  alternate.spans.resize(1);
  auto &span = alternate.spans.front();
  ++span.address;
  span.parcels.erase(span.parcels.begin());
  alternate.entries = {span.address};
  program.code.variants.push_back(std::move(alternate));
  const auto image = sharc::Core::compile(program.code, options);
  sharc::Core core(program.memory(), options.mode);
  const std::array variants{fixture::Program::variant_id, visa_restart_variant};
  for (unsigned skipped = 0; skipped < variants.size(); ++skipped) {
    static_cast<void>(core.install(image, variants[skipped]));
    if (!install_only) { check_visa_variant_sample(core, first, skipped); }
  }
}

void verify_linear_visa_iab(const sharc::CompileOptions &options,
                            bool prepare_only,
                            bool install_only) {
  constexpr std::uint32_t first_entry = 0x124400;
  constexpr std::uint32_t second_entry = 0x134400;
  constexpr unsigned register_shift = 23;
  constexpr std::uint64_t short_nop = 0x000100000000;
  constexpr std::uint64_t packed_marker = std::uint64_t{0x3f} << 16;
  constexpr auto fetch_r0 = read_fetch | packed_marker;
  constexpr auto fetch_r1 = fetch_r0 | (std::uint64_t{1} << register_shift);
  constexpr auto fetch_r2 = read_fetch | (std::uint64_t{2} << register_shift);
  sharc::CodeSpan span;
  for (unsigned i = 0; i < 3; ++i) { fixture::append(span, short_nop, fixture::Width::short_word); }
  fixture::append(span, fetch_r0, fixture::Width::wide_word);
  fixture::append(span, fixture::immediate(3, 1));
  fixture::append(span, fetch_r1, fixture::Width::wide_word);
  fixture::append(span, short_nop, fixture::Width::short_word);
  fixture::append(span, fetch_r2);
  constexpr unsigned prefetch_tail = 6;
  for (unsigned i = 0; i < prefetch_tail; ++i) { fixture::append(span, nop); }
  fixture::Program program(std::array{nop});
  auto &variant = program.code.variants.front();
  variant.spans.clear();
  variant.entries = {first_entry, second_entry};
  for (const auto entry : variant.entries) { fixture::add_visa_code(program, entry, span.parcels); }
  if (prepare_only) {
    static_cast<void>(sharc::Core::lower(program.code, options));
    return;
  }
  const auto image = sharc::Core::compile(program.code, options);
  sharc::Core core(program.memory(), options.mode);
  static_cast<void>(core.install(image, fixture::Program::variant_id));
  verify_visa_iab_variants(program, options, first_entry, install_only);
  if (install_only) { return; }
  for (const auto entry : variant.entries) {
    for (const auto mode : {0U, simd}) {
      check_linear_visa_iab(core, {.address = entry, .mode = mode});
    }
  }
  constexpr unsigned first_observation = 3;
  variant.entries.push_back(first_entry + first_observation);
  const auto fault = fixture::refusal(program.code, "Mixed Fetch1 accepted an overlapping entry");
  check(fault.address == first_entry + first_observation && fault.instruction == fetch_r0,
        "Refusing an ambiguous Fetch1 entry lost the issuing instruction");
}

constexpr std::uint32_t indexed_pm_entry = 0x88200;
constexpr std::uint64_t indexed_pm_clock = 0x65100;
constexpr std::uint32_t reverse_pm_index = 1U;

constexpr unsigned indexed_pm_alu_left = 4;
constexpr unsigned indexed_pm_alu_right = 5;
constexpr unsigned indexed_pm_alu_destination = 6;
constexpr std::array indexed_pm_multifunction_registers{1U, 8U, 12U};
constexpr std::uint64_t indexed_pm_alu_initial = 0x52;
constexpr std::uint32_t indexed_pm_overflow = 1U << 1;
constexpr std::uint32_t indexed_pm_carry = 1U << 3;
constexpr std::uint32_t indexed_pm_abs_sign = 1U << 4;
constexpr std::uint32_t indexed_pm_sticky = 1U << 2;
constexpr std::uint32_t indexed_pm_compare_history = 0xaa000000;
constexpr std::uint32_t indexed_pm_alu_flags = 0x43f;
constexpr std::uint32_t indexed_pm_alu_status = 0xff000000 | indexed_pm_alu_flags;
constexpr std::uint32_t indexed_pm_shift_status = 0x3800;
constexpr std::uint32_t indexed_pm_multiplier_status = 0x3c0;
constexpr std::uint32_t indexed_pm_multiplier_sticky = 0xf0;
constexpr std::uint32_t indexed_pm_old_shift_sign = 0x2000;
constexpr std::uint32_t indexed_pm_saturate = 1U << 13;
constexpr std::uint32_t indexed_pm_truncate = 1U << 15;
constexpr auto unsigned_maximum = std::numeric_limits<std::uint32_t>::max();
constexpr auto signed_maximum =
    static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max());
constexpr auto signed_minimum = signed_maximum + 1U;

struct PmParallelOp {
  std::uint64_t word{};
  std::array<std::uint64_t, 2> left{3U, 4U};
  std::array<std::uint64_t, 2> right{3U, 3U};
  std::array<std::optional<std::uint64_t>, 2> result{};
  std::array<std::optional<std::uint64_t>, 2> left_result{};
  std::array<std::array<std::uint64_t, 2>, indexed_pm_multifunction_registers.size()>
      multifunction_operands{};
  std::array<std::uint32_t, 2> flags{};
  std::array<std::uint32_t, 2> sticky{};
  std::array<std::uint32_t, 2> history{indexed_pm_compare_history, indexed_pm_compare_history};
  std::uint32_t mode{};
  std::uint32_t status_mask{indexed_pm_alu_status};
  std::uint64_t destination{indexed_pm_alu_initial};
  std::uint64_t word_scale{one};
};

constexpr std::array indexed_pm_arithmetic{
    PmParallelOp{.word = 0x01645, .result = {6U, 7U}}, // ADD
    PmParallelOp{.word = 0x02645,
                 .result = {0U, 1U},
                 .flags = {zero | indexed_pm_carry, indexed_pm_carry}}, // SUB
    PmParallelOp{.word = 0x05645,
                 .left = {unsigned_maximum, signed_maximum},
                 .right = {1U, 0U},
                 .result = {0U, signed_minimum},
                 .flags = {zero | indexed_pm_carry, negative | indexed_pm_overflow},
                 .sticky = {0U, indexed_pm_sticky}}, // ADD with carry
    PmParallelOp{.word = 0x06645,
                 .left = {0U, signed_minimum},
                 .right = {0U, 1U},
                 .result = {unsigned_maximum, signed_maximum},
                 .flags = {negative, indexed_pm_carry | indexed_pm_overflow},
                 .sticky = {0U, indexed_pm_sticky}}, // SUB with borrow
    PmParallelOp{.word = 0x09645,
                 .left = {unsigned_maximum - 4U, 11U},
                 .right = {2U, 4U},
                 .result = {unsigned_maximum - 1U, 8U},
                 .flags = {negative, 0U}}, // AVG, nearest even
    PmParallelOp{.word = 0x09645,
                 .left = {unsigned_maximum - 4U, 11U},
                 .right = {2U, 4U},
                 .result = {unsigned_maximum, 7U},
                 .flags = {negative, 0U},
                 .mode = indexed_pm_truncate},
    PmParallelOp{.word = 0x0a045,
                 .left = {unsigned_maximum, 4U},
                 .flags = {negative, 0U},
                 .history = {0x55000000, 0xd5000000}}, // Signed COMP
    PmParallelOp{.word = 0x0b045,
                 .left = {unsigned_maximum, 4U},
                 .right = {3U, 4U},
                 .flags = {0U, zero},
                 .history = {0xd5000000, 0x55000000}}, // Unsigned COMP
    PmParallelOp{.word = 0x21640, .result = {3U, 4U}}, // PASS
    PmParallelOp{.word = 0x22640,
                 .result = {unsigned_maximum - 2U, unsigned_maximum - 3U},
                 .flags = {negative, negative}}, // NEG
    PmParallelOp{.word = 0x25640,
                 .left = {signed_minimum, unsigned_maximum},
                 .result = {signed_minimum, 0U},
                 .flags = {negative, zero | indexed_pm_carry}}, // ADD carry
    PmParallelOp{.word = 0x26640,
                 .left = {0U, 0U},
                 .result = {unsigned_maximum, 0U},
                 .flags = {negative, zero | indexed_pm_carry}}, // SUB borrow
    PmParallelOp{.word = 0x29640,
                 .left = {unsigned_maximum, signed_maximum},
                 .result = {0U, signed_maximum},
                 .flags = {zero | indexed_pm_carry, indexed_pm_overflow},
                 .sticky = {0U, indexed_pm_sticky},
                 .mode = indexed_pm_saturate}, // Saturating INC
    PmParallelOp{.word = 0x2a640,
                 .left = {0U, signed_minimum},
                 .result = {unsigned_maximum, signed_minimum},
                 .flags = {negative, negative | indexed_pm_carry | indexed_pm_overflow},
                 .sticky = {0U, indexed_pm_sticky},
                 .mode = indexed_pm_saturate}, // Saturating DEC
    PmParallelOp{.word = 0x30640,
                 .left = {unsigned_maximum - 4U, signed_minimum},
                 .result = {5U, signed_minimum},
                 .flags = {indexed_pm_abs_sign,
                           indexed_pm_abs_sign | negative | indexed_pm_overflow}}, // ABS
    PmParallelOp{.word = 0x40645, .result = {3U, 0U}, .flags = {0U, zero}},        // AND
    PmParallelOp{.word = 0x41645, .result = {3U, 7U}},                             // OR
    PmParallelOp{.word = 0x42645, .result = {0U, 7U}, .flags = {zero, 0U}},        // XOR
    PmParallelOp{.word = 0x43640,
                 .result = {unsigned_maximum - 3U, unsigned_maximum - 4U},
                 .flags = {negative, negative}}, // NOT
    PmParallelOp{.word = 0x61645,
                 .left = {unsigned_maximum, 4U},
                 .result = {unsigned_maximum, 3U},
                 .flags = {negative, 0U}},                                             // Signed MIN
    PmParallelOp{.word = 0x62645, .left = {unsigned_maximum, 4U}, .result = {3U, 4U}}, // Signed MAX
    PmParallelOp{.word = 0x63645,
                 .left = {unsigned_maximum - 4U, 4U},
                 .result = {unsigned_maximum - 2U, 3U},
                 .flags = {negative, 0U}}, // CLIP
};

PmParallelOp indexed_pm_shift(const PipelineShift &shift) {
  // R6 = SHIFT R4 BY R5. An OR shift consumes the seeded high 32 bits of R6.
  constexpr std::uint64_t shift_registers = 0x200645;
  constexpr std::array<std::uint64_t, 2> shift_values{0x40000000, 0x80000000};
  constexpr std::array<std::uint64_t, 2> shift_counts{2U, 0xfffffffe};
  return {.word = shift_registers | shift.opcode,
          .left = shift_values,
          .right = shift_counts,
          .result = {shift.answers[0], shift.answers[1]},
          .flags = {shift.left_flags, 0U},
          .status_mask = indexed_pm_shift_status,
          .destination = (old_destination * one) | indexed_pm_alu_initial};
}

PmParallelOp indexed_pm_product(const PipelineProduct &product) {
  constexpr auto multiplier = std::uint64_t{1} << 20;
  constexpr unsigned opcode_shift = 12;
  constexpr std::uint64_t product_registers = 0x645; // R6 = R4 * R5.
  return {.word = multiplier | (product.opcode << opcode_shift) | product_registers,
          .left = product.left,
          .right = product.right,
          .result = {product.result[0], product.result[1]},
          .flags = product.status,
          .sticky = product.sticky,
          .status_mask = indexed_pm_multiplier_status,
          .word_scale = 1};
}

PmParallelOp indexed_pm_float(const FloatingParallel &form) {
  constexpr std::uint64_t opcode_mask = 0xff000;
  constexpr std::uint64_t binary_registers = 0x645; // F6 = F4 op F5.
  constexpr std::uint64_t unary_registers = 0x640;  // Operand Y is unused.
  constexpr std::array<std::uint64_t, 2> common_right{float_right, float_right};
  // The register transfer overwrote SUB's destination. The PM store does not.
  constexpr std::array<std::uint64_t, 2> difference{0xbf40000000, 0x4000000000}; // -0.75, 2.
  const bool sign = form.word == decode_float_copy_sign;
  const bool unary = form.word == fetch_float_pass || form.word == decode_float_negate ||
                     form.word == fetch_float_absolute;
  const auto &left = form.fetch ? float_left_add : float_left_sub;
  const auto &result = form.word == decode_float_sub ? difference : form.destination2;
  return {.word = (form.word & opcode_mask) | (unary ? unary_registers : binary_registers),
          .left = sign ? common_right : left,
          .right = sign ? float_left_add : common_right,
          .result = {result[0], result[1]},
          .flags = {expected_pipeline_float_status(form, 1, {}),
                    expected_pipeline_float_status(form, 2, {})},
          .status_mask = indexed_pm_alu_flags,
          .word_scale = 1};
}

// The difference overwrites R4/F4 while the sum still uses its old value.
constexpr std::array indexed_pm_dual_alu{
    PmParallelOp{
        .word = 0x074645,
        .left = {3, signed_maximum},
        .right = {3, 1},
        .result = {6, signed_minimum},
        .left_result = {0, signed_maximum - 1},
        .flags = {zero | indexed_pm_carry, negative | indexed_pm_overflow | indexed_pm_carry},
        .sticky = {0U, indexed_pm_sticky},
        .status_mask = indexed_pm_alu_flags},
    PmParallelOp{.word = 0x0f4645,
                 .left = float_left_add,
                 .right = {float_right, float_right},
                 .result = {0x4070000000, 0xc000000000},      // 3.75, -2.
                 .left_result = {0xbf40000000, 0xc0d0000000}, // -0.75, -6.5.
                 .flags = {float_alu | negative, float_alu | negative},
                 .status_mask = indexed_pm_alu_flags,
                 .word_scale = 1},
};

struct FloatingPmAluInputs {
  std::array<std::uint64_t, 2> left{0x4010000000, 0xc088000000};  // 2.25, -4.25.
  std::array<std::uint64_t, 2> right{0x3fc0000000, 0x4010000000}; // 1.5, 2.25.
  std::uint32_t mode{};
};

constexpr PmParallelOp floating_pm_multiply_alu(std::uint64_t word,
                                                std::array<std::uint64_t, 2> alu,
                                                std::array<std::uint32_t, 2> flags,
                                                FloatingPmAluInputs inputs = {}) {
  constexpr std::uint64_t two = 0x4000000000;
  constexpr std::uint64_t positive_product = 0x4040000000; // 3.
  constexpr std::uint64_t negative_product = 0xc040000000; // -3.
  constexpr std::array<std::uint64_t, 2> multiplier_operand{0x3fc0000000,
                                                            0xbfc0000000}; // 1.5, -1.5.
  return {.word = word,
          .left = {two, two},
          .result = {positive_product, negative_product},
          .left_result = {alu[0], alu[1]},
          .multifunction_operands = {multiplier_operand, inputs.left, inputs.right},
          .flags = {float_alu | flags[0], float_alu | flags[1] | multiplier_negative},
          .mode = inputs.mode,
          .status_mask = indexed_pm_alu_flags | indexed_pm_multiplier_status,
          .word_scale = 1};
}

// The product reads the old R4 even when the ALU overwrites it.
constexpr std::array indexed_pm_multifunction{
    PmParallelOp{
        .word = 0x446440,
        .left = {0x20000000U, 0x40000000U},
        .result = {0x10000000U, 0xe0000000U},
        .left_result = {10U, 0xfffffffeU},
        .multifunction_operands = {{{0x40000000U, 0xc0000000U}, {7U, 3U}, {3U, 0xfffffffbU}}},
        .flags = {0U, negative | multiplier_negative},
        .status_mask = indexed_pm_alu_flags | indexed_pm_multiplier_status},
    PmParallelOp{
        .word = 0x456440, // R4 = R8 - R12.
        .left = {0x20000000U, 0x40000000U},
        .result = {0x10000000U, 0xe0000000U},
        .left_result = {4U, 8U},
        .multifunction_operands = {{{0x40000000U, 0xc0000000U}, {7U, 3U}, {3U, 0xfffffffbU}}},
        .flags = {indexed_pm_carry, multiplier_negative},
        .status_mask = indexed_pm_alu_flags | indexed_pm_multiplier_status},
    PmParallelOp{
        .word = 0x466440, // R4 = AVG(R8,R12), half-way results round to even.
        .left = {0x20000000U, 0x40000000U},
        .result = {0x10000000U, 0xe0000000U},
        .left_result = {6U, 0xfffffffeU},
        .multifunction_operands = {{{0x40000000U, 0xc0000000U}, {7U, 3U}, {4U, 0xfffffffaU}}},
        .flags = {0U, negative | multiplier_negative},
        .status_mask = indexed_pm_alu_flags | indexed_pm_multiplier_status},
    PmParallelOp{
        .word = 0x466440, // TRUNC selects 5 and -1 from the same sums.
        .left = {0x20000000U, 0x40000000U},
        .result = {0x10000000U, 0xe0000000U},
        .left_result = {5U, 0xffffffffU},
        .multifunction_operands = {{{0x40000000U, 0xc0000000U}, {7U, 3U}, {4U, 0xfffffffaU}}},
        .flags = {0U, negative | multiplier_negative},
        .mode = indexed_pm_truncate,
        .status_mask = indexed_pm_alu_flags | indexed_pm_multiplier_status},
    floating_pm_multiply_alu(
        0x586440, {0x4070000000, 0xc000000000}, {0, negative}), // ADD 3.75, -2.
    floating_pm_multiply_alu(
        0x596440, {0x3f40000000, 0xc0d0000000}, {0, negative}), // SUB 0.75, -6.5.
    floating_pm_multiply_alu(0x5a6440,
                             {0x3fc0000000, 0xc120000000}, // FLOAT 3 and -5 BY -1 and +1.
                             {0, negative},
                             {.left = {0x300, 0xfffffffb00}, .right = {0xffffffff00, 0x100}}),
    floating_pm_multiply_alu(
        0x5b6440,
        {0xffffffff00, 0x200}, // FIX -1.25 and +1.75, nearest.
        {negative, 0},
        {.left = {0xbf20000000, 0x4060000000}, .right = {0x100, 0xffffffff00}}),
    floating_pm_multiply_alu(0x5b6440,
                             {0xfffffffe00, 0x100}, // FIX -1.25 and +1.75, TRUNC rounds down.
                             {negative, 0},
                             {.left = {0xbf20000000, 0x4060000000},
                              .right = {0x100, 0xffffffff00},
                              .mode = indexed_pm_truncate}),
    floating_pm_multiply_alu(
        0x5c6440, {0x3ff0000000, 0xbf80000000}, {0, negative}), // AVG 1.875, -1.
    floating_pm_multiply_alu(0x5d6440, {0x4010000000, 0x4088000000}, {0, indexed_pm_abs_sign}),
    floating_pm_multiply_alu(0x5e6440, {0x4010000000, 0x4010000000}, {0, 0}), // MAX 2.25, 2.25.
    floating_pm_multiply_alu(
        0x5f6440, {0x3fc0000000, 0xc088000000}, {0, negative}), // MIN 1.5, -4.25.
};

constexpr std::uint32_t indexed_pm_initial_status(unsigned lane, bool selected) {
  return indexed_pm_compare_history | indexed_pm_old_shift_sign | multiplier_negative |
         (lane == 1 ? indexed_pm_carry : 0U) | (selected ? zero : 0U);
}

struct IndexedPmCase {
  unsigned sample_offset;
  unsigned predicates;
  std::uint32_t lane_mode{simd};
  bool reversed{};
  bool preindexed{};
  bool external{};
  std::optional<std::int32_t> immediate = std::nullopt;
  PmParallelOp compute{};
};

void check_indexed_pm_compute(const sharc::Registers &registers, const IndexedPmCase &input) {
  for (unsigned lane = 0; lane < 2; ++lane) {
    const bool selected = (input.predicates & (1U << lane)) != 0;
    const bool computes =
        selected && (lane == 0 || input.lane_mode == simd) && input.compute.word != 0;
    const auto result = input.compute.result[lane];
    const auto expected =
        computes && result ? *result * input.compute.word_scale : input.compute.destination;
    const auto left_result = input.compute.left_result[lane];
    const auto expected_left = (computes && left_result ? *left_result : input.compute.left[lane]) *
                               input.compute.word_scale;
    const auto initial_status = indexed_pm_initial_status(lane, selected);
    const auto status_mask = input.compute.status_mask;
    const auto updated = input.compute.history[lane] | input.compute.flags[lane];
    const auto status =
        computes ? (initial_status & ~status_mask) | (updated & status_mask) : initial_status;
    const auto sticky = computes ? input.compute.sticky[lane] : 0U;
    const auto &peer = registers.pe[lane];
    check(peer.data[0][indexed_pm_alu_destination] == expected &&
              peer.data[0][indexed_pm_alu_left] == expected_left && peer.astat == status &&
              (peer.stky & (indexed_pm_sticky | indexed_pm_multiplier_sticky)) == sticky,
          "The PM address-stage conflict changed the parallel compute or its preserved flags");
  }
}

void check_uncached_indexed_pm(sharc::Core &core, DmWords &ram, const IndexedPmCase &input) {
  constexpr auto cadis = 1U << 4;
  constexpr std::uint32_t external_address = 0x200000;
  constexpr std::uint32_t reversed_internal = 0x9000; // Bit-reversed representation of 0x90000.
  const auto index = input.reversed ? 8U : 9U;
  constexpr unsigned modifier = 11;
  constexpr std::uint32_t stride = 2;
  const auto ordinary = input.external ? external_address : dm_base;
  const auto reversed = input.external ? dm_base : reversed_internal;
  const auto postmodified = input.reversed ? reversed : ordinary;
  const auto preindexed = input.preindexed || input.immediate.has_value();
  const auto preindexed_base =
      input.immediate ? ordinary - static_cast<std::uint32_t>(*input.immediate) : dm_base + stride;
  const auto address = preindexed ? preindexed_base : postmodified;
  const auto delta = input.preindexed ? ordinary - address : stride;
  core.reset(indexed_pm_entry);
  auto initial = core.registers();
  initial.emuclk = indexed_pm_clock;
  initial.mode1 = input.lane_mode | input.compute.mode | (input.reversed ? reverse_pm_index : 0U);
  initial.mode2 = cadis;
  initial.dag[0][index].index = address;
  initial.dag[0][modifier].modifier = delta;
  for (unsigned lane = 0; lane < 2; ++lane) {
    auto &peer = initial.pe[lane];
    peer.astat = indexed_pm_initial_status(lane, (input.predicates & (1U << lane)) != 0);
    peer.data[0][indexed_pm_alu_left] = input.compute.left[lane] * input.compute.word_scale;
    peer.data[0][indexed_pm_alu_right] = input.compute.right[lane] * input.compute.word_scale;
    peer.data[0][indexed_pm_alu_destination] = input.compute.destination;
    for (std::size_t operand = 0; operand < indexed_pm_multifunction_registers.size(); ++operand) {
      peer.data[0][indexed_pm_multifunction_registers[operand]] =
          input.compute.multifunction_operands[operand][lane] * input.compute.word_scale;
    }
  }
  core.set_registers(initial);
  ram.fill(untouched_word);
  const auto beginning = core.save();
  const auto clock = core.state().progress.base_cycles;
  check(fixture::completed(core.run(1), 1, 1), "The PM fixture did not reach its store");
  const auto pending = core.state();
  const auto effect = core.run(1);
  if (input.external) {
    check(effect.has_fault && effect.fault.reason == sharc::FaultReason::unsupported_feature &&
              effect.fault.address == indexed_pm_entry + 1 &&
              effect.progress == sharc::Progress{} && core.registers() == pending.registers &&
              core.state().progress == pending.progress && ram[0] == untouched_word,
          "An external indexed PM store changed state before refusal");
    return;
  }
  const auto selected = input.predicates & (input.lane_mode == simd ? 3U : 1U);
  const auto advanced = preindexed || selected == 0 ? address : address + stride;
  const auto sample = indexed_pm_entry + input.sample_offset;
  check(fixture::completed(effect, 1, 2) && core.registers().dag[0][index].index == advanced &&
            ram[0] == ((selected & 1U) != 0 ? sample : untouched_word) &&
            ram[1] == ((selected & 2U) != 0 ? sample : untouched_word) &&
            ram[2] == untouched_word && core.instruction_cache().known_empty,
        "The PM fetch conflict changed lane selection, the sample or the final index");
  check_indexed_pm_compute(core.registers(), input);
  check(fixture::completed(core.run(1), 1, 1) &&
            core.registers().pe[0].data[0][1] == ((indexed_pm_clock + 3) << raw_bits),
        "An indexed PM store lost the fetch stall before the following execute cycle");
  const auto finished = core.state();
  const auto written = ram;
  core.restore(beginning);
  ram.fill(untouched_word);
  check(fixture::completed(core.run_until(clock + 4), 3, 4) && core.state() == finished &&
            ram == written,
        "The indexed PM store changed on replay from before the fetch conflict");
}

void verify_uncached_indexed_pm(const sharc::CompileOptions &options,
                                bool prepare_only,
                                bool install_only) {
  constexpr std::uint64_t read_before = 0x76be80000000;      // R0 = EMUCLK.
  constexpr std::uint64_t read_after = 0x76be80800000;       // R1 = EMUCLK.
  constexpr std::uint64_t postmod_fetch = 0x52c1b0000000;    // IF EQ PM(I9,M11) = FADDR.
  constexpr std::uint64_t postmod_decode = 0x52c1b0800000;   // IF EQ PM(I9,M11) = DADDR.
  constexpr std::uint64_t immediate_fetch = 0xb360fffffffe;  // PM(-2,I9) = FADDR.
  constexpr std::uint64_t immediate_decode = 0xb36100000002; // PM(2,I9) = DADDR.
  constexpr auto dag_index_low = std::uint64_t{1} << 41;
  constexpr auto postmodify = std::uint64_t{1} << 44;

  struct StoreForm {
    std::uint64_t word;
    unsigned offset;
    bool reversed{};
    bool preindexed{};
    std::optional<std::int32_t> immediate = std::nullopt;
    PmParallelOp compute{};
  };

  std::vector stores{
      StoreForm{.word = postmod_fetch, .offset = 4U},
      StoreForm{.word = postmod_decode, .offset = 2U},
      StoreForm{.word = postmod_fetch & ~dag_index_low, .offset = 4U, .reversed = true},
      StoreForm{.word = postmod_fetch & ~postmodify, .offset = 4U, .preindexed = true},
      StoreForm{.word = postmod_decode & ~postmodify, .offset = 2U, .preindexed = true},
      StoreForm{.word = immediate_fetch, .offset = 4U, .immediate = -2},
      StoreForm{.word = immediate_decode, .offset = 2U, .immediate = 2}};
  const auto append_parallel = [&](const PmParallelOp &compute) {
    stores.push_back({.word = postmod_fetch | compute.word, .offset = 4U, .compute = compute});
    stores.push_back({.word = (postmod_decode & ~postmodify) | compute.word,
                      .offset = 2U,
                      .preindexed = true,
                      .compute = compute});
  };
  for (const auto &compute : indexed_pm_arithmetic) { append_parallel(compute); }
  for (const auto &shift : pipeline_shifts) { append_parallel(indexed_pm_shift(shift)); }
  for (const auto &product : fixed_products) { append_parallel(indexed_pm_product(product)); }
  append_parallel(indexed_pm_product(floating_product));
  for (const auto &form : floating_cases) {
    if (!form.multiply) { append_parallel(indexed_pm_float(form)); }
  }
  for (const auto &compute : indexed_pm_dual_alu) { append_parallel(compute); }
  for (const auto &compute : indexed_pm_multifunction) { append_parallel(compute); }
  auto indexed_options = options;
  for (const auto &[store, offset, reversed, preindexed, immediate, compute] : stores) {
    const auto context = compute.mode | (reversed ? reverse_pm_index : 0U);
    indexed_options.mode1_contexts = std::vector{context | simd};
    const bool test_sisd = compute.status_mask != indexed_pm_alu_status;
    if (test_sisd) { indexed_options.mode1_contexts->push_back(context); }
    fixture::Program program(std::array{read_before, store, read_after, nop, nop, nop},
                             indexed_pm_entry);
    auto region = fixture::normal_region(dm_base, dm_cells, dm_id);
    region.space = sharc::MemorySpace::program;
    program.code.variants.front().layout.regions.push_back(region);
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, indexed_options));
      continue;
    }
    const auto image = sharc::Core::compile(program.code, indexed_options);
    DmWords ram{};
    sharc::Core core(program.memory(dm_id, std::as_writable_bytes(std::span(ram))), options.mode);
    static_cast<void>(core.install(image, fixture::Program::variant_id));
    if (install_only) { continue; }
    for (const auto installed_mode : *indexed_options.mode1_contexts) {
      const unsigned first = immediate.has_value() ? 3 : 0;
      for (unsigned predicates = first; predicates < 4; ++predicates) {
        check_uncached_indexed_pm(core,
                                  ram,
                                  {.sample_offset = offset,
                                   .predicates = predicates,
                                   .lane_mode = installed_mode & simd,
                                   .reversed = reversed,
                                   .preindexed = preindexed,
                                   .immediate = immediate,
                                   .compute = compute});
      }
    }
    check_uncached_indexed_pm(core,
                              ram,
                              {.sample_offset = offset,
                               .predicates = 1,
                               .reversed = reversed,
                               .preindexed = preindexed,
                               .external = true,
                               .immediate = immediate,
                               .compute = compute});
  }
}

void verify_programs(sharc::ExecutionMode mode, bool prepare_only, bool install_only) {
  const sharc::CompileOptions options{
      .mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, simd}};
  check_read_only(options);
  verify_visa_pipeline(options, prepare_only, install_only);
  verify_compact_pipeline_moves(options, prepare_only, install_only);
  verify_compact_pipeline_stores(options, prepare_only, install_only);
  verify_compact_fetch_store(options, prepare_only, install_only);
  verify_visa_dm_pipeline(options, prepare_only, install_only);
  verify_visa_delayed_pipeline(options, prepare_only, install_only);
  verify_visa_delayed_dm_pipeline(options, prepare_only, install_only);
  verify_visa_mixed_pipeline(options, prepare_only, install_only);
  verify_mixed_delay_decode(options, prepare_only, install_only);
  verify_visa_fetch_prefix(options, prepare_only, install_only);
  verify_linear_visa_iab(options, prepare_only, install_only);
  verify_visa_pipeline_compute(options, prepare_only, install_only);
  verify_pipeline_compute_programs(options, prepare_only, install_only);
  verify_uncached_pm_stores(options, prepare_only, install_only);
  verify_uncached_indexed_pm(options, prepare_only, install_only);
  for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
    verify_pipeline_shift_programs(options, set, prepare_only, install_only);
    verify_pipeline_float_programs(options, set, prepare_only, install_only);
    verify_pipeline_product_programs(options, set, prepare_only, install_only);
  }
  verify_dm_programs(options, prepare_only, install_only);
  verify_dm_parallel_programs(options, prepare_only, install_only);
  verify_dm_pipeline_products(options, prepare_only, install_only);
  verify_dm_delayed_programs(options, prepare_only, install_only);
  verify_register_delay_programs(options, prepare_only, install_only);
  const std::array<std::span<const std::uint64_t>, 3> programs{linear, delay, loop};
  for (const auto words : programs) {
    fixture::Program program(words);
    if (prepare_only) {
      static_cast<void>(sharc::Core::lower(program.code, options));
      continue;
    }
    const auto native = sharc::Core::compile(program.code, options);
    sharc::Core core(program.memory(), mode);
    core.reset(start);
    static_cast<void>(core.install(native, fixture::Program::variant_id));
    if (install_only) { continue; }
    if (words[0] == delayed_jump) {
      verify_held(core, read_decode, true);
    } else if (words[0] == count_twice) {
      verify_held(core, read_fetch, false);
    } else {
      for (const auto mode1 : {0U, simd}) {
        for (unsigned predicates = 0; predicates < 4; ++predicates) {
          verify_linear(core, {.mode = mode1, .predicates = predicates});
        }
      }
    }
  }
}

auto focused_check(std::string_view command) {
  constexpr std::array choices{
      std::pair{std::string_view{"--visa-fetch-prefix"}, &verify_visa_fetch_prefix},
      std::pair{std::string_view{"--compact-fetch-store"}, &verify_compact_fetch_store},
      std::pair{std::string_view{"--uncached-pm"}, &verify_uncached_pm_stores},
      std::pair{std::string_view{"--uncached-indexed-pm"}, &verify_uncached_indexed_pm},
      std::pair{std::string_view{"--visa-delayed-decode"}, &verify_mixed_delay_decode},
      std::pair{std::string_view{"--linear-visa-iab"}, &verify_linear_visa_iab}};
  const auto *const selected = std::ranges::find_if(
      choices, [command](const auto &choice) { return choice.first == command; });
  return selected == choices.end() ? nullptr : selected->second;
}

} // namespace

int main(int argc, char **argv) {
  return fixture::run_test([&] {
    const auto command = argc == 2 ? std::string_view(argv[1]) : std::string_view{};
    const bool prepare_only = command == "--prepare-only";
    const bool install_only = command == "--install-only";
    const bool shifts_only = command == "--dm-shifts";
    const auto selected = focused_check(command);
    check(argc == 1 || prepare_only || install_only || shifts_only || selected != nullptr,
          "Unexpected pipeline test option");
    for (const auto mode : fixture::numeric_modes) {
      if (selected != nullptr) {
        selected(
            {.mode = mode, .callbacks = {}, .mode1_contexts = std::vector{0U, simd}}, false, false);
        continue;
      }
      if (!shifts_only) { verify_programs(mode, prepare_only, install_only); }
      if (!prepare_only && !install_only) { verify_dm_pipeline_shifts(mode); }
    }
  });
}
