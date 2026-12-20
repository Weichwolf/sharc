// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"
#include "fixed_cases.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <ios>
#include <sharc/core.hpp>
#include <span>
#include <sstream>
#include <string_view>
#include <vector>

namespace {
struct Case {
  std::string_view name;
  std::uint32_t field;
  bool legal;
};

// Hand-authored examples use distinct destinations and sources. No production
// opcode table or decoding helper participates in these expectations.
constexpr std::array cases{
    Case{.name = "fixed add", .field = 0x001123, .legal = true},
    Case{.name = "floating add", .field = 0x081123, .legal = true},
    Case{.name = "fixed COMP", .field = 0x00a023, .legal = true},
    Case{.name = "FIX with scaling", .field = 0x0d9123, .legal = true},
    Case{.name = "ALU hole next to XOR/NOT", .field = 0x044123, .legal = false},
    Case{.name = "reserved third compute unit", .field = 0x301123, .legal = false},
    Case{.name = "fractional rounded multiply", .field = 0x179123, .legal = true},
    Case{.name = "integer rounded multiply", .field = 0x171123, .legal = false},
    Case{.name = "missing plain-multiply destination", .field = 0x172123, .legal = false},
    Case{.name = "integer multiply to MRF", .field = 0x174023, .legal = true},
    Case{.name = "floating multiply", .field = 0x130123, .legal = true},
    Case{.name = "multiplier hole next to floating multiply", .field = 0x131123, .legal = false},
    Case{.name = "SAT MRF integer unsigned", .field = 0x100100, .legal = true},
    Case{.name = "RND MRB", .field = 0x11b100, .legal = true},
    Case{.name = "FDEP shifter opcode colliding with ALU hole", .field = 0x244123, .legal = true},
    Case{.name = "FPACK", .field = 0x290120, .legal = true},
    Case{.name = "ADSP-214xx BITEXT", .field = 0x250120, .legal = true},
    Case{.name = "ASHIFT", .field = 0x204123, .legal = true},
    Case{.name = "unaligned shifter opcode", .field = 0x205123, .legal = false},
    Case{.name = "MR2F read", .field = 0x402100, .legal = true},
    Case{.name = "reserved MR part", .field = 0x403100, .legal = false},
    Case{.name = "MR2B write", .field = 0x416100, .legal = true},
    Case{.name = "multiplier with ALU average", .field = 0x4612e4, .legal = true},
    Case{.name = "multifunction opcode gap", .field = 0x4712e4, .legal = false},
    Case{.name = "floating multiply and FIX", .field = 0x5b12e4, .legal = true},
    Case{.name = "floating multiply and MIN", .field = 0x5f12e4, .legal = true},
    Case{.name = "multiply and dual ALU", .field = 0x6312e4, .legal = true},
    Case{.name = "floating multiply and dual ALU", .field = 0x7312e4, .legal = true},
    Case{.name = "fixed dual ALU high second destination", .field = 0x07f123, .legal = true},
    Case{.name = "floating dual ALU high second destination", .field = 0x0ff123, .legal = true}};

void verify(const sharc::CodeImage &image, bool legal, std::string_view name) {
  try {
    const auto semantic = sharc::Core::lower(image);
    fixture::check(legal && !semantic.bitcode().empty() && !semantic.exports().empty(),
                   "illegal or empty COMPUTE preparation accepted");
    return;
  } catch (const sharc::PreparationError &error) {
    const auto &fault = error.fault();
    const auto expected =
        legal ? sharc::FaultReason::unsupported_instruction : sharc::FaultReason::invalid_encoding;
    fixture::check(fault.reason == expected, name);
    fixture::check(fault.address == fixture::code_address && fault.variant == 7 &&
                       !fault.identity.empty(),
                   "COMPUTE refusal lost guest context");
    if (!legal) {
      fixture::check(fault.detail.contains("COMPUTE"), "missing compute refusal reason");
    }
    return;
  }
}

void computations() {
  constexpr std::uint64_t full_header = 0x013e00000000;
  constexpr std::uint64_t wide_header = 0x018000000000;
  for (const auto &item : cases) {
    for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      verify(fixture::image(set, full_header | item.field), item.legal, item.name);
    }
    verify(fixture::image(sharc::InstructionSet::visa,
                          wide_header | (std::uint64_t{item.field} << 16),
                          fixture::Width::wide_word),
           item.legal,
           item.name);
  }
  constexpr unsigned compact_prefix = 0xc000;
  constexpr unsigned compact_operands = 0x12;
  for (unsigned opcode = 0; opcode < 16; ++opcode) {
    const auto parcel =
        static_cast<std::uint16_t>(compact_prefix | (opcode << 8) | compact_operands);
    const auto image = fixture::image(sharc::InstructionSet::visa, {parcel});
    fixture::check(!sharc::Core::lower(image).exports().empty(), "compact compute form refused");
  }
}

