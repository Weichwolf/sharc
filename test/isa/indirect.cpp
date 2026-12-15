// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <cstdint>
#include <limits>
#include <sharc/core.hpp>
#include <span>
#include <string>
#include <vector>

namespace {
using fixture::check;
constexpr auto base = fixture::code_address;
constexpr std::uint32_t address_mask = 0xffffff, call_tag = 1U << 24, stack_empty = 1U << 22;
constexpr std::uint64_t raw_seed = 0x81234567ef;
constexpr unsigned condition_shift = 33, index_shift = 30, modifier_shift = 27, simd_bit = 21;
constexpr unsigned displacement_mask = 63;
constexpr std::uint64_t relative_opcode = 0x090000000000, initial_clock = 123;
constexpr std::uint32_t old_sticky = 0x80000400;
constexpr std::uint32_t index_seed = 0x10203040, modifier_seed = 0x23456789, buffer_base = 0x5555;
constexpr std::uint32_t near_wrap = 0xfffffff0;

std::uint64_t indirect(unsigned index, unsigned modifier, unsigned condition = 31) {
  return 0x080000000000 | (std::uint64_t{condition} << condition_shift) |
         (std::uint64_t{index - 8} << index_shift) |
         (std::uint64_t{modifier - 8} << modifier_shift);
}

std::uint64_t relative(int displacement, unsigned condition = 31) {
  return relative_opcode | (std::uint64_t{condition} << condition_shift) |
         (std::uint64_t{static_cast<unsigned>(displacement) & displacement_mask} << modifier_shift);
}

sharc::Registers initial() {
  sharc::Registers result;
  result.pc = base;
  result.emuclk = initial_clock;
  for (auto &pe : result.pe) {
    for (auto &bank : pe.data) { bank.fill(raw_seed); }
    pe.stky = old_sticky;
    pe.data[0][1] = 3U << 8;
    pe.data[0][2] = 4U << 8;
  }
  return result;
}

struct Boundary {
  std::uint32_t pc;
  unsigned cycles;
};

void advance(sharc::Registers &state, Boundary boundary) {
  const auto [pc, cycles] = boundary;
  state.pc = pc;
  state.faddr = (pc + 4) & address_mask;
  state.daddr = (pc + 2) & address_mask;
  state.emuclk += cycles;
}

struct Selector {
  unsigned row, banks;
};

void verify_selector(sharc::Core &core, Selector selector) {
  const auto [row, banks] = selector;
  constexpr std::uint32_t target = base + 16;
  const auto index = 8 + (row & 7);
  const auto modifier = 8 + ((row + (row < 8 ? 0 : 4)) & 7);
  auto expected = initial();
  expected.pc = base + row;
  expected.mode1 = ((banks & 1) << 6) | (((banks >> 1) & 1) << 5);
  for (unsigned bank = 0; bank < 2; ++bank) {
    for (unsigned i = 0; i < 16; ++i) {
      expected.dag[bank][i] = {.index = index_seed + bank + i,
                               .modifier = modifier_seed + bank + i,
                               .length = 13,
                               .base = buffer_base};
    }
  }
  const auto index_bank = (banks >> (index < 12 ? 0 : 1)) & 1;
  const auto modifier_bank = (banks >> (modifier < 12 ? 0 : 1)) & 1;
  expected.dag[index_bank][index].index = near_wrap;
  expected.dag[modifier_bank][modifier].modifier = target + 16;
  core.set_registers(expected);
  const auto saved = core.save();
  advance(expected, {.pc = target, .cycles = 4});
  for (const bool deadline : {false, true}) {
    core.restore(saved);
    const auto result =
        deadline ? core.run_until(core.state().progress.base_cycles + 1) : core.run(1);
    check(fixture::completed(result, 1, 4) && core.registers() == expected,
          "indirect selector, bank, wrapping, pre-modify or unchanged DAG state differs");
  }
}

void selectors() {
  // Every Ic/Md selector, with equal and opposite DAG quarters. The independent
  // bank matrix makes an incorrect shared I/M bank produce a different target.
  std::vector<std::uint64_t> words;
  for (const unsigned offset : {0U, 4U}) {
    for (unsigned index = 8; index < 16; ++index) {
      words.push_back(indirect(index, 8 + ((index + offset) & 7)));
    }
  }
  words.push_back(0);
  fixture::Program program(words);
  for (unsigned i = 1; i < words.size(); ++i) {
    program.code.variants[0].entries.push_back(base + i);
  }
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    for (unsigned row = 0; row < 16; ++row) {
      for (unsigned banks = 0; banks < 4; ++banks) {
        verify_selector(core, {.row = row, .banks = banks});
      }
    }
  }
}

