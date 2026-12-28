// SPDX-License-Identifier: GPL-3.0-only
#include "../support/check.hpp"
#include "../support/isa.hpp"
#include "../support/native_provider.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <llvm/ADT/StringRef.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/ExecutionEngine/Orc/IRCompileLayer.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/MemoryBufferRef.h>
#include <llvm/Support/TargetSelect.h>
#include <map>
#include <memory>
#include <set>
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
constexpr auto variant_id = fixture::Program::variant_id;
constexpr auto instruction_bytes = fixture::Program::word_bytes;
constexpr unsigned byte_shift = 8;
constexpr std::uint64_t preserved_raw = 0x81234567ef;
constexpr std::uint64_t negative_one_raw = 0xffffffff00;
constexpr std::uint64_t initial_clock = 123;

constexpr std::array sample_words{fixture::immediate(0, 0xffffffff),
                                  fixture::immediate(1, 1),
                                  fixture::add(2, 0, 1),
                                  fixture::add(3, 2, 1),
                                  std::uint64_t{0}};

sharc::Registers initial_registers() {
  sharc::Registers result;
  result.pc = fixture::code_address;
  result.emuclk = initial_clock;
  for (auto &lane : result.pe) { lane.data[1].fill(preserved_raw); }
  result.pe[1].data[0].fill(preserved_raw);
  return result;
}

std::uint64_t consumer_calls{};

void consumer_probe() noexcept {
  ++consumer_calls;
}

struct CodeReader {
  sharc::Core *core{};
  std::span<const std::byte> bytes;
  unsigned reads{}, reentry_refusals{};
  bool refuse{};

  static bool read(void *owner,
                   sharc::MemorySpace space,
                   sharc::MemoryView view,
                   std::uint32_t address,
                   std::uint64_t &value) noexcept {
    auto &self = *static_cast<CodeReader *>(owner);
    if (space != sharc::MemorySpace::program || view != sharc::MemoryView::instruction ||
        address < fixture::code_address) {
      return false;
    }
    const auto offset = std::size_t{address - fixture::code_address} * instruction_bytes;
    if (offset > self.bytes.size() || self.bytes.size() - offset < instruction_bytes) {
      return false;
    }
    ++self.reads;
    try {
      (void)self.core->run(1);
    } catch (const std::logic_error &) { ++self.reentry_refusals; }
    value = 0;
    for (unsigned byte = 0; byte < instruction_bytes; ++byte) {
      value |= std::uint64_t{std::to_integer<std::uint8_t>(self.bytes[offset + byte])}
               << (byte * byte_shift);
    }
    return !self.refuse;
  }
};

void installation_callbacks() {
  fixture::Program program(sample_words);
  program.code.variants[0].layout.regions.clear();
  const auto native = sharc::Core::compile(program.code);
  CodeReader reader{
      .core = nullptr, .bytes = program.bytes, .reads = 0, .reentry_refusals = 0, .refuse = false};
  sharc::Core core(
      {.regions = {}, .io = {.owner = &reader, .read = CodeReader::read, .write = nullptr}});
  reader.core = &core;
  core.set_registers(initial_registers());
  const auto before = core.state();
  (void)core.install(native, variant_id);
  check(core.state() == before && reader.reads == 5 && reader.reentry_refusals == 5,
        "installation callback changed state or re-entered execution");
  check(core.run(5).progress == sharc::Progress{.instructions = 5, .base_cycles = 5},
        "callback-validated image did not execute");
  core.set_registers(initial_registers());
  const auto before_failure = core.state();
  reader.refuse = true;
  fixture::throws<sharc::PreparationError>([&] { (void)core.install(native, variant_id); },
                                           "failed code-read callback was accepted");
  check(core.state() == before_failure, "failed code-read callback changed state");
  reader.refuse = false;
  (void)core.install(native, variant_id);
  check(core.state() == before_failure && core.run(1).progress.instructions == 1,
        "failed validation retained the owner lock");
}

sharc::NativeSymbols consumer_compile(const sharc::SemanticImage &image) {
  return fixture::link(image,
                       std::make_shared<fixture::Provider>(),
                       false,
                       {.probe = consumer_probe, .wrap_exports = true});
}

sharc::NativeImage consumer_roundtrip(const sharc::CodeImage &code,
                                      const sharc::CompileOptions &options = {}) {
  const auto semantic = sharc::Core::lower(code, options);
  const auto loaded = sharc::Core::load(code, options, semantic.artifact());
  return sharc::Core::bind(loaded, consumer_compile(loaded));
}

constexpr auto linked_read = "consumer_io_read";
constexpr auto linked_write = "consumer_io_write";
constexpr std::uint32_t io_address = 0x90000;

void yield_from_device(sharc::Core *core) noexcept {
  core->request_yield();
}

void define_linked_io(llvm::Module &module) {
  llvm::IRBuilder<> ir(module.getContext());
  for (const auto *name : {linked_read, linked_write}) {
    auto *callback = module.getFunction(name);
    check(callback != nullptr && callback->isDeclaration(), "linked I/O declaration is absent");
    ir.SetInsertPoint(llvm::BasicBlock::Create(module.getContext(), "entry", callback));
    const auto cell = [&](unsigned index) {
      return ir.CreateGEP(ir.getInt64Ty(), callback->getArg(0), ir.getInt32(index));
    };
    const bool writing = callback->getName() == linked_write;
    const auto expected = io_address + (writing ? 1U : 0U);
    auto *address = ir.CreateICmpEQ(callback->getArg(3), ir.getInt32(expected));
    auto *space = ir.CreateICmpEQ(callback->getArg(1),
                                  ir.getInt8(static_cast<std::uint8_t>(sharc::MemorySpace::data)));
    auto *view = ir.CreateICmpEQ(
        callback->getArg(2), ir.getInt8(static_cast<std::uint8_t>(sharc::MemoryView::normal_word)));
    auto *match = ir.CreateAnd(address, ir.CreateAnd(space, view));
    if (writing) {
      auto *enabled = ir.CreateICmpNE(ir.CreateLoad(ir.getInt64Ty(), cell(2)), ir.getInt64(0));
      match = ir.CreateAnd(match, enabled);
      auto *value = ir.CreateLoad(ir.getInt64Ty(), callback->getArg(4));
      auto *previous = ir.CreateLoad(ir.getInt64Ty(), cell(1));
      ir.CreateStore(ir.CreateSelect(match, value, previous), cell(1));
    } else {
      ir.CreateStore(ir.CreateLoad(ir.getInt64Ty(), cell(0)), callback->getArg(4));
      auto *core = ir.CreateLoad(ir.getPtrTy(), cell(3));
      auto *yield = ir.CreateLoad(ir.getPtrTy(), cell(4));
      auto *signature = llvm::FunctionType::get(ir.getVoidTy(), {ir.getPtrTy()}, false);
      ir.CreateCall(signature, yield, {core});
    }
    ir.CreateRet(ir.CreateZExt(match, ir.getInt32Ty()));
  }
}

