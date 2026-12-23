#include "Index.h"
#include "safec/Diagnostic.h"
#include "safec/Lexer.h"
#include "safec/Type.h"
#include <algorithm>
#include <cctype>
#include <set>

using namespace safec;

namespace lsp {

static bool isWordChar(char c) { return std::isalnum((unsigned char)c) || c == '_'; }

static bool isWord(const std::string &s) {
    return !s.empty() && !std::isdigit((unsigned char)s[0]) &&
           std::all_of(s.begin(), s.end(), isWordChar);
}

static bool isBuiltinMacro(const std::string &w) {
    return w == "__LINE__" || w == "__FILE__" || w == "__COUNTER__" || w == "__DATE__" || w == "__TIME__" ||
           w == "__VA_ARGS__";
}

static bool before(const Position &a, const Position &b) {
    return a.line != b.line ? a.line < b.line : a.character < b.character;
}

static bool contains(const Range &r, const Position &p) {
    return !before(p, r.start) && !before(r.end, p);
}

// ── lexRaw ───────────────────────────────────────────────────────────────────
std::vector<RawToken> lexRaw(const std::string &s, RawEnd *end) {
    std::vector<RawToken> out;
    RawEnd how = RawEnd::Code;
    size_t i = 0, lineStart = 0;
    int  line = 0;
    bool directive = false, lineHasToken = false;

    auto newline = [&](size_t at) { ++line; lineStart = at + 1; };
    auto push = [&](RawToken::Kind k, size_t from, size_t to) {
        RawToken t;
        t.kind = k;
        if (k != RawToken::String) t.text = s.substr(from, to - from);
        t.offset    = from;
        t.line      = line;
        t.col       = (int)(from - lineStart);
        t.directive = directive;
        if (k == RawToken::Word && !out.empty()) {
            const RawToken &p = out.back();
            t.member = p.text == "." || (p.text == ">" && out.size() > 1 && p.offset > 0 &&
                                         s[p.offset - 1] == '-');
        }
        out.push_back(std::move(t));
        lineHasToken = true;
    };

    while (i < s.size()) {
        char c = s[i];
        how = RawEnd::Code;
        if (c == '\n') {
            bool continued = i > 0 && s[i - 1] == '\\';
            newline(i++);
            if (!continued) directive = false;
            lineHasToken = continued && lineHasToken;
        } else if (std::isspace((unsigned char)c) || c == '\\') {
            ++i;
        } else if (c == '/' && i + 1 < s.size() && s[i + 1] == '/') {
            while (i < s.size() && s[i] != '\n') ++i;
            how = RawEnd::LineComment;
        } else if (c == '/' && i + 1 < s.size() && s[i + 1] == '*') {
            i += 2;
            how = RawEnd::BlockComment;
            while (i < s.size()) {
                if (s[i] == '*' && i + 1 < s.size() && s[i + 1] == '/') { i += 2; how = RawEnd::Code; break; }
                if (s[i] == '\n') newline(i);
                ++i;
            }
        } else if (c == '"' || c == '\'') {
            size_t from = i++;
            how = c == '"' ? RawEnd::String : RawEnd::Char;
            while (i < s.size() && s[i] != '\n') {
                if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] != '\n') { i += 2; continue; }
                if (s[i++] == c) { how = RawEnd::Code; break; }
            }
            push(RawToken::String, from, i);
        } else if (std::isdigit((unsigned char)c)) {
            size_t from = i;
            while (i < s.size() && (isWordChar(s[i]) ||
                                    (s[i] == '.' && !(i + 1 < s.size() && s[i + 1] == '.') && s[i - 1] != '.')))
                ++i;
            push(RawToken::Number, from, i);
        } else if (isWordChar(c)) {
            size_t from = i;
            while (i < s.size() && isWordChar(s[i])) ++i;
            push(RawToken::Word, from, i);
        } else {
            if (c == '#' && !lineHasToken) directive = true;
            push(RawToken::Punct, i, i + 1);
            ++i;
        }
    }
    if (end) *end = how;
    return out;
}

// ── Index queries ────────────────────────────────────────────────────────────
const NavOccurrence *Index::at(int line, int col) const {
    // The cursor counts as on a name from its first character to just past
    // its last; between two adjacent ones, the one it is before.
    const NavOccurrence *best = nullptr;
    Position p{line, col};
    auto it = std::lower_bound(occurrences.begin(), occurrences.end(), p,
                               [](const NavOccurrence &o, const Position &q) { return before(o.range.end, q); });
    for (; it != occurrences.end() && !before(p, it->range.start); ++it) best = &*it;
    return best;
}

bool Index::isBlanked(int line, int col) const {
    for (const auto &r : blanked) if (contains(r, {line, col})) return true;
    return false;
}

// The struct a member access on a value of type 't' looks in ("" if none).
static std::string structName(const Index &ix, TypePtr t) {
    for (int guard = 0; t && guard < 16; ++guard) {
        switch (t->kind) {
        case TypeKind::Reference: t = static_cast<ReferenceType &>(*t).base; continue;
        case TypeKind::Pointer:   t = static_cast<PointerType &>(*t).base;   continue;
        case TypeKind::Newtype:   t = static_cast<NewtypeType &>(*t).base;   continue;
        case TypeKind::Struct: {
            const std::string &n = static_cast<StructType &>(*t).name;
            if (ix.structs.count(n)) return n;
            auto it = ix.aliases.find(n);
            if (it == ix.aliases.end()) return "";
            t = it->second;
            continue;
        }
        default: return "";
        }
    }
    return "";
}

static void collectMembers(const Index &ix, const std::string &name, std::vector<int> &out, int depth = 0) {
    auto it = ix.structs.find(name);
    if (it == ix.structs.end() || depth > 8) return;
    out.insert(out.end(), it->second.members.begin(), it->second.members.end());
    for (const auto &a : it->second.anonymous) collectMembers(ix, a, out, depth + 1);
}

std::vector<int> Index::membersOf(const TypePtr &t) const {
    std::vector<int> out;
    std::string n = structName(*this, t);
    if (!n.empty()) collectMembers(*this, n, out);
    return out;
}

void Index::remapLines(const std::function<int(int)> &exact, const std::function<int(int)> &nearest) {
    auto moveNear = [&](Position &p) { p.line = std::max(0, nearest(p.line)); };
    auto moveRange = [&](Range &r) { moveNear(r.start); moveNear(r.end); };

    std::vector<NavOccurrence> occs;
    for (auto &o : occurrences) {
        int l = exact(o.range.start.line);
        if (l < 0) continue;
        o.range.start.line = o.range.end.line = l;
        occs.push_back(std::move(o));
    }
    occurrences = std::move(occs);
    std::vector<Access> acc;
    for (auto &a : accesses) {
        int l = exact(a.dot.line);
        if (l < 0) continue;
        a.dot.line = l;
        acc.push_back(std::move(a));
    }
    accesses = std::move(acc);
    for (auto &w : words) w.token.line = exact(w.token.line);
    words.erase(std::remove_if(words.begin(), words.end(), [](const Word &w) { return w.token.line < 0; }),
                words.end());
    for (auto &s : symbols) {
        moveNear(s.from);
        moveNear(s.to);
        moveRange(s.function);
        for (auto &d : s.decls) if (d.uri == uri) moveRange(d.range);
    }
    for (auto &r : blanked) moveRange(r);
    for (auto &p : places)
        if (p.second.uri == uri) { moveRange(p.second.name); moveRange(p.second.full); }
}

// ── buildIndex ───────────────────────────────────────────────────────────────
// Walks the AST Sema has resolved, and pairs what it finds with tokens: the
// AST says what a name means, but keeps the position of an expression or
// declaration rather than of each name in it ('.' for a member access, the
// type for a variable), so the name is found from there in the token stream
// the parser read. Names in types have no AST node to start from; they are
// taken last, from what is left (sweepTypes).
namespace {

class Indexer {
public:
    explicit Indexer(const IndexInput &in) : in_(in), T(*in.tokens) {}
    Index run();

private:
    const IndexInput         &in_;
    const std::vector<Token> &T;
    Index                     ix_;

    // ── Tokens ────────────────────────────────────────────────────────────────
    std::vector<char> here_;                    // token i is in the document itself
    std::vector<int>  claimed_;                 // token i -> symbol (-1: none yet)
    std::vector<char> declTok_;                 // token i declares its symbol
    std::vector<int>  rawOf_;                   // token i -> raw token (-1: from a macro)
    std::vector<RawToken> raw_;
    std::vector<int>  rawLogical_;              // raw token -> the line its text is preprocessed as
    std::vector<int>  rawSym_;
    std::map<const char *, int> fileIds_;
    std::map<std::string, int>  fileIdOf_;
    std::unordered_map<unsigned long long, int> tokAt_;

