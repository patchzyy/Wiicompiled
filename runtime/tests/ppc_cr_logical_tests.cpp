#include "isa/ppc_isa_cr.h"
#include "isa/ppc_isa_int.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <initializer_list>
#include <stdexcept>

namespace {

void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

double FromBits(uint64_t bits) {
    double value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// Every compare outcome, including quiet and signaling NaNs of both signs, must set the same CR field
// as the branchy NaN-first form, and leave the other seven fields alone.
void CheckFloatCompare() {
    const uint64_t patterns[] = {
        0x0000000000000000ull, 0x8000000000000000ull, 0x0000000000000001ull, 0x8000000000000001ull,
        0x000FFFFFFFFFFFFFull, 0x0010000000000000ull, 0x3FF0000000000000ull, 0xBFF0000000000000ull,
        0x3FF0000000000001ull, 0x7FEFFFFFFFFFFFFFull, 0x7FF0000000000000ull, 0xFFF0000000000000ull,
        0x7FF8000000000000ull, 0xFFF8000000000000ull, 0x7FF0000000000001ull, 0xFFF4000000000000ull,
        0x47EFFFFFE0000000ull, 0x3810000000000000ull, 0x36A0000000000000ull,
    };
    for (uint64_t left : patterns)
    for (uint64_t right : patterns)
    for (int field = 0; field < 8; ++field)
    for (uint32_t seed : {0u, 0xFFFFFFFFu, 0xA5C39678u}) {
        const double a = FromBits(left);
        const double b = FromBits(right);
        const uint32_t value = (std::isnan(a) || std::isnan(b)) ? 0x1u :
            ((a < b ? 0x8u : 0u) | (a > b ? 0x4u : 0u) | (a == b ? 0x2u : 0u));
        const int shift = (7 - field) * 4;
        const uint32_t expected = (seed & ~(0xFu << shift)) | (value << shift);
        uint32_t cr = seed;
        SetCRFloatResident(cr, field, a, b);
        Require(cr == expected, "resident CR float compare");
    }
}

template<typename T>
void CheckIntegerCompare() {
    constexpr uint32_t values[] = {0, 1, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu};
    for (T a : values)
    for (T b : values)
    for (int field = 0; field < 8; ++field)
    for (uint32_t xer : {0x7FFFFFFFu, 0x80000000u})
    for (uint32_t seed : {0u, 0xFFFFFFFFu, 0xA5C39678u}) {
        const uint32_t flags = ((a < b) << 3) | ((a > b) << 2) | ((a == b) << 1) | (xer >> 31);
        const int shift = (7 - field) * 4;
        uint32_t cr = seed;
        SetCRResident(cr, xer, field, a, b);
        Require(cr == ((seed & ~(15u << shift)) | (flags << shift)), "resident CR integer compare");
        uint32_t branchCr = seed;
        SetCRResident(branchCr, xer, field, flags & 0xEu);
        Require(branchCr == cr, "an integer branch result preserves SO and untouched fields");
    }
}

void CheckLogical() {
    constexpr uint32_t truth[8][4] = {
        {1, 0, 0, 0}, {0, 0, 1, 0}, {0, 1, 1, 0}, {1, 1, 1, 0},
        {0, 0, 0, 1}, {1, 0, 0, 1}, {1, 0, 1, 1}, {0, 1, 1, 1}
    };
    for (uint32_t op = 0; op < 8; ++op)
    for (uint32_t ba = 0; ba < 32; ++ba)
    for (uint32_t bb = 0; bb < 32; ++bb)
    for (uint32_t bt = 0; bt < 32; ++bt)
    for (uint32_t seed : {0u, 0xFFFFFFFFu, 0xA5C39678u, 0x5A3C6987u})
    for (uint32_t bits = 0; bits < 4; ++bits) {
        const uint32_t aMask = 1u << (31u - ba);
        const uint32_t bMask = 1u << (31u - bb);
        uint32_t initial = (seed & ~aMask) | ((bits & 2u) ? aMask : 0u);
        initial = (initial & ~bMask) | ((bits & 1u) ? bMask : 0u);
        const uint32_t a = (initial >> (31u - ba)) & 1u;
        const uint32_t b = (initial >> (31u - bb)) & 1u;
        const uint32_t mask = 1u << (31u - bt);
        const uint32_t expected = (initial & ~mask) | (truth[op][a * 2u + b] ? mask : 0u);
        Require(PpcCrLogicalResident(initial, op, bt, ba, bb) == expected, "resident CR logical truth table");
    }
}

void CheckWordShifts() {
    struct Case { uint32_t value; int amount; uint32_t slw, srw, sraw; };
    constexpr Case cases[] = {
        {0x80000001u,  0, 0x80000001u, 0x80000001u, 0x80000001u},
        {0x80000001u,  1, 0x00000002u, 0x40000000u, 0xC0000000u},
        {0x80000001u, 31, 0x80000000u, 0x00000001u, 0xFFFFFFFFu},
        {0x80000001u, 32, 0u, 0u, 0xFFFFFFFFu},
        {0x7FFFFFFFu, 32, 0u, 0u, 0u},
        {0x80000001u, 63, 0u, 0u, 0xFFFFFFFFu},
        {0x80000001u, 64, 0x80000001u, 0x80000001u, 0x80000001u},
        {0x80000001u, 65, 0x00000002u, 0x40000000u, 0xC0000000u},
        {0x80000001u, -32, 0u, 0u, 0xFFFFFFFFu},
    };
    for (const auto& test : cases) {
        const auto amount = static_cast<uint32_t>(test.amount);
        Require(PPC_Slw(test.value, amount) == test.slw, "slw result");
        Require(PPC_Srw(test.value, amount) == test.srw, "srw result");
        Require(PPC_Sraw(test.value, amount) == test.sraw, "sraw result");
        Require(ArithmeticShiftRight(static_cast<int32_t>(test.value), test.amount) ==
                static_cast<int32_t>(test.sraw), "signed arithmetic shift result");
    }
}

void CheckNorCr0() {
    struct Case { uint32_t left, right, result, cr0; };
    constexpr Case cases[] = {
        {0u, 0u, 0xFFFFFFFFu, 8u},
        {0x80000000u, 0u, 0x7FFFFFFFu, 4u},
        {0xFFFFFFFFu, 0u, 0u, 2u},
        {0x7FFFFFFFu, 0u, 0x80000000u, 8u},
        {0x80000000u, 0x7FFFFFFEu, 1u, 4u},
        {0xAAAAAAAAu, 0x55555555u, 0u, 2u}
    };
    for (const auto& test : cases)
    for (uint32_t xer : {0u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu}) {
        const uint32_t result = ~(test.left | test.right);
        Require(result == test.result, "nor result");
        uint32_t cr = 0xF5A39678u;
        SetCRResident(cr, xer, 0, static_cast<int32_t>(result), int32_t{0});
        const uint32_t expected = ((test.cr0 | (xer >> 31)) << 28) | 0x05A39678u;
        Require(cr == expected, "nor CR0 LT/GT/EQ/SO and other fields");
        Require(GetCRBitResident(cr, 0, 0) == (test.cr0 == 8u), "nor LT branch");
        Require(GetCRBitResident(cr, 0, 1) == (test.cr0 == 4u), "nor GT branch");
        Require(GetCRBitResident(cr, 0, 2) == (test.cr0 == 2u), "nor EQ branch");
        Require(GetCRBitResident(cr, 0, 3) == ((xer >> 31) != 0), "nor SO branch");
    }
}

}

int main() {
    try {
        CheckLogical();
        CheckWordShifts();
        CheckNorCr0();
        CheckIntegerCompare<int32_t>();
        CheckIntegerCompare<uint32_t>();
        CheckFloatCompare();
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
