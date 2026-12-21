// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <sharc/core.hpp>
#include <string_view>

namespace {

using fixture::check;
using fixture::completed;
constexpr std::uint32_t entry = 0x120940;
constexpr unsigned status_shift = 33;
constexpr unsigned negated = 16;
constexpr unsigned word_shift = 8;
constexpr std::uint32_t negative_one = 0x80000000;
constexpr unsigned sample_register = 5, other_register = 7;
constexpr std::uint64_t loop = 0x0e000000000c;
constexpr std::uint64_t nop = 0;
constexpr std::uint64_t compact_nop = 0x000100000000;
constexpr std::uint64_t compact_immediate = 0x0f88002a0000;
constexpr std::uint32_t compact_value = 42;
constexpr std::uint64_t toggle_register = 0x013e00042334; // R3 = R3 XOR R4.
constexpr std::uint64_t sample_product = 0x013e00178536;  // R5 = R3 * R6 (SSF).
constexpr std::uint64_t other_product = 0x013e00178726;   // R7 = R2 * R6 (SSF).
constexpr std::uint64_t sample_test = 0x148000000001;     // BIT TST USTAT1 1.
constexpr std::uint64_t other_test = 0x148100000001;      // BIT TST USTAT2 1.
constexpr std::uint64_t toggle_test = 0x144000000001;     // BIT TGL USTAT1 1.
constexpr std::uint64_t sample_pointer = 0x013e0027c003;  // BFFWRP = R3.
constexpr std::uint64_t other_pointer = 0x013e0027c002;   // BFFWRP = R2.
constexpr std::array<std::uint32_t, 2> product_input{0x40000000, 0x80000000};
constexpr std::array<std::uint32_t, 2> product_output{0xc0000000, 0x80000000};
constexpr std::array<std::uint32_t, 2> fifo_input{31, 32};

enum class Kind : std::uint8_t { product, test, fifo };

struct Condition {
  Kind kind;
  unsigned term;
  std::uint32_t flag;
  std::size_t truth;
};

constexpr std::array conditions{
    Condition{.kind = Kind::product, .term = 5, .flag = 0x80, .truth = 1},    // MV
    Condition{.kind = Kind::product, .term = 6, .flag = 0x40, .truth = 0},    // MS
    Condition{.kind = Kind::test, .term = 13, .flag = 1U << 18, .truth = 1},  // TF
    Condition{.kind = Kind::fifo, .term = 14, .flag = 1U << 14, .truth = 1}}; // SF

constexpr std::uint64_t raw(std::uint32_t value) {
  return std::uint64_t{value} << word_shift;
}

std::array<std::uint64_t, 3> body(Kind kind) {
  switch (kind) {
    case Kind::product: return {sample_product, other_product, toggle_register};
    case Kind::test: return {sample_test, other_test, toggle_test};
    case Kind::fifo: return {sample_pointer, other_pointer, toggle_register};
  }
  return {};
}

fixture::Program program(Condition input, bool complement, bool mixed) {
  sharc::CodeSpan span;
  const auto condition = input.term | (complement ? negated : 0U);
  const auto prefix = mixed ? 3U : 0U;
  fixture::append(span, (loop + prefix) | (std::uint64_t{condition} << status_shift));
  if (mixed) {
    fixture::append(span, compact_nop, fixture::Width::short_word);
    fixture::append(span, compact_immediate, fixture::Width::wide_word);
  }
  for (const auto word : body(input.kind)) { fixture::append(span, word); }
  fixture::append(span, nop);
  fixture::append(span, compact_nop, fixture::Width::short_word);
  fixture::append(span, nop);
  fixture::append(span, nop);
  fixture::Program result(std::array{nop});
  fixture::add_visa_code(result, entry, span.parcels);
  result.code.variants.front().entries.push_back(entry);
  return result;
}

void initialize(sharc::Core &core, Kind kind, std::size_t first) {
  core.reset(entry, sharc::InstructionSet::visa);
  auto registers = core.registers();
  auto &data = registers.pe[0].data[0];
  if (kind == Kind::test) {
    registers.ustat[0] = registers.ustat[1] = static_cast<std::uint32_t>(first);
  } else {
    const auto sources = kind == Kind::product ? product_input : fifo_input;
    data[2] = data[3] = raw(sources.at(first));
    data[4] = raw(sources[0] ^ sources[1]);
    data[6] = raw(negative_one);
  }
  core.set_registers(registers);
}

void check_status(const sharc::Registers &registers,
                  const Condition &input,
                  std::size_t value,
                  unsigned result) {
  const auto &pe = registers.pe[0];
  const auto flag = value == input.truth ? input.flag : 0U;
  check((pe.astat & input.flag) == flag, "The producer did not set the expected status flag");
  if (input.kind == Kind::product) {
    check(pe.data[0].at(result) == raw(product_output.at(value)),
          "The signed fractional product differs from its literal expectation");
  } else if (input.kind == Kind::fifo) {
    check(pe.bit_fifo_write_pointer == fifo_input.at(value), "The FIFO pointer did not update");
  }
}

void installed(fixture::Program &test,
               const Condition &input,
               bool complement,
               bool mixed,
               sharc::ExecutionMode mode) {
  const auto native = fixture::compile(test.code, mode);
  sharc::Core core(test.memory(), mode);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  const auto first = complement ? input.truth : 1 - input.truth;
  initialize(core, input.kind, first);
  const auto start = core.save();
  const auto prefix_instructions = mixed ? 2U : 0U;
  const auto first_turn = 5 + prefix_instructions;
  check(completed(core.run(first_turn), first_turn, first_turn) &&
            core.registers().pc == entry + 3 && core.registers().loop_address_depth == 1,
        "The loop should start its second turn with the first condition false");
  check_status(core.registers(), input, first, other_register);
  const auto second_producer = prefix_instructions + 1;
  check(completed(core.run(second_producer), second_producer, second_producer) &&
            core.registers().loop_address_depth == 1,
        "The loop popped before its second status sample");
  check_status(core.registers(), input, 1 - first, sample_register);
  const auto before_sample = core.save();
  const auto continuation = entry + (mixed ? 18U : 15U);
  check(completed(core.run(1), 1, 1) && core.registers().faddr == continuation &&
            core.registers().loop_address_depth == 0,
        "The second terminating sample did not redirect Fetch1");
  check_status(core.registers(), input, first, other_register);
  check(completed(core.run(2), 2, 4) && core.registers().pc == continuation &&
            core.registers().pc_stack_pointer == 0 && core.registers().loop_counter_depth == 0,
        "The terminating VISA loop lost its suffix, refill or stack ownership");
  const auto final = core.state();
  const auto instructions = first_turn + second_producer + 3;
  const auto clocks = instructions + 2;
  core.restore(before_sample);
  check(completed(core.run_until(clocks), 3, 5) && core.state() == final,
        "Restoring the pending status sample changed the final state");
  core.restore(start);
  check(completed(core.run_until(clocks), instructions, clocks) && core.state() == final,
        "A grouped grant changed the exact loop deadline");
}

struct BackwardLoop {
  std::uint32_t displacement;
  std::uint32_t endpoint;
};

constexpr std::array backward_loops{
    BackwardLoop{.displacement = 0xffffed, .endpoint = entry - 19},
    BackwardLoop{.displacement = 0x800000, .endpoint = entry + 0x800000}};

fixture::Program deferred_program(BackwardLoop test) {
  constexpr unsigned pcstk = 0x64;
  constexpr std::uint64_t do_ne = 0x0e2000000000;
  constexpr std::uint64_t jump = 0x063e00000000;
  sharc::CodeSpan span;
  fixture::append(span, do_ne | test.displacement);
  fixture::append(span, compact_immediate, fixture::Width::wide_word);
  fixture::append(span, fixture::immediate(pcstk, test.endpoint - 3));
  fixture::append(span, jump | (entry + 11));
  fixture::append(span, compact_nop, fixture::Width::short_word);
  fixture::Program program(std::array{nop});
  fixture::add_visa_code(program, entry, span.parcels);
  program.code.variants.front().entries.push_back(entry);
  return program;
}

void deferred_installed(fixture::Program &test, BackwardLoop input, sharc::ExecutionMode mode) {
  constexpr unsigned loop_condition = 16U << 24;
  const auto native = fixture::compile(test.code, mode);
  sharc::Core core(test.memory(), mode);
  core.reset(entry, sharc::InstructionSet::visa);
  static_cast<void>(core.install(native, fixture::Program::variant_id));
  check(completed(core.run(1), 1, 1), "The backward VISA DO failed to retire");
  const auto setup = core.registers();
  check(setup.pc == entry + 3 && setup.pc_stack_pointer == 1 && setup.pc_stack[0] == entry + 3 &&
            setup.loop_address_depth == 1 && setup.loop_counter_depth == 1 &&
            setup.loop_address_stack[0] == (loop_condition | input.endpoint),
        "The backward VISA DO did not push its parcel addresses and termination");
  const auto saved = core.save();
  check(completed(core.run(2), 2, 2), "The deferred frame refused its mixed-width successor");
  const auto rewritten = core.state();
  const auto &state = rewritten.registers;
  check(state.pc == entry + 8 && state.pc_stack[0] == input.endpoint - 3 &&
            state.loop_address_stack[0] == setup.loop_address_stack[0] &&
            state.pe[0].data[0][8] == raw(compact_value),
        "The immediate PCSTK rewrite changed the endpoint or lost a parcel");
  const auto stopped = core.run(1);
  check(stopped.has_fault && stopped.progress.instructions == 0 &&
            stopped.fault.address == entry + 8 && core.registers() == state,
        "An unqualified transfer changed the deferred frame");
  core.restore(saved);
  check(completed(core.run_until(3), 2, 2) && core.state() == rewritten,
        "The deferred frame changed on exact-clock replay");
}

void check_deferred_setups(sharc::ExecutionMode mode, bool prepare) {
  for (const auto input : backward_loops) {
    auto test = deferred_program(input);
    if (prepare) {
      static_cast<void>(sharc::Core::lower(test.code, {.mode = mode, .callbacks = {}}));
    } else {
      deferred_installed(test, input, mode);
    }
  }
}

} // namespace

int main(int argc, char **argv) {
  return fixture::run_test([&] {
    const bool prepare = argc == 2 && std::string_view(argv[1]) == "--prepare-only";
    check(argc == 1 || prepare, "Expected optional --prepare-only");
    for (const auto mode : fixture::numeric_modes) {
      for (const auto input : conditions) {
        for (const auto complement : {false, true}) {
          for (const auto mixed : {false, true}) {
            auto test = program(input, complement, mixed);
            if (prepare) {
              static_cast<void>(sharc::Core::lower(test.code, {.mode = mode, .callbacks = {}}));
            } else {
              installed(test, input, complement, mixed, mode);
            }
          }
        }
      }
      check_deferred_setups(mode, prepare);
    }
  });
}
