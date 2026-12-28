// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"
#include "../support/words.hpp"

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
#include <utility>
#if defined(__linux__)
#include "../support/word_space.hpp"

#include <sys/mman.h>
#endif

namespace {
using fixture::check;
constexpr std::uint32_t ram_address = 0x90000, ram_id = 11;
constexpr std::uint64_t load_r0 = 0xa00000000000, store_r0 = 0xa10000000000;
constexpr std::uint64_t forced_long = 1ULL << 39;
constexpr unsigned instruction_bits = 48;
constexpr std::array<std::byte, 8> initial_ram{std::byte{0x11},
                                               std::byte{0x22},
                                               std::byte{0x33},
                                               std::byte{0x44},
                                               std::byte{0x55},
                                               std::byte{0x66},
                                               std::byte{0x77},
                                               std::byte{0x88}};

struct Program {
  fixture::Program code;
  std::array<std::byte, 8> ram = initial_ram;

  explicit Program(std::span<const std::uint64_t> words) : code(words) {
    code.code.variants[0].layout.regions.push_back(fixture::normal_region(ram_address, 2, ram_id));
  }

  sharc::Memory memory() { return code.memory(ram_id, ram); }
};

sharc::Registers initial() {
  sharc::Registers result;
  result.pc = fixture::code_address;
  result.dag[0][0].index = ram_address;
  return result;
}

void fault_prefixes() {
  const std::array words{fixture::immediate(2, 5), fixture::add(3, 2, 2), load_r0};
  for (const bool denied : {false, true}) {
    Program program(words);
    auto &layout = program.code.code.variants[0].layout.regions.back();
    layout.readable = !denied;
    layout.initialized = denied;
    auto mirror = layout;
    mirror.first += 4;
    program.code.code.variants[0].layout.regions.push_back(mirror);
    const auto native = sharc::Core::compile(program.code.code);
    sharc::Core core(program.memory());
    fixture::install(core, native, initial());
    const auto saved = core.save();
    auto expected = initial();
    expected.pe[0].data[0][2] = 5U << 8;
    expected.pe[0].data[0][3] = 10U << 8;
    fixture::boundary(expected, {.pc = expected.pc + 2, .clock = 2});
    const auto result = core.run(3);
    check(result.has_fault &&
              result.fault.reason == (denied ? sharc::FaultReason::access_fault
                                             : sharc::FaultReason::unsupported_feature) &&
              result.fault.identity == native.report().identity &&
              result.fault.address == expected.pc && result.fault.instruction == load_r0 &&
              result.fault.instruction_bits == instruction_bits &&
              result.fault.detail.contains(std::to_string(ram_address)) &&
              result.progress == sharc::Progress{.instructions = 2, .base_cycles = 2} &&
              core.registers() == expected,
          "memory failure lost identity, instruction, data address or completed native prefix");
    check(core.run(1).has_fault && core.registers() == expected, "memory fault was not latched");
    core.restore(saved);
    check(!core.run(2).has_fault && core.registers() == expected,
          "bound before failing memory changed the prefix");
    const auto partial = core.run(1);
    check(partial.has_fault && partial.progress == sharc::Progress{} &&
              core.registers() == expected,
          "partial memory failure retired an instruction or lost preceding state");
  }
}

void unexecuted_failure() {
  constexpr std::uint64_t jump_eq = 0x060000000000;
  const std::array words{
      jump_eq | (fixture::code_address + 2), load_r0, fixture::immediate(1, 7), std::uint64_t{0}};
  Program program(words);
  program.code.code.variants[0].layout.regions.back().readable = false;
  const auto native = sharc::Core::compile(program.code.code);
  sharc::Core core(program.memory());
  auto expected = initial();
  expected.pe[0].astat = 1;
  fixture::install(core, native, expected);
  const auto saved = core.save();
  const auto result = core.run(3);
  expected.pe[0].data[0][1] = 7U << 8;
  fixture::boundary(expected, {.pc = expected.pc + 4, .clock = 6});
  check(fixture::completed(result, 3, 6) && core.registers() == expected &&
            program.ram == initial_ram,
        "unit memory proof faulted an unexecuted branch");
  core.restore(saved);
  expected = initial();
  core.set_registers(expected);
  const auto fault = core.run(3);
  fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
  check(fault.has_fault && fault.fault.reason == sharc::FaultReason::access_fault &&
            fault.progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
            core.registers() == expected && program.ram == initial_ram,
        "failed unit proof lost the exact executed branch fault");
}

void changing_sparse_indices() {
  constexpr std::uint64_t modify_i0 = 0x160000000001;
  constexpr std::uint64_t load_r1 = load_r0 | (std::uint64_t{1} << 32);
  constexpr std::uint64_t load_r2 = load_r0 | (std::uint64_t{2} << 32);
  constexpr std::uint64_t first_raw = 0x4433221100;
  constexpr std::uint64_t second_raw = 0x8877665500;
  const std::array words{load_r0,
                         modify_i0,
                         std::uint64_t{0},
                         std::uint64_t{0},
                         load_r1,
                         modify_i0,
                         std::uint64_t{0},
                         std::uint64_t{0},
                         load_r2};
  Program program(words);
  const auto native = sharc::Core::compile(program.code.code);
  sharc::Core core(program.memory());
  auto expected = initial();
  fixture::install(core, native, expected);
  check(!core.run(2).has_fault, "sparse index prefix failed");
  const auto saved = core.save();
  const auto result = core.run(7);
  expected.pe[0].data[0][0] = first_raw;
  expected.pe[0].data[0][1] = second_raw;
  expected.dag[0][0].index += 2;
  fixture::boundary(expected, {.pc = expected.pc + 8, .clock = 8});
  check(result.has_fault && result.fault.address == expected.pc &&
            result.progress == sharc::Progress{.instructions = 6, .base_cycles = 6} &&
            core.registers() == expected && program.ram == initial_ram,
        "changing sparse address used an obsolete pointer or lost the exact fault prefix");
  sharc::Core resumed(program.memory());
  (void)resumed.install(native, fixture::Program::variant_id);
  resumed.restore(saved);
  check(resumed.run(7).has_fault && resumed.registers() == expected,
        "DAG snapshot retained a different Core's index continuation");
}

#if defined(__linux__)
void complete_word_space() {
  constexpr std::uint32_t index_before_wrap = 0xfffffffe;
  constexpr unsigned simd_mode_bit = 21;
  constexpr std::uint64_t last_raw = 0x8877665500;
  constexpr std::uint64_t first_raw = 0x4433221100;
  const std::array words{load_r0 | 1, store_r0 | 2};
  Program program(words);
  const fixture::Mapping mapping(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  auto storage = mapping.bytes();
  const auto last = storage.size() - 4;
  auto &layout = program.code.code.variants[0].layout.regions.back();
  layout.first = 0;
  layout.count = fixture::word_count;
  auto memory = program.memory();
  memory.regions.back().bytes = storage;
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code.code, mode);
    for (const bool simd : {false, true}) {
      std::ranges::copy(initial_ram, storage.begin());
      std::ranges::copy_n(
          initial_ram.begin() + 4, 4, storage.begin() + static_cast<std::ptrdiff_t>(last));
      sharc::Core core(memory, mode);
      auto expected = initial();
      expected.dag[0][0].index = index_before_wrap;
      expected.mode1 = simd ? 1U << simd_mode_bit : 0;
      fixture::install(core, native, expected);
      const auto result = core.run(2);
      expected.pe[0].data[0][0] = last_raw;
      if (simd) { expected.pe[1].data[0][0] = first_raw; }
      fixture::boundary(expected, {.pc = expected.pc + 2, .clock = 2});
      check(fixture::completed(result, 2, 2) && core.registers() == expected &&
                std::ranges::equal(storage.first(4), std::span(initial_ram).last(4)) &&
                std::ranges::equal(storage.subspan(4, 4),
                                   simd ? std::span(initial_ram).first(4)
                                        : std::span(initial_ram).last(4)) &&
                std::ranges::equal(storage.last(4), std::span(initial_ram).last(4)),
            "complete virtual word space lost raw values or wrapped address aliases");
    }
  }
}

void changing_complete_space() {
  constexpr unsigned turns = 16;
  constexpr unsigned input_words = 32;
  constexpr unsigned byte_bits = 8;
  constexpr unsigned simd_bit = 21;
  constexpr std::uint32_t output_address = 0xa0000;
  constexpr std::uint32_t old_status = 0x10000000;
  constexpr std::uint64_t modify_i0 = 0x160000000000;
  constexpr std::uint64_t modify_i1 = 0x160100000000;
  constexpr std::uint64_t decrement_r2 = 0x013e0002a220;
  constexpr std::uint64_t loop = 0x072000fffffa;
  constexpr unsigned instructions = (turns * 7) + 1;
  constexpr unsigned cycles = (turns * 11) - 2;
  constexpr unsigned scalar_sum = 136;
  constexpr unsigned x_sum = 256;
  constexpr unsigned y_sum = 272;
  constexpr std::byte untouched{0xa5};
  const fixture::Mapping mapping(fixture::word_space_bytes, PROT_READ | PROT_WRITE);
  auto storage = mapping.bytes();
  auto input = storage.subspan(std::size_t{ram_address} * 4, std::size_t{input_words} * 4);
  auto output =
      storage.subspan(std::size_t{output_address} * 4, (std::size_t{input_words} + 1) * 4);
  for (unsigned i = 0; i < input_words; ++i) {
    for (unsigned byte = 0; byte < 4; ++byte) {
      input[(i * 4) + byte] = static_cast<std::byte>((i + 1) >> (byte * byte_bits));
    }
  }
  for (const bool simd : {false, true}) {
    const unsigned step = simd ? 2U : 1U;
    const unsigned copied = turns * step;
    const auto copied_bytes = std::size_t{copied} * 4;
    const std::array words{load_r0,
                           fixture::add(3, 3, 0),
                           store_r0 | (std::uint64_t{1} << 41),
                           modify_i0 | step,
                           modify_i1 | step,
                           decrement_r2,
                           loop,
                           std::uint64_t{0}};
    Program program(words);
    auto &layout = program.code.code.variants[0].layout.regions.back();
    layout.first = 0;
    layout.count = fixture::word_count;
    auto memory = program.memory();
    memory.regions.back().bytes = storage;
    for (const auto mode : fixture::numeric_modes) {
      const auto native = fixture::compile(program.code.code, mode);
      sharc::Core core(memory, mode);
      auto expected = initial();
      expected.mode1 = simd ? 1U << simd_bit : 0;
      expected.dag[0][1].index = output_address;
      for (auto &lane : expected.pe) {
        lane.data[0][2] = turns << 8;
        lane.astat = old_status;
      }
      fixture::install(core, native, expected);
      std::ranges::fill(output, untouched);
      const auto result = core.run(instructions);
      expected.dag[0][0].index += copied;
      expected.dag[0][1].index += copied;
      expected.pe[0].data[0][0] = std::uint64_t{simd ? input_words - 1 : turns} << 8;
      expected.pe[0].data[0][2] = 0;
      expected.pe[0].data[0][3] = std::uint64_t{simd ? x_sum : scalar_sum} << 8;
      expected.pe[0].astat = old_status | 9;
      if (simd) {
        expected.pe[1].data[0][0] = 32U << 8;
        expected.pe[1].data[0][2] = 0;
        expected.pe[1].data[0][3] = y_sum << 8;
        expected.pe[1].astat = old_status | 9;
      }
      fixture::boundary(
          expected,
          {.pc = expected.pc + static_cast<std::uint32_t>(words.size()), .clock = cycles});
      check(fixture::completed(result, instructions, cycles) && core.registers() == expected &&
                std::ranges::equal(output.first(copied_bytes), input.first(copied_bytes)) &&
                std::ranges::all_of(output.subspan(copied_bytes),
                                    [](std::byte byte) { return byte == untouched; }),
            "whole-turn grant lost changing DAG indices, SIMD copy, checksum or guard bytes");
    }
  }
}
#endif

void rebound_snapshot() {
  const std::array words{load_r0, std::uint64_t{0}};
  Program first(words);
  Program second(words);
  constexpr std::byte changed_byte{0xff};
  second.ram[0] = changed_byte;
  const auto native = sharc::Core::compile(first.code.code);
  sharc::Core core(first.memory());
  fixture::install(core, native, initial());
  const auto saved = core.save();
  constexpr std::uint64_t first_raw = 0x4433221100;
  constexpr std::uint64_t second_raw = 0x443322ff00;
  check(!core.run(1).has_fault && core.registers().pe[0].data[0][0] == first_raw,
        "direct load byte order differs");
  core.restore(saved);
  core.set_memory(second.memory());
  check(core.run(1).has_fault, "memory replacement retained a native binding");
  core.restore(saved);
  (void)core.install(native, fixture::Program::variant_id);
  check(!core.run(1).has_fault && core.registers().pe[0].data[0][0] == second_raw,
        "snapshot or install retained an obsolete host storage pointer");
}

void code_alias_read() {
  const std::array words{load_r0, std::uint64_t{0}};
  Program program(words);
  auto &layout = program.code.code.variants[0].layout.regions.back();
  layout.storage_id = fixture::Program::storage_id;
  layout.byte_stride = fixture::Program::word_bytes;
  layout.writable = false;
  const auto original = program.code.bytes;
  for (const auto view : {sharc::MemoryView::normal_word, sharc::MemoryView::extended}) {
    layout.view = view;
    layout.byte_offset = view == sharc::MemoryView::normal_word ? 2 : 1;
    const auto native = sharc::Core::compile(program.code.code);
    sharc::Core core(program.memory());
    auto expected = initial();
    fixture::install(core, native, expected);
    const auto result = core.run(1);
    constexpr std::uint64_t projected_opcode = 0xa000000000;
    expected.pe[0].data[0][0] = projected_opcode;
    fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
    check(fixture::completed(result, 1, 1) && core.registers() == expected &&
              program.code.bytes == original,
          "data projection through a declared code-storage alias differs");
  }
}