    int fileId(const char *f) {
        auto it = fileIds_.find(f);
        if (it != fileIds_.end()) return it->second;
        std::string name = f ? f : "";
        bool mine = !f || std::find(in_.fileNames.begin(), in_.fileNames.end(), name) != in_.fileNames.end();
        int id = mine ? 0 : (int)fileIdOf_.emplace(name, (int)fileIdOf_.size() + 1).first->second;
        return fileIds_[f] = id;
    }
    unsigned long long key(const SourceLocation &l) {
        return ((unsigned long long)fileId(l.file) << 52) | ((unsigned long long)l.line << 28) | (l.col & 0xfffffff);
    }
    int tok(const SourceLocation &l) {
        auto it = tokAt_.find(key(l));
        return it == tokAt_.end() ? -1 : it->second;
    }
    bool is(int i, TK k) const { return i >= 0 && i < (int)T.size() && T[i].kind == k; }
    bool textIs(int i, const std::string &s) const {
        return i >= 0 && i < (int)T.size() && T[i].text == s && T[i].kind != TK::StringLit;
    }
    int matching(int open) const;
    int nameToken(int from, const std::string &name, bool function) const;
    int endOfStmt(const Stmt &s);
    int semicolonAfter(int from) const;

    void mapTokens();
    void assignMacroArguments();
    Position posOf(int t) const;
    Position endOf(int t) const;
    NavDecl  declAt(int t, bool def) const;

    // ── Symbols ───────────────────────────────────────────────────────────────
    std::map<int, int> symAt_;                  // declaring token -> symbol
    std::map<int, int> fnAt_;                   // FunctionDecl/MethodDecl loc token -> symbol
    std::unordered_map<std::string, int> types_;
    std::set<std::string> namespaces_;
    std::map<std::string, std::string> instances_;   // "Vec_int" -> "Vec<int>"
    std::vector<std::pair<int, Expr *>> sizeExprs_;  // array sizes, by position; null once walked

    int  add(NavKind k, const std::string &name) {
        NavSymbol s;
        s.kind = k;
        s.name = name;
        ix_.symbols.push_back(std::move(s));
        return (int)ix_.symbols.size() - 1;
    }
    NavSymbol &sym(int i) { return ix_.symbols[i]; }
    void claim(int t, int s, bool decl = false);
    void addDecl(int s, int t, bool def);
    std::string typeText(const TypePtr &t) const;

    // Type parameters: visible in a token range.
    struct TypeScope { int from, to; std::map<std::string, int> names; };
    std::vector<TypeScope> typeScopes_;
    std::map<std::string, std::map<std::string, int>> structParams_;
    std::map<std::string, std::map<std::string, int>> methodParams_;   // of a generic method, by mangled name
    std::map<std::string, int> declareGenerics(const std::vector<GenericParam> &gps, int declTok,
                                               const std::map<std::string, int> *same = nullptr);

    void declareStruct(const StructDecl &sd);
    void declareFunction(const FunctionDecl &fn);
    void declareGlobal(const GlobalVarDecl &gv);
    void declareOther(const Decl &d);
    void sweepTypes();

    // ── Bodies ────────────────────────────────────────────────────────────────
    struct Scope { std::unordered_map<std::string, int> names; int end; };
    std::vector<Scope> scopes_;
    std::map<std::string, int> labels_;         // goto labels of the current function
    std::vector<std::pair<std::string, int>> loopLabels_;
    Range       function_;
    std::string namespace_;

    void push(int end) { scopes_.push_back({{}, end}); }
    void pop() { scopes_.pop_back(); }
    int  lookup(const std::string &n) const {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto f = it->names.find(n);
            if (f != it->names.end()) return f->second;
        }
        return -1;
    }
    int  lookupGlobal(std::vector<std::string> path) const;
    int  member(const TypePtr &t, const std::string &name) const;
    TypePtr typeOf(const Expr *e) const;
    int  declareLocal(int t, const std::string &name, const TypePtr &ty, NavKind kind, const std::string &quals = "");
    int  label(int t);
    void params(const std::vector<ParamDecl> &ps);
    void walkFunction(const FunctionDecl &fn);
    void sizesIn(int from, int to);
    void stmt(const Stmt *s);
    void varDecl(const VarDeclStmt &s);
    void loopLabel(const std::string &name, int loopTok);
    void expr(const Expr *e, const TypePtr &target = nullptr);
    void ident(const IdentExpr &e);
    void compoundInit(const CompoundInitExpr &e, TypePtr target);
    void memberAccess(int dot, const Expr *base, const std::string &field);
    template <typename Arm, typename Body>
    void matchArms(int matchTok, const Expr *subject, const std::vector<Arm> &arms, Body body);
};

// ── Token helpers ────────────────────────────────────────────────────────────

// The token closing the bracket at 'open' (or the last token).
int Indexer::matching(int open) const {
    int depth = 0;
    for (int i = open; i < (int)T.size(); ++i) {
        switch (T[i].kind) {
        case TK::LParen: case TK::LBrace: case TK::LBracket: ++depth; break;
        case TK::RParen: case TK::RBrace: case TK::RBracket: if (--depth == 0) return i; break;
        default: break;
        }
    }
    return (int)T.size() - 1;
}

// The declarator name in the declaration starting at token 'from': the
// first 'name' outside brackets that a declarator can end after, or the one
// in 'T (*name)(...)'.
int Indexer::nameToken(int from, const std::string &name, bool function) const {
    if (from < 0 || name.empty()) return -1;
    int depth = 0;
    for (int i = from; i < (int)T.size() && i < from + 4096; ++i) {
        switch (T[i].kind) {
        case TK::LParen: case TK::LBracket: case TK::Lt: ++depth; break;
        case TK::RParen: case TK::RBracket: case TK::Gt: if (--depth < 0) return -1; break;
        case TK::RShift: depth -= 2; if (depth < 0) return -1; break;
        case TK::LBrace: i = matching(i); break;   // an inline struct body
        case TK::Semicolon: case TK::Eof: case TK::RBrace: return -1;
        case TK::Eq: if (depth == 0) return -1; break;
        default: {
            if (T[i].text != name || T[i].kind == TK::StringLit) break;
            if (function) {
                if (depth == 0 && is(i + 1, TK::LParen)) return i;
                break;
            }
            if (depth == 1 && is(i - 1, TK::Star) && is(i - 2, TK::LParen) && is(i + 1, TK::RParen)) return i;
            if (depth != 0) break;
            TK n = i + 1 < (int)T.size() ? T[i + 1].kind : TK::Eof;
            if (n == TK::Eq || n == TK::Semicolon || n == TK::Comma || n == TK::LBracket ||
                n == TK::RParen || n == TK::Colon || textIs(i + 1, "__attribute__") || textIs(i + 1, "__attribute"))
                return i;
        }
        }
    }
    return -1;
}

int Indexer::semicolonAfter(int from) const {
    for (int i = std::max(0, from); i < (int)T.size(); ++i) {
        if (is(i, TK::LParen) || is(i, TK::LBrace) || is(i, TK::LBracket)) i = matching(i);
        else if (is(i, TK::Semicolon) || is(i, TK::RBrace)) return i;
    }
    return (int)T.size() - 1;
}

int Indexer::endOfStmt(const Stmt &s) {
    switch (s.kind) {
    case StmtKind::Compound: return tok(static_cast<const CompoundStmt &>(s).endLoc);
    case StmtKind::If: {
        auto &i = static_cast<const IfStmt &>(s);
        return endOfStmt(i.else_ ? *i.else_ : *i.then);
    }
    case StmtKind::IfConst: {
        auto &i = static_cast<const IfConstStmt &>(s);
        return endOfStmt(i.else_ ? *i.else_ : *i.then);
    }
    case StmtKind::While:  return endOfStmt(*static_cast<const WhileStmt &>(s).body);
    case StmtKind::For:    return endOfStmt(*static_cast<const ForStmt &>(s).body);
    case StmtKind::Label:  return endOfStmt(*static_cast<const LabelStmt &>(s).body);
    case StmtKind::Defer:  return endOfStmt(*static_cast<const DeferStmt &>(s).body);
    case StmtKind::Unsafe: return endOfStmt(*static_cast<const UnsafeStmt &>(s).body);
    case StmtKind::DoWhile: return semicolonAfter(endOfStmt(*static_cast<const WhileStmt &>(s).body) + 1);
    case StmtKind::Match: case StmtKind::Switch: {
        int i = tok(s.loc);
        if (i < 0) return -1;
        return matching(matching(i + 1) + 1);
    }
    default: {
        int i = tok(s.loc);
        return i < 0 ? -1 : semicolonAfter(i);
    }
    }
}

