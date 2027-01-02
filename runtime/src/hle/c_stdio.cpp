#include "hle_stubs.h"
#include "hle/guest_printf.h"
#include "memory.h"
#include "runtime_log.h"

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <sstream>
#include <string>

// Hardware boundary used by the translated MetroWerks stdio implementation.
// The original routine forwards completed FILE-buffer writes to UART/EXI or TRK.
// keep __FileWrite, __fwrite, and fwide translated so their buffering,
// orientation, short-write, and return-value semantics remain guest-owned.
extern "C" uint32_t ConsoleWrite_HLE(
    uint32_t handle, uint32_t bufferAddr, uint32_t lengthPtr, uint32_t refCon)
{
    (void)handle;
    (void)refCon;

    if (!lengthPtr) {
        return 1;
    }

    try {
        const uint32_t length = Memory::Read32(lengthPtr);
        if (length == 0) {
            return 0;
        }

        const uint8_t* data = Memory::GetPointer(bufferAddr, length);
        if (!data) {
            Memory::Write32(lengthPtr, 0);
            return 1;
        }

        return 0;
    } catch (const Memory::AccessViolation&) {
        try {
            Memory::Write32(lengthPtr, 0);
        } catch (const Memory::AccessViolation& e) {
            LogMemoryError(RT_TAG_HLE, "__write_console", e);
        }
        return 1;
    }
}

PPC_NATIVE_OVERRIDE(__write_console, ConsoleWrite_HLE, uint32_t,
         (uint32_t handle, uint32_t bufferAddr, uint32_t lengthPtr, uint32_t refCon),
         (handle, bufferAddr, lengthPtr, refCon));

static std::string ReadGuestWideString(uint32_t address)
{
    // msl's default c locale keeps the low byte of each wide character.
    std::string text;
    try {
        for (uint32_t offset = 0; offset < 512 * 2; offset += 2) {
            const uint16_t ch = Memory::Read16(address + offset);
            if (!ch) break;
            text.push_back(static_cast<char>(ch));
        }
    } catch (const Memory::AccessViolation&) {
        return "<invalid_guest_memory>";
    }
    return text;
}