void displacements() {
  for (const auto address : {0U, base, address_mask}) {
    for (const int displacement : {-32, -31, -1, 0, 1, 30, 31}) {
      const std::array words{relative(displacement)};
      fixture::Program program(words, address);
      for (const auto mode : fixture::numeric_modes) {
        const auto native = fixture::compile(program.code, mode);
        sharc::Core core(program.memory(), mode);
        auto expected = initial();
        expected.pc = address;
        fixture::install(core, native, expected);
        advance(expected,
                {.pc = (address + static_cast<std::uint32_t>(displacement)) & address_mask,
                 .cycles = 4});
        const auto result = core.run(1);
        check(fixture::completed(result, 1, 4) && core.registers() == expected,
              "signed six-bit PC-relative target or 24-bit wrap differs");
      }
    }
  }
}

void verify_parallel(sharc::Core &core, bool otherwise, unsigned row) {
  const bool simd = (row & 4) != 0;
  const bool x = (row & 1) != 0;
  const bool y = (row & 2) != 0;
  auto expected = initial();
  expected.mode1 = unsigned{simd} << simd_bit;
  expected.pe[0].astat = unsigned{x};
  expected.pe[1].astat = unsigned{y};
  expected.dag[0][8].index = base;
  expected.dag[0][12].modifier = 2;
  core.set_registers(expected);
  const auto saved = core.save();
  const bool taken = x && (!simd || y);
  for (unsigned lane = 0; lane < (simd ? 2U : 1U); ++lane) {
    const bool predicate = lane == 0 ? x : y;
    const bool compute = otherwise ? !predicate : !simd || predicate;
    if (compute) {
      expected.pe[lane].data[0][0] = 7U << 8;
      expected.pe[lane].astat = 0;
    }
  }
  const auto cycles = taken ? 4U : 1U;
  advance(expected, {.pc = base + (taken ? 2 : 1), .cycles = cycles});
  for (const bool deadline : {false, true}) {
    core.restore(saved);
    const auto result =
        deadline ? core.run_until(core.state().progress.base_cycles + 1) : core.run(1);
    check(fixture::completed(result, 1, cycles) && core.registers() == expected,
          "parallel branch used new flags or incorrect SISD/SIMD/ELSE compute lanes");
  }
}

void parallel_predicates() {
  constexpr std::uint64_t add_r0_r1_r2 = 0x1012;
  for (const bool dynamic : {false, true}) {
    for (const bool otherwise : {false, true}) {
      const std::array words{(dynamic ? indirect(8, 12, 0) : relative(2, 0)) |
                                 (std::uint64_t{otherwise} << 25) | add_r0_r1_r2,
                             std::uint64_t{0},
                             std::uint64_t{0}};
      fixture::Program program(words);
      program.code.variants[0].entries.push_back(base + 2);
      for (const auto mode : fixture::numeric_modes) {
        const auto native = fixture::compile(program.code, mode);
        sharc::Core core(program.memory(), mode);
        (void)core.install(native, fixture::Program::variant_id);
        for (unsigned row = 0; row < 8; ++row) { verify_parallel(core, otherwise, row); }
      }
    }
  }
}