void shifts() {
  constexpr std::uint64_t immediate_shift = 0x800000000000;
  constexpr std::uint32_t deposit_immediate = 0x110c23;
  constexpr std::uint32_t reserved_immediate = 0x060c23;
  constexpr std::uint32_t reserved_high_bit = 0x400c23;
  verify(fixture::image(sharc::InstructionSet::isa, immediate_shift | deposit_immediate),
         true,
         "FDEP immediate");
  verify(fixture::image(sharc::InstructionSet::visa, immediate_shift | reserved_immediate),
         false,
         "reserved immediate shifter operation");
  verify(fixture::image(sharc::InstructionSet::isa, immediate_shift | reserved_high_bit),
         false,
         "reserved immediate-shift bit 22");
}

sharc::Accumulator accumulator(const std::array<std::uint32_t, 3> &limbs) {
  return {.low = limbs[0], .middle = limbs[1], .high = static_cast<std::uint16_t>(limbs[2])};
}

void seed_multiplier(sharc::Registers &initial,
                     const fixture::MultiplierCase &test,
                     unsigned bank) {
  constexpr sharc::Accumulator other{.low = 0x89abcdef, .middle = 0x01234567, .high = 0xff80};
  for (std::size_t lane = 0; lane < initial.pe.size(); ++lane) {
    const auto &values = test.lanes[lane];
    auto &pe = initial.pe[lane];
    pe.data[0][0] = values.old_register;
    pe.data[0][1] = values.left;
    pe.data[0][2] = values.right;
    pe.multiplier[bank] = accumulator(values.old_mr);
    pe.multiplier[bank ^ 1U] = other;
    pe.astat = values.old_astat;
    pe.stky = values.old_stky;
  }
}

void expect_multiplier(sharc::ProcessingElement &pe,
                       const fixture::MultiplierLane &values,
                       unsigned bank) {
  pe.data[0][0] = values.result_register;
  pe.multiplier[bank] = accumulator(values.result_mr);
  pe.astat = values.astat;
  pe.stky = values.stky;
}

void fixed_multiplier() {
  constexpr std::uint64_t compute_true = 0x013e00000000;
  constexpr std::uint32_t simd = 1U << 21;
  constexpr std::uint32_t swap = 1U << 2;
  std::array<std::uint64_t, fixture::multiplier_cases.size()> words{};
  for (std::size_t i = 0; i < words.size(); ++i) {
    words[i] = compute_true | fixture::multiplier_cases[i].field;
  }
  fixture::Program program(words);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    for (const auto mode1 : {0U, swap, simd, simd | swap}) {
      core.reset(fixture::code_address);
      for (const auto &test : fixture::multiplier_cases) {
        const auto bank = test.bank ^ ((mode1 & swap) != 0 ? 1U : 0U);
        auto initial = core.registers();
        initial.mode1 = mode1;
        seed_multiplier(initial, test, bank);
        core.set_registers(initial);
        auto expected = initial;
        const auto active = (mode1 & simd) != 0 ? expected.pe.size() : 1U;
        for (std::size_t lane = 0; lane < active; ++lane) {
          expect_multiplier(expected.pe[lane], test.lanes[lane], bank);
        }
        fixture::boundary(expected, {.pc = initial.pc + 1, .clock = initial.emuclk + 1});
        const auto deadline = core.state().progress.base_cycles + 1;
        fixture::check(fixture::completed(core.run_until(deadline), 1, 1) &&
                           core.registers() == expected,
                       test.name);
      }
    }
  }
}