void cached_linked_io() {
  constexpr std::uint64_t load_r0 = 0xa00000000000;
  constexpr std::uint64_t store_r0_i_plus_one = 0xa10000000001;
  const std::array words{load_r0, store_r0_i_plus_one, fixture::immediate(1, 7)};
  fixture::Program program(words);
  auto io = fixture::normal_region(io_address, 2, 10);
  io.initialized = false;
  program.code.variants.front().layout.regions.push_back(io);
  const sharc::CompileOptions options{.callbacks = {{.role = "read", .symbol = linked_read},
                                                    {.role = "write", .symbol = linked_write}}};
  const auto semantic = sharc::Core::lower(program.code, options);
  const auto loaded = sharc::Core::load(program.code, options, semantic.artifact());
  const auto symbols = fixture::link(
      loaded, std::make_shared<fixture::Provider>(), false, {.link_ir = define_linked_io});
  const auto native = sharc::Core::bind(loaded, symbols);
  fixture::throws<sharc::PreparationError>(
      [&] { (void)sharc::Core::compile(program.code, options); },
      "standalone compilation accepted an unresolved I/O role");
  constexpr std::uint64_t value = 0x89abcdef;
  std::array<std::uint64_t, 5> device{
      value, 0, 0, 0, std::bit_cast<std::uintptr_t>(&yield_from_device)};
  auto memory = program.memory();
  memory.io.owner = device.data();
  sharc::Core core(memory);
  device[3] = std::bit_cast<std::uintptr_t>(&core);
  auto start = initial_registers();
  start.dag[0][0].index = io_address;
  fixture::install(core, native, start);
  const auto read = core.run(3);
  check(read.execution == sharc::ExecutionState::yielded && !read.has_fault &&
            read.progress == sharc::Progress{.instructions = 1, .base_cycles = 1} &&
            core.registers().pe[0].data[0][0] == (value << byte_shift) && device[1] == 0,
        "consumer-linked read did not resolve its owner or yield after retirement");
  const auto checkpoint = core.save();
  const auto refused = core.run(2);
  check(refused.has_fault && refused.fault.reason == sharc::FaultReason::access_fault &&
            refused.fault.address == fixture::code_address + 1 &&
            refused.progress == sharc::Progress{} && device[1] == 0,
        "consumer-linked false result lost the precise access fault");
  core.restore(checkpoint);
  device[2] = 1;
  check(fixture::completed(core.run(2), 2, 2) && device[1] == value,
        "consumer-linked store did not continue after replay");
}

void cached_loop_handoff(bool compatible) {
  constexpr auto start_pc = fixture::code_address;
  constexpr auto rewritten_pc = start_pc + 2;
  constexpr auto data_address = 0x90000;
  constexpr unsigned target_variant = 8;
  constexpr unsigned loop_turns = 3;
  constexpr unsigned loop_length = 2;
  constexpr unsigned count_shift = 24;
  constexpr unsigned old_value = 4;
  constexpr unsigned new_value = 7;
  constexpr std::uint64_t do_counted =
      0x0c0000000000 | (std::uint64_t{loop_turns} << count_shift) | loop_length;
  constexpr std::uint64_t store_r0 = 0xa10000000000;
  const std::array words{
      do_counted, store_r0, fixture::immediate(1, old_value), fixture::immediate(2, 1)};
  fixture::Program program(words);
  auto alias = fixture::normal_region(data_address, 1, fixture::Program::storage_id);
  alias.byte_offset = std::uint64_t{rewritten_pc - start_pc} * instruction_bytes;
  program.code.variants.front().layout.regions.push_back(alias);
  auto target = program.code.variants.front();
  target.id = target_variant;
  target.entries.push_back(rewritten_pc);
  target.spans.front().parcels[8] = new_value;
  if (!compatible) { target.spans.front().parcels[2] = 1; }
  program.code.variants.push_back(target);
  program.code.transitions.push_back(
      {.from_variant = variant_id, .address = rewritten_pc, .to_variants = {target_variant}});
  const auto native = consumer_roundtrip(program.code);
  sharc::Core core(program.memory());
  auto initial = initial_registers();
  initial.dag[0][0].index = data_address;
  initial.pe[0].data[0][0] = new_value << byte_shift;
  fixture::install(core, native, initial);
  const auto prefix = core.run(10);
  check(prefix.progress.instructions == 2 && core.registers().pc == rewritten_pc &&
            core.registers().pe[0].data[0][1] == 0,
        "a loop code store executed the stale instruction after the handoff boundary");
  if (!compatible) {
    check(prefix.has_fault && prefix.fault.reason == sharc::FaultReason::unsupported_feature &&
              prefix.fault.detail.contains("hardware-loop continuation"),
          "active loop accepted an incompatible prepared loop shape");
    return;
  }
  check(prefix.execution == sharc::ExecutionState::code_transfer && !prefix.has_fault,
        "compatible active loop did not hand off through the cached artifact");
  sharc::Core replay(program.memory());
  replay.restore(core.save());
  (void)replay.install(native, target_variant);
  constexpr unsigned total = 1 + (loop_turns * loop_length) + 1;
  const auto completion = replay.run(total - prefix.progress.instructions);
  sharc::Core reference(program.memory());
  reference.set_registers(initial);
  (void)reference.install(native, target_variant);
  const auto whole = reference.run(total);
  check(!completion.has_fault && !whole.has_fault && whole.progress.instructions == total &&
            replay.state() == reference.state() && replay.registers().loop_counter_depth == 0 &&
            replay.registers().pe[0].data[0][1] == (new_value << byte_shift),
        "resumed hardware-loop state or progress differs from uninterrupted preparation");
}