constexpr auto visa_flag_caller = 0x120700U;

struct FlagBranch {
  sharc::InstructionSet set;
  bool otherwise, call, pin_high, simd;
};

void check_pin_condition(sharc::Core &core, FlagBranch branch) {
  constexpr auto flag2_sample = 1U << 4;
  constexpr auto register_shift = 8;
  const bool visa = branch.set == sharc::InstructionSet::visa;
  const auto entry = visa ? visa_flag_caller : base;
  const auto width = visa ? 3U : 1U;
  const auto target = entry + (2U * width);
  core.reset(entry, branch.set);
  auto start = initial();
  start.pc = entry;
  start.mode1 = unsigned{branch.simd} << simd_bit;
  start.flags = branch.pin_high ? flag2_sample : 0U;
  start.pe[0].astat = unsigned{!branch.pin_high};
  start.pe[1].astat = 1;
  start.pe[1].data[0][1] = 5U << register_shift;
  start.pe[1].data[0][2] = 6U << register_shift;
  start.dag[0][8].index = target - 1;
  start.dag[0][12].modifier = 1;
  core.set_registers(start);
  const auto saved = core.save();
  const auto cycles = branch.pin_high ? 4U : 1U;
  const auto pc = branch.pin_high ? target : entry + width;
  const auto pushed = branch.pin_high && branch.call;
  const auto compute = branch.otherwise ? !branch.pin_high : !branch.simd || branch.pin_high;
  check(fixture::completed(core.run(1), 1, cycles) && core.registers().pc == pc &&
            core.registers().pc_stack_pointer == unsigned{pushed} &&
            (!pushed || core.registers().pc_stack[0] == (call_tag | (entry + width))) &&
            core.registers().dag[0] == start.dag[0],
        "Computed FLAG JUMP/CALL changed its target, cycle boundary, stack or DAG");
  check(core.registers().pe[0].data[0][0] == (compute ? 7U << register_shift : raw_seed) &&
            core.registers().pe[1].data[0][0] ==
                (compute && branch.simd ? 11U << register_shift : raw_seed),
        "Computed FLAG JUMP/CALL selected the wrong arithmetic lanes");
  const auto retired = core.state();
  core.restore(saved);
  check(fixture::completed(core.run_until(core.state().progress.base_cycles + 1), 1, cycles) &&
            core.state() == retired,
        "Computed FLAG JUMP/CALL replay lost the pin sample or arithmetic result");
}

void pin_branch_case(bool otherwise, bool call) {
  constexpr unsigned flag2_condition = 11;
  constexpr std::uint64_t call_bit = 1ULL << 39;
  constexpr std::uint64_t else_bit = 1ULL << 25;
  constexpr std::uint64_t add_r0_r1_r2 = 0x1012;
  const auto operation = indirect(8, 12, flag2_condition) | add_r0_r1_r2 |
                         (otherwise ? else_bit : 0) | (call ? call_bit : 0);
  const std::array words{operation, std::uint64_t{0}, std::uint64_t{0}};
  fixture::Program program(words);
  sharc::CodeSpan parcels;
  for (const auto word : words) { fixture::append(parcels, word); }
  fixture::add_visa_code(program, visa_flag_caller, parcels.parcels);
  auto &entries = program.code.variants.front().entries;
  entries.insert(entries.end(), {base + 2U, visa_flag_caller, visa_flag_caller + 6U});
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      for (unsigned row = 0; row < 4; ++row) {
        check_pin_condition(core,
                            {.set = set,
                             .otherwise = otherwise,
                             .call = call,
                             .pin_high = (row & 1U) != 0,
                             .simd = (row & 2U) != 0});
      }
    }
  }
}

void pin_parallel_branch() {
  for (const bool otherwise : {false, true}) {
    for (const bool call : {false, true}) { pin_branch_case(otherwise, call); }
  }
}

