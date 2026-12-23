// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"

#include <array>
#include <cstdint>
#include <sharc/core.hpp>
#include <sharc/memory.hpp>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

using fixture::check;
using fixture::completed;
constexpr std::uint64_t pop = 0x170400000000;
constexpr std::uint64_t push = 0x170800000000;
constexpr std::uint64_t pop_and_flush = 0x170600000000;
constexpr std::uint64_t push_and_flush = 0x170a00000000;
constexpr std::uint64_t pop_pc_and_status = 0x171400000000;
constexpr std::uint64_t pop_pc_status_flush = 0x171600000000;
constexpr std::uint64_t push_pc_and_status = 0x172800000000;
constexpr std::uint64_t push_pc_status_flush = 0x172a00000000;
constexpr std::uint64_t push_all = 0x17a800000000;
constexpr std::uint64_t push_all_flush = 0x17aa00000000;
constexpr std::uint64_t push_pc_loop = 0x178800000000;
constexpr std::uint64_t pop_pc_loop = 0x174400000000;
constexpr std::uint64_t push_loop_status = 0x17a000000000;
constexpr std::uint64_t pop_loop_status = 0x175000000000;
constexpr std::uint64_t push_loop_status_flush = 0x17a200000000;
constexpr std::uint64_t pop_loop_status_flush = 0x175200000000;
constexpr std::uint64_t nop = 0;
constexpr std::uint64_t read_pcstk = 0x767e00000000; // R0 = PCSTK.
constexpr std::uint32_t internal = 0x88000;
constexpr std::uint32_t external_visa = 0x240000;
constexpr std::uint32_t cache_cell = 0x94000;
constexpr std::uint64_t pm_load = 0x120000000000 | cache_cell;
constexpr std::uint32_t pc_empty = 1U << 22;
constexpr std::uint32_t pc_full = 1U << 21;
constexpr std::uint32_t call_tag = 1U << 24;
constexpr std::uint32_t untouched_sticky = 1U << 12;
constexpr std::uint32_t status_empty = 1U << 24;
constexpr std::uint32_t sticky_mask = pc_empty | pc_full | untouched_sticky;
constexpr std::uint8_t full = sharc::Registers::pc_stack_capacity;
constexpr unsigned push_entry_offset = 17;
constexpr unsigned paired_push_offset = 21;
constexpr unsigned push_flush_offset = 25;
constexpr unsigned paired_push_flush_offset = 29;
constexpr unsigned all_push_offset = 34;
constexpr unsigned all_push_flush_offset = 38;
constexpr unsigned pc_loop_push_offset = 43;
constexpr unsigned loop_status_offset = 47;
constexpr unsigned loop_status_flush_offset = 51;
constexpr sharc::InterruptRequest irq{.source = 4, .vector = 0x8c010};
constexpr std::uint32_t enable_interrupts = 1U << 12;
constexpr std::uint32_t saturating_alu = 1U << 13;
constexpr std::uint32_t mask_irq = 1U << 4;

struct Entry {
  std::uint32_t pc;
  sharc::InstructionSet set;
  unsigned width;
};

constexpr Entry classic{.pc = internal, .set = sharc::InstructionSet::isa, .width = 1};
constexpr Entry visa{.pc = external_visa, .set = sharc::InstructionSet::visa, .width = 3};