// --------------------------------------------------------------------------
// Shared guest printf formatter used by CPU-context stdio and OSReport paths.
// --------------------------------------------------------------------------
std::string RuntimeHle::FormatGuestPrintf(const std::string& fmt,
                                          size_t& outChars,
                                          const PrintfNext32& next32,
                                          const PrintfNext64& next64,
                                          const PrintfNextDouble& nextDouble,
                                          const PrintfReadString& readString,
                                          bool allowCountStores)
{
    std::ostringstream out;
    outChars = 0;

    auto appendText = [&](const std::string& text) {
        out << text;
        outChars += text.size();
    };

    auto appendChar = [&](char ch) {
        out.put(ch);
        ++outChars;
    };

    size_t i = 0;
    while (i < fmt.size()) {
        if (fmt[i] != '%') {
            appendChar(fmt[i]);
            ++i;
            continue;
        }

        // Handle escaped %%
        if (i + 1 < fmt.size() && fmt[i + 1] == '%') {
            appendChar('%');
            i += 2;
            continue;
        }

        size_t cur = i + 1;
        std::string flags;
        while (cur < fmt.size() && std::strchr("-+ #0", fmt[cur])) {
            flags.push_back(fmt[cur]);
            ++cur;
        }

        // msl emits the rest verbatim when a field exceeds its conversion buffer.
        constexpr int fieldLimit = 510;
        auto parseDecimal = [&](int fallback) {
            if (cur == fmt.size() || fmt[cur] < '0' || fmt[cur] > '9') {
                return fallback;
            }
            int value;
            const auto result = std::from_chars(fmt.data() + cur, fmt.data() + fmt.size(), value);
            cur = result.ptr - fmt.data();
            return result.ec == std::errc{} ? value : std::numeric_limits<int>::max();
        };

        int width = -1;
        if (cur < fmt.size() && fmt[cur] == '*') {
            ++cur;
            int64_t requested = static_cast<int32_t>(next32());
            if (requested < 0) {
                flags.push_back('-');
                requested = -requested;
            }
            width = requested >= fieldLimit ? fieldLimit : static_cast<int>(requested);
        } else {
            width = parseDecimal(-1);
        }
        if (width >= fieldLimit) {
            appendText(fmt.substr(i));
            break;
        }

        int precision = -1;
        if (cur < fmt.size() && fmt[cur] == '.') {
            ++cur;
            if (cur < fmt.size() && fmt[cur] == '*') {
                precision = static_cast<int32_t>(next32());
                ++cur;
            } else {
                precision = parseDecimal(0);
            }
        }

        std::string length;
        if (cur < fmt.size()) {
            if (fmt[cur] == 'h') {
                length.push_back('h');
                ++cur;
                if (cur < fmt.size() && fmt[cur] == 'h') {
                    length.push_back('h');
                    ++cur;
                }
            } else if (fmt[cur] == 'l') {
                length.push_back('l');
                ++cur;
                if (cur < fmt.size() && fmt[cur] == 'l') {
                    length.push_back('l');
                    ++cur;
                }
            } else if (fmt[cur] == 'j' || fmt[cur] == 'z' || fmt[cur] == 't' || fmt[cur] == 'L') {
                length.push_back(fmt[cur]);
                ++cur;
            }
        }

        if (cur >= fmt.size()) {
            appendText(fmt.substr(i));
            break;
        }

        char spec = fmt[cur];
        ++cur;
        const bool wideInteger = length == "ll" || length == "j";
        const bool floatSpec = spec != '\0' && std::strchr("fFeEgGaA", spec);
        const bool invalidFloatLength = !length.empty() && length != "l" && length != "L" &&
            !(length == "hh" && (spec == 'f' || spec == 'F'));
        if ((length == "L" && !floatSpec && spec != 'p') ||
            (floatSpec && invalidFloatLength) ||
            (spec == 'c' && precision >= 0 && length.empty()) ||
            ((spec == 's' || spec == 'c') && !length.empty() && length != "l")) {
            appendText(fmt.substr(i));
            break;
        }

        if (spec == 'p') {
            // msl always includes the prefix, even for a null pointer.
            const bool left = flags.find('-') != std::string::npos;
            const bool zero = !left && flags.find('0') != std::string::npos;
            char address[fieldLimit];
            const int digits = zero ? (width > 3 ? width - 2 : 1) : 8;
            std::snprintf(address, sizeof(address), "0x%.*x", digits, next32());
            const int padding = width - static_cast<int>(std::strlen(address));
            if (!left && padding > 0) appendText(std::string(padding, ' '));
            appendText(address);
            if (left && padding > 0) appendText(std::string(padding, ' '));
            i = cur;
            continue;
        }

        std::ostringstream pieceBuilder;
        pieceBuilder << "%";
        if (!flags.empty()) pieceBuilder << flags;
        if (width >= 0) pieceBuilder << width;
        if (precision >= 0) pieceBuilder << "." << precision;
        // Only the integer conversions keep a length modifier, and only where guest and
        // host agree on it: the guest's l/z/t are 32-bit, and %ls/%lc would make the host
        // read the narrow value passed below as wide characters.
        const bool integerSpec = spec != '\0' && std::strchr("diuxXo", spec) != nullptr;
        std::string hostLength;
        if (integerSpec && (wideInteger || length == "h" || length == "hh"))
            hostLength = wideInteger ? "ll" : length;
        pieceBuilder << hostLength;
        pieceBuilder << spec;
        const std::string piece = pieceBuilder.str();

        bool conversionFailed = false;
        auto appendWithSnprintf = [&](auto value) {
            // msl reserves the original digits and terminator before padding.
            if (integerSpec && (precision >= fieldLimit - 24 || width >= fieldLimit - 24)) {
                const bool alternate = flags.find('#') != std::string::npos;
                const auto raw = (alternate && spec == 'o' ? "%#" : "%") + hostLength + spec;
                char digits[24];
                int count = std::snprintf(digits, sizeof(digits), raw.c_str(), value);
                const bool negative = digits[0] == '-';
                if (negative) --count;
                int requested = precision;
                if (precision < 0 && flags.find('0') != std::string::npos &&
                    flags.find('-') == std::string::npos) {
                    requested = width;
                    if (negative || ((spec == 'd' || spec == 'i') && flags.find_first_of("+ ") != std::string::npos))
                        --requested;
                    if (alternate && (spec == 'x' || spec == 'X')) requested -= 2;
                }
                if (requested >= fieldLimit - count - 1) {
                    conversionFailed = true;
                    return;
                }
            }
            if (floatSpec && precision >= fieldLimit) {
                conversionFailed = true;
                return;
            }
            int needed = std::snprintf(nullptr, 0, piece.c_str(), value);
            if (needed <= 0) {
                return;
            }
            std::string buf(static_cast<size_t>(needed) + 1, '\0');
            std::snprintf(buf.data(), buf.size(), piece.c_str(), value);
            buf.resize(static_cast<size_t>(needed));
            appendText(buf);
        };

        switch (spec) {
            case 's': {
                const uint32_t ptr = next32();
                std::string guest;
                if (ptr) {
                    guest = length == "l" ? ReadGuestWideString(ptr) : readString(ptr);
                }
                appendWithSnprintf(guest.c_str());
                break;
            }
            case 'c': {
                char ch = static_cast<char>(next32() & 0xFF);
                appendWithSnprintf(ch);
                break;
            }
            case 'd':
            case 'i': {
                if (wideInteger) {
                    appendWithSnprintf(static_cast<long long>(next64()));
                } else {
                    int32_t v = static_cast<int32_t>(next32());
                    appendWithSnprintf(v);
                }
                break;
            }
            case 'u':
            case 'x':
            case 'X':
            case 'o': {
                if (wideInteger) {
                    appendWithSnprintf(static_cast<unsigned long long>(next64()));
                } else {
                    uint32_t v = next32();
                    appendWithSnprintf(v);
                }
                break;
            }
            case 'f': case 'F':
            case 'e': case 'E':
            case 'g': case 'G':
            case 'a': case 'A': {
                double v = nextDouble();
                appendWithSnprintf(v);
                break;
            }
            case 'n': {
                uint32_t ptr = next32();
                // msl consumes the hhn pointer without storing anything.
                if (!allowCountStores || !ptr || length == "hh") break;
                if (length == "h") {
                    Memory::Write16(ptr, static_cast<uint16_t>(outChars));
                } else if (wideInteger) {
                    Memory::Write32(ptr + 4, static_cast<uint32_t>(outChars));
                    Memory::Write32(ptr, 0);
                } else {
                    Memory::Write32(ptr, static_cast<uint32_t>(outChars));
                }
                break;
            }
            default: {
                conversionFailed = true;
                break;
            }
        }

        if (conversionFailed) {
            appendText(fmt.substr(i));
            break;
        }
        i = cur;
    }

    return out.str();
}

// WUD_DEBUGPrint: Its retail body only
// performs the compiler-generated variadic prologue and returns; it does not
// format or emit text. Keep it on the ordinary translated path so its guest
// memory effects remain exact without inventing expensive host-side logging.