constexpr std::uint32_t else_ram = 0x90000, else_ram_id = 11;
constexpr unsigned else_reg = 9;
using ElseRam = std::array<std::uint32_t, 4>;
constexpr ElseRam else_data{0x12345678, 0x2468ace0, 0xaaaa5555, 0xffffffff};

struct BranchMemory {
  bool store, relative, compute;
};

std::uint64_t branch_memory_word(BranchMemory operation) {
  // Type 10a, Programming Reference 2.4, 10-16. IF EQ jumps to PC-1 or
  // I14+M13. ELSE accesses DM(I1,M0) with optional ADD and register R9.
  constexpr std::uint64_t indirect_jump = 0xc00000000000;
  constexpr std::uint64_t relative_jump = 0xe00000000000;
  constexpr std::uint64_t store_bit = 1ULL << 44;
  constexpr std::uint64_t dmi1 = 1ULL << 41;
  constexpr std::uint64_t pmi14 = 6ULL << 30;
  constexpr std::uint64_t pmm13 = 5ULL << 27;
  constexpr std::uint64_t pc_minus_one = 63ULL << 27;
  constexpr std::uint64_t dreg9 = 9ULL << 23;
  constexpr std::uint64_t add_into_store = 0x1912;
  constexpr std::uint64_t add_old_load = 0x1092;
  const auto jump =
      operation.relative ? relative_jump | pc_minus_one : indirect_jump | pmi14 | pmm13;
  const auto add = operation.store ? add_into_store : add_old_load;
  return jump | (operation.store ? store_bit : 0) | dmi1 | dreg9 | (operation.compute ? add : 0);
}

void check_branch_memory(sharc::Core &core, BranchMemory operation, ElseRam &ram, unsigned row) {
  constexpr auto entry = base + 1;
  constexpr auto indirect_target = base + 3;
  constexpr unsigned byte_shift = 8;
  constexpr std::array<std::uint32_t, 2> sources{11, 19};
  constexpr std::array<std::uint32_t, 2> sums{7, 13};
  constexpr std::array<std::uint32_t, 2> old_load_sums{15, 27};
  const bool simd = (row & 4) != 0;
  const bool branch = (row & 1) != 0 && (!simd || (row & 2) != 0);
  core.reset(entry);
  ram = else_data;
  auto state = initial();
  state.pc = entry;
  state.mode1 = unsigned{simd} << simd_bit;
  state.dag[0][1].index = else_ram;
  state.dag[0][0].modifier = 2;
  state.dag[0][14].index = indirect_target + 1;
  state.dag[0][13].modifier = std::numeric_limits<std::uint32_t>::max();
  state.pe[1].data[0][1] = 5U << byte_shift;
  state.pe[1].data[0][2] = 8U << byte_shift;
  for (unsigned lane = 0; lane < 2; ++lane) {
    state.pe[lane].astat = (row >> lane) & 1;
    state.pe[lane].data[0][else_reg] = std::uint64_t{sources[lane]} << byte_shift;
  }
  core.set_registers(state);
  const auto saved = core.save();
  const auto version = ram;
  const auto cycles = branch ? 4U : 1U;
  auto expected_ram = version;
  auto expected = state;
  for (unsigned lane = 0; lane < 2; ++lane) {
    if ((lane == 1 && !simd) || ((row >> lane) & 1) != 0) { continue; }
    if (operation.store) {
      expected_ram[lane] = sources[lane];
      if (operation.compute) {
        expected.pe[lane].data[0][else_reg] = std::uint64_t{sums[lane]} << byte_shift;
      }
    } else {
      expected.pe[lane].data[0][else_reg] = std::uint64_t{version[lane]} << byte_shift;
      if (operation.compute) {
        expected.pe[lane].data[0][0] = std::uint64_t{old_load_sums[lane]} << byte_shift;
      }
    }
  }
  if (!branch) { expected.dag[0][1].index += 2; }
  const auto target = operation.relative ? base : indirect_target;
  const auto pc = branch ? target : entry + 1;
  check(fixture::completed(core.run(1), 1, cycles) && core.registers().pc == pc &&
            core.registers().dag == expected.dag && core.registers().pc_stack_pointer == 0,
        "Type 10a changed its target, cycle boundary, stack or DAG");
  check(ram == expected_ram && core.registers().pe[0].data == expected.pe[0].data &&
            core.registers().pe[1].data == expected.pe[1].data,
        "Type 10a ELSE selected the wrong lane, DM address or old operand");
  const auto retired = core.state();
  core.restore(saved);
  ram = version;
  check(fixture::completed(core.run_until(core.state().progress.base_cycles + 1), 1, cycles) &&
            core.state() == retired && ram == expected_ram,
        "Type 10a snapshot replay changed the postmodify or optional arithmetic");
}