// Pairs the parser's tokens in the document with the words as typed. On a
// line no macro touches they are the same words; around a macro invocation
// only what is before the first and after the last one is certain
// (assignMacroArguments deals with the rest).
void Indexer::mapTokens() {
    here_.assign(T.size(), 0);
    claimed_.assign(T.size(), -1);
    declTok_.assign(T.size(), 0);
    rawOf_.assign(T.size(), -1);
    std::map<int, std::vector<int>> parsed;   // line (0-based) -> word tokens
    for (int i = 0; i < (int)T.size(); ++i) {
        if (T[i].kind == TK::Eof) continue;
        tokAt_.emplace(key(T[i].loc), i);
        here_[i] = fileId(T[i].loc.file) == 0;
        if (here_[i] && T[i].kind != TK::StringLit && T[i].kind != TK::CharLit &&
            T[i].kind != TK::IntLit && T[i].kind != TK::FloatLit && isWord(T[i].text))
            parsed[(int)T[i].loc.line - 1].push_back(i);
    }

    raw_ = lexRaw(*in_.source);
    rawSym_.assign(raw_.size(), -1);
    rawLogical_.assign(raw_.size(), -1);
    for (size_t i = 0; i + 2 < raw_.size(); ++i)
        if (raw_[i].directive && raw_[i].text == "#" && raw_[i + 1].text == "define" &&
            !ix_.macros.count(raw_[i + 2].text))
            ix_.macros[raw_[i + 2].text] = {};
    auto isMacro = [&](const RawToken &t) {
        return t.kind == RawToken::Word && (ix_.macros.count(t.text) || isBuiltinMacro(t.text));
    };

    // The preprocessor joins a '\'-continued line, and the lines a macro
    // invocation's arguments run over, into the first one.
    std::set<int> continued;   // lines that continue the one before
    {
        const std::string &s = *in_.source;
        int line = 0;
        for (size_t i = 0; i < s.size(); ++i)
            if (s[i] == '\n') { ++line; if (i > 0 && s[i - 1] == '\\') continued.insert(line); }
    }
    struct Line { std::vector<int> words; int firstMacro = -1, afterMacros = -1; };
    std::map<int, Line> typed;
    int logical = -1, lastLine = -1, open = 0;
    bool callNext = false;
    for (int i = 0; i < (int)raw_.size(); ++i) {
        const RawToken &t = raw_[i];
        if (t.directive) { open = 0; callNext = false; continue; }
        if (t.line != lastLine) {
            if (open == 0) {
                logical = t.line;
                while (continued.count(logical)) --logical;
            }
            lastLine = t.line;
        }
        rawLogical_[i] = logical;
        Line &l = typed[logical];
        if (open > 0) {
            if (t.text == "(") ++open;
            if (t.text == ")" && --open == 0) l.afterMacros = (int)l.words.size();
        } else if (callNext && t.text == "(") {
            open = 1;
        }
        callNext = false;
        if (t.kind != RawToken::Word) continue;
        l.words.push_back(i);
        if (isMacro(t) && open == 0) {
            if (l.firstMacro < 0) l.firstMacro = (int)l.words.size() - 1;
            l.afterMacros = (int)l.words.size();
            callNext = true;
        }
    }

    for (auto &[line, l] : typed) {
        auto pit = parsed.find(line);
        if (pit == parsed.end()) continue;
        const std::vector<int> &p = pit->second;
        size_t limit = l.firstMacro < 0 ? l.words.size() : (size_t)l.firstMacro;
        size_t k = 0;
        while (k < limit && k < p.size() && T[p[k]].text == raw_[l.words[k]].text) {
            rawOf_[p[k]] = l.words[k];
            ++k;
        }
        if (l.firstMacro < 0) continue;
        size_t a = p.size(), b = l.words.size();
        while (a > k && b > (size_t)l.afterMacros && T[p[a - 1]].text == raw_[l.words[b - 1]].text) {
            --a; --b;
            rawOf_[p[a]] = l.words[b];
        }
    }
}

// A name between or inside macro invocations: it means what the same name
// in that line's expansion means, when all of those agree.
void Indexer::assignMacroArguments() {
    std::map<int, std::vector<int>> loose;   // line -> parsed words not paired with a typed one
    for (int i = 0; i < (int)T.size(); ++i) {
        if (!here_[i] || rawOf_[i] >= 0 || !isWord(T[i].text)) continue;
        loose[(int)T[i].loc.line - 1].push_back(i);
    }
    std::vector<char> paired(raw_.size(), 0);
    for (int r : rawOf_) if (r >= 0) paired[r] = 1;
    std::set<std::pair<int, int>> covered;   // (line, symbol) with a typed mention
    for (int r = 0; r < (int)raw_.size(); ++r) {
        if (paired[r] || raw_[r].kind != RawToken::Word || raw_[r].directive || rawLogical_[r] < 0) continue;
        if (ix_.macros.count(raw_[r].text)) continue;
        auto it = loose.find(rawLogical_[r]);
        if (it == loose.end()) continue;
        int s = -1;
        for (int t : it->second) {
            if (T[t].text != raw_[r].text || T[t].kind == TK::StringLit) continue;
            if (claimed_[t] < 0 || (s >= 0 && s != claimed_[t])) { s = -1; break; }
            s = claimed_[t];
        }
        if (s < 0) continue;
        rawSym_[r] = s;
        covered.insert({rawLogical_[r], s});
    }
    for (auto &[line, ts] : loose)
        for (int t : ts)
            if (claimed_[t] >= 0 && !covered.count({line, claimed_[t]}))
                ix_.pinned.emplace(claimed_[t], "the macro on line " + std::to_string(line + 1) +
                                                    " uses '" + sym(claimed_[t]).name + "'");
}

Position Indexer::posOf(int t) const {
    if (t < 0 || t >= (int)T.size()) return {};
    if (rawOf_[t] >= 0) return {raw_[rawOf_[t]].line, raw_[rawOf_[t]].col};
    return {std::max(0, (int)T[t].loc.line - 1), std::max(0, (int)T[t].loc.col - 1)};
}

Position Indexer::endOf(int t) const {
    Position p = posOf(t);
    if (t >= 0 && t < (int)T.size()) p.character += (int)T[t].text.size();
    return p;
}

NavDecl Indexer::declAt(int t, bool def) const {
    NavDecl d;
    d.isDef = def;
    d.range = {posOf(t), endOf(t)};
    if (here_[t]) d.uri = in_.uri;
    else if (T[t].loc.file && T[t].loc.file[0] != '<') d.uri = fileUri(T[t].loc.file);   // "<stdio.h>": imported
    return d;
}

// ── Symbols ──────────────────────────────────────────────────────────────────
void Indexer::claim(int t, int s, bool decl) {
    if (t < 0 || s < 0 || t >= (int)T.size() || !here_[t]) return;
    if (claimed_[t] < 0) { claimed_[t] = s; declTok_[t] = decl; return; }
    if (claimed_[t] == s) { declTok_[t] = declTok_[t] || decl; return; }
    for (int x : {claimed_[t], s})
        ix_.pinned.emplace(x, "'" + sym(x).name + "' on line " + std::to_string(T[t].loc.line) +
                                  " means something else in another instance of the generic");
}

void Indexer::addDecl(int s, int t, bool def) {
    if (t < 0) return;
    NavDecl d = declAt(t, def);
    for (auto &x : sym(s).decls)
        if (x.uri == d.uri && x.range.start.line == d.range.start.line &&
            x.range.start.character == d.range.start.character) return;
    sym(s).decls.push_back(std::move(d));
    symAt_.emplace(t, s);
    claim(t, s, true);
}

// displayType(), with the instances of generic structs as written.
std::string Indexer::typeText(const TypePtr &t) const {
    std::string s = displayType(t), out;
    for (size_t i = 0; i < s.size();) {
        if (!isWordChar(s[i])) { out += s[i++]; continue; }
        size_t j = i;
        while (j < s.size() && isWordChar(s[j])) ++j;
        std::string w = s.substr(i, j - i);
        auto it = instances_.find(w);
        out += it == instances_.end() ? w : it->second;
        i = j;
    }
    return out;
}

