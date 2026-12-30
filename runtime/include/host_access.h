#pragma once

// a flat guest access is one host instruction. when it traps on a hardware register the page
// can't be opened, so the instruction is finished here: this decodes the plain x86-64 loads and
// stores (and the compares and alu operations a load can fold into), runs the access through
// callbacks and moves on to the next instruction.

#include <cstdint>
#include <cstring>

namespace HostAccess {

struct Registers {
    uint64_t gpr[16]; // in encoding order: ax cx dx bx sp bp si di r8..r15
    uint64_t pc;
    uint32_t flags;
};

inline uint64_t Low(uint64_t value, unsigned size) {
    return size == 8 ? value : value & ((1ull << (size * 8)) - 1);
}

inline uint64_t SignExtend(uint64_t value, unsigned size) {
    const unsigned shift = 64 - size * 8;
    return static_cast<uint64_t>(static_cast<int64_t>(value << shift) >> shift);
}

inline uint64_t Swap(uint64_t value, unsigned size) { return __builtin_bswap64(value) >> (64 - size * 8); }

enum class Alu : unsigned { Add = 0, Or = 1, And = 4, Sub = 5, Xor = 6, Cmp = 7 };

inline uint64_t RunAlu(uint32_t& flags, Alu op, uint64_t a, uint64_t b, unsigned size) {
    const unsigned sign = size * 8 - 1;
    uint64_t result = 0;
    uint64_t overflow = 0;
    bool carry = false;
    bool arithmetic = true;
    switch (op) {
    case Alu::Add:
        result = Low(a + b, size);
        carry = result < a;
        overflow = ~(a ^ b) & (a ^ result);
        break;
    case Alu::Sub:
    case Alu::Cmp:
        result = Low(a - b, size);
        carry = a < b;
        overflow = (a ^ b) & (a ^ result);
        break;
    default:
        result = op == Alu::Or ? a | b : op == Alu::And ? a & b : a ^ b;
        arithmetic = false;
        break;
    }
    constexpr uint32_t arithmeticFlags = 0x8D5; // cf pf af zf sf of
    flags = (flags & ~arithmeticFlags) | (carry ? 1u : 0u) |
            (__builtin_parityll(result & 0xFF) ? 0u : 4u) |
            (arithmetic ? static_cast<uint32_t>((a ^ b ^ result) & 0x10) : 0u) |
            (result == 0 ? 0x40u : 0u) |
            (static_cast<uint32_t>((result >> sign) & 1) << 7) |
            (static_cast<uint32_t>((overflow >> sign) & 1) << 11);
    return result;
}

// load(size) returns and store(size, value) takes the bytes in host order. false leaves the
// registers alone: the instruction is not one of these, or it does not address `fault`.
template <typename Load, typename Store>
bool Complete(Registers& cpu, uint64_t fault, Load load, Store store) {
    const uint8_t* code = reinterpret_cast<const uint8_t*>(cpu.pc);
    const auto next = [&code] { return *code++; };
    const auto immediate = [&code](unsigned size) {
        uint32_t value = 0;
        std::memcpy(&value, code, size);
        code += size;
        return SignExtend(value, size);
    };

    uint8_t byte = next();
    const bool halfword = byte == 0x66;
    if (halfword) byte = next();
    const uint8_t rex = (byte & 0xF0) == 0x40 ? byte : 0;
    if (rex) byte = next();
    unsigned opcode = byte;
    if (opcode == 0x0F) {
        opcode = 0x0F00u | next();
        if (opcode == 0x0F38) opcode = 0x0F3800u | next();
    }

    const uint8_t modrm = next();
    const unsigned mode = modrm >> 6;
    const unsigned field = (modrm >> 3) & 7;
    const unsigned reg = field | ((rex & 4) << 1);
    const unsigned rm = modrm & 7;
    const bool pcRelative = mode == 0 && rm == 5;
    if (mode == 3 || pcRelative) return false;
    uint64_t address = 0;
    bool wideDisplacement = mode == 2;
    if (rm == 4) {
        const uint8_t sib = next();
        const unsigned index = ((sib >> 3) & 7) | ((rex & 2) << 2);
        if (index != 4) address = cpu.gpr[index] << (sib >> 6);
        if (mode == 0 && (sib & 7) == 5) wideDisplacement = true;
        else address += cpu.gpr[(sib & 7) | ((rex & 1) << 3)];
    } else {
        address = cpu.gpr[rm | ((rex & 1) << 3)];
    }
    if (mode == 1) address += immediate(1);
    else if (wideDisplacement) address += immediate(4);
    if (address != fault) return false;

    // without a rex prefix, byte registers 4..7 are ah ch dh bh
    const auto isHighByte = [rex](unsigned index, unsigned size) { return size == 1 && !rex && index >= 4; };
    const auto read = [&](unsigned index, unsigned size) {
        return isHighByte(index, size) ? (cpu.gpr[index - 4] >> 8) & 0xFF : Low(cpu.gpr[index], size);
    };
    const auto write = [&](unsigned index, unsigned size, uint64_t value) {
        if (isHighByte(index, size)) {
            uint64_t& full = cpu.gpr[index - 4];
            full = (full & ~0xFF00ull) | (Low(value, 1) << 8);
        } else if (size >= 4) {
            cpu.gpr[index] = Low(value, size);
        } else {
            cpu.gpr[index] = (cpu.gpr[index] & ~Low(~0ull, size)) | Low(value, size);
        }
    };

    const unsigned wide = (rex & 8) ? 8 : halfword ? 2 : 4;
    const unsigned size = (opcode & 1) ? wide : 1; // for the opcodes that come in both widths
    const unsigned immediateSize = size > 4 ? 4 : size;
    switch (opcode) {
    case 0x88: case 0x89: // mov m, r
        store(size, read(reg, size));
        break;
    case 0x8A: case 0x8B: // mov r, m
        write(reg, size, load(size));
        break;
    case 0xC6: case 0xC7: // mov m, imm
        if (field != 0) return false;
        store(size, Low(immediate(immediateSize), size));
        break;
    case 0x0FB6: case 0x0FB7: // movzx
        write(reg, wide, load(opcode == 0x0FB6 ? 1 : 2));
        break;
    case 0x0FBE: case 0x0FBF: { // movsx
        const unsigned from = opcode == 0x0FBE ? 1 : 2;
        write(reg, wide, SignExtend(load(from), from));
        break;
    }
    case 0x63: // movsxd
        write(reg, wide, SignExtend(load(4), 4));
        break;
    case 0x0F38F0: // movbe r, m
        write(reg, wide, Swap(load(wide), wide));
        break;
    case 0x0F38F1: // movbe m, r
        store(wide, Swap(read(reg, wide), wide));
        break;
    case 0x02: case 0x03: case 0x0A: case 0x0B: case 0x22: case 0x23:
    case 0x2A: case 0x2B: case 0x32: case 0x33: { // op r, m
        const uint64_t left = read(reg, size);
        write(reg, size, RunAlu(cpu.flags, static_cast<Alu>(opcode >> 3), left, load(size), size));
        break;
    }
    case 0x3A: case 0x3B: // cmp r, m
        RunAlu(cpu.flags, Alu::Cmp, read(reg, size), load(size), size);
        break;
    case 0x38: case 0x39: // cmp m, r
        RunAlu(cpu.flags, Alu::Cmp, load(size), read(reg, size), size);
        break;
    case 0x80: case 0x81: case 0x83: { // cmp m, imm
        if (static_cast<Alu>(field) != Alu::Cmp) return false;
        const uint64_t right = Low(immediate(opcode == 0x83 ? 1 : immediateSize), size);
        RunAlu(cpu.flags, Alu::Cmp, load(size), right, size);
        break;
    }
    case 0x84: case 0x85: // test m, r
        RunAlu(cpu.flags, Alu::And, load(size), read(reg, size), size);
        break;
    case 0xF6: case 0xF7: { // test m, imm
        if (field != 0) return false;
        const uint64_t right = Low(immediate(immediateSize), size);
        RunAlu(cpu.flags, Alu::And, load(size), right, size);
        break;
    }
    default:
        return false;
    }
    cpu.pc = reinterpret_cast<uint64_t>(code);
    return true;
}

} // namespace HostAccess