void artifact_layout_validation() {
  const std::array words{load_r0};
  Program program(words);
  const auto artifact = sharc::Core::lower(program.code.code).artifact();
  auto &regions = program.code.code.variants.front().layout.regions;
  regions.push_back(regions.back());
  try {
    (void)sharc::Core::load(program.code.code, {}, artifact);
  } catch (const sharc::PreparationError &error) {
    check(error.fault().reason == sharc::FaultReason::invalid_image &&
              error.fault().address == ram_address &&
              error.fault().detail.contains("ambiguous memory"),
          "artifact load must identify the ambiguous guest range");
    return;
  }
  throw std::runtime_error("artifact load accepted an ambiguous layout");
}

void layout_validation() {
  const std::array words{load_r0};
  Program program(words);
  auto &regions = program.code.code.variants[0].layout.regions;
  const auto normal = regions.back();
  regions.push_back(normal);
  fixture::throws<sharc::PreparationError>([&] { (void)sharc::Core::lower(program.code.code); },
                                           "ambiguous data layout accepted");
  regions.pop_back();
  const auto instruction = regions.front();
  regions.push_back(instruction);
  regions.back().initialized = false;
  fixture::throws<sharc::PreparationError>([&] { (void)sharc::Core::lower(program.code.code); },
                                           "overlapping direct and callback code layouts accepted");
  regions.pop_back();
  regions.back().count = std::uint64_t{1} << 32;
  fixture::throws<sharc::PreparationError>([&] { (void)sharc::Core::lower(program.code.code); },
                                           "wrapping memory layout accepted");
  regions.back() = normal;
  const auto native = sharc::Core::compile(program.code.code);
  for (unsigned invalid = 0; invalid < 4; ++invalid) {
    auto memory = program.memory();
    if (invalid == 0) { memory.regions.pop_back(); }
    if (invalid == 1) { memory.regions.back().bytes = std::span(program.ram).first(3); }
    if (invalid == 2) { memory.regions.back().bytes = {}; }
    if (invalid == 3) { memory.regions.push_back({.storage_id = ram_id, .bytes = {}}); }
    sharc::Core core(memory);
    core.set_registers(initial());
    fixture::throws<sharc::PreparationError>(
        [&] { (void)core.install(native, fixture::Program::variant_id); },
        "invalid direct storage installed");
    check(core.registers() == initial() && core.state().progress == sharc::Progress{},
          "failed install changed guest state");
  }
}

void ordinary_region_alias() {
  constexpr std::uint64_t load_pm_r1 = 0xb00100000000;
  constexpr std::uint64_t raw = 0x12345678ab;
  constexpr std::uint64_t loaded = 0x1234567800;
  const std::array words{store_r0, load_pm_r1};
  Program program(words);
  auto &image = program.code.code;
  auto &layout = image.variants[0].layout;
  auto pm = layout.regions.back();
  pm.space = sharc::MemorySpace::program;
  layout.regions.push_back(pm);
  const auto generic = sharc::Core::lower(image);
  layout.ordinary_regions = true;
  fixture::throws<sharc::PreparationError>(
      [&] { (void)sharc::Core::load(image, {}, generic.artifact()); },
      "ordinary layout accepted an artifact for an unspecified loan");

  const auto native = sharc::Core::compile(image);
  sharc::Core core(program.memory());
  auto registers = initial();
  registers.dag[0][8].index = ram_address;
  registers.pe[0].data[0][0] = raw;
  fixture::install(core, native, registers);
  const auto result = core.run(2);
  registers.pe[0].data[0][1] = loaded;
  fixture::boundary(registers, {.pc = registers.pc + 2, .clock = 2});
  check(fixture::completed(result, 2, 2) && core.registers() == registers,
        "ordinary PM and DM lost their declared physical alias");
}

void incomplete_simd_store() {
  const std::array words{fixture::immediate(1, 9), store_r0};
  Program program(words);
  program.code.code.variants[0].layout.regions.back().count = 1;
  const auto native = sharc::Core::compile(program.code.code);
  sharc::Core core(program.memory());
  auto expected = initial();
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint64_t raw_x = 0x12345678ab;
  constexpr std::uint64_t raw_y = 0xfedcba9867;
  expected.mode1 = simd;
  expected.pe[0].data[0][0] = raw_x;
  expected.pe[1].data[0][0] = raw_y;
  fixture::install(core, native, expected);
  const auto result = core.run(2);
  expected.pe[0].data[0][1] = 9U << 8;
  expected.pe[1].data[0][1] = 9U << 8;
  fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
  check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
            result.progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
            core.registers() == expected && program.ram == initial_ram,
        "missing implicit SIMD storage allowed a partial direct-memory store");
}

struct ParallelProgram {
  fixture::Program code;

  ParallelProgram(std::span<const std::uint64_t> words, std::uint32_t first, std::uint64_t count)
      : code(words) {
    auto dm = fixture::normal_region(first, count, ram_id);
    auto pm = dm;
    pm.space = sharc::MemorySpace::program;
    auto &layout = code.code.variants[0].layout;
    layout.regions.push_back(dm);
    layout.regions.push_back(pm);
  }
};

constexpr std::uint32_t simd_bit = 1U << 21, cbufen = 1U << 24;
constexpr std::size_t word_bytes = 4;
constexpr unsigned word_shift = 8;

void short_word_alias(bool force) {
  constexpr auto normal_address = ram_address + 16;
  constexpr std::uint64_t load_pm_r2 = 0xb00200000000;
  constexpr std::uint64_t negative_offset = 0xffffffff;
  const auto qualifier = force ? forced_long : 0;
  const std::array words{load_r0 | qualifier, store_r0 | negative_offset | qualifier, load_pm_r2};
  fixture::Program program(words);
  auto &regions = program.code.variants.front().layout.regions;
  regions.push_back({.view = sharc::MemoryView::short_word,
                     .first = ram_address,
                     .count = 4,
                     .storage_id = ram_id,
                     .byte_stride = 2,
                     .initialized = true});
  auto alias = fixture::normal_region(normal_address, 2, ram_id);
  regions.push_back(alias);
  alias.space = sharc::MemorySpace::program;
  regions.push_back(alias);
  const auto native = sharc::Core::compile(program.code);
  for (const bool sign : {false, true}) {
    constexpr unsigned sse = 1U << 14;
    constexpr std::uint32_t x_word = 0x80014433;
    constexpr std::uint32_t y_word = 0xf1238877;
    constexpr std::uint32_t new_x = 0x80018001;
    constexpr std::uint32_t new_y = 0xf123f123;
    std::array<std::byte, 2 * word_bytes> ram{};
    fixture::put_word(ram.data(), x_word);
    fixture::put_word(ram.data() + word_bytes, y_word);
    sharc::Core core(program.memory(ram_id, ram));
    auto expected = initial();
    expected.mode1 = simd_bit | (sign ? sse : 0);
    expected.dag[0][0].index = ram_address + 1;
    expected.dag[0][8].index = normal_address;
    fixture::install(core, native, expected);
    const auto result = core.run(3);
    constexpr std::array<std::uint64_t, 2> x_raw{0x800100, 0xffff800100};
    constexpr std::array<std::uint64_t, 2> y_raw{0xf12300, 0xfffff12300};
    expected.pe[0].data[0][0] = x_raw[sign ? 1U : 0U];
    expected.pe[1].data[0][0] = y_raw[sign ? 1U : 0U];
    expected.pe[0].data[0][2] = std::uint64_t{new_x} << word_shift;
    expected.pe[1].data[0][2] = std::uint64_t{new_y} << word_shift;
    fixture::boundary(expected, {.pc = expected.pc + 3, .clock = 3});
    check(fixture::completed(result, 3, 3) && core.registers() == expected &&
              fixture::get_word(ram.data()) == new_x &&
              fixture::get_word(ram.data() + word_bytes) == new_y,
          "short-word stride, SSE or PM/DM storage alias differs");
  }
}

void wide_words(bool force) {
  constexpr auto extended_address = ram_address + 16;
  constexpr std::uint64_t store_s5_i1 = 0xa35500000000;
  constexpr std::uint64_t load_r5_i1 = 0xa20500000000;
  constexpr std::uint64_t store_s6_i2 = 0xa55600000000;
  constexpr std::uint64_t load_r7_i2 = 0xa40700000000;
  constexpr std::uint64_t mixed_packet = 0x22c89a800000; // R4=DM(I1,M3), R5=PM(I10,M11).
  const auto qualifier = force ? forced_long : 0;
  const std::array words{store_s5_i1 | qualifier,
                         load_r5_i1 | qualifier,
                         store_s6_i2 | qualifier,
                         load_r7_i2 | qualifier,
                         mixed_packet};
  fixture::Program program(words);
  auto &regions = program.code.variants.front().layout.regions;
  constexpr unsigned extended_offset = 11;
  regions.push_back({.view = sharc::MemoryView::long_word,
                     .first = ram_address,
                     .count = 1,
                     .storage_id = ram_id,
                     .byte_offset = 1,
                     .byte_stride = 10,
                     .initialized = true});
  regions.push_back({.view = sharc::MemoryView::extended,
                     .first = extended_address,
                     .count = 1,
                     .storage_id = ram_id,
                     .byte_offset = extended_offset,
                     .byte_stride = 6,
                     .initialized = true});
  auto pm = regions.back();
  pm.space = sharc::MemorySpace::program;
  regions.push_back(pm);
  const auto native = sharc::Core::compile(program.code);
  for (const bool broadcast : {false, true}) {
    constexpr std::uint32_t broadcast1 = 1U << 23;
    constexpr std::uint64_t raw_low = 0x2233445501;
    constexpr std::uint64_t raw_high = 0xb1b2b3b4ab;
    constexpr std::uint64_t raw_extended = 0x91a2b3c4d5;
    constexpr auto guard = std::byte{0x67};
    constexpr unsigned ram_bytes = 17;
    std::array<std::byte, ram_bytes> ram;
    ram.fill(guard);
    sharc::Core core(program.memory(ram_id, ram));
    auto expected = initial();
    expected.mode1 = simd_bit | (broadcast ? broadcast1 : 0);
    expected.dag[0][1].index = ram_address;
    expected.dag[0][2].index = extended_address;
    expected.dag[0][10].index = extended_address;
    auto &x = expected.pe[0].data[0];
    auto &y = expected.pe[1].data[0];
    y[4] = raw_high;
    y[5] = raw_low;
    y[6] = raw_extended;
    fixture::install(core, native, expected);
    const auto result = core.run(4);
    x[4] = (raw_high >> word_shift) << word_shift;
    x[5] = (raw_low >> word_shift) << word_shift;
    x[7] = raw_extended;
    if (broadcast) {
      y[4] = x[4];
      y[5] = x[5];
    }
    fixture::boundary(expected, {.pc = expected.pc + 4, .clock = 4});
    constexpr std::array expected_bytes{
        guard,
        std::byte{0x55},
        std::byte{0x44},
        std::byte{0x33},
        std::byte{0x22},
        std::byte{0xb4},
        std::byte{0xb3},
        std::byte{0xb2},
        std::byte{0xb1},
        guard,
        guard,
        std::byte{0xd5},
        std::byte{0xc4},
        std::byte{0xb3},
        std::byte{0xa2},
        std::byte{0x91},
        guard,
    };
    check(fixture::completed(result, 4, 4) && core.registers() == expected && ram == expected_bytes,
          "long or extended word transfer lost width, neighbor, broadcast or guard bytes");
    const auto mixed = core.run(1);
    std::swap(x[4], x[5]);
    if (broadcast) { std::swap(y[4], y[5]); }
    fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 5});
    check(fixture::completed(mixed, 1, 1) && core.registers() == expected && ram == expected_bytes,
          "PM extended-word writeback overrode a DM long-word neighbor");
  }
}

struct Peripheral {
  struct Access {
    sharc::MemorySpace space{};
    std::uint32_t address{};
    std::uint64_t word{};
    bool writing{};
    bool operator==(const Access &) const = default;
  };

  sharc::Core *core{};
  sharc::MemoryView format{sharc::MemoryView::normal_word};
  std::array<std::uint64_t, 2> words{};
  std::array<Access, 4> trace{};
  std::array<std::optional<sharc::IoInstruction>, 4> instructions{};
  unsigned calls{}, refusals{}, yield_on{}, fault_on{};

  bool access(sharc::MemorySpace space,
              sharc::MemoryView view,
              std::uint32_t address,
              std::uint64_t &word,
              bool writing) noexcept {
    const auto index = address - ram_address;
    if (view != format || index >= words.size() || calls >= trace.size()) { return false; }
    try {
      (void)core->run(1);
    } catch (const std::logic_error &) { ++refusals; }
    if (!writing) { word = words[index]; }
    instructions[calls] = core->current_io_instruction();
    trace[calls++] = {.space = space, .address = address, .word = word, .writing = writing};
    if (calls == yield_on) { core->request_yield(); }
    if (calls == fault_on) { return false; }
    if (writing) { words[index] = word; }
    return true;
  }

  sharc::Io binding() noexcept {
    return {.owner = this,
            .read =
                [](void *owner,
                   sharc::MemorySpace space,
                   sharc::MemoryView view,
                   std::uint32_t address,
                   std::uint64_t &value) noexcept {
                  return static_cast<Peripheral *>(owner)->access(
                      space, view, address, value, false);
                },
            .write =
                [](void *owner,
                   sharc::MemorySpace space,
                   sharc::MemoryView view,
                   std::uint32_t address,
                   const std::uint64_t value) noexcept {
                  auto word = value;
                  return static_cast<Peripheral *>(owner)->access(space, view, address, word, true);
                }};
  }
};

// The low pair is an owner window. Other pairs map the same two physical
// words in alternating order. Every cell has its own permission check.
void mixed_banks(Program &program) {
  auto &layout = program.code.code.variants.front().layout;
  layout.ordinary_regions = true;
  layout.regions.back().initialized = false;
  constexpr unsigned cells = 16;
  for (unsigned cell = 0; cell < cells; ++cell) {
    auto region = fixture::normal_region(ram_address + 2 + cell, 1, ram_id);
    region.byte_offset = ((cell ^ (cell >> 1)) & 1U) * sizeof(std::uint32_t);
    region.writable = cell != cells - 1;
    layout.regions.push_back(region);
  }
}