void branch_memory() {
  for (const auto operation : {BranchMemory{.store = true, .relative = false, .compute = true},
                               BranchMemory{.store = false, .relative = true, .compute = true},
                               BranchMemory{.store = false, .relative = false, .compute = false}}) {
    const std::array words{
        std::uint64_t{0}, branch_memory_word(operation), std::uint64_t{0}, std::uint64_t{0}};
    fixture::Program program(words);
    auto &variant = program.code.variants.front();
    variant.entries.insert(variant.entries.end(), {base + 1, base + 3});
    ElseRam ram = else_data;
    variant.layout.regions.push_back(fixture::normal_region(else_ram, ram.size(), else_ram_id));
    for (const auto mode : fixture::numeric_modes) {
      const auto native = fixture::compile(program.code, mode);
      sharc::Core core(program.memory(else_ram_id, std::as_writable_bytes(std::span{ram})), mode);
      (void)core.install(native, fixture::Program::variant_id);
      for (unsigned row = 0; row < 8; ++row) { check_branch_memory(core, operation, ram, row); }
    }
  }
}

void refused_branch_memory() {
  const auto operation = branch_memory_word({.store = false, .relative = false, .compute = true});
  const std::array words{operation, std::uint64_t{0}, std::uint64_t{0}};
  fixture::Program program(words);
  auto &variant = program.code.variants.front();
  variant.entries.push_back(base + 2);
  ElseRam ram = else_data;
  auto layout = fixture::normal_region(else_ram, ram.size(), else_ram_id);
  layout.readable = false;
  variant.layout.regions.push_back(layout);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(else_ram_id, std::as_writable_bytes(std::span{ram})), mode);
    auto before = initial();
    before.dag[0][1].index = else_ram;
    before.dag[0][0].modifier = 2;
    before.dag[0][14].index = base + 2;
    fixture::install(core, native, before);
    const auto installed = core.registers();
    const auto result = core.run(1);
    check(result.has_fault && result.fault.reason == sharc::FaultReason::access_fault &&
              result.fault.address == base && result.fault.instruction == operation &&
              result.fault.detail.contains(std::to_string(else_ram)) &&
              result.progress == sharc::Progress{} && core.registers() == installed,
          "Denied Type 10a ELSE access changed arithmetic, DAG, or the fault boundary");
    core.reset(base);
    before.pe[0].astat = 1;
    core.set_registers(before);
    check(fixture::completed(core.run(1), 1, 4) && core.registers().pc == base + 2 &&
              core.registers().dag == before.dag && ram == else_data,
          "Taken Type 10a transfer accessed disabled DM instead of skipping ELSE");
  }
}

