#pragma once
#include "a64_asm.h"
#include "object.h"
#include "table_reader.h"
#include "target.h"
#include <array>

struct Tables {
    Obj O;
    size_t count = 0;
    std::vector<std::string> registrations;

private:
    struct Declaration {
        bool body;
        bool used;
    };
    std::unordered_map<std::string, Declaration> declarations;

    void header(TableReader &r, bool dispatch) {
        r.line(dispatch ? "// Translator-owned immutable indirect dispatch table; do not edit."
                        : "// Translator-owned bulk registration; do not edit.");
        r.line("#include \"guest_abi/guest_abi.h\"");
        r.line(dispatch ? "#include <iterator>" : "#include <cstddef>");
        while (r.take("extern \"C\" void ")) {
            auto symbol = r.identifier();
            r.line("(CpuContext* ctx);");
            const bool body = r.take("MKW_DECLARE_TRANSLATED_BODY(");
            if (body) {
                r.expect(symbol);
                r.line(");");
            }
            if (!declarations.emplace(symbol, Declaration{body, false}).second)
                r.fail("duplicate declaration " + symbol);
        }
        r.line("namespace {");
    }

    bool readBody(TableReader &r, const std::string &symbol, bool guarded = false) {
        bool body = guarded;
        if (!guarded && r.take(", MKW_TRANSLATED_BODY_POINTER(")) {
            r.expect(symbol);
            r.expect(")");
            body = true;
        }
        const auto it = declarations.find(symbol);
        if (it == declarations.end() || it->second.body != body)
            r.fail("declaration mismatch for " + symbol);
        it->second.used = true;
        return body;
    }

    void footer(TableReader &r) const {
        if (!count)
            r.fail("empty table");
        for (const auto &[symbol, declaration] : declarations)
            if (!declaration.used)
                r.fail("unused declaration " + symbol);
        r.line("} // namespace");
        r.finish();
    }

    void p32(u32 value) { append_value(O.data, value); }
    void p64(u64 value) { append_value(O.data, value); }
    u32 offset() const { return object_offset(O.data.size()); }
    void ptr(u32 symbol, u64 addend = 0) {
        O.rd.push_back({offset(), symbol, ADDR64});
        p64(addend);
    }

    void x(std::initializer_list<u8> bytes) { O.text.insert(O.text.end(), bytes); }
    void relative(u32 symbol, u32 addend = 0) {
        O.rt.push_back({object_offset(O.text.size()), symbol, REL32});
        append_value(O.text, addend);
    }

    void alignText() {
        if (g_arm64)
            Arm(O).align();
        else
            align_bytes(O.text, 16, 0xcc);
    }

    // leaves the rest to a function of the runtime, with an address and a number as its arguments. they are the first
    // two of a host function, or follow the context of an fgc helper.
    void tailCall(const std::string &function, bool helper, u32 symbol, u32 at, u32 number) {
        if (g_arm64) {
            Arm a(O);
            a.address(helper, symbol, at);
            a.movi(helper + 1, number);
            a.jump(function);
            return;
        }
        x({0x48, 0x8d, u8(helper ? 0x35 : g_windows ? 0x0d : 0x3d)});
        relative(symbol, at);
        x({u8(helper || g_windows ? 0xba : 0xbe)});
        append_value(O.text, number);
        x({0xe9});
        relative(O.sym(function));
    }

    void ctor(const char *function, u32 table, u32 length) {
        alignText();
        O.rc.push_back({object_offset(O.ctors.size()), SYM_TEXT, ADDR64});
        append_value(O.ctors, u64(O.text.size()));
        tailCall(function, false, SYM_DATA, table, length);
    }

    static std::string bodyName(const std::string &symbol) {
        return g_windows ? symbol + "_sysv" : symbol;
    }

    void guarded(const std::string &symbol, u32 mask) {
        alignText();
        ptr(SYM_TEXT, O.text.size());
        // the prebuilt helper owns the guard, including exceptional returns.
        tailCall("fgc_guarded_body", true, O.sym(bodyName(symbol)), 0, mask);
    }

    struct Segment {
        u32 offset = 0, first = 0, pages = 0;
    };