fixture::Program program() {
  constexpr std::array words{pop,
                             read_pcstk,
                             pop,
                             nop,
                             pm_load,
                             pop_and_flush,
                             nop,
                             nop,
                             pm_load,
                             pop_pc_and_status,
                             read_pcstk,
                             nop,
                             pm_load,
                             pop_pc_status_flush,
                             nop,
                             nop,
                             nop,
                             push,
                             read_pcstk,
                             pop,
                             nop,
                             push_pc_and_status,
                             read_pcstk,
                             pop_pc_and_status,
                             nop,
                             pm_load,
                             push_and_flush,
                             nop,
                             nop,
                             pm_load,
                             push_pc_status_flush,
                             read_pcstk,
                             pop_pc_and_status,
                             nop,
                             push_all,
                             read_pcstk,
                             nop,
                             nop,
                             pm_load,
                             push_all_flush,
                             read_pcstk,
                             nop,
                             nop,
                             push_pc_loop,
                             read_pcstk,
                             pop_pc_loop,
                             nop,
                             push_loop_status,
                             read_pcstk,
                             pop_loop_status,
                             nop,
                             pm_load,
                             push_loop_status_flush,
                             read_pcstk,
                             pm_load,
                             pop_loop_status_flush,
                             nop};
  fixture::Program result(words, internal);
  result.add_span(irq.vector, std::array{pop, nop});
  sharc::CodeSpan span;
  for (const auto word : words) { fixture::append(span, word); }
  fixture::add_visa_code(result, external_visa, span.parcels);
  auto &variant = result.code.variants.front();
  variant.interrupt_vectors = {irq};
  variant.entries.insert(variant.entries.end(),
                         {internal + 4,
                          internal + 9,
                          internal + 12,
                          internal + push_entry_offset,
                          internal + paired_push_offset,
                          internal + push_flush_offset,
                          internal + paired_push_flush_offset,
                          internal + all_push_offset,
                          internal + all_push_flush_offset,
                          internal + pc_loop_push_offset,
                          internal + loop_status_offset,
                          internal + loop_status_flush_offset,
                          external_visa,
                          external_visa + (4 * visa.width),
                          external_visa + (9 * visa.width),
                          external_visa + (12 * visa.width),
                          external_visa + (push_entry_offset * visa.width),
                          external_visa + (paired_push_offset * visa.width),
                          external_visa + (push_flush_offset * visa.width),
                          external_visa + (paired_push_flush_offset * visa.width),
                          external_visa + (all_push_offset * visa.width),
                          external_visa + (all_push_flush_offset * visa.width),
                          external_visa + (pc_loop_push_offset * visa.width),
                          external_visa + (loop_status_offset * visa.width),
                          external_visa + (loop_status_flush_offset * visa.width)});
  variant.layout.regions.push_back({.space = sharc::MemorySpace::program,
                                    .first = cache_cell,
                                    .count = 1,
                                    .storage_id = fixture::Program::storage_id,
                                    .byte_stride = fixture::Program::word_bytes,
                                    .writable = false,
                                    .initialized = true});
  return result;
}

sharc::Registers initialize(sharc::Core &core, Entry entry, std::uint8_t depth) {
  core.reset(entry.pc, entry.set);
  auto registers = core.registers();
  registers.pc_stack_pointer = depth;
  constexpr std::uint32_t oldest = 0x1234;
  constexpr std::uint32_t previous = 0x1578;
  constexpr std::uint32_t newest = 0x1abc;
  registers.pc_stack[0] = call_tag | oldest;
  registers.pc_stack[full - 2] = call_tag | previous;
  registers.pc_stack[full - 1] = call_tag | newest;
  registers.pe[0].stky = untouched_sticky | (depth == full ? pc_full : 0);
  core.set_registers(registers);
  return core.registers();
}

void plain_pop(sharc::Core &core, Entry entry, std::uint8_t depth) {
  const auto before = initialize(core, entry, depth);
  const auto start = core.save();
  check(completed(core.run_until(core.state().progress.base_cycles + 1), 1, 1) &&
            core.registers().pc == entry.pc + entry.width &&
            core.registers().pc_stack_pointer == depth - 1 &&
            core.registers().pc_stack == before.pc_stack,
        "The explicit pop changed storage, missed the deadline, or redirected execution");
  const auto popped = core.registers();
  const auto flags = untouched_sticky | (depth == 1 ? pc_empty : 0);
  check((popped.pe[0].stky & sticky_mask) == flags && popped.pe[1] == before.pe[1] &&
            popped.status_depth == before.status_depth && popped.irptl == before.irptl,
        "Explicit PC stack pop changed unrelated state or retained a stale full/empty bit");
  const auto expected_word = depth == 1 ? 0x3ffffffU : before.pc_stack[depth - 2];
  check(completed(core.run(1), 1, 1) &&
            core.registers().pe[0].data[0][0] == (std::uint64_t{expected_word} << 8),
        "An immediate PCSTK read did not see the new top");
  const auto final = core.state();
  core.restore(start);
  check(completed(core.run(2), 2, 2) && core.state() == final,
        "Grouped execution or replay changed the explicit pop");
}