// 'generic<T: C, U>' in front of the declaration at 'declTok'. 'same': the
// parameters of an earlier declaration of it, which these have to repeat.
std::map<std::string, int> Indexer::declareGenerics(const std::vector<GenericParam> &gps, int declTok,
                                                    const std::map<std::string, int> *same) {
    std::map<std::string, int> out;
    if (gps.empty() || declTok < 0) return out;
    int g = declTok;
    while (g >= 0 && !is(g, TK::KW_generic)) {
        if (is(g, TK::Semicolon) || is(g, TK::RBrace) || is(g, TK::LBrace)) return out;
        --g;
    }
    if (g < 0) return out;
    size_t n = 0;
    for (int i = g + 2; i < declTok && n < gps.size() && !is(i, TK::Gt); ++i) {
        if (!(is(i - 1, TK::Lt) || is(i - 1, TK::Comma)) || T[i].text != gps[n].name) continue;
        auto it = symAt_.find(i);
        int s = it != symAt_.end()                    ? it->second
              : same && same->count(gps[n].name) ? same->at(gps[n].name)
                                                 : add(NavKind::TypeParam, gps[n].name);
        std::string d = "generic<" + gps[n].name;
        if (gps[n].isPack) d += "...";
        for (size_t k = 0; k < gps[n].constraints.size(); ++k) d += (k ? " + " : ": ") + gps[n].constraints[k];
        sym(s).detail = d + ">";
        addDecl(s, i, true);
        out[gps[n++].name] = s;
    }
    return out;
}

void Indexer::declareStruct(const StructDecl &sd) {
    int at = tok(sd.loc);
    bool anon = sd.name.rfind("__anon_struct_", 0) == 0;
    auto known = symAt_.find(at);
    if (at >= 0 && known != symAt_.end() && ix_.structs.count(sym(known->second).name) &&
        sym(known->second).name != sd.name) {
        // An instance of a generic struct: its members are the template's.
        ix_.structs[sd.name] = ix_.structs[sym(known->second).name];
        types_[sd.name] = known->second;
        if (sd.type && in_.displayInstance) instances_[sd.name] = in_.displayInstance(sd.type);
        return;
    }
    int s = add(NavKind::Struct, sd.name);
    sym(s).detail = structSignature(sd);
    if (!anon) { types_[sd.name] = s; addDecl(s, at, true); }
    else if (at >= 0) symAt_.emplace(at, s);
    if (at >= 0) {
        int close = matching(is(at, TK::LBrace) ? at : at + 1);
        auto &pl = ix_.places[&sd];
        pl.uri  = sym(s).decls.empty() ? "" : sym(s).decls[0].uri;
        pl.name = {posOf(at), endOf(at)};
        pl.full = {posOf(at), endOf(close)};
        auto gs = declareGenerics(sd.genericParams, at);
        if (!gs.empty()) {
            structParams_[sd.name] = gs;
            typeScopes_.push_back({at, close, std::move(gs)});
        }
    }

    Index::Struct info;
    std::string owner = anon ? "" : sd.name;
    const StructType *st = sd.type ? sd.type.get() : nullptr;
    for (auto &f : sd.fields) {
        if (f.isAnonymous) {
            if (f.type && f.type->kind == TypeKind::Struct)
                info.anonymous.push_back(static_cast<const StructType &>(*f.type).name);
            continue;
        }
        int m = add(NavKind::Field, f.name);
        const FieldDecl *rf = st ? st->findField(f.name) : nullptr;
        sym(m).type   = rf && rf->type ? rf->type : f.type;
        sym(m).owner  = owner;
        sym(m).detail = std::string(f.isVolatile ? "volatile " : "") + typeText(sym(m).type) + " " +
                        (owner.empty() ? "" : owner + "::") + f.name +
                        (f.bitWidth >= 0 ? " : " + std::to_string(f.bitWidth) : "");
        addDecl(m, nameToken(tok(f.loc), f.name, false), true);
        info.members.push_back(m);
    }
    for (auto &md : sd.methodDecls) {
        int lp = tok(md.loc) - 1;
        int m = add(NavKind::Method, md.name);
        FunctionDecl shape(md.name, md.loc);
        shape.returnType    = md.returnType;
        shape.params        = md.params;
        shape.genericParams = md.genericParams;
        shape.isMethod      = true;
        shape.methodOwner   = sd.name;
        shape.isConstMethod = md.isConst;
        shape.isConsume     = md.isConsume;
        sym(m).owner      = owner;
        sym(m).detail     = signature(shape, &sym(m).params);
        sym(m).isCallable = true;
        sym(m).isStatic   = md.isStatic;
        fnAt_[lp + 1] = m;
        ix_.globals[sd.name + "_" + md.name] = m;
        if (textIs(lp - 1, md.name)) {
            addDecl(m, lp - 1, false);
            info.members.push_back(m);
        }
        int start = tok(md.startLoc), end = semicolonAfter(lp);
        auto gs = declareGenerics(md.genericParams, lp - 1);
        if (!gs.empty()) {
            methodParams_[sd.name + "_" + md.name] = gs;
            typeScopes_.push_back({start, end, std::move(gs)});
        }
        if (lp >= 0 && here_[lp]) {
            function_ = {posOf(start), endOf(end)};
            push(end);
            params(md.params);
            pop();
        }
    }
    ix_.structs[sd.name] = std::move(info);
}

void Indexer::declareFunction(const FunctionDecl &fn) {
    int at = tok(fn.loc);
    auto known = fnAt_.find(at);
    if (at >= 0 && known != fnAt_.end()) {
        // Sema's own copy: an instance of a generic, or the function it
        // makes of a method declared in a struct body.
        ix_.globals.emplace(fn.name, known->second);
        return;
    }
    std::string name = sourceName(fn);
    std::string key  = fn.isDeferredGenericMethod ? fn.methodOwner + "_" + fn.name : fn.name;
    auto it = ix_.globals.find(key);
    int s = it != ix_.globals.end() ? it->second : -1;
    if (s < 0 || !sym(s).isCallable) {
        s = add(fn.isMethod ? NavKind::Method : NavKind::Function, name);
        sym(s).owner      = fn.isMethod ? fn.methodOwner : "";
        sym(s).detail     = signature(fn, &sym(s).params);
        sym(s).isCallable = true;
        sym(s).isStatic   = fn.isStaticMethod;
        ix_.globals[key]  = s;
        auto st = ix_.structs.find(fn.methodOwner);
        if (fn.isMethod && st != ix_.structs.end() && isWord(name)) st->second.members.push_back(s);
    }
    sym(s).isVariadic = sym(s).isVariadic || fn.isVariadic;
    if (!fn.namespaceName.empty()) namespaces_.insert(fn.namespaceName);
    if (at < 0) return;
    fnAt_[at] = s;
    int nt = nameToken(at, name, true);
    addDecl(s, nt, fn.body != nullptr);

    int end = fn.body ? tok(fn.body->endLoc) : semicolonAfter(nt < 0 ? at : nt);
    auto &pl = ix_.places[&fn];
    pl.uri  = declAt(at, true).uri;
    pl.name = nt >= 0 ? Range{posOf(nt), endOf(nt)} : Range{posOf(at), endOf(at)};
    pl.full = {posOf(at), endOf(end)};
    // A method of a generic struct, defined outside it, uses its parameters.
    auto sp = structParams_.find(fn.methodOwner);
    auto mp = methodParams_.find(fn.methodOwner + "_" + name);
    auto gs = declareGenerics(fn.genericParams, at,
                              mp != methodParams_.end() ? &mp->second
                              : sp != structParams_.end() ? &sp->second : nullptr);
    if (gs.empty() && sp != structParams_.end()) gs = sp->second;
    if (!gs.empty()) typeScopes_.push_back({at, end, std::move(gs)});
}

void Indexer::declareGlobal(const GlobalVarDecl &gv) {
    std::string name = gv.name, ns = gv.namespaceName;
    for (size_t p; (p = ns.find("::")) != std::string::npos;) ns.replace(p, 2, "_");
    if (!ns.empty() && !gv.isExtern && name.rfind(ns + "_", 0) == 0) name = name.substr(ns.size() + 1);
    auto it = ix_.globals.find(gv.name);
    int s = it != ix_.globals.end() ? it->second : -1;
    if (s < 0 || sym(s).kind != NavKind::Global) {
        s = add(NavKind::Global, name);
        ix_.globals[gv.name] = s;
    }
    sym(s).type   = gv.type;
    sym(s).detail = std::string(gv.isConst ? "const " : "") + (gv.isVolatile ? "volatile " : "") +
                    typeText(gv.type) + " " + (gv.namespaceName.empty() ? "" : gv.namespaceName + "::") + name;
    if (!gv.namespaceName.empty()) namespaces_.insert(gv.namespaceName);
    int at = tok(gv.loc);
    int nt = nameToken(at, name, false);
    addDecl(s, nt, !gv.isExtern);
    if (at < 0) return;
    auto &pl = ix_.places[&gv];
    pl.uri  = declAt(at, true).uri;
    pl.name = nt >= 0 ? Range{posOf(nt), endOf(nt)} : Range{posOf(at), endOf(at)};
    pl.full = {posOf(at), endOf(semicolonAfter(nt < 0 ? at : nt))};
}

