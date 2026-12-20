// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <cstdint>
#include <iostream>
#include <sharc/core.hpp>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {
using fixture::check;
using fixture::completed;
using sharc::InstructionSet;

constexpr auto base = fixture::code_address;
constexpr auto main_pc = base + 2;
constexpr auto main_exit = base + 8;
constexpr auto classic_target = base + 0x48;
constexpr std::uint32_t handler_variant = 11;
constexpr std::uint32_t alternate_variant = 12;
constexpr std::uint32_t visa_vector_body = 0x121480;
constexpr std::uint32_t visa_target = 0x1214a0;
constexpr sharc::InterruptRequest irq2{.source = 8, .vector = base + 0x10};
constexpr sharc::InterruptRequest p6{.source = 17, .vector = base + 0x20};
constexpr std::uint32_t enable_irqs = 1U << 12;
constexpr std::uint32_t nesting = 1U << 11;
constexpr std::uint32_t enable_p6 = 1U << 10;
constexpr std::uint32_t in_service_p6 = 1U << 20;
constexpr std::uint32_t simd = 1U << 21;
constexpr std::uint32_t interrupt_tag = 1U << 25;
constexpr std::uint32_t az = 1U;
constexpr std::uint64_t unit = 1U << 8;
constexpr std::uint64_t nop = 0;
constexpr std::uint64_t small_nop = 1ULL << 32;
constexpr std::uint64_t db = 1ULL << 26;
constexpr std::uint64_t rti = 0x0b3e00000000;
constexpr std::uint64_t rts_lr = 0x0a3e01000000;

enum class Branch : std::uint8_t { direct, relative, computed, wide_computed };

struct Form {
  sharc::InterruptRequest source;
  Branch branch;
  bool visa;
  bool delayed;
  bool inverted;

  [[nodiscard]] std::uint32_t handler() const { return visa ? visa_vector_body : source.vector; }

  [[nodiscard]] std::uint32_t target() const { return visa ? visa_target : classic_target; }

  [[nodiscard]] std::uint32_t next() const {
    const auto full = visa ? 3U : 1U;
    return handler() + (branch == Branch::wide_computed ? 2U : full);
  }

  [[nodiscard]] bool saves_status() const { return source.source == irq2.source; }
};

std::uint64_t instruction(const Form &form) {
  constexpr std::uint64_t ci = 1ULL << 24;
  constexpr std::uint64_t flag0 = 0x001200000000;
  constexpr std::uint64_t complement = 1ULL << 37;
  constexpr std::uint64_t direct = 0x060000000000;
  constexpr std::uint64_t relative = 0x070000000000;
  constexpr std::uint64_t computed = 0x080000000000;
  constexpr std::uint64_t no_compute_prefix = 0x0000003f0000;
  constexpr std::uint64_t compute_mask = 0x7fffff;
  constexpr unsigned else_register = 5;
  constexpr std::uint64_t else_bit = 1ULL << 25;
  const auto flags = ci | flag0 | (form.inverted ? complement : 0U) | (form.delayed ? db : 0U);
  switch (form.branch) {
    case Branch::direct: return direct | flags | form.target();
    case Branch::relative: return relative | flags | (form.target() - form.handler());
    case Branch::computed:
      return computed | flags | else_bit |
             (fixture::add(else_register, else_register, 1) & compute_mask);
    case Branch::wide_computed: return computed | flags | no_compute_prefix;
  }
  throw std::logic_error("Unknown JUMP (CI) test form");
}