void finite_addressing(sharc::ExecutionMode mode) {
  constexpr std::uint64_t load_r1 = 0xa00100000000;
  constexpr std::uint64_t modify = 0x160000000001;
  constexpr std::uint64_t first = 0x4433221100;
  constexpr std::uint64_t second = 0x8877665500;
  const std::array words{load_r0, store_r0 | 2, modify, std::uint64_t{}, std::uint64_t{}, load_r1};
  Program program(words);
  mixed_banks(program);
  const auto image = sharc::Core::compile(
      program.code.code, {.mode = mode, .callbacks = {}, .owner_io_boundaries = true});
  constexpr std::uint32_t owner_value = 0x78563412;
  constexpr auto denied_address = ram_address + 17;
  Peripheral device{.words = {owner_value, 0}, .fault_on = 1};
  auto memory = program.memory();
  memory.io = device.binding();
  sharc::Core core(memory, mode);
  device.core = &core;
  auto registers = initial();
  registers.dag[0][0].index += 2;
  registers.mode1 = simd_bit;
  fixture::install(core, image, registers);
  const auto start = core.save();
  check(fixture::completed(core.run_until_before_io(1), 1, 1) &&
            core.registers().pe[0].data[0][0] == first &&
            core.registers().pe[1].data[0][0] == second && program.ram == initial_ram,
        "SIMD load across two finite banks lost a lane or crossed the cycle deadline");
  auto swapped = initial_ram;
  std::ranges::rotate(swapped, swapped.begin() + 4);
  check(fixture::completed(core.run_until_before_io(6), 5, 5) && program.ram == swapped &&
            core.registers().dag[0][0].index == ram_address + 3 &&
            core.registers().pe[0].data[0][1] == first &&
            core.registers().pe[1].data[0][1] == first && device.calls == 0,
        "A changing address missed an alias, crossed an I/O cut or duplicated an owner read");

  // The second cell of the store is read-only. The first must stay untouched.
  program.ram = initial_ram;
  registers.dag[0][0].index = ram_address + 14;
  fixture::install(core, image, registers);
  auto denied = core.run(2);
  check(denied.has_fault && denied.fault.reason == sharc::FaultReason::access_fault &&
            denied.fault.address == registers.pc + 1 &&
            denied.fault.detail.contains(std::to_string(denied_address)) &&
            denied.progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
            program.ram == initial_ram && device.calls == 0,
        "An invalid second cell committed a store or reported the wrong fault");

  core.restore(start);
  fixture::install(core, image, initial());
  auto pending = core.save();
  const auto cut = core.run_until_before_io(6);
  check(cut.before_owner_io && cut.progress == sharc::Progress{} && device.calls == 0,
        "A mixed owner window was read before admission");
  auto refused = core.run(1);
  check(refused.has_fault && refused.fault.reason == sharc::FaultReason::access_fault &&
            refused.progress == sharc::Progress{} && device.calls == 1,
        "A refused mixed read retired its instruction");
  core.restore(pending);
  constexpr sharc::IoInstruction issue{
      .base_cycle = 0, .pc = fixture::code_address, .variant = fixture::Program::variant_id};
  check(fixture::completed(core.run(1), 1, 1) && device.calls == 2 &&
            device.instructions[0] == issue && device.instructions[1] == issue &&
            core.registers().pe[0].data[0][0] == (std::uint64_t{owner_value} << word_shift),
        "Mixed bank retry changed the issue, duplicated I/O or lost the owner value");
}

// R1 must see the preceding store through its alias. I1 selects either
// ordinary RAM, a read-only cell or an owner write late in the same run.
void checked_prefix(sharc::ExecutionMode mode) {
  constexpr std::uint64_t load_alias = 0xa00100000002;
  constexpr std::uint64_t store_i1 = 0xa30100000000;
  constexpr std::uint64_t value = 0x44332211;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint64_t deadline = 50;
  constexpr unsigned i0 = 0x10;
  constexpr unsigned interlock = 2;
  constexpr std::uint32_t prefix = 6;
  constexpr auto denied_address = ram_address + 17;
  const std::array code{fixture::immediate(i0, ram_address + 2),
                        load_r0,
                        store_r0 | 1,
                        load_alias,
                        nop,
                        nop,
                        store_i1,
                        load_r0,
                        nop,
                        nop,
                        nop};
  Program program(code);
  mixed_banks(program);
  program.code.code.variants.front().owner_boundaries = {fixture::code_address + 10};
  const auto native = sharc::Core::compile(program.code.code,
                                           {.mode = mode,
                                            .callbacks = {},
                                            .mode1_context = 0,
                                            .owner_io_boundaries = true,
                                            .local_cycle_fences = true});
  Peripheral device{.fault_on = 1};
  auto memory = program.memory();
  memory.io = device.binding();
  sharc::Core core(memory, mode);
  device.core = &core;
  auto start = initial();
  auto written = initial_ram;
  fixture::put_word(written.data() + 4, value);
  for (const auto destination : {ram_address + 3, denied_address, ram_address}) {
    program.ram = initial_ram;
    start.dag[0][1].index = destination;
    fixture::install(core, native, start);
    const auto saved = core.save();
    // The first address consumes the newly written I0. A deadline
    // during its two stall cycles allows exactly this load to retire.
    const auto clipped = core.run_until_before_io(2, sharc::OwnerIoPolicy::local_callbacks);
    check(fixture::completed(clipped, 2, 2 + interlock) && clipped.last_instruction_start == 1 &&
              program.ram == initial_ram && device.calls == 0,
          "DAG interlock crossed the first store");
    core.restore(saved);
    const auto result = core.run_until_before_io(deadline);
    const auto instructions = destination == ram_address + 3 ? code.size() - 1 : prefix;
    auto expected = start;
    expected.dag[0][0].index += 2;
    expected.pe[0].data[0][0] = value << word_shift;
    expected.pe[0].data[0][1] = value << word_shift;
    fixture::boundary(expected,
                      {.pc = start.pc + static_cast<std::uint32_t>(instructions),
                       .clock = instructions + interlock});
    check(result.progress == sharc::Progress{.instructions = instructions,
                                             .base_cycles = instructions + interlock} &&
              core.registers() == expected && device.calls == 0 && program.ram == written,
          "A preflight touched the owner or changed the prefix, aliases or stores");
    if (destination == denied_address) {
      check(result.has_fault && result.fault.address == start.pc + prefix &&
                result.fault.reason == sharc::FaultReason::access_fault &&
                result.fault.detail.contains(std::to_string(destination)),
            "Bad late store lost its fault");
    } else if (destination == ram_address) {
      check(result.before_owner_io && !result.has_fault, "Grant crossed a late owner store");
      const auto pending = core.save();
      const auto rejected = core.run(1);
      check(rejected.has_fault && rejected.progress == sharc::Progress{} && device.calls == 1 &&
                device.words.front() == 0 && core.registers() == expected,
            "Rejected late write retired");
      core.restore(pending);
      const sharc::IoInstruction issue{.base_cycle = prefix + interlock,
                                       .pc = start.pc + prefix,
                                       .variant = fixture::Program::variant_id};
      check(fixture::completed(core.run(1), 1, 1) && device.calls == 2 &&
                device.instructions[0] == issue && device.instructions[1] == issue &&
                device.words.front() == value && program.ram == written,
            "Owner retry repeated a predecessor or changed the store clock");
    } else {
      check(!result.has_fault && result.before_owner_io, "Aliased RAM missed its closing boundary");
    }
    core.restore(saved);
  }
}

void paired_masked_run(sharc::ExecutionMode mode) {
  constexpr std::uint64_t eq_store = 0x52c082001612;
  constexpr std::uint64_t nop = 0;
  constexpr std::uint64_t payload = 0x12345678ab;
  constexpr auto stored = (payload >> word_shift) << word_shift;
  constexpr unsigned copies = 16;
  constexpr unsigned pair = 2;
  Program program(std::array{load_r0, nop, nop, eq_store, nop, load_r0, nop, nop});
  program.code.code.variants.front().owner_boundaries = {fixture::code_address + 7};
  auto &layout = program.code.code.variants.front().layout;
  layout.ordinary_regions = true;
  layout.regions.back().initialized = false;
  for (unsigned i = 1; i <= copies; ++i) {
    layout.regions.push_back(fixture::normal_region(ram_address + (i * pair), pair, ram_id));
  }
  const auto image = sharc::Core::compile(program.code.code,
                                          {.mode = mode,
                                           .callbacks = {},
                                           .mode1_context = simd_bit,
                                           .owner_io_boundaries = true,
                                           .local_cycle_fences = true});
  auto memory = program.memory();
  Peripheral device{};
  memory.io = device.binding();
  sharc::Core core(memory, mode);
  device.core = &core;
  for (const unsigned offset : {1U, 2U}) {
    auto before = initial();
    before.mode1 = simd_bit;
    before.pe[1].astat = 1;
    before.pe[1].data[0][4] = payload;
    before.dag[0][0].index += 4;
    before.dag[0][1].index = ram_address + offset;
    before.dag[0][3].modifier = 2;
    program.ram = initial_ram;
    fixture::install(core, image, before);
    auto expected = initial_ram;
    fixture::put_word(expected.data() + ((offset - 1) * word_bytes),
                      static_cast<std::uint32_t>(payload >> word_shift));
    const auto result = core.run_until_before_io(64);
    check(fixture::completed(result, 7, 7) && device.calls == 0 && result.before_owner_io &&
              program.ram == expected &&
              core.registers().dag[0][1].index == ram_address + offset + 2 &&
              core.registers().pe[offset - 1].data[0][0] == stored,
          "Masked lane or postmodify changed across a direct or split pair");
  }
}

void masked_bank_store(sharc::ExecutionMode mode) {
  // Only the implicit lane is selected. Its peer would access the owner window.
  constexpr std::uint64_t eq_store = 0x52c082001612;
  Program program(std::array{eq_store});
  mixed_banks(program);
  const auto image = sharc::Core::compile(
      program.code.code, {.mode = mode, .callbacks = {}, .owner_io_boundaries = true});
  auto memory = program.memory();
  Peripheral device{};
  memory.io = device.binding();
  sharc::Core core(memory, mode);
  device.core = &core;
  auto registers = initial();
  registers.mode1 = simd_bit;
  registers.pe[1].astat = 1;
  constexpr std::uint64_t payload = 0x12345678ab;
  registers.pe[1].data[0][4] = payload;
  registers.dag[0][1].index = ram_address + 1;
  registers.dag[0][3].modifier = 2;
  fixture::install(core, image, registers);
  auto after = initial_ram;
  fixture::put_word(after.data(), static_cast<std::uint32_t>(payload >> word_shift));
  const auto result = core.run_until_before_io(1);
  check(fixture::completed(result, 1, 1) && !result.before_owner_io && device.calls == 0 &&
            program.ram == after && core.registers().dag[0][1].index == ram_address + 3,
        "A masked explicit lane touched I/O or hid a native implicit store");
}

struct NativeReadStorage {
  std::span<std::byte> bytes;
  const sharc::Core *core{};
  std::optional<sharc::IoInstruction> issue;
  unsigned int writes{};
  bool reject{};

  static bool write(void *owner,
                    sharc::MemorySpace space,
                    sharc::MemoryView view,
                    std::uint32_t address,
                    const std::uint64_t value) noexcept {
    auto &storage = *static_cast<NativeReadStorage *>(owner);
    ++storage.writes;
    storage.issue = storage.core->current_io_instruction();
    if (storage.reject || space != sharc::MemorySpace::data ||
        view != sharc::MemoryView::normal_word || address != ram_address) {
      return false;
    }
    constexpr unsigned int byte_bits = std::numeric_limits<std::uint8_t>::digits;
    for (unsigned int index = 0; index < sizeof(std::uint32_t); ++index) {
      storage.bytes[index] = static_cast<std::byte>(value >> (index * byte_bits));
    }
    return true;
  }
};

void native_reads_with_owner_writes(sharc::ExecutionMode mode) {
  constexpr auto base = fixture::code_address;
  constexpr std::uint32_t marker = 0xff123456;
  constexpr auto load_r1 = load_r0 | (std::uint64_t{1} << 32);
  constexpr std::uint64_t expected = std::uint64_t{marker} << word_shift;
  constexpr sharc::IoInstruction store{
      .base_cycle = 2, .pc = base + 2, .variant = fixture::Program::variant_id};
  Program program(std::array{load_r0, fixture::immediate(0, marker), store_r0, load_r1});
  auto &layout = program.code.code.variants.front().layout;
  layout.regions.back().write_via_io = true;
  fixture::throws<sharc::PreparationError>(
      [&] { static_cast<void>(fixture::compile(program.code.code, mode)); },
      "A write callback on a protected layout was accepted");
  layout.ordinary_regions = true;
  const auto normal = fixture::compile(program.code.code, mode);
  const auto image = sharc::Core::compile(
      program.code.code, {.mode = mode, .callbacks = {}, .owner_io_boundaries = true});
  NativeReadStorage owner{.bytes = program.ram, .issue = std::nullopt};
  auto memory = program.memory();
  memory.io = {.owner = &owner, .write = NativeReadStorage::write};
  sharc::Core core(memory, mode);
  owner.core = &core;
  fixture::install(core, normal, initial());
  const auto without_boundaries = core.state();
  fixture::throws<std::logic_error>(
      [&] { static_cast<void>(core.run_until_before_io(4)); },
      "An ordinary image accepted a grant with an unprepared owner boundary");
  check(core.state() == without_boundaries && owner.writes == 0,
        "The refused grant modified guest state");
  fixture::install(core, image, initial());
  const auto start = core.save();
  const auto cut = core.run_until_before_io(4);
  check(!cut.has_fault && cut.before_owner_io && cut.execution == sharc::ExecutionState::yielded &&
            cut.progress == sharc::Progress{.instructions = 2, .base_cycles = 2} &&
            core.registers().pc == store.pc && owner.writes == 0 && program.ram == initial_ram,
        "Native prefix executed an owner write or stopped at the wrong instruction");
  const auto stopped = core.state();
  const auto repeat = core.run_until_before_io(4);
  check(repeat.before_owner_io && repeat.progress == sharc::Progress{} && stopped == core.state(),
        "Retrying the owner cut changed guest state");
  check(fixture::completed(core.run_until(4), 2, 2) && owner.writes == 1 && owner.issue == store &&
            core.registers().pe[0].data[0][1] == expected,
        "A native read missed the owner write or used an incorrect issue clock");
  core.restore(start);
  program.ram = initial_ram;
  owner.reject = true;
  const auto result = core.run_until(4);
  constexpr sharc::Progress prefix{.instructions = 2, .base_cycles = 2};
  check(result.has_fault && result.fault.reason == sharc::FaultReason::access_fault &&
            result.fault.address == store.pc && result.progress == prefix &&
            program.ram == initial_ram && owner.writes == 2 && owner.issue == store &&
            !core.current_io_instruction(),
        "A refused write changed native backing or lost its retired prefix");
}