void plain_push(sharc::Core &core, Entry entry, std::uint8_t depth) {
  entry.pc += push_entry_offset * entry.width;
  const auto before = initialize(core, entry, depth);
  const auto start = core.save();
  const auto first_deadline = core.state().progress.base_cycles + 1;
  const auto following = entry.pc + entry.width;
  auto expected_stack = before.pc_stack;
  expected_stack[depth] = following;
  check(completed(core.run_until(first_deadline), 1, 1) && core.registers().pc == following &&
            core.registers().pc_stack_pointer == depth + 1 &&
            core.registers().pc_stack == expected_stack && core.registers().irptl == before.irptl &&
            (core.registers().pe[0].stky & sticky_mask) == untouched_sticky,
        "The explicit push did not store the next instruction address in an untagged cell");
  check(completed(core.run(1), 1, 1) &&
            core.registers().pe[0].data[0][0] == (std::uint64_t{following} << 8),
        "The first instruction after the push did not read the new top");
  check(completed(core.run(1), 1, 1) && core.registers().pc_stack_pointer == depth &&
            core.registers().pc_stack == expected_stack,
        "The popped return cell did not remain in the PC stack backing");
  const auto retired = core.state();
  core.restore(start);
  check(completed(core.run(3), 3, 3) && core.state() == retired,
        "Grouped replay changed the explicit push or pop");
}

void exhausted_push(sharc::Core &core, Entry entry, std::uint8_t depth) {
  entry.pc += push_entry_offset * entry.width;
  const auto before = initialize(core, entry, depth);
  const auto progress = core.state().progress;
  const auto result = core.run(1);
  check(result.has_fault && result.progress == sharc::Progress{} &&
            result.fault.address == entry.pc && result.fault.instruction == push &&
            core.registers() == before && core.state().progress == progress,
        "A push near overflow changed state before refusing the packet");
}

enum class CacheAction : std::uint8_t { retain, flush };
enum class PushScope : std::uint8_t { pc_status, all };

Entry push_entry(Entry entry, CacheAction cache, PushScope scope) {
  const auto retained = scope == PushScope::all ? all_push_offset : paired_push_offset;
  const auto flushed = scope == PushScope::all ? all_push_flush_offset : paired_push_flush_offset;
  entry.pc += (cache == CacheAction::flush ? flushed : retained) * entry.width;
  return entry;
}

