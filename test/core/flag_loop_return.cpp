// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <cstdint>
#include <iostream>
#include <sharc/core.hpp>
#include <string_view>
#include <vector>

namespace {
using fixture::check;
using fixture::completed;

constexpr auto entry = fixture::code_address;
constexpr auto continuation = entry + 3;
constexpr auto loop_exit = entry + 6;
constexpr auto classic_callee = entry + 16;
constexpr std::uint32_t visa_callee = 0x120d20;
constexpr std::uint32_t call_tag = 1U << 24;
constexpr std::uint32_t termination_tag = 1U << 25;
constexpr std::uint32_t simd = 1U << 21;
constexpr std::uint32_t pin_sample = 1U << 2;
constexpr std::uint32_t pin_output = 1U << 3;
constexpr std::uint64_t raw_one = 1U << 8;
constexpr unsigned int result_register = 5;
constexpr unsigned int slot_register = 6;
constexpr std::uint64_t nop = 0;

enum class Compute : std::uint8_t { none, parallel, otherwise };
enum class Encoding : std::uint8_t { classic, visa, compact };

struct Form {
  Encoding encoding;
  Compute compute;
  bool delay;
  bool inverted;

  [[nodiscard]] bool classic() const { return encoding == Encoding::classic; }

  [[nodiscard]] std::uint32_t callee() const { return classic() ? classic_callee : visa_callee; }