fixture::Program make_program(const Form &form) {
  constexpr std::uint64_t do_twice = 0x0c0002000007;
  const auto add_turn = fixture::add(0, 0, 1);
  fixture::Program program(std::array{do_twice, nop, nop, nop, nop, nop, nop, add_turn, nop});
  auto &variant = program.code.variants.front();
  variant.interrupt_vectors = {form.source};
  variant.entries.insert(variant.entries.end(), {main_exit, form.handler(), form.target()});

  const auto clear = instruction(form);
  const auto clear_slot = fixture::add(3, 3, 1);
  const auto return_slot = fixture::add(4, 4, 1);
  if (form.visa) {
    constexpr std::uint64_t enter_visa = 0x063e00000000 | visa_vector_body;
    program.add_span(form.source.vector, std::array{enter_visa});
    sharc::CodeSpan handler;
    const auto width = form.branch == Branch::wide_computed ? fixture::Width::wide_word
                                                            : fixture::Width::full_word;
    fixture::append(handler, clear, width);
    if (form.delayed) {
      fixture::append(handler, small_nop, fixture::Width::short_word);
      fixture::append(handler, clear_slot);
    }
    fixture::append(handler, rti);
    fixture::add_visa_code(program, form.handler(), handler.parcels);
    sharc::CodeSpan continued;
    fixture::append(continued, rts_lr | (form.delayed ? db : 0));
    if (form.delayed) {
      fixture::append(continued, small_nop, fixture::Width::short_word);
      fixture::append(continued, return_slot);
    }
    fixture::add_visa_code(program, form.target(), continued.parcels);
  } else if (form.delayed) {
    program.add_span(form.handler(), std::array{clear, nop, clear_slot, rti});
    program.add_span(form.target(), std::array{rts_lr | db, nop, return_slot});
  } else {
    program.add_span(form.handler(), std::array{clear, rti});
    program.add_span(form.target(), std::array{rts_lr});
  }
  return program;
}

fixture::Program separate_tail(const Form &form) {
  auto program = make_program(form);
  auto &entry = program.code.variants.front();
  check(entry.entries.back() == form.target() && entry.spans.back().address == form.target() &&
            entry.layout.regions.back().first == form.target(),
        "The CI target is no longer the final declared span");
  sharc::CodeVariant tail;
  tail.id = handler_variant;
  tail.entries.push_back(form.target());
  tail.spans.push_back(std::move(entry.spans.back()));
  tail.layout.regions.push_back(entry.layout.regions.back());
  entry.spans.pop_back();
  entry.layout.regions.pop_back();
  entry.entries.pop_back();
  entry.entries.push_back(main_pc);
  auto alternate = entry;
  alternate.id = alternate_variant;
  program.code.variants.push_back(std::move(tail));
  program.code.variants.push_back(std::move(alternate));
  program.code.transitions = {{.from_variant = fixture::Program::variant_id,
                               .address = form.target(),
                               .to_variants = {handler_variant}},
                              {.from_variant = handler_variant,
                               .address = main_pc,
                               .to_variants = {alternate_variant, fixture::Program::variant_id}}};
  return program;
}

void set_condition(sharc::Core &core, const Form &form, bool taken) {
  auto registers = core.registers();
  const bool high = taken != form.inverted;
  registers.flags = 2U | (high ? 1U : 0U);
  registers.flag_latches = high ? 0U : 1U;
  core.set_registers(registers);
}

void enter_handler(sharc::Core &core, const Form &form, bool taken) {
  core.latch_interrupt(form.source.source);
  core.interrupt(form.source);
  if (form.visa) {
    check(completed(core.run(1), 1, 4), "The vector did not reach the VISA handler");
  }
  set_condition(core, form, taken);
  auto registers = core.registers();
  check(registers.pc == form.handler() && registers.pc_stack_pointer != 0 &&
            (registers.pc_stack[registers.pc_stack_pointer - 1] & interrupt_tag) != 0,
        "The interrupt did not enter the CI packet with a tagged continuation");
  if (form.saves_status()) {
    registers.pe[0].astat = registers.pe[1].astat = 0;
    core.set_registers(registers);
  }
}

bool service_active(const sharc::Registers &registers, const Form &form) {
  return form.saves_status() ? registers.imaskp != 0 : (registers.lirptl & in_service_p6) != 0;
}