void Indexer::declareOther(const Decl &d) {
    int at = tok(d.loc), nt = at, end = at;
    NavKind kind;
    std::string detail;
    switch (d.kind) {
    case DeclKind::Enum:    kind = NavKind::Enum;    detail = "enum " + d.name;   break;
    case DeclKind::Region:  kind = NavKind::Region;  detail = "region " + d.name; break;
    case DeclKind::Trait:   kind = NavKind::Trait;   detail = "trait " + d.name;  nt = at + 1; break;
    case DeclKind::Newtype:
        kind = NavKind::Newtype;
        detail = "newtype " + d.name + " = " + typeText(static_cast<const NewtypeDecl &>(d).baseType);
        break;
    case DeclKind::TypeAlias: {
        auto &ta = static_cast<const TypeAliasDecl &>(d);
        kind = NavKind::Alias;
        detail = "typedef " + typeText(ta.aliasedType) + " " + d.name;
        ix_.aliases.emplace(d.name, ta.aliasedType);
        nt = at < 0 ? -1 : nameToken(at + 1, d.name, false);
        break;
    }
    default: return;
    }
    // 'typedef struct Foo Foo;' names one thing.
    auto it = types_.find(d.name);
    int s = it != types_.end() ? it->second : -1;
    if (s < 0) {
        s = add(kind, d.name);
        sym(s).detail = detail;
        types_[d.name] = s;
    }
    if (!textIs(nt, d.name)) nt = -1;
    addDecl(s, nt, true);

    if (at >= 0) {
        if (d.kind == DeclKind::TypeAlias || d.kind == DeclKind::Newtype) end = semicolonAfter(at);
        else { while (end < (int)T.size() && !is(end, TK::LBrace) && !is(end, TK::Semicolon)) ++end;
               if (is(end, TK::LBrace)) end = matching(end); }
        auto &pl = ix_.places[&d];
        pl.uri  = declAt(at, true).uri;
        pl.name = nt >= 0 ? Range{posOf(nt), endOf(nt)} : Range{posOf(at), endOf(at)};
        pl.full = {posOf(at), endOf(end)};
    }

    if (d.kind == DeclKind::Enum) {
        auto &ed = static_cast<const EnumDecl &>(d);
        int64_t next = 0;
        for (size_t i = 0; i < ed.enumerators.size(); ++i) {
            const auto &en = ed.enumerators[i];
            int64_t v = en.second ? *en.second : next;
            next = v + 1;
            int e = add(NavKind::Enumerator, en.first);
            sym(e).owner  = d.name;
            sym(e).detail = "enum " + d.name + " { " + en.first + " = " + std::to_string(v) + " }";
            ix_.globals[en.first] = e;
            if (i < ed.enumeratorLocs.size()) addDecl(e, tok(ed.enumeratorLocs[i]), true);
        }
    } else if (d.kind == DeclKind::Trait) {
        for (auto &md : static_cast<const TraitDecl &>(d).methods) {
            ix_.traitMethods.push_back(md.name);
            int m = add(NavKind::Method, md.name);
            FunctionDecl shape(md.name, md.loc);
            shape.returnType    = md.returnType;
            shape.params        = md.params;
            shape.isMethod      = true;
            shape.methodOwner   = d.name;
            shape.isConstMethod = md.isConst;
            sym(m).owner      = d.name;
            sym(m).detail     = signature(shape, &sym(m).params);
            sym(m).isCallable = true;
            int mt = nameToken(tok(md.loc), md.name, true);
            addDecl(m, mt, false);
            if (mt < 0 || !here_[mt]) continue;
            int last = semicolonAfter(mt);
            function_ = {posOf(tok(md.loc)), endOf(last)};
            push(last);
            params(md.params);
            pop();
        }
    }
}

// The names no expression accounts for: types, regions and type parameters.
void Indexer::sweepTypes() {
    for (int i = 0; i < (int)T.size(); ++i) {
        if (is(i, TK::KW_typeof) && is(i + 1, TK::LParen)) { i = matching(i + 1); continue; }
        if (!here_[i] || claimed_[i] >= 0 || !is(i, TK::Ident)) continue;
        if (is(i - 1, TK::Dot) || is(i - 1, TK::Arrow)) continue;
        const TypeScope *best = nullptr;
        for (const auto &ts : typeScopes_)
            if (ts.from <= i && i <= ts.to && ts.names.count(T[i].text) &&
                (!best || ts.to - ts.from < best->to - best->from))
                best = &ts;
        if (best) { claim(i, best->names.at(T[i].text)); continue; }
        auto it = types_.find(T[i].text);
        if (it != types_.end()) claim(i, it->second);
    }
}

// ── Names in bodies ──────────────────────────────────────────────────────────

// The global 'a::b::c' (as written) names: Sema's symbol for it is the path
// joined with '_', from the current namespace if it isn't found outright; a
// static method's ('ns::T::make') leaves out the namespace.
int Indexer::lookupGlobal(std::vector<std::string> path) const {
    auto find = [&](const std::string &n) {
        auto it = ix_.globals.find(n);
        return it == ix_.globals.end() ? -1 : it->second;
    };
    auto join = [](const std::vector<std::string> &p) {
        std::string s;
        for (auto &x : p) s += (s.empty() ? "" : "_") + x;
        return s;
    };
    if (path.size() == 1) {
        int s = find(path[0]);
        if (s >= 0) return s;
        std::vector<std::string> tried{namespace_};
        tried.insert(tried.end(), namespaces_.begin(), namespaces_.end());
        for (std::string ns : tried) {
            if (ns.empty()) continue;
            for (size_t p; (p = ns.find("::")) != std::string::npos;) ns.replace(p, 2, "_");
            s = find(ns + "_" + path[0]);
            if (s >= 0) return s;
        }
        return -1;
    }
    for (; path.size() > 1; path.erase(path.begin())) {
        int s = find(join(path));
        if (s >= 0) return s;
        // an 'extern' keeps its plain name inside a namespace
        if (path.size() == 2 && namespaces_.count(path[0])) return find(path[1]);
        auto al = ix_.aliases.find(path[0]);
        if (al != ix_.aliases.end()) {
            std::string n = structName(ix_, al->second);
            if (!n.empty() && (s = find(n + "_" + path[1])) >= 0) return s;
        }
    }
    return -1;
}

int Indexer::member(const TypePtr &t, const std::string &name) const {
    for (int m : ix_.membersOf(t)) if (ix_.symbols[m].name == name) return m;
    return -1;
}

// Sema's type for 'e', or for code it doesn't check (a generic that is
// never instantiated) what the declarations alone tell.
TypePtr Indexer::typeOf(const Expr *e) const {
    if (!e) return nullptr;
    if (e->type && !e->type->isError() && !e->type->isVoid()) return e->type;
    switch (e->kind) {
    case ExprKind::Ident: {
        int s = lookup(static_cast<const IdentExpr *>(e)->name);
        return s >= 0 ? ix_.symbols[s].type : nullptr;
    }
    case ExprKind::Member: case ExprKind::Arrow: {
        auto *m = static_cast<const MemberExpr *>(e);
        int s = member(typeOf(m->base.get()), m->field);
        return s >= 0 ? ix_.symbols[s].type : nullptr;
    }
    case ExprKind::Subscript: {
        TypePtr b = typeOf(static_cast<const SubscriptExpr *>(e)->base.get());
        if (b && b->kind == TypeKind::Array)   return static_cast<ArrayType &>(*b).element;
        if (b && b->kind == TypeKind::Slice)   return static_cast<SliceType &>(*b).element;
        if (b && b->kind == TypeKind::Pointer) return static_cast<PointerType &>(*b).base;
        return nullptr;
    }
    case ExprKind::Deref: case ExprKind::AddrOf:   // member access looks through both
        return typeOf(static_cast<const UnaryExpr *>(e)->operand.get());
    default: return nullptr;
    }
}

int Indexer::declareLocal(int t, const std::string &name, const TypePtr &ty, NavKind kind,
                          const std::string &quals) {
    if (name.empty() || scopes_.empty()) return -1;
    if (t < 0) return -1;
    auto it = symAt_.find(t);
    int s;
    if (it != symAt_.end()) {
        s = it->second;   // an instance of a generic: the template's own
    } else {
        s = add(kind, name);
        sym(s).type     = ty;
        sym(s).detail   = quals + (ty ? typeText(ty) : std::string("auto")) + " " + name;
        sym(s).from     = endOf(t);
        sym(s).to       = posOf(scopes_.back().end);
        sym(s).function = function_;
        addDecl(s, t, true);
    }
    scopes_.back().names[name] = s;
    return s;
}

