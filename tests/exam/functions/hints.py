"""what a function wants to see, read from its c++. random registers would rarely get past these tests."""
import re
from dataclasses import dataclass, field
from itertools import product

ROUNDS = 8      # of four trials, one for every way in
MOST = 31       # constants of one function, main.cpp picks with five bits
GUARD = re.compile(r"\b(?:ctx->gqr\[(\d)u?\]|native_gqr(\d)) == 0x([0-9A-Fa-f]{8})u")
COMPARED = re.compile(r"(?:[=!<>]=|[<>]|\bSetCR\w*\([^;\n]*,) static_cast<u?int32_t>\((-?\d+|0x[0-9A-Fa-f]+)u?\)")
STATE_FREE = re.compile(r"\b\w+_statefree\w*")
# all formats without a scale
OTHERS = [store << 16 | load for store, load in product((5, 7, 0, 4, 6), (7, 4, 6, 0, 5))]


@dataclass
class Hints:
    guards: dict = field(default_factory=dict)  # quantization register -> the values the function tests it for
    words: list = field(default_factory=list)   # constants it compares something with

    def add(self, text):
        for first, second, value in GUARD.findall(text):
            values = self.guards.setdefault(int(first or second), [])
            if int(value, 16) not in values:
                values.append(int(value, 16))
        for number in COMPARED.findall(text):
            value = int(number, 0) & 0xFFFFFFFF
            # the small ones turn up by themselves
            if 16 < value < 0xFFFFFFF0 and value not in self.words and len(self.words) < MOST:
                self.words.append(value)

    def rounds(self):
        """the tested registers in every round: half of them as the function wants it, in the others one is wrong.
        both halves get plain, small and callable values, and both ways main.cpp fills ctr."""
        result = []
        for number in range(ROUNDS if self.guards else 0):
            turn = number // 2
            row = {index: values[turn % len(values)] for index, values in sorted(self.guards.items())}
            if (number ^ number >> 1) & 1:
                index = list(row)[turn % len(row)]
                row[index] = next(v for v in OTHERS[turn:] + OTHERS[:turn] if v not in self.guards[index])
            result.append(row)
        return result

    def untried(self, trials):
        """what these trials leave out: (register, value), or None for a value the function doesn't test for."""
        wanted = {(index, value) for index, values in self.guards.items() for value in (*values, None)}
        rounds = self.rounds()
        for row in {number // 4 % ROUNDS for number in trials} if rounds else ():
            wanted -= {(index, value if value in self.guards[index] else None) for index, value in rounds[row].items()}
        return sorted(wanted, key=str)

    def table(self):
        """ExamHints in exam.h."""
        rows = self.rounds()
        mask = sum(1 << index for index in self.guards)
        return [mask, len(self.words), *(value for row in rows for value in row.values()), *self.words]


def read_hints(functions, texts):
    """name -> Hints. texts: the c++ of each function."""
    variants = {variant: text for function, text in zip(functions, texts) for variant in function.variants}
    result = {}
    for function, text in zip(functions, texts):
        hints = result[function.name] = Hints()
        hints.add(text)
        # these run as a part of their caller
        for name in dict.fromkeys(STATE_FREE.findall(text) if "_statefree" in text else ()):
            if name in variants and name not in function.variants:
                hints.add(variants[name])
    return result