void run_clear(sharc::Core &core, const Form &form, bool taken) {
  const auto before = core.registers();
  const auto deadline = core.state().progress.base_cycles + 64;
  const auto stopped = core.run_until_before_io(deadline, sharc::OwnerIoPolicy::local_callbacks);
  check(stopped.before_owner_io && completed(stopped, 0, 0) && core.registers() == before,
        "The owner crossed CI before publishing the pending interrupt state");
  check(completed(core.run(1), 1, taken && !form.delayed ? 4 : 1),
        "CI changed the branch clock or refused a valid handler");
  const auto issued = core.registers();
  const auto saves = form.saves_status() && !taken;
  check(issued.pc == (taken && !form.delayed ? form.target() : form.next()) &&
            issued.pc_stack_pointer == before.pc_stack_pointer &&
            issued.pc_stack == before.pc_stack && service_active(issued, form) != taken &&
            issued.status_depth == static_cast<unsigned>(saves),
        "CI changed the wrong frame, branch destination or service state");
  if (taken && form.saves_status()) {
    check((issued.mode1 & nesting) != 0 && (issued.pe[0].astat & az) != 0 &&
              (issued.pe[1].astat & az) != 0,
          "CI did not restore both ASTAT values and MODE1");
  }
  constexpr unsigned else_register = 5;
  const auto computes = !taken && form.branch == Branch::computed;
  const auto lanes = (before.mode1 & simd) != 0 ? 2U : 1U;
  for (unsigned lane = 0; lane < lanes; ++lane) {
    const auto previous = before.pe[lane].data[0][else_register];
    const auto change = computes ? (lane + 1) * unit : 0U;
    check(issued.pe[lane].data[0][else_register] == previous + change,
          "The computed CI changed the wrong ELSE lane");
  }
  if (form.delayed) {
    check(completed(core.run(2), 2, taken ? 3 : 2) &&
              core.registers().pe[0].data[0][3] == before.pe[0].data[0][3] + unit,
          "CI did not retire its two slot packets");
  }
}

void return_from_reduced_frame(sharc::Core &core, const Form &form) {
  const auto pending = core.save();
  const auto slots = form.delayed ? 2U : 0U;
  check(completed(core.run(1 + slots), 1 + slots, 4) && core.registers().pc == main_pc &&
            core.state().instruction_set == InstructionSet::isa &&
            core.registers().status_depth == 0 && core.registers().pc_stack_pointer == 1 &&
            core.registers().loop_address_depth == 1,
        "RTS (LR) lost the reduced interrupt's original return or loop");
  const auto returned = core.state();
  core.restore(pending);
  check(completed(core.run(1), 1, form.delayed ? 1 : 4),
        "The reduced RTS did not resume through its original instruction");
  if (form.delayed) {
    const auto delayed = core.save();
    check(completed(core.run(2), 2, 3) && core.state() == returned,
          "The delayed reduced return lost its hidden continuation");
    core.restore(delayed);
    check(completed(core.run(2), 2, 3) && core.state() == returned,
          "The delayed reduced return changed on snapshot replay");
  }
  check(core.state() == returned, "The reduced interrupt return changed after restore");
}

void reject_clear_without_interrupt(sharc::Core &core, const Form &form, std::uint32_t context) {
  core.reset(form.handler(), form.visa ? InstructionSet::visa : InstructionSet::isa);
  auto registers = core.registers();
  registers.mode1 = context;
  core.set_registers(registers);
  set_condition(core, form, true);
  const auto before = core.registers();
  const auto result = core.run(1);
  check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
            result.fault.address == form.handler() && result.progress == sharc::Progress{} &&
            core.registers() == before,
        "The taken CI changed core state without an active interrupt frame");
}

void exercise_self_nesting(sharc::Core &core, const Form &form, unsigned reduced_depth) {
  check(core.interrupt_ready(form.source), "CI did not release the original IRQ source");
  enter_handler(core, form, false);
  run_clear(core, form, false);
  check(completed(core.run(1), 1, 4) && core.registers().pc == form.target() &&
            core.registers().pc_stack_pointer == reduced_depth &&
            core.registers().status_depth == 0,
        "The same-source interrupt damaged the earlier reduced frame");
}