void combined_stack_push(sharc::Core &core, Entry entry, CacheAction cache, PushScope scope) {
  const bool flushing = cache == CacheAction::flush;
  const bool pushes_loop = scope == PushScope::all;
  entry = push_entry(entry, cache, scope);
  auto initial = initialize(core, entry, 1);
  initial.status_depth = 1;
  initial.status_stack[0] = {.astat_x = 2, .astat_y = 8};
  initial.mode1 = enable_interrupts | saturating_alu;
  initial.mmask = saturating_alu;
  initial.pe[0].astat = 1;
  initial.pe[1].astat = 4;
  initial.loop_address_stack[0] = internal + 10;
  constexpr auto second_loop_address = internal + 20;
  initial.loop_address_stack[1] = second_loop_address;
  initial.loop_counter_stack[0] = 7;
  initial.loop_counter_stack[1] = 11;
  core.set_registers(initial);
  if (flushing) {
    check(completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
          "The combined push fixture did not fill the cache");
    entry.pc += entry.width;
  }
  const auto before = core.registers();
  const auto snapshot = core.save();
  const auto next = entry.pc + entry.width;
  auto pc_cells = before.pc_stack;
  pc_cells[1] = next;
  auto status_cells = before.status_stack;
  status_cells[1] = {.mode1 = initial.mode1, .astat_x = 1, .astat_y = 4};
  const auto first = core.run(1);
  if (!completed(first, 1, 1)) {
    throw std::runtime_error(
        "The combined stack push at " + std::to_string(entry.pc) + " retired " +
        std::to_string(first.progress.instructions) + " instructions and " +
        std::to_string(first.progress.base_cycles) + " clocks (fault " +
        std::to_string(static_cast<unsigned>(first.fault.reason)) + "): " + first.fault.detail);
  }
  const auto pushed = core.registers();
  check(pushed.pc_stack_pointer == 2 && pushed.pc_stack == pc_cells && pushed.pc == next,
        "The combined push lost the successor PC frame");
  check(pushed.status_depth == 2 && pushed.status_stack == status_cells &&
            pushed.mode1 == enable_interrupts && pushed.mmask == saturating_alu,
        "The combined push lost the status frame or applied the wrong mode mask");
  check(pushed.pe[0].stky == untouched_sticky && pushed.irptl == before.irptl,
        "The combined push changed unrelated sticky flags or interrupt latches");
  check(pushed.loop_address_depth == initial.loop_address_depth + unsigned{pushes_loop} &&
            pushed.loop_counter_depth == pushed.loop_address_depth,
        "The combined push did not move both intended loop pointers");
  check(pushed.loop_address_stack == before.loop_address_stack &&
            pushed.loop_counter_stack == before.loop_counter_stack && pushed.lcntr == before.lcntr,
        "The combined push changed raw loop cells or LCNTR");
  check(core.instruction_cache().invalidation_pending == flushing,
        "The combined push changed the cache flush request");
  check(completed(core.run(1), 1, 2) &&
            core.registers().pe[0].data[0][0] == (std::uint64_t{next} << 8) &&
            (!flushing || core.instruction_cache().known_empty),
        "PUSH STS must hold Decode once while the follower reads the new PCSTK");
  if (pushes_loop) {
    const auto final = core.state();
    core.restore(snapshot);
    check(completed(core.run(2), 2, 3) && core.state() == final &&
              (!flushing || core.instruction_cache().known_empty),
          "Grouped replay changed the combined loop, PC and status push");
    return;
  }
  check(completed(core.run(1), 1, 1) && completed(core.run(1), 1, 2),
        "The combined pop lost its single Decode hold");
  const auto popped = core.registers();
  check(popped.status_depth == 1 && popped.pc_stack_pointer == 1 &&
            popped.status_stack == status_cells && popped.pc_stack == pc_cells &&
            popped.mode1 == initial.mode1 && popped.pe[0].astat == 1 && popped.pe[1].astat == 4 &&
            popped.loop_address_depth == initial.loop_address_depth &&
            popped.loop_counter_depth == initial.loop_counter_depth &&
            popped.loop_address_stack == before.loop_address_stack &&
            popped.loop_counter_stack == before.loop_counter_stack,
        "The combined pop did not restore the prior live frames and retain the backing cells");
  const auto final = core.state();
  core.restore(snapshot);
  check(completed(core.run(4), 4, 6) && core.state() == final &&
            (!flushing || core.instruction_cache().known_empty),
        "Grouped replay changed the combined stack push or pop");
}

void exhausted_paired_push(sharc::Core &core, Entry entry, bool pc_limit, CacheAction cache) {
  const bool flushing = cache == CacheAction::flush;
  entry.pc += (flushing ? paired_push_flush_offset : paired_push_offset) * entry.width;
  auto initial = initialize(core, entry, pc_limit ? full - 2 : 0);
  if (!pc_limit) { initial.status_depth = sharc::Registers::status_stack_capacity; }
  initial.mode1 = saturating_alu;
  initial.mmask = saturating_alu;
  core.set_registers(initial);
  if (flushing) {
    check(completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
          "The refusal fixture did not fill the cache");
    entry.pc += entry.width;
  }
  const auto before = core.registers();
  const auto progress = core.state().progress;
  const auto result = core.run(1);
  const auto instruction = flushing ? push_pc_status_flush : push_pc_and_status;
  check(result.has_fault && result.progress == sharc::Progress{} &&
            result.fault.address == entry.pc && result.fault.instruction == instruction &&
            core.registers() == before && core.state().progress == progress &&
            !core.instruction_cache().invalidation_pending,
        "Either exhausted stack must refuse the complete push before effects");
}

enum class StackLimit : std::uint8_t { pc, status, loop };

void exhausted_triple_push(sharc::Core &core, Entry entry, StackLimit limit) {
  entry = push_entry(entry, CacheAction::flush, PushScope::all);
  auto initial = initialize(core, entry, limit == StackLimit::pc ? full - 2 : 0);
  if (limit == StackLimit::status) {
    initial.status_depth = sharc::Registers::status_stack_capacity;
  }
  if (limit == StackLimit::loop) {
    initial.loop_address_depth = static_cast<std::uint8_t>(initial.loop_address_stack.size());
    initial.loop_counter_depth = initial.loop_address_depth;
  }
  core.set_registers(initial);
  check(completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
        "The triple-push refusal fixture did not fill the cache");
  const auto before = core.state();
  const auto result = core.run(1);
  check(result.has_fault && result.progress == sharc::Progress{} &&
            result.fault.address == before.registers.pc &&
            result.fault.instruction == push_all_flush && core.registers() == before.registers &&
            core.state().progress == before.progress &&
            !core.instruction_cache().invalidation_pending,
        "A full stack allowed a combined push or cache flush to publish an effect");
}