void extended_io() {
  const std::array words{load_r0, store_r0 | 1};
  Program program(words);
  auto &region = program.code.code.variants.front().layout.regions.back();
  region.initialized = false;
  region.view = sharc::MemoryView::extended;
  constexpr auto mode = sharc::ExecutionMode::fast_fp32;
  const auto native = fixture::compile(program.code.code, mode);
  constexpr std::uint64_t device_word = 0xaabbcc123456789a;
  constexpr std::uint64_t raw = 0x123456789a;
  Peripheral peripheral{.format = region.view, .words = {device_word, 0}};
  auto memory = program.code.memory();
  memory.io = peripheral.binding();
  sharc::Core core(memory, mode);
  peripheral.core = &core;
  auto expected = initial();
  expected.mode1 = simd_bit;
  fixture::install(core, native, expected);
  const auto result = core.run(2);
  expected.pe[0].data[0][0] = raw;
  fixture::boundary(expected, {.pc = expected.pc + 2, .clock = 2});
  check(fixture::completed(result, 2, 2) && core.registers() == expected && peripheral.calls == 2 &&
            peripheral.words[1] == raw,
        "extended I/O lost its declared width, raw extension or explicit lane");
}

void runtime_io() {
  constexpr std::uint64_t device_word = 0x123456789a;
  constexpr std::uint64_t normal = 0x3456789a;
  constexpr unsigned marker = 9;
  const std::array words{load_r0, store_r0 | 1, fixture::immediate(1, marker)};
  Program program(words);
  program.code.code.variants[0].layout.regions.back().initialized = false;
  const auto native = sharc::Core::compile(program.code.code);
  Peripheral peripheral{.words = {device_word, 0}, .yield_on = 1, .fault_on = 2};
  auto memory = program.code.memory();
  memory.io = peripheral.binding();
  sharc::Core core(memory);
  peripheral.core = &core;
  auto expected = initial();
  fixture::install(core, native, expected);
  const auto result = core.run_until(20);
  expected.pe[0].data[0][0] = normal << word_shift;
  fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
  constexpr auto dm = sharc::MemorySpace::data;
  check(result.execution == sharc::ExecutionState::yielded && !result.has_fault &&
            result.progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
            core.registers() == expected && peripheral.calls == 1 && peripheral.refusals == 1 &&
            peripheral.trace[0] ==
                Peripheral::Access{.space = dm, .address = ram_address, .word = device_word},
        "I/O read did not complete before the synchronous yield");
  const auto saved = core.save();
  const auto fault = core.run(2);
  check(fault.has_fault && fault.fault.reason == sharc::FaultReason::access_fault &&
            fault.fault.identity == native.report().identity &&
            fault.fault.address == expected.pc && fault.fault.instruction == words[1] &&
            fault.fault.detail.contains(std::to_string(ram_address + 1)) &&
            fault.progress == sharc::Progress{} && core.registers() == expected &&
            peripheral.trace[1] ==
                Peripheral::Access{
                    .space = dm, .address = ram_address + 1, .word = normal, .writing = true} &&
            peripheral.words[1] == 0 && peripheral.refusals == 2,
        "a false I/O result retired the store or lost fault context");
  core.restore(saved);
  peripheral.yield_on = 3;
  const auto retry = core.run(1);
  fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 2});
  check(retry.execution == sharc::ExecutionState::yielded &&
            retry.progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
            core.registers() == expected && peripheral.words[1] == normal,
        "yield took effect after the instruction budget boundary or lost the store");
  const auto finish = core.run(1);
  check(fixture::completed(finish, 1, 1) && peripheral.calls == 3 && peripheral.refusals == 3 &&
            core.registers().pe[0].data[0][1] == (marker << word_shift),
        "resume after I/O re-executed the effect or skipped ordinary code");
  constexpr auto variant = fixture::Program::variant_id;
  constexpr auto pc = fixture::code_address;
  constexpr sharc::IoInstruction first{.base_cycle = 0, .pc = pc, .variant = variant};
  constexpr sharc::IoInstruction second{.base_cycle = 1, .pc = pc + 1, .variant = variant};
  check(peripheral.instructions[0] == first && peripheral.instructions[1] == second &&
            peripheral.instructions[2] == second && !core.current_io_instruction(),
        "Callback issue position changed across yield, refusal and retry");
}

void io_after_native_prefix(sharc::ExecutionMode mode) {
  constexpr std::uint64_t nop = 0;
  const std::array words{nop, nop, load_r0, store_r0 | 1, nop};
  Program program(words);
  program.code.code.variants[0].layout.regions.back().initialized = false;
  const auto image = fixture::compile(program.code.code, mode);
  constexpr unsigned first_writes = 17;
  Peripheral peripheral{.words = {first_writes, 0}};
  auto memory = program.code.memory();
  memory.io = peripheral.binding();
  sharc::Core core(memory, mode);
  peripheral.core = &core;
  fixture::install(core, image, initial());
  const auto start = core.save();
  constexpr auto base = fixture::code_address;
  constexpr auto variant = fixture::Program::variant_id;
  constexpr sharc::IoInstruction load{.base_cycle = 2, .pc = base + 2, .variant = variant};
  constexpr sharc::IoInstruction store{.base_cycle = 3, .pc = base + 3, .variant = variant};
  for (const bool split : {false, true}) {
    core.restore(start);
    peripheral.calls = 0;
    if (split) {
      check(fixture::completed(core.run_until(2), 2, 2) && !core.current_io_instruction(),
            "The callback became visible before its instruction");
    }
    const auto expected = split ? 3U : 5U;
    check(fixture::completed(core.run_until(5), expected, expected) &&
              peripheral.instructions[0] == load && peripheral.instructions[1] == store &&
              peripheral.calls == 2 && peripheral.words[1] == first_writes &&
              !core.current_io_instruction(),
          "The callback lost exact issue position inside a native prefix");
  }
}

void delayed_io() {
  constexpr auto target = fixture::code_address + 4;
  constexpr std::uint64_t jump_with_delay = 0x063e04000000 | target;
  const std::array words{jump_with_delay,
                         fixture::immediate(1, 1),
                         load_r0,
                         fixture::immediate(2, 2),
                         fixture::immediate(3, 3)};
  Program program(words);
  program.code.code.variants[0].layout.regions.back().initialized = false;
  const auto native = sharc::Core::compile(program.code.code);
  Peripheral peripheral{.words = {7, 0}, .yield_on = 1};
  auto memory = program.code.memory();
  memory.io = peripheral.binding();
  sharc::Core core(memory);
  peripheral.core = &core;
  fixture::install(core, native, initial());
  const auto result = core.run(5);
  const auto after = core.registers();
  check(result.execution == sharc::ExecutionState::yielded &&
            result.progress == sharc::Progress{.instructions = 3, .base_cycles = 4} &&
            after.pc == target && after.pe[0].data[0][0] == (7U << word_shift) &&
            after.pe[0].data[0][1] == (1U << word_shift) && after.pe[0].data[0][2] == 0 &&
            after.pe[0].data[0][3] == 0,
        "I/O yield lost the delayed branch or advanced into its target");
  constexpr sharc::IoInstruction slot_issue{
      .base_cycle = 2, .pc = fixture::code_address + 2, .variant = fixture::Program::variant_id};
  check(peripheral.instructions[0] == slot_issue && !core.current_io_instruction(),
        "The delay-slot access did not expose its instruction issue cycle");
  const auto finish = core.run(1);
  check(fixture::completed(finish, 1, 1) && peripheral.calls == 1 &&
            core.registers().pe[0].data[0][3] == (3U << word_shift),
        "delayed I/O yield lost the prepared destination continuation");
}

void immediate_store_io(sharc::ExecutionMode mode) {
  constexpr std::uint32_t payload = 0x765432ab;
  constexpr std::uint64_t opcode = 0x92c000000000; // DM(I1,M3) = immediate.
  constexpr auto store = opcode | payload;
  constexpr unsigned refusal = 2;
  constexpr unsigned stop_after = 2;
  constexpr unsigned postmodify = 2;
  const std::array words{store, std::uint64_t{0}};
  Program program(words);
  program.code.code.variants.front().layout.regions.back().initialized = false;
  const auto native = fixture::compile(program.code.code, mode);
  auto before = initial();
  before.mode1 = simd_bit;
  before.dag[0][1].index = ram_address;
  before.dag[0][3].modifier = postmodify;
  for (const bool reject : {false, true}) {
    Peripheral device{.yield_on = reject ? 0U : 1U, .fault_on = reject ? refusal : 0U};
    auto memory = program.code.memory();
    memory.io = device.binding();
    sharc::Core core(memory, mode);
    device.core = &core;
    fixture::install(core, native, before);
    const auto result = core.run(stop_after);
    constexpr auto dm = sharc::MemorySpace::data;
    check(device.calls == refusal && device.words[0] == payload &&
              device.trace[0] ==
                  Peripheral::Access{
                      .space = dm, .address = ram_address, .word = payload, .writing = true} &&
              device.trace[1] ==
                  Peripheral::Access{
                      .space = dm, .address = ram_address + 1, .word = payload, .writing = true},
          "immediate store changed payload or explicit-before-implicit callback order");
    if (reject) {
      check(result.has_fault && result.fault.reason == sharc::FaultReason::access_fault &&
                result.fault.instruction == store && result.progress == sharc::Progress{} &&
                device.words[1] == 0 && core.registers() == before,
            "refused implicit store committed DAG state or retired the packet");
    } else {
      auto expected = before;
      expected.dag[0][1].index += postmodify;
      fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
      check(result.execution == sharc::ExecutionState::yielded &&
                fixture::completed(result, 1, 1) && device.words[1] == payload &&
                core.registers() == expected,
            "immediate store yielded before both writes and the shared DAG update");
    }
  }
}

void forced_store_io(sharc::ExecutionMode mode) {
  constexpr std::uint64_t store_s5 = 0x115500000000 | forced_long | ram_address;
  constexpr std::array<std::uint64_t, 2> payload{0x12345678, 0xaabbccdd};
  const std::array words{store_s5, std::uint64_t{0}};
  Program program(words);
  program.code.code.variants.front().layout.regions.back().initialized = false;
  const auto native = fixture::compile(program.code.code, mode);
  Peripheral device{.fault_on = 2};
  auto memory = program.code.memory();
  memory.io = device.binding();
  sharc::Core core(memory, mode);
  device.core = &core;
  auto before = initial();
  before.mode1 = simd_bit;
  before.pe[1].data[0][5] = (payload[0] << word_shift) | 1;
  before.pe[1].data[0][4] = (payload[1] << word_shift) | 2;
  fixture::install(core, native, before);
  const auto result = core.run(2);
  constexpr auto dm = sharc::MemorySpace::data;
  const std::array expected{
      Peripheral::Access{.space = dm, .address = ram_address, .word = payload[0], .writing = true},
      Peripheral::Access{
          .space = dm, .address = ram_address + 1, .word = payload[1], .writing = true}};
  check(result.has_fault && result.fault.reason == sharc::FaultReason::access_fault &&
            result.fault.instruction == store_s5 && result.progress == sharc::Progress{} &&
            result.fault.detail.contains(std::to_string(ram_address + 1)) &&
            device.calls == expected.size() && device.trace[0] == expected[0] &&
            device.trace[1] == expected[1] && device.words[0] == payload[0] &&
            device.words[1] == 0 && core.registers() == before,
        "forced long callback refusal lost ordered same-PE payloads or precise progress");
}

enum class StorePredicate : std::uint8_t { equal, flag0 };