void lifecycle() {
  fixture::Program program(sample_words);
  const auto semantic = sharc::Core::lower(program.code);
  check(!semantic.bitcode().empty() && !semantic.exports().empty(),
        "lower returned an empty image");
  const auto artifact = semantic.artifact();
  const auto loaded = sharc::Core::load(program.code, {}, artifact);
  check(loaded.identity() == semantic.identity() &&
            std::ranges::equal(loaded.bitcode(), semantic.bitcode()) &&
            std::ranges::equal(loaded.exports(), semantic.exports()),
        "artifact round trip changed image");
  fixture::throws<sharc::PreparationError>([&] { (void)sharc::Core::bind(loaded, {}); },
                                           "bind accepted missing native symbols");
  const auto native = sharc::Core::compile(program.code);
  check(native.report().native_bytes != 0 && native.report().seconds > 0,
        "stand-alone preparation did not measure native code/time");
  sharc::Core core(program.memory());
  core.set_registers(initial_registers());
  const auto original = core.state();
  (void)core.install(native, variant_id);
  check(core.state() == original, "installation changed state or time");
  const auto prefix = core.run(2);
  check(fixture::completed(prefix, 2, 2), "immediate prefix failed");
  check(core.registers().pe[0].data[0][0] == negative_one_raw &&
            core.registers().pe[0].data[0][1] == 0x100,
        "immediate moves have wrong raw views");
  const auto compute = core.run(1);
  check(fixture::completed(compute, 1, 1) && core.registers().pe[0].data[0][2] == 0 &&
            core.registers().pe[0].astat == 9,
        "native ADD lost result, flags or precise prefix");
  const auto saved = core.save();
  const auto saved_state = core.state();
  const auto finish = core.run_until(5);
  check(fixture::completed(finish, 2, 2) && core.registers().pe[0].data[0][3] == 0x100 &&
            core.registers().pe[0].astat == 0,
        "deadline did not finish the remaining native prefix");
  check(core.state().progress == sharc::Progress{.instructions = 5, .base_cycles = 5} &&
            core.registers().pc == fixture::code_address + 5 &&
            core.registers().faddr == fixture::code_address + 9 &&
            core.registers().daddr == fixture::code_address + 7 &&
            core.registers().emuclk == initial_clock + 5,
        "architectural progress or pipeline counters differ");
  check(core.registers().pe[1].data[0] == initial_registers().pe[1].data[0] &&
            core.registers().pe[0].data[1] == initial_registers().pe[0].data[1],
        "SISD changed inactive PEy or alternate raw storage");
  const auto refused = core.run(1);
  check(refused.has_fault && refused.progress == sharc::Progress{} &&
            refused.fault.reason == sharc::FaultReason::undeclared_entry &&
            refused.fault.address == fixture::code_address + 5,
        "undeclared continuation did not fault precisely");
  core.restore(saved);
  check(core.state() == saved_state, "restore retained state after the snapshot");
  sharc::Core second(program.memory());
  (void)second.install(native, variant_id);
  second.restore(saved);
  check(second.run_until(5).progress == sharc::Progress{.instructions = 2, .base_cycles = 2},
        "continuation depends on original Core address");
  const auto bound = sharc::Core::bind(loaded, consumer_compile(loaded));
  sharc::Core consumer(program.memory());
  consumer.set_registers(initial_registers());
  (void)consumer.install(bound, variant_id);
  check(consumer.run(5).progress == sharc::Progress{.instructions = 5, .base_cycles = 5} &&
            consumer_calls == 1 && consumer.registers().pe[0].data[0][3] == 0x100,
        "consumer-linked IR did not execute through bind");
  for (const auto position : {std::size_t{0}, artifact.size() / 2, artifact.size() - 1}) {
    auto changed = artifact;
    changed[position] ^= std::byte{1};
    fixture::throws<sharc::PreparationError>(
        [&] { (void)sharc::Core::load(program.code, {}, changed); }, "corrupt artifact accepted");
  }
  auto changed_code = program.code;
  changed_code.variants[0].spans[0].parcels.back() ^= 1;
  fixture::throws<sharc::PreparationError>(
      [&] { (void)sharc::Core::load(changed_code, {}, artifact); }, "cache accepted changed code");
  fixture::throws<sharc::PreparationError>(
      [&] {
        (void)sharc::Core::load(
            program.code, {.mode = sharc::ExecutionMode::fast_fp32, .callbacks = {}}, artifact);
      },
      "cache accepted a different numerical mode");
  core.restore(saved);
  const auto before_rebind = core.state();
  core.set_memory(program.memory());
  check(core.state() == before_rebind && core.run(1).fault.reason == sharc::FaultReason::unprepared,
        "memory rebinding did not revoke the native binding");
  core.restore(saved);
  (void)core.install(native, variant_id);
  const auto before_install = core.state();
  program.bytes[0] ^= std::byte{1};
  fixture::throws<sharc::PreparationError>([&] { (void)core.install(native, variant_id); },
                                           "install accepted changed physical code");
  check(core.state() == before_install, "failed install changed architectural state");
  check(core.run(1).fault.reason == sharc::FaultReason::unprepared,
        "failed code validation retained a stale native binding");
}

void contiguous_visa_storage() {
  constexpr auto entry = fixture::code_address + 0x40;
  constexpr std::size_t changed = 3;
  constexpr std::uint16_t short_nop = 0x0001;
  std::array<std::uint16_t, 8> parcels{};
  parcels.fill(short_nop);
  fixture::Program program(std::array{std::uint64_t{0}});
  const auto visa_offset = program.bytes.size();
  fixture::add_visa_code(program, entry, parcels);
  program.code.variants.front().entries.push_back(entry);
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  core.reset(entry, sharc::InstructionSet::visa);
  static_cast<void>(core.install(native, variant_id));
  const auto result = core.run(1);
  check(!result.has_fault && result.progress.instructions == 1 && core.registers().pc == entry + 1,
        "Contiguous VISA storage did not execute its first parcel");
  const auto before = core.state();
  program.bytes[visa_offset + (changed * sizeof(std::uint16_t))] ^= std::byte{1};
  try {
    static_cast<void>(core.install(native, variant_id));
  } catch (const sharc::PreparationError &error) {
    check(error.fault().reason == sharc::FaultReason::invalid_image &&
              error.fault().address == entry + changed && core.state() == before &&
              core.run(1).fault.reason == sharc::FaultReason::unprepared,
          "A changed VISA parcel lost its exact address or binding refusal");
    return;
  }
  throw std::runtime_error("Contiguous VISA storage accepted a changed parcel");
}