void pc_loop_pair(sharc::Core &core, Entry entry) {
  entry.pc += pc_loop_push_offset * entry.width;
  const auto initial = initialize(core, entry, 0);
  const auto next = entry.pc + entry.width;
  check(completed(core.run(1), 1, 1) && core.registers().pc_stack_pointer == 1 &&
            core.registers().loop_address_depth == 1 && core.registers().loop_counter_depth == 1 &&
            core.registers().status_depth == initial.status_depth,
        "The combined PC and loop push did not move both intended stacks");
  check(completed(core.run(1), 1, 1) &&
            core.registers().pe[0].data[0][0] == (std::uint64_t{next} << 8),
        "The combined PC and loop push unexpectedly held Decode or lost PCSTK");
  check(completed(core.run(1), 1, 1) && core.registers().pc_stack_pointer == 0 &&
            core.registers().loop_address_depth == 0 && core.registers().loop_counter_depth == 0,
        "The combined PC and loop pop did not retire both stacks");
}

void loop_status_pair(sharc::Core &core, Entry entry, CacheAction cache) {
  const bool flushing = cache == CacheAction::flush;
  entry.pc += (flushing ? loop_status_flush_offset : loop_status_offset) * entry.width;
  auto initial = initialize(core, entry, 1);
  initial.mode1 = enable_interrupts | saturating_alu;
  initial.mmask = saturating_alu;
  initial.pe[0].astat = 1;
  initial.pe[1].astat = 4;
  initial.loop_address_stack[0] = internal;
  initial.loop_counter_stack[0] = 7;
  core.set_registers(initial);
  const auto beginning = core.save();
  const auto fills_cache = [&] {
    check(completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
          "The loop/status pair fixture did not fill the cache");
  };
  if (flushing) { fills_cache(); }
  check(completed(core.run(1), 1, 1), "PUSH LOOP and STS did not retire together");
  const auto pushed = core.registers();
  const sharc::StatusFrame saved{.mode1 = initial.mode1, .astat_x = 1, .astat_y = 4};
  check(pushed.loop_address_depth == 1 && pushed.loop_counter_depth == 1 &&
            pushed.status_depth == 1 && pushed.status_stack[0] == saved &&
            pushed.mode1 == enable_interrupts && pushed.pc_stack == initial.pc_stack &&
            pushed.pc_stack_pointer == initial.pc_stack_pointer &&
            core.instruction_cache().invalidation_pending == flushing,
        "PUSH LOOP and STS changed the PC stack or lost the status and cache effects");
  check(completed(core.run(1), 1, 2) &&
            core.registers().pe[0].data[0][0] == (std::uint64_t{initial.pc_stack[0]} << 8) &&
            (!flushing || core.instruction_cache().known_empty),
        "The follower lost the Decode hold or the prior PC stack top");
  if (flushing) { fills_cache(); }
  check(completed(core.run(1), 1, 1) && core.instruction_cache().invalidation_pending == flushing &&
            completed(core.run(1), 1, 2) && (!flushing || core.instruction_cache().known_empty),
        "POP LOOP and STS changed the cache or Decode deadline");
  const auto final = core.state();
  const auto &popped = final.registers;
  check(popped.loop_address_depth == 0 && popped.loop_counter_depth == 0 &&
            popped.loop_address_stack == initial.loop_address_stack &&
            popped.loop_counter_stack == initial.loop_counter_stack &&
            popped.lcntr == initial.lcntr && popped.status_depth == 0 &&
            popped.status_stack[0] == saved && popped.mode1 == initial.mode1 &&
            popped.pe[0].astat == initial.pe[0].astat &&
            popped.pe[1].astat == initial.pe[1].astat &&
            popped.pc_stack_pointer == initial.pc_stack_pointer &&
            popped.pc_stack == initial.pc_stack,
        "POP LOOP and STS lost a saved cell or changed the PC stack");
  core.restore(beginning);
  constexpr unsigned pair_and_followers = 4;
  constexpr unsigned decode_holds = 2;
  const auto packets = pair_and_followers + (flushing ? 2U : 0U);
  check(completed(core.run(packets), packets, packets + decode_holds) && core.state() == final,
        "The loop/status stack pair changed on replay");
}