int Indexer::label(int t) {
    auto it = symAt_.find(t);
    if (it != symAt_.end()) return it->second;
    int s = add(NavKind::Label, T[t].text);
    sym(s).detail   = T[t].text + ":";
    sym(s).function = function_;
    sym(s).from     = sym(s).to = posOf(t);
    addDecl(s, t, true);
    return s;
}

void Indexer::params(const std::vector<ParamDecl> &ps) {
    for (auto &p : ps) {
        if (p.name == "self") {
            // Sema's implicit receiver: usable in the body, declared nowhere.
            int s = add(NavKind::Param, "self");
            sym(s).type   = p.type;
            sym(s).detail = typeText(p.type) + " self";
            scopes_.back().names["self"] = s;
            continue;
        }
        declareLocal(nameToken(tok(p.loc), p.name, false), p.name, p.type, NavKind::Param,
                     p.isVolatile ? "volatile " : "");
    }
}

void Indexer::walkFunction(const FunctionDecl &fn) {
    int at = tok(fn.loc);
    if (at < 0 || !here_[at] || is(at - 1, TK::LParen)) return;
    int end = fn.body ? tok(fn.body->endLoc) : semicolonAfter(at);
    function_  = {posOf(at), endOf(end)};
    namespace_ = fn.namespaceName;
    labels_.clear();
    loopLabels_.clear();
    push(end);
    if (fn.isDeferredGenericMethod) {
        ParamDecl self;
        self.name = "self";
        self.type = std::make_shared<StructType>(fn.methodOwner, false);
        self.loc  = fn.loc;
        params({self});
    }
    params(fn.params);
    if (fn.body) {
        // 'goto' can name a label further down.
        for (int i = tok(fn.body->loc); i >= 0 && i < end; ++i)
            if (is(i, TK::Ident) && is(i + 1, TK::Colon) &&
                (is(i - 1, TK::Semicolon) || is(i - 1, TK::LBrace) || is(i - 1, TK::RBrace) || is(i - 1, TK::Colon)))
                labels_.emplace(T[i].text, i);
        stmt(fn.body.get());
    }
    pop();
    namespace_.clear();
}

// Array sizes ('int a[N * 2]') are owned by the translation unit, not by
// the declaration they are in; found by position, in its scope.
void Indexer::sizesIn(int from, int to) {
    for (auto &e : sizeExprs_)
        if (e.second && e.first >= from && e.first <= to) {
            Expr *x = e.second;
            e.second = nullptr;
            expr(x);
        }
}

void Indexer::varDecl(const VarDeclStmt &s) {
    int at = tok(s.loc);
    int nt = nameToken(at, s.name, false);
    if (nt >= 0) {
        int last = nt;
        while (is(last + 1, TK::LBracket)) last = matching(last + 1);
        sizesIn(at, last);
    }
    TypePtr ty = s.declType;
    expr(s.init.get(), ty);   // before the name is in scope: 'int x = x;' reads the outer x
    std::string q;
    if (s.isStatic)      q += "static ";
    if (s.isThreadLocal) q += "thread_local ";
    if (s.isConst)       q += "const ";
    if (s.isVolatile)    q += "volatile ";
    if (s.isAtomic)      q += "atomic ";
    declareLocal(nt, s.name, ty, NavKind::Local, q);
}

void Indexer::loopLabel(const std::string &name, int loopTok) {
    int s = -1;
    if (!name.empty() && textIs(loopTok - 2, name)) s = label(loopTok - 2);
    loopLabels_.push_back({name, s});
}

void Indexer::stmt(const Stmt *s) {
    if (!s) return;
    switch (s->kind) {
    case StmtKind::Compound: {
        auto &c = static_cast<const CompoundStmt &>(*s);
        push(tok(c.endLoc));
        for (auto &x : c.body) stmt(x.get());
        pop();
        break;
    }
    case StmtKind::Expr:   expr(static_cast<const ExprStmt &>(*s).expr.get()); break;
    case StmtKind::Return: expr(static_cast<const ReturnStmt &>(*s).value.get()); break;
    case StmtKind::If: {
        auto &i = static_cast<const IfStmt &>(*s);
        expr(i.cond.get());
        stmt(i.then.get());
        stmt(i.else_.get());
        break;
    }
    case StmtKind::IfConst: {
        auto &i = static_cast<const IfConstStmt &>(*s);
        expr(i.cond.get());
        stmt(i.then.get());
        stmt(i.else_.get());
        break;
    }
    case StmtKind::While: case StmtKind::DoWhile: {
        auto &w = static_cast<const WhileStmt &>(*s);
        loopLabel(w.label, tok(w.loc));
        expr(w.cond.get());
        stmt(w.body.get());
        loopLabels_.pop_back();
        break;
    }
    case StmtKind::For: {
        auto &f = static_cast<const ForStmt &>(*s);
        loopLabel(f.label, tok(f.loc));
        push(endOfStmt(*f.body));
        stmt(f.init.get());
        expr(f.cond.get());
        expr(f.incr.get());
        stmt(f.body.get());
        pop();
        loopLabels_.pop_back();
        break;
    }
    case StmtKind::Break: case StmtKind::Continue: {
        const std::string &l = s->kind == StmtKind::Break ? static_cast<const BreakStmt &>(*s).label
                                                          : static_cast<const ContinueStmt &>(*s).label;
        if (l.empty()) break;
        for (auto it = loopLabels_.rbegin(); it != loopLabels_.rend(); ++it)
            if (it->first == l) { claim(tok(s->loc) + 1, it->second); break; }
        break;
    }
    case StmtKind::Goto: {
        auto it = labels_.find(static_cast<const GotoStmt &>(*s).label);
        int t = tok(s->loc);
        if (it != labels_.end() && t >= 0) claim(t + 1, label(it->second));
        break;
    }
    case StmtKind::Label: {
        int t = tok(s->loc);
        if (t >= 0) label(t);
        stmt(static_cast<const LabelStmt &>(*s).body.get());
        break;
    }
    case StmtKind::VarDecl: varDecl(static_cast<const VarDeclStmt &>(*s)); break;
    case StmtKind::MultiVarDecl:
        for (auto &d : static_cast<const MultiVarDeclStmt &>(*s).decls) stmt(d.get());
        break;
    case StmtKind::Unsafe:  stmt(static_cast<const UnsafeStmt &>(*s).body.get()); break;
    case StmtKind::Defer:   stmt(static_cast<const DeferStmt &>(*s).body.get()); break;
    case StmtKind::StaticAssert: expr(static_cast<const StaticAssertStmt &>(*s).cond.get()); break;
    case StmtKind::Match: {
        auto &m = static_cast<const MatchStmt &>(*s);
        expr(m.subject.get());
        matchArms(tok(m.loc), m.subject.get(), m.arms, [&](const MatchArm &a) { stmt(a.body.get()); });
        break;
    }
    case StmtKind::Switch: {
        auto &w = static_cast<const SwitchStmt &>(*s);
        expr(w.controlling.get());
        int end = endOfStmt(w);
        for (size_t i = 0; i < w.cases.size(); ++i) {
            push(i + 1 < w.cases.size() ? tok(w.cases[i + 1].loc) : end);
            for (auto &x : w.cases[i].body) stmt(x.get());
            pop();
        }
        break;
    }
    case StmtKind::Asm: {
        auto &a = static_cast<const AsmStmt &>(*s);
        for (auto &e : a.outputExprs) expr(e.get());
        for (auto &e : a.inputExprs)  expr(e.get());
        break;
    }
    }
}