void connected_entries() {
  constexpr std::uint64_t absolute_jump = 0x063e00000000;
  constexpr std::uint32_t alternate_marker = 99;
  constexpr auto base = fixture::code_address;
  const std::array words{fixture::immediate(0, 3),
                         absolute_jump | (base + 4),
                         fixture::immediate(8, alternate_marker),
                         absolute_jump | (base + 7),
                         fixture::add(2, 0, 1),
                         fixture::immediate(3, 7),
                         absolute_jump | (base + 9),
                         fixture::immediate(9, 11),
                         std::uint64_t{0}};
  fixture::Program program(words);
  program.code.variants[0].entries = {base + 7, base, base + 2};
  const auto linked = consumer_roundtrip(program.code);
  const auto native = sharc::Core::compile(program.code);
  sharc::Core core(program.memory());
  auto initial = initial_registers();
  initial.pe[0].data[0][1] = 2U << byte_shift;
  fixture::install(core, native, initial);
  const auto first = core.run(2);
  check(fixture::completed(first, 2, 5) && core.registers().pc == base + 4,
        "connected branch did not stop at its exact boundary");
  const auto saved = core.save();
  sharc::Core replay(program.memory());
  (void)replay.install(linked, fixture::Program::variant_id);
  replay.restore(saved);
  const auto resumed = replay.run_until(7);
  auto expected = initial;
  expected.pe[0].data[0][0] = 3U << byte_shift;
  expected.pe[0].data[0][2] = 5U << byte_shift;
  expected.pe[0].data[0][3] = 7U << byte_shift;
  fixture::boundary(expected, {.pc = base + 6, .clock = expected.emuclk + 7});
  check(fixture::completed(resumed, 2, 2) && replay.registers() == expected,
        "artifact-bound replay lost its connected region or full state");
  for (const auto entry : {base + 2, base + 7}) {
    auto registers = initial;
    registers.pc = entry;
    core.set_registers(registers);
    const bool first_path = entry == base + 2;
    const auto result = core.run(first_path ? 3 : 2);
    if (first_path) { registers.pe[0].data[0][8] = alternate_marker << byte_shift; }
    registers.pe[0].data[0][9] = 11U << byte_shift;
    fixture::boundary(
        registers,
        {.pc = first_path ? base + 8 : base + 9, .clock = registers.emuclk + (first_path ? 6 : 2)});
    check(fixture::completed(result, first_path ? 3U : 2U, first_path ? 6U : 2U) &&
              core.registers() == registers,
          "declared entry selected another region or changed unreachable state");
  }
  replay.restore(saved);
  auto registers = replay.registers();
  registers.pc = base + 2;
  replay.set_registers(registers);
  check(!replay.run(1).has_fault &&
            replay.registers().pe[0].data[0][8] == (alternate_marker << byte_shift),
        "owner PC replacement retained the previous region continuation");
}

void cached_call(bool indirect, sharc::ExecutionMode mode) {
  constexpr std::uint64_t direct_call = 0x06be00000000;
  constexpr std::uint64_t call_m8_i8 = 0x08be00000000;
  constexpr std::uint64_t rts = 0x0a3e00000000;
  constexpr std::uint32_t call_tag = 1U << 24;
  constexpr std::uint32_t empty = 1U << 22;
  const auto base = fixture::code_address;
  const std::array words{indirect ? call_m8_i8 : direct_call | (base + 2), std::uint64_t{0}, rts};
  fixture::Program program(words);
  if (indirect) { program.code.variants[0].entries.push_back(base + 2); }
  const sharc::CompileOptions options{.mode = mode, .callbacks = {}};
  const auto native = consumer_roundtrip(program.code, options);
  sharc::Core core(program.memory(), mode);
  auto expected = initial_registers();
  if (indirect) { expected.dag[0][8].index = base + 2; }
  fixture::install(core, native, expected);
  const auto result = core.run(3);
  expected.pc = base + 2;
  fixture::fetch_addresses(expected);
  expected.pc_stack[0] = (base + 1) | call_tag;
  expected.pe[0].stky = empty;
  expected.emuclk += 9;
  check(fixture::completed(result, 3, 9) && core.registers() == expected,
        indirect ? "cached consumer-bound indirect CALL lost its private return continuation"
                 : "cached consumer-bound CALL/RTS lost architectural stack or bound state");
}

std::size_t native_body_blocks(const sharc::CodeImage &code,
                               const sharc::CompileOptions &options = {}) {
  const auto image = sharc::Core::lower(code, options);
  const auto bitcode = image.bitcode();
  llvm::LLVMContext context;
  const llvm::StringRef bytes(reinterpret_cast<const char *>(bitcode.data()), bitcode.size());
  auto module = llvm::parseBitcodeFile(llvm::MemoryBufferRef(bytes, "partitioned-calls"), context);
  if (!module) { throw std::runtime_error(llvm::toString(module.takeError())); }
  std::size_t blocks{};
  for (const auto &function : **module) {
    if (function.getName().ends_with(".unit")) { blocks += function.size(); }
  }
  return blocks;
}

void declared_direct_callee(const sharc::NativeBuilder &builder) {
  constexpr std::uint64_t call = 0x06be00000000;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint64_t rts = 0x0a3e00000000;
  constexpr auto base = fixture::code_address;
  constexpr auto callee = base + 4;
  constexpr unsigned additions = 32;
  constexpr auto returned = callee + additions;
  constexpr auto done = returned + 1;
  constexpr auto second_call = done + 1;
  constexpr unsigned cycles_per_transfer = 4;
  constexpr auto total_cycles = additions + (3 * cycles_per_transfer) + 2;
  constexpr auto total_instructions = additions + 5;
  constexpr unsigned source = 7;
  constexpr unsigned other = 2;
  constexpr unsigned initial_value = 3;
  std::vector words{
      fixture::immediate(8, initial_value), call | callee, fixture::add(9, 8, 1), jump | done};
  words.insert(words.end(), additions, fixture::add(8, 8, 0));
  words.insert(words.end(), {rts, 0, call | callee, jump | done});

  fixture::Program program(words);
  auto &entries = program.code.variants[0].entries;
  entries.push_back(second_call);
  const auto unpartitioned_blocks = native_body_blocks(program.code);
  const auto reference = sharc::Core::compile(program.code);
  entries.push_back(callee);
  check(native_body_blocks(program.code) < unpartitioned_blocks,
        "The two callers still duplicate the separately prepared body");
  const sharc::CompileOptions options{.callbacks = {}, .mode1_context = 0};
  const auto partitioned = sharc::Core::compile(program.code, options, builder);

  sharc::Core whole(program.memory());
  sharc::Core split(program.memory());
  auto initial = initial_registers();
  initial.pe[0].data[0][0] = source << byte_shift;
  initial.pe[0].data[0][1] = other << byte_shift;
  fixture::install(whole, reference, initial);
  fixture::install(split, partitioned, initial);
  check(fixture::completed(whole.run(total_instructions), total_instructions, total_cycles),
        "The authored CALL program did not reach its expected end");
  const auto expected = whole.registers();
  const auto result = split.run_until(total_cycles);
  check(fixture::completed(result, total_instructions, total_cycles) &&
            split.registers() == expected && expected.pc == done &&
            expected.pe[0].data[0][9] == (initial_value + additions * source + other) << byte_shift,
        "The native callee changed exact retirement or a live register");

  whole.set_registers(initial);
  split.set_registers(initial);
  for (unsigned step = 0; step < total_instructions; ++step) {
    const auto exact = whole.run(1);
    const auto cut = split.run(1);
    check(fixture::completed(cut, 1, exact.progress.base_cycles) &&
              split.registers() == whole.registers(),
          "A CALL or RTS cut changed the one-instruction boundary");
  }
  initial.pc = second_call;
  split.set_registers(initial);
  const auto second = split.run(additions + 3);
  check(fixture::completed(second, additions + 3, additions + (3 * cycles_per_transfer)) &&
            split.registers().pc == done &&
            split.registers().pe[0].data[0][8] == (additions * source) << byte_shift,
        "The shared callee did not return to its second caller");
}