std::vector<sharc::Registers> call_states() {
  constexpr std::array pcs{base + 4, base + 5, base + 1, base + 2, base + 6, base + 7};
  constexpr std::array cycles{4U, 5U, 9U, 10U, 14U, 15U};
  auto expected = initial();
  expected.pe[0].stky |= stack_empty;
  expected.dag[0][8].index = base + 4;
  expected.dag[0][9].index = base + 6;
  std::vector states{expected};
  for (unsigned i = 0; i < pcs.size(); ++i) {
    if (i == 0) {
      expected.pc_stack[0] = (base + 1) | call_tag;
      expected.pc_stack_pointer = 1;
      expected.pe[0].stky &= ~stack_empty;
    }
    if (i == 1) { expected.pe[0].data[0][6] = 7U << 8; }
    if (i == 2) {
      expected.pc_stack_pointer = 0;
      expected.pe[0].stky |= stack_empty;
    }
    if (i == 3) { expected.pe[0].data[0][0] = 9U << 8; }
    advance(expected, {.pc = pcs[i], .cycles = cycles[i] - (i == 0 ? 0 : cycles[i - 1])});
    states.push_back(expected);
  }
  return states;
}

void cross_unit_call(bool relative_call) {
  const std::array words{(relative_call ? relative(4) : indirect(8, 8)) | (std::uint64_t{1} << 39),
                         fixture::immediate(0, 9),
                         indirect(9, 9),
                         std::uint64_t{0},
                         fixture::add(6, 1, 2),
                         std::uint64_t{0x0a3e00000000},
                         std::uint64_t{0}};
  fixture::Program program(words);
  program.code.variants[0].entries.insert(program.code.variants[0].entries.end(),
                                          {base + 2, base + 4, base + 6});
  constexpr std::array pcs{base + 4, base + 5, base + 1, base + 2, base + 6, base + 7};
  constexpr std::array cycles{4U, 5U, 9U, 10U, 14U, 15U};
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    const auto states = call_states();
    sharc::Core core(program.memory(), mode);
    sharc::Core resumed(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    (void)resumed.install(native, fixture::Program::variant_id);
    for (unsigned count = 1; count < states.size(); ++count) {
      core.set_registers(states[0]);
      const auto result = core.run(count);
      check(fixture::completed(result, count, cycles[count - 1]) &&
                core.registers() == states[count],
            "indirect call/return differs at an owner instruction bound");
      resumed.restore(core.save());
      if (count < pcs.size()) {
        const auto tail = resumed.run(pcs.size() - count);
        check(!tail.has_fault && resumed.registers() == states.back(),
              "cross-Core snapshot lost an implicit return continuation");
      }
    }
    for (unsigned deadline = 1; deadline <= cycles.back(); ++deadline) {
      core.set_registers(states[0]);
      unsigned count = 1;
      while (cycles[count - 1] < deadline) { ++count; }
      const auto result = core.run_until(core.state().progress.base_cycles + deadline);
      check(!result.has_fault && core.registers() == states[count],
            "indirect call/return crossed the wrong cycle boundary");
    }
    auto redirected = states[0];
    redirected.pc = base + 2;
    redirected.dag[0][9].index = base + 1;
    core.set_registers(redirected);
    const auto at_bound = core.run(1);
    auto target = redirected;
    advance(target, {.pc = base + 1, .cycles = 4});
    check(!at_bound.has_fault && core.registers() == target &&
              at_bound.progress == sharc::Progress{.instructions = 1, .base_cycles = 4},
          "undeclared indirect target caused an early fault at the bound");
    resumed.restore(core.save());
    const auto refused_resume = resumed.run(1);
    check(refused_resume.has_fault &&
              refused_resume.fault.reason == sharc::FaultReason::undeclared_entry &&
              refused_resume.fault.address == base + 1 &&
              refused_resume.progress == sharc::Progress{} && resumed.registers() == target,
          "resuming the bound acquired a private return entry");
    core.set_registers(redirected);
    const auto refused = core.run(2);
    check(refused.has_fault && refused.fault.reason == sharc::FaultReason::undeclared_entry &&
              refused.fault.address == base + 1 &&
              refused.progress == sharc::Progress{.instructions = 1, .base_cycles = 4} &&
              core.registers() == target,
          "ordinary indirect jump acquired a private return entry");
  }
}

