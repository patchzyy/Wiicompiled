// WGSL to GLSL translation for the GX2 backend. See wgsl_glsl.hpp.
//
// Pipeline: lex -> parse into an AST -> per stage, walk the entry point and everything it
// reaches, typing expressions as they are emitted. Types are needed for what GLSL spells
// differently: typed local declarations (WGSL infers them), vector comparisons (lessThan),
// select() on vectors, abstract literals (1 becomes 1u, 1 or 1.0 by context) and bitcasts.
//
// Functions that take a storage-buffer pointer are emitted once per storage window they are
// called with (GLSL cannot pass a uniform block by reference).

#include "wgsl_glsl.hpp"

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace mkw::wgsl {
namespace {

struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

[[noreturn]] void fail(const std::string& message) { throw Error(message); }

// ---------------------------------------------------------------------------------------
// Lexer

enum class Tok { End, Ident, Number, Punct };

struct Token {
  Tok kind = Tok::End;
  std::string text;
  int line = 0;
};

bool is_ident_start(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool is_ident_char(char c) { return is_ident_start(c) || (c >= '0' && c <= '9'); }
bool is_digit(char c) { return c >= '0' && c <= '9'; }

std::vector<Token> lex(std::string_view src) {
  static const char* const Puncts[] = {"<<=", ">>=", "->", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||", "+=", "-=",
                                       "*=",  "/=",  "%=", "&=", "|=", "^=", "++", "--"};
  std::vector<Token> out;
  int line = 1;
  size_t i = 0;
  while (i < src.size()) {
    const char c = src[i];
    if (c == '\n') {
      ++line;
      ++i;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\r') {
      ++i;
      continue;
    }
    if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') {
      while (i < src.size() && src[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (c == '/' && i + 1 < src.size() && src[i + 1] == '*') {
      int depth = 1;
      i += 2;
      while (i < src.size() && depth > 0) {
        if (src[i] == '\n') {
          ++line;
        }
        if (src[i] == '/' && i + 1 < src.size() && src[i + 1] == '*') {
          ++depth;
          i += 2;
        } else if (src[i] == '*' && i + 1 < src.size() && src[i + 1] == '/') {
          --depth;
          i += 2;
        } else {
          ++i;
        }
      }
      continue;
    }
    if (is_ident_start(c)) {
      size_t j = i;
      while (j < src.size() && is_ident_char(src[j])) {
        ++j;
      }
      out.push_back({Tok::Ident, std::string(src.substr(i, j - i)), line});
      i = j;
      continue;
    }
    if (is_digit(c) || (c == '.' && i + 1 < src.size() && is_digit(src[i + 1]))) {
      size_t j = i;
      if (c == '0' && j + 1 < src.size() && (src[j + 1] == 'x' || src[j + 1] == 'X')) {
        j += 2;
        while (j < src.size() && (std::isxdigit(static_cast<unsigned char>(src[j])) != 0)) {
          ++j;
        }
      } else {
        while (j < src.size() && (is_digit(src[j]) || src[j] == '.')) {
          ++j;
        }
        if (j < src.size() && (src[j] == 'e' || src[j] == 'E')) {
          ++j;
          if (j < src.size() && (src[j] == '+' || src[j] == '-')) {
            ++j;
          }
          while (j < src.size() && is_digit(src[j])) {
            ++j;
          }
        }
      }
      if (j < src.size() && (src[j] == 'u' || src[j] == 'i' || src[j] == 'f' || src[j] == 'h')) {
        ++j;
      }
      out.push_back({Tok::Number, std::string(src.substr(i, j - i)), line});
      i = j;
      continue;
    }
    bool matched = false;
    for (const char* p : Puncts) {
      const size_t n = std::char_traits<char>::length(p);
      if (src.substr(i, n) == p) {
        out.push_back({Tok::Punct, p, line});
        i += n;
        matched = true;
        break;
      }
    }
    if (!matched) {
      out.push_back({Tok::Punct, std::string(1, c), line});
      ++i;
    }
  }
  out.push_back({Tok::End, "", line});
  return out;
}

// ---------------------------------------------------------------------------------------
// Types

enum class Scalar { None, Bool, I32, U32, F32, AbsInt, AbsFloat };
enum class Kind { Void, Scalar, Vector, Matrix, Array, Struct, Texture, Sampler, Ptr };
enum class TexDim { D2, D2Array, Cube, D3 };

struct Type;
using TypeP = std::shared_ptr<const Type>;

struct Type {
  Kind kind = Kind::Void;
  Scalar scalar = Scalar::None; // Scalar, vector and matrix element; texture sample type.
  int n = 0;                    // Vector size, matrix columns.
  int rows = 0;                 // Matrix rows.
  TypeP elem;                   // Array element, pointer target.
  int count = 0;                // Array length, 0 for runtime-sized.
  std::string name;             // Struct name.
  TexDim dim = TexDim::D2;
  bool depth = false;        // texture_depth_*
  bool multisampled = false; // texture_multisampled_* / texture_depth_multisampled_*
  bool comparison = false;   // sampler_comparison
  std::string space;         // Pointer address space.
};

TypeP make(Type t) { return std::make_shared<const Type>(std::move(t)); }
TypeP void_t() {
  static const TypeP t = make({});
  return t;
}
TypeP scalar_t(Scalar s) {
  Type t;
  t.kind = Kind::Scalar;
  t.scalar = s;
  return make(t);
}
TypeP vec_t(Scalar s, int n) {
  Type t;
  t.kind = Kind::Vector;
  t.scalar = s;
  t.n = n;
  return make(t);
}
TypeP mat_t(int cols, int rows) {
  Type t;
  t.kind = Kind::Matrix;
  t.scalar = Scalar::F32;
  t.n = cols;
  t.rows = rows;
  return make(t);
}
TypeP array_t(TypeP elem, int count) {
  Type t;
  t.kind = Kind::Array;
  t.elem = std::move(elem);
  t.count = count;
  return make(t);
}
TypeP struct_t(const std::string& name) {
  Type t;
  t.kind = Kind::Struct;
  t.name = name;
  return make(t);
}

bool is_abstract(Scalar s) { return s == Scalar::AbsInt || s == Scalar::AbsFloat; }
bool is_int(Scalar s) { return s == Scalar::I32 || s == Scalar::U32 || s == Scalar::AbsInt; }
bool is_float(Scalar s) { return s == Scalar::F32 || s == Scalar::AbsFloat; }

Scalar concrete(Scalar s) {
  if (s == Scalar::AbsInt) {
    return Scalar::I32;
  }
  if (s == Scalar::AbsFloat) {
    return Scalar::F32;
  }
  return s;
}

bool numeric_like(const TypeP& t) {
  return t->kind == Kind::Scalar || t->kind == Kind::Vector || t->kind == Kind::Matrix;
}

bool type_abstract(const TypeP& t) {
  if (t->kind == Kind::Scalar || t->kind == Kind::Vector) {
    return is_abstract(t->scalar);
  }
  if (t->kind == Kind::Array) {
    return type_abstract(t->elem);
  }
  return false;
}

TypeP with_scalar(const TypeP& t, Scalar s) {
  if (t->kind == Kind::Scalar) {
    return scalar_t(s);
  }
  if (t->kind == Kind::Vector) {
    return vec_t(s, t->n);
  }
  if (t->kind == Kind::Array) {
    return array_t(with_scalar(t->elem, s), t->count);
  }
  return t;
}

TypeP concretize(const TypeP& t) {
  if (!type_abstract(t)) {
    return t;
  }
  if (t->kind == Kind::Array) {
    return array_t(concretize(t->elem), t->count);
  }
  return with_scalar(t, concrete(t->scalar));
}

bool same_type(const TypeP& a, const TypeP& b) {
  if (a->kind != b->kind) {
    return false;
  }
  switch (a->kind) {
  case Kind::Scalar:
    return a->scalar == b->scalar;
  case Kind::Vector:
    return a->scalar == b->scalar && a->n == b->n;
  case Kind::Matrix:
    return a->n == b->n && a->rows == b->rows;
  case Kind::Array:
    return a->count == b->count && same_type(a->elem, b->elem);
  case Kind::Struct:
    return a->name == b->name;
  default:
    return true;
  }
}

// The scalar two operands meet at: an abstract one takes the other's type.
Scalar unify(Scalar a, Scalar b) {
  if (a == b) {
    return a;
  }
  if (is_abstract(a) && !is_abstract(b)) {
    return b;
  }
  if (is_abstract(b) && !is_abstract(a)) {
    return a;
  }
  if (is_abstract(a) && is_abstract(b)) {
    return Scalar::AbsFloat; // AbsInt with AbsFloat
  }
  return a; // Mismatched concrete types: WGSL would reject; keep the left one.
}

std::string scalar_glsl(Scalar s) {
  switch (concrete(s)) {
  case Scalar::Bool:
    return "bool";
  case Scalar::I32:
    return "int";
  case Scalar::U32:
    return "uint";
  case Scalar::F32:
    return "float";
  default:
    fail("bad scalar");
  }
}

std::string vec_prefix(Scalar s) {
  switch (concrete(s)) {
  case Scalar::Bool:
    return "b";
  case Scalar::I32:
    return "i";
  case Scalar::U32:
    return "u";
  default:
    return "";
  }
}

// GLSL type spelling, for constructors and declarations without the array suffix.
std::string glsl_type(const TypeP& t) {
  switch (t->kind) {
  case Kind::Void:
    return "void";
  case Kind::Scalar:
    return scalar_glsl(t->scalar);
  case Kind::Vector:
    return vec_prefix(t->scalar) + "vec" + std::to_string(t->n);
  case Kind::Matrix:
    return t->n == t->rows ? "mat" + std::to_string(t->n) : "mat" + std::to_string(t->n) + "x" + std::to_string(t->rows);
  case Kind::Array:
    return glsl_type(t->elem) + "[" + std::to_string(t->count) + "]";
  case Kind::Struct:
    return t->name;
  default:
    fail("type has no GLSL value form");
  }
}

// "T name" or "T name[N]".
std::string glsl_decl(const TypeP& t, const std::string& name) {
  if (t->kind == Kind::Array) {
    std::string suffix;
    TypeP e = t;
    while (e->kind == Kind::Array) {
      if (e->count == 0) {
        fail("runtime-sized array outside a storage buffer");
      }
      suffix += "[" + std::to_string(e->count) + "]";
      e = e->elem;
    }
    return glsl_type(e) + " " + name + suffix;
  }
  return glsl_type(t) + " " + name;
}

// ---------------------------------------------------------------------------------------
// AST

struct Attrs {
  std::optional<uint32_t> group;
  std::optional<uint32_t> binding;
  std::optional<uint32_t> location;
  std::string builtin;
  bool flat = false;
};

struct Expr;
using ExprP = std::shared_ptr<Expr>;

struct Expr {
  enum K { Lit, Ident, Unary, Binary, Call, Member, Index, AddrOf, Deref };
  K k = Lit;
  std::string text; // Literal text, identifier, operator, member or callee name.
  TypeP tmpl;       // Template type of a call: vec3<f32>(...), bitcast<T>(...), array<T, N>(...)
  bool tmplIsCtor = false;
  std::vector<ExprP> args;
  mutable TypeP type; // Memoised by type_of.
};

struct Stmt;
using StmtP = std::shared_ptr<Stmt>;

struct Stmt {
  enum K { Block, Let, Var, Const, Assign, Incr, ExprS, If, For, While, Loop, Switch, Return, Discard, Break, Continue, BreakIf };
  K k = Block;
  std::string name;              // Declared name; assignment / increment operator.
  TypeP declType;                // Declared type (may be null).
  ExprP lhs, rhs;                // Assignment, declaration init, condition, return value, expression.
  std::vector<StmtP> body;       // Block, loop body, if-then.
  std::vector<StmtP> elseBody;   // if-else; loop continuing.
  StmtP init, update;            // for
  struct Case {
    std::vector<ExprP> selectors;
    bool isDefault = false;
    std::vector<StmtP> body;
  };
  std::vector<Case> cases;
};

struct Member {
  std::string name;
  TypeP type;
  Attrs attrs;
};

struct StructDecl {
  std::string name;
  std::vector<Member> members;
};

struct GlobalVar {
  std::string name;
  std::string space; // uniform, storage, private, immediate, handle (textures/samplers)
  std::string access;
  TypeP type;
  ExprP init;
  Attrs attrs;
};

struct ConstDecl {
  std::string name;
  TypeP type;
  ExprP init;
};

struct Param {
  std::string name;
  TypeP type;
  Attrs attrs;
};

struct Function {
  std::string name;
  std::vector<Param> params;
  TypeP ret;
  Attrs retAttrs;
  std::vector<StmtP> body;
  std::string stage; // vertex, fragment, compute or empty
};

struct Module {
  std::map<std::string, StructDecl> structs;
  std::vector<std::string> structOrder;
  std::map<std::string, GlobalVar> globals;
  std::vector<std::string> globalOrder;
  std::map<std::string, ConstDecl> consts;
  std::vector<std::string> constOrder;
  std::map<std::string, Function> functions;
  std::map<std::string, TypeP> aliases;
};

// ---------------------------------------------------------------------------------------
// Parser

class Parser {
public:
  Parser(std::vector<Token> toks, Module& mod) : m_toks(std::move(toks)), m_mod(mod) {}

  void parse_module() {
    while (!at_end()) {
      parse_global();
    }
  }

private:
  std::vector<Token> m_toks;
  size_t m_pos = 0;
  Module& m_mod;

  const Token& peek(size_t ahead = 0) const { return m_toks[std::min(m_pos + ahead, m_toks.size() - 1)]; }
  bool at_end() const { return peek().kind == Tok::End; }
  bool is(const char* text) const { return peek().kind != Tok::End && peek().text == text; }
  bool is_ident() const { return peek().kind == Tok::Ident; }
  Token next() { return m_toks[m_pos < m_toks.size() - 1 ? m_pos++ : m_pos]; }
  bool accept(const char* text) {
    if (is(text)) {
      ++m_pos;
      return true;
    }
    return false;
  }
  [[noreturn]] void error(const std::string& what) const {
    fail("line " + std::to_string(peek().line) + ": " + what + " (at '" + peek().text + "')");
  }
  void expect(const char* text) {
    if (!accept(text)) {
      error(std::string("expected '") + text + "'");
    }
  }
  // A '>' closing a template list; splits '>>' and '>=' tokens.
  void expect_template_close() {
    if (is(">")) {
      ++m_pos;
      return;
    }
    if (is(">>")) {
      m_toks[m_pos].text = ">";
      return;
    }
    if (is(">=")) {
      m_toks[m_pos].text = "=";
      return;
    }
    if (is(">>=")) {
      m_toks[m_pos].text = ">=";
      return;
    }
    error("expected '>'");
  }
  std::string ident() {
    if (!is_ident()) {
      error("expected identifier");
    }
    return next().text;
  }
  uint32_t int_literal_in_parens() {
    expect("(");
    const Token t = next();
    if (t.kind != Tok::Number) {
      fail("expected integer literal");
    }
    while (!is(")") && !at_end()) {
      next(); // e.g. @interpolate(flat, either)
    }
    expect(")");
    return static_cast<uint32_t>(std::strtoul(t.text.c_str(), nullptr, 0));
  }

  Attrs parse_attrs() {
    Attrs a;
    while (accept("@")) {
      const std::string name = ident();
      if (name == "group") {
        a.group = int_literal_in_parens();
      } else if (name == "binding") {
        a.binding = int_literal_in_parens();
      } else if (name == "location") {
        a.location = int_literal_in_parens();
      } else if (name == "builtin") {
        expect("(");
        a.builtin = ident();
        expect(")");
      } else if (name == "interpolate") {
        expect("(");
        const std::string kind = ident();
        a.flat = kind == "flat";
        while (!is(")") && !at_end()) {
          next();
        }
        expect(")");
      } else if (name == "blend_src") {
        fail("dual-source blending is not supported");
      } else if (accept("(")) {
        int depth = 1;
        while (depth > 0 && !at_end()) {
          if (is("(")) {
            ++depth;
          } else if (is(")")) {
            --depth;
          }
          next();
        }
      }
      if (name == "vertex" || name == "fragment" || name == "compute") {
        a.builtin = "@" + name; // Stage marker for functions.
      }
    }
    return a;
  }

  static bool is_type_generator(const std::string& n) {
    return n == "vec2" || n == "vec3" || n == "vec4" || n == "array" || n == "ptr" || n == "atomic" ||
           n.rfind("mat", 0) == 0 || n.rfind("texture_", 0) == 0;
  }

  Scalar scalar_name(const std::string& n) const {
    if (n == "f32") {
      return Scalar::F32;
    }
    if (n == "i32") {
      return Scalar::I32;
    }
    if (n == "u32") {
      return Scalar::U32;
    }
    if (n == "bool") {
      return Scalar::Bool;
    }
    if (n == "f16") {
      fail("f16 is not supported");
    }
    return Scalar::None;
  }

  // A type named n, whose identifier was just consumed. Returns null when n is not a type.
  TypeP type_after_name(const std::string& n, bool allowPlain = true) {
    if (const Scalar s = scalar_name(n); s != Scalar::None) {
      return scalar_t(s);
    }
    if (n.size() == 5 && n.rfind("vec", 0) == 0 && n[3] >= '2' && n[3] <= '4') {
      const int size = n[3] - '0';
      switch (n[4]) {
      case 'f':
        return vec_t(Scalar::F32, size);
      case 'i':
        return vec_t(Scalar::I32, size);
      case 'u':
        return vec_t(Scalar::U32, size);
      case 'h':
        fail("f16 vectors are not supported");
      default:
        break;
      }
    }
    if (n.size() == 4 && n.rfind("vec", 0) == 0 && n[3] >= '2' && n[3] <= '4') {
      if (is("<")) {
        next();
        const TypeP e = parse_type();
        expect_template_close();
        return vec_t(e->scalar, n[3] - '0');
      }
      if (!allowPlain) {
        return nullptr;
      }
      Type t; // vec3(...) without element type: inferred from the arguments.
      t.kind = Kind::Vector;
      t.scalar = Scalar::None;
      t.n = n[3] - '0';
      return make(t);
    }
    if (n.size() >= 6 && n.rfind("mat", 0) == 0 && n[4] == 'x') {
      const int cols = n[3] - '0';
      const int rows = n[5] - '0';
      if (n.size() == 7 && n[6] == 'f') {
        return mat_t(cols, rows);
      }
      if (n.size() == 6) {
        if (is("<")) {
          next();
          parse_type();
          expect_template_close();
        }
        return mat_t(cols, rows);
      }
    }
    if (n == "array") {
      if (!is("<")) {
        return array_t(nullptr, -1); // array(...) constructor with inferred element type
      }
      next();
      const TypeP e = parse_type();
      int count = 0;
      if (accept(",")) {
        // Not parse_expr: the closing '>' would be read as a comparison.
        const ExprP c = parse_unary();
        count = static_cast<int>(const_int(c));
      }
      expect_template_close();
      return array_t(e, count);
    }
    if (n == "ptr") {
      expect("<");
      Type t;
      t.kind = Kind::Ptr;
      t.space = ident();
      expect(",");
      t.elem = parse_type();
      if (accept(",")) {
        ident();
      }
      expect_template_close();
      return make(t);
    }
    if (n == "sampler" || n == "sampler_comparison") {
      Type t;
      t.kind = Kind::Sampler;
      t.comparison = n == "sampler_comparison";
      return make(t);
    }
    if (n.rfind("texture_", 0) == 0) {
      Type t;
      t.kind = Kind::Texture;
      t.scalar = Scalar::F32;
      std::string rest = n.substr(8);
      if (rest.rfind("depth_", 0) == 0) {
        t.depth = true;
        rest = rest.substr(6);
      }
      if (rest.rfind("multisampled_", 0) == 0) {
        t.multisampled = true;
        rest = rest.substr(13);
      }
      if (rest == "2d") {
        t.dim = TexDim::D2;
      } else if (rest == "2d_array") {
        t.dim = TexDim::D2Array;
      } else if (rest == "cube") {
        t.dim = TexDim::Cube;
      } else if (rest == "3d") {
        t.dim = TexDim::D3;
      } else {
        fail("unsupported texture type " + n);
      }
      if (!t.depth && is("<")) {
        next();
        t.scalar = parse_type()->scalar;
        expect_template_close();
      }
      return make(t);
    }
    if (n == "atomic") {
      fail("atomics are not supported");
    }
    if (m_mod.structs.count(n) != 0) {
      return struct_t(n);
    }
    if (const auto it = m_mod.aliases.find(n); it != m_mod.aliases.end()) {
      return it->second;
    }
    return nullptr;
  }

  TypeP parse_type() {
    const std::string n = ident();
    TypeP t = type_after_name(n, false);
    if (!t) {
      fail("unknown type " + n);
    }
    return t;
  }

  long long const_int(const ExprP& e) const {
    if (e->k == Expr::Lit) {
      return std::strtoll(e->text.c_str(), nullptr, 0);
    }
    if (e->k == Expr::Ident) {
      if (const auto it = m_mod.consts.find(e->text); it != m_mod.consts.end()) {
        return const_int(it->second.init);
      }
    }
    if (e->k == Expr::Binary && e->args.size() == 2) {
      const long long a = const_int(e->args[0]);
      const long long b = const_int(e->args[1]);
      if (e->text == "+") {
        return a + b;
      }
      if (e->text == "-") {
        return a - b;
      }
      if (e->text == "*") {
        return a * b;
      }
      if (e->text == "/") {
        return b != 0 ? a / b : 0;
      }
    }
    fail("array size must be a constant integer");
  }

  void parse_global() {
    if (accept(";")) {
      return;
    }
    if (is("enable") || is("requires") || is("diagnostic")) {
      const std::string what = next().text;
      std::string args;
      while (!is(";") && !at_end()) {
        args += next().text;
      }
      expect(";");
      if (what == "enable" && args.find("dual_source_blending") != std::string::npos) {
        fail("dual-source blending is not supported");
      }
      if (what == "enable" && args.find("f16") != std::string::npos) {
        fail("f16 is not supported");
      }
      return;
    }
    const Attrs attrs = parse_attrs();
    if (accept("struct")) {
      StructDecl s;
      s.name = ident();
      expect("{");
      while (!accept("}")) {
        Member m;
        m.attrs = parse_attrs();
        m.name = ident();
        expect(":");
        m.type = parse_type();
        if (!accept(",")) {
          if (!is("}")) {
            accept(";");
          }
        }
        s.members.push_back(std::move(m));
      }
      accept(";");
      m_mod.structOrder.push_back(s.name);
      const std::string name = s.name;
      m_mod.structs[name] = std::move(s);
      return;
    }
    if (accept("alias")) {
      const std::string name = ident();
      expect("=");
      m_mod.aliases[name] = parse_type();
      expect(";");
      return;
    }
    if (accept("const") || accept("override")) {
      ConstDecl c;
      c.name = ident();
      if (accept(":")) {
        c.type = parse_type();
      }
      expect("=");
      c.init = parse_expr();
      expect(";");
      m_mod.constOrder.push_back(c.name);
      const std::string name = c.name;
      m_mod.consts[name] = std::move(c);
      return;
    }
    if (accept("var")) {
      GlobalVar v;
      v.attrs = attrs;
      v.space = "handle";
      if (accept("<")) {
        v.space = ident();
        if (accept(",")) {
          v.access = ident();
        }
        expect_template_close();
      }
      v.name = ident();
      if (accept(":")) {
        v.type = parse_type();
      }
      if (accept("=")) {
        v.init = parse_expr();
      }
      expect(";");
      if (v.space == "function") {
        fail("module-scope var<function>");
      }
      m_mod.globalOrder.push_back(v.name);
      const std::string name = v.name;
      m_mod.globals[name] = std::move(v);
      return;
    }
    if (accept("fn")) {
      Function f;
      f.name = ident();
      if (attrs.builtin.size() > 1 && attrs.builtin[0] == '@') {
        f.stage = attrs.builtin.substr(1);
      }
      expect("(");
      while (!accept(")")) {
        Param p;
        p.attrs = parse_attrs();
        p.name = ident();
        expect(":");
        p.type = parse_type();
        f.params.push_back(std::move(p));
        if (!accept(",")) {
          expect(")");
          break;
        }
      }
      f.ret = void_t();
      if (accept("->")) {
        f.retAttrs = parse_attrs();
        f.ret = parse_type();
      }
      f.body = parse_block();
      const std::string name = f.name;
      m_mod.functions[name] = std::move(f);
      return;
    }
    error("unexpected token at module scope");
  }

  std::vector<StmtP> parse_block() {
    expect("{");
    std::vector<StmtP> out;
    while (!accept("}")) {
      if (at_end()) {
        error("unterminated block");
      }
      if (StmtP s = parse_stmt()) {
        out.push_back(std::move(s));
      }
    }
    return out;
  }

  StmtP make_stmt(Stmt::K k) {
    auto s = std::make_shared<Stmt>();
    s->k = k;
    return s;
  }

  // A statement without its trailing ';' (for headers): declaration, assignment, increment or call.
  StmtP parse_simple_stmt() {
    if (accept("let") || accept("var") || accept("const")) {
      const std::string kw = m_toks[m_pos - 1].text;
      StmtP s = make_stmt(kw == "let" ? Stmt::Let : kw == "var" ? Stmt::Var : Stmt::Const);
      if (kw == "var" && accept("<")) {
        const std::string space = ident();
        expect_template_close();
        if (space != "function") {
          fail("local var<" + space + ">");
        }
      }
      s->name = ident();
      if (accept(":")) {
        s->declType = parse_type();
      }
      if (accept("=")) {
        s->rhs = parse_expr();
      }
      return s;
    }
    if (is("_") && peek(1).text == "=") {
      next();
      next();
      StmtP s = make_stmt(Stmt::ExprS);
      s->rhs = parse_expr();
      return s;
    }
    ExprP e = parse_expr();
    static const char* const AssignOps[] = {"=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>="};
    for (const char* op : AssignOps) {
      if (accept(op)) {
        StmtP s = make_stmt(Stmt::Assign);
        s->name = op;
        s->lhs = e;
        s->rhs = parse_expr();
        return s;
      }
    }
    if (accept("++") || accept("--")) {
      StmtP s = make_stmt(Stmt::Incr);
      s->name = m_toks[m_pos - 1].text;
      s->lhs = e;
      return s;
    }
    StmtP s = make_stmt(Stmt::ExprS);
    s->rhs = e;
    return s;
  }

  StmtP parse_stmt() {
    if (accept(";")) {
      return nullptr;
    }
    parse_attrs(); // statement attributes are ignored
    if (is("{")) {
      StmtP s = make_stmt(Stmt::Block);
      s->body = parse_block();
      return s;
    }
    if (accept("return")) {
      StmtP s = make_stmt(Stmt::Return);
      if (!is(";")) {
        s->rhs = parse_expr();
      }
      expect(";");
      return s;
    }
    if (accept("discard")) {
      expect(";");
      return make_stmt(Stmt::Discard);
    }
    if (accept("break")) {
      if (accept("if")) {
        StmtP s = make_stmt(Stmt::BreakIf);
        s->rhs = parse_expr();
        expect(";");
        return s;
      }
      expect(";");
      return make_stmt(Stmt::Break);
    }
    if (accept("continue")) {
      expect(";");
      return make_stmt(Stmt::Continue);
    }
    if (accept("if")) {
      return parse_if();
    }
    if (accept("for")) {
      StmtP s = make_stmt(Stmt::For);
      expect("(");
      if (!is(";")) {
        s->init = parse_simple_stmt();
      }
      expect(";");
      if (!is(";")) {
        s->rhs = parse_expr();
      }
      expect(";");
      if (!is(")")) {
        s->update = parse_simple_stmt();
      }
      expect(")");
      s->body = parse_block();
      return s;
    }
    if (accept("while")) {
      StmtP s = make_stmt(Stmt::While);
      s->rhs = parse_expr();
      s->body = parse_block();
      return s;
    }
    if (accept("loop")) {
      StmtP s = make_stmt(Stmt::Loop);
      expect("{");
      while (!accept("}")) {
        if (accept("continuing")) {
          s->elseBody = parse_block();
          continue;
        }
        if (StmtP inner = parse_stmt()) {
          s->body.push_back(std::move(inner));
        }
      }
      return s;
    }
    if (accept("switch")) {
      StmtP s = make_stmt(Stmt::Switch);
      s->rhs = parse_expr();
      parse_attrs();
      expect("{");
      while (!accept("}")) {
        Stmt::Case c;
        if (accept("default")) {
          c.isDefault = true;
        } else {
          expect("case");
          while (true) {
            if (accept("default")) {
              c.isDefault = true;
            } else {
              c.selectors.push_back(parse_expr());
            }
            if (!accept(",")) {
              break;
            }
            if (is(":") || is("{")) {
              break;
            }
          }
        }
        accept(":");
        c.body = parse_block();
        s->cases.push_back(std::move(c));
      }
      return s;
    }
    StmtP s = parse_simple_stmt();
    expect(";");
    return s;
  }

  StmtP parse_if() {
    StmtP s = make_stmt(Stmt::If);
    s->rhs = parse_expr();
    s->body = parse_block();
    if (accept("else")) {
      if (accept("if")) {
        s->elseBody.push_back(parse_if());
      } else {
        s->elseBody = parse_block();
      }
    }
    return s;
  }

  ExprP make_expr(Expr::K k, std::string text = {}) {
    auto e = std::make_shared<Expr>();
    e->k = k;
    e->text = std::move(text);
    return e;
  }

  static int precedence(const std::string& op) {
    if (op == "||") {
      return 1;
    }
    if (op == "&&") {
      return 2;
    }
    if (op == "|") {
      return 3;
    }
    if (op == "^") {
      return 4;
    }
    if (op == "&") {
      return 5;
    }
    if (op == "==" || op == "!=") {
      return 6;
    }
    if (op == "<" || op == ">" || op == "<=" || op == ">=") {
      return 7;
    }
    if (op == "<<" || op == ">>") {
      return 8;
    }
    if (op == "+" || op == "-") {
      return 9;
    }
    if (op == "*" || op == "/" || op == "%") {
      return 10;
    }
    return -1;
  }

  ExprP parse_expr(int minPrec = 1) {
    ExprP lhs = parse_unary();
    while (peek().kind == Tok::Punct) {
      const std::string op = peek().text;
      const int prec = precedence(op);
      if (prec < minPrec) {
        break;
      }
      next();
      ExprP rhs = parse_expr(prec + 1);
      ExprP b = make_expr(Expr::Binary, op);
      b->args = {lhs, rhs};
      lhs = b;
    }
    return lhs;
  }

  ExprP parse_unary() {
    if (is("-") || is("!") || is("~")) {
      const std::string op = next().text;
      ExprP e = make_expr(Expr::Unary, op);
      e->args = {parse_unary()};
      return e;
    }
    if (accept("&")) {
      ExprP e = make_expr(Expr::AddrOf);
      e->args = {parse_unary()};
      return e;
    }
    if (accept("*")) {
      ExprP e = make_expr(Expr::Deref);
      e->args = {parse_unary()};
      return e;
    }
    return parse_postfix(parse_primary());
  }

  ExprP parse_postfix(ExprP e) {
    while (true) {
      if (accept(".")) {
        ExprP m = make_expr(Expr::Member, ident());
        m->args = {e};
        e = m;
      } else if (accept("[")) {
        ExprP i = make_expr(Expr::Index);
        i->args = {e, parse_expr()};
        expect("]");
        e = i;
      } else {
        return e;
      }
    }
  }

  std::vector<ExprP> parse_args() {
    expect("(");
    std::vector<ExprP> args;
    while (!accept(")")) {
      args.push_back(parse_expr());
      if (!accept(",")) {
        expect(")");
        break;
      }
    }
    return args;
  }

  ExprP parse_primary() {
    if (accept("(")) {
      ExprP e = parse_expr();
      expect(")");
      return e;
    }
    if (peek().kind == Tok::Number) {
      return make_expr(Expr::Lit, next().text);
    }
    if (is("true") || is("false")) {
      return make_expr(Expr::Lit, next().text);
    }
    if (!is_ident()) {
      error("expected expression");
    }
    const std::string n = next().text;
    if (n == "bitcast") {
      expect("<");
      ExprP e = make_expr(Expr::Call, n);
      e->tmpl = parse_type();
      expect_template_close();
      e->args = parse_args();
      return e;
    }
    if (is("(") || (is("<") && is_type_generator(n))) {
      const size_t save = m_pos;
      TypeP t = nullptr;
      if (m_mod.functions.count(n) == 0) {
        t = type_after_name(n);
      }
      if (t && is("(")) {
        ExprP e = make_expr(Expr::Call, n);
        e->tmpl = t;
        e->tmplIsCtor = true;
        e->args = parse_args();
        return e;
      }
      m_pos = save;
      if (is("(")) {
        ExprP e = make_expr(Expr::Call, n);
        e->args = parse_args();
        return e;
      }
    }
    return make_expr(Expr::Ident, n);
  }
};

// ---------------------------------------------------------------------------------------
// GLSL emission

const std::unordered_set<std::string>& glsl_reserved() {
  static const std::unordered_set<std::string> words = {
      "attribute", "const", "uniform", "varying", "layout", "centroid", "flat", "smooth", "noperspective", "patch",
      "sample", "break", "continue", "do", "for", "while", "switch", "case", "default", "if", "else", "subroutine",
      "in", "out", "inout", "float", "double", "int", "void", "bool", "true", "false", "invariant", "discard",
      "return", "mat2", "mat3", "mat4", "dmat2", "dmat3", "dmat4", "mat2x2", "mat2x3", "mat2x4", "mat3x2", "mat3x3",
      "mat3x4", "mat4x2", "mat4x3", "mat4x4", "vec2", "vec3", "vec4", "ivec2", "ivec3", "ivec4", "bvec2", "bvec3",
      "bvec4", "dvec2", "dvec3", "dvec4", "uint", "uvec2", "uvec3", "uvec4", "lowp", "mediump", "highp", "precision",
      "sampler1D", "sampler2D", "sampler3D", "samplerCube", "sampler2DShadow", "sampler2DArray", "sampler2DMS",
      "isampler2D", "usampler2D", "samplerBuffer", "struct", "common", "partition", "active", "asm", "class",
      "union", "enum", "typedef", "template", "this", "resource", "goto", "inline", "noinline", "public", "static",
      "extern", "external", "interface", "long", "short", "half", "fixed", "unsigned", "superp", "input", "output",
      "hvec2", "hvec3", "hvec4", "fvec2", "fvec3", "fvec4", "filter", "sizeof", "cast", "namespace", "using",
      "row_major", "shared", "buffer", "volatile", "coherent", "restrict", "readonly", "writeonly", "main",
      // Built-in functions a local of the same name would hide.
      "radians", "degrees", "sin", "cos", "tan", "asin", "acos", "atan", "pow", "exp", "log", "exp2", "log2",
      "sqrt", "inversesqrt", "abs", "sign", "floor", "trunc", "round", "roundEven", "ceil", "fract", "mod", "modf",
      "min", "max", "clamp", "mix", "step", "smoothstep", "isnan", "isinf", "fma", "frexp", "ldexp", "length",
      "distance", "dot", "cross", "normalize", "reflect", "refract", "faceforward", "transpose", "determinant",
      "inverse", "lessThan", "greaterThan", "equal", "notEqual", "any", "all", "not", "texture", "textureLod",
      "texelFetch", "textureSize", "textureGrad", "textureOffset", "textureGather", "dFdx", "dFdy", "fwidth",
      "bitfieldExtract", "bitfieldInsert", "bitCount", "findLSB", "findMSB", "uaddCarry", "usubBorrow",
      "floatBitsToInt", "floatBitsToUint", "intBitsToFloat", "uintBitsToFloat", "packUnorm4x8", "unpackUnorm4x8",
      "packSnorm4x8", "unpackSnorm4x8", "packUnorm2x16", "unpackUnorm2x16", "matrixCompMult", "outerProduct",
      "emit", "barrier"};
  return words;
}

std::string mangle(const std::string& name) {
  std::string out = name;
  for (size_t p; (p = out.find("__")) != std::string::npos;) {
    out.replace(p, 2, "_x");
  }
  if (out.rfind("gl_", 0) == 0 || out.rfind("q_", 0) == 0) {
    out = "u" + out;
  }
  if (glsl_reserved().count(out) != 0) {
    out += "_";
  }
  return out;
}

constexpr uint32_t WindowWords = 65536 / 4;

// The GLSL helpers every stage gets: select with scalar or vector conditions, float modulo
// with WGSL's truncating semantics, and a 32-bit byte swap.
std::string preamble() {
  std::string s;
  const char* const scalars[] = {"float", "int", "uint", "bool"};
  const char* const prefixes[] = {"", "i", "u", "b"};
  for (int t = 0; t < 4; ++t) {
    s += std::string(scalars[t]) + " q_sel(" + scalars[t] + " f, " + scalars[t] + " t, bool c) { return c ? t : f; }\n";
    for (int n = 2; n <= 4; ++n) {
      const std::string v = std::string(prefixes[t]) + "vec" + std::to_string(n);
      const std::string b = "bvec" + std::to_string(n);
      s += v + " q_sel(" + v + " f, " + v + " t, bool c) { return c ? t : f; }\n";
      if (t == 0) {
        s += v + " q_sel(" + v + " f, " + v + " t, " + b + " c) { return mix(f, t, c); }\n";
      } else {
        s += v + " q_sel(" + v + " f, " + v + " t, " + b + " c) { return " + v + "(";
        for (int i = 0; i < n; ++i) {
          const char comp = "xyzw"[i];
          s += std::string(i ? ", " : "") + "c." + comp + " ? t." + comp + " : f." + comp;
        }
        s += "); }\n";
      }
    }
  }
  s += "float q_fmod(float a, float b) { return a - b * trunc(a / b); }\n";
  for (int n = 2; n <= 4; ++n) {
    const std::string v = "vec" + std::to_string(n);
    s += v + " q_fmod(" + v + " a, " + v + " b) { return a - b * trunc(a / b); }\n";
    s += v + " q_fmod(" + v + " a, float b) { return a - b * trunc(a / b); }\n";
  }
  // CafeGLSL compiles a uint '>>' to an arithmetic shift, and drops a mask after a constant
  // shift as redundant. A signed shift masked by a value it cannot see through stays right.
  s += "uint q_shr(uint v, uint n) { n &= 31u; return uint(int(v) >> int(n)) & ~((0xffffffffu << (31u - n)) << 1u); }\n";
  for (int n = 2; n <= 4; ++n) {
    const std::string u = "uvec" + std::to_string(n);
    const std::string i = "ivec" + std::to_string(n);
    s += u + " q_shr(" + u + " v, " + u + " n) { n &= 31u; return " + u + "(" + i + "(v) >> " + i + "(n)) & ~((" + u +
         "(0xffffffffu) << (31u - n)) << 1u); }\n";
    s += u + " q_shr(" + u + " v, uint n) { return q_shr(v, " + u + "(n)); }\n";
  }
  // Signed shift right on top of q_shr, so it does not rest on CafeGLSL either: the vertex
  // fetch sign-extends s8 and s16 attributes as (x << 16) >> 16, and negative values came
  // out wrong (spiky Mii faces, Mario's eye mesh gone).
  s += "int q_asr(int v, uint n) { n &= 31u; uint r = q_shr(uint(v), n); "
       "return int(v < 0 ? (r | ~q_shr(0xffffffffu, n)) : r); }\n";
  for (int n = 2; n <= 4; ++n) {
    static const char* const comps[] = {"x", "y", "z", "w"};
    const std::string u = "uvec" + std::to_string(n);
    const std::string i = "ivec" + std::to_string(n);
    s += i + " q_asr(" + i + " v, " + u + " n) { return " + i + "(";
    for (int c = 0; c < n; ++c) {
      s += std::string(c != 0 ? ", " : "") + "q_asr(v." + comps[c] + ", n." + comps[c] + ")";
    }
    s += "); }\n";
    s += i + " q_asr(" + i + " v, uint n) { return q_asr(v, " + u + "(n)); }\n";
  }
  // uint division through a float estimate and two integer corrections: exact while the
  // divisor fits in 31 bits (so m and b compare as ints; see gen_binary). By WGSL, x / 0 is x
  // and x % 0 is 0. Without branches: with the early return for b == 0 and the if/else
  // correction, Latte got some quotients wrong (vertex matrix indices / 3 picked the wrong
  // matrix, stretching skinned models into spikes).
  s += "uint q_udiv(uint a, uint b) {\n"
       "  float fb = float(max(b, 1u));\n"
       "  uint q = uint(max(float(a) / fb, 0.0));\n"
       "  q = uint(int(q) + int(floor(float(int(a - q * b)) / fb)));\n"
       "  uint m = a - q * b;\n"
       "  q = q + q_sel(0u, 1u, int(m) >= int(b)) - q_sel(0u, 1u, int(m) < 0);\n"
       "  return q_sel(q, a, b == 0u);\n"
       "}\n";
  s += "uint q_umod(uint a, uint b) { return b == 0u ? 0u : a - q_udiv(a, b) * b; }\n";
  s += "uint q_ubfe(uint v, uint o, uint c) { return c == 0u ? 0u : q_shr(v, o) & ~((0xffffffffu << (min(c, 32u) - 1u)) << 1u); }\n";
  for (int n = 2; n <= 4; ++n) {
    const std::string u = "uvec" + std::to_string(n);
    s += u + " q_ubfe(" + u + " v, uint o, uint c) { return c == 0u ? " + u + "(0u) : q_shr(v, o) & " + u +
         "(~((0xffffffffu << (min(c, 32u) - 1u)) << 1u)); }\n";
  }
  s += "uint q_bswap(uint v) { return q_shr(v, 24u) | (q_shr(v, 8u) & 0xff00u) | ((v << 8u) & 0xff0000u) | (v << 24u); }\n";
  return s;
}

// Byte offset of a field (possibly a vector component) in a struct, by WGSL's uniform layout.
struct Layout {
  uint32_t size = 0;
  uint32_t align = 0;
};

class Translator {
public:
  Translator(const Module& mod) : m_mod(mod) {}

  Result run(std::string_view vsEntry, std::string_view fsEntry) {
    Result r;
    const Function& vs = entry(vsEntry, "vertex");
    r.vertex = emit_stage(vs, r.vertexReflection, &r);
    if (!fsEntry.empty()) {
      const Function& fs = entry(fsEntry, "fragment");
      r.fragment = emit_stage(fs, r.fragmentReflection, &r);
    }
    for (const auto& [name, var] : m_mod.globals) {
      if (var.space == "immediate") {
        r.immediateSize = layout_of(var.type).size;
      }
    }
    return r;
  }

private:
  const Module& m_mod;

  struct Local {
    TypeP type;
    std::string glsl;
    int window = -1; // For a storage pointer parameter: the window it points at.
    bool pointerParam = false;
  };

  struct WindowKey {
    std::string var;
    int32_t immOffset;
    uint32_t unit;
    bool operator<(const WindowKey& o) const {
      return std::tie(var, immOffset, unit) < std::tie(o.var, o.immOffset, o.unit);
    }
  };

  struct FnInstance {
    std::string function;
    std::vector<int> windows; // Per pointer parameter, in order.
    std::string glslName;
  };

  // Per-stage state.
  StageReflection* m_refl = nullptr;
  std::vector<std::map<std::string, Local>> m_scopes;
  std::map<WindowKey, int> m_windows;
  std::vector<WindowKey> m_windowList;
  std::map<std::pair<std::string, std::string>, std::string> m_samplers; // (texture, sampler) -> glsl
  std::set<std::string> m_uniformsUsed;
  std::set<std::string> m_structsUsed;
  std::set<std::string> m_privatesUsed;
  std::set<std::string> m_constsUsed;
  std::vector<FnInstance> m_instances;
  std::map<std::string, size_t> m_instanceByName;
  std::vector<int> m_currentWindows; // Window per pointer param of the function being emitted.
  const Function* m_currentFn = nullptr;
  bool m_inEntry = false;
  std::string m_stage;
  std::vector<std::string> m_entryOutputs; // Statements writing the entry result (for return).
  TypeP m_entryRet;
  Result* m_result = nullptr;
  int m_tmpCounter = 0;

  const Function& entry(std::string_view name, const char* stage) const {
    const auto it = m_mod.functions.find(std::string(name));
    if (it == m_mod.functions.end()) {
      fail("entry point " + std::string(name) + " not found");
    }
    if (it->second.stage != stage) {
      fail("entry point " + std::string(name) + " is not a " + stage + " shader");
    }
    return it->second;
  }

  // --- layout ---------------------------------------------------------------------------

  Layout layout_of(const TypeP& t) const {
    switch (t->kind) {
    case Kind::Scalar:
      return {4, 4};
    case Kind::Vector:
      return {static_cast<uint32_t>(4 * t->n), t->n == 2 ? 8u : 16u};
    case Kind::Matrix: {
      const uint32_t colAlign = t->rows == 2 ? 8 : 16;
      return {colAlign * t->n, colAlign};
    }
    case Kind::Array: {
      const Layout e = layout_of(t->elem);
      const uint32_t stride = (e.size + e.align - 1) / e.align * e.align;
      const uint32_t ustride = (stride + 15) / 16 * 16; // uniform address space
      return {ustride * static_cast<uint32_t>(std::max(t->count, 1)), std::max(e.align, 16u)};
    }
    case Kind::Struct: {
      const StructDecl& s = struct_decl(t->name);
      uint32_t offset = 0;
      uint32_t align = 4;
      for (const Member& m : s.members) {
        Layout ml = layout_of(m.type);
        if (m.type->kind == Kind::Struct) {
          ml.align = std::max(ml.align, 16u);
        }
        offset = (offset + ml.align - 1) / ml.align * ml.align;
        offset += ml.size;
        align = std::max(align, ml.align);
      }
      return {(offset + align - 1) / align * align, align};
    }
    default:
      fail("type has no layout");
    }
  }

  uint32_t member_offset(const std::string& structName, const std::string& member) const {
    const StructDecl& s = struct_decl(structName);
    uint32_t offset = 0;
    for (const Member& m : s.members) {
      Layout ml = layout_of(m.type);
      if (m.type->kind == Kind::Struct) {
        ml.align = std::max(ml.align, 16u);
      }
      offset = (offset + ml.align - 1) / ml.align * ml.align;
      if (m.name == member) {
        return offset;
      }
      offset += ml.size;
    }
    fail("no member " + member + " in " + structName);
  }

  const StructDecl& struct_decl(const std::string& name) const {
    const auto it = m_mod.structs.find(name);
    if (it == m_mod.structs.end()) {
      fail("unknown struct " + name);
    }
    return it->second;
  }

  // --- scopes ---------------------------------------------------------------------------

  const Local* find_local(const std::string& name) const {
    for (auto it = m_scopes.rbegin(); it != m_scopes.rend(); ++it) {
      if (const auto f = it->find(name); f != it->end()) {
        return &f->second;
      }
    }
    return nullptr;
  }

  void declare(const std::string& name, TypeP type, std::string glsl) {
    m_scopes.back()[name] = Local{std::move(type), std::move(glsl)};
  }

  // --- typing ---------------------------------------------------------------------------

  void use_struct(const TypeP& t) {
    if (t->kind == Kind::Struct) {
      if (m_structsUsed.insert(t->name).second) {
        for (const Member& m : struct_decl(t->name).members) {
          use_struct(m.type);
        }
      }
    } else if (t->kind == Kind::Array && t->elem) {
      use_struct(t->elem);
    }
  }

  static int swizzle_index(char c) {
    switch (c) {
    case 'x':
    case 'r':
      return 0;
    case 'y':
    case 'g':
      return 1;
    case 'z':
    case 'b':
      return 2;
    case 'w':
    case 'a':
      return 3;
    default:
      return -1;
    }
  }

  TypeP literal_type(const std::string& text) const {
    if (text == "true" || text == "false") {
      return scalar_t(Scalar::Bool);
    }
    const char last = text.back();
    const bool hex = text.size() > 1 && (text[1] == 'x' || text[1] == 'X');
    if (last == 'u') {
      return scalar_t(Scalar::U32);
    }
    if (last == 'i') {
      return scalar_t(Scalar::I32);
    }
    if (last == 'f' && !hex) {
      return scalar_t(Scalar::F32);
    }
    if (!hex && (text.find('.') != std::string::npos || text.find('e') != std::string::npos ||
                 text.find('E') != std::string::npos)) {
      return scalar_t(Scalar::AbsFloat);
    }
    return scalar_t(Scalar::AbsInt);
  }

  TypeP global_type(const std::string& name) {
    if (const auto it = m_mod.globals.find(name); it != m_mod.globals.end()) {
      return it->second.type;
    }
    if (const auto it = m_mod.consts.find(name); it != m_mod.consts.end()) {
      if (it->second.type) {
        return it->second.type;
      }
      return concretize(type_of(*it->second.init));
    }
    return nullptr;
  }

  // Result type of a builtin call, or null when name is not a builtin.
  TypeP builtin_type(const Expr& e) {
    const std::string& n = e.text;
    std::vector<TypeP> a;
    for (const ExprP& arg : e.args) {
      a.push_back(type_of(*arg));
    }
    const auto common = [&](size_t from, size_t to) {
      TypeP t = a[from];
      for (size_t i = from + 1; i < std::min(to, a.size()); ++i) {
        if (a[i]->kind == Kind::Vector && t->kind == Kind::Scalar) {
          t = with_scalar(a[i], unify(t->scalar, a[i]->scalar));
        } else {
          t = with_scalar(t, unify(t->scalar, a[i]->scalar));
        }
      }
      return t;
    };
    static const std::unordered_set<std::string> sameAsArg = {
        "abs", "sign", "floor", "ceil", "round", "trunc", "fract", "sqrt", "inverseSqrt", "exp", "exp2", "log",
        "log2", "sin", "cos", "tan", "asin", "acos", "atan", "sinh", "cosh", "tanh", "normalize", "saturate",
        "radians", "degrees", "dpdx", "dpdy", "dpdxFine", "dpdyFine", "dpdxCoarse", "dpdyCoarse", "fwidth",
        "countOneBits", "reverseBits", "firstLeadingBit", "firstTrailingBit", "quantizeToF16", "transpose"};
    if (sameAsArg.count(n) != 0) {
      if (n == "transpose") {
        return mat_t(a[0]->rows, a[0]->n);
      }
      return a.at(0);
    }
    if (n == "min" || n == "max" || n == "clamp" || n == "pow" || n == "step" || n == "atan2" || n == "smoothstep" ||
        n == "fma" || n == "reflect") {
      return common(0, a.size());
    }
    if (n == "mix") {
      return common(0, 2);
    }
    if (n == "select") {
      return common(0, 2);
    }
    if (n == "dot") {
      return scalar_t(a.at(0)->scalar);
    }
    if (n == "length" || n == "distance" || n == "determinant") {
      return scalar_t(is_abstract(a.at(0)->scalar) ? Scalar::AbsFloat : Scalar::F32);
    }
    if (n == "cross") {
      return common(0, 2);
    }
    if (n == "any" || n == "all") {
      return scalar_t(Scalar::Bool);
    }
    if (n == "extractBits" || n == "insertBits") {
      return a.at(0);
    }
    if (n == "unpack4x8unorm" || n == "unpack4x8snorm") {
      return vec_t(Scalar::F32, 4);
    }
    if (n == "unpack2x16unorm" || n == "unpack2x16snorm" || n == "unpack2x16float") {
      return vec_t(Scalar::F32, 2);
    }
    if (n == "pack4x8unorm" || n == "pack4x8snorm" || n == "pack2x16unorm" || n == "pack2x16snorm" ||
        n == "pack2x16float") {
      return scalar_t(Scalar::U32);
    }
    if (n == "arrayLength") {
      return scalar_t(Scalar::U32);
    }
    if (n == "bitcast") {
      return e.tmpl;
    }
    if (n == "textureSample" || n == "textureSampleBias" || n == "textureSampleLevel" || n == "textureSampleGrad" ||
        n == "textureLoad" || n == "textureGather") {
      const TypeP tex = a.at(n == "textureGather" && a.at(0)->kind != Kind::Texture ? 1 : 0);
      if (tex->depth && n != "textureGather") {
        return scalar_t(Scalar::F32);
      }
      return vec_t(tex->depth ? Scalar::F32 : tex->scalar, 4);
    }
    if (n == "textureSampleCompare" || n == "textureSampleCompareLevel") {
      return scalar_t(Scalar::F32);
    }
    if (n == "textureDimensions") {
      const TypeP tex = a.at(0);
      return tex->dim == TexDim::D3 ? vec_t(Scalar::U32, 3) : vec_t(Scalar::U32, 2);
    }
    if (n == "textureNumLevels" || n == "textureNumLayers" || n == "textureNumSamples") {
      return scalar_t(Scalar::U32);
    }
    return nullptr;
  }

  TypeP ctor_type(const Expr& e) {
    TypeP t = e.tmpl;
    if (t->kind == Kind::Vector && t->scalar == Scalar::None) {
      Scalar s = Scalar::None;
      for (const ExprP& arg : e.args) {
        const TypeP at = type_of(*arg);
        s = s == Scalar::None ? at->scalar : unify(s, at->scalar);
      }
      return vec_t(s == Scalar::None ? Scalar::AbsInt : s, t->n);
    }
    if (t->kind == Kind::Array && !t->elem) {
      TypeP elem;
      for (const ExprP& arg : e.args) {
        const TypeP at = type_of(*arg);
        elem = !elem ? at : (numeric_like(at) ? with_scalar(elem, unify(elem->scalar, at->scalar)) : elem);
      }
      return array_t(elem, static_cast<int>(e.args.size()));
    }
    return t;
  }

  TypeP type_of(const Expr& e) {
    if (e.type) {
      return e.type;
    }
    e.type = compute_type(e);
    return e.type;
  }

  TypeP compute_type(const Expr& e) {
    switch (e.k) {
    case Expr::Lit:
      return literal_type(e.text);
    case Expr::Ident: {
      if (const Local* l = find_local(e.text)) {
        return l->type;
      }
      if (TypeP t = global_type(e.text)) {
        return t;
      }
      fail("unknown identifier " + e.text);
    }
    case Expr::Unary: {
      const TypeP t = type_of(*e.args[0]);
      return t;
    }
    case Expr::Binary: {
      const TypeP l = type_of(*e.args[0]);
      const TypeP r = type_of(*e.args[1]);
      const std::string& op = e.text;
      if (op == "&&" || op == "||") {
        return scalar_t(Scalar::Bool);
      }
      if (op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" || op == ">=") {
        const int n = l->kind == Kind::Vector ? l->n : (r->kind == Kind::Vector ? r->n : 0);
        return n ? vec_t(Scalar::Bool, n) : scalar_t(Scalar::Bool);
      }
      if (op == "<<" || op == ">>") {
        return l;
      }
      if (op == "*" && (l->kind == Kind::Matrix || r->kind == Kind::Matrix)) {
        if (l->kind == Kind::Matrix && r->kind == Kind::Matrix) {
          return mat_t(r->n, l->rows);
        }
        if (l->kind == Kind::Matrix && r->kind == Kind::Vector) {
          return vec_t(Scalar::F32, l->rows);
        }
        if (l->kind == Kind::Vector && r->kind == Kind::Matrix) {
          return vec_t(Scalar::F32, r->n);
        }
        return l->kind == Kind::Matrix ? l : r;
      }
      const Scalar s = unify(l->scalar, r->scalar);
      if (l->kind == Kind::Vector) {
        return vec_t(s, l->n);
      }
      if (r->kind == Kind::Vector) {
        return vec_t(s, r->n);
      }
      return scalar_t(s);
    }
    case Expr::Call: {
      if (e.tmplIsCtor) {
        return ctor_type(e);
      }
      if (const auto it = m_mod.functions.find(e.text); it != m_mod.functions.end()) {
        return it->second.ret;
      }
      if (TypeP t = builtin_type(e)) {
        return t;
      }
      fail("unknown function " + e.text);
    }
    case Expr::Member: {
      TypeP base = type_of(*e.args[0]);
      if (base->kind == Kind::Ptr) {
        base = base->elem;
      }
      if (base->kind == Kind::Struct) {
        for (const Member& m : struct_decl(base->name).members) {
          if (m.name == e.text) {
            return m.type;
          }
        }
        fail("no member " + e.text + " in " + base->name);
      }
      if (base->kind == Kind::Vector) {
        if (e.text.size() == 1) {
          return scalar_t(base->scalar);
        }
        return vec_t(base->scalar, static_cast<int>(e.text.size()));
      }
      fail("member access on a non-struct");
    }
    case Expr::Index: {
      TypeP base = type_of(*e.args[0]);
      if (base->kind == Kind::Ptr) {
        base = base->elem;
      }
      if (base->kind == Kind::Array) {
        return base->elem;
      }
      if (base->kind == Kind::Vector) {
        return scalar_t(base->scalar);
      }
      if (base->kind == Kind::Matrix) {
        return vec_t(Scalar::F32, base->rows);
      }
      fail("index on a non-array");
    }
    case Expr::AddrOf: {
      Type t;
      t.kind = Kind::Ptr;
      t.elem = type_of(*e.args[0]);
      return make(t);
    }
    case Expr::Deref: {
      const TypeP t = type_of(*e.args[0]);
      return t->kind == Kind::Ptr ? t->elem : t;
    }
    }
    fail("bad expression");
  }

  // --- storage windows --------------------------------------------------------------------

  bool is_storage_global(const std::string& name) const {
    if (find_local(name)) {
      return false;
    }
    const auto it = m_mod.globals.find(name);
    return it != m_mod.globals.end() && it->second.space == "storage";
  }

  // The storage global or pointer parameter e names, if any.
  bool storage_ref(const Expr& e, std::string* global, int* window) const {
    const Expr* x = &e;
    if (x->k == Expr::AddrOf) {
      x = x->args[0].get();
    }
    if (x->k != Expr::Ident) {
      return false;
    }
    if (const Local* l = find_local(x->text)) {
      if (l->pointerParam && l->window >= 0) {
        *window = l->window;
        return true;
      }
      return false;
    }
    if (is_storage_global(x->text)) {
      *global = x->text;
      return true;
    }
    return false;
  }

  bool call_takes_storage(const Expr& e) const {
    if (e.k != Expr::Call) {
      return false;
    }
    for (const ExprP& a : e.args) {
      std::string g;
      int w = -1;
      if (storage_ref(*a, &g, &w)) {
        return true;
      }
    }
    return false;
  }

  // Finds the first immediate field (imm.x or imm.x.c) in e, not looking into storage calls.
  std::optional<int32_t> find_imm_field(const Expr& e) {
    if (e.k == Expr::Member) {
      const Expr& base = *e.args[0];
      std::string structName;
      if (base.k == Expr::Ident && is_immediate(base.text, &structName)) {
        return static_cast<int32_t>(member_offset(structName, e.text));
      }
      if (base.k == Expr::Member && base.args[0]->k == Expr::Ident && is_immediate(base.args[0]->text, &structName) &&
          e.text.size() == 1) {
        return static_cast<int32_t>(member_offset(structName, base.text) + 4 * swizzle_index(e.text[0]));
      }
    }
    if (call_takes_storage(e)) {
      return std::nullopt;
    }
    for (const ExprP& a : e.args) {
      if (const auto f = find_imm_field(*a)) {
        return f;
      }
    }
    return std::nullopt;
  }

  bool is_immediate(const std::string& name, std::string* structName) const {
    if (find_local(name)) {
      return false;
    }
    const auto it = m_mod.globals.find(name);
    if (it == m_mod.globals.end() || it->second.space != "immediate" || it->second.type->kind != Kind::Struct) {
      return false;
    }
    *structName = it->second.type->name;
    return true;
  }

  int window_for(const std::string& var, std::optional<int32_t> immOffset, uint32_t unit) {
    const WindowKey key{var, immOffset ? *immOffset : -1, immOffset ? unit : 1};
    if (const auto it = m_windows.find(key); it != m_windows.end()) {
      return it->second;
    }
    const int id = static_cast<int>(m_windowList.size());
    m_windows[key] = id;
    m_windowList.push_back(key);
    const GlobalVar& g = m_mod.globals.at(var);
    StorageWindow w;
    w.block = "q_sb" + std::to_string(id);
    w.group = g.attrs.group.value_or(0);
    w.binding = g.attrs.binding.value_or(0);
    w.immOffset = key.immOffset;
    w.immUnit = key.unit;
    m_refl->windows.push_back(w);
    if (key.immOffset >= 0) {
      m_refl->usesImmediates = true;
    }
    return id;
  }

  // --- expression emission ----------------------------------------------------------------

  std::string literal(const std::string& text, Scalar want) {
    if (text == "true" || text == "false") {
      return text;
    }
    std::string t = text;
    const bool hex = t.size() > 1 && (t[1] == 'x' || t[1] == 'X');
    char suffix = 0;
    if (!t.empty() && (t.back() == 'u' || t.back() == 'i' || (t.back() == 'f' && !hex) || t.back() == 'h')) {
      suffix = t.back();
      t.pop_back();
    }
    Scalar s = literal_type(text)->scalar;
    if (is_abstract(s)) {
      s = want == Scalar::None || want == Scalar::Bool ? concrete(s) : concrete(want);
    }
    (void)suffix;
    const bool isFloatText = !hex && (t.find('.') != std::string::npos || t.find('e') != std::string::npos ||
                                      t.find('E') != std::string::npos);
    switch (s) {
    case Scalar::F32: {
      if (isFloatText) {
        if (t.front() == '.') {
          t = "0" + t;
        }
        if (t.back() == '.') {
          t += "0";
        }
        return t;
      }
      const double v = static_cast<double>(std::strtoull(t.c_str(), nullptr, 0));
      std::ostringstream os;
      os.precision(17);
      os << v;
      std::string out = os.str();
      if (out.find('.') == std::string::npos && out.find('e') == std::string::npos) {
        out += ".0";
      }
      return out;
    }
    case Scalar::U32:
      if (isFloatText) {
        return std::to_string(static_cast<unsigned long long>(std::strtod(t.c_str(), nullptr))) + "u";
      }
      return t + "u";
    case Scalar::I32:
      if (isFloatText) {
        return std::to_string(static_cast<long long>(std::strtod(t.c_str(), nullptr)));
      }
      return t;
    default:
      return t;
    }
  }

  // Emits e. want is the scalar an abstract-typed e must become.
  std::string gen(const Expr& e, Scalar want = Scalar::None) {
    const TypeP t = type_of(e);
    Scalar target = want;
    if (!numeric_like(t) || !is_abstract(t->scalar)) {
      target = Scalar::None;
    }
    if (target == Scalar::Bool) {
      target = Scalar::None;
    }
    switch (e.k) {
    case Expr::Lit:
      return literal(e.text, target);
    case Expr::Ident:
      return gen_ident(e);
    case Expr::Unary: {
      const TypeP at = type_of(*e.args[0]);
      const std::string a = gen(*e.args[0], target);
      if (e.text == "!" && at->kind == Kind::Vector) {
        return "not(" + a + ")";
      }
      return "(" + e.text + a + ")";
    }
    case Expr::Binary:
      return gen_binary(e, target);
    case Expr::Call:
      return gen_call(e, target);
    case Expr::Member: {
      const Expr& base = *e.args[0];
      TypeP bt = type_of(base);
      std::string b = gen(base, target);
      if (bt->kind == Kind::Ptr) {
        bt = bt->elem;
      }
      if (bt->kind == Kind::Struct) {
        return b + "." + mangle(e.text);
      }
      return b + "." + e.text;
    }
    case Expr::Index:
      return gen_index(e);
    case Expr::AddrOf:
      return gen(*e.args[0], target);
    case Expr::Deref:
      return gen(*e.args[0], target);
    }
    fail("bad expression");
  }

  std::string gen_ident(const Expr& e) {
    if (const Local* l = find_local(e.text)) {
      if (l->pointerParam && l->window >= 0) {
        fail("storage pointer used outside a call or index");
      }
      return l->glsl;
    }
    const auto g = m_mod.globals.find(e.text);
    if (g != m_mod.globals.end()) {
      const GlobalVar& v = g->second;
      if (v.space == "uniform" || v.space == "immediate") {
        use_uniform(v);
      } else if (v.space == "private") {
        m_privatesUsed.insert(v.name);
        use_struct(v.type);
      } else if (v.space == "storage") {
        fail("storage buffer " + v.name + " used outside a call or index");
      } else {
        fail("texture or sampler " + v.name + " used outside a texture call");
      }
      return mangle(v.name);
    }
    if (const auto c = m_mod.consts.find(e.text); c != m_mod.consts.end()) {
      m_constsUsed.insert(c->first);
      return mangle(c->first);
    }
    fail("unknown identifier " + e.text);
  }

  void use_uniform(const GlobalVar& v) {
    use_struct(v.type);
    if (!m_uniformsUsed.insert(v.name).second) {
      return;
    }
    if (v.space == "immediate") {
      m_refl->usesImmediates = true;
      return;
    }
    UniformBinding u;
    u.group = v.attrs.group.value_or(0);
    u.binding = v.attrs.binding.value_or(0);
    u.block = "q_ub" + std::to_string(u.group) + "_" + std::to_string(u.binding);
    u.size = layout_of(v.type).size;
    m_refl->uniforms.push_back(u);
  }

  // The value of an integer literal, if the expression is one.
  static std::optional<uint32_t> literal_u32(const Expr& e) {
    if (e.k != Expr::Lit || e.text.empty() || e.text.find_first_of(".eEpP") != std::string::npos ||
        (e.text.find_first_of("xX") == std::string::npos && e.text.find_first_of("fh") != std::string::npos)) {
      return std::nullopt;
    }
    char* end = nullptr;
    const unsigned long v = std::strtoul(e.text.c_str(), &end, 0);
    if (end == e.text.c_str() || (*end != '\0' && std::string(end) != "u" && std::string(end) != "i")) {
      return std::nullopt;
    }
    return static_cast<uint32_t>(v);
  }

  // The condition of `if (c) { discard; }`. CafeGLSL turns a conditional discard into a KILL*
  // instruction on the condition's compare. For an integer compare against a literal, as in the
  // alpha test's !(alpha > 0u), that can be KILLGE_INT, which Latte runs but Cemu's shader
  // decompiler does not know (it drops the draw). Written as a strict "<" or ">" the discard is
  // KILLGT_INT, which both know.
  std::string gen_discard_condition(const Expr& cond) {
    const Expr* cmp = &cond;
    bool negate = false;
    if (cmp->k == Expr::Unary && cmp->text == "!" && cmp->args.size() == 1) {
      cmp = cmp->args[0].get();
      negate = true;
    }
    // The alpha test writes a single comparison as (a || a) when both of its compares agree.
    while (cmp->k == Expr::Binary && (cmp->text == "||" || cmp->text == "&&") && cmp->args.size() == 2 &&
           gen(*cmp->args[0]) == gen(*cmp->args[1])) {
      cmp = cmp->args[0].get();
    }
    if (cmp->k != Expr::Binary || cmp->args.size() != 2) {
      return gen(cond);
    }
    std::string op = cmp->text;
    if (op != "<" && op != ">" && op != "<=" && op != ">=") {
      return gen(cond);
    }
    const TypeP l = type_of(*cmp->args[0]);
    const TypeP r = type_of(*cmp->args[1]);
    const std::optional<uint32_t> n = literal_u32(*cmp->args[1]);
    const Scalar s = concrete(unify(l->scalar, r->scalar));
    if (!n || l->kind != Kind::Scalar || r->kind != Kind::Scalar || (s != Scalar::U32 && s != Scalar::I32)) {
      return gen(cond);
    }
    if (negate) {
      op = op == "<" ? ">=" : op == ">" ? "<=" : op == "<=" ? ">" : "<";
    }
    // Only unsigned literals are made strict here; a <= max or a >= 0 stays as it is.
    int64_t bound = s == Scalar::U32 ? static_cast<int64_t>(*n) : static_cast<int64_t>(static_cast<int32_t>(*n));
    const int64_t lo = s == Scalar::U32 ? 0 : INT32_MIN;
    const int64_t hi = s == Scalar::U32 ? static_cast<int64_t>(UINT32_MAX) : INT32_MAX;
    if (op == "<=" && bound < hi) {
      op = "<";
      ++bound;
    } else if (op == ">=" && bound > lo) {
      op = ">";
      --bound;
    } else if (op == "<=" || op == ">=") {
      return gen(cond);
    }
    const std::string a = gen(*cmp->args[0], s);
    if (s == Scalar::U32) {
      return "(int(" + a + " ^ 0x80000000u) " + op + " int(" + std::to_string(bound) + "u ^ 0x80000000u))";
    }
    return "(" + a + " " + op + " " + std::to_string(bound) + ")";
  }

  std::string gen_binary(const Expr& e, Scalar want) {
    const TypeP l = type_of(*e.args[0]);
    const TypeP r = type_of(*e.args[1]);
    const std::string& op = e.text;
    if (op == "&&" || op == "||") {
      return "(" + gen(*e.args[0]) + " " + op + " " + gen(*e.args[1]) + ")";
    }
    const bool shift = op == "<<" || op == ">>";
    Scalar s;
    if (shift) {
      s = is_abstract(l->scalar) ? want : Scalar::None;
    } else {
      s = unify(l->scalar, r->scalar);
      if (is_abstract(s)) {
        s = want != Scalar::None ? want : Scalar::None;
      }
    }
    const bool cmp = op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" || op == ">=";
    if (cmp && is_abstract(unify(l->scalar, r->scalar))) {
      s = concrete(unify(l->scalar, r->scalar));
    }
    const std::string a = gen(*e.args[0], s);
    const std::string b = gen(*e.args[1], shift ? (is_abstract(r->scalar) ? Scalar::U32 : Scalar::None) : s);
    if (cmp && (l->kind == Kind::Vector || r->kind == Kind::Vector)) {
      static const std::map<std::string, std::string> fns = {{"==", "equal"},         {"!=", "notEqual"},
                                                             {"<", "lessThan"},       {">", "greaterThan"},
                                                             {"<=", "lessThanEqual"}, {">=", "greaterThanEqual"}};
      const TypeP vt = l->kind == Kind::Vector ? l : r;
      const std::string vs = glsl_type(concretize(with_scalar(vt, concrete(unify(l->scalar, r->scalar)))));
      const std::string av = l->kind == Kind::Vector ? a : vs + "(" + a + ")";
      const std::string bv = r->kind == Kind::Vector ? b : vs + "(" + b + ")";
      return fns.at(op) + "(" + av + ", " + bv + ")";
    }
    if ((op == "<" || op == ">" || op == "<=" || op == ">=") && (is_abstract(s) ? concrete(s) : s) == Scalar::U32) {
      // Compared as ints with the sign bit flipped, which orders them the same. An unsigned
      // comparison that feeds a branch or a discard compiles to PRED_SETGE_UINT or KILLGT_UINT,
      // valid on Latte but unknown to Cemu's shader decompiler, which then drops the draw.
      return "(int(" + a + " ^ 0x80000000u) " + op + " int(" + b + " ^ 0x80000000u))";
    }
    if ((op == "/" || op == "%") && l->kind == Kind::Scalar && r->kind == Kind::Scalar &&
        (is_abstract(s) ? concrete(s) : s) == Scalar::U32) {
      // CafeGLSL's uint division makes Latte code Cemu refuses (PV/PS read before written);
      // a division by a power of two is a shift, which also needs q_shr.
      if (const std::optional<uint32_t> n = literal_u32(*e.args[1]); n && *n != 0 && (*n & (*n - 1)) == 0) {
        if (op == "%") {
          return "(" + a + " & " + std::to_string(*n - 1) + "u)";
        }
        uint32_t k = 0;
        while ((1u << k) != *n) {
          ++k;
        }
        return k == 0 ? a : "q_shr(" + a + ", " + std::to_string(k) + "u)";
      }
      return std::string(op == "/" ? "q_udiv(" : "q_umod(") + a + ", " + b + ")";
    }
    if (op == "%" && is_float(unify(l->scalar, r->scalar))) {
      return "q_fmod(" + a + ", " + b + ")";
    }
    if ((op == "&" || op == "|" || op == "^") && unify(l->scalar, r->scalar) == Scalar::Bool) {
      if (l->kind == Kind::Vector) {
        fail("bitwise operator on bool vectors");
      }
      const std::string lop = op == "&" ? "&&" : op == "|" ? "||" : "^^";
      return "(" + a + " " + lop + " " + b + ")";
    }
    if (op == ">>" && (is_abstract(l->scalar) ? s : l->scalar) == Scalar::U32) {
      return "q_shr(" + a + ", " + b + ")";
    }
    if (op == ">>" && (is_abstract(l->scalar) ? s : l->scalar) == Scalar::I32) {
      const std::string amount = r->kind == Kind::Vector ? "uvec" + std::to_string(r->n) : "uint";
      return "q_asr(" + a + ", " + amount + "(" + b + "))";
    }
    // GLSL has no implicit scalar/vector conversion between int and uint in arithmetic:
    // WGSL forbids those too, so operands already agree.
    return "(" + a + " " + op + " " + b + ")";
  }

  std::string gen_index(const Expr& e) {
    const Expr& base = *e.args[0];
    std::string g;
    int window = -1;
    if (storage_ref(base, &g, &window)) {
      bool direct = false;
      if (window < 0) {
        window = window_for(g, find_imm_field(*e.args[1]), 4);
        direct = true;
      }
      const std::string idx = gen(*e.args[1], Scalar::U32);
      const std::string sb = "q_sb" + std::to_string(window);
      // A direct index reads data the CPU wrote (big-endian words) through a uniform block,
      // which the GPU reads little-endian: swap it. Indexing through a pointer parameter is
      // Aurora's byte-addressed loader for GX data, which already assumes little-endian words.
      const std::string load = sb + "_ld(uint(" + idx + "))";
      return direct ? "q_bswap(" + load + ")" : load;
    }
    const TypeP baseType = type_of(base);
    if (baseType->kind == Kind::Array && e.args[1]->k != Expr::Lit && !in_uniform_block(base)) {
      // Mesa's r600 backend (CafeGLSL 0.3.0) crashes on a variable index into a local or
      // private array, such as the fullscreen-triangle positions Aurora indexes by
      // vertex_index. Read through a helper that only uses constant indices instead.
      return array_read_helper(baseType) + "(" + gen(base) + ", int(" + gen(*e.args[1], Scalar::I32) + "))";
    }
    return gen(base) + "[" + gen(*e.args[1], Scalar::I32) + "]";
  }

  // Whether an access path starts at a uniform buffer or an immediate, which live in
  // uniform blocks that the GPU indexes directly.
  bool in_uniform_block(const Expr& e) const {
    const Expr* root = &e;
    while (root->k == Expr::Member || root->k == Expr::Index || root->k == Expr::Deref || root->k == Expr::AddrOf) {
      root = root->args[0].get();
    }
    if (root->k != Expr::Ident || find_local(root->text) != nullptr) {
      return false;
    }
    const auto it = m_mod.globals.find(root->text);
    return it != m_mod.globals.end() && (it->second.space == "uniform" || it->second.space == "immediate");
  }

  std::string array_read_helper(const TypeP& arrayType) {
    const std::string key = glsl_type(arrayType);
    if (const auto it = m_arrayHelpers.find(key); it != m_arrayHelpers.end()) {
      return it->second.first;
    }
    const std::string name = "q_aget" + std::to_string(m_arrayHelpers.size());
    const std::string elem = glsl_type(arrayType->elem);
    std::string def = elem + " " + name + "(" + glsl_decl(arrayType, "a") + ", int i) {\n";
    for (int i = arrayType->count - 1; i > 0; --i) {
      def += "  if (i == " + std::to_string(i) + ") return a[" + std::to_string(i) + "];\n";
    }
    def += "  return a[0];\n}\n";
    m_arrayHelpers[key] = {name, def};
    return name;
  }

  // GLSL array type -> helper name and definition.
  std::map<std::string, std::pair<std::string, std::string>> m_arrayHelpers;

  std::string sampler_for(const Expr& texArg, const Expr* sampArg) {
    if (texArg.k != Expr::Ident || (sampArg && sampArg->k != Expr::Ident)) {
      fail("texture and sampler arguments must be globals");
    }
    const auto key = std::make_pair(texArg.text, sampArg ? sampArg->text : std::string());
    if (const auto it = m_samplers.find(key); it != m_samplers.end()) {
      return it->second;
    }
    if (sampArg == nullptr) {
      // Size queries and texel fetches ignore the sampler state, so they reuse a sampler the
      // texture already has rather than taking a second texture slot for the same texture.
      const std::string plainType = glsl_sampler_type(type_of(texArg), false);
      for (const auto& [k, name] : m_samplers) {
        const auto type = m_samplerTypes.find(name);
        if (k.first == texArg.text && type != m_samplerTypes.end() && type->second == plainType) {
          return name;
        }
      }
    }
    const GlobalVar& tv = m_mod.globals.at(texArg.text);
    const std::string name = "q_t" + std::to_string(m_samplers.size()) + "_" + mangle(texArg.text);
    m_samplers[key] = name;
    SamplerBinding b;
    b.name = name;
    b.textureGroup = tv.attrs.group.value_or(0);
    b.textureBinding = tv.attrs.binding.value_or(0);
    if (sampArg) {
      const GlobalVar& sv = m_mod.globals.at(sampArg->text);
      b.samplerGroup = sv.attrs.group.value_or(0);
      b.samplerBinding = sv.attrs.binding.value_or(0);
    } else {
      b.samplerGroup = UINT32_MAX;
      b.samplerBinding = UINT32_MAX;
    }
    m_refl->samplers.push_back(b);
    return name;
  }

  std::string glsl_sampler_type(const TypeP& tex, bool comparison) const {
    std::string prefix = tex->depth ? "" : vec_prefix(tex->scalar);
    std::string base;
    switch (tex->dim) {
    case TexDim::D2:
      base = tex->multisampled ? "sampler2DMS" : "sampler2D";
      break;
    case TexDim::D2Array:
      base = "sampler2DArray";
      break;
    case TexDim::Cube:
      base = "samplerCube";
      break;
    case TexDim::D3:
      base = "sampler3D";
      break;
    }
    if (comparison && tex->depth) {
      base += "Shadow";
    }
    return prefix + base;
  }

  std::map<std::string, std::string> m_samplerTypes; // glsl name -> declaration type

  std::string gen_texture_call(const Expr& e) {
    const std::string& n = e.text;
    const auto arg = [&](size_t i) -> const Expr& { return *e.args.at(i); };
    if (n == "textureDimensions" || n == "textureLoad" || n == "textureNumLevels") {
      const TypeP tex = type_of(arg(0));
      const std::string s = sampler_for(arg(0), nullptr);
      m_samplerTypes[s] = glsl_sampler_type(tex, false);
      if (n == "textureDimensions") {
        const std::string lvl = e.args.size() > 1 ? "int(" + gen(arg(1), Scalar::I32) + ")" : "0";
        if (tex->multisampled) {
          return "uvec2(textureSize(" + s + "))";
        }
        if (tex->dim == TexDim::D3) {
          return "uvec3(textureSize(" + s + ", " + lvl + "))";
        }
        return "uvec2(textureSize(" + s + ", " + lvl + ").xy)";
      }
      if (n == "textureNumLevels") {
        fail("textureNumLevels is not supported");
      }
      std::string coord = "ivec2(" + gen(arg(1), Scalar::I32) + ")";
      std::string call;
      if (tex->dim == TexDim::D2Array) {
        coord = "ivec3(" + gen(arg(1), Scalar::I32) + ", int(" + gen(arg(2), Scalar::I32) + "))";
        call = "texelFetch(" + s + ", " + coord + ", int(" + gen(arg(3), Scalar::I32) + "))";
      } else {
        call = "texelFetch(" + s + ", " + coord + ", int(" + gen(arg(2), Scalar::I32) + "))";
      }
      return tex->depth ? call + ".r" : call;
    }
    size_t texIdx = 0;
    std::string gatherComp;
    if (n == "textureGather" && type_of(arg(0))->kind != Kind::Texture) {
      gatherComp = ", int(" + gen(arg(0), Scalar::I32) + ")";
      texIdx = 1;
    }
    const TypeP tex = type_of(arg(texIdx));
    const TypeP samp = type_of(arg(texIdx + 1));
    const bool compare = n == "textureSampleCompare" || n == "textureSampleCompareLevel";
    const std::string s = sampler_for(arg(texIdx), &arg(texIdx + 1));
    m_samplerTypes[s] = glsl_sampler_type(tex, compare || samp->comparison);
    std::string coord = gen(arg(texIdx + 2), Scalar::F32);
    size_t next = texIdx + 3;
    if (tex->dim == TexDim::D2Array) {
      coord = "vec3(" + coord + ", float(" + gen(arg(next), Scalar::I32) + "))";
      ++next;
    }
    if (compare) {
      const std::string ref = gen(arg(next), Scalar::F32);
      const std::string c = "vec3(" + coord + ", " + ref + ")";
      return n == "textureSampleCompare" ? "texture(" + s + ", " + c + ")" : "textureLod(" + s + ", " + c + ", 0.0)";
    }
    std::string call;
    if (n == "textureSample") {
      call = "texture(" + s + ", " + coord + ")";
    } else if (n == "textureSampleBias") {
      call = "texture(" + s + ", " + coord + ", " + gen(arg(next), Scalar::F32) + ")";
    } else if (n == "textureSampleLevel") {
      call = "textureLod(" + s + ", " + coord + ", float(" + gen(arg(next), Scalar::F32) + "))";
    } else if (n == "textureSampleGrad") {
      call = "textureGrad(" + s + ", " + coord + ", " + gen(arg(next), Scalar::F32) + ", " +
             gen(arg(next + 1), Scalar::F32) + ")";
    } else if (n == "textureGather") {
      call = "textureGather(" + s + ", " + coord + gatherComp + ")";
    } else {
      fail("unsupported texture function " + n);
    }
    if (tex->depth && n != "textureGather") {
      return call + ".r";
    }
    return call;
  }

  std::string join_args(const Expr& e, Scalar want, size_t from = 0) {
    std::string out;
    for (size_t i = from; i < e.args.size(); ++i) {
      out += (i > from ? ", " : "") + gen(*e.args[i], want);
    }
    return out;
  }

  std::string gen_call(const Expr& e, Scalar want) {
    const TypeP rt = type_of(e);
    if (e.tmplIsCtor) {
      TypeP t = rt;
      if (type_abstract(t)) {
        t = want != Scalar::None ? with_scalar(t, want) : concretize(t);
      }
      use_struct(t);
      if (t->kind == Kind::Struct) {
        const StructDecl& s = struct_decl(t->name);
        if (e.args.empty()) {
          return zero_value(t);
        }
        std::string out = t->name + "(";
        for (size_t i = 0; i < e.args.size(); ++i) {
          const TypeP mt = s.members.at(i).type;
          out += (i ? ", " : "") + gen(*e.args[i], numeric_like(mt) ? mt->scalar : Scalar::None);
        }
        return out + ")";
      }
      if (e.args.empty()) {
        return zero_value(t);
      }
      if (t->kind == Kind::Array) {
        return glsl_type(t) + "(" + join_args(e, numeric_like(t->elem) ? t->elem->scalar : Scalar::None) + ")";
      }
      const Scalar s = t->kind == Kind::Matrix ? Scalar::F32 : t->scalar;
      // A conversion like f32(u) keeps the argument's own type; abstract arguments take s.
      return glsl_type(t) + "(" + join_args(e, s) + ")";
    }
    const std::string& n = e.text;
    if (const auto it = m_mod.functions.find(n); it != m_mod.functions.end()) {
      return gen_user_call(e, it->second);
    }
    if (n.rfind("texture", 0) == 0) {
      return gen_texture_call(e);
    }
    const Scalar s = numeric_like(rt) && !is_abstract(rt->scalar) ? rt->scalar : (want != Scalar::None ? want : concrete(rt->scalar));
    if (n == "bitcast") {
      const TypeP src = concretize(type_of(*e.args[0]));
      const std::string a = gen(*e.args[0]);
      const Scalar from = src->scalar;
      const Scalar to = e.tmpl->scalar;
      if (from == to) {
        return a;
      }
      if (to == Scalar::F32) {
        return std::string(from == Scalar::U32 ? "uintBitsToFloat(" : "intBitsToFloat(") + a + ")";
      }
      if (from == Scalar::F32) {
        return std::string(to == Scalar::U32 ? "floatBitsToUint(" : "floatBitsToInt(") + a + ")";
      }
      return glsl_type(e.tmpl) + "(" + a + ")";
    }
    if (n == "select") {
      return "q_sel(" + gen(*e.args[0], s) + ", " + gen(*e.args[1], s) + ", " + gen(*e.args[2]) + ")";
    }
    if (n == "extractBits") {
      const Scalar es = type_of(*e.args[0])->scalar;
      if ((is_abstract(es) ? s : es) == Scalar::U32) {
        return "q_ubfe(" + gen(*e.args[0], s) + ", " + gen(*e.args[1], Scalar::U32) + ", " +
               gen(*e.args[2], Scalar::U32) + ")";
      }
      return "bitfieldExtract(" + gen(*e.args[0], s) + ", int(" + gen(*e.args[1], Scalar::U32) + "), int(" +
             gen(*e.args[2], Scalar::U32) + "))";
    }
    if (n == "insertBits") {
      return "bitfieldInsert(" + gen(*e.args[0], s) + ", " + gen(*e.args[1], s) + ", int(" +
             gen(*e.args[2], Scalar::U32) + "), int(" + gen(*e.args[3], Scalar::U32) + "))";
    }
    if (n == "arrayLength") {
      std::string g;
      int w = -1;
      if (!storage_ref(*e.args[0], &g, &w)) {
        fail("arrayLength of a non-storage array");
      }
      return std::to_string(WindowWords) + "u";
    }
    if (n == "saturate") {
      const std::string zero = literal("0", s);
      const std::string one = literal("1", s);
      return "clamp(" + gen(*e.args[0], s) + ", " + zero + ", " + one + ")";
    }
    if (n == "mix") {
      const TypeP t3 = type_of(*e.args[2]);
      return "mix(" + gen(*e.args[0], s) + ", " + gen(*e.args[1], s) + ", " +
             gen(*e.args[2], is_abstract(t3->scalar) ? Scalar::F32 : Scalar::None) + ")";
    }
    static const std::map<std::string, std::string> renames = {
        {"inverseSqrt", "inversesqrt"},  {"countOneBits", "bitCount"},     {"reverseBits", "bitfieldReverse"},
        {"firstLeadingBit", "findMSB"},  {"firstTrailingBit", "findLSB"},  {"dpdx", "dFdx"},
        {"dpdy", "dFdy"},                {"dpdxFine", "dFdx"},             {"dpdyFine", "dFdy"},
        {"dpdxCoarse", "dFdx"},          {"dpdyCoarse", "dFdy"},           {"atan2", "atan"},
        {"round", "roundEven"},          {"unpack4x8unorm", "unpackUnorm4x8"}, {"unpack4x8snorm", "unpackSnorm4x8"},
        {"pack4x8unorm", "packUnorm4x8"}, {"pack4x8snorm", "packSnorm4x8"}, {"unpack2x16unorm", "unpackUnorm2x16"},
        {"pack2x16unorm", "packUnorm2x16"}, {"unpack2x16float", "unpackHalf2x16"}, {"pack2x16float", "packHalf2x16"}};
    std::string fname = n;
    if (const auto it = renames.find(n); it != renames.end()) {
      fname = it->second;
    }
    static const std::unordered_set<std::string> numericArgs = {
        "min", "max", "clamp", "pow", "step", "atan2", "smoothstep", "fma", "reflect", "cross", "dot", "distance",
        "abs", "sign", "floor", "ceil", "round", "trunc", "fract", "sqrt", "inverseSqrt", "exp", "exp2", "log",
        "log2", "sin", "cos", "tan", "asin", "acos", "atan", "normalize", "length", "radians", "degrees"};
    if (numericArgs.count(n) != 0) {
      Scalar argScalar = s;
      if (n == "dot" || n == "length" || n == "distance") {
        Scalar u = Scalar::None;
        for (const ExprP& a : e.args) {
          const Scalar as = type_of(*a)->scalar;
          u = u == Scalar::None ? as : unify(u, as);
        }
        argScalar = is_abstract(u) ? (want != Scalar::None ? want : concrete(u)) : u;
      }
      return fname + "(" + join_args(e, argScalar) + ")";
    }
    return fname + "(" + join_args(e, Scalar::None) + ")";
  }

  std::string gen_user_call(const Expr& e, const Function& f) {
    std::vector<int> windows;
    std::string args;
    bool first = true;
    for (size_t i = 0; i < e.args.size(); ++i) {
      const Param& p = f.params.at(i);
      if (p.type->kind == Kind::Ptr && p.type->space == "storage") {
        std::string g;
        int w = -1;
        if (!storage_ref(*e.args[i], &g, &w)) {
          fail("storage pointer argument is not a storage buffer");
        }
        if (w < 0) {
          // Key the window by the immediate field the call's other arguments start from.
          std::optional<int32_t> field;
          for (size_t j = 0; j < e.args.size() && !field; ++j) {
            if (j != i) {
              field = find_imm_field(*e.args[j]);
            }
          }
          uint32_t unit = 1;
          for (const Param& q : f.params) {
            if (q.name.find("word") != std::string::npos) {
              unit = 4;
            }
          }
          w = window_for(g, field, unit);
        }
        windows.push_back(w);
        continue;
      }
      const std::string a = p.type->kind == Kind::Ptr ? gen(*e.args[i])
                                                      : gen(*e.args[i], numeric_like(p.type) ? p.type->scalar : Scalar::None);
      args += (first ? "" : ", ") + a;
      first = false;
    }
    return instance_name(f, windows) + "(" + args + ")";
  }

  std::string instance_name(const Function& f, const std::vector<int>& windows) {
    std::string name = mangle(f.name);
    for (int w : windows) {
      name += "_w" + std::to_string(w);
    }
    if (m_instanceByName.count(name) == 0) {
      m_instanceByName[name] = m_instances.size();
      m_instances.push_back({f.name, windows, name});
    }
    return name;
  }

  std::string zero_value(const TypeP& t) {
    switch (t->kind) {
    case Kind::Scalar:
      return concrete(t->scalar) == Scalar::Bool ? "false" : literal("0", concrete(t->scalar));
    case Kind::Vector:
      return glsl_type(t) + "(" + (concrete(t->scalar) == Scalar::Bool ? "false" : literal("0", concrete(t->scalar))) + ")";
    case Kind::Matrix:
      return glsl_type(t) + "(0.0)";
    case Kind::Array: {
      std::string out = glsl_type(t) + "(";
      const std::string z = zero_value(t->elem);
      for (int i = 0; i < t->count; ++i) {
        out += (i ? ", " : "") + z;
      }
      return out + ")";
    }
    case Kind::Struct: {
      use_struct(t);
      std::string out = t->name + "(";
      const StructDecl& s = struct_decl(t->name);
      for (size_t i = 0; i < s.members.size(); ++i) {
        out += (i ? ", " : "") + zero_value(s.members[i].type);
      }
      return out + ")";
    }
    default:
      fail("no zero value for this type");
    }
  }

  // --- statements -------------------------------------------------------------------------

  static std::string indent(int depth) { return std::string(static_cast<size_t>(depth) * 2, ' '); }

  std::string local_name(const std::string& name) {
    std::string base = mangle(name);
    // GLSL forbids redeclaring a name in the same scope; WGSL forbids it too, so the base
    // name is enough. Shadowing in a nested scope is fine in both.
    return base;
  }

  // Whether evaluating e can have no effect but its value: no user function calls.
  bool pure_expr(const Expr& e) const {
    if (e.k == Expr::Call && m_mod.functions.count(e.text) != 0) {
      return false;
    }
    for (const ExprP& a : e.args) {
      if (a && !pure_expr(*a)) {
        return false;
      }
    }
    return true;
  }

  // The value an 'if (c) { return a; } [else] return b;' returns, as one select, when both
  // values are pure; nullptr otherwise.
  ExprP select_return(const Stmt& s, const Stmt* next) {
    if (m_inEntry || s.k != Stmt::If || s.body.size() != 1 || s.body[0]->k != Stmt::Return || !s.body[0]->rhs) {
      return nullptr;
    }
    const Stmt* other = nullptr;
    if (s.elseBody.size() == 1) {
      other = s.elseBody[0].get();
    } else if (s.elseBody.empty()) {
      other = next;
    }
    if (other == nullptr || other->k != Stmt::Return || !other->rhs) {
      return nullptr;
    }
    const ExprP& a = s.body[0]->rhs;
    const ExprP& b = other->rhs;
    if (!pure_expr(*a) || !pure_expr(*b) || !pure_expr(*s.rhs) || type_of(*s.rhs)->kind != Kind::Scalar) {
      return nullptr;
    }
    auto sel = std::make_shared<Expr>();
    sel->k = Expr::Call;
    sel->text = "select";
    sel->args = {b, a, s.rhs};
    return sel;
  }

  void gen_block(const std::vector<StmtP>& body, std::string& out, int depth) {
    m_scopes.emplace_back();
    gen_stmts(body, out, depth);
    m_scopes.pop_back();
  }

  // The statements of a block, in the current scope.
  void gen_stmts(const std::vector<StmtP>& body, std::string& out, int depth) {
    for (size_t i = 0; i < body.size(); ++i) {
      // Latte code with a uniform block fetch under a branch is refused by Cemu, and CafeGLSL
      // keeps such branches; a select evaluates both sides unconditionally instead. This is
      // the shape of Aurora's bounds-checked storage loads.
      const Stmt* next = i + 1 < body.size() ? body[i + 1].get() : nullptr;
      if (const ExprP sel = select_return(*body[i], next)) {
        Stmt ret;
        ret.k = Stmt::Return;
        ret.rhs = sel;
        gen_stmt(ret, out, depth);
        if (body[i]->elseBody.empty()) {
          ++i; // The return after the if is part of the select.
        }
        continue;
      }
      gen_stmt(*body[i], out, depth);
    }
  }

  std::string gen_simple(const Stmt& s) {
    switch (s.k) {
    case Stmt::Let:
    case Stmt::Var:
    case Stmt::Const: {
      TypeP t = s.declType;
      std::string init;
      if (s.rhs) {
        const TypeP it = type_of(*s.rhs);
        if (!t) {
          t = concretize(it);
        }
        if (t->kind == Kind::Ptr) {
          fail("pointer-typed local " + s.name);
        }
        init = gen(*s.rhs, numeric_like(t) ? t->scalar : Scalar::None);
      } else {
        init = zero_value(t);
      }
      use_struct(t);
      const std::string g = local_name(s.name);
      declare(s.name, t, g);
      return glsl_decl(t, g) + " = " + init;
    }
    case Stmt::Assign: {
      const TypeP lt = type_of(*s.lhs);
      const Scalar ls = numeric_like(lt) ? lt->scalar : Scalar::None;
      if (s.name == "%=" && is_float(ls)) {
        const std::string l = gen(*s.lhs);
        return l + " = q_fmod(" + l + ", " + gen(*s.rhs, Scalar::F32) + ")";
      }
      const bool shift = s.name == "<<=" || s.name == ">>=";
      if ((s.name == "/=" || s.name == "%=") && ls == Scalar::U32 && lt->kind == Kind::Scalar) {
        const std::string l = gen(*s.lhs);
        return l + " = " + (s.name == "/=" ? "q_udiv(" : "q_umod(") + l + ", " + gen(*s.rhs, Scalar::U32) + ")";
      }
      if (s.name == ">>=" && ls == Scalar::U32) {
        const std::string l = gen(*s.lhs);
        return l + " = q_shr(" + l + ", " + gen(*s.rhs, Scalar::U32) + ")";
      }
      return gen(*s.lhs) + " " + s.name + " " + gen(*s.rhs, shift ? Scalar::U32 : ls);
    }
    case Stmt::Incr:
      return gen(*s.lhs) + s.name;
    case Stmt::ExprS:
      return gen(*s.rhs);
    default:
      fail("bad simple statement");
    }
  }

  void gen_stmt(const Stmt& s, std::string& out, int depth) {
    const std::string ind = indent(depth);
    switch (s.k) {
    case Stmt::Block:
      out += ind + "{\n";
      gen_block(s.body, out, depth + 1);
      out += ind + "}\n";
      return;
    case Stmt::Let:
    case Stmt::Var:
    case Stmt::Const:
    case Stmt::Assign:
    case Stmt::Incr:
    case Stmt::ExprS:
      out += ind + gen_simple(s) + ";\n";
      return;
    case Stmt::If:
      if (s.elseBody.empty() && s.body.size() == 1 && s.body[0]->k == Stmt::Discard) {
        out += ind + "if (" + gen_discard_condition(*s.rhs) + ") {\n";
        gen_block(s.body, out, depth + 1);
        out += ind + "}\n";
        return;
      }
      out += ind + "if (" + gen(*s.rhs) + ") {\n";
      gen_block(s.body, out, depth + 1);
      if (!s.elseBody.empty()) {
        out += ind + "} else {\n";
        gen_block(s.elseBody, out, depth + 1);
      }
      out += ind + "}\n";
      return;
    case Stmt::For: {
      m_scopes.emplace_back();
      const std::string init = s.init ? gen_simple(*s.init) : "";
      const std::string cond = s.rhs ? gen(*s.rhs) : "";
      const std::string update = s.update ? gen_simple(*s.update) : "";
      out += ind + "for (" + init + "; " + cond + "; " + update + ") {\n";
      gen_block(s.body, out, depth + 1);
      out += ind + "}\n";
      m_scopes.pop_back();
      return;
    }
    case Stmt::While:
      out += ind + "while (" + gen(*s.rhs) + ") {\n";
      gen_block(s.body, out, depth + 1);
      out += ind + "}\n";
      return;
    case Stmt::Loop: {
      if (!s.elseBody.empty() && contains_continue(s.body)) {
        fail("loop with continuing and continue is not supported");
      }
      out += ind + "for (;;) {\n";
      m_scopes.emplace_back();
      for (const StmtP& inner : s.body) {
        gen_stmt(*inner, out, depth + 1);
      }
      for (const StmtP& inner : s.elseBody) {
        gen_stmt(*inner, out, depth + 1);
      }
      m_scopes.pop_back();
      out += ind + "}\n";
      return;
    }
    case Stmt::BreakIf:
      out += ind + "if (" + gen(*s.rhs) + ") { break; }\n";
      return;
    case Stmt::Switch: {
      const TypeP st = type_of(*s.rhs);
      const Scalar ss = is_abstract(st->scalar) ? Scalar::I32 : st->scalar;
      out += ind + "switch (" + gen(*s.rhs, ss) + ") {\n";
      for (const Stmt::Case& c : s.cases) {
        for (const ExprP& sel : c.selectors) {
          out += ind + "case " + gen(*sel, ss) + ":\n";
        }
        if (c.isDefault) {
          out += ind + "default:\n";
        }
        out += ind + "  {\n";
        gen_block(c.body, out, depth + 2);
        out += ind + "  }\n" + ind + "  break;\n";
      }
      out += ind + "}\n";
      return;
    }
    case Stmt::Return:
      if (m_inEntry) {
        out += ind + "{\n";
        if (s.rhs) {
          out += ind + "  " + glsl_decl(m_entryRet, "q_ret") + " = " +
                 gen(*s.rhs, numeric_like(m_entryRet) ? m_entryRet->scalar : Scalar::None) + ";\n";
        }
        for (const std::string& o : m_entryOutputs) {
          out += ind + "  " + o + "\n";
        }
        out += ind + "  return;\n" + ind + "}\n";
        return;
      }
      if (s.rhs) {
        const TypeP rt = m_currentFn->ret;
        out += ind + "return " + gen(*s.rhs, numeric_like(rt) ? rt->scalar : Scalar::None) + ";\n";
      } else {
        out += ind + "return;\n";
      }
      return;
    case Stmt::Discard:
      if (m_stage != "fragment") {
        fail("discard outside a fragment shader");
      }
      out += ind + "discard;\n";
      return;
    case Stmt::Break:
      out += ind + "break;\n";
      return;
    case Stmt::Continue:
      out += ind + "continue;\n";
      return;
    }
  }

  static bool contains_continue(const std::vector<StmtP>& body) {
    for (const StmtP& s : body) {
      if (s->k == Stmt::Continue) {
        return true;
      }
      if (s->k == Stmt::Block || s->k == Stmt::If) {
        if (contains_continue(s->body) || contains_continue(s->elseBody)) {
          return true;
        }
      }
      if (s->k == Stmt::Switch) {
        for (const auto& c : s->cases) {
          if (contains_continue(c.body)) {
            return true;
          }
        }
      }
    }
    return false;
  }

  // --- functions --------------------------------------------------------------------------

  std::string gen_function(const FnInstance& inst, std::string* prototype) {
    const Function& f = m_mod.functions.at(inst.function);
    m_currentFn = &f;
    m_scopes.clear();
    m_scopes.emplace_back();
    std::string params;
    size_t windowIdx = 0;
    bool first = true;
    for (const Param& p : f.params) {
      if (p.type->kind == Kind::Ptr && p.type->space == "storage") {
        Local l;
        l.type = p.type;
        l.pointerParam = true;
        l.window = inst.windows.at(windowIdx++);
        m_scopes.back()[p.name] = l;
        continue;
      }
      const std::string g = mangle(p.name);
      if (p.type->kind == Kind::Ptr) {
        if (p.type->space != "function" && p.type->space != "private") {
          fail("pointer parameter in address space " + p.type->space);
        }
        use_struct(p.type->elem);
        params += (first ? "" : ", ") + std::string("inout ") + glsl_decl(p.type->elem, g);
        Local l;
        l.type = p.type;
        l.glsl = g;
        m_scopes.back()[p.name] = l;
      } else {
        use_struct(p.type);
        params += (first ? "" : ", ") + glsl_decl(p.type, g);
        declare(p.name, p.type, g);
      }
      first = false;
    }
    use_struct(f.ret);
    if (f.ret->kind == Kind::Array) {
      fail("functions returning arrays are not supported");
    }
    const std::string head = glsl_type(f.ret) + " " + inst.glslName + "(" + params + ")";
    *prototype = head + ";\n";
    std::string body;
    gen_stmts(f.body, body, 1);
    m_scopes.clear();
    return head + " {\n" + body + "}\n";
  }

  static bool is_int_type(const TypeP& t) {
    return (t->kind == Kind::Scalar || t->kind == Kind::Vector) && (is_int(t->scalar) || t->scalar == Scalar::Bool);
  }

  std::string gen_entry(const Function& f, std::string& decls) {
    m_currentFn = &f;
    m_inEntry = true;
    m_scopes.clear();
    m_scopes.emplace_back();
    std::string pre;
    const bool vertex = m_stage == "vertex";
    const std::string inPrefix = vertex ? "" : "q_v";
    std::set<uint32_t> declaredInputs;
    const auto input_for = [&](const Attrs& a, const TypeP& t) -> std::string {
      if (!a.builtin.empty()) {
        if (a.builtin == "vertex_index") {
          return "uint(gl_VertexID)";
        }
        if (a.builtin == "instance_index") {
          return "uint(gl_InstanceID)";
        }
        if (a.builtin == "position") {
          // WebGPU's fragment position has its origin at the top left, like Latte's.
          if (declaredInputs.insert(UINT32_MAX).second) {
            decls += "layout(origin_upper_left) in vec4 gl_FragCoord;\n";
          }
          return "gl_FragCoord";
        }
        if (a.builtin == "front_facing") {
          return "gl_FrontFacing";
        }
        fail("unsupported input builtin " + a.builtin);
      }
      if (!a.location) {
        fail("entry input without location");
      }
      const uint32_t loc = *a.location;
      const std::string name = vertex ? "q_a" + std::to_string(loc) : "q_v" + std::to_string(loc);
      if (declaredInputs.insert(loc).second) {
        const bool flat = !vertex && (a.flat || is_int_type(t));
        decls += "layout(location = " + std::to_string(loc) + ") " + (flat ? "flat " : "") + "in " + glsl_decl(t, name) + ";\n";
        if (vertex) {
          VertexInput vi;
          vi.location = loc;
          vi.components = t->kind == Kind::Vector ? static_cast<uint32_t>(t->n) : 1;
          vi.isFloat = is_float(t->scalar);
          vi.isSigned = t->scalar == Scalar::I32;
          m_result->vertexInputs.push_back(vi);
        }
      }
      return name;
    };
    (void)inPrefix;
    for (const Param& p : f.params) {
      use_struct(p.type);
      const std::string g = mangle(p.name);
      if (p.type->kind == Kind::Struct) {
        const StructDecl& s = struct_decl(p.type->name);
        std::string ctor = p.type->name + "(";
        for (size_t i = 0; i < s.members.size(); ++i) {
          ctor += (i ? ", " : "") + input_for(s.members[i].attrs, s.members[i].type);
        }
        pre += "  " + glsl_decl(p.type, g) + " = " + ctor + ");\n";
      } else {
        pre += "  " + glsl_decl(p.type, g) + " = " + input_for(p.attrs, p.type) + ";\n";
      }
      declare(p.name, p.type, g);
    }
    // Outputs.
    m_entryRet = f.ret;
    m_entryOutputs.clear();
    const auto output_for = [&](const Attrs& a, const TypeP& t, const std::string& value) {
      if (!a.builtin.empty()) {
        if (a.builtin == "position") {
          m_entryOutputs.push_back("gl_Position = " + value + ";");
          // WebGPU clips z to [0, w]; GX2 clips to [-w, w] like OpenGL.
          m_entryOutputs.push_back("gl_Position.z = 2.0 * gl_Position.z - gl_Position.w;");
          return;
        }
        if (a.builtin == "frag_depth") {
          m_entryOutputs.push_back("gl_FragDepth = " + value + ";");
          m_result->writesDepth = true;
          return;
        }
        if (a.builtin == "point_size") {
          return;
        }
        fail("unsupported output builtin " + a.builtin);
      }
      if (!a.location) {
        fail("entry output without location");
      }
      const uint32_t loc = *a.location;
      if (vertex) {
        const std::string name = "q_v" + std::to_string(loc);
        const bool flat = a.flat || is_int_type(t);
        decls += "layout(location = " + std::to_string(loc) + ") " + (flat ? "flat " : "") + "out " + glsl_decl(t, name) + ";\n";
        m_entryOutputs.push_back(name + " = " + value + ";");
      } else {
        const std::string name = "q_o" + std::to_string(loc);
        decls += "layout(location = " + std::to_string(loc) + ") out " + glsl_decl(t, name) + ";\n";
        m_entryOutputs.push_back(name + " = " + value + ";");
        m_result->colorOutputs = std::max(m_result->colorOutputs, loc + 1);
      }
    };
    if (f.ret->kind == Kind::Struct) {
      use_struct(f.ret);
      for (const Member& m : struct_decl(f.ret->name).members) {
        output_for(m.attrs, m.type, "q_ret." + mangle(m.name));
      }
    } else if (f.ret->kind != Kind::Void) {
      output_for(f.retAttrs, f.ret, "q_ret");
    }
    std::string body;
    gen_stmts(f.body, body, 1);
    m_inEntry = false;
    m_scopes.clear();
    return "void main() {\n" + pre + body + "}\n";
  }

  std::string emit_stage(const Function& entryFn, StageReflection& refl, Result* result) {
    m_refl = &refl;
    m_result = result;
    m_stage = entryFn.stage;
    m_windows.clear();
    m_windowList.clear();
    m_samplers.clear();
    m_samplerTypes.clear();
    m_uniformsUsed.clear();
    m_structsUsed.clear();
    m_privatesUsed.clear();
    m_constsUsed.clear();
    m_instances.clear();
    m_instanceByName.clear();

    std::string ioDecls;
    const std::string mainFn = gen_entry(entryFn, ioDecls);
    std::string prototypes;
    std::string functions;
    for (size_t i = 0; i < m_instances.size(); ++i) { // grows while emitting
      std::string proto;
      const FnInstance inst = m_instances[i];
      functions += gen_function(inst, &proto) + "\n";
      prototypes += proto;
    }
    // Constants and private globals can reference each other and structs; emit them with
    // their own dependencies resolved by emitting them first (into scratch) to collect uses.
    std::string globals;
    {
      std::set<std::string> doneConsts;
      std::set<std::string> donePrivates;
      bool progress = true;
      std::string constText;
      while (progress) {
        progress = false;
        for (const std::string& name : m_mod.constOrder) {
          if (m_constsUsed.count(name) == 0 || doneConsts.count(name) != 0) {
            continue;
          }
          const ConstDecl& c = m_mod.consts.at(name);
          m_scopes.clear();
          m_scopes.emplace_back();
          const TypeP t = c.type ? c.type : concretize(type_of(*c.init));
          use_struct(t);
          constText += "const " + glsl_decl(t, mangle(name)) + " = " + gen(*c.init, numeric_like(t) ? t->scalar : Scalar::None) + ";\n";
          doneConsts.insert(name);
          progress = true;
        }
        for (const std::string& name : m_mod.globalOrder) {
          if (m_privatesUsed.count(name) == 0 || donePrivates.count(name) != 0) {
            continue;
          }
          const GlobalVar& v = m_mod.globals.at(name);
          m_scopes.clear();
          m_scopes.emplace_back();
          const std::string init = v.init ? gen(*v.init, numeric_like(v.type) ? v.type->scalar : Scalar::None) : zero_value(v.type);
          constText += glsl_decl(v.type, mangle(name)) + " = " + init + ";\n";
          donePrivates.insert(name);
          progress = true;
        }
      }
      m_scopes.clear();
      globals = constText;
    }

    // Varyings need explicit locations: without them CafeGLSL assigns semantics in
    // declaration order, so a pixel shader that declares or uses a subset of the
    // vertex outputs would read the wrong ones. GLSL 4.00 allows locations on
    // varyings only through ARB_separate_shader_objects.
    std::string out = "#version 400\n#extension GL_ARB_separate_shader_objects : enable\n";
    // Structs in declaration order (WGSL declares them before use in practice; order by
    // dependency to be safe).
    std::set<std::string> emitted;
    std::function<void(const std::string&)> emit_struct = [&](const std::string& name) {
      if (emitted.count(name) != 0 || m_structsUsed.count(name) == 0) {
        return;
      }
      emitted.insert(name);
      const StructDecl& s = struct_decl(name);
      for (const Member& m : s.members) {
        TypeP t = m.type;
        while (t->kind == Kind::Array) {
          t = t->elem;
        }
        if (t->kind == Kind::Struct) {
          emit_struct(t->name);
        }
      }
      out += "struct " + name + " {\n";
      for (const Member& m : s.members) {
        out += "  " + glsl_decl(m.type, mangle(m.name)) + ";\n";
      }
      out += "};\n";
    };
    for (const std::string& name : m_mod.structOrder) {
      emit_struct(name);
    }
    for (const std::string& name : m_mod.globalOrder) {
      const GlobalVar& v = m_mod.globals.at(name);
      if (m_uniformsUsed.count(name) == 0) {
        continue;
      }
      const std::string block = v.space == "immediate"
                                    ? std::string(ImmediateBlock)
                                    : "q_ub" + std::to_string(v.attrs.group.value_or(0)) + "_" +
                                          std::to_string(v.attrs.binding.value_or(0));
      out += "layout(std140) uniform " + block + " {\n  " + glsl_decl(v.type, mangle(name)) + ";\n};\n";
    }
    for (size_t i = 0; i < m_windowList.size(); ++i) {
      const std::string sb = "q_sb" + std::to_string(i);
      out += "layout(std140) uniform " + sb + " {\n  uvec4 " + sb + "_d[" + std::to_string(WindowWords / 4) + "];\n};\n";
      // Clamped: loads may now run unguarded (see select_return).
      out += "uint " + sb + "_ld(uint i) { return " + sb + "_d[min(i >> 2u, " + std::to_string(WindowWords / 4 - 1) +
             "u)][i & 3u]; }\n";
    }
    for (const auto& [name, type] : m_samplerTypes) {
      out += "uniform " + type + " " + name + ";\n";
    }
    out += ioDecls;
    out += preamble();
    out += globals;
    for (const auto& [key, helper] : m_arrayHelpers) {
      out += helper.second;
    }
    m_arrayHelpers.clear();
    out += prototypes;
    out += functions;
    out += mainFn;
    return out;
  }
};

} // namespace

Result translate(std::string_view wgsl, std::string_view vertexEntry, std::string_view fragmentEntry) {
  try {
    Module mod;
    Parser parser(lex(wgsl), mod);
    parser.parse_module();
    Translator tr(mod);
    return tr.run(vertexEntry, fragmentEntry);
  } catch (const Error& e) {
    Result r;
    r.error = e.what();
    return r;
  } catch (const std::exception& e) {
    Result r;
    r.error = std::string("internal error: ") + e.what();
    return r;
  }
}

} // namespace mkw::wgsl