void restricted_callee() {
  constexpr auto base = fixture::code_address;
  constexpr auto target = base + 8;
  constexpr std::uint64_t call = 0x06be00000000;
  constexpr std::uint64_t rts = 0x0a3e00000000;
  constexpr std::uint32_t high_bank = 1U << 7;
  constexpr unsigned destination = 8;
  fixture::Program program(std::array{call | target, std::uint64_t{0}});
  program.add_span(target, std::array{fixture::immediate(destination, 1), rts});
  program.code.variants.front().entries.push_back(target);
  for (const auto mode : fixture::numeric_modes) {
    const sharc::CompileOptions options{.mode = mode, .callbacks = {}, .mode1_context = 0};
    sharc::Core core(program.memory(), mode);
    auto initial = initial_registers();
    initial.mode1 = high_bank;
    fixture::install(core, sharc::Core::compile(program.code, options), initial);
    const auto result = core.run(2);
    const auto &state = core.state().registers;
    check(result.has_fault && result.fault.reason == sharc::FaultReason::unsupported_feature &&
              result.fault.detail == "no prepared MODE1 context" &&
              result.fault.address == target && state.pc == target &&
              result.progress.instructions == 1 && result.progress.base_cycles == 4 &&
              state.pc_stack_pointer == 1 && state.pe[0].data == initial.pe[0].data,
          "A restricted callee must stop after the CALL before touching either data bank");
  }
}

void sequential_spans(const sharc::NativeBuilder &builder) {
  constexpr auto base = fixture::code_address;
  constexpr auto callee = base + 64;
  constexpr auto inner = callee + 4;
  constexpr std::uint64_t call = 0x06be00000000;
  constexpr std::uint64_t rts = 0x0a3e00000000;
  constexpr unsigned groups = 6;
  constexpr std::array body{
      fixture::add(1, 1, 0), call | callee, fixture::add(10, 10, 8), fixture::add(2, 2, 1)};
  constexpr unsigned width = body.size();
  constexpr std::array outer{fixture::add(8, 8, 0), call | inner, fixture::add(9, 9, 8), rts};
  constexpr std::array nested{fixture::add(3, 3, 0), rts};
  constexpr std::array<unsigned, 10> clocks{1, 4, 1, 4, 1, 4, 1, 4, 1, 1};
  constexpr unsigned group_cycles = 22;
  constexpr unsigned instructions = groups * clocks.size();
  constexpr unsigned cycles = groups * group_cycles;
  fixture::Program split(body);
  std::vector<std::uint64_t> code(body.begin(), body.end());
  for (unsigned group = 1; group < groups; ++group) {
    const auto first = base + (group * width);
    split.add_span(first, body);
    split.code.variants[0].entries.push_back(first);
    code.insert(code.end(), body.begin(), body.end());
  }
  fixture::Program whole(code);
  whole.code.variants[0].entries = split.code.variants[0].entries;
  for (auto *program : {&whole, &split}) {
    auto &variant = program->code.variants[0];
    program->add_span(callee, outer);
    program->add_span(inner, nested);
    variant.entries.insert(variant.entries.end(), {callee, inner});
    variant.owner_boundaries.push_back(base + width);
  }
  const sharc::CompileOptions options{
      .callbacks = {}, .mode1_context = 0, .owner_io_boundaries = true};
  check(native_body_blocks(split.code, options) < native_body_blocks(whole.code, options),
        "Declared span entries still duplicate the connected tail");
  const auto image = sharc::Core::compile(split.code, options, builder);
  sharc::Core reference(whole.memory());
  sharc::Core core(split.memory());
  auto initial = initial_registers();
  initial.pe[0].data[0][0] = 1U << byte_shift;
  fixture::install(reference, sharc::Core::compile(whole.code, options), initial);
  fixture::install(core, image, initial);
  const auto stopped = core.run_until_before_io(cycles);
  check(stopped.before_owner_io && fixture::completed(stopped, clocks.size(), group_cycles) &&
            core.registers().pc == base + width,
        "The first publication moved across a span entry");
  const auto saved = core.save();
  const auto rest = core.run_until(cycles);
  check(fixture::completed(rest, instructions - clocks.size(), cycles - group_cycles),
        "Wrong budget after a saved entry");
  const auto completed = core.registers();
  const auto &data = completed.pe[0].data[0];
  constexpr auto sum = groups * (groups + 1) / 2;
  check(data[1] == groups << byte_shift && data[3] == groups << byte_shift &&
            data[2] == sum << byte_shift && data[8] == groups << byte_shift &&
            data[9] == sum << byte_shift && data[10] == sum << byte_shift &&
            completed.pc == base + groups * width && completed.pc_stack_pointer == 0,
        "A pinned register, stack return or unpinned register was lost");
  core.restore(saved);
  check(fixture::completed(core.run(instructions - clocks.size()),
                           instructions - clocks.size(),
                           cycles - group_cycles) &&
            core.registers() == completed,
        "A snapshot did not restore the next span");
  core.set_registers(initial);
  for (unsigned group = 0; group < groups; ++group) {
    const auto pc = base + (group * width);
    const std::array order{
        pc, pc + 1, callee, callee + 1, inner, inner + 1, callee + 2, callee + 3, pc + 2, pc + 3};
    for (std::size_t step = 0; step < order.size(); ++step) {
      check(core.registers().pc == order[step] &&
                fixture::completed(reference.run(1), 1, clocks[step]) &&
                fixture::completed(core.run(1), 1, clocks[step]) &&
                reference.registers() == core.registers(),
            "A nested CALL step changed at a span cut");
    }
  }
  check(core.registers() == completed, "A whole grant differed from the instruction schedule");
}