enum class PcStackAction : std::uint8_t { pop, push };

void stack_and_flush(sharc::Core &core, Entry entry, PcStackAction action) {
  const bool push_pc = action == PcStackAction::push;
  entry.pc += (push_pc ? push_flush_offset : 4U) * entry.width;
  const auto before = initialize(core, entry, push_pc ? 0 : 1);
  auto cells = before.pc_stack;
  if (push_pc) { cells[0] = entry.pc + (2 * entry.width); }
  check(completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
        "The program read did not mark cache validity unknown");
  check(completed(core.run(1), 1, 1) && core.registers().pc_stack_pointer == (push_pc ? 1 : 0) &&
            core.registers().pc_stack == cells && core.instruction_cache().invalidation_pending,
        "The PC stack action and FLUSH CACHE did not retire together");
  const auto pending = core.save();
  const bool internal_clock = entry.set == sharc::InstructionSet::isa;
  check(completed(core.run(1), 1, 1) && core.instruction_cache().known_empty == internal_clock,
        "The combined cache operation changed the first effect clock");
  check(completed(core.run(1), 1, 1) && core.instruction_cache().known_empty,
        "The combined cache operation missed the second effect clock");
  const auto settled = core.state();
  core.restore(pending);
  check(completed(core.run(2), 2, 2) && core.state() == settled &&
            core.instruction_cache().known_empty,
        "The saved combined operation lost its cache deadline");
}

void exhausted_push_flush(sharc::Core &core, Entry entry) {
  entry.pc += push_flush_offset * entry.width;
  static_cast<void>(initialize(core, entry, full - 2));
  check(completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
        "The fixture did not establish unknown cache validity");
  const auto before = core.registers();
  const auto progress = core.state().progress;
  const auto result = core.run(1);
  check(result.has_fault && result.progress == sharc::Progress{} &&
            result.fault.address == entry.pc + entry.width &&
            result.fault.instruction == push_and_flush && core.registers() == before &&
            core.state().progress == progress && !core.instruction_cache().invalidation_pending,
        "The refused PC push must leave the cache and architectural state untouched");
}

void empty_pop(sharc::Core &core, Entry entry) {
  entry.pc += 4 * entry.width;
  const auto before = initialize(core, entry, 0);
  check(completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
        "The refusal fixture did not reach the explicit pop");
  const auto progress = core.state().progress;
  const auto result = core.run(1);
  check(result.has_fault && result.progress == sharc::Progress{} &&
            result.fault.address == entry.pc + entry.width &&
            result.fault.instruction == pop_and_flush && core.state().progress == progress &&
            core.registers().pc_stack == before.pc_stack &&
            core.registers().pc_stack_pointer == 0 &&
            !core.instruction_cache().invalidation_pending,
        "An empty pop changed architectural state or issued its combined flush");
}

void paired_stack_pop(sharc::Core &core, Entry entry, bool flush) {
  const auto first = entry.pc + ((flush ? 12U : 9U) * entry.width);
  static_cast<void>(initialize(core, {.pc = first, .set = entry.set, .width = entry.width}, 1));
  auto registers = core.registers();
  registers.status_depth = 1;
  constexpr sharc::StatusFrame saved{.astat_x = 4, .astat_y = 8};
  registers.status_stack[0] = saved;
  registers.pe[0].astat = 1;
  registers.pe[1].astat = 2;
  core.set_registers(registers);
  if (flush) {
    check(completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
          "The combined pop fixture did not fill the cache");
  }
  const auto before = core.registers();
  const auto snapshot = core.save();
  const auto qualify = [&] {
    check(completed(core.run(1), 1, 1), "Both stack pops must retire in one issue clock");
    const auto result = core.registers();
    check(result.pc_stack_pointer == 0 && result.pc_stack == before.pc_stack &&
              result.status_depth == 0 && result.status_stack == before.status_stack &&
              result.pe[0].astat == saved.astat_x && result.pe[1].astat == saved.astat_y &&
              result.pe[0].stky == (untouched_sticky | pc_empty | status_empty) &&
              core.instruction_cache().invalidation_pending == flush,
          "Both stack pops must publish together and preserve the cells");
    const auto follower = first + ((flush ? 2U : 1U) * entry.width);
    check(completed(core.run(1), 1, 2) && core.registers().pc == follower + entry.width &&
              core.instruction_cache().known_empty,
          "The POP STS Decode hold or the combined cache effect was lost");
    check(completed(core.run(1), 1, 1), "The Decode hold persisted beyond the first follower");
  };
  qualify();
  const auto final = core.state();
  core.restore(snapshot);
  check(completed(core.run(3), 3, 4) && core.state() == final &&
            core.instruction_cache().known_empty,
        "Grouped replay changed the combined stack operation");
}

