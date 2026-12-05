#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

constexpr unsigned MALI_UAPI_JOB_WORDS = 16;
ACTUAL_FLAGS

static std::array<uint64_t, MALI_UAPI_JOB_WORDS>
emit(unsigned registers, unsigned scoreboards, uint64_t stream_addr,
     uint32_t stream_size, uint64_t fence_address) {
    struct {unsigned cs_reg_count, scoreboard_slot_count;} csif = {registers, scoreboards};
    struct Group {uint64_t sync_gpu_va;} group = {fence_address};
    Group *grp = &group;
    const unsigned queue_idx = 0;
    const uint32_t latest_flush = 0x123456;
ACTUAL_REGISTERS
ACTUAL_COMMANDS
    std::array<uint64_t, MALI_UAPI_JOB_WORDS> result;
    memcpy(result.data(), cmds, sizeof(cmds));
    return result;
}

// Independent v10 ABI decoder: CALL's address/length operands are register
// indices at bits 40/32, not an immediate address. MOVE48 writes a register pair.
static void check(const std::array<uint64_t, MALI_UAPI_JOB_WORDS> &words,
                  unsigned registers, uint64_t stream_address, uint32_t stream_size,
                  uint64_t fence_address, bool selfsync, bool nowait) {
    std::array<uint32_t, 256> r;
    r.fill(0xa5a5a5a5);
    unsigned calls = 0, signals = 0, flushes = 0, completion_waits = 0;
    bool called = false;
    auto read64 = [&](unsigned reg) {
        assert(!(reg & 1) && reg + 1 < registers);
        return uint64_t(r[reg]) | uint64_t(r[reg + 1]) << 32;
    };
    for (uint64_t word : words) {
        const unsigned opcode = word >> 56;
        const unsigned dest = (word >> 48) & 255;
        const unsigned address = (word >> 40) & 255;
        const unsigned value = (word >> 32) & 255;
        switch (opcode) {
        case 0:
        case 47:
            break;
        case 1:
            assert(!(dest & 1) && dest + 1 < registers);
            r[dest] = uint32_t(word);
            r[dest + 1] = (word >> 32) & 0xffff;
            break;
        case 2:
            assert(dest < registers);
            r[dest] = uint32_t(word);
            break;
        case 3:
            if (called && ((word >> 16) & 255) == 255)
                ++completion_waits;
            break;
        case 36:
            ++flushes;
            break;
        case 32:
            // All bits outside the opcode and the two register operands are reserved.
            assert((word & 0x00ff0000ffffffffull) == 0);
            assert(address == registers - 4 && value == registers - 2);
            assert(read64(address) == stream_address);
            assert(r[value] == stream_size);
            ++calls;
            called = true;
            // A user stream may use all but the four reserved kernel registers.
            for (unsigned i = 0; i < registers - 4; ++i)
                r[i] = 0xcccccccc;
            break;
        case 51:
            assert(called || selfsync);
            assert(flushes == 2);
            assert(nowait || selfsync || completion_waits == 1);
            assert(read64(address) == fence_address);
            assert(read64(value) == 1);
            ++signals;
            break;
        default:
            assert(!"Unexpected submission wrapper opcode");
        }
    }
    assert(calls == (selfsync ? 0u : 1u) && signals == 1);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const std::string scenario = argv[1];
    gMaliSelfSync = scenario == "selfsync";
    gMaliNoWait = scenario == "nowait";
    const uint64_t fence = 0x780000040ull;
    for (unsigned registers : {64u, 96u, 128u}) {
        for (uint64_t address : {0xfffd8480ull, 0xfff40000ull, 0x200010000ull, 0x7fff01230000ull}) {
            for (uint32_t size : {8u, 288u, 880u}) {
                auto words = emit(registers, 8, address, size, fence);
                check(words, registers, address, size, fence, gMaliSelfSync != 0, gMaliNoWait != 0);
                if (!gMaliSelfSync && registers == 96)
                    assert(words[5] == 0x20005c5e00000000ull);
            }
        }
    }
    puts("PASS: production G610 wrapper calls the exact user stream before its fence");
}