constexpr std::uint32_t srcu_mode = 1U << 2;
constexpr std::uint32_t simd_mode = 1U << 21;

struct ReturnPredicate {
  std::uint32_t mode1{};
  bool otherwise{};
  std::array<bool, 2> zero{};
  bool taken{};
  std::array<bool, 2> write{};
};

constexpr std::array return_predicates{
    ReturnPredicate{.zero = {true, false}, .taken = true, .write = {true, false}},
    ReturnPredicate{.write = {true, false}},
    ReturnPredicate{.otherwise = true, .write = {true, false}},
    ReturnPredicate{.mode1 = simd_mode, .zero = {true, true}, .taken = true, .write = {true, true}},
    ReturnPredicate{.mode1 = simd_mode, .zero = {true, false}, .write = {true, false}},
    ReturnPredicate{
        .mode1 = simd_mode, .otherwise = true, .zero = {true, false}, .write = {false, true}},
    ReturnPredicate{.mode1 = simd_mode, .otherwise = true, .zero = {true, true}, .taken = true},
};
constexpr std::uint32_t words_per_return_case = 4;

void check_multiplier_return(sharc::Core &core,
                             const fixture::MultiplierCase &test,
                             const ReturnPredicate &predicate,
                             bool swapped,
                             std::uint32_t fallthrough) {
  constexpr unsigned alu_zero = 1;
  constexpr unsigned pc_empty = 1U << 22;
  constexpr unsigned pc_full = 1U << 21;
  constexpr auto target = fixture::code_address;
  const auto before_set = core.state().instruction_set;
  const auto bank = test.bank ^ (swapped ? 1U : 0U);
  auto initial = core.registers();
  initial.mode1 = predicate.mode1 | (swapped ? srcu_mode : 0U);
  seed_multiplier(initial, test, bank);
  initial.pc_stack[0] = target;
  initial.pc_stack_pointer = 1;
  for (std::size_t lane = 0; lane < initial.pe.size(); ++lane) {
    auto &status = initial.pe[lane].astat;
    status = (status & ~alu_zero) | (predicate.zero[lane] ? alu_zero : 0U);
  }
  core.set_registers(initial);
  auto expected = initial.pe;
  for (std::size_t lane = 0; lane < expected.size(); ++lane) {
    if (predicate.write[lane]) {
      expect_multiplier(expected[lane], test.lanes[lane], bank);
      auto &status = expected[lane].astat;
      status = (status & ~alu_zero) | (initial.pe[lane].astat & alu_zero);
    }
  }
  if (predicate.taken) { expected[0].stky = (expected[0].stky & ~pc_full) | pc_empty; }
  const auto clocks = predicate.taken ? 4U : 1U;
  const auto deadline = core.state().progress.base_cycles + clocks;
  const auto start = core.save();
  fixture::check(fixture::completed(core.run(1), 1, clocks), "multiplier RTS did not retire");
  const auto after = core.registers();
  fixture::check(after.pe == expected, test.name);
  fixture::check(after.pc == (predicate.taken ? target : fallthrough) &&
                     core.state().instruction_set ==
                         (predicate.taken ? sharc::InstructionSet::isa : before_set) &&
                     after.pc_stack == initial.pc_stack &&
                     after.pc_stack_pointer == (predicate.taken ? 0U : 1U),
                 "multiplier RTS changed the return frame or continuation");
  const auto result = core.state();
  core.restore(start);
  fixture::check(fixture::completed(core.run_until(deadline), 1, clocks) && core.state() == result,
                 "multiplier RTS changed across exact bounds and snapshot replay");
}

