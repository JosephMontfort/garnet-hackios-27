#include "hakios-metal/pm4.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstring>

namespace hakios::metal::pm4 {

Header decode(uint32_t word) {
    Header h;
    switch (word >> 28) {
    case 4:
        h.count = word & 0x7f;
        h.reg = (word >> 8) & 0x3ffff;
        if (((word >> 7) & 1) == oddParity(h.count) && ((word >> 27) & 1) == oddParity(h.reg)) {
            h.kind = Header::kRegisters;
        }
        break;
    case 7:
        h.count = word & 0x3fff;
        h.opcode = (word >> 16) & 0x7f;
        if (((word >> 15) & 1) == oddParity(h.count) && ((word >> 23) & 1) == oddParity(h.opcode)) {
            h.kind = Header::kCommand;
        }
        break;
    default:
        break;
    }
    return h;
}

std::vector<std::pair<uint32_t, uint32_t>> ibRuns(const std::vector<uint32_t>& words, uint32_t max) {
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    uint32_t start = 0;
    for (size_t i = 0; i < words.size();) {
        const size_t next = i + 1 + decode(words[i]).count;   // (a packet is at most 1 + kMaxType7Count words, far below MAX)
        if (next - start > max) {
            runs.emplace_back(start, uint32_t(i - start));
            start = uint32_t(i);
        }
        i = next;
    }
    if (start < words.size()) runs.emplace_back(start, uint32_t(words.size() - start));
    return runs;
}

void Stream::command(uint32_t opcode, uint32_t count) {
    assert(count <= kMaxType7Count);
    ready();
    words_.push_back(type7(opcode, count));
}

// (the words appended by hand: a draw's state is some hundred short register packets built and taken apart again by
// appendGrouped, and push_back then a range insert for each was a sixth of what encoding a draw cost)
// a header and its words at the end: room made once, the words copied in without being zeroed first (a resize's
// zeroes, then the copy over them, were a draw call's __bzero, smp2)
static inline void append(std::vector<uint32_t>& words, uint32_t header, const uint32_t* values, size_t n) {
    const size_t at = words.size();
    if (__builtin_expect(at + 1 + n > words.capacity(), 0)) words.reserve(std::max<size_t>(512, std::max(2 * words.capacity(), at + 1 + n)));
    words.push_back(header);
    if (n == 1) {
        words.push_back(values[0]);
    } else if (n == 2) {
        words.push_back(values[0]);
        words.push_back(values[1]);
    } else if (n != 0) {
        words.insert(words.end(), values, values + n);
    }
}

namespace {
std::atomic<bool> gA7xx{false};

struct Move {
    uint32_t a6xx, count, a7xx;
};

constexpr Move kMoves[] = {
    {0x9980, 1, 0x9107},   // PC_RASTER_CNTL
    {0x9981, 1, 0x9809},   // PC_POLYGON_MODE
    {0x9216, 1, 0x9305},   // VPC_SO_CNTL (A6xx 0x9216 -> A7xx 0x9305)
    {0xacc0, 1, 0xa9bf},   // SP_2D_DST_FORMAT
    {0xb4c0, 13, 0xb2c0},  // SP_PS_2D_SRC_INFO .. SP_PS_2D_SRC_FLAGS_PITCH (0xb4c0-0xb4cc)
    {0xb4d1, 1, 0xab21},   // SP_WINDOW_OFFSET
    {0xb800, 1, 0xa827},   // HLSQ_VS_CNTL (SP_VS_CONST_CONFIG)
    {0xb801, 1, 0xa83f},   // HLSQ_HS_CNTL
    {0xb802, 1, 0xa867},   // HLSQ_DS_CNTL
    {0xb803, 1, 0xa898},   // HLSQ_GS_CNTL
    {0xb980, 1, 0xa9c6},   // HLSQ_FS_CNTL_0
    {0xb981, 1, kDropRegister},   // HLSQ_UNKNOWN_B981
    {0xb982, 5, 0xa9c7},   // HLSQ_CONTROL_1_REG .. HLSQ_CONTROL_5_REG
    {0xb987, 1, 0xa9cd},   // HLSQ_CS_CNTL
    {0xb990, 7, 0xa9d4},   // HLSQ_CS_NDRANGE_0 .. 6
    {0xb997, 1, kDropRegister},   // HLSQ_CS_CNTL_0
    {0xb998, 1, kDropRegister},   // HLSQ_CS_CNTL_1
    {0xb999, 3, 0xa9dc},   // HLSQ_CS_KERNEL_GROUP_X .. Z
    {0xa9f2, 2, 0xa9f8},   // SP_CS_IBO / SP_CS_UAV_BASE (A6xx 0xa9f2 -> A7xx 0xa9f8)
    {0xb9d0, 1, kDropRegister},   // HLSQ_CS_CTRL_REG1
    {0xbb08, 1, 0xab1f},   // HLSQ_INVALIDATE_CMD
    {0xbb10, 1, 0xab03},   // HLSQ_FS_CNTL (SP_PS_CONST_CONFIG)
    {0xbb11, 1, kDropRegister},   // HLSQ_SHARED_CONSTS
    {0xbe00, 2, kDropRegister},   // HLSQ_UNKNOWN_BE00, BE01
    {0xbe04, 1, kDropRegister},   // HLSQ_DBG_ECO_CNTL
    {0xb605, 1, kDropRegister},   // TPL1_UNKNOWN_B605
    {0x8a00, 1, kDropRegister},   // RB_UNKNOWN_8A00
    {0x8a10, 1, kDropRegister},   // RB_UNKNOWN_8A10
    {0x8a20, 1, kDropRegister},   // RB_UNKNOWN_8A20
    {0x8a30, 1, kDropRegister},   // RB_UNKNOWN_8A30
    {0x9210, 2, kDropRegister},   // VPC_UNKNOWN_9210, 9211
    {0x9805, 1, kDropRegister},   // PC_POWER_CNTL
    {0xa0f8, 1, kDropRegister},   // VFD_POWER_CNTL
};
}  // namespace

uint32_t a7xxRegister(uint32_t reg) {
    for (const Move& m : kMoves) {
        if (reg >= m.a6xx && reg < m.a6xx + m.count) {
            return m.a7xx == kDropRegister ? kDropRegister : m.a7xx + (reg - m.a6xx);
        }
    }
    return reg;
}

void setA7xx(bool on) { gA7xx.store(on); }
bool isA7xx() { return gA7xx.load(std::memory_order_relaxed); }

static void put(std::vector<uint32_t>& words, uint32_t reg, const uint32_t* values, uint32_t count) {
    while (count > 0) {
        uint32_t n = count < kMaxType4Count ? count : kMaxType4Count;
        append(words, type4(reg, n), values, n);
        reg += n;
        values += n;
        count -= n;
    }
}

void Stream::registers(uint32_t reg, const uint32_t* values, uint32_t count) {
    // more than a header can count goes as several packets, each starting where the one before stopped
    ready();
    if (isA7xx()) {
        uint32_t i = 0;
        while (i < count) {
            const uint32_t to = a7xxRegister(reg + i);
            if (to == kDropRegister) {
                i++;
                continue;
            }
            uint32_t n = 1;
            while (i + n < count && a7xxRegister(reg + i + n) == to + n) n++;
            put(words_, to, values + i, n);
            i += n;
        }
        return;
    }
    put(words_, reg, values, count);
}

void Stream::nop(uint32_t words) {
    command(kNop, words);
    words_.insert(words_.end(), words, 0u);
}

void Stream::waitForIdle() { command(kWaitForIdle, 0); }
void Stream::waitMemWrites() { command(kWaitMemWrites, 0); }
void Stream::waitForMe() { command(kWaitForMe, 0); }

void Stream::memWrite(uint64_t a, const uint32_t* values, uint32_t count) {
    while (count > 0) {
        uint32_t n = count < kMaxType7Count - 2 ? count : kMaxType7Count - 2;
        command(kMemWrite, 2 + n);
        address(a);
        words_.insert(words_.end(), values, values + n);
        a += 4ull * n;
        values += n;
        count -= n;
    }
}

void Stream::memcpy(uint64_t destination, uint64_t source, uint32_t words) {
    command(kMemcpy, 5);
    words_.push_back(words);
    address(source);
    address(destination);
}

void Stream::indirect(uint64_t a, uint32_t words) {
    command(kIndirectBuffer, 3);
    address(a);
    words_.push_back(words);
}

void Stream::setPseudoReg(uint32_t index, uint64_t value) {
    command(kSetPseudoReg, 3);
    words_.push_back(index);
    words_.push_back(uint32_t(value));
    words_.push_back(uint32_t(value >> 32));
}

void Stream::packet(uint32_t opcode, const uint32_t* words, uint32_t count) {
    assert(count <= kMaxType7Count);
    ready();
    append(words_, type7(opcode, count), words, count);
}

}  // namespace hakios::metal::pm4
