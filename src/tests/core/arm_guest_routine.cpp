// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <initializer_list>
#include <memory>
#include <catch2/catch_test_macros.hpp>
#include "core/arm/dyncom/arm_dyncom.h"
#include "core/arm/dyncom/arm_dyncom_trans.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/memory.h"

namespace {

constexpr VAddr CodeAddress = Memory::HEAP_VADDR;
constexpr VAddr DataAddress = Memory::HEAP_VADDR + 0x1000;
constexpr VAddr StackTop = Memory::HEAP_VADDR + 0x3000;

class RoutineFixture {
public:
    RoutineFixture()
        : timing(1, 100), memory(system),
          kernel(memory, timing, [] {}, Kernel::MemoryMode::NewProd, 1),
          process(kernel.CreateProcess(kernel.CreateCodeSet("", 0))),
          block(std::make_shared<BufferMem>(0x3000)) {
        MemoryRef ref{block};
        process->vm_manager.MapBackingMemory(CodeAddress, ref, static_cast<u32>(block->GetSize()),
                                             Kernel::MemoryState::Private);
        kernel.SetCurrentProcess(process);
        memory.SetCurrentPageTable(process->vm_manager.page_table);
    }

    Core::GuestRoutineResult Run(std::initializer_list<u32> code, std::array<u32, 3> args,
                                 u32 max_steps = 1000) {
        VAddr address = CodeAddress;
        for (const u32 word : code) {
            memory.Write32(address, word);
            address += 4;
        }
        return Core::RunPrivilegedGuestRoutine(system, memory, CodeAddress, args, StackTop,
                                               max_steps);
    }

    Core::System system;
    Core::Timing timing;
    Memory::MemorySystem memory;
    Kernel::KernelSystem kernel;
    std::shared_ptr<Kernel::Process> process;
    std::shared_ptr<BufferMem> block;
};

} // namespace

TEST_CASE("Privileged guest routines run outside the main CPU", "[core][arm]") {
    RoutineFixture fixture;

    SECTION("arguments and result") {
        const auto result = fixture.Run({0xE0800001, 0xE0800002, 0xE12FFF1E}, {1, 20, 300});
        REQUIRE(result.returned);
        REQUIRE(result.value == 321);
    }

    SECTION("copy loop with interrupts disabled and stack use") {
        fixture.memory.Write32(DataAddress, 0x44332211);
        fixture.memory.Write32(DataAddress + 4, 0x88776655);
        const auto result = fixture.Run(
            {
                0xE92D4010,
                0xF10C01C0,
                0xE4D13001,
                0xE4C03001,
                0xE2522001,
                0x1AFFFFFB,
                0xF10801C0,
                0xE8BD8010,
            },
            {DataAddress + 0x100, DataAddress, 8});
        REQUIRE(result.returned);
        REQUIRE(result.value == DataAddress + 0x108);
        REQUIRE(fixture.memory.Read32(DataAddress + 0x100) == 0x44332211);
        REQUIRE(fixture.memory.Read32(DataAddress + 0x104) == 0x88776655);
    }

    SECTION("changed code is not served from an old translation") {
        REQUIRE(fixture.Run({0xE3A00001, 0xE12FFF1E}, {}).value == 1);
        REQUIRE(fixture.Run({0xE3A00002, 0xE12FFF1E}, {}).value == 2);
    }

    SECTION("endless loops are stopped") {
        const std::size_t cache_top = trans_cache_buf_top;
        REQUIRE_FALSE(fixture.Run({0xEAFFFFFE}, {}, 100).returned);
        REQUIRE(trans_cache_buf_top == cache_top);
    }
}