void check_multiplier_returns(sharc::Core &core,
                              sharc::InstructionSet set,
                              std::uint32_t begin,
                              std::uint32_t width,
                              std::span<const fixture::MultiplierCase> tests) {
  for (std::uint32_t index = 0; index < tests.size(); ++index) {
    const auto &test = tests[index];
    for (const auto &predicate : return_predicates) {
      const auto word = (index * words_per_return_case) + (predicate.otherwise ? 2U : 0U);
      const auto entry = begin + (word * width);
      for (const auto swap : {false, true}) {
        core.reset(entry, set);
        check_multiplier_return(core, test, predicate, swap, entry + width);
      }
    }
  }
}

void multiplier_returns(std::span<const fixture::MultiplierCase> tests) {
  constexpr std::uint64_t if_eq_rts = 0x0a0000000000;
  constexpr std::uint64_t else_compute = 1ULL << 25;
  constexpr std::uint32_t isa = fixture::code_address + 1;
  constexpr std::uint32_t visa = 0x120800;
  constexpr std::uint32_t parcels_per_word = 3;
  std::vector<std::uint64_t> words(tests.size() * words_per_return_case);
  std::vector<std::uint16_t> parcels;
  parcels.reserve(words.size() * parcels_per_word);
  for (std::size_t index = 0; index < tests.size(); ++index) {
    const auto word = if_eq_rts | tests[index].field;
    words[index * words_per_return_case] = word;
    words[(index * words_per_return_case) + 2] = word | else_compute;
  }
  for (const auto word : words) {
    parcels.push_back(static_cast<std::uint16_t>(word >> 32));
    parcels.push_back(static_cast<std::uint16_t>(word >> 16));
    parcels.push_back(static_cast<std::uint16_t>(word));
  }
  fixture::Program program(std::array{std::uint64_t{0}});
  program.add_span(isa, words);
  fixture::add_visa_code(program, visa, parcels);
  auto &entries = program.code.variants.front().entries;
  for (std::uint32_t word = 0; word < words.size(); word += 2) {
    entries.push_back(isa + word);
    entries.push_back(visa + (word * parcels_per_word));
  }
  for (const auto mode : fixture::numeric_modes) {
    const auto image = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    (void)core.install(image, fixture::Program::variant_id);
    check_multiplier_returns(core, sharc::InstructionSet::isa, isa, 1, tests);
    check_multiplier_returns(core, sharc::InstructionSet::visa, visa, parcels_per_word, tests);
  }
}

void multiplier_return_cases(std::span<const fixture::MultiplierCase> tests) {
  // Each indirect return reaches all declared entries in its image.
  constexpr std::size_t cases_per_image = 4;
  for (std::size_t first = 0; first < tests.size(); first += cases_per_image) {
    multiplier_returns(tests.subspan(first, std::min(cases_per_image, tests.size() - first)));
  }
}

void multiplier_returns() {
  constexpr std::array fields{
      0x174012U,
      0x17f012U, // Signed integer and rounded fractional products to MR.
      0x184012U,
      0x1f6012U, // Multiply-accumulate and multiply-subtract.
      0x10f000U,
      0x100000U, // Saturation to MRB and to a data register.
      0x11f000U,
      0x119000U, // Rounding to MRB and to a data register.
      0x114000U, // Accumulator clear.
      0x400000U,
      0x405000U,
      0x402000U, // Reads of MR0, MR1 and MR2.
      0x414000U,
      0x411000U,
      0x416000U, // Writes of MR0, MR1 and MR2.
  };
  std::array<fixture::MultiplierCase, fields.size()> selected{};
  for (std::size_t index = 0; index < fields.size(); ++index) {
    const auto *const found = std::ranges::find(
        fixture::multiplier_cases, fields[index], &fixture::MultiplierCase::field);
    fixture::check(found != fixture::multiplier_cases.end(), "Missing multiplier return oracle");
    selected[index] = *found;
  }
  multiplier_return_cases(selected);
}

constexpr std::uint32_t visa_swap_entry = 0x120000;
constexpr std::uint64_t mr0f = 0x013e00400000;
constexpr std::uint64_t set_swap = 0x140200000000 | srcu_mode;
constexpr std::uint64_t clear_swap = 0x142200000000 | srcu_mode;
constexpr std::array swap_words{
    set_swap, mr0f, mr0f | 0x100, clear_swap, mr0f | 0x200, mr0f | 0x300};