void predicated_store_io(sharc::ExecutionMode mode,
                         unsigned mask,
                         StorePredicate predicate = StorePredicate::equal) {
  constexpr std::uint64_t eq_store = 0x52c082001612;   // IF EQ R6=R1+R2, DM(I1,M3)=R4.
  constexpr std::uint64_t flag_store = 0x52d282001612; // Same operations with IF FLAG0_IN.
  const bool samples_flag = predicate == StorePredicate::flag0;
  const auto store = samples_flag ? flag_store : eq_store;
  constexpr std::array<std::uint64_t, 2> payload{0x12345678, 0xaabbccdd};
  constexpr unsigned both = 3;
  constexpr unsigned postmodify = 2;
  const std::array words{store};
  Program program(words);
  auto &target = program.code.code.variants.front().layout.regions.back();
  target.first = (mask & 1) != 0 ? ram_address : ram_address + 1;
  target.count = mask == 0 ? 1U : static_cast<std::uint64_t>(std::popcount(mask));
  target.initialized = false;
  const auto native = sharc::Core::compile(
      program.code.code, {.mode = mode, .callbacks = {}, .owner_io_boundaries = true});
  Peripheral device{.fault_on = mask == both ? 2U : 0U};
  auto memory = program.code.memory();
  memory.io = device.binding();
  sharc::Core core(memory, mode);
  device.core = &core;
  auto before = initial();
  before.mode1 = simd_bit;
  before.dag[0][1].index = ram_address;
  before.dag[0][3].modifier = postmodify;
  if (samples_flag) {
    constexpr std::uint32_t direction = 2;
    before.flags = direction | static_cast<std::uint32_t>(mask == both);
    before.flag_latches = static_cast<std::uint32_t>(mask == 0);
  }
  for (unsigned lane = 0; lane < before.pe.size(); ++lane) {
    auto &pe = before.pe[lane];
    pe.astat = ((mask >> lane) & 1U) ^ static_cast<std::uint32_t>(samples_flag);
    pe.data[0][1] = 1U << word_shift;
    pe.data[0][2] = 2U << word_shift;
    pe.data[0][4] = (payload[lane] << word_shift) | 1;
  }
  fixture::install(core, native, before);
  const auto prefix = core.run_until_before_io(1);
  if (mask != 0) {
    check(prefix.before_owner_io && !prefix.has_fault && prefix.progress == sharc::Progress{} &&
              core.registers() == before && device.calls == 0,
          "The selected I/O lane changed state before the native owner boundary");
  }
  const auto result = mask == 0 ? prefix : core.run(1);
  auto expected = before;
  if (mask != both) {
    if (mask != 0) {
      const auto lane = mask == 1 ? 0U : 1U;
      expected.pe[lane].data[0][6] = 3U << word_shift;
      expected.pe[lane].astat = 0;
      expected.dag[0][1].index += postmodify;
    }
    fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
    check(fixture::completed(result, 1, 1),
          "disabled predicated access faulted or skipped retirement");
  } else {
    check(result.has_fault && result.fault.reason == sharc::FaultReason::access_fault &&
              result.fault.instruction == store && result.progress == sharc::Progress{} &&
              result.fault.detail.contains(std::to_string(ram_address + 1)) && device.words[1] == 0,
          "predicated implicit refusal lost its instruction or earlier store");
  }
  check(core.registers() == expected &&
            device.calls == static_cast<unsigned int>(std::popcount(mask)),
        "predicated store changed masked state or communicated a masked lane");
  unsigned call{};
  for (unsigned lane = 0; lane < payload.size(); ++lane) {
    if ((mask & (1U << lane)) == 0) { continue; }
    const auto stored = mask == both && lane != 0 ? 0 : payload[lane];
    check(device.trace[call++] == Peripheral::Access{.space = sharc::MemorySpace::data,
                                                     .address = ram_address + lane,
                                                     .word = payload[lane],
                                                     .writing = true} &&
              device.words[lane] == stored,
          "predicated store lost the selected old operand or callback order");
  }
}

void predicated_fifo_refusal(sharc::ExecutionMode mode) {
  // IF EQ R6 = BITEXT 1, DM(I1,M3) = R4.
  constexpr std::uint64_t store = 0x82c082140160;
  const std::array words{store};
  Program program(words);
  const auto native = fixture::compile(program.code.code, mode);
  sharc::Core core(program.memory(), mode);
  auto before = initial();
  before.mode1 = simd_bit;
  before.dag[0][1].index = ram_address;
  before.dag[0][3].modifier = 2;
  before.pe[1].astat = 1;
  before.pe[1].data[0][4] = 1U << word_shift;
  fixture::install(core, native, before);
  const auto result = core.run(1);
  check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
            result.fault.instruction == store && result.fault.detail.contains("bit FIFO") &&
            result.progress == sharc::Progress{} && core.registers() == before &&
            program.ram == initial_ram,
        "invalid type-6 FIFO operation committed the selected store or index update");
}

void predicated_modifier_interlock(sharc::ExecutionMode mode) {
  constexpr unsigned m3 = 0x23;
  constexpr std::uint64_t load = 0x42c002000000; // IF EQ R4 = DM(M3,I1).
  constexpr std::uint64_t loaded_word = 0x8877665500;
  const std::array words{fixture::immediate(m3, 1), load};
  Program program(words);
  const auto native = fixture::compile(program.code.code, mode);
  sharc::Core core(program.memory(), mode);
  auto expected = initial();
  expected.dag[0][1].index = ram_address;
  expected.pe[0].astat = 1;
  fixture::install(core, native, expected);
  const auto result = core.run(2);
  expected.dag[0][3].modifier = 1;
  expected.pe[0].data[0][4] = loaded_word;
  fixture::boundary(expected, {.pc = expected.pc + 2, .clock = 4});
  check(fixture::completed(result, 2, 4) && core.registers() == expected,
        "pre-modified access missed its M-register interlock or used the old address");
}

void predicated_forced_pair(sharc::ExecutionMode mode) {
  // IF EQ R6 = R1 + R2, R5 = DM(I1,M3)(LW).
  constexpr std::uint64_t load = 0x52c042801612;
  constexpr std::uint64_t low = 0x4433221100;
  constexpr std::uint64_t high = 0x8877665500;
  const std::array words{load};
  Program program(words);
  const auto native = fixture::compile(program.code.code, mode);
  sharc::Core core(program.memory(), mode);
  auto expected = initial();
  expected.mode1 = simd_bit;
  expected.pe[0].astat = 1;
  expected.dag[0][1].index = ram_address;
  expected.dag[0][3].modifier = 2;
  expected.pe[0].data[0][1] = 1U << word_shift;
  expected.pe[0].data[0][2] = 2U << word_shift;
  fixture::install(core, native, expected);
  expected.pe[0].data[0][5] = low;
  expected.pe[0].data[0][4] = high;
  expected.pe[0].data[0][6] = 3U << word_shift;
  expected.pe[0].astat = 0;
  expected.dag[0][1].index += 2;
  fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
  check(fixture::completed(core.run(1), 1, 1) && core.registers() == expected,
        "selected forced-long packet lost its same-PE pair or retired the masked lane");
}

void predicated_wide_implicit(sharc::ExecutionMode mode, bool force, bool write) {
  // IF EQ R6 = R1 + R2, R5 = DM(I1,M3), or the corresponding store.
  constexpr std::uint64_t load = 0x52c002801612;
  constexpr std::uint64_t lw_bit = 1ULL << 30;
  constexpr std::uint64_t store_bit = 1ULL << 31;
  constexpr std::uint64_t low = 0x4433221100;
  constexpr std::uint64_t high = 0x8877665500;
  const std::array words{load | (force ? lw_bit : 0) | (write ? store_bit : 0)};
  Program program(words);
  auto &layout = program.code.code.variants[0].layout.regions.back();
  if (!force) {
    layout.view = sharc::MemoryView::long_word;
    layout.count = 1;
    layout.byte_stride = initial_ram.size();
  }
  layout.readable = write;
  const auto native = fixture::compile(program.code.code, mode);
  sharc::Core core(program.memory(), mode);
  auto expected = initial();
  expected.mode1 = simd_bit;
  expected.pe[1].astat = 1;
  expected.pe[1].data[0][1] = 3U << word_shift;
  expected.pe[1].data[0][2] = 4U << word_shift;
  expected.pe[0].data[0][5] = high;
  expected.pe[0].data[0][4] = low;
  expected.dag[0][1].index = ram_address;
  expected.dag[0][3].modifier = 2;
  fixture::install(core, native, expected);
  expected.pe[1].data[0][6] = 7U << word_shift;
  expected.pe[1].astat = 0;
  expected.dag[0][1].index += 2;
  fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
  auto expected_ram = initial_ram;
  if (write) { std::ranges::rotate(expected_ram, expected_ram.begin() + 4); }
  check(fixture::completed(core.run(1), 1, 1) && core.registers() == expected &&
            program.ram == expected_ram,
        "PEy-only long-word packet lost its explicit store or changed a masked load");
}

enum class ForcedLoadDestination : std::uint8_t { dag, loop_preload, sticky };

void forced_register_load_refusal(sharc::ExecutionMode mode, ForcedLoadDestination destination) {
  // IF EQ R6=R1+R2, I13, LCNTR or STKYx = DM(I1,M3)(LW).
  constexpr std::uint64_t load_i13 = 0x52c04e801612;
  constexpr std::uint64_t load_lcntr = 0x52c074001612;
  constexpr std::uint64_t load_stky = 0x52c07c001612;
  const std::array loads{load_i13, load_lcntr, load_stky};
  const auto load = loads[static_cast<std::size_t>(destination)];
  constexpr std::array<std::uint64_t, 2> payloads{0x13579bdf, 0x2468ace0};
  const std::array words{load};
  Program program(words);
  program.code.code.variants.front().layout.regions.back().initialized = false;
  const auto native = fixture::compile(program.code.code, mode);
  Peripheral device{.words = payloads, .fault_on = 2};
  auto memory = program.code.memory();
  memory.io = device.binding();
  sharc::Core core(memory, mode);
  device.core = &core;
  auto before = initial();
  before.mode1 = simd_bit;
  before.lcntr = 2;
  before.pe[0].astat = unsigned{destination != ForcedLoadDestination::dag};
  before.pe[1].astat = 1;
  before.pe[1].data[0][1] = 4U << word_shift;
  before.pe[1].data[0][2] = 8U << word_shift;
  before.dag[0][1].index = ram_address;
  before.dag[0][3].modifier = 2;
  before.dag[0][12].index = ram_address + 7;
  before.dag[0][13].index = ram_address + 8;
  fixture::install(core, native, before);
  const auto result = core.run(1);
  check(result.has_fault && result.fault.reason == sharc::FaultReason::access_fault &&
            result.fault.instruction == load && result.progress == sharc::Progress{} &&
            result.fault.detail.contains(std::to_string(ram_address + 1)) && device.calls == 2 &&
            device.trace[0].address == ram_address && device.trace[1].address == ram_address + 1 &&
            core.registers() == before,
        "forced UREG load changed state or lost the ordered callback fault");

  if (destination == ForcedLoadDestination::loop_preload) {
    sharc::Core masked(memory, mode);
    device.core = &masked;
    device.calls = 0;
    before.pe[0].astat = 0;
    fixture::install(masked, native, before);
    auto expected = before;
    expected.pe[1].data[0][6] = 12U << word_shift;
    expected.pe[1].astat = 0;
    expected.dag[0][1].index += 2;
    fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
    check(fixture::completed(masked.run(1), 1, 1) && device.calls == 0 &&
              masked.registers() == expected,
          "PEy-only LCNTR load accessed memory or suppressed the shared DAG update");
  }
}

void refused_combined_px(sharc::ExecutionMode mode, bool force) {
  constexpr std::uint64_t load = 0x106b00000000 | ram_address; // PX = DM(address).
  const std::array words{load | (force ? forced_long : 0)};
  Program program(words);
  program.code.code.variants.front().layout.regions.back().initialized = false;
  const auto native = fixture::compile(program.code.code, mode);
  constexpr std::array<std::uint64_t, 2> payload{0x943a8021, 0xae135fd7};
  Peripheral device{.words = payload, .fault_on = 2};
  auto memory = program.code.memory();
  memory.io = device.binding();
  sharc::Core core(memory, mode);
  device.core = &core;
  auto before = initial();
  constexpr std::uint64_t px_seed = 0xe765dd80e3f0aa14;
  before.px = px_seed;
  fixture::install(core, native, before);
  const auto result = core.run(1);
  const auto reason =
      force ? sharc::FaultReason::access_fault : sharc::FaultReason::unsupported_feature;
  check(result.has_fault && result.fault.reason == reason && result.fault.instruction == words[0] &&
            result.progress == sharc::Progress{} && core.registers() == before &&
            device.calls == (force ? 2U : 0U) &&
            (force || result.fault.detail.contains("combined PX requires")),
        "unsupported width or second callback changed combined PX prematurely");
}

struct PxShortIo {
  std::array<std::uint64_t, 3> cells{0x65018dbb, 0x728eac24, 0x03bb3636};
  unsigned calls{};

  bool access(sharc::MemorySpace space,
              sharc::MemoryView view,
              std::uint32_t address,
              std::uint64_t &word,
              bool write) noexcept {
    const auto cell = calls++;
    if (space != sharc::MemorySpace::data || view != sharc::MemoryView::short_word ||
        address != ram_address + cell || cell >= cells.size() - 1) {
      return false;
    }
    if (write) {
      cells[cell] = word;
    } else {
      word = cells[cell];
    }
    return true;
  }
};

void short_px_third_callback_refusal(sharc::ExecutionMode mode, bool write) {
  constexpr std::uint64_t load = 0x52c035801612; // IF EQ R6=R1+R2, PX=DM(I1,M3).
  constexpr std::uint64_t write_bit = 1ULL << 31;
  const std::array words{load | (write ? write_bit : 0)};
  Program program(words);
  auto &region = program.code.code.variants.front().layout.regions.back();
  region.view = sharc::MemoryView::short_word;
  region.count = 3;
  region.initialized = false;
  const auto native = fixture::compile(program.code.code, mode);
  PxShortIo io;
  auto memory = program.code.memory();
  memory.io = {
      .owner = &io,
      .read =
          [](void *owner,
             sharc::MemorySpace space,
             sharc::MemoryView view,
             std::uint32_t address,
             std::uint64_t &word) noexcept {
            return static_cast<PxShortIo *>(owner)->access(space, view, address, word, false);
          },
      .write =
          [](void *owner,
             sharc::MemorySpace space,
             sharc::MemoryView view,
             std::uint32_t address,
             const std::uint64_t value) noexcept {
            auto word = value;
            return static_cast<PxShortIo *>(owner)->access(space, view, address, word, true);
          }};
  sharc::Core core(memory, mode);
  auto before = initial();
  before.mode1 = simd_bit;
  before.pe[write ? 1U : 0U].astat = 1;
  before.dag[0][1].index = ram_address;
  before.dag[0][3].modifier = 4;
  constexpr std::uint64_t px_seed = 0xe765dd80e3f0aa14;
  before.px = px_seed;
  fixture::install(core, native, before);
  const auto old_cells = io.cells;
  const auto result = core.run(1);
  constexpr std::array<std::uint64_t, 3> stored{0xe3f0, 0xdd80, 0x03bb3636};
  check(result.has_fault && result.fault.reason == sharc::FaultReason::access_fault &&
            result.fault.instruction == words[0] && result.progress == sharc::Progress{} &&
            result.fault.detail.contains(std::to_string(ram_address + 2)) &&
            io.calls == io.cells.size() && io.cells == (write ? stored : old_cells) &&
            core.registers() == before,
        "third PX short-word callback fault lost prior stores or changed processor state");
}