    u32 pageTables(TableReader &r, const std::vector<u32> &addresses) {
        // validate page ranges against the actual sorted dispatch entries.
        std::array<Segment, 256> segments{};
        size_t next = 0;
        while (next < addresses.size()) {
            const u32 segment = addresses[next] >> 24;
            const u32 first = (addresses[next] >> 12) & 0xfff;
            auto &desc = segments[segment];
            desc.offset = offset();
            desc.first = first;
            r.expect("const StaticIndirectDispatchPage kPages_");
            if (r.number(16, 2) != segment)
                r.fail("wrong page table segment");
            r.line("[] = {");
            while (next < addresses.size() && (addresses[next] >> 24) == segment) {
                const size_t start = next;
                const u32 page = (segment << 12) + first + desc.pages++;
                while (next < addresses.size() && (addresses[next] >> 12) == page)
                    ++next;
                const u32 length = object_offset(next - start);
                r.expect("    {");
                const u32 index = r.number();
                r.expect("u, ");
                if (r.number() != length || index != (length ? start : 0) || length > 1024)
                    r.fail("page does not match dispatch entries");
                r.line("u, 0u},");
                p32(index);
                p32(length);
            }
            r.line("};");
        }
        r.line("const StaticIndirectDispatchSegment kSegments[256] = {");
        const u32 at = offset();
        for (u32 i = 0; i < segments.size(); ++i) {
            const auto &desc = segments[i];
            if (!desc.pages) {
                r.line("    {nullptr, 0u, 0u},");
                p64(0);
            } else {
                r.expect("    {kPages_");
                if (r.number(16, 2) != i)
                    r.fail("wrong segment reference");
                r.expect(", 0x");
                if (r.number(16, 3) != desc.first)
                    r.fail("wrong first page");
                r.expect("u, ");
                if (r.number() != desc.pages)
                    r.fail("wrong page count");
                r.line("u},");
                ptr(SYM_DATA, desc.offset);
            }
            p32(desc.first | (desc.pages << 16));
            p32(0);
        }
        r.line("};");
        return at;
    }

public:
    bool dispatch(const std::string &text) {
        TableReader r(text, "indirect dispatch");
        header(r, true);
        r.line("const RawDispatchRecord kEntries[] = {");
        std::vector<u32> addresses;
        while (!r.starts("};")) {
            const bool guard = r.take("    MKW_GUARDED_INDIRECT_RECORD(");
            if (!guard)
                r.expect("    {");
            const u32 address = r.hex32();
            if ((address & 3) || (!addresses.empty() && address <= addresses.back()))
                r.fail("unaligned or unordered dispatch address");
            addresses.push_back(address);
            r.expect(guard ? ", " : ", &");
            const auto symbol = r.identifier();
            r.expect(", ");
            const u32 mask = r.hex32();
            if (!guard)
                r.expect(", false");
            const bool body = readBody(r, symbol, guard);
            if ((mask & 0x3fff) || (body && (guard != (mask != 0))))
                r.fail("invalid dispatch guard");
            r.line(guard ? ")," : "},");
            p64(address);
            ptr(O.sym(symbol));
            p64(mask);
            if (body && g_windows)
                ptr(O.sym(bodyName(symbol)));
            else
                p64(0);
            if (guard)
                guarded(symbol, mask);
            else
                p64(0);
        }
        count = addresses.size();
        r.line("};");
        const u32 segments = pageTables(r, addresses);
        r.expect("const StaticIndirectDispatchTable kTable{");
        const auto profile = r.quoted();
        r.expect(", kSegments, kEntries, std::size(kEntries), ");
        const bool clear = r.boolean();
        r.line("};");
        r.line("const StaticIndirectDispatchTableRegistrar kRegistrar(&kTable);");
        footer(r);
        const u32 name = offset();
        O.data.insert(O.data.end(), profile.begin(), profile.end());
        O.data.push_back(0);
        align_bytes(O.data, 8);
        const u32 table = offset();
        ptr(SYM_DATA, name);
        ptr(SYM_DATA, segments);
        ptr(SYM_DATA);
        p64(count);
        p64(clear);
        ctor("_Z35RegisterStaticIndirectDispatchTablePK27StaticIndirectDispatchTable", table, 0);
        return true;
    }

    bool registration(const std::string &text) {
        TableReader r(text, "bulk registration");
        header(r, false);
        r.line("const BulkTranslatedFunctionRecord kRecords[] = {");
        Bytes strings;
        std::vector<u32> nameOffsets;
        while (!r.starts("};")) {
            r.expect("    {");
            const u32 address = r.hex32();
            r.expect(", ");
            const auto name = r.quoted();
            r.expect(", &");
            const auto symbol = r.identifier();
            registrations.push_back(symbol);
            r.expect(", FunctionKind::");
            const bool mod = r.take("ModTranslated");
            if (!mod)
                r.expect("BaseTranslated");
            r.expect(", ");
            const bool preserves = r.boolean();
            r.expect(", ");
            const u32 mask = r.hex32();
            r.expect(", ");
            const u32 priority = r.number();
            r.expect("u, ");
            const u64 module = r.number<u64>();
            r.expect("ull, ");
            const bool dynamic = r.boolean();
            const bool body = readBody(r, symbol);
            r.line("},");
            p64(address);
            nameOffsets.push_back(offset());
            ptr(SYM_DATA, strings.size());
            strings.insert(strings.end(), name.begin(), name.end());
            strings.push_back(0);
            ptr(O.sym(symbol));
            p32(u32(mod) | (u32(preserves) << 8));
            p32(mask);
            p64(priority);
            p64(module);
            p64(dynamic);
            if (body && g_windows)
                ptr(O.sym(bodyName(symbol)));
            else
                p64(0);
            ++count;
        }
        r.line("};");
        r.line("const BulkTranslatedFunctionRegistrar kRegistrar(kRecords, std::size(kRecords));");
        footer(r);
        const u32 base = offset();
        for (u32 pos : nameOffsets) {
            const u64 value = base + object_value<u64>(O.data, pos);
            std::memcpy(O.data.data() + pos, &value, 8);
        }
        O.data.insert(O.data.end(), strings.begin(), strings.end());
        align_bytes(O.data, 8);
        ctor(g_windows ? "_Z31RegisterBulkTranslatedFunctionsPK28BulkTranslatedFunctionRecordy"
                       : "_Z31RegisterBulkTranslatedFunctionsPK28BulkTranslatedFunctionRecordm",
             0, object_offset(count));
        return true;
    }
};
