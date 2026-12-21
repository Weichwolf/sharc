// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <sharc/core.hpp>

namespace {
using fixture::check;
using fixture::completed;

constexpr std::uint64_t nop = 0;
constexpr std::uint64_t idle = 0x008000000000;
constexpr std::uint64_t rti = 0x0b3e00000000;
constexpr std::uint64_t enable = 0x140400000020;  // BIT SET MODE2 TIMEN.
constexpr std::uint64_t disable = 0x142400000020; // BIT CLR MODE2 TIMEN.
constexpr unsigned period_register = 0x6e;
constexpr unsigned count_register = 0x6f;
constexpr std::uint32_t high_mask = 1U << 4;
constexpr std::uint32_t low_mask = 1U << 22;
constexpr std::uint32_t interrupt_enable = 1U << 12;
constexpr sharc::InterruptRequest high{.source = 4, .vector = 0x8c010};
constexpr sharc::InterruptRequest low{.source = 32, .vector = 0x8c080};

void programmed_timer(sharc::ExecutionMode mode) {
  constexpr std::uint64_t read_count = 0x76ff81800000; // R3 = TCOUNT.
  constexpr std::uint64_t readback = 0x200;
  constexpr unsigned period = 5;
  constexpr unsigned pulse_width = 8;
  constexpr std::uint32_t visa = 0x120400;
  constexpr std::array words{fixture::immediate(period_register, period),
                             fixture::immediate(count_register, 2),
                             enable,
                             nop,
                             read_count,
                             fixture::immediate(count_register, 1),
                             nop,
                             nop,
                             disable,
                             nop,
                             nop};
  fixture::Program program(words);
  sharc::CodeSpan parcel_code;
  for (auto word : words) { fixture::append(parcel_code, word); }
  fixture::add_visa_code(program, visa, parcel_code.parcels);
  program.code.variants.front().entries.push_back(visa);
  const auto native = fixture::compile(program.code, mode);
  for (auto set : {sharc::InstructionSet::isa, sharc::InstructionSet::visa}) {
    const auto entry = set == sharc::InstructionSet::isa ? fixture::code_address : visa;
    sharc::Core core(program.memory(), mode);
    (void)core.install(native, fixture::Program::variant_id);
    core.reset(entry, set);
    check(completed(core.run(3), 3, 3) && core.registers().tcount == 2 &&
              core.timer_expiry_in() == 3,
          "TIMEN changed the counter before the two-clock enable effect");
    const auto enable_pending = core.save();
    check(completed(core.run_until(5), 2, 2) && core.registers().tcount == 1 &&
              core.registers().pe[0].data[0][3] == readback,
          "TCOUNT on the enable edge did not read its previous value");
    check(completed(core.run(1), 1, 1) && core.registers().tcount == 1 &&
              core.registers().irptl == 0 && !core.timer_output_clocks(),
          "Explicit same-value TCOUNT write failed to suppress expiry");
    const auto expired = core.run(16);
    check(completed(expired, 1, 1) && expired.execution == sharc::ExecutionState::yielded &&
              core.registers().tcount == 0 && core.registers().irptl == (high_mask | low_mask) &&
              core.timer_output_clocks() == pulse_width,
          "TCOUNT expiry did not stop before reload and latch both sources");
    const auto after_expiry = core.state();
    core.restore(enable_pending);
    check(!core.timer_output_clocks(), "A pending TIMEN snapshot gained an output pulse");
    check(completed(core.run(16), 4, 4) && core.state() == after_expiry &&
              core.timer_output_clocks() == pulse_width,
          "Restored TIMEN latency or TCOUNT retirement changed");
    check(completed(core.run(1), 1, 1) && core.registers().tcount == period &&
              core.timer_output_clocks() == pulse_width - 1,
          "TCOUNT did not reload on the clock following expiry");
    check(completed(core.run(3), 3, 3) && core.registers().tcount == period - 1 &&
              !core.timer_expiry_in() && core.timer_output_clocks() == pulse_width - 4,
          "Timer did not stop at the one-clock disable boundary");
    core.reset(entry, set);
    check(core.registers().tcount == period - 1 && core.registers().tperiod == period &&
              !core.timer_expiry_in() && core.registers().irptl == 0 && !core.timer_output_clocks(),
          "Reset did not stop the timer and retain its count and period registers");
  }
}

void idle_interrupts(sharc::ExecutionMode mode) {
  constexpr unsigned period = 29;
  constexpr unsigned first_count = 7;
  constexpr std::array words{fixture::immediate(period_register, period),
                             fixture::immediate(count_register, first_count),
                             enable,
                             nop,
                             idle,
                             nop};
  fixture::Program program(words);
  program.add_span(high.vector, std::array{rti});
  program.add_span(low.vector, std::array{rti});
  program.code.variants.front().interrupt_vectors = {high, low};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(fixture::code_address);
  auto initial = core.registers();
  initial.mode1 = interrupt_enable;
  initial.imask |= high_mask | low_mask;
  core.set_registers(initial);

  const auto slept = core.run(16);
  check(completed(slept, 5, 5) && slept.execution == sharc::ExecutionState::sleeping &&
            core.timer_expiry_in() == first_count - 1,
        "IDLE did not retain an active timer after retirement");
  const auto sleeping = core.save();
  const auto idle_progress = core.state().progress;
  core.clock_core_timer(first_count - 2);
  check(core.timer_expiry_in() == 1 && !core.interrupt_latched(high.source) &&
            core.state().progress == idle_progress,
        "Owner idle clocks changed nominal progress or expired the timer early");
  core.clock_core_timer(1);
  check(core.interrupt_latched(high.source) && core.interrupt_latched(low.source) &&
            core.interrupt_ready(high),
        "Timer expiry did not make its high-priority vector available from IDLE");
  core.interrupt(high);
  check(!core.interrupt_latched(high.source) && core.interrupt_latched(low.source) &&
            !core.interrupt_ready(low) && core.registers().tcount == period - 3,
        "High-priority entry lost the low latch or the timer's refill clocks");
  check(completed(core.run(1), 1, 4) && core.interrupt_ready(low),
        "High-priority RTI did not restore the interrupted continuation and low eligibility");
  core.interrupt(low);
  check(completed(core.run(1), 1, 4) && core.registers().irptl == 0 && core.registers().imaskp == 0,
        "Low-priority RTI did not clear the remaining timer event");
  core.restore(sleeping);
  core.clock_core_timer(first_count - 1);
  check(core.interrupt_latched(high.source) && core.interrupt_latched(low.source) &&
            core.state().progress == idle_progress,
        "Clocking a restored IDLE image did not reproduce both expiry latches");
}

void bulk_output_pulse(sharc::ExecutionMode mode) {
  constexpr auto start_count = 3U;
  constexpr auto period = 11U;
  constexpr auto repetition = 1'000U;
  constexpr auto since_expiry = 5U;
  constexpr auto pulse_width = 8U;
  constexpr auto timer_enable = 1U << 5;
  constexpr std::array words{idle, nop};
  fixture::Program program(words);
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(fixture::code_address);
  check(completed(core.run(1), 1, 1), "The pulse fixture did not enter IDLE");
  auto initial = core.registers();
  initial.mode2 |= timer_enable;
  initial.tperiod = period;
  initial.tcount = start_count;
  core.set_registers(initial);

  constexpr auto repeated_clocks = (period + 1) * repetition;
  core.clock_core_timer(start_count + repeated_clocks + since_expiry);
  check(core.timer_output_clocks() == pulse_width - since_expiry &&
            core.registers().tcount == period - (since_expiry - 1),
        "A bulk interval did not leave the output at the most recent expiry phase");
  const auto pulse = core.save();
  auto stopped = core.registers();
  stopped.mode2 &= ~timer_enable;
  core.set_registers(stopped);
  core.clock_core_timer(pulse_width - since_expiry - 1);
  check(core.timer_output_clocks() == 1 && core.registers().tcount == stopped.tcount,
        "Disabled timer lost a pending output pulse or still decremented");
  core.clock_core_timer(1);
  check(!core.timer_output_clocks() && core.registers().tcount == stopped.tcount,
        "Disabled timer output did not fall on the nominal pulse boundary");

  core.restore(pulse);
  core.clock_core_timer(pulse_width - since_expiry);
  check(!core.timer_output_clocks() && core.registers().tcount == period - (pulse_width - 1),
        "A restored pulse did not reproduce its output level and countdown");
}

void delayed_timer_interrupt(sharc::ExecutionMode mode) {
  constexpr auto target = fixture::code_address + 4;
  constexpr std::uint64_t jump = 0x063e04000000 | target; // JUMP target (DB).
  constexpr std::array words{jump, nop, nop, nop, nop};
  constexpr std::uint32_t timer_enable = 1U << 5;
  constexpr auto longest_period = std::numeric_limits<std::uint32_t>::max();
  fixture::Program program(words);
  program.add_span(high.vector, std::array{rti});
  program.code.variants.front().interrupt_vectors = {high};
  const auto native = fixture::compile(program.code, mode);
  sharc::Core core(program.memory(), mode);
  (void)core.install(native, fixture::Program::variant_id);
  core.reset(fixture::code_address);
  auto initial = core.registers();
  initial.mode1 = interrupt_enable;
  initial.mode2 |= timer_enable;
  initial.imask |= high_mask;
  initial.tcount = 1;
  initial.tperiod = longest_period;
  core.set_registers(initial);
  const auto expiry = core.run(16);
  check(completed(expiry, 1, 1) && expiry.execution == sharc::ExecutionState::yielded &&
            core.interrupt_latched(high.source) && !core.interrupt_ready(high),
        "Timer expiry did not preserve the first delayed branch boundary");
  const auto pending = core.save();
  const auto delayed = core.run(16);
  check(delayed.progress.instructions == 2 && !delayed.has_fault &&
            delayed.execution == sharc::ExecutionState::yielded && core.registers().pc == target &&
            core.interrupt_ready(high),
        "Pending timer interrupt crossed an eligible delayed redirect without an owner return");

  core.restore(pending);
  constexpr auto full_period = std::uint64_t{longest_period} + 1;
  check(core.timer_expiry_in() == full_period,
        "Maximum TPERIOD did not yield a full 32-bit interval plus reload");
  core.clock_core_timer(full_period - 1);
  check(core.registers().tcount == 1 && core.timer_expiry_in() == 1,
        "Bulk timer clocks wrapped before the maximum period expired");
  core.clock_core_timer(1);
  check(core.registers().tcount == 0 && core.timer_expiry_in() == full_period,
        "Bulk timer clocks missed the maximum-period expiry");
}
}

int main() {
  return fixture::run_test([] {
    for (const auto mode : fixture::numeric_modes) {
      programmed_timer(mode);
      idle_interrupts(mode);
      delayed_timer_interrupt(mode);
      bulk_output_pulse(mode);
    }
  });
}