void visa_context_transfers() {
  constexpr auto entry = fixture::code_address + 0x40;
  constexpr std::uint32_t alusat = 1U << 13;
  constexpr std::uint64_t positive = 0x7fffffff00;
  constexpr std::uint64_t negative = 0x8000000000;
  constexpr std::uint64_t set = 0x140200000000 | alusat;
  constexpr std::uint64_t clear = 0x142200000000 | alusat;
  constexpr std::uint16_t nop = 0x0001;
  fixture::Program program(std::array{std::uint64_t{0}});
  auto &entries = program.code.variants.front().entries;
  auto pc = entry;
  const auto append = [&](const sharc::CodeSpan &part) {
    entries.push_back(pc);
    fixture::add_visa_code(program, pc, part.parcels);
    pc += static_cast<std::uint32_t>(part.parcels.size());
  };
  sharc::CodeSpan first;
  fixture::append(first, set);
  first.parcels.push_back(nop);
  append(first);
  sharc::CodeSpan second;
  fixture::append(second, fixture::add(2, 0, 1));
  fixture::append(second, clear);
  second.parcels.push_back(nop);
  append(second);
  sharc::CodeSpan third;
  fixture::append(third, fixture::add(3, 0, 1));
  append(third);

  for (const auto mode : fixture::numeric_modes) {
    const sharc::CompileOptions options{.mode = mode,
                                        .callbacks = {},
                                        .mode1_contexts = std::vector{0U, alusat},
                                        .owner_io_boundaries = true};
    sharc::Core core(program.memory(), mode);
    core.reset(entry, sharc::InstructionSet::visa);
    auto initial = core.registers();
    initial.pe[0].data[0][0] = positive;
    initial.pe[0].data[0][1] = 1U << byte_shift;
    fixture::install(core, sharc::Core::compile(program.code, options), initial);
    const auto start = core.save();
    const auto run = [&](unsigned clock) {
      return core.run_until_before_io(clock, sharc::OwnerIoPolicy::local_arithmetic);
    };
    check(fixture::completed(run(3), 2, 3) && core.registers().pc == entry + 4 &&
              core.registers().mode1 == alusat,
          "Lost MODE1 before the first VISA span cut");
    check(fixture::completed(run(7), 3, 4) && core.registers().pc == entry + 11 &&
              core.registers().mode1 == 0 && core.registers().pe[0].data[0][2] == positive,
          "The next VISA span used the wrong saturation mode");
    check(fixture::completed(run(8), 1, 1) && core.registers().pc == pc &&
              core.registers().pe[0].data[0][3] == negative,
          "A VISA span retained stale saturation");
    const auto expected = core.registers();
    core.restore(start);
    check(fixture::completed(run(8), 6, 8) && core.registers() == expected,
          "Splitting VISA spans changed the whole grant");
  }
}

void protected_continuations() {
  constexpr auto base = fixture::code_address;
  constexpr auto done = base + 12;
  constexpr std::uint64_t counted = 0x0c0003000005;
  constexpr std::uint64_t delayed = 0x063e04000000;
  constexpr std::uint64_t nop = 0;
  constexpr auto increment = fixture::add(2, 2, 0);
  constexpr std::array words{nop,
                             counted,
                             increment,
                             nop,
                             nop,
                             nop,
                             nop,
                             nop,
                             delayed | done,
                             increment,
                             increment,
                             fixture::immediate(2, 0),
                             nop};
  constexpr auto turns = 3;
  constexpr unsigned count = 2 + (turns * 5) + 1 + 3;
  constexpr std::array<unsigned, 7> entries{0, 1, 3, 9, 10, 11, words.size()};
  const auto program = std::span{words};
  fixture::Program split(program.first(1));
  for (std::size_t i = 1; i + 1 < entries.size(); ++i) {
    split.add_span(base + entries[i], program.subspan(entries[i], entries[i + 1] - entries[i]));
    split.code.variants[0].entries.push_back(base + entries[i]);
  }
  fixture::Program whole(words);
  for (const auto mode : fixture::numeric_modes) {
    const sharc::CompileOptions options{.mode = mode, .callbacks = {}, .mode1_context = 0};
    sharc::Core reference(whole.memory(), mode);
    sharc::Core core(split.memory(), mode);
    auto initial = initial_registers();
    initial.pe[0].data[0][0] = 1U << byte_shift;
    fixture::install(reference, sharc::Core::compile(whole.code, options), initial);
    fixture::install(core, sharc::Core::compile(split.code, options), initial);
    for (unsigned i = 0; i < count; ++i) {
      // The taken delayed jump charges its extra cycle on the second slot.
      const auto clocks = i + 1 == count ? 2U : 1U;
      check(fixture::completed(reference.run(1), 1, clocks) &&
                fixture::completed(core.run(1), 1, clocks) &&
                core.registers() == reference.registers(),
            "A loop tail or delayed transfer lost its continuation");
    }
    constexpr auto result = (turns + 2) << byte_shift;
    check(core.registers().pc == done && core.registers().pe[0].data[0][2] == result,
          "Loop or delayed slot count mismatch");
    const auto expected = core.registers();
    core.set_registers(initial);
    check(fixture::completed(core.run(count), count, count + 1) && core.registers() == expected,
          "Split loop or delayed transfer changed in a single grant");
  }
}

void cached_memory() {
  constexpr std::uint64_t load = 0xa20000000000;
  constexpr std::uint32_t ram_address = 0x90000;
  constexpr std::uint32_t ram_id = 11;
  constexpr std::uint32_t broadcast = 1U << 23;
  constexpr std::uint32_t dag_alternate = 1U << 4;
  constexpr std::uint32_t data_alternate = 1U << 10;
  constexpr std::uint64_t raw = 0x1234567800;
  constexpr std::array initial_bytes{
      std::byte{0xee}, std::byte{0x78}, std::byte{0x56}, std::byte{0x34}, std::byte{0x12}};
  auto ram = initial_bytes;
  const std::array words{load};
  fixture::Program program(words);
  auto region = fixture::normal_region(ram_address, 1, ram_id);
  region.writable = false;
  region.byte_offset = 1;
  program.code.variants[0].layout.regions.push_back(region);
  auto memory = program.memory(ram_id, ram);
  const auto native = consumer_roundtrip(program.code);
  sharc::Core core(memory);
  auto expected = initial_registers();
  expected.mode1 = broadcast | dag_alternate | data_alternate;
  expected.dag[1][1].index = ram_address;
  fixture::install(core, native, expected);
  const auto result = core.run(1);
  expected.pe[0].data[1][0] = raw;
  expected.pe[1].data[1][0] = raw;
  fixture::boundary(expected, {.pc = expected.pc + 1, .clock = expected.emuclk + 1});
  check(fixture::completed(result, 1, 1) && core.registers() == expected && ram == initial_bytes,
        "cached consumer-bound memory lost storage, broadcast or bank context");
}