sharc::Registers initial_registers(const Form &form, std::uint32_t context) {
  sharc::Registers initial;
  initial.pc = base;
  initial.mode1 = context | enable_irqs | nesting;
  initial.imask = 1U << irq2.source;
  initial.lirptl = enable_p6;
  initial.mmask = nesting;
  initial.pe[0].astat = az;
  initial.pe[1].astat = az;
  initial.pe[0].data[0][1] = unit;
  initial.pe[1].data[0][1] = 2 * unit;
  initial.dag[0][8].index = form.target() - 2;
  initial.dag[0][8].modifier = 2;
  return initial;
}

void verify_installed(fixture::Program &program,
                      const sharc::NativeImage &native,
                      const Form &form,
                      sharc::ExecutionMode mode,
                      std::uint32_t context) {
  sharc::Core core(program.memory(), mode);
  auto initial = initial_registers(form, context);
  fixture::install(core, native, initial);
  reject_clear_without_interrupt(core, form, context);
  core.reset(base);
  core.set_registers(initial);
  check(completed(core.run(2), 2, 2) && core.registers().pc == main_pc,
        "The interrupted program did not open the expected counted loop");
  enter_handler(core, form, true);
  if (form.delayed && form.saves_status()) {
    const auto saved = core.save();
    const auto before = core.registers();
    const auto result = core.run(1);
    check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
              result.fault.address == form.handler() && result.progress == sharc::Progress{} &&
              core.registers() == before,
          "A delayed CI exited an automatically saved status frame");
    core.restore(saved);
    set_condition(core, form, false);
    run_clear(core, form, false);
    check(completed(core.run(1), 1, 4) && core.registers().pc == main_pc &&
              core.registers().status_depth == 0 && core.registers().loop_address_depth == 1,
          "An untaken CI disturbed the subsequent ordinary RTI and counted loop");
    return;
  }
  const auto entered = core.save();
  run_clear(core, form, true);
  check(core.registers().pc == form.target(), "CI missed the converted subroutine");
  if (!form.visa) { exercise_self_nesting(core, form, 2); }
  return_from_reduced_frame(core, form);

  constexpr auto remaining = 13U;
  check(completed(core.run(remaining), remaining, remaining) && core.registers().pc == main_exit &&
            core.registers().loop_address_depth == 0 &&
            core.registers().pe[0].data[0][0] == 2 * unit,
        "The reduced return missed or repeated a counted loop turn");
  core.restore(entered);
  run_clear(core, form, true);
  return_from_reduced_frame(core, form);

  // Qualify VISA self-nesting with no live counted loop. The counted-loop
  // check above qualifies the change back to the interrupted Classic stream.
  if (form.visa) {
    core.reset(main_exit);
    initial.pc = main_exit;
    core.set_registers(initial);
    enter_handler(core, form, true);
    run_clear(core, form, true);
    exercise_self_nesting(core, form, 1);
    const auto slots = form.delayed ? 2U : 0U;
    check(completed(core.run(1 + slots), 1 + slots, 4) && core.registers().pc == main_exit &&
              core.state().instruction_set == InstructionSet::isa &&
              core.registers().pc_stack_pointer == 0,
          "The nested VISA CI lost the original Classic continuation");
  }
}

void finish_across_variants(sharc::Core &core, const sharc::NativeImage &native) {
  check(core.run(1).execution == sharc::ExecutionState::code_transfer,
        "The restored loop executed before the interrupted variant was installed");
  const auto before = core.state();
  try {
    (void)core.install(native, alternate_variant);
    throw std::runtime_error("The reduced return was bound to an alternate variant");
  } catch (const sharc::PreparationError &error) {
    check(error.fault().reason == sharc::FaultReason::invalid_image && core.state() == before,
          "The alternate variant changed the pending transfer state");
  }
  (void)core.install(native, fixture::Program::variant_id);
  constexpr auto remaining = 13U;
  check(completed(core.run(remaining), remaining, remaining) && core.registers().pc == main_exit &&
            core.registers().loop_address_depth == 0 &&
            core.registers().pe[0].data[0][0] == 2 * unit,
        "The restored variant lost the exact counted-loop continuation");
}

