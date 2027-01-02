// where execution proves that an operation ran. only the audit asks for this
#pragma once
#include "x64.h"
#include <compare>

// code that proves something when it runs, as offsets in the text
struct Proof {
    u32 at;
    u32 slow; // and this did not run in the same trial, 0 = it does not matter
    auto operator<=>(const Proof &) const = default;
};

// g(op, path, proof) for every operation that has such a place, in the order of the code.
// reaching a place has to mean that the operation ran:
// - a run of ops shares the place of its first code. labels, branches and whatever may call out end a run
// - with a slow path it is the code behind the last way into it, the slow path alone proves nothing.
//   without code there the fast result was kept when the op ran and its slow path did not
// - an op without any code needs code of the same run next to it. otherwise it has no place
template <class G> void each_place(const Back &back, G g) {
    std::vector<const Back::Trace *> waiting; // no code yet
    bool open = false;
    u32 place = 0;
    auto end = [&] {
        open = false;
        waiting.clear();
    };
    auto start = [&](u32 at) {
        open = true;
        place = at;
        for (const auto *t : waiting)
            g(t->op, t->path, Proof{place, 0});
        waiting.clear();
    };
    for (size_t i = 0; i < back.traces.size(); ++i) {
        const auto &t = back.traces[i];
        const u32 first = back.marks.at(i * 3), past = back.marks.at(i * 3 + 1), last = back.marks.at(i * 3 + 2);
        if (t.op < 0 || back.F.ops[t.op].code == O_LABEL) {
            end();
            continue;
        }
        if (past != first) {
            // the address behind a check at the end is the next op's, and the slow path returns there
            if (past != last) {
                start(past);
                g(t.op, t.path, Proof{place, 0});
            } else if (t.slow >= 0) {
                if (!open)
                    start(first);
                g(t.op, t.path, Proof{place, back.labels.at(size_t(t.slow))});
            }
            end();
            continue;
        }
        if (first != last && !open)
            start(first);
        if (open)
            g(t.op, t.path, Proof{place, 0});
        else
            waiting.push_back(&t);
        if (t.leaves)
            end();
    }
}