constexpr std::uint64_t fixed_parallel_add = 0x34c89a001401;
constexpr std::uint64_t floating_parallel_add = 0x34c89a081401;

void parallel_owner_boundary(sharc::ExecutionMode mode) {
  constexpr std::array words{fixed_parallel_add, fixture::immediate(1, 9)};
  ParallelProgram program(words, ram_address, 2);
  program.code.code.variants[0].layout.regions.back().initialized = false;
  const auto native = sharc::Core::compile(
      program.code.code, {.mode = mode, .callbacks = {}, .owner_io_boundaries = true});
  std::array<std::byte, 2 * word_bytes> backing{};
  const auto initial_backing = backing;
  Peripheral peripheral{.words = {13, 14}};
  auto memory = program.code.memory(ram_id, backing);
  memory.io = peripheral.binding();
  sharc::Core core(memory, mode);
  peripheral.core = &core;
  auto before = initial();
  before.mode1 = simd_bit;
  before.dag[0][2].index = ram_address;
  before.dag[0][10].index = ram_address;
  before.dag[0][3].modifier = 2;
  before.dag[0][11].modifier = 2;
  before.pe[0].data[0][4] = std::uint64_t{11} << word_shift;
  before.pe[1].data[0][4] = std::uint64_t{12} << word_shift;
  fixture::install(core, native, before);
  const auto cut = core.run_until_before_io(2);
  check(cut.before_owner_io && !cut.has_fault && cut.progress == sharc::Progress{} &&
            peripheral.calls == 0 && backing == initial_backing && core.registers() == before,
        "An owner PM read let a parallel native DM store run ahead of its instruction");
  const auto result = core.run(1);
  check(fixture::completed(result, 1, 1) && !result.before_owner_io && peripheral.calls == 2 &&
            backing[0] == std::byte{11} && backing[word_bytes] == std::byte{12},
        "An admitted parallel packet lost its ordered native stores or owner reads");
}

void mixed_packet_journal(sharc::ExecutionMode mode) {
  constexpr std::array words{fixed_parallel_add, fixture::immediate(1, 9)};
  ParallelProgram program(words, ram_address, 2);
  auto &code = program.code.code;
  auto &layout = code.variants.front().layout;
  layout.journal_mixed_stores = true;
  fixture::throws<sharc::PreparationError>([&] { static_cast<void>(fixture::compile(code, mode)); },
                                           "Mixed store journals require ordinary regions");
  layout.ordinary_regions = true;
  auto alias = layout.regions.back();
  alias.first += 2;
  layout.regions.back().initialized = false;
  layout.regions.push_back(alias);
  const sharc::CompileOptions options{.mode = mode, .callbacks = {}, .owner_io_boundaries = true};
  const auto native = sharc::Core::compile(code, options);
  layout.journal_mixed_stores = false;
  check(sharc::Core::lower(code, options).identity() != native.report().identity,
        "Packet journal selection must participate in the prepared identity");
  auto before = initial();
  before.mode1 = simd_bit;
  before.dag[0][2].index = ram_address;
  before.dag[0][10].index = ram_address;
  before.dag[0][3].modifier = 2;
  before.dag[0][11].modifier = 2;
  before.pe[0].data[0][4] = std::uint64_t{11} << word_shift;
  before.pe[1].data[0][4] = std::uint64_t{12} << word_shift;
  for (const bool writer : {false, true}) {
    std::array<std::byte, 2 * word_bytes> backing{};
    const auto empty = backing;
    Peripheral peripheral{.fault_on = 4};
    auto memory = program.code.memory(ram_id, backing);
    memory.io = peripheral.binding();
    if (!writer) { memory.io.write = nullptr; }
    sharc::Core core(memory, mode);
    peripheral.core = &core;
    auto direct = before;
    direct.dag[0][10].index = alias.first;
    fixture::install(core, native, direct);
    const auto pure = core.run_until_before_io(1);
    check(!pure.has_fault && !pure.before_owner_io && pure.progress.instructions == 1 &&
              peripheral.calls == 0 && backing[0] == std::byte{11} &&
              backing[word_bytes] == std::byte{12} &&
              core.registers().pe[0].data[0][4] == direct.pe[0].data[0][4] &&
              core.registers().pe[1].data[0][4] == direct.pe[1].data[0][4],
          "Pure RAM did not publish direct SIMD stores to the PM alias");
    backing = empty;
    const auto deadline = core.state().progress.base_cycles + 1;
    fixture::install(core, native, before);
    const auto cut = core.run_until_before_io(deadline);
    check(cut.before_owner_io && !cut.has_fault && cut.progress == sharc::Progress{} &&
              peripheral.calls == 0 && backing == empty,
          "Mixed packet crossed its owner fence");
    const auto fault = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
    check(fault.has_fault && fault.progress == sharc::Progress{} && backing == empty &&
              core.registers() == before && fault.fault.address == fixture::code_address,
          "Mixed packet fault committed architectural state or a direct store");
    if (!writer) {
      check(peripheral.calls == 0, "Missing journal callback allowed a PM access");
      continue;
    }
    constexpr auto dm = sharc::MemorySpace::data;
    constexpr auto pm = sharc::MemorySpace::program;
    constexpr std::array<Peripheral::Access, 4> expected{{
        {.space = dm, .address = ram_address, .word = 11, .writing = true},
        {.space = dm, .address = ram_address + 1, .word = 12, .writing = true},
        {.space = pm, .address = ram_address, .word = 11},
        {.space = pm, .address = ram_address + 1, .word = 12},
    }};
    check(peripheral.trace == expected && fault.fault.reason == sharc::FaultReason::access_fault,
          "The journal lost SIMD ordering or the final PM rejection");
  }
}

void parallel_io(sharc::ExecutionMode mode, std::uint64_t packet) {
  // DM stores R4, PM loads R4, and the ALU also writes R4.
  const std::array words{packet, fixture::immediate(1, 9)};
  ParallelProgram program(words, ram_address, 2);
  auto &regions = program.code.code.variants[0].layout.regions;
  for (auto &region : std::span(regions).subspan(1)) { region.initialized = false; }
  const auto native = fixture::compile(program.code.code, mode);
  const bool floating = packet == floating_parallel_add;
  for (const bool reject : {false, true}) {
    Peripheral peripheral{.yield_on = reject ? 0U : 1U, .fault_on = reject ? 4U : 0U};
    auto memory = program.code.memory();
    memory.io = peripheral.binding();
    sharc::Core core(memory, mode);
    peripheral.core = &core;
    auto expected = initial();
    expected.mode1 = simd_bit;
    expected.dag[0][2].index = ram_address;
    expected.dag[0][10].index = ram_address;
    expected.dag[0][3].modifier = 2;
    expected.dag[0][11].modifier = 2;
    constexpr std::array<std::uint64_t, 2> stored{11, 12};
    constexpr std::array<std::uint64_t, 2> operands{0x3f80000000, 0xbf80000000};
    constexpr std::array<std::uint32_t, 2> floating_flags{0x400, 0x404};
    constexpr std::uint32_t fixed_zero = 1;
    constexpr unsigned extension_byte = 0xff;
    for (unsigned lane = 0; lane < stored.size(); ++lane) {
      expected.pe[lane].data[0][4] = (stored[lane] << word_shift) | extension_byte;
      if (floating) { expected.pe[lane].data[0][0] = operands[lane]; }
    }
    fixture::install(core, native, expected);
    const auto result = core.run(2);
    constexpr auto dm = sharc::MemorySpace::data;
    constexpr auto pm = sharc::MemorySpace::program;
    constexpr std::array<Peripheral::Access, 4> trace{{
        {.space = dm, .address = ram_address, .word = stored[0], .writing = true},
        {.space = dm, .address = ram_address + 1, .word = stored[1], .writing = true},
        {.space = pm, .address = ram_address, .word = stored[0]},
        {.space = pm, .address = ram_address + 1, .word = stored[1]},
    }};
    constexpr sharc::IoInstruction issue{
        .base_cycle = 0, .pc = fixture::code_address, .variant = fixture::Program::variant_id};
    check(std::ranges::all_of(peripheral.instructions,
                              [&](const auto &context) { return context == issue; }) &&
              !core.current_io_instruction(),
          "The four bus lanes disagreed on their instruction issue position");
    check(peripheral.trace == trace && peripheral.calls == trace.size() &&
              peripheral.words == stored,
          "parallel callbacks lost DM-before-PM or explicit-before-implicit ordering");
    if (reject) {
      check(result.has_fault && result.fault.reason == sharc::FaultReason::access_fault &&
                result.fault.detail.contains(std::to_string(ram_address + 1)) &&
                result.progress == sharc::Progress{} && core.registers() == expected,
            "late callback rejection committed register or DAG effects");
    } else {
      for (unsigned lane = 0; lane < stored.size(); ++lane) {
        expected.pe[lane].data[0][4] = stored[lane] << word_shift;
        expected.pe[lane].astat = floating ? floating_flags[lane] : fixed_zero;
      }
      expected.dag[0][2].index += 2;
      expected.dag[0][10].index += 2;
      fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
      check(result.execution == sharc::ExecutionState::yielded &&
                result.progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
                core.registers() == expected,
            "yield in the first lane interrupted the memory packet");
    }
  }
}

void parallel_writeback() {
  // Both spaces alias. The load/load packet computes R6 = R4 + R1.
  constexpr std::array<std::uint64_t, 4> words{
      0x34c89a001401, 0x24c89a001641, 0x24e89a001401, 0x34e89a801401};
  constexpr std::array<unsigned, 2> old_r4{11, 12};
  constexpr std::array<unsigned, 2> old_r5{21, 22};
  constexpr unsigned extension_byte = 0xff;
  constexpr std::array<std::uint32_t, 4> initial_words{31, 32, 41, 42};
  constexpr std::array<std::array<std::uint32_t, 4>, words.size()> stored{
      {{11, 12, 41, 42}, {31, 32, 41, 42}, {31, 32, 11, 12}, {21, 22, 41, 42}}};
  constexpr std::array<std::array<unsigned, 2>, words.size()> r4{
      {{11, 12}, {31, 32}, {31, 32}, {5, 5}}};
  ParallelProgram program(words, ram_address, initial_words.size());
  auto &variant = program.code.code.variants[0];
  for (unsigned i = 1; i < words.size(); ++i) {
    variant.entries.push_back(fixture::code_address + i);
  }
  for (const auto mode : fixture::numeric_modes) {
    variant.layout.ordinary_regions = mode == sharc::ExecutionMode::fast_fp32;
    const auto native = fixture::compile(program.code.code, mode);
    for (unsigned i = 0; i < words.size(); ++i) {
      std::array<std::byte, word_bytes * initial_words.size()> ram{};
      for (std::size_t j = 0; j < initial_words.size(); ++j) {
        fixture::put_word(ram.data() + (word_bytes * j), initial_words[j]);
      }
      sharc::Core core(program.code.memory(ram_id, ram), mode);
      auto expected = initial();
      expected.pc += i;
      expected.mode1 = simd_bit;
      expected.dag[0][2].index = ram_address;
      expected.dag[0][10].index = ram_address + (i == 1 || i == 2 ? 2U : 0U);
      expected.dag[0][3].modifier = 2;
      expected.dag[0][11].modifier = 2;
      for (unsigned lane = 0; lane < 2; ++lane) {
        auto &regs = expected.pe[lane].data[0];
        regs[0] = 2U << word_shift;
        regs[1] = 3U << word_shift;
        regs[4] = (std::uint64_t{old_r4[lane]} << word_shift) | extension_byte;
        regs[5] = (std::uint64_t{old_r5[lane]} << word_shift) | extension_byte;
      }
      fixture::install(core, native, expected);
      const auto result = core.run_until(1);
      for (unsigned lane = 0; lane < 2; ++lane) {
        expected.pe[lane].data[0][4] = std::uint64_t{r4[i][lane]} << word_shift;
        if (i == 1) {
          expected.pe[lane].data[0][6] = (std::uint64_t{old_r4[lane]} + 3) << word_shift;
        }
      }
      expected.dag[0][2].index += 2;
      expected.dag[0][10].index += 2;
      fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
      check(fixture::completed(result, 1, 1) && core.registers() == expected,
            "parallel packet lost old operands, DAG progress or register priority");
      for (std::size_t j = 0; j < initial_words.size(); ++j) {
        check(fixture::get_word(ram.data() + (word_bytes * j)) == stored[i][j],
              "parallel packet reordered contended PM/DM accesses or stored a new operand");
      }
    }
  }
}

void floating_parallel_writeback() {
  // F6 = F4 + F1, with DM and PM both loading F4.
  constexpr std::array words{std::uint64_t{0x24c89a081641}};
  constexpr std::array<std::uint32_t, 4> loaded{31, 32, 41, 42};
  constexpr std::array<std::uint64_t, 2> left{0x3f80000080, 0xbf80000080};
  constexpr std::array<std::uint64_t, 2> right{0x3380000000, 0xb380000000};
  constexpr std::array<std::uint64_t, 2> extended{0x3f80000100, 0xbf80000100};
  constexpr std::array<std::uint64_t, 2> single{0x3f80000000, 0xbf80000000};
  constexpr std::array<std::uint32_t, 2> flags{0xa5000400, 0xa5000404};
  constexpr std::uint32_t history = 0xa5000000;
  ParallelProgram program(words, ram_address, loaded.size());
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code.code, mode);
    std::array<std::byte, word_bytes * loaded.size()> ram{};
    for (std::size_t index = 0; index < loaded.size(); ++index) {
      fixture::put_word(ram.data() + (word_bytes * index), loaded[index]);
    }
    const auto untouched = ram;
    sharc::Core core(program.code.memory(ram_id, ram), mode);
    auto expected = initial();
    expected.mode1 = simd_bit;
    expected.dag[0][2].index = ram_address;
    expected.dag[0][10].index = ram_address + 2;
    expected.dag[0][3].modifier = 2;
    expected.dag[0][11].modifier = 2;
    for (std::size_t lane = 0; lane < expected.pe.size(); ++lane) {
      auto &pe = expected.pe[lane];
      pe.data[0][1] = right[lane];
      pe.data[0][4] = left[lane];
      pe.astat = history;
    }
    fixture::install(core, native, expected);
    const auto result = core.run_until(1);
    const auto &rounded = mode == sharc::ExecutionMode::strict ? extended : single;
    for (std::size_t lane = 0; lane < expected.pe.size(); ++lane) {
      auto &pe = expected.pe[lane];
      pe.data[0][4] = std::uint64_t{loaded[lane]} << word_shift;
      pe.data[0][6] = rounded[lane];
      pe.astat = flags[lane];
    }
    expected.dag[0][2].index += 2;
    expected.dag[0][10].index += 2;
    fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
    check(fixture::completed(result, 1, 1) && core.registers() == expected && ram == untouched,
          "floating packet lost old operands, rounding, bus priority or DAG updates");
  }
}