void cached_dag() {
  constexpr std::uint64_t modify_i7 = 0x160700000001;
  constexpr unsigned circular_bit = 24;
  constexpr unsigned bank_bit = 3;
  constexpr unsigned sticky_bit = 17;
  constexpr unsigned interrupt_bit = 20;
  constexpr std::uint32_t base = 0x2340;
  constexpr std::uint32_t length = 17;
  constexpr unsigned i7_code = 0x17;
  constexpr unsigned l7_code = 0x37;
  constexpr unsigned b7_code = 0x47;
  const std::array words{fixture::immediate(b7_code, base),
                         fixture::immediate(l7_code, length),
                         fixture::immediate(i7_code, base + length - 1),
                         modify_i7};
  fixture::Program program(words);
  const auto native = consumer_roundtrip(program.code);
  sharc::Core core(program.memory());
  auto expected = initial_registers();
  expected.mode1 = (1U << circular_bit) | (1U << bank_bit);
  expected.dag[1][7] = {};
  fixture::install(core, native, expected);
  const auto result = core.run(4);
  expected.dag[1][7] = {.index = base, .modifier = 0, .length = length, .base = base};
  expected.pe[0].stky |= 1U << sticky_bit;
  expected.irptl |= 1U << interrupt_bit;
  fixture::boundary(expected, {.pc = expected.pc + 4, .clock = expected.emuclk + 6});
  check(
      fixture::completed(result, 4, 6) && core.registers() == expected,
      "cached consumer-bound DAG load/update lost dependency cycles, mode, flags or bank metadata");
}

class StreamedUnits {
public:
  static std::shared_ptr<llvm::orc::LLJIT> engine() {
    static const bool initialized =
        !llvm::InitializeNativeTarget() && !llvm::InitializeNativeTargetAsmPrinter();
    check(initialized, "LLVM unavailable");
    auto created = llvm::orc::LLJITBuilder().create();
    if (!created) { throw std::runtime_error(llvm::toString(created.takeError())); }
    return std::move(*created);
  }

  using Objects = std::map<std::string, std::string, std::less<>>;

  explicit StreamedUnits(std::shared_ptr<llvm::orc::LLJIT> engine, Objects cached = {})
      : engine_(std::move(engine)), objects_(std::move(cached)) {}

  sharc::NativeBuilder builder() {
    return {.owner = this, .emit = emit, .finish = finish, .reuse = reuse};
  }

  [[nodiscard]] const Objects &objects() const { return objects_; }

  [[nodiscard]] std::size_t emitted() const { return emitted_; }

private:
  static void emit(void *owner, std::string_view name, std::span<const std::byte> bitcode) {
    auto &self = *static_cast<StreamedUnits *>(owner);
    llvm::LLVMContext context;
    const llvm::StringRef bytes(reinterpret_cast<const char *>(bitcode.data()), bitcode.size());
    auto parsed = llvm::parseBitcodeFile(llvm::MemoryBufferRef(bytes, name), context);
    if (!parsed) { throw std::runtime_error(llvm::toString(parsed.takeError())); }
    auto module = std::move(*parsed);
    const auto *entry = module->getFunction(name);
    check(entry != nullptr && !entry->isDeclaration(), "Missing streamed native export");
    for (const auto &function : *module) {
      if (!function.isDeclaration() && function.getName().starts_with("sharc.native.dispatch.")) {
        check(self.dispatchers_.insert(function.getName().str()).second,
              "A variant dispatcher was defined in more than one native unit");
      }
    }
    module->setDataLayout(self.engine_->getDataLayout());
    module->setTargetTriple(self.engine_->getTargetTriple().str());
    auto object = self.engine_->getIRCompileLayer().getCompiler()(*module);
    if (!object) { throw std::runtime_error(llvm::toString(object.takeError())); }
    self.objects_.emplace(name, (*object)->getBuffer().str());
    self.link(name, std::move(*object));
    ++self.emitted_;
  }

  static bool reuse(void *owner, std::string_view name) {
    auto &self = *static_cast<StreamedUnits *>(owner);
    const auto object = self.objects_.find(name);
    if (object == self.objects_.end()) { return false; }
    self.link(name, llvm::MemoryBuffer::getMemBufferCopy(object->second));
    return true;
  }

  void link(std::string_view name, std::unique_ptr<llvm::MemoryBuffer> object) {
    if (auto error = engine_->addObjectFile(std::move(object))) {
      throw std::runtime_error(llvm::toString(std::move(error)));
    }
    linked_.emplace_back(name);
  }

  static sharc::NativeSymbols finish(void *owner, std::span<const std::string> exports) {
    auto &self = *static_cast<StreamedUnits *>(owner);
    check(std::ranges::equal(exports, self.linked_), "Streamed units and exports differ");
    sharc::NativeSymbols symbols;
    symbols.lifetime = self.engine_;
    for (const auto &name : exports) {
      auto address = self.engine_->lookup(name);
      if (!address) { throw std::runtime_error(llvm::toString(address.takeError())); }
      symbols.entries.push_back(
          {.name = name, .address = static_cast<std::uintptr_t>(address->getValue())});
    }
    return symbols;
  }

  std::shared_ptr<llvm::orc::LLJIT> engine_;
  Objects objects_;
  std::vector<std::string> linked_;
  std::set<std::string> dispatchers_;
  std::size_t emitted_{};
};

constexpr sharc::CompileOptions streamed_options{.callbacks = {}, .mode1_context = 0};

void check_reused_units(fixture::Program &program,
                        StreamedUnits::Objects objects,
                        std::size_t emissions,
                        const sharc::State &expected) {
  StreamedUnits provider(StreamedUnits::engine(), std::move(objects));
  const auto native = sharc::Core::compile(program.code, streamed_options, provider.builder());
  sharc::Core core(program.memory());
  fixture::install(core, native, initial_registers());
  const auto result = core.run(2);
  check(provider.emitted() == emissions && !result.has_fault && core.state() == expected,
        "A cache hit changed the streamed unit's execution or still emitted IR");
}