// Patterns have no locations of their own: arm k starts at the k-th
// 'case'/'default' directly inside the match's braces.
template <typename Arm, typename Body>
void Indexer::matchArms(int m, const Expr *subject, const std::vector<Arm> &arms, Body body) {
    std::vector<int> starts;
    int close = -1;
    if (m >= 0) {
        int open = matching(m + 1) + 1;
        close = matching(open);
        for (int i = open + 1; i < close; ++i) {
            if (is(i, TK::LParen) || is(i, TK::LBrace) || is(i, TK::LBracket)) i = matching(i);
            else if (is(i, TK::KW_case) || (is(i, TK::KW_default) && !is(i - 1, TK::Dot))) starts.push_back(i);
        }
    }
    TypePtr st = typeOf(subject);
    for (size_t k = 0; k < arms.size(); ++k) {
        bool placed = starts.size() == arms.size();
        push(placed ? (k + 1 < starts.size() ? starts[k + 1] : close) : close);
        int i = placed ? starts[k] + 1 : -1;
        for (auto &p : arms[k].patterns) {
            if (i < 0) break;
            if (is(i, TK::Dot)) ++i;
            if (p.kind == PatternKind::EnumIdent && textIs(i, p.ident)) {
                int s = member(st, p.ident);
                if (s < 0 && st && st->kind == TypeKind::Enum) s = lookupGlobal({p.ident});
                claim(i, s);
                if (!p.bindName.empty() && is(i + 1, TK::LParen) && textIs(i + 2, p.bindName))
                    declareLocal(i + 2, p.bindName, p.payloadType ? p.payloadType : typeOf(subject), NavKind::Local);
            }
            while (i < close && !is(i, TK::Comma) && !is(i, TK::Colon)) ++i;
            ++i;
        }
        body(arms[k]);
        pop();
    }
}

void Indexer::ident(const IdentExpr &e) {
    int i = tok(e.loc);
    if (i < 0 || !here_[i]) return;
    std::vector<std::string> path{T[i].text};
    int last = i;
    while (is(last + 1, TK::ColonColon) && isWord(T[last + 2].text)) {
        last += 2;
        path.push_back(T[last].text);
    }
    if (path.size() == 1) {
        int s = lookup(path[0]);
        // (An expression the parser made up sits on some other token.)
        if (s >= 0) { if (sym(s).name == path[0]) claim(i, s); return; }
    }
    int s = -1;
    if (e.resolvedFn) {
        auto it = fnAt_.find(tok(e.resolvedFn->loc));
        if (it != fnAt_.end()) s = it->second;
    }
    if (s < 0) s = lookupGlobal(path);
    if (s >= 0 && sym(s).name == path.back()) claim(last, s);
}

void Indexer::memberAccess(int dot, const Expr *base, const std::string &field) {
    if (dot < 0 || !here_[dot] || !(is(dot, TK::Dot) || is(dot, TK::Arrow))) return;
    TypePtr t = typeOf(base);
    if (t) ix_.accesses.push_back({posOf(dot), t});
    if (textIs(dot + 1, field)) claim(dot + 1, member(t, field));
}

void Indexer::compoundInit(const CompoundInitExpr &e, TypePtr target) {
    if (e.type && !e.type->isError() && !e.type->isVoid()) target = e.type;
    // Where each element starts.
    std::vector<int> starts;
    int open = tok(e.loc);
    if (open >= 0 && is(open, TK::LBrace) && here_[open]) {
        int close = matching(open);
        if (open + 1 < close) starts.push_back(open + 1);
        for (int i = open + 1; i < close; ++i) {
            if (is(i, TK::LParen) || is(i, TK::LBrace) || is(i, TK::LBracket)) i = matching(i);
            else if (is(i, TK::Comma) && i + 1 < close) starts.push_back(i + 1);
        }
    }
    std::vector<int> fields;
    if (target && target->kind == TypeKind::Struct) fields = ix_.membersOf(target);
    TypePtr elem = target && target->kind == TypeKind::Array ? static_cast<ArrayType &>(*target).element : nullptr;
    for (size_t i = 0; i < e.inits.size(); ++i) {
        TypePtr t = elem;
        const std::string d = i < e.designatedFields.size() ? e.designatedFields[i] : "";
        if (!d.empty()) {
            int m = member(target, d);
            if (m >= 0) t = sym(m).type;
            if (starts.size() == e.inits.size() && is(starts[i], TK::Dot) && textIs(starts[i] + 1, d)) {
                claim(starts[i] + 1, m);
                if (target) ix_.accesses.push_back({posOf(starts[i]), target});
            }
        } else if (i < fields.size()) {
            t = sym(fields[i]).type;
        }
        expr(e.inits[i].get(), t);
    }
}

void Indexer::expr(const Expr *e, const TypePtr &target) {
    if (!e) return;
    switch (e->kind) {
    case ExprKind::Ident: ident(static_cast<const IdentExpr &>(*e)); break;
    case ExprKind::Unary: case ExprKind::AddrOf: case ExprKind::Deref:
        expr(static_cast<const UnaryExpr &>(*e).operand.get());
        break;
    case ExprKind::Binary: {
        auto &b = static_cast<const BinaryExpr &>(*e);
        expr(b.left.get());
        expr(b.right.get());
        break;
    }
    case ExprKind::Ternary: {
        auto &t = static_cast<const TernaryExpr &>(*e);
        expr(t.cond.get());
        expr(t.then.get(), target);
        expr(t.else_.get(), target);
        break;
    }
    case ExprKind::Call: {
        auto &c = static_cast<const CallExpr &>(*e);
        int lp = tok(c.loc);
        if (c.methodBase) {
            // 'x.m(...)': Sema replaced the callee with the method itself
            // and moved 'x' here; the name is what precedes the '('.
            expr(c.methodBase.get());
            if (is(lp, TK::LParen) && lp >= 2) {
                memberAccess(lp - 2, c.methodBase.get(), T[lp - 1].text);
                if (here_[lp] && claimed_[lp - 1] < 0 && c.callee && c.callee->kind == ExprKind::Ident) {
                    auto *fn = static_cast<const IdentExpr &>(*c.callee).resolvedFn;
                    auto it = fn ? fnAt_.find(tok(fn->loc)) : fnAt_.end();
                    if (it != fnAt_.end() && sym(it->second).name == T[lp - 1].text) claim(lp - 1, it->second);
                }
            }
        } else if (c.nullOpBase) {
            expr(c.nullOpBase.get());
            if (is(lp, TK::LParen) && lp >= 2) memberAccess(lp - 2, c.nullOpBase.get(), "");
        } else {
            expr(c.callee.get());
        }
        for (auto &a : c.args) expr(a.get());
        break;
    }
    case ExprKind::Subscript: {
        auto &s = static_cast<const SubscriptExpr &>(*e);
        expr(s.base.get());
        expr(s.index.get());
        break;
    }
    case ExprKind::Member: case ExprKind::Arrow: {
        auto &m = static_cast<const MemberExpr &>(*e);
        if (!m.base) break;
        expr(m.base.get());
        memberAccess(tok(m.loc), m.base.get(), m.field);
        break;
    }
    case ExprKind::Cast: {
        auto &c = static_cast<const CastExpr &>(*e);
        expr(c.operand.get(), c.targetType);
        break;
    }
    case ExprKind::SizeofType: {
        // 'sizeof(x)' of a variable parses as one of a type named x.
        int t = tok(e->loc);
        if (is(t + 2, TK::Ident) && is(t + 3, TK::RParen) && !types_.count(T[t + 2].text)) {
            int s = lookup(T[t + 2].text);
            claim(t + 2, s >= 0 ? s : lookupGlobal({T[t + 2].text}));
        }
        break;
    }
    case ExprKind::Assign: {
        auto &a = static_cast<const AssignExpr &>(*e);
        expr(a.lhs.get());
        expr(a.rhs.get(), typeOf(a.lhs.get()));
        break;
    }
    case ExprKind::Compound: compoundInit(static_cast<const CompoundInitExpr &>(*e), target); break;
    case ExprKind::New:      expr(static_cast<const NewExpr &>(*e).arraySize.get()); break;
    case ExprKind::TupleLit:
        for (auto &x : static_cast<const TupleLitExpr &>(*e).elements) expr(x.get());
        break;
    case ExprKind::Spawn: {
        auto &s = static_cast<const SpawnExpr &>(*e);
        expr(s.fnExpr.get());
        expr(s.argExpr.get());
        break;
    }
    case ExprKind::Try: expr(static_cast<const TryExpr &>(*e).inner.get()); break;
    case ExprKind::Slice: {
        auto &s = static_cast<const SliceExpr &>(*e);
        expr(s.base.get());
        expr(s.start.get());
        expr(s.end.get());
        break;
    }
    case ExprKind::TaggedUnionInit: expr(static_cast<const TaggedUnionInitExpr &>(*e).payload.get()); break;
    case ExprKind::GenericSelection: {
        auto &g = static_cast<const GenericSelectionExpr &>(*e);
        expr(g.controlling.get());
        for (auto &a : g.associations) expr(a.expr.get());
        break;
    }
    case ExprKind::Match: {
        auto &m = static_cast<const MatchExpr &>(*e);
        expr(m.subject.get());
        matchArms(tok(m.loc), m.subject.get(), m.arms, [&](const MatchExprArm &a) { expr(a.value.get(), target); });
        break;
    }
    case ExprKind::FnEval: {
        auto &f = static_cast<const FnEvalExpr &>(*e);
        expr(f.object.get());
        expr(f.func.get());
        break;
    }
    default: break;   // literals, and types (sweepTypes)
    }
}