void full_parallel_call() {
  const std::array words{indirect(8, 8, 0) | (std::uint64_t{1} << 39) | 0x1012, std::uint64_t{0}};
  fixture::Program program(words);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    for (const bool taken : {false, true}) {
      auto expected = initial();
      expected.pc_stack_pointer = sharc::Registers::pc_stack_capacity;
      expected.pe[0].astat = unsigned{taken};
      expected.dag[0][8].index = base;
      core.set_registers(expected);
      const auto result = core.run(1);
      if (taken) {
        check(result.has_fault && result.progress == sharc::Progress{} &&
                  result.fault.reason == sharc::FaultReason::unsupported_feature &&
                  core.registers() == expected,
              "refused parallel CALL committed its compute before checking stack capacity");
      } else {
        expected.pe[0].data[0][0] = 7U << 8;
        advance(expected, {.pc = base + 1, .cycles = 1});
        check(!result.has_fault && core.registers() == expected,
              "untaken parallel CALL inspected a full stack or skipped SISD compute");
      }
    }
  }
}

void parallel_interlock() {
  const std::array words{relative(2, 0) | 0x1012, relative(2, 0), std::uint64_t{0}, relative(0, 0)};
  fixture::Program program(words);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    sharc::Core resumed(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    (void)resumed.install(native, fixture::Program::variant_id);
    for (const bool zero : {false, true}) {
      auto expected = initial();
      if (zero) {
        expected.pe[0].data[0][1] = 0;
        expected.pe[0].data[0][2] = 0;
      }
      core.set_registers(expected);
      check(!core.run(1).has_fault, "parallel branch prefix failed");
      expected.pe[0].data[0][0] = zero ? 0 : 7U << 8;
      expected.pe[0].astat = unsigned{zero};
      advance(expected, {.pc = base + 1, .cycles = 1});
      check(core.registers() == expected, "parallel compute used its new flags for its own branch");
      resumed.restore(core.save());
      const auto result = resumed.run_until(resumed.state().progress.base_cycles + 1);
      advance(expected, {.pc = base + (zero ? 3 : 2), .cycles = zero ? 5U : 2U});
      check(!result.has_fault && resumed.registers() == expected &&
                result.progress ==
                    sharc::Progress{.instructions = 1, .base_cycles = zero ? 5U : 2U},
            "snapshot lost the parallel-compute to conditional-branch interlock");
      if (zero) {
        const auto following = resumed.run(1);
        advance(expected, {.pc = base + 3, .cycles = 4});
        check(fixture::completed(following, 1, 4) && resumed.registers() == expected,
              "taken branch failed to clear its preceding compute interlock");
      }
    }
  }
}

void refused_forms() {
  constexpr std::array reserved{23U};
  fixture::verify_branch_fields(indirect(8, 8), reserved);
}

void long_indirect_chain() {
  constexpr unsigned count = 100000;
  constexpr std::uint64_t total_cycles = std::uint64_t{count} * 4;
  const std::array words{indirect(8, 8)};
  fixture::Program program(words);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    auto expected = initial();
    expected.dag[0][8].index = base;
    fixture::install(core, native, expected);
    const auto result = core.run(count);
    advance(expected, {.pc = base, .cycles = count * 4});
    check(fixture::completed(result, count, total_cycles) && core.registers() == expected,
          "indirect native chaining lost progress or used recursive host calls");
  }
}
} // namespace

namespace fixture {
void computed_control_flow() {
  pin_parallel_branch();
  branch_memory();
  refused_branch_memory();
  selectors();
  displacements();
  parallel_predicates();
  cross_unit_call(false);
  cross_unit_call(true);
  full_parallel_call();
  parallel_interlock();
  refused_forms();
  long_indirect_chain();
}
} // namespace fixture