void verify_crossing(const Form &form, bool preparation) {
  auto program = separate_tail(form);
  for (const auto mode : fixture::numeric_modes) {
    const sharc::CompileOptions opts{.mode = mode, .callbacks = {}, .mode1_context = 0};
    if (preparation) {
      (void)sharc::Core::lower(program.code, opts);
      continue;
    }
    const auto native = sharc::Core::compile(program.code, opts);
    sharc::Core core(program.memory(), mode);
    fixture::install(core, native, initial_registers(form, 0));
    check(completed(core.run(2), 2, 2) && core.registers().pc == main_pc,
          "The transfer fixture did not enter the interrupted loop");
    enter_handler(core, form, true);
    auto outbound = core.run(1);
    if (form.delayed) {
      const auto registers = core.registers();
      check(completed(outbound, 1, 1) && !service_active(registers, form) &&
                registers.status_depth == 0,
            "The delayed CI did not release the source before the slots");
      outbound = core.run(2);
    }
    check(completed(outbound, form.delayed ? 2 : 1, form.delayed ? 3 : 4) &&
              outbound.execution == sharc::ExecutionState::code_transfer &&
              core.registers().pc == form.target() && !service_active(core.registers(), form) &&
              core.registers().status_depth == 0,
          "CI did not publish the released frame before the transfer");
    (void)core.install(native, handler_variant);
    const auto packets = form.delayed ? 3U : 1U;
    const auto incoming = core.run(packets);
    check(completed(incoming, packets, 4) &&
              incoming.execution == sharc::ExecutionState::code_transfer &&
              core.registers().pc == main_pc && core.registers().loop_address_depth == 1 &&
              core.state().instruction_set == InstructionSet::isa,
          "RTS (LR) did not restore its original variant or loop frame");
    const auto ready = core.save();
    finish_across_variants(core, native);
    sharc::Core restored(program.memory(), mode);
    restored.restore(ready);
    finish_across_variants(restored, native);
    check(restored.state() == core.state(), "Restored code transfer altered the loop outcome");
  }
}

void verify(const Form &form, bool preparation) {
  auto program = make_program(form);
  for (auto mode : fixture::numeric_modes) {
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
    const bool preparation = argc == 2 && std::string_view(argv[1]) == "--prepare-only";
    check(preparation || argc == 1, "Expected --prepare-only or no arguments");
    for (const auto source : {irq2, p6}) {
      for (const bool delayed : {false, true}) {
        for (const bool inverted : {false, true}) {
          const auto check_form = [&](Branch branch, bool visa) {
            verify({.source = source,
                    .branch = branch,
                    .visa = visa,
                    .delayed = delayed,
                    .inverted = inverted},
                   preparation);
          };
          check_form(Branch::direct, false);
          check_form(Branch::relative, true);
          check_form(Branch::computed, false);
          check_form(Branch::computed, true);
          check_form(Branch::wide_computed, true);
        }
      }
    }
    for (const bool delayed : {false, true}) {
      const auto source = delayed ? p6 : irq2;
      verify_crossing({.source = source,
                       .branch = Branch::direct,
                       .visa = false,
                       .delayed = delayed,
                       .inverted = false},
                      preparation);
      verify_crossing({.source = source,
                       .branch = Branch::computed,
                       .visa = false,
                       .delayed = delayed,
                       .inverted = false},
                      preparation);
      verify_crossing({.source = source,
                       .branch = Branch::relative,
                       .visa = true,
                       .delayed = delayed,
                       .inverted = false},
                      preparation);
    }
    std::cout << "Interrupt clear " << (preparation ? "prepared" : "verified") << '\n';
  });
}