// ── run ──────────────────────────────────────────────────────────────────────
Index Indexer::run() {
    ix_.uri    = in_.uri;
    ix_.macros = in_.macros;
    mapTokens();

    // Declarations first: a body can use what is declared after it.
    for (auto &d : in_.tu->decls) if (d && d->kind == DeclKind::Struct) declareStruct(static_cast<StructDecl &>(*d));
    for (auto &d : in_.tu->decls) if (d) declareOther(*d);
    for (auto &d : in_.tu->decls) {
        if (d && d->kind == DeclKind::Function)  declareFunction(static_cast<FunctionDecl &>(*d));
        if (d && d->kind == DeclKind::GlobalVar) declareGlobal(static_cast<GlobalVarDecl &>(*d));
    }
    for (auto &e : in_.tu->arraySizeExprs)
        if (int t = e ? tok(e->loc) : -1; t >= 0 && here_[t]) sizeExprs_.push_back({t, e.get()});

    for (auto &d : in_.tu->decls) {
        if (!d) continue;
        if (d->kind == DeclKind::Function) {
            walkFunction(static_cast<FunctionDecl &>(*d));
        } else if (d->kind == DeclKind::GlobalVar) {
            auto &gv = static_cast<GlobalVarDecl &>(*d);
            namespace_ = gv.namespaceName;
            expr(gv.init.get(), gv.type);
            namespace_.clear();
        } else if (d->kind == DeclKind::StaticAssert) {
            expr(static_cast<StaticAssertDecl &>(*d).cond.get());
        } else if (d->kind == DeclKind::Struct) {
            for (auto &md : static_cast<StructDecl &>(*d).methodDecls) expr(md.dropCond.get());
        }
    }
    sizesIn(0, (int)T.size());
    sweepTypes();
    for (int i = 0; i < (int)T.size(); ++i)
        if (rawOf_[i] >= 0) rawSym_[rawOf_[i]] = claimed_[i];
    assignMacroArguments();

    std::set<int> declRaw;
    for (int i = 0; i < (int)T.size(); ++i) if (declTok_[i] && rawOf_[i] >= 0) declRaw.insert(rawOf_[i]);
    for (int r = 0; r < (int)raw_.size(); ++r) {
        const RawToken &t = raw_[r];
        if (t.kind != RawToken::Word) continue;
        ix_.words.push_back({t, rawSym_[r]});
        if (rawSym_[r] < 0) continue;
        NavOccurrence o;
        o.range  = {{t.line, t.col}, {t.line, t.col + (int)t.text.size()}};
        o.symbol = rawSym_[r];
        o.isDecl = declRaw.count(r) != 0;
        ix_.occurrences.push_back(o);
    }
    ix_.valid = true;
    return std::move(ix_);
}

} // namespace

Index buildIndex(const IndexInput &in) { return Indexer(in).run(); }

// ── rename ───────────────────────────────────────────────────────────────────
static bool isKeyword(const std::string &w) {
    DiagEngine diag;
    diag.setSilent(true);
    Lexer lx(w, "", diag);
    Token t = lx.next();
    return t.kind != TK::Ident;
}

RenameResult rename(const Index &ix, int line, int col, const std::string &newName) {
    RenameResult r;
    auto fail = [&](const std::string &why) { r.error = why; r.edits.clear(); return r; };
    if (!ix.valid || ix.partial) return fail("cannot rename while the document does not parse");
    const NavOccurrence *occ = ix.at(line, col);
    if (!occ) return fail("no symbol to rename here");
    r.symbol = occ->symbol;
    r.range  = occ->range;
    const NavSymbol &s = ix.symbols[occ->symbol];
    const std::string q = "'" + s.name + "'";

    // Everything that declares it has to be in this document.
    if (s.decls.empty()) return fail(q + " has no declaration to rename");
    bool defined = false;
    for (const auto &d : s.decls) {
        if (d.uri != ix.uri) return fail(q + " is declared outside this document");
        defined = defined || d.isDef;
    }
    bool callable = s.kind == NavKind::Function || s.kind == NavKind::Method;
    if ((callable || s.kind == NavKind::Global) && !defined)
        return fail(q + " is defined outside this document");
    if (s.kind == NavKind::Function && s.name == "main") return fail("'main' is the program's entry point");
    if (s.kind == NavKind::Method) {
        if (s.name == "drop") return fail("'drop' is what makes " + s.owner + " a Drop type");
        for (const auto &t : ix.traitMethods)
            if (t == s.name) return fail(q + " is a method a trait asks for by name");
    }
    auto pin = ix.pinned.find(occ->symbol);
    if (pin != ix.pinned.end()) return fail("cannot rename " + q + ": " + pin->second);

    // Every other place the old name is written has to be known not to be
    // this symbol, and the new name must not already be taken where it
    // would now be read.
    bool isMember = s.kind == NavKind::Field || s.kind == NavKind::Method;
    auto couldBe = [&](const RawToken &t) {
        if (t.directive && !s.isLocal()) return true;
        if (s.isLocal()) return !t.member && contains(s.function, {t.line, t.col});
        return t.member == isMember || s.kind == NavKind::Method;   // 'x.m()' or 'T::m()'
    };
    auto lineOf = [](const RawToken &t) { return "line " + std::to_string(t.line + 1); };
    for (const auto &w : ix.words) {
        if (callable && w.token.text == "fn_eval")
            return fail("cannot rename " + q + ": fn_eval (" + lineOf(w.token) + ") matches functions by name");
        if (w.token.text == s.name && w.symbol < 0 && couldBe(w.token))
            return fail("cannot rename " + q + ": can't tell whether the one on " + lineOf(w.token) + " is the same");
    }
    std::vector<std::string> pending;
    std::set<std::string> seen;
    auto useMacro = [&](const std::string &n) { if (ix.macros.count(n) && seen.insert(n).second) pending.push_back(n); };
    for (const auto &w : ix.words)
        if (!w.token.directive && (!s.isLocal() || contains(s.function, {w.token.line, w.token.col})))
            useMacro(w.token.text);
    while (!pending.empty()) {
        std::string name = pending.back();
        pending.pop_back();
        const auto &m = ix.macros.at(name);
        for (const auto &t : lexRaw(m.body)) {
            if (t.kind != RawToken::Word) continue;
            if (std::find(m.params.begin(), m.params.end(), t.text) != m.params.end()) continue;
            if (t.text == s.name || (!newName.empty() && t.text == newName))
                return fail("cannot rename " + q + ": the macro '" + name + "' mentions '" + t.text + "'");
            useMacro(t.text);
        }
    }

    if (!newName.empty() && newName != s.name) {
        if (!isWord(newName)) return fail("'" + newName + "' is not an identifier");
        if (isKeyword(newName)) return fail("'" + newName + "' is a keyword");
        // Words the compiler gives a meaning where it finds them.
        static const std::set<std::string> kSpecial = {"self", "main", "some", "none", "drop", "forget",
                                                       "needs_drop", "is_null", "is_none"};
        if (kSpecial.count(newName)) return fail("'" + newName + "' has a meaning of its own");
        if (ix.macros.count(newName) || isBuiltinMacro(newName)) return fail("'" + newName + "' is a macro");
        if (isMember) {
            auto st = ix.structs.find(s.owner);
            if (st != ix.structs.end())
                for (int m : ix.membersOf(std::make_shared<StructType>(s.owner, false)))
                    if (ix.symbols[m].name == newName)
                        return fail(s.owner + " already has a member '" + newName + "'");
        } else if (!s.isLocal() && ix.globals.count(newName)) {
            return fail("'" + newName + "' is already declared");
        }
        for (const auto &w : ix.words) {
            if (w.token.text != newName) continue;
            // An anonymous struct's member is reached through whatever
            // contains it: any member of that name could be a clash.
            bool clash = isMember ? w.token.member && (s.owner.empty() || w.symbol < 0) : couldBe(w.token);
            if (clash) return fail("'" + newName + "' is already used on " + lineOf(w.token));
        }
        for (const auto &x : ix.symbols)
            if (!isMember && !s.isLocal() && !x.isLocal() && x.kind != NavKind::Field && x.kind != NavKind::Method &&
                x.kind != NavKind::TypeParam && x.name == newName)
                return fail("'" + newName + "' is already declared");
    }
    for (const auto &o : ix.occurrences) if (o.symbol == occ->symbol) r.edits.push_back(o.range);
    return r;
}

} // namespace lsp