void parallel_refusal(sharc::ExecutionMode mode, std::uint64_t packet) {
  const std::array words{fixture::immediate(2, 5), packet};
  ParallelProgram program(words, ram_address, 2);
  program.code.code.variants[0].layout.regions.back().count = 1;
  auto ram = initial_ram;
  const auto native = fixture::compile(program.code.code, mode);
  sharc::Core core(program.code.memory(ram_id, ram), mode);
  auto expected = initial();
  expected.mode1 = simd_bit;
  expected.dag[0][2].index = ram_address;
  expected.dag[0][10].index = ram_address;
  expected.dag[0][3].modifier = 2;
  expected.dag[0][11].modifier = 2;
  fixture::install(core, native, expected);
  const auto result = core.run(2);
  for (auto &pe : expected.pe) { pe.data[0][2] = 5U << word_shift; }
  fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
  check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
            result.fault.address == expected.pc && result.fault.instruction == packet &&
            result.fault.detail.contains(std::to_string(ram_address + 1)) &&
            result.fault.detail.contains("space 0") &&
            result.progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
            core.registers() == expected && ram == initial_ram,
        "refused PM lane changed a parallel DM store, compute or DAG update");
}

void parallel_fifo_refusal(sharc::ExecutionMode mode) {
  // BITDEP R3 BY R9 with a DM store and PM load of R4.
  constexpr std::uint64_t packet = 0x34c89a274039;
  constexpr unsigned prefix_data = 5;
  constexpr unsigned length = 32;
  constexpr unsigned nearly_full = 63;
  constexpr std::uint64_t stored = 0x1234567800;
  const std::array words{fixture::immediate(2, prefix_data), packet};
  ParallelProgram program(words, ram_address, 2);
  auto ram = initial_ram;
  const auto native = fixture::compile(program.code.code, mode);
  sharc::Core core(program.code.memory(ram_id, ram), mode);
  auto expected = initial();
  expected.mode1 = simd_bit;
  expected.dag[0][2].index = ram_address;
  expected.dag[0][10].index = ram_address;
  expected.pe[0].data[0][4] = stored;
  expected.pe[1].data[0][4] = stored;
  expected.pe[1].data[0][9] = length << word_shift;
  expected.pe[1].bit_fifo_write_pointer = nearly_full;
  fixture::install(core, native, expected);
  const auto result = core.run(words.size());
  for (auto &pe : expected.pe) { pe.data[0][2] = prefix_data << word_shift; }
  fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
  check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
            result.fault.instruction == packet && result.fault.detail.contains("bit FIFO") &&
            result.progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
            core.registers() == expected && ram == initial_ram,
        "FIFO refusal in PEy committed an earlier effect of the parallel packet");
}

void parallel_circular(std::uint32_t dm_base, std::uint32_t pm_base) {
  // R0 = DM(I7,M6), R1 = PM(I15,M14).
  constexpr std::array<std::uint64_t, 1> words{0x2f81f0800000};
  constexpr unsigned length = 4;
  constexpr std::uint32_t high_dag_banks = (1U << 3) | (1U << 5);
  constexpr std::uint32_t circular_sticky = (1U << 17) | (1U << 18);
  constexpr std::uint32_t circular_interrupts = (1U << 20) | (1U << 21);
  constexpr std::uint32_t first_word = 71;
  constexpr std::uint32_t last_word = 91;
  ParallelProgram program(words, dm_base, length);
  program.code.code.variants[0].layout.regions.back().first = pm_base;
  std::array<std::byte, word_bytes * length> ram{};
  fixture::put_word(ram.data(), first_word);
  fixture::put_word(ram.data() + (word_bytes * (length - 1)), last_word);
  const auto native = sharc::Core::compile(program.code.code);
  for (const bool enabled : {false, true}) {
    sharc::Core core(program.code.memory(ram_id, ram));
    auto expected = initial();
    expected.mode1 = high_dag_banks | (enabled ? cbufen : 0);
    expected.dag[1][7] = {.index = dm_base + length - 1, .length = length, .base = dm_base};
    expected.dag[1][15] = {.index = pm_base, .length = length, .base = pm_base};
    expected.dag[1][6].modifier = 2;
    expected.dag[1][14].modifier = static_cast<std::uint32_t>(-1);
    fixture::install(core, native, expected);
    const auto saved = core.save();
    expected.pe[0].data[0][0] = last_word << word_shift;
    expected.pe[0].data[0][1] = first_word << word_shift;
    expected.dag[1][7].index = dm_base + (enabled ? 1U : length + 1);
    expected.dag[1][15].index = enabled ? pm_base + length - 1 : pm_base - 1;
    if (enabled) {
      expected.pe[0].stky = circular_sticky;
      expected.irptl = circular_interrupts;
    }
    fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
    check(fixture::completed(core.run(1), 1, 1) && core.registers() == expected,
          "parallel circular packet lost old addresses, wraps, banks or overflow state");
    core.restore(saved);
    check(fixture::completed(core.run_until(1), 1, 1) && core.registers() == expected,
          "snapshot replay changed parallel circular post-modification");
  }
}

void parallel_reverse() {
  // R0 = DM(I0,M0), R1 = PM(I8,M8). Reversal changes the address bus only.
  constexpr std::uint64_t packet = 0x200000800000;
  constexpr std::array words{packet, packet};
  constexpr std::uint32_t first = 0xc1000;
  constexpr std::uint32_t reversed_first = 0x83000;
  constexpr unsigned dm_step = 32;
  constexpr unsigned pm_step = 16;
  constexpr unsigned dm_step_reversed = 0x04000000;
  constexpr unsigned pm_step_reversed = 0x08000000;
  constexpr std::uint32_t reverse_both = 3;
  ParallelProgram program(words, first, dm_step + 2);
  std::array<std::byte, word_bytes *(dm_step + 2)> ram{};
  for (const auto offset : {0U, 1U, pm_step, pm_step + 1, dm_step, dm_step + 1}) {
    fixture::put_word(ram.data() + (offset * word_bytes), offset + 1);
  }
  const auto lowered = sharc::Core::lower(program.code.code);
  const auto cached = sharc::Core::load(program.code.code, {}, lowered.artifact());
  check(cached.identity() == lowered.identity() && !cached.bitcode().empty(),
        "cached semantic image lost the BR0/BR8 contexts");
  const auto native = sharc::Core::compile(program.code.code);
  sharc::Core core(program.code.memory(ram_id, ram));
  auto expected = initial();
  expected.mode1 = simd_bit | reverse_both;
  expected.dag[0][0] = {.index = reversed_first, .modifier = dm_step_reversed};
  expected.dag[0][8] = {.index = reversed_first, .modifier = pm_step_reversed};
  fixture::install(core, native, expected);
  for (const auto step : {0U, 1U}) {
    for (unsigned lane = 0; lane < 2; ++lane) {
      expected.pe[lane].data[0][0] = (dm_step * step + lane + 1) << word_shift;
      expected.pe[lane].data[0][1] = (pm_step * step + lane + 1) << word_shift;
    }
    expected.dag[0][0].index += dm_step_reversed;
    expected.dag[0][8].index += pm_step_reversed;
    fixture::boundary(expected, {.pc = expected.pc + 1, .clock = step + 1});
    check(fixture::completed(core.run(1), 1, 1) && core.registers() == expected,
          "bit-reversed PM/DM address or paired lane offset changed the raw index update");
  }
}

void parallel_broadcast() {
  // R4 = DM(I1,M1), R4 = PM(I9,M9).
  constexpr std::array<std::uint64_t, 1> words{0x22484a000000};
  constexpr std::uint32_t dm_broadcast = 1U << 23;
  constexpr std::uint32_t pm_broadcast = 1U << 22;
  constexpr std::uint64_t first_raw = 0x4433221100;
  constexpr std::uint64_t second_raw = 0x8877665500;
  ParallelProgram program(words, ram_address, 2);
  auto ram = initial_ram;
  const auto native = sharc::Core::compile(program.code.code);
  for (const bool broadcast_dm : {false, true}) {
    sharc::Core core(program.code.memory(ram_id, ram));
    auto expected = initial();
    expected.mode1 = pm_broadcast | (broadcast_dm ? dm_broadcast : 0);
    expected.dag[0][1].index = ram_address;
    expected.dag[0][9].index = ram_address + 1;
    fixture::install(core, native, expected);
    expected.pe[0].data[0][4] = first_raw;
    expected.pe[1].data[0][4] = broadcast_dm ? first_raw : second_raw;
    fixture::boundary(expected, {.pc = expected.pc + 1, .clock = 1});
    check(fixture::completed(core.run(1), 1, 1) && core.registers() == expected,
          "SISD broadcast lost the complementary register or per-lane DM priority");
  }
}

void parallel_interlock() {
  // R0 = DM(I2,M4), R1 = PM(I10,M10) immediately after writing the alternate M4.
  constexpr unsigned m4_ureg = 0x24;
  constexpr std::uint64_t packet = 0x250090800000;
  constexpr std::array words{fixture::immediate(m4_ureg, 2), packet};
  constexpr unsigned alternate_dag1_high = 1U << 3;
  constexpr std::uint64_t first_raw = 0x4433221100;
  constexpr std::uint64_t second_raw = 0x8877665500;
  ParallelProgram program(words, ram_address, 2);
  auto ram = initial_ram;
  const auto native = sharc::Core::compile(program.code.code);
  sharc::Core core(program.code.memory(ram_id, ram));
  auto expected = initial();
  expected.mode1 = alternate_dag1_high;
  expected.dag[0][2].index = ram_address;
  expected.dag[0][10].index = ram_address + 1;
  fixture::install(core, native, expected);
  check(fixture::completed(core.run(1), 1, 1), "modifier load did not retire");
  const auto saved = core.save();
  expected.dag[1][4].modifier = 2;
  expected.dag[0][2].index += 2;
  expected.pe[0].data[0][0] = first_raw;
  expected.pe[0].data[0][1] = second_raw;
  fixture::boundary(expected, {.pc = expected.pc + 2, .clock = 4});
  check(fixture::completed(core.run_until(2), 1, 3) && core.registers() == expected,
        "parallel packet lost cross-bank M4 interlock or crossed an incomplete bound");
  core.restore(saved);
  check(fixture::completed(core.run(1), 1, 3) && core.registers() == expected,
        "snapshot lost the modifier interlock before a parallel DAG packet");
}

void hidden_storage_alias() {
  const std::array words{store_r0};
  Program program(words);
  program.code.code.variants[0].layout.regions.back().count = 1;
  const auto native = sharc::Core::compile(program.code.code);
  for (unsigned alias = 0; alias < 3; ++alias) {
    auto memory = program.memory();
    memory.regions.back().bytes = program.code.bytes;
    if (alias != 0) { memory.regions.back().bytes = memory.regions.back().bytes.subspan(2); }
    if (alias == 2) { std::ranges::reverse(memory.regions); }
    sharc::Core core(memory);
    core.set_registers(initial());
    try {
      (void)core.install(native, fixture::Program::variant_id);
      check(false, "overlapping host storage with distinct ids was installed");
    } catch (const sharc::PreparationError &error) {
      check(error.fault().reason == sharc::FaultReason::invalid_image &&
                error.fault().detail.contains("canonical storage id") &&
                core.registers() == initial() && core.state().progress == sharc::Progress{},
            "ambiguous physical storage did not fail before changing guest state");
    }
  }
}

bool read_store(void * /*owner*/,
                sharc::MemorySpace space,
                sharc::MemoryView view,
                std::uint32_t address,
                std::uint64_t &value) noexcept {
  if (space != sharc::MemorySpace::program || view != sharc::MemoryView::instruction ||
      address != fixture::code_address) {
    return false;
  }
  value = store_r0;
  return true;
}

enum class CodeStorage : std::uint8_t { aliased, callback, undeclared };

struct CodeWriter {
  static constexpr auto next = fixture::code_address + 1;
  static constexpr unsigned replacement_variant = 8;
  static constexpr unsigned before = 7;
  static constexpr unsigned after = 12;
  static constexpr auto offset = fixture::Program::word_bytes;
  fixture::Program program;

  explicit CodeWriter(std::uint64_t store)
      : program(std::array{store, fixture::immediate(1, before), std::uint64_t{0}}) {
    auto alias = fixture::normal_region(ram_address, 1, fixture::Program::storage_id);
    alias.byte_offset = offset;
    program.code.variants.front().layout.regions.push_back(alias);
  }

  void allow(std::uint32_t entry = next) {
    auto target = program.code.variants.front();
    target.id = replacement_variant;
    target.entries = {entry};
    constexpr auto low_parcel_of_second_word = 5;
    target.spans.front().parcels[low_parcel_of_second_word] = after;
    program.code.variants.push_back(target);
    program.code.transitions.push_back({.from_variant = fixture::Program::variant_id,
                                        .address = entry,
                                        .to_variants = {replacement_variant}});
  }
};