  [[nodiscard]] std::uint32_t next() const {
    return callee() + (encoding == Encoding::visa ? 3U : 1U);
  }
};

std::uint64_t return_word(const Form &form) {
  constexpr std::uint64_t flag1 = 0x001400000000;
  constexpr std::uint64_t complement = 1ULL << 37;
  constexpr std::uint64_t full_lr = 0x0a0001000000;
  constexpr std::uint64_t compact_lr = 0x0a8100000000;
  constexpr std::uint64_t full_delay = 1ULL << 26;
  constexpr std::uint64_t compact_delay = 1ULL << 38;
  constexpr std::uint64_t else_bit = 1ULL << 25;
  constexpr std::uint64_t compute_mask = 0x7fffff;
  const auto predicate = flag1 | (form.inverted ? complement : 0U);
  if (form.encoding == Encoding::compact) {
    return compact_lr | predicate | (form.delay ? compact_delay : 0U);
  }
  const auto add = fixture::add(result_register, result_register, 1) & compute_mask;
  return full_lr | predicate | (form.delay ? full_delay : 0U) |
         (form.compute == Compute::otherwise ? else_bit : 0U) |
         (form.compute != Compute::none ? add : 0U);
}

fixture::Program make_program(const Form &form) {
  constexpr std::uint64_t do_twice = 0x0c0002000005;
  constexpr std::uint64_t call = 0x06be00000000;
  constexpr std::uint64_t unconditional_lr = 0x0a3e01000000;
  constexpr std::uint64_t compact_nop = 1ULL << 32;
  constexpr auto add_slot = fixture::add(slot_register, slot_register, 1);
  fixture::Program program(
      std::array{do_twice, nop, call | form.callee(), nop, nop, fixture::add(0, 0, 1), nop});
  auto &variant = program.code.variants.front();
  variant.entries.push_back(form.callee());
  variant.owner_boundaries.push_back(form.callee());
  const auto branch = return_word(form);
  if (form.classic()) {
    std::vector instructions{branch};
    if (form.delay) { instructions.insert(instructions.end(), {nop, add_slot}); }
    instructions.push_back(unconditional_lr);
    program.add_span(form.callee(), instructions);
  } else {
    sharc::CodeSpan instructions;
    const auto width =
        form.encoding == Encoding::compact ? fixture::Width::short_word : fixture::Width::full_word;
    fixture::append(instructions, branch, width);
    if (form.delay) {
      fixture::append(instructions, compact_nop, fixture::Width::short_word);
      fixture::append(instructions, add_slot);
    }
    fixture::append(instructions, unconditional_lr);
    fixture::add_visa_code(program, form.callee(), instructions.parcels);
  }
  return program;
}

void sample_pin(sharc::Core &core, const Form &form, bool taken) {
  auto registers = core.registers();
  const bool high = taken != form.inverted;
  registers.flags = pin_output | (high ? pin_sample : 0U);
  registers.flag_latches = high ? 0U : pin_sample;
  core.set_registers(registers);
}

void check_arithmetic(const sharc::Core &core,
                      const sharc::Registers &old,
                      const Form &form,
                      bool taken) {
  const auto dual = (old.mode1 & simd) != 0;
  const bool compute = (form.compute == Compute::otherwise && !taken) ||
                       (form.compute == Compute::parallel && (!dual || taken));
  const auto actual = core.registers();
  for (unsigned lane = 0; lane < actual.pe.size(); ++lane) {
    const auto before = old.pe[lane].data[0][result_register];
    const auto delta = compute && (lane == 0 || dual) ? (lane + 1) * raw_one : 0U;
    check(actual.pe[lane].data[0][result_register] == before + delta,
          "RTS selected the wrong FLAG predicate for its parallel arithmetic");
  }
}

void consume_return(sharc::Core &core, const Form &form, bool taken) {
  const auto old = core.registers();
  const auto cycles = taken && !form.delay ? 4U : 1U;
  const auto bound = core.state().progress.base_cycles + 1;
  check(completed(core.run_until(bound), 1, cycles), "RTS changed its issue or refill clock");
  const auto after = core.registers();
  check(after.pc == (taken && !form.delay ? continuation : form.next()) &&
            after.pc_stack_pointer == old.pc_stack_pointer - static_cast<unsigned>(taken) &&
            after.loop_counter_depth == old.loop_counter_depth,
        "RTS selected the wrong return or popped the wrong loop or PC frame");
  check_arithmetic(core, old, form, taken);
  if (form.delay) {
    const auto after_first_slot = form.next() + 1;
    check(completed(core.run(1), 1, 1) && core.registers().pc == after_first_slot,
          "The FLAG-controlled return moved its second delay slot");
    const auto between = core.save();
    check(completed(core.run(1), 1, taken ? 2 : 1) &&
              core.registers().pe[0].data[0][slot_register] ==
                  old.pe[0].data[0][slot_register] + raw_one,
          "The FLAG-controlled return lost the second slot or its refill");
    const auto retired = core.state();
    core.restore(between);
    check(completed(core.run(1), 1, taken ? 2 : 1) && core.state() == retired,
          "The second slot changed after restoring the return continuation");
  }
  if (!taken) {
    check(completed(core.run(1), 1, 4), "The ordinary LR fallback could not resume the loop");
  }
  check(core.registers().pc == continuation &&
            core.state().instruction_set == sharc::InstructionSet::isa,
        "The return lost the Classic loop continuation or its original instruction set");
}

void verify_installed(fixture::Program &program,
                      const sharc::NativeImage &native,
                      const Form &form,
                      sharc::ExecutionMode mode,
                      std::uint32_t context) {
  sharc::Core core(program.memory(), mode);
  sharc::Registers initial;
  initial.pc = entry;
  initial.mode1 = context;
  initial.pe[0].data[0][1] = raw_one;
  initial.pe[1].data[0][1] = 2 * raw_one;
  fixture::install(core, native, initial);
  sample_pin(core, form, false);
  constexpr std::uint64_t deadline = 64;
  const auto grant = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(grant.before_owner_io && completed(grant, 3, 6) && grant.last_instruction_start == 2 &&
            core.registers().pc == form.callee() &&
            core.registers().pc_stack[1] == (call_tag | continuation),
        "The owner did not stop at the first call with the pending hardware loop");
  const auto at_return = core.save();
  for (const bool taken : {false, true}) {
    core.restore(at_return);
    sample_pin(core, form, taken);
    consume_return(core, form, taken);
    check(core.registers().loop_counter_stack[0] == 1 && core.registers().loop_address_depth == 1,
          "The first return double-counted the hardware loop");
    check(core.run(5).progress.instructions == 5 && core.registers().pc == form.callee() &&
              core.registers().pc_stack[0] == (termination_tag | call_tag | continuation),
          "The second call did not carry the Classic loop termination tag");
    sample_pin(core, form, true);
    consume_return(core, form, true);
    check(completed(core.run(3), 3, 3) && core.registers().pc == loop_exit &&
              core.registers().pc_stack_pointer == 0 && core.registers().loop_address_depth == 0 &&
              core.registers().loop_counter_depth == 0 &&
              core.registers().pe[0].data[0][0] == 2 * raw_one,
          "The tagged return lost or repeated a loop turn");
  }
}

void verify(const Form &form, bool preparation) {
  auto program = make_program(form);
  for (const auto mode : fixture::numeric_modes) {
    for (const auto context : {0U, simd}) {
      const sharc::CompileOptions options{
          .mode = mode, .callbacks = {}, .mode1_context = context, .owner_io_boundaries = true};
      if (preparation) {
        (void)sharc::Core::lower(program.code, options);
      } else {
        const auto native = sharc::Core::compile(program.code, options);
        verify_installed(program, native, form, mode, context);
      }
    }
  }
}
}

int main(int argc, char **argv) {
  return fixture::run_test([&] {
    const bool preparation = argc == 2 && std::string_view{argv[1]} == "--prepare-only";
    check(preparation || argc == 1, "Expected --prepare-only or no arguments");
    for (const bool inverted : {false, true}) {
      for (const bool delay : {false, true}) {
        for (const auto compute : {Compute::parallel, Compute::otherwise}) {
          verify({.encoding = Encoding::classic,
                  .compute = compute,
                  .delay = delay,
                  .inverted = inverted},
                 preparation);
          verify({.encoding = Encoding::visa,
                  .compute = compute,
                  .delay = delay,
                  .inverted = inverted},
                 preparation);
        }
        verify({.encoding = Encoding::compact,
                .compute = Compute::none,
                .delay = delay,
                .inverted = inverted},
               preparation);
      }
    }
    std::cout << "FLAG loop return " << (preparation ? "prepared" : "verified") << '\n';
  });
}