constexpr std::array<std::array<std::uint32_t, 2>, 2> multiplier_low{{{5, 19}, {37, 83}}};
constexpr unsigned mr_raw_shift = 8;

void check_multiplier_banks(const sharc::Registers &initial, const sharc::Registers &final) {
  for (std::size_t lane = 0; lane < multiplier_low.size(); ++lane) {
    const bool active = initial.mode1 == simd_mode || lane == 0;
    const auto normal = active ? multiplier_low[lane][0] << mr_raw_shift : 0U;
    const auto swapped = active ? multiplier_low[lane][1] << mr_raw_shift : 0U;
    const auto &data = final.pe[lane].data[0];
    fixture::check(data[0] == normal && data[1] == swapped && data[2] == swapped &&
                       data[3] == normal &&
                       final.pe[lane].multiplier == initial.pe[lane].multiplier,
                   "SRCU did not preserve the old naming for just one transfer");
  }
}

void verify_multiplier_swap(sharc::Core &core, sharc::InstructionSet set, std::uint32_t mode1) {
  const auto entry = set == sharc::InstructionSet::isa ? fixture::code_address : visa_swap_entry;
  const auto stride = set == sharc::InstructionSet::isa ? 1U : 3U;
  constexpr unsigned first_read_clock = 3;
  constexpr unsigned total_clocks = 8;
  core.reset(entry, set);
  auto registers = core.registers();
  registers.mode1 = mode1;
  for (std::size_t lane = 0; lane < multiplier_low.size(); ++lane) {
    registers.pe[lane].multiplier[0].low = multiplier_low[lane][0];
    registers.pe[lane].multiplier[1].low = multiplier_low[lane][1];
  }
  core.set_registers(registers);
  const auto initial = core.save();
  fixture::check(fixture::completed(core.run(1), 1, 1) &&
                     core.registers().mode1 == (mode1 | srcu_mode) &&
                     core.registers().pc == entry + stride,
                 "The SRCU set refused its decoded MR0F successor");
  const auto pending = core.save();
  fixture::check(fixture::completed(core.run_until(first_read_clock), 1, 2) &&
                     core.registers().pe[0].data[0][0] == (multiplier_low[0][0] << mr_raw_shift),
                 "The held MR0F transfer used the new bank or lost its Decode hold");
  fixture::check(fixture::completed(core.run_until(total_clocks), swap_words.size() - 2, 5),
                 "The SRCU continuation failed to finish on its expected clock");
  const auto final = core.state();
  fixture::check(final.registers.mode1 == mode1 &&
                     final.registers.pc == entry + stride * swap_words.size(),
                 "Clearing SRCU lost the mode value or instruction width");
  check_multiplier_banks(registers, final.registers);
  core.restore(pending);
  fixture::check(fixture::completed(core.run_until(total_clocks), swap_words.size() - 1, 7) &&
                     core.state() == final,
                 "The restored pending SRCU change selected a different bank");
  core.restore(initial);
  fixture::check(fixture::completed(core.run(swap_words.size()), swap_words.size(), total_clocks) &&
                     core.state() == final,
                 "Grouped SRCU retirement changed data or clock progression");
}

void multiplier_swap_successor() {
  fixture::Program program(swap_words);
  sharc::CodeSpan parcels;
  for (const auto word : swap_words) { fixture::append(parcels, word); }
  fixture::add_visa_code(program, visa_swap_entry, parcels.parcels);
  program.code.variants.front().entries.push_back(visa_swap_entry);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = sharc::Core::compile(
        program.code,
        {.mode = mode,
         .callbacks = {},
         .mode1_contexts = std::vector{0U, srcu_mode, simd_mode, simd_mode | srcu_mode}});
    for (const auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
      for (const auto mode1 : {0U, simd_mode}) {
        sharc::Core core(program.memory(), mode);
        static_cast<void>(core.install(native, fixture::Program::variant_id));
        verify_multiplier_swap(core, set, mode1);
      }
    }
  }
}