void rewrite_and_resume() {
  constexpr std::uint64_t store_pm_r0 = 0xb10000000000;
  for (const bool program_bus : {false, true}) {
    CodeWriter writer(program_bus ? store_pm_r0 : store_r0);
    auto &program = writer.program;
    if (program_bus) {
      auto &alias = program.code.variants.front().layout.regions.back();
      alias.space = sharc::MemorySpace::program;
      alias.view = sharc::MemoryView::short_word;
      alias.byte_stride = 2;
    }
    writer.allow();
    const auto native = sharc::Core::compile(program.code);
    sharc::Core core(program.memory());
    auto start = initial();
    start.dag[0][8].index = ram_address;
    start.pe[0].data[0][0] = CodeWriter::before << word_shift;
    fixture::install(core, native, start);
    const auto original = program.bytes;
    check(fixture::completed(core.run(2), 2, 2) && program.bytes == original &&
              core.registers().pe[0].data[0][1] == (CodeWriter::before << word_shift),
          "unchanged code alias store invalidated the active variant");

    start.pe[0].data[0][0] = CodeWriter::after << word_shift;
    core.set_registers(start);
    const auto before = core.save();
    const auto result = core.run(10);
    check(result.execution == sharc::ExecutionState::code_transfer && !result.has_fault &&
              result.progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
              core.registers().pc == CodeWriter::next && core.registers().pe[0].data[0][1] == 0 &&
              fixture::get_word(program.bytes.data() + CodeWriter::offset) == CodeWriter::after,
          "code-alias write did not stop before the replaced native instruction");
    const auto pending = core.save();
    core.restore(before);
    check(core.run(1).fault.reason == sharc::FaultReason::unprepared,
          "snapshot recovered the obsolete binding after a code change");
    fixture::throws<sharc::PreparationError>(
        [&] { (void)core.install(native, fixture::Program::variant_id); },
        "installation accepted the old opcode after the code change");
    core.restore(pending);
    (void)core.install(native, CodeWriter::replacement_variant);
    check(fixture::completed(core.run(1), 1, 1) &&
              core.registers().pe[0].data[0][1] == (CodeWriter::after << word_shift),
          "code change did not resume from the prepared replacement");
  }
}

void packed_px_code_alias() {
  constexpr std::uint64_t store = 0x116b00000000 | ram_address; // DM(address)=PX.
  constexpr std::uint64_t px_padding = 0xabcd;
  constexpr unsigned px_shift = 16;
  CodeWriter writer(store);
  auto &program = writer.program;
  auto &ordinary = program.code.variants.front().layout.regions.back();
  ordinary.byte_offset = 0;
  auto packed = ordinary;
  packed.view = sharc::MemoryView::packed_48;
  packed.byte_offset = CodeWriter::offset;
  packed.byte_stride = fixture::Program::word_bytes;
  program.code.variants.front().layout.regions.push_back(packed);
  writer.allow();
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  auto before = initial();
  before.px = (fixture::immediate(1, CodeWriter::before) << px_shift) | px_padding;
  fixture::install(core, native, before);
  const auto original = program.bytes;
  check(fixture::completed(core.run(2), 2, 2) && program.bytes == original,
        "unchanged packed PX store used the ordinary alias for code admission");

  before.px = (fixture::immediate(1, CodeWriter::after) << px_shift) | px_padding;
  core.set_registers(before);
  const auto result = core.run(2);
  check(result.execution == sharc::ExecutionState::code_transfer && !result.has_fault &&
            result.progress.instructions == 1 && core.registers().pc == CodeWriter::next &&
            fixture::get_word(program.bytes.data()) == static_cast<std::uint32_t>(store) &&
            fixture::get_word(program.bytes.data() + CodeWriter::offset) == CodeWriter::after,
        "packed PX store executed the old successor or wrote through the ordinary alias");
  (void)core.install(native, CodeWriter::replacement_variant);
  check(fixture::completed(core.run(1), 1, 1) &&
            core.registers().pe[0].data[0][1] == (CodeWriter::after << word_shift),
        "packed PX store could not resume the declared replacement image");
}

void rewrite_without_target() {
  CodeWriter writer(store_r0);
  writer.allow(CodeWriter::next + 1);
  auto &program = writer.program;
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  auto start = initial();
  start.pe[0].data[0][0] = CodeWriter::after << word_shift;
  fixture::install(core, native, start);
  const auto saved = core.save();
  const auto result = core.run(10);
  check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
            result.fault.address == CodeWriter::next &&
            result.fault.identity == native.report().identity &&
            result.progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
            fixture::get_word(program.bytes.data() + CodeWriter::offset) == CodeWriter::after,
        "code write accepted a transition for the wrong continuation");
  core.restore(saved);
  check(core.run(1).fault.reason == sharc::FaultReason::unprepared,
        "unsupported code rewrite retained an outdated binding");
}

void code_padding_store() {
  CodeWriter writer(store_r0);
  auto &program = writer.program;
  auto &layouts = program.code.variants.front().layout.regions;
  constexpr std::array padding{std::byte{0}, std::byte{0}};
  layouts.front().byte_stride = CodeWriter::offset + padding.size();
  constexpr auto second_end = std::ptrdiff_t{2} * CodeWriter::offset;
  program.bytes.insert(program.bytes.begin() + second_end, padding.begin(), padding.end());
  program.bytes.insert(program.bytes.begin() + CodeWriter::offset, padding.begin(), padding.end());
  layouts.back().view = sharc::MemoryView::short_word;
  layouts.back().byte_stride = padding.size();
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  auto start = initial();
  constexpr unsigned padding_value = 0x5511;
  constexpr std::array written_padding{std::byte{0x11}, std::byte{0x55}};
  start.pe[0].data[0][0] = padding_value << word_shift;
  fixture::install(core, native, start);
  check(fixture::completed(core.run(2), 2, 2) &&
            std::ranges::equal(std::span(program.bytes).subspan(CodeWriter::offset, padding.size()),
                               written_padding) &&
            core.registers().pe[0].data[0][1] == (CodeWriter::before << word_shift),
        "a store in physical instruction padding was treated as changing code");
}

void rewrite_before_io_fault() {
  constexpr std::uint64_t store_dm_read_pm = 0x34c89a000000;
  CodeWriter writer(store_dm_read_pm);
  writer.allow();
  auto &program = writer.program;
  auto peripheral_alias = fixture::normal_region(ram_address, 1, ram_id);
  peripheral_alias.space = sharc::MemorySpace::program;
  peripheral_alias.initialized = false;
  program.code.variants.front().layout.regions.push_back(peripheral_alias);
  auto memory = program.memory();
  Peripheral peripheral{.fault_on = 1};
  memory.io = peripheral.binding();
  sharc::Core core(memory);
  peripheral.core = &core;
  auto start = initial();
  start.dag[0][2].index = ram_address;
  start.dag[0][10].index = ram_address;
  start.pe[0].data[0][4] = CodeWriter::after << word_shift;
  const auto native = sharc::Core::compile(program.code);
  fixture::install(core, native, start);
  const auto saved = core.save();
  const auto fault = core.run(1);
  check(fault.has_fault && fault.fault.reason == sharc::FaultReason::access_fault &&
            fault.fault.address == start.pc && fault.progress == sharc::Progress{} &&
            core.registers() == start && peripheral.calls == 1 &&
            fixture::get_word(program.bytes.data() + CodeWriter::offset) == CodeWriter::after,
        "late peripheral refusal lost the earlier code store or retired the packet");
  core.restore(saved);
  check(core.run(1).fault.reason == sharc::FaultReason::unprepared,
        "late peripheral refusal retained a modified source binding");
}

void rewrite_inside_delay(bool compatible) {
  constexpr auto slot = fixture::code_address + 2;
  constexpr auto taken = slot + 2;
  constexpr std::uint64_t delayed_jump = 0x063e04000000 | taken;
  constexpr auto slot_offset = 2 * fixture::Program::word_bytes;
  const std::array words{delayed_jump,
                         store_r0,
                         fixture::immediate(1, CodeWriter::before),
                         fixture::immediate(2, 1),
                         fixture::immediate(3, 2)};
  fixture::Program program(words);
  auto alias = fixture::normal_region(ram_address, 1, fixture::Program::storage_id);
  alias.byte_offset = slot_offset;
  program.code.variants.front().layout.regions.push_back(alias);
  auto target = program.code.variants.front();
  target.id = CodeWriter::replacement_variant;
  target.entries = {slot};
  target.spans.front().parcels[8] = CodeWriter::after;
  if (!compatible) { target.spans.front().parcels[2] ^= 1; }
  program.code.variants.push_back(target);
  program.code.transitions.push_back(
      {.from_variant = fixture::Program::variant_id, .address = slot, .to_variants = {target.id}});
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  auto start = initial();
  start.pe[0].data[0][0] = CodeWriter::after << word_shift;
  fixture::install(core, native, start);
  const auto result = core.run(10);
  check(result.progress == sharc::Progress{.instructions = 2, .base_cycles = 2} &&
            core.registers().pc == slot && core.registers().pe[0].data[0][1] == 0 &&
            fixture::get_word(program.bytes.data() + slot_offset) == CodeWriter::after,
        "a code store executed the stale second delay slot");
  if (!compatible) {
    check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
              result.fault.address == slot && result.fault.detail.contains("no compatible delay"),
          "a code store accepted a destination with a different delayed branch origin");
    return;
  }
  check(result.execution == sharc::ExecutionState::code_transfer && !result.has_fault,
        "rewrite did not hand off with a live delayed branch");
  sharc::Core replay(program.memory());
  replay.restore(core.save());
  (void)replay.install(native, target.id);
  const auto second_slot = replay.run(1);
  const auto boundary = replay.registers();
  check(fixture::completed(second_slot, 1, 2) && boundary.pc == taken &&
            boundary.pe[0].data[0][1] == (CodeWriter::after << word_shift) &&
            boundary.pe[0].data[0][2] == 0,
        "the replaced slot lost the latched redirect or its refill cycle");
  check(fixture::completed(replay.run(1), 1, 1) &&
            replay.registers().pe[0].data[0][3] == (2U << word_shift),
        "the replaced slot did not continue in the prepared target code");
}

void refused_code_store(CodeStorage storage) {
  const std::array words{store_r0};
  Program program(words);
  auto &regions = program.code.code.variants[0].layout.regions;
  auto memory = program.memory();
  auto registers = initial();
  if (storage == CodeStorage::aliased) {
    regions.back().storage_id = fixture::Program::storage_id;
    regions.back().count = 1;
    constexpr std::uint64_t raw = 0x12345678ab;
    registers.pe[0].data[0][0] = raw;
  } else {
    if (storage == CodeStorage::callback) {
      regions.front().initialized = false;
    } else {
      regions.erase(regions.begin());
    }
    memory.io.read = read_store;
  }
  const auto original = program.code.bytes;
  const auto native = sharc::Core::compile(program.code.code);
  sharc::Core core(memory);
  fixture::install(core, native, registers);
  const auto result = core.run(1);
  check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
            result.fault.detail.contains("instruction storage") &&
            result.progress == sharc::Progress{} && core.registers() == registers &&
            program.code.bytes == original && program.ram == initial_ram,
        storage == CodeStorage::aliased ? "store through a declared code alias changed state"
                                        : "store ran without proven physical code storage");
}
} // namespace

int main() {
  return fixture::run_test([] {
    fault_prefixes();
    unexecuted_failure();
    changing_sparse_indices();
#if defined(__linux__)
    complete_word_space();
    changing_complete_space();
#endif
    rebound_snapshot();
    refused_code_store(CodeStorage::aliased);
    code_alias_read();
    artifact_layout_validation();
    layout_validation();
    ordinary_region_alias();
    incomplete_simd_store();
    for (const bool force : {false, true}) {
      short_word_alias(force);
      wide_words(force);
    }
    extended_io();
    runtime_io();
    for (const auto mode : fixture::numeric_modes) {
      finite_addressing(mode);
      masked_bank_store(mode);
      checked_prefix(mode);
      paired_masked_run(mode);
      native_reads_with_owner_writes(mode);
      parallel_owner_boundary(mode);
      mixed_packet_journal(mode);
    }
    for (const auto mode : fixture::numeric_modes) { io_after_native_prefix(mode); }
    delayed_io();
    parallel_io(sharc::ExecutionMode::strict, fixed_parallel_add);
    parallel_writeback();
    floating_parallel_writeback();
    parallel_refusal(sharc::ExecutionMode::strict, fixed_parallel_add);
    for (const auto mode : fixture::numeric_modes) {
      immediate_store_io(mode);
      forced_store_io(mode);
      for (unsigned mask = 0; mask < 4; ++mask) { predicated_store_io(mode, mask); }
      predicated_store_io(mode, 0, StorePredicate::flag0);
      predicated_store_io(mode, 3, StorePredicate::flag0);
      predicated_fifo_refusal(mode);
      predicated_modifier_interlock(mode);
      predicated_forced_pair(mode);
      for (const auto destination : {ForcedLoadDestination::dag,
                                     ForcedLoadDestination::loop_preload,
                                     ForcedLoadDestination::sticky}) {
        forced_register_load_refusal(mode, destination);
      }
      for (const bool write : {false, true}) { short_px_third_callback_refusal(mode, write); }
      for (const bool force : {false, true}) {
        refused_combined_px(mode, force);
        for (const bool write : {false, true}) { predicated_wide_implicit(mode, force, write); }
      }
      parallel_io(mode, floating_parallel_add);
      parallel_refusal(mode, floating_parallel_add);
      parallel_fifo_refusal(mode);
    }
    parallel_circular(ram_address, ram_address);
    parallel_circular(std::numeric_limits<std::uint32_t>::max() - 3, 0);
    parallel_reverse();
    parallel_broadcast();
    parallel_interlock();
    hidden_storage_alias();
    rewrite_and_resume();
    rewrite_without_target();
    code_padding_store();
    rewrite_before_io_fault();
    packed_px_code_alias();
    rewrite_inside_delay(true);
    rewrite_inside_delay(false);
    refused_code_store(CodeStorage::callback);
    refused_code_store(CodeStorage::undeclared);
  });
}
