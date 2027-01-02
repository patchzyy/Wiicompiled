// everything the translator writes for one function: its body, clones with plain arguments and their types.
// part of reader.h, which has the lexer.
#pragma once
#include <deque>
#include <set>

struct Field {
    sv name;
    Ty type;
    bool operator==(const Field &) const = default;
};

// how a clone without CpuContext hands back its values
enum class Results : u8 { None, Value, Pair, Fields };

struct Signature {
    std::vector<Field> parameters; // without names in a declaration
    std::vector<Field> results;
    Results shape = Results::None;
};

struct Definition {
    sv name;
    bool stateFree = false;
    std::optional<bool> profile; // value of gqr_entry_profile in this copy
    size_t body = 0, end = 0;    // tokens, from '{' to after '}'
    Signature signature;
};

struct Unit {
    std::vector<Definition> definitions; // the public function first
    std::vector<sv> aliases;
    std::set<sv> entries; // public functions it may call by name
    std::unordered_map<sv, Signature> signatures; // of every clone this function may call
    sv profiled;                                  // template with one copy per gqr_entry_profile
    std::deque<std::string> names;                // behind the names that are not in the source
};

class UnitReader {
  public:
    explicit UnitReader(const std::vector<Tok> &tokens) : T(tokens) {}

    Unit read() {
        sv entry;
        std::optional<Definition> body;
        std::vector<Definition> profiles, clones;
        while (T[p].k != K_END) {
            if (take("MKW_TRANSLATED_ENTRY")) {
                punct('(');
                if (!entry.empty())
                    fail();
                entry = name();
                punct(')');
            } else if (take("struct")) {
                structure();
            } else if (take("template")) {
                punct('<');
                word("bool");
                word("gqr_entry_profile");
                punct('>');
                for (sv part : {"MKW_PPC_NO_INLINE", "static", "void", "MKW_TRANSLATED_BODY_CALL"})
                    word(part);
                if (!unit.profiled.empty())
                    fail();
                unit.profiled = name();
                context();
                Definition copy;
                block(copy);
                for (bool profile : {true, false}) {
                    copy.profile = profile;
                    copy.name = unit.names.emplace_back(std::string(unit.profiled) + (profile ? "_true" : "_false"));
                    profiles.push_back(copy);
                }
            } else {
                word("extern");
                if (T[p].k != K_STR || T[p++].s != "\"C\"")
                    fail();
                if (is("void") && is("MKW_TRANSLATED_BODY_CALL", 1)) {
                    p += 2;
                    if (body)
                        fail();
                    body.emplace();
                    word("MKW_TRANSLATED_BODY");
                    punct('(');
                    body->name = name();
                    punct(')');
                    context();
                    block(*body);
                } else if (is("void") && T[p + 1].k == K_ID && T[p + 2].k == K_P && T[p + 2].p == '(') {
                    ++p;
                    const sv symbol = name();
                    if (is("ctx", 3)) { // (CpuContext* ctx); only a declaration has no MKW_RESTRICT
                        punct('(');
                        word("CpuContext");
                        punct('*');
                        word("ctx");
                        punct(')');
                        punct(';');
                        unit.entries.insert(symbol);
                        continue;
                    }
                    unit.aliases.push_back(symbol);
                    context();
                    punct('{');
                    word(entry);
                    punct('(');
                    word("ctx");
                    punct(')');
                    punct(';');
                    punct('}');
                } else {
                    clone(clones);
                }
            }
        }
        if (!body || body->name != entry)
            throw Bail{"no function body"};
        unit.entries.insert(entry);
        unit.definitions.push_back(std::move(*body));
        for (auto *more : {&profiles, &clones})
            unit.definitions.insert(unit.definitions.end(), more->begin(), more->end());
        return std::move(unit);
    }

  private:
    const std::vector<Tok> &T;
    size_t p = 0;
    Unit unit;
    std::unordered_map<sv, std::vector<Field>> structs;

    [[noreturn]] void fail() const { throw Bail{"unexpected declaration: " + std::string(T[p].s.substr(0, 40))}; }
    bool is(sv text, size_t ahead = 0) const {
        return p + ahead < T.size() && T[p + ahead].k == K_ID && T[p + ahead].s == text;
    }
    bool take(sv text) {
        bool found = is(text);
        p += found;
        return found;
    }
    void word(sv text) {
        if (!take(text))
            fail();
    }
    bool takePunct(u16 c) {
        bool found = T[p].k == K_P && T[p].p == c;
        p += found;
        return found;
    }
    void punct(u16 c) {
        if (!takePunct(c))
            fail();
    }
    sv name() {
        if (T[p].k != K_ID)
            fail();
        return T[p++].s;
    }
    Ty value() {
        if (take("uint32_t"))
            return T_U32;
        word("PPC_FPR");
        return T_F64;
    }
    void context() { // (CpuContext* MKW_RESTRICT ctx)
        punct('(');
        word("CpuContext");
        punct('*');
        word("MKW_RESTRICT");
        word("ctx");
        punct(')');
    }
    void block(Definition &definition) {
        definition.body = p;
        punct('{');
        for (int depth = 1; depth; ++p) {
            if (T[p].k == K_END)
                fail();
            if (T[p].k == K_P)
                depth += (T[p].p == '{') - (T[p].p == '}');
        }
        definition.end = p;
    }
    void structure() {
        sv type = name();
        std::vector<Field> fields;
        punct('{');
        while (!takePunct('}')) {
            Ty ty = value();
            fields.push_back({name(), ty});
            punct(';');
        }
        punct(';');
        if (fields.empty())
            fail();
        auto [known, added] = structs.try_emplace(type, fields);
        if (!added && known->second != fields)
            fail();
    }
    void clone(std::vector<Definition> &clones) {
        if (!take("MKW_PPC_NO_INLINE"))
            take("MKW_PPC_ALWAYS_INLINE_BODY");
        Signature signature;
        if (take("uint64_t")) {
            signature.shape = Results::Value;
            signature.results = {{{}, T_U64}};
        } else if (take("MkwStateFreeResult2")) {
            signature.shape = Results::Pair;
            signature.results = {{{}, T_U64}, {{}, T_U64}};
        } else if (!take("void")) {
            auto known = structs.find(T[p].s);
            if (T[p].k != K_ID || known == structs.end())
                fail();
            ++p;
            signature.shape = Results::Fields;
            signature.results = known->second;
        }
        word("MKW_STATE_FREE_CALL");
        sv symbol = name();
        punct('(');
        if (!takePunct(')')) {
            do {
                Ty ty = value();
                signature.parameters.push_back({T[p].k == K_ID ? name() : sv(), ty});
            } while (takePunct(','));
            punct(')');
        }
        auto [known, added] = unit.signatures.try_emplace(symbol, signature);
        auto same = [](const Field &a, const Field &b) { return a.type == b.type; };
        const auto &before = known->second;
        if (!added && (before.shape != signature.shape || before.results != signature.results ||
                       !std::equal(before.parameters.begin(), before.parameters.end(), signature.parameters.begin(),
                                   signature.parameters.end(), same)))
            fail();
        if (takePunct(';'))
            return;
        Definition definition;
        definition.name = symbol;
        definition.stateFree = true;
        for (const auto &parameter : signature.parameters)
            if (parameter.name.empty())
                fail();
        definition.signature = std::move(signature);
        block(definition);
        clones.push_back(std::move(definition));
    }
};

inline Unit read_unit(const std::vector<Tok> &tokens) {
    return UnitReader(tokens).read();
}