void fixed_multifunction() {
  constexpr std::uint32_t swap = 1U << 2;
  std::array<std::uint64_t, fixture::multifunction_cases.size()> words{};
  for (std::size_t i = 0; i < words.size(); ++i) {
    words[i] = fixture::multifunction_cases[i].word;
  }
  fixture::Program program(words);
  for (const auto mode : fixture::numeric_modes) {
    const auto native = fixture::compile(program.code, mode);
    sharc::Core core(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    core.reset(fixture::code_address);
    for (const auto &test : fixture::multifunction_cases) {
      auto initial = core.registers();
      initial.mode1 = test.mode1;
      const auto bank = (test.mode1 & swap) != 0 ? 1U : 0U;
      auto expected = initial;
      for (std::size_t lane = 0; lane < initial.pe.size(); ++lane) {
        const auto &reference = test.lanes[lane];
        auto &pe = initial.pe[lane];
        pe.data = reference.old_registers;
        pe.multiplier[bank] = accumulator(reference.old_mr);
        pe.astat = reference.old_astat;
        pe.stky = reference.old_stky;
        auto &finished = expected.pe[lane];
        finished.data = reference.result_registers;
        finished.multiplier[bank] = accumulator(reference.result_mr);
        finished.astat = reference.astat;
        finished.stky = reference.stky;
      }
      core.set_registers(initial);
      fixture::boundary(expected, {.pc = initial.pc + 1, .clock = initial.emuclk + 1});
      fixture::check(fixture::completed(core.run(1), 1, 1) && core.registers() == expected,
                     test.name);
    }
  }
}

void multifunction_returns() {
  struct Packet {
    std::uint32_t compute;
    std::array<std::uint64_t, 4> inputs;
    std::array<std::uint64_t, 3> outputs;
    sharc::Accumulator accumulator{};
  };

  constexpr std::array<std::uint64_t, 4> fixed{0x4000000000, 0x2000000000, 0x700, 0x300};
  constexpr std::array<std::uint64_t, 4> floating{
      0x3fc0000000, 0x4000000000, 0x4010000000, 0x3fc0000000};
  constexpr std::uint64_t initial_r1 = 0x8100;
  constexpr std::uint64_t initial_r2 = 0x8200;
  constexpr std::uint64_t initial_r3 = 0x8300;
  constexpr std::array packets{
      Packet{.compute = 0x441200, .inputs = fixed, .outputs = {0x1000000000, 0xa00, initial_r3}},
      Packet{.compute = 0x480200,
             .inputs = fixed,
             .outputs = {initial_r1, 0xa00, initial_r3},
             .accumulator = {.middle = 0x10000000}},
      Packet{.compute = 0x631200, .inputs = fixed, .outputs = {0x1000000000, 0xa00, 0x400}},
      Packet{.compute = 0x591200,
             .inputs = floating,
             .outputs = {0x4040000000, 0x3f40000000, initial_r3}},
      Packet{.compute = 0x731200,
             .inputs = floating,
             .outputs = {0x4040000000, 0x4070000000, 0x3f40000000}}};
  constexpr auto target = fixture::code_address;
  constexpr auto isa = target + 4;
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::uint64_t return_true = 0x0a3e00000000;
  constexpr std::array input_registers{0U, 4U, 8U, 12U};
  for (const auto &packet : packets) {
    const auto word = return_true | packet.compute;
    const std::array parcels{static_cast<std::uint16_t>(word >> 32),
                             static_cast<std::uint16_t>(word >> 16),
                             static_cast<std::uint16_t>(word)};
    fixture::Program program(std::array{std::uint64_t{0}});
    program.add_span(isa, std::array{word});
    fixture::add_visa_code(program, visa, parcels);
    auto &entries = program.code.variants.front().entries;
    entries.push_back(isa);
    entries.push_back(visa);
    for (const auto mode : fixture::numeric_modes) {
      const auto image = fixture::compile(program.code, mode);
      sharc::Core core(program.memory(), mode);
      (void)core.install(image, fixture::Program::variant_id);
      for (const auto entry : {isa, visa}) {
        core.reset(entry, entry == isa ? sharc::InstructionSet::isa : sharc::InstructionSet::visa);
        auto initial = core.registers();
        initial.pc_stack[0] = target;
        initial.pc_stack_pointer = 1;
        initial.pe[0].multiplier[0] = {};
        auto &data = initial.pe[0].data[0];
        data[1] = initial_r1;
        data[2] = initial_r2;
        data[3] = initial_r3;
        for (std::size_t index = 0; index < input_registers.size(); ++index) {
          data[input_registers[index]] = packet.inputs[index];
        }
        core.set_registers(initial);
        fixture::check(fixture::completed(core.run(1), 1, 4), "multifunction RTS did not retire");
        const auto &result = core.registers();
        const auto &outputs = result.pe[0].data[0];
        const auto &mr = result.pe[0].multiplier[0];
        std::ostringstream details;
        details << "multifunction RTS 0x" << std::hex << packet.compute << " at 0x" << entry
                << " wrote R1/R2/R3 " << outputs[1] << '/' << outputs[2] << '/' << outputs[3]
                << " and MRF high/middle/low " << mr.high << '/' << mr.middle << '/' << mr.low;
        fixture::check(std::array{outputs[1], outputs[2], outputs[3]} == packet.outputs &&
                           mr == packet.accumulator,
                       details.str());
        fixture::check(result.pc == target && result.pc_stack_pointer == 0 &&
                           core.state().instruction_set == sharc::InstructionSet::isa,
                       "multifunction RTS lost its Classic continuation");
      }
    }
  }
}

void accumulator_continuation() {
  constexpr std::uint64_t clear = 0x013e00114000;
  constexpr std::uint64_t mac = 0x013e001bc012;
  constexpr std::uint64_t clear_if_eq = 0x010000114000;
  constexpr std::uint64_t read_mr1 = 0x013e00401300;
  constexpr std::uint64_t half = 0x4000000000;
  constexpr std::uint32_t simd = 1U << 21;
  const std::array words{clear, mac, mac, clear_if_eq, read_mr1};
  fixture::Program program(words);
  const auto semantic = sharc::Core::lower(program.code);
  const auto loaded = sharc::Core::load(program.code, {}, semantic.artifact());
  fixture::check(loaded.identity() == semantic.identity(), "MR context failed artifact load");
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  sharc::Registers initial;
  initial.pc = fixture::code_address;
  initial.mode1 = simd;
  for (auto &pe : initial.pe) {
    pe.data[0][1] = half;
    pe.data[0][2] = half;
  }
  fixture::install(core, native, initial);
  const auto start = core.save();
  fixture::check(fixture::completed(core.run(words.size()), words.size(), words.size()),
                 "whole MAC sequence failed");
  for (const auto &pe : core.registers().pe) {
    constexpr sharc::Accumulator expected{.low = 0, .middle = 0x40000000, .high = 0};
    fixture::check(pe.multiplier[0] == expected && pe.data[0][3] == half,
                   "MAC sequence lost the old accumulator or retired a false clear");
  }
  const auto final = core.state();
  core.restore(start);
  for (std::uint64_t deadline = 1; deadline <= words.size(); ++deadline) {
    fixture::check(fixture::completed(core.run_until(deadline), 1, 1),
                   "MAC sequence failed at an absolute deadline");
  }
  fixture::check(core.state() == final, "MAC sequence changed across owner spans and replay");
}
} // namespace

int main(int argc, char **argv) {
  return fixture::run_test([&] {
    if (argc == 2 && std::string_view(argv[1]) == "--srcu-only") {
      multiplier_swap_successor();
      return;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--multiplier-return-only") {
      multiplier_return_cases(fixture::multiplier_cases);
      return;
    }
    computations();
    shifts();
    fixed_multiplier();
    multiplier_swap_successor();
    fixed_multifunction();
    multifunction_returns();
    multiplier_returns();
    accumulator_continuation();
  });
}