void streamed_units() {
  constexpr auto base = fixture::code_address;
  constexpr auto target = base + 3;
  constexpr std::uint64_t jump = 0x063e00000000;
  constexpr std::uint32_t marker = 17;
  const std::array<std::uint64_t, 5> words{jump | target, 0, 0, fixture::immediate(0, marker), 0};
  fixture::Program program(words);
  program.code.variants.front().entries.push_back(target);
  fixture::throws<sharc::PreparationError>(
      [&] { static_cast<void>(sharc::Core::compile(program.code, {}, {})); },
      "Incomplete native builder was accepted");
  const auto monolithic = sharc::Core::compile(program.code, streamed_options);
  auto jit = StreamedUnits::engine();
  StreamedUnits provider(jit);
  const auto streamed = sharc::Core::compile(program.code, streamed_options, provider.builder());
  check(monolithic.report().identity == streamed.report().identity,
        "Streaming changed input identity");
  sharc::Core core(program.memory());
  sharc::Core reference(program.memory());
  fixture::install(core, streamed, initial_registers());
  fixture::install(reference, monolithic, initial_registers());
  const auto expected = reference.run(2);
  const auto actual = core.run(2);
  check(!actual.has_fault && actual.progress.instructions == 2 &&
            actual.progress == expected.progress && core.state().registers.pc == target + 1 &&
            core.state().registers.pe[0].data[0][0] == (std::uint64_t{marker} << byte_shift) &&
            core.state() == reference.state(),
        "The streamed preparation lost its cross-unit native continuation");

  check(provider.emitted() == 2 && provider.objects().size() == 2,
        "The cold split image must emit both units");
  for (const auto &entry : provider.objects()) {
    check_reused_units(program, {entry}, 1, reference.state());
  }
  check_reused_units(program, provider.objects(), 0, reference.state());

  auto second_words = words;
  second_words[3] = fixture::immediate(0, marker + 1);
  fixture::Program second_program(second_words);
  second_program.code.variants.front().entries.push_back(target);
  StreamedUnits second_provider(std::move(jit), provider.objects());
  const auto second =
      sharc::Core::compile(second_program.code, streamed_options, second_provider.builder());
  sharc::Core second_core(second_program.memory());
  fixture::install(second_core, second, initial_registers());
  const auto second_result = second_core.run(2);
  check(second_provider.emitted() == 2 && !second_result.has_fault &&
            second_result.progress == expected.progress &&
            second_core.state().registers.pe[0].data[0][0] ==
                (std::uint64_t{marker + 1} << byte_shift),
        "Independent images sharing a linker must retain their own native dispatcher");
}

constexpr auto repeat_entry = fixture::code_address;
constexpr std::uint64_t jump = 0x063e00000000;
constexpr std::uint64_t relative_jump = 0x073e00000000;
constexpr unsigned int branch_clocks = 4;

fixture::Program self_branch_program(sharc::InstructionSet set) {
  if (set == sharc::InstructionSet::isa) {
    return fixture::Program(std::array{jump | repeat_entry});
  }
  fixture::Program input(std::array{std::uint64_t{0}});
  input.code.variants.front().entries = {repeat_entry + 0x40};
  sharc::CodeSpan span;
  fixture::append(span, relative_jump);
  fixture::add_visa_code(input, repeat_entry + 0x40, span.parcels);
  return input;
}

void self_branch_grants(sharc::InstructionSet set, sharc::ExecutionMode mode) {
  auto input = self_branch_program(set);
  const auto pc = input.code.variants.front().entries.front();
  const auto image = fixture::compile(input.code, mode);
  sharc::Core core(input.memory(), mode);
  core.reset(pc, set);
  auto registers = core.registers();
  constexpr std::uint32_t retained_register_word = 0xabcd0123;
  registers.pe[0].data[0][1] = retained_register_word;
  fixture::install(core, image, registers);
  fixture::check(core.fixed_point_branch_cycles() == 0, "An unobserved branch must not grant time");
  fixture::check(fixture::completed(core.run(1), 1, branch_clocks) &&
                     core.fixed_point_branch_cycles() == branch_clocks,
                 "The stopped repeat does not expose its exact branch period");
  const auto initial = core.save();
  core.request_yield();
  fixture::check(core.fixed_point_branch_cycles() == 0,
                 "Pending owner work must suppress the certified branch window");
  core.restore(initial);
  constexpr std::uint64_t maximum_grant = 28;
  for (std::uint64_t clocks = 1; clocks <= maximum_grant; ++clocks) {
    const auto branches = (clocks + branch_clocks - 1) / branch_clocks;
    core.restore(initial);
    for (std::uint64_t branch = 0; branch < branches; ++branch) {
      fixture::check(fixture::completed(core.run(1), 1, branch_clocks),
                     "Self-branch clock changed");
    }
    const auto stepped = core.state();
    core.restore(initial);
    const auto result = core.run_until(clocks + branch_clocks);
    fixture::check(fixture::completed(result, branches, branches * branch_clocks) &&
                       core.state() == stepped && core.state().registers.pc == pc,
                   "Idle grant changed its exact bound, register state or continuation");
    fixture::check(fixture::completed(core.run(1), 1, branch_clocks) &&
                       core.state().registers.pc == pc,
                   "Idle grant lost its precise continuation");
  }
}

void self_branch_timer_boundary() {
  constexpr unsigned timer_enable = 1U << 5;
  constexpr std::uint8_t timer_high = 4;
  constexpr auto set = sharc::InstructionSet::isa;
  auto input = self_branch_program(set);
  const auto image = sharc::Core::compile(input.code);
  sharc::Core core(input.memory());
  core.reset(repeat_entry, set);
  auto registers = core.registers();
  registers.mode2 = timer_enable;
  registers.tcount = branch_clocks + 1;
  constexpr std::uint32_t reload_period = 100;
  registers.tperiod = reload_period;
  fixture::install(core, image, registers);
  check(fixture::completed(core.run(1), 1, branch_clocks) && core.timer_expiry_in() == 1 &&
            core.fixed_point_branch_cycles() == 0,
        "An enabled timer must prevent a quiet branch window");
  constexpr unsigned long_grant = 128;
  const auto result = core.run_until(long_grant);
  check(fixture::completed(result, 1, branch_clocks) &&
            result.execution == sharc::ExecutionState::yielded &&
            core.interrupt_latched(timer_high) && core.registers().pc == repeat_entry,
        "A native self-branch grant must end on the instruction that expires the timer");
}

} // namespace

int main() {
  return fixture::run_test([] {
    lifecycle();
    installation_callbacks();
    contiguous_visa_storage();
    connected_entries();
    streamed_units();
    for (const auto mode : fixture::numeric_modes) {
      self_branch_grants(sharc::InstructionSet::isa, mode);
      self_branch_grants(sharc::InstructionSet::visa, mode);
    }
    self_branch_timer_boundary();
    cached_call(false, sharc::ExecutionMode::strict);
    cached_call(true, sharc::ExecutionMode::strict);
    cached_call(true, sharc::ExecutionMode::fast_fp32);
    StreamedUnits partitioned(StreamedUnits::engine());
    declared_direct_callee(partitioned.builder());
    StreamedUnits spans(StreamedUnits::engine());
    sequential_spans(spans.builder());
    restricted_callee();
    protected_continuations();
    visa_context_transfers();
    cached_memory();
    cached_dag();
    cached_linked_io();
    cached_loop_handoff(true);
    cached_loop_handoff(false);
  });
}
