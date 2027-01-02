// every dsp instruction as a finished function: generic knowledge of the sound chip, part of the runtime.
// PART 0-11: the words below 0x3000, 1024 each. PART 12: the 256 parallel moves and the 224 instructions they combine
// with.
#include "dsp/execute.h"
#include <cstddef>
#include <utility>
namespace WiiDsp {
namespace {
template <u16 Op> void Whole(Core &c) {
    Execute(c, Op);
}
// the caller keeps the pending writes in a 32 byte slot
static_assert(sizeof(WriteBack) <= 32 && alignof(WriteBack) <= 16);
// the same order as Execute: the counter moves first, a parallel move can read it
template <u16 Word> void Move(Core &c, WriteBack *p) {
    ++c.pc;
    *p = Parallel(c, Word);
}
template <u16 Op> void Main(Core &c, const WriteBack *p) {
    if (!Transfer(c, Op) && !Branch(c, Op) && !Arithmetic(c, Op) && !Multiply(c, Op)) {
        c.host->Fault("unknown dsp opcode");
        c.control |= 4;
        return;
    }
    p->Apply(c);
    if (c.r[15] && c.r[14] && c.pc - 1 == c.r[14]) {
        if (--c.r[15])
            c.pc = c.r[12];
        else {
            c.Pop(0);
            c.Pop(2);
            c.Pop(3);
        }
    }
}
template <class F, std::size_t N> struct Table {
    F f[N];
};
} // namespace
static_assert(offsetof(Core, pc) == 72 && offsetof(Core, control) == 74 && offsetof(Core, exceptions) == 76 &&
              offsetof(Core, iram) == 78 && offsetof(Core, irq) == 29532 && offsetof(Core, imageId) == 29544);
#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
#if PART < 12
template <std::size_t... I> constexpr Table<void (*)(Core &), sizeof...(I)> make(std::index_sequence<I...>) {
    return {{&Whole<PART * 1024 + I>...}};
}
extern "C" constexpr auto CAT(dsp_whole_, PART) = make(std::make_index_sequence<1024>{});
#else
// 0x3xxx carries a 7 bit move, everything above an 8 bit one
template <std::size_t... I>
constexpr Table<void (*)(Core &, WriteBack *), sizeof...(I)> moves(std::index_sequence<I...>) {
    return {{&Move < I < 128 ? 0x3000 + I : 0x4000 + (I - 128) > ...}};
}
template <std::size_t... I>
constexpr Table<void (*)(Core &, const WriteBack *), sizeof...(I)> mains(std::index_sequence<I...>) {
    return {{&Main < I < 32 ? 0x3000 + 128 * I : 0x4000 + 256 * (I - 32) > ...}};
}
extern "C" constexpr auto dsp_moves = moves(std::make_index_sequence<128 + 256>{});
extern "C" constexpr auto dsp_mains = mains(std::make_index_sequence<32 + 192>{});
extern "C" const unsigned dsp_irq_offset = offsetof(Core, irq);
#endif
} // namespace WiiDsp