void missing_stack_for_combined_pop(sharc::Core &core, Entry entry, bool missing_pc) {
  entry.pc += 12 * entry.width;
  auto registers = initialize(core, entry, missing_pc ? 0 : 1);
  registers.status_depth = missing_pc ? 1 : 0;
  core.set_registers(registers);
  check(completed(core.run(1), 1, 1) && !core.instruction_cache().known_empty,
        "The combined rejection fixture did not reach the stack operation");
  const auto before = core.registers();
  const auto progress = core.state().progress;
  const auto denied = core.run(1);
  check(denied.has_fault && denied.progress == sharc::Progress{} &&
            denied.fault.address == entry.pc + entry.width &&
            denied.fault.instruction == pop_pc_status_flush && before == core.registers() &&
            progress == core.state().progress && !core.instruction_cache().invalidation_pending,
        "A missing stack must refuse the entire packet before any pop or flush");
}

void interrupt_pop(sharc::Core &core) {
  auto registers = initialize(core, classic, 0);
  registers.mode1 |= enable_interrupts;
  registers.imask |= mask_irq;
  core.set_registers(registers);
  core.latch_interrupt(irq.source);
  check(core.interrupt_ready(irq), "The handler's interrupt could not enter");
  core.interrupt(irq);
  const auto entered = core.registers();
  const auto progress = core.state().progress;
  const auto result = core.run(1);
  check(entered.pc_stack_pointer == 1 && result.has_fault && result.fault.address == irq.vector &&
            result.fault.instruction == pop && core.registers() == entered &&
            core.state().progress == progress,
        "An explicit pop consumed an active interrupt continuation");
}

} // namespace

int main(int argc, char **argv) {
  return fixture::run_test([&] {
    const bool prepare_only = argc == 2 && std::string_view(argv[1]) == "--prepare-only";
    check(argc == 1 || prepare_only, "Expected optional --prepare-only");
    auto test = program();
    for (const auto mode : fixture::numeric_modes) {
      if (prepare_only) {
        static_cast<void>(sharc::Core::lower(test.code, {.mode = mode, .callbacks = {}}));
        continue;
      }
      const auto native = fixture::compile(test.code, mode);
      sharc::Core core(test.memory(), mode);
      static_cast<void>(core.install(native, fixture::Program::variant_id));
      for (const auto entry : {classic, visa}) {
        plain_pop(core, entry, 1);
        plain_pop(core, entry, full);
        plain_push(core, entry, 0);
        plain_push(core, entry, 1);
        exhausted_push(core, entry, full - 2);
        exhausted_push(core, entry, full);
        for (const auto cache : {CacheAction::retain, CacheAction::flush}) {
          combined_stack_push(core, entry, cache, PushScope::pc_status);
          combined_stack_push(core, entry, cache, PushScope::all);
          loop_status_pair(core, entry, cache);
          exhausted_paired_push(core, entry, false, cache);
          exhausted_paired_push(core, entry, true, cache);
        }
        for (const auto limit : {StackLimit::pc, StackLimit::status, StackLimit::loop}) {
          exhausted_triple_push(core, entry, limit);
        }
        pc_loop_pair(core, entry);
        stack_and_flush(core, entry, PcStackAction::pop);
        stack_and_flush(core, entry, PcStackAction::push);
        exhausted_push_flush(core, entry);
        empty_pop(core, entry);
        paired_stack_pop(core, entry, false);
        paired_stack_pop(core, entry, true);
        missing_stack_for_combined_pop(core, entry, false);
        missing_stack_for_combined_pop(core, entry, true);
      }
      interrupt_pop(core);
    }
  });
}
