"""the functions of the runtime that take the place of a game's. the runtime registers them while it starts, and the
test registers stand-ins for them with the same macro, so lookups and indirect calls find what they find in a game."""
import re
import struct
from dataclasses import dataclass

from common import need

# the same names as GeneratedMarkers.cs
NAMES = r"\s*\(\s*([\w:~+]+)\s*,\s*([A-Za-z_]\w*)\s*"
REGISTERED = re.compile(r"\bREGISTER_(NATIVE|TRANSLATED)_(?:FUNCTION(?:_AS)?|WRAPPER_AS|REPLACEMENT_AS)" + NAMES + r"\)")
OVERRIDE = re.compile(r"\bPPC_NATIVE_OVERRIDE(_VOID)?" + NAMES + r",")
OVERRIDES = re.compile(r"\bPPC_NATIVE_OVERRIDE(?:(_VOID)" + NAMES + r"|" + NAMES + r",\s*([\w ]+?)\s*),\s*\(([^()]*)\)\s*,")
NOISE = re.compile(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"', re.S)
SYMBOL = re.compile(r"^GUEST_SYMBOL\((.+), 0x([0-9A-F]{8})u\)$", re.M)
CONTEXT = "CpuContext*"
SOURCES = {".cpp", ".h", ".hpp"}


@dataclass(frozen=True)
class Registration:
    symbol: str         # its name in MAP.txt
    name: str
    translated: bool    # stands for the translated function instead of winning from it
    result: str
    parameters: tuple   # types


def types(parameters):
    result = []
    for parameter in filter(None, (p.strip() for p in parameters.split(","))):
        kind = re.fullmatch(r"(?:const\s+)?(\w+(?:\s*\*)?)\s*\w*", parameter)
        need(kind, f"cannot read the parameter {parameter!r} of a native")
        result.append(re.sub(r"\s", "", kind[1]))
    return tuple(result)


def read_registrations(text):
    """every registration in one source file."""
    text = NOISE.sub(lambda match: '""' if match[0][0] == '"' else " ", text)
    result = []
    for match in OVERRIDES.finditer(text):
        symbol, name = (match[2], match[3]) if match[1] else (match[4], match[5])
        result.append(Registration(symbol, name, False, match[6] or "void", types(match[7])))
    need(len(result) == len(OVERRIDE.findall(text)), "cannot read every PPC_NATIVE_OVERRIDE")
    for kind, symbol, name in REGISTERED.findall(text):
        found = re.findall(r"\b(\w+)\s+" + name + r"\s*\(([^()]*)\)\s*(?:noexcept\s*)?\{", text)
        need(len(found) == 1, f"{name} is registered, but {len(found)} functions have that name")
        result.append(Registration(symbol, name, kind == "TRANSLATED", found[0][0], types(found[0][1])))
    for entry in result:
        need(CONTEXT not in entry.parameters or len(entry.parameters) == 1, f"{entry.name} takes more than the context")
    return result


def sources(runtime, game):
    """the files a build for this game compiles."""
    for path in sorted(p for p in (runtime / "src").rglob("*") if p.suffix in SOURCES and p.is_file()):
        parts = path.relative_to(runtime / "src").parts
        if parts[0] != "games" or parts[1] == game and (len(parts) == 3 or parts[2] == "src"):
            yield path


def read_game(data):
    """the game's id, the further addresses of a symbol and the natives a mod switched off, from game_data.bin."""
    need(len(data) >= 80, "game_data.bin is cut off")
    words = struct.unpack_from("<20I", data)
    need(words[6] == 1 and words[7] == len(data), "game_data.bin has another format")

    def table(index, size):
        offset, count = words[index:index + 2]
        need(offset + count * size * 4 <= len(data), "game_data.bin is cut off")
        return [struct.unpack_from(f"<{size}I", data, offset + i * size * 4) for i in range(count)]
    copies = [(data[text:data.index(0, text)].decode(), address) for text, address in table(14, 2)]
    return data[:6].decode("ascii"), copies, [address for address, in table(18, 1)]


def stand_ins(registrations, symbols, copies, disabled):
    """the c++ that registers them. symbols: what guest_symbols.inc names."""
    unknown = sorted({entry.symbol for entry in registrations} - symbols)
    need(not unknown, f"guest_symbols.inc was made for another runtime, it lacks {unknown[:3]}")
    lines = ['#include "exam.h"', '#include "abi_bridge.h"', "", "namespace {"]
    for index, entry in enumerate(registrations):
        # the runtime ignores the result of a function that gets the context
        if entry.parameters == (CONTEXT,):
            lines.append(f'void native{index}(CpuContext* context) {{ Exam::NativeContext("{entry.name}", context); }}')
        else:
            names = [f"a{i}" for i in range(len(entry.parameters))]
            parameters = ", ".join(f"{kind} {name}" for kind, name in zip(entry.parameters, names))
            arguments = ", ".join([f'"{entry.name}"', *names])
            lines.append(f"{entry.result} native{index}({parameters}) {{ return Exam::Native<{entry.result}>({arguments}); }}")
        macro = "REGISTER_TRANSLATED_FUNCTION" if entry.translated else "REGISTER_NATIVE_FUNCTION"
        lines.append(f"{macro}({entry.symbol}, native{index});")
    lines += ["} // namespace", "", "std::span<const GuestSymbolCopy> GuestSymbolCopies() {",
              "    static const GuestSymbolCopy copies[] = {",
              *(f'        {{"{name}", 0x{address:08X}u}},' for name, address in copies), "        {nullptr, 0}};",
              f"    return {{copies, {len(copies)}}};", "}", "bool IsNativeDisabled(uint32_t address) {",
              "    switch (address) {", *(f"    case 0x{address:08X}u:" for address in sorted(set(disabled))),
              *(["        return true;"] if disabled else []), "    default: return false;", "    }", "}", ""]
    return "\n".join(lines)


def write(runtime, generated, output):
    game, copies, disabled = read_game((generated / "game_data.bin").read_bytes())
    registrations = [entry for path in sources(runtime, game[:3])
                     for entry in read_registrations(path.read_text(encoding="utf-8"))]
    need(registrations, "the runtime registers nothing")
    symbols = {name for name, _ in SYMBOL.findall((generated / "guest_symbols.inc").read_text(encoding="utf-8"))}
    output.write_text(stand_ins(registrations, symbols, copies, disabled), encoding="utf-8", newline="\n")
